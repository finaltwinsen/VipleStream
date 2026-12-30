package com.limelight.nvstream;

import android.app.ActivityManager;
import android.content.Context;
import android.net.ConnectivityManager;
import android.net.IpPrefix;
import android.net.LinkProperties;
import android.net.Network;
import android.net.NetworkCapabilities;
import android.net.NetworkInfo;
import android.net.RouteInfo;
import android.os.Build;

import java.io.IOException;
import java.net.InetAddress;
import java.net.InetSocketAddress;
import java.net.Socket;
import java.nio.ByteBuffer;
import java.security.NoSuchAlgorithmException;
import java.security.SecureRandom;
import java.security.cert.X509Certificate;
import java.util.Timer;
import java.util.TimerTask;
import java.util.concurrent.Semaphore;
import java.util.concurrent.atomic.AtomicBoolean;

import javax.crypto.KeyGenerator;
import javax.crypto.SecretKey;

import org.xmlpull.v1.XmlPullParserException;

import com.limelight.LimeLog;
import com.limelight.R;
import com.limelight.binding.video.FlatMvStore;
import com.limelight.binding.video.FrucSession;
import com.limelight.nvstream.av.audio.AudioRenderer;
import com.limelight.nvstream.av.video.VideoDecoderRenderer;
import com.limelight.nvstream.http.ComputerDetails;
import com.limelight.nvstream.http.FlatFrucLaunch;
import com.limelight.nvstream.http.HostHttpResponseException;
import com.limelight.nvstream.http.HostPunchRunner;
import com.limelight.utils.LaunchFailure;
import com.limelight.nvstream.http.LimelightCryptoProvider;
import com.limelight.nvstream.http.NvApp;
import com.limelight.nvstream.http.NvHTTP;
import com.limelight.nvstream.http.PairingManager;
import com.limelight.nvstream.http.ServerVersionLog;
import com.limelight.nvstream.input.MouseButtonPacket;
import com.limelight.nvstream.jni.MoonBridge;
import com.limelight.nvstream.vr.VrSessionInfo;
import com.limelight.relay.RelayClient;
import com.limelight.relay.RelayQuit;
import com.limelight.relay.RelayTunnelPeers;
import com.limelight.relay.RelaySessionPorts;
import com.limelight.relay.RelayTcpTunnel;

public class NvConnection {
    // Context parameters
    private LimelightCryptoProvider cryptoProvider;
    private String uniqueId;
    private ConnectionContext context;
    private static Semaphore connectionAllowed = new Semaphore(1);
    // §REVIEW-1104：這個連線是否真的拿到了 connectionAllowed，以及是否已被要求停止。
    // 原本 stop() 一律 release()：連線還在 HTTP 階段（還沒 acquire）就被停時會多還一次，計數變 2，
    // start 執行緒之後照樣把連線建起來（沒人會再停它）。
    private final AtomicBoolean holdsConnectionPermit = new AtomicBoolean(false);
    private volatile boolean stopRequested = false;
    // §RELEASE-GATE：/launch 還沒回來使用者就離開時，start 執行緒之後會自己補送 /cancel。從 stop() 到那次 /cancel
    // 送完（或 start 執行緒結束）之間開著這張票，新場次會等它。下面兩個欄位由 releaseLock 保護。
    private final Object releaseLock = new Object();
    private boolean startThreadActive = false;
    private SessionReleaseGate.Ticket lateCancelTicket = null;
    private final boolean isMonkey;
    private final Context appContext;
    // §REVIEW-1215 R040：不修——relayTunnel 由 start 執行緒與 stop() 兩邊讀寫、沒有共同鎖；要把 relay 建線與停止整段原子化，需實機驗。
    private RelayTcpTunnel relayTunnel;  // VipleStream: RTSP tunnel for relay
    // §REVIEW-1104：記錄本次 serverinfo 或 launch/resume 是否走過 relay，stop() 清掉 relayTunnel 後旗標仍保留
    private volatile boolean usedRelay = false;
    // §REVIEW-1223 R8 M1：這一場的 /launch（不是 /resume）主機回成功的時刻（elapsedRealtime）；0＝沒有
    private volatile long freshLaunchElapsed = 0;
    // §TS-PUNCH：Tailscale 主機位址開場時在背景請主機打洞；不持有 Activity，stop() 立刻取消。
    private final HostPunchRunner hostPunch;

    public NvConnection(Context appContext, ComputerDetails.AddressTuple host, int httpsPort, String uniqueId, StreamConfiguration config, LimelightCryptoProvider cryptoProvider, X509Certificate serverCert)
    {
        this.appContext = appContext;
        this.cryptoProvider = cryptoProvider;
        this.uniqueId = uniqueId;

        this.context = new ConnectionContext();
        this.context.serverAddress = host;
        this.context.httpsPort = httpsPort;
        this.context.streamConfig = config;
        this.context.serverCert = serverCert;
        this.hostPunch = new HostPunchRunner(context.serverAddress.address,
                context.serverAddress.port, context.httpsPort, uniqueId, serverCert, cryptoProvider);

        // This is unique per connection
        this.context.riKey = generateRiAesKey();
        this.context.riKeyId = generateRiKeyId();

        this.isMonkey = ActivityManager.isUserAMonkey();
    }

    // VipleStream: Set relay configuration for NAT traversal
    public void setRelayConfig(String relayUrl, String relayPsk, String serverUuid, String stunAddress, int stunPunchPort) {
        context.relayUrl = relayUrl;
        context.relayPsk = relayPsk;
        context.serverUuid = serverUuid;
        context.stunAddress = stunAddress;
        context.stunPunchPort = stunPunchPort;  // §REVIEW-1104
    }

    // §REVIEW-1104：公開本次 serverinfo 或 launch/resume 是否走過 relay（stop() 清掉 relayTunnel 後旗標仍保留）
    public boolean isUsingRelay() {
        return usedRelay;
    }

    /**
     * 這一場的 /cancel 要不要經中繼送。經中繼連上的主機，直連的 HTTPS 只會等到逾時。
     * VR 場次一定是直連（中繼的 /launch、/resume 不帶 vr*），照舊走直連。
     */
    public boolean cancelsViaRelay() {
        return usedRelay && context.streamConfig.getVrLaunch() == null;
    }

    // 使用者可能已經離開、正在等這一場的 /launch 回來再補送 /cancel。經中繼的 /launch 也比較久，那張登記一起改成中繼的上限
    private void noteRelayUsed() {
        usedRelay = true;
        synchronized (releaseLock) {
            if (lateCancelTicket != null && cancelsViaRelay()) {
                lateCancelTicket.markViaRelay();
            }
        }
    }

    /** 經中繼送這一場的 /cancel；cancelsViaRelay() 是 true 才可以呼叫，而且不可以在主執行緒。ticket 是 null＝沒有登記。 */
    public RelayQuit.Result cancelViaRelay(SessionReleaseGate.Ticket ticket) {
        if (ticket != null) {
            ticket.markViaRelay();
        }
        return RelayClient.quitApp(context.relayUrl, context.relayPsk, context.serverUuid, cryptoProvider,
                () -> mayStillCancel(ticket));
    }

    /** §REVIEW-1223 R8 M1：主機上的遊戲若是這一場剛用 /launch 開的，回開了多久；不是（接續、或主機沒回成功）回 -1。 */
    public long getFreshLaunchAgeMs() {
        long at = freshLaunchElapsed;
        return at == 0 ? -1 : android.os.SystemClock.elapsedRealtime() - at;
    }

    // §STREAM-ID：這一次連線的編號。還沒 launch／resume 時是 null。
    public String getVipleStreamId() {
        return context == null ? null : context.vipleStreamId;
    }

    private static SecretKey generateRiAesKey() {
        try {
            KeyGenerator keyGen = KeyGenerator.getInstance("AES");

            // RI keys are 128 bits
            keyGen.init(128);

            return keyGen.generateKey();
        } catch (NoSuchAlgorithmException e) {
            e.printStackTrace();
            throw new RuntimeException(e);
        }
    }
    
    private static int generateRiKeyId() {
        return new SecureRandom().nextInt();
    }

    // §REVIEW-1104（使用者決策：開多路徑＝要更流暢）：把目前有網際網路的 Wi-Fi／行動網路／乙太網路介面交給原生層。
    // 原本只在連線開始時列一次；現在網路有變動（Wi-Fi 斷、行動網路連上）時也會重交，QUIC 的路徑復原執行緒才看得到新介面
    private void injectNetInterfaces(ConnectivityManager cm) {
        try {
            injectNetInterfacesUnchecked(cm);
        } catch (Exception e) {
            // 網路回呼執行緒上不可以丟例外出去（網路正在變動時查屬性可能失敗）
            LimeLog.warning("[VIPLE-MPQUIC] Failed to enumerate interfaces: " + e.getMessage());
        }
    }

    private void injectNetInterfacesUnchecked(ConnectivityManager cm) {
        Network[] networks = cm.getAllNetworks();
        if (networks != null) {
            java.util.ArrayList<String> nameList = new java.util.ArrayList<>();
            java.util.ArrayList<Integer> typeList = new java.util.ArrayList<>();
            java.util.ArrayList<Integer> familyList = new java.util.ArrayList<>();
            java.util.ArrayList<byte[]> addrList = new java.util.ArrayList<>();
            java.util.ArrayList<Long> handleList = new java.util.ArrayList<>();   // §CELL-BIND
            java.util.ArrayList<Boolean> meteredList = new java.util.ArrayList<>();  // §CELL-BIND

            for (Network net : networks) {
                NetworkCapabilities caps = cm.getNetworkCapabilities(net);
                LinkProperties props = cm.getLinkProperties(net);
                if (caps == null || props == null) continue;
                if (!caps.hasCapability(NetworkCapabilities.NET_CAPABILITY_INTERNET))
                    continue;

                // §NET-VPN-FIRST：VPN 先判（JNI 把 4 對應成 LC_NETIF_TYPE_VPN，以前從來送不到）
                final int transport = com.limelight.binding.net.MultiNetworkAdapter.classifyTransport(caps);
                if (transport < 0) continue;

                // §CELL-BIND：這條網路的 handle 與計量旗標。VPN 不綁也不算計量：它跑在別的網路上，
                // 而且 VPN app 沒宣告時系統一律標成計量，會讓家裡 Wi-Fi 上的 VPN 只拿到關鍵幀。
                final boolean vpn = transport == NetworkCapabilities.TRANSPORT_VPN;
                final long netHandle = vpn ? 0L : net.getNetworkHandle();
                final boolean metered = !vpn && !caps.hasCapability(NetworkCapabilities.NET_CAPABILITY_NOT_METERED);
                boolean addedV4 = false;

                String ifName = props.getInterfaceName();
                if (ifName == null) ifName = "unknown";

                for (android.net.LinkAddress la : props.getLinkAddresses()) {
                    InetAddress a = la.getAddress();
                    if (a.isLoopbackAddress()) continue;
                    byte[] raw = a.getAddress();
                    int family = (raw.length == 4) ? 2 : 10; // AF_INET=2, AF_INET6=10
                    nameList.add(ifName);
                    typeList.add(transport);
                    familyList.add(family);
                    addrList.add(raw);
                    handleList.add(netHandle);
                    meteredList.add(metered);
                    if (family == 2) addedV4 = true;
                    LimeLog.info("[VIPLE-MPQUIC] Interface: " + ifName
                            + " type=" + transport + " addr=" + a.getHostAddress()
                            + " handle=" + netHandle + " metered=" + metered);
                }

                // §CELL-BIND：行動網路 IPv6-only（464XLAT）時 getLinkAddresses() 可能只有 IPv6，
                // IPv4 位址在疊加介面 v4-<ifName> 上。LinkProperties 的 stacked link 是隱藏 API
                // 不能用，改用 NetworkInterface.getByName("v4-" + ifName) 補上 IPv4 位址——
                // 主機位址是 IPv4 時，沒有 IPv4 位址的網路會被原生層整條跳過（family 不合）。
                // 補上的位址配同一個 netHandle／metered，socket 綁到行動網路後走 464XLAT 出去。
                if (transport == NetworkCapabilities.TRANSPORT_CELLULAR && !addedV4) {
                    try {
                        java.net.NetworkInterface stacked =
                                java.net.NetworkInterface.getByName("v4-" + ifName);
                        if (stacked != null) {
                            java.util.Enumeration<java.net.InetAddress> stackedAddrs =
                                    stacked.getInetAddresses();
                            while (stackedAddrs.hasMoreElements()) {
                                java.net.InetAddress a = stackedAddrs.nextElement();
                                if (a.isLoopbackAddress() || !(a instanceof java.net.Inet4Address)) {
                                    continue;
                                }
                                byte[] raw = a.getAddress();
                                if (raw.length != 4) {
                                    continue;
                                }
                                nameList.add(stacked.getName());
                                typeList.add(transport);
                                familyList.add(2);  // AF_INET
                                addrList.add(raw);
                                handleList.add(netHandle);
                                meteredList.add(metered);
                                LimeLog.info("[VIPLE-MPQUIC] Interface: " + stacked.getName()
                                        + " type=" + transport + " addr=" + a.getHostAddress()
                                        + " handle=" + netHandle + " metered=" + metered
                                        + " (stacked v4 of " + ifName + ")");
                            }
                        }
                    } catch (Exception e) {
                        LimeLog.warning("[VIPLE-MPQUIC] stacked v4 lookup failed for " + ifName
                                + ": " + e.getMessage());
                    }
                }
            }

            if (!nameList.isEmpty()) {
                String[] names = nameList.toArray(new String[0]);
                int[] types = new int[typeList.size()];
                int[] families = new int[familyList.size()];
                for (int i = 0; i < typeList.size(); i++) {
                    types[i] = typeList.get(i);
                    families[i] = familyList.get(i);
                }
                byte[][] addrs = addrList.toArray(new byte[0][]);
                long[] handles = new long[handleList.size()];
                boolean[] meteredFlags = new boolean[meteredList.size()];
                for (int i = 0; i < handleList.size(); i++) {
                    handles[i] = handleList.get(i);
                    meteredFlags[i] = meteredList.get(i);
                }
                MoonBridge.setNetInterfaces(names, types, families, addrs, handles, meteredFlags);
            }
        }
    }

    // §REVIEW-1104：串流期間讓行動網路保持連線待命，並監看網路變動。只在開多路徑時啟用，stop() 時釋放
    private ConnectivityManager.NetworkCallback cellKeepaliveCallback;
    private ConnectivityManager.NetworkCallback netChangeCallback;

    private void startMultipathNetworkWatch(final ConnectivityManager cm) {
        try {
            android.net.NetworkRequest cellRequest = new android.net.NetworkRequest.Builder()
                    .addTransportType(NetworkCapabilities.TRANSPORT_CELLULAR)
                    .addCapability(NetworkCapabilities.NET_CAPABILITY_INTERNET)
                    .build();
            cellKeepaliveCallback = new ConnectivityManager.NetworkCallback() {
                @Override
                public void onAvailable(Network network) {
                    LimeLog.info("[VIPLE-MPQUIC] cellular keepalive: network available");
                    injectNetInterfaces(cm);
                }
            };
            cm.requestNetwork(cellRequest, cellKeepaliveCallback);
            LimeLog.info("[VIPLE-MPQUIC] cellular keepalive requested for this session");
        } catch (Exception e) {
            cellKeepaliveCallback = null;
            LimeLog.warning("[VIPLE-MPQUIC] cellular keepalive request failed: " + e.getMessage());
        }
        try {
            android.net.NetworkRequest anyRequest = new android.net.NetworkRequest.Builder()
                    .addCapability(NetworkCapabilities.NET_CAPABILITY_INTERNET)
                    .build();
            netChangeCallback = new ConnectivityManager.NetworkCallback() {
                @Override
                public void onAvailable(Network network) {
                    injectNetInterfaces(cm);
                }

                @Override
                public void onLost(Network network) {
                    LimeLog.info("[VIPLE-MPQUIC] network lost - refreshing interface list");
                    injectNetInterfaces(cm);
                }

                @Override
                public void onLinkPropertiesChanged(Network network, LinkProperties linkProperties) {
                    injectNetInterfaces(cm);
                }
            };
            cm.registerNetworkCallback(anyRequest, netChangeCallback);
        } catch (Exception e) {
            netChangeCallback = null;
            LimeLog.warning("[VIPLE-MPQUIC] network change watch failed: " + e.getMessage());
        }
    }

    private void stopMultipathNetworkWatch() {
        ConnectivityManager cm = (ConnectivityManager) appContext.getSystemService(Context.CONNECTIVITY_SERVICE);
        if (cm == null) {
            return;
        }
        if (cellKeepaliveCallback != null) {
            try { cm.unregisterNetworkCallback(cellKeepaliveCallback); } catch (Exception ignored) {}
            cellKeepaliveCallback = null;
        }
        if (netChangeCallback != null) {
            try { cm.unregisterNetworkCallback(netChangeCallback); } catch (Exception ignored) {}
            netChangeCallback = null;
        }
    }

    public void stop() {
        stopRequested = true;  // §REVIEW-1104：start 執行緒拿到 permit 後會看這個旗標
        hostPunch.stop();  // §TS-PUNCH：使用者取消或離開時立刻停掉背景打洞請求
        synchronized (releaseLock) {
            if (startThreadActive && lateCancelTicket == null) {
                lateCancelTicket = SessionReleaseGate.SHARED.open(context.serverCert,
                        context.streamConfig.getApp().getAppId());
                if (cancelsViaRelay()) {
                    lateCancelTicket.markViaRelay();
                }
            }
        }
        // §REVIEW-1215 R040：不修——stop() 無條件拆全域 MoonBridge、網路監看在鎖外釋放的順序維持原樣；改成只有擁有者才拆會動到所有串流的收尾順序，沒有實機驗過。
        stopMultipathNetworkWatch();  // §REVIEW-1104：釋放行動網路保活與網路監看
        // Interrupt any pending connection. This is thread-safe.
        MoonBridge.interruptConnection();

        // VipleStream: Clean up RTSP tunnel
        if (relayTunnel != null) {
            relayTunnel.stopTunnel();
            relayTunnel = null;
        }

        // Moonlight-core is not thread-safe with respect to connection start and stop, so
        // we must not invoke that functionality in parallel.
        synchronized (MoonBridge.class) {
            MoonBridge.stopConnection();
            MoonBridge.cleanupBridge();
        }

        // Now a pending connection can be processed
        // §REVIEW-1104：只還這個連線真的拿到的那一個
        if (holdsConnectionPermit.compareAndSet(true, false)) {
            connectionAllowed.release();
        }
    }

    // §REVIEW-1215 R040：在取得 permit 之後才中止時，/launch 已經在 host 上把遊戲開起來了。
    // /cancel 會做網路 I/O，不能放在 MoonBridge.class 鎖內等（stop() 也在等這把鎖），改成背景送一次。
    private void cancelLaunchedAppInBackground() {
        // §RELEASE-GATE：start 執行緒結束時會關掉它自己那張票，這條執行緒要有自己的
        final SessionReleaseGate.Ticket ticket = SessionReleaseGate.SHARED.open(context.serverCert,
                        context.streamConfig.getApp().getAppId());
        new Thread(new Runnable() {
            @Override
            public void run() {
                try {
                    if (cancelsViaRelay()) {
                        LimeLog.info("Left before the stream connection started: sending /cancel via the relay");
                        cancelViaRelay(ticket);
                        return;
                    }
                    if (!mayStillCancel(ticket)) {
                        return;
                    }
                    new NvHTTP(context.serverAddress, context.httpsPort, uniqueId, context.serverCert, cryptoProvider).quitApp();
                    LimeLog.info("Left before the stream connection started: sent /cancel after the launch finished");
                } catch (Exception e) {
                    LimeLog.warning("Could not cancel the app that finished launching after we left: " + e.getMessage());
                } finally {
                    ticket.close();
                }
            }
        }, "NvConnection-cancel").start();
    }

    /** §RELEASE-GATE：送 /cancel 前呼叫。新場次已經等滿上限先開始時回 false（並留一行 log），這時送出去會關掉新場次。 */
    public static boolean mayStillCancel(SessionReleaseGate.Ticket ticket) {
        if (ticket == null || ticket.beginSend()) {
            return true;
        }
        LimeLog.warning("[VIPLE-RELEASE-GATE] not sending the previous session's /cancel: a newer session has already started");
        return false;
    }

    // §RELEASE-GATE：回 false＝使用者在等的時候離開了，不要開始
    private boolean waitForPreviousRelease() {
        long startNs = System.nanoTime();
        SessionReleaseGate.Outcome outcome;
        try {
            outcome = SessionReleaseGate.SHARED.await(context.serverCert, SessionReleaseGate.MAX_WAIT_MS,
                    () -> stopRequested);
        } catch (InterruptedException e) {
            Thread.currentThread().interrupt();
            return false;
        }
        long waitedMs = (System.nanoTime() - startNs) / 1000000L;
        if (stopRequested) {
            // 等完的那一刻（或根本還沒開始等）使用者已經離開：/launch 還沒送，直接不要開，不必先開再補送 /cancel
            outcome = SessionReleaseGate.Outcome.ABORTED;
        }
        switch (outcome) {
            case RELEASED:
                LimeLog.info("[VIPLE-RELEASE-GATE] waited " + waitedMs + " ms for the previous session's /cancel");
                return true;
            case TIMED_OUT:
                LimeLog.warning("[VIPLE-RELEASE-GATE] the previous session's /cancel did not finish within "
                        + waitedMs + " ms - starting anyway");
                return true;
            case ABORTED:
                LimeLog.info("[VIPLE-RELEASE-GATE] left after waiting " + waitedMs
                        + " ms for the previous session's /cancel; not starting");
                return false;
            default:
                return true;
        }
    }

    private void finishStartThread() {
        SessionReleaseGate.Ticket ticket;
        synchronized (releaseLock) {
            startThreadActive = false;
            ticket = lateCancelTicket;
            lateCancelTicket = null;
        }
        if (ticket != null) {
            ticket.close();
        }
    }

    private InetAddress resolveServerAddress() throws IOException {
        // Try to find an address that works for this host
        InetAddress[] addrs = InetAddress.getAllByName(context.serverAddress.address);
        for (InetAddress addr : addrs) {
            try (Socket s = new Socket()) {
                s.setSoLinger(true, 0);
                s.connect(new InetSocketAddress(addr, context.serverAddress.port), 1000);
                return addr;
            } catch (IOException e) {
                e.printStackTrace();
            }
        }

        // If we made it here, we didn't manage to find a working address. If DNS returned any
        // address, we'll use the first available address and hope for the best.
        if (addrs.length > 0) {
            return addrs[0];
        }
        else {
            throw new IOException("No addresses found for "+context.serverAddress);
        }
    }

    private int detectServerConnectionType() {
        ConnectivityManager connMgr = (ConnectivityManager) appContext.getSystemService(Context.CONNECTIVITY_SERVICE);
        if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.M) {
            Network activeNetwork = connMgr.getActiveNetwork();
            if (activeNetwork != null) {
                NetworkCapabilities netCaps = connMgr.getNetworkCapabilities(activeNetwork);
                if (netCaps != null) {
                    if (netCaps.hasTransport(NetworkCapabilities.TRANSPORT_VPN) ||
                            !netCaps.hasCapability(NetworkCapabilities.NET_CAPABILITY_NOT_VPN)) {
                        // VPNs are treated as remote connections
                        return StreamConfiguration.STREAM_CFG_REMOTE;
                    }
                    else if (netCaps.hasTransport(NetworkCapabilities.TRANSPORT_CELLULAR)) {
                        // Cellular is always treated as remote to avoid any possible
                        // issues with 464XLAT or similar technologies.
                        return StreamConfiguration.STREAM_CFG_REMOTE;
                    }
                }

                // Check if the server address is on-link
                LinkProperties linkProperties = connMgr.getLinkProperties(activeNetwork);
                if (linkProperties != null) {
                    InetAddress serverAddress;
                    try {
                        serverAddress = resolveServerAddress();
                    } catch (IOException e) {
                        e.printStackTrace();

                        // We can't decide without being able to resolve the server address
                        return StreamConfiguration.STREAM_CFG_AUTO;
                    }

                    // If the address is in the NAT64 prefix, always treat it as remote
                    if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.R) {
                        IpPrefix nat64Prefix = linkProperties.getNat64Prefix();
                        if (nat64Prefix != null && nat64Prefix.contains(serverAddress)) {
                            return StreamConfiguration.STREAM_CFG_REMOTE;
                        }
                    }

                    for (RouteInfo route : linkProperties.getRoutes()) {
                        // Skip non-unicast routes (which are all we get prior to Android 13)
                        if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.TIRAMISU && route.getType() != RouteInfo.RTN_UNICAST) {
                            continue;
                        }

                        // Find the first route that matches this address
                        if (route.matches(serverAddress)) {
                            // If there's no gateway, this is an on-link destination
                            if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.Q) {
                                // We want to use hasGateway() because getGateway() doesn't adhere
                                // to documented behavior of returning null for on-link addresses.
                                if (!route.hasGateway()) {
                                    return StreamConfiguration.STREAM_CFG_LOCAL;
                                }
                            }
                            else {
                                // getGateway() is documented to return null for on-link destinations,
                                // but it actually returns the unspecified address (0.0.0.0 or ::).
                                InetAddress gateway = route.getGateway();
                                if (gateway == null || gateway.isAnyLocalAddress()) {
                                    return StreamConfiguration.STREAM_CFG_LOCAL;
                                }
                            }

                            // We _should_ stop after the first matching route, but for some reason
                            // Android doesn't always report IPv6 routes in descending order of
                            // specificity and metric. To handle that case, we enumerate all matching
                            // routes, assuming that an on-link route will always be preferred.
                        }
                    }
                }
            }
        }
        else {
            NetworkInfo activeNetworkInfo = connMgr.getActiveNetworkInfo();
            if (activeNetworkInfo != null) {
                switch (activeNetworkInfo.getType()) {
                    case ConnectivityManager.TYPE_VPN:
                    case ConnectivityManager.TYPE_MOBILE:
                    case ConnectivityManager.TYPE_MOBILE_DUN:
                    case ConnectivityManager.TYPE_MOBILE_HIPRI:
                    case ConnectivityManager.TYPE_MOBILE_MMS:
                    case ConnectivityManager.TYPE_MOBILE_SUPL:
                    case ConnectivityManager.TYPE_WIMAX:
                        // VPNs and cellular connections are always remote connections
                        return StreamConfiguration.STREAM_CFG_REMOTE;
                }
            }
        }

        // If we can't determine the connection type, let moonlight-common-c decide.
        return StreamConfiguration.STREAM_CFG_AUTO;
    }
    
    private boolean startApp() throws XmlPullParserException, IOException
    {
        NvHTTP h = new NvHTTP(context.serverAddress, context.httpsPort, uniqueId, context.serverCert, cryptoProvider);

        // VipleStream: try direct serverinfo first; if that fails (e.g. LAN unreachable
        // and only relay is available), fall back to relay HTTP proxy. When we use the
        // relay we cannot send a TLS client cert, so the server always reports
        // PairStatus=0 — we skip the pair check in that case and trust the local cache.
        String serverInfo;
        boolean usedRelayForServerInfo = false;
        try {
            serverInfo = h.getServerInfo(true);
        } catch (IOException directFail) {
            if (context.relayUrl != null && !context.relayUrl.isEmpty()
                    && context.serverUuid != null && !context.serverUuid.isEmpty()) {
                LimeLog.info("[VIPLE-NAT] startApp direct serverinfo failed ("
                        + directFail.getMessage() + "), falling back to relay HTTP proxy");
                String resp = com.limelight.relay.RelayClient.httpProxy(context.relayUrl,
                        context.relayPsk, context.serverUuid,
                        "/serverinfo?uniqueid=0123456789ABCDEF", 8000, cryptoProvider);
                if (resp == null || resp.isEmpty()) {
                    throw directFail;
                }
                serverInfo = resp;
                usedRelayForServerInfo = true;
                // §REVIEW-1104：記錄 serverinfo 走過 relay，stop() 清掉 relayTunnel 後仍保留此旗標
                noteRelayUsed();
            } else {
                throw directFail;
            }
        }

        context.serverAppVersion = h.getServerVersion(serverInfo);
        if (context.serverAppVersion == null) {
            context.connListener.displayMessage(appContext.getString(R.string.conn_server_version_malformed));
            return false;
        }

        ComputerDetails details = h.getComputerDetails(serverInfo);
        context.isNvidiaServerSoftware = details.nvidiaServer;
        // §FLAT-FRUC-SRV：server 宣告的能力 bit（/launch 決定要不要要求 server 協力補幀）
        context.serverVipleStreamVr = details.vipleStreamVr;
        // 補幀的場次只向主機要一半的幀率。這台主機補不了的話現在就改成全幀，/launch 的 mode 才會是對的
        if (plansInterpolation()) {
            FrucSession.Reason blocker = FlatFrucLaunch.blocker(details.isVipleStreamPeer,
                    details.vipleStreamVersion, details.vipleStreamVr);
            if (blocker != FrucSession.Reason.None) {
                dropInterpolation(blocker);
            }
        }
        // §LAT-2D：host 收不收累計位移的相對滑鼠封包
        context.serverVipleStreamInput = h.getVipleStreamInput(serverInfo);
        String inputOff = HostInputPolicy.turnedOff(context.serverVipleStreamInput,
                appContext.getString(R.string.conn_host_input_mouse), appContext.getString(R.string.conn_host_input_keyboard),
                appContext.getString(R.string.conn_host_input_gamepad), appContext.getString(R.string.conn_host_input_separator));
        if (!inputOff.isEmpty()) {
            LimeLog.warning("[VIPLE-INPUT] turned off in the host's settings (VipleStreamInput=" + context.serverVipleStreamInput + ")");
            context.connListener.displayTransientMessage(appContext.getString(R.string.conn_host_input_off, inputOff));
        }

        // May be missing for older servers
        context.serverGfeVersion = h.getGfeVersion(serverInfo);

        // §VIPLE-SRV-VER：開場取得 /serverinfo（直連或中繼、/launch 或 /resume）後印一行主機版本，
        // 格式同桌面 session.cpp；每次連線一次，不含位址與主機名稱，舊主機沒版號時 viplestream=none。
        LimeLog.info(ServerVersionLog.format(details.vipleStreamVersion, context.serverGfeVersion,
                details.vipleStreamPlatform, details.vipleStreamVr,
                details.displayModeSwitchable, details.isVipleStreamPeer));

        // VipleStream: skip pair-state check when serverinfo came from relay proxy —
        // proxy can't send our client cert, so PairStatus in the response is always 0
        // even when we're actually paired.
        if (!usedRelayForServerInfo
                && h.getPairState(serverInfo) != PairingManager.PairState.PAIRED) {
            context.connListener.displayMessage(appContext.getString(R.string.conn_not_paired));
            return false;
        }

        context.serverCodecModeSupport = (int)h.getServerCodecModeSupport(serverInfo);

        context.negotiatedHdr = (context.streamConfig.getSupportedVideoFormats() & MoonBridge.VIDEO_FORMAT_MASK_10BIT) != 0;
        // §REVIEW-1104：改用與 Limelight.h SCM_MASK_10BIT 一致的完整 10-bit 遮罩，避免 PyroWave 10-bit 或 4:4:4 10-bit 被誤判不支援 HDR
        if ((context.serverCodecModeSupport & 0x0A520200) == 0 && context.negotiatedHdr) {
            context.connListener.displayTransientMessage(appContext.getString(R.string.conn_host_hdr_unsupported));
            context.negotiatedHdr = false;
        }
        
        //
        // Decide on negotiated stream parameters now
        //
        
        // Check for a supported stream resolution
        if ((context.streamConfig.getWidth() > 4096 || context.streamConfig.getHeight() > 4096) &&
                (h.getServerCodecModeSupport(serverInfo) & 0x200) == 0 && context.isNvidiaServerSoftware) {
            context.connListener.displayMessage(appContext.getString(R.string.conn_host_above_4k_unsupported));
            return false;
        }
        else if ((context.streamConfig.getWidth() > 4096 || context.streamConfig.getHeight() > 4096) &&
                (context.streamConfig.getSupportedVideoFormats() & ~MoonBridge.VIDEO_FORMAT_MASK_H264) == 0) {
            context.connListener.displayMessage(appContext.getString(R.string.conn_device_above_4k_codec_required));
            return false;
        }
        else if (context.streamConfig.getHeight() >= 2160 && !h.supports4K(serverInfo)) {
            // Client wants 4K but the server can't do it
            context.connListener.displayTransientMessage(appContext.getString(R.string.conn_host_update_for_4k));
            
            // Lower resolution to 1080p
            context.negotiatedWidth = 1920;
            context.negotiatedHeight = 1080;
        }
        else {
            // Take what the client wanted
            context.negotiatedWidth = context.streamConfig.getWidth();
            context.negotiatedHeight = context.streamConfig.getHeight();
        }

        // We will perform some connection type detection if the caller asked for it
        if (context.streamConfig.getRemote() == StreamConfiguration.STREAM_CFG_AUTO) {
            context.negotiatedRemoteStreaming = detectServerConnectionType();
            context.negotiatedPacketSize =
                    context.negotiatedRemoteStreaming == StreamConfiguration.STREAM_CFG_REMOTE ?
                            1024 : context.streamConfig.getMaxPacketSize();
        }
        else {
            context.negotiatedRemoteStreaming = context.streamConfig.getRemote();
            context.negotiatedPacketSize = context.streamConfig.getMaxPacketSize();
        }
        
        //
        // Video stream format will be decided during the RTSP handshake
        //
        
        NvApp app = context.streamConfig.getApp();
        
        // If the client did not provide an exact app ID, do a lookup with the applist
        if (!context.streamConfig.getApp().isInitialized()) {
            LimeLog.info("Using deprecated app lookup method - Please specify an app ID in your StreamConfiguration instead");
            app = h.getAppByName(context.streamConfig.getApp().getAppName());
            if (app == null) {
                context.connListener.displayMessage(appContext.getString(R.string.conn_app_not_in_host_list, context.streamConfig.getApp().getAppName()));
                return false;
            }
        }
        
        // If there's a game running, resume it
        if (h.getCurrentGame(serverInfo) != 0) {
            try {
                if (h.getCurrentGame(serverInfo) == app.getAppId()) {
                    try {
                        prepareRelayTunnelPeer(context, "resume");
                        if (!h.launchApp(context, "resume", app.getAppId(), context.negotiatedHdr)) {
                            context.connListener.displayMessage(appContext.getString(R.string.conn_resume_failed));
                            return false;
                        }
                        if (!acceptVrSession(context)) {
                            return false;
                        }
                    } catch (IOException resumeEx) {
                        // §VR-LAUNCH-ERR：host 有回應但拒絕（VR_* 錯誤碼等）是 HostHttpResponseException，也是 IOException。
                        // 以前在這裡被換成「連線失敗」，使用者與 log 都看不到 host 說的原因。照原樣往上丟，由 start() 顯示訊息。
                        if (resumeEx instanceof HostHttpResponseException) {
                            // §RESUME-STALE（LD-020）：動詞是照幾行前才問到的 serverinfo 選的，但 host 的狀態可能在這中間
                            // 改變——例如上一場結束時背景執行緒送的 /cancel（Game 的 §M.1.f）這時才到。host 回 503
                            // 「No running app to resume」；使用者要的是串流這個 app，所以改送 /launch 一次
                            // （launchNotRunningApp 不會再回到這裡）。
                            HostHttpResponseException hostEx = (HostHttpResponseException) resumeEx;
                            if (LaunchFailure.isNoRunningAppToResume(hostEx.getErrorCode(), hostEx.getErrorMessage())) {
                                LimeLog.warning("[VIPLE-RESUME] host has no running app (status " + hostEx.getErrorCode()
                                        + ") but its serverinfo just reported app " + app.getAppId()
                                        + " running - retrying as /launch");
                                return launchNotRunningApp(h, context);
                            }
                            LimeLog.warning("[VIPLE-VR-LAUNCH] host rejected resume: " + resumeEx.getMessage());
                            throw resumeEx;
                        }
                        // §QUEST-VR：relay 的 /resume 不帶 vr*，接上去會變成平面 session。
                        if (context.streamConfig.getVrLaunch() != null) {
                            context.connListener.displayMessage(appContext.getString(R.string.conn_vr_host_connect_failed));
                            return false;
                        }
                        // VipleStream: Direct resume failed, try relay
                        if (!tryRelayLaunch("resume", app.getAppId(), context)) {
                            throw resumeEx;
                        }
                    }

                } else if (context.takeover) {
                    // 別台裝置的場次 /cancel 不掉；帶 takeover=1 的 /launch 會由主機先收掉它
                    return launchNotRunningApp(h, context);
                } else {
                    return quitAndLaunch(h, context);
                }
            } catch (HostHttpResponseException e) {
                if (e.getErrorCode() == 470) {
                    // This is the error you get when you try to resume a session that's not yours.
                    // Because this is fairly common, we'll display a more detailed message.
                    context.connListener.displayMessage(appContext.getString(R.string.conn_resume_other_device, e.getErrorCode()));
                    return false;
                }
                else if (e.getErrorCode() == 525) {
                    context.connListener.displayMessage(appContext.getString(R.string.conn_app_minimized));
                    return false;

                } else {
                    throw e;
                }
            }
            
            LimeLog.info("Resumed existing game session");
            return true;
        }
        else {
            return launchNotRunningApp(h, context);
        }
    }

    // §TAKEOVER-ASK：場次是別台裝置開的（例如剛用瀏覽器看過、沒有結束），問過使用者就接手；以前只能回原本那台去關。
    private boolean startAppOrTakeOver() throws XmlPullParserException, IOException {
        try {
            return startApp();
        } catch (HostHttpResponseException e) {
            String owner = LaunchFailure.otherOwner(e.getErrorCode(), e.getErrorMessage());
            if (owner == null || context.takeover || stopRequested) {
                throw e;
            }
            boolean confirmed = context.connListener.confirmTakeover(owner);
            LimeLog.info("[VIPLE-TAKEOVER] session belongs to another device, confirmed=" + confirmed);
            if (!confirmed || stopRequested) {
                throw e;
            }
            context.takeover = true;
            return startApp();
        }
    }

    private boolean plansInterpolation() {
        return context.streamConfig.getVrLaunch() == null && context.streamConfig.getFrucServerAssist();
    }

    // 這一場不補幀：向主機要全幀，並通知解碼器不要建立補幀後端。
    private void dropInterpolation(FrucSession.Reason reason) {
        int fps = context.streamConfig.useFullFrameRate();
        LimeLog.warning("[VIPLE-FRUC] not interpolating this session (reason=" + reason.code
                + "): asking the host for the full " + fps + " fps");
        context.connListener.interpolationDropped(reason, fps);
    }

    protected boolean quitAndLaunch(NvHTTP h, ConnectionContext context) throws IOException,
            XmlPullParserException {
        if (cancelsViaRelay()) {
            return quitViaRelayAndLaunch(h, context);
        }
        try {
            if (!h.quitApp()) {
                context.connListener.displayMessage(appContext.getString(R.string.conn_quit_previous_failed));
                return false;
            } 
        } catch (HostHttpResponseException e) {
            if (e.getErrorCode() == 599) {
                context.connListener.displayMessage(appContext.getString(R.string.conn_quit_other_device, e.getErrorCode()));
                return false;
            }
            else {
                throw e;
            }
        }

        return launchNotRunningApp(h, context);
    }
    
    private boolean quitViaRelayAndLaunch(NvHTTP h, ConnectionContext context) throws IOException,
            XmlPullParserException {
        // 使用者等到一半離開的話就不送、也不開新的：離開的那一方自己會送 /cancel，新場次等的是那一次
        RelayQuit.Result result = RelayClient.quitApp(context.relayUrl, context.relayPsk, context.serverUuid,
                cryptoProvider, () -> !stopRequested);
        if (stopRequested) {
            LimeLog.info("Left while the previous app was being quit via the relay; not starting");
            return false;
        }
        switch (result) {
            case QUIT:
                return launchNotRunningApp(h, context);
            case STILL_RUNNING:
                context.connListener.displayMessage(appContext.getString(R.string.conn_quit_other_device, 599));
                return false;
            default:
                context.connListener.displayMessage(appContext.getString(R.string.conn_quit_previous_failed));
                return false;
        }
    }

    private boolean launchNotRunningApp(NvHTTP h, ConnectionContext context)
            throws IOException, XmlPullParserException {
        // Launch the app since it's not running
        try {
            prepareRelayTunnelPeer(context, "launch");
            if (!h.launchApp(context, "launch", context.streamConfig.getApp().getAppId(), context.negotiatedHdr)) {
                context.connListener.displayMessage(appContext.getString(R.string.conn_launch_failed));
                return false;
            }
            freshLaunchElapsed = android.os.SystemClock.elapsedRealtime();
            if (!acceptVrSession(context)) {
                return false;
            }
        } catch (IOException e) {
            // §VR-LAUNCH-ERR：同上，host 拒絕不是連線失敗，照原樣往上丟。
            if (e instanceof HostHttpResponseException) {
                LimeLog.warning("[VIPLE-VR-LAUNCH] host rejected launch: " + e.getMessage());
                throw e;
            }
            // §QUEST-VR：relay 的 /launch 不帶 vr*，接上去會變成平面 session。
            if (context.streamConfig.getVrLaunch() != null) {
                context.connListener.displayMessage(appContext.getString(R.string.conn_vr_host_connect_failed));
                return false;
            }
            // VipleStream: Direct launch failed, try relay
            if (!tryRelayLaunch("launch", context.streamConfig.getApp().getAppId(), context)) {
                throw e; // No relay configured or relay also failed, re-throw
            }
        }

        LimeLog.info("Launched new game session");

        return true;
    }

    // §QUEST-VR：要求了 VR 卻沒有有效的 <VipleStreamVRSession> 就結束，不改走平面。
    // 分塊注視點的編碼尺寸是 packed，不是兩眼並排；這裡改的是後面 RTSP 用的寬高。
    private boolean acceptVrSession(ConnectionContext context) {
        if (context.streamConfig.getVrLaunch() == null) {
            return true;
        }
        VrSessionInfo session = context.vrSession;
        if (session == null || !session.valid) {
            LimeLog.warning("[VIPLE-VR-SESSION] server did not confirm a VR session");
            context.connListener.displayMessage(appContext.getString(R.string.conn_vr_session_not_started));
            return false;
        }
        if (session.tileW > 0) {
            LimeLog.info("[VIPLE-VR-FOVEA] tiles: " + session.tileW + "x" + session.tileH
                    + " stream " + session.packedWidth + "x" + session.packedHeight
                    + " (was " + context.negotiatedWidth + "x" + context.negotiatedHeight + ")");
            context.negotiatedWidth = session.packedWidth;
            context.negotiatedHeight = session.packedHeight;
        }
        LimeLog.info("[VIPLE-VR-SESSION] negotiated proto=" + session.proto
                + " packed=" + session.packedWidth + "x" + session.packedHeight
                + " hz=" + session.refreshHz
                + " recovery=" + (session.recoveryIntra ? "intra" : "idr")
                + " multilink=" + (session.multilink ? 1 : 0)
                + " vrFlags=0x" + Integer.toHexString(session.toVrFlags()));
        return true;
    }

    // VipleStream: Try launching/resuming via relay proxy when direct connection fails
    private boolean tryRelayLaunch(String verb, int appId, ConnectionContext ctx) throws IOException {
        if (ctx.relayUrl == null || ctx.relayUrl.isEmpty() || ctx.serverUuid == null) {
            return false;
        }

        LimeLog.info("[VIPLE-NAT] Direct " + verb + " failed, trying relay proxy...");

        // 新的 /launch、/resume 嘗試重新宣告一組 TCP 隧道 peer UUID；成功後 RelayTcpTunnel 就用這一個。
        prepareRelayTunnelPeer(ctx, verb);
        FlatMvStore.reset();
        String launchPath = buildRelayLaunchPath(verb, appId, ctx);
        boolean[] relayTlsVerified = {false};
        String launchResp = RelayClient.httpProxy(ctx.relayUrl, ctx.relayPsk,
                ctx.serverUuid, launchPath, 45000, cryptoProvider, relayTlsVerified);

        // VipleStream: /launch response contains <gamesession>, /resume contains
        // <resume>1</resume> — both have <sessionUrl0>. Check that instead of
        // gamesession-only (resume path was incorrectly reported as failed).
        if (launchResp != null && launchResp.contains("sessionUrl0")) {
            // §REVIEW-1104：記錄 launch/resume 走過 relay，stop() 清掉 relayTunnel 後仍保留此旗標
            noteRelayUsed();
            if ("launch".equals(verb)) {
                freshLaunchElapsed = android.os.SystemClock.elapsedRealtime();
            }
            if (asksFlatFruc(ctx)) {
                FlatFrucLaunch.readAnswer(extractXmlTag(launchResp, FlatFrucLaunch.ANSWER_TAG),
                        extractXmlTag(launchResp, FlatFrucLaunch.REASON_TAG),
                        ctx.streamConfig.getFrucServerAssistCodec(), ctx.serverVipleStreamVr);
            }
            try {
                // §QUIC-PIN（T59）：經中繼的 /launch、/resume 回應也帶 <VipleStreamQuicCertSha256>（已簽章的配對裝置）。
                // 只有 relay 通道已驗證（wss 經 RelayTls）才採信；沒有驗證的明文 relay 可被改回應，
                // 忽略指紋（維持舊主機沒給指紋的行為）。沒有這個元素也不設。
                ctx.quicCertSha256 = null;
                String offeredPin = extractXmlTag(launchResp, "VipleStreamQuicCertSha256");
                String relayPin = QuicPinPolicy.selectPin(offeredPin, true, relayTlsVerified[0]);
                if (relayPin != null) {
                    ctx.quicCertSha256 = relayPin;
                    LimeLog.info("[VIPLE-QUIC-PIN] using the fingerprint from the relay response (verified relay channel)");
                } else if (offeredPin != null && !offeredPin.trim().isEmpty()) {
                    LimeLog.warning("[VIPLE-QUIC-PIN] ignoring the fingerprint from an unverified relay response - "
                            + "the QUIC connection stays unverified");
                }
                // §Q-DUP（中繼）：回 <VipleStreamQuicDup>1 才啟用；未驗證的中繼回應不採信（比照指紋）
                String dupReply = extractXmlTag(launchResp, "VipleStreamQuicDup");
                ctx.quicDup = quicDupAsked(ctx) && relayTlsVerified[0]
                        && dupReply != null && "1".equals(dupReply.trim());
                // §Q-DUP-INPUT：另一個元素才算，規則與上面相同（未驗證不採信、每次先清）
                String dupInputReply = extractXmlTag(launchResp, "VipleStreamQuicDupInput");
                ctx.quicDupInput = ctx.quicDup && dupInputReply != null && "1".equals(dupInputReply.trim());
                // §Q-PUNCH（中繼）：未驗證的中繼回應不採信，規則同 dup；不要求 quicDup 成立
                String punchReply = extractXmlTag(launchResp, "VipleStreamQuicPunch");
                ctx.quicPunch = quicPunchAsked(ctx) && relayTlsVerified[0]
                        && punchReply != null && "1".equals(punchReply.trim());
                LimeLog.info("[VIPLE-MPQUIC] §Q-DUP: " + (ctx.quicDup ? "on" : "off")
                        + " (asked=" + quicDupAsked(ctx) + ", scheduler="
                        + ctx.streamConfig.getMpQuicScheduler()
                        + ", relayVerified=" + relayTlsVerified[0]
                        + ", dupInput=" + ctx.quicDupInput + ")");
                LimeLog.info("[VIPLE-MPQUIC] §Q-PUNCH: " + (ctx.quicPunch ? "on" : "off")
                        + " (asked=" + quicPunchAsked(ctx) + ", relayVerified=" + relayTlsVerified[0] + ")");
                // §CLIENT-CURSOR（中繼）：回 <VipleStreamClientCursor>1 且 relay 已驗證才採信（比照 Q-DUP）
                String clientCursorReply = extractXmlTag(launchResp, "VipleStreamClientCursor");
                ctx.clientCursor = clientCursorAsked(ctx) && relayTlsVerified[0]
                        && clientCursorReply != null && "1".equals(clientCursorReply.trim());
                LimeLog.info("[VIPLE-CLIENT-CURSOR] " + (ctx.clientCursor ? "on" : "off")
                        + " (asked=" + clientCursorAsked(ctx) + ", relayVerified=" + relayTlsVerified[0] + ")");
                // Extract RTSP session URL from XML response
                ctx.rtspSessionUrl = extractXmlTag(launchResp, "sessionUrl0");

                // §REVIEW-1214 RELAY-PORTS：RTSP 埠原本寫死 48010，host 改過基底埠時隧道會被 host 拒絕
                // （tcp_tunnel_open 只接受 host 自己的 RTSP 埠）。改用 host 在 sessionUrl0 宣告的埠，
                // 必須在下面把 rtspSessionUrl 改寫成 127.0.0.1 之前解析；取不到才退回預設。
                RelaySessionPorts relayPorts = RelaySessionPorts.fromSessionUrl(ctx.rtspSessionUrl);
                if (relayPorts.fromHost) {
                    LimeLog.info("[VIPLE-NAT] relay ports from the host's sessionUrl0: rtsp=" + relayPorts.rtsp);
                } else {
                    LimeLog.warning("[VIPLE-NAT] host sessionUrl0 has no usable port - assuming the default rtsp=" + relayPorts.rtsp);
                }

                // Start RTSP tunnel
                relayTunnel = new RelayTcpTunnel(ctx.relayUrl, ctx.relayPsk,
                        ctx.serverUuid, relayPorts.rtsp, ctx.relayTcpPeerUuid);
                int localPort = relayTunnel.startAndGetPort();
                if (localPort == 0) {
                    // §REVIEW-1103：tunnel 沒起來就別拿 port 0 去連 RTSP
                    relayTunnel.stopTunnel();
                    relayTunnel = null;
                    throw new IOException("Relay TCP tunnel failed to start");
                }
                ctx.rtspSessionUrl = "rtspenc://127.0.0.1:" + localPort;

                // §REVIEW-1104：UDP 目標維持原本的主機位址（不可連 loopback，Android 無 UDP relay）；若已有 STUN 位址則指向該位址
                if (ctx.stunAddress != null && !ctx.stunAddress.isEmpty()) {
                    ctx.serverAddress = new ComputerDetails.AddressTuple(ctx.stunAddress, ctx.serverAddress.port);




                }

                LimeLog.info("[VIPLE-NAT] Relay " + verb + " OK, RTSP tunnel on port " + localPort);
                return true;
            } catch (Exception e) {
                // §REVIEW-1104：tunnel 已 start() 之後若後續設定失敗，需及時關閉 tunnel 並清空欄位以防 leak
                if (relayTunnel != null) {
                    relayTunnel.stopTunnel();
                    relayTunnel = null;
                }
                LimeLog.info("[VIPLE-NAT] Relay post-launch setup failed: " + e.getMessage());
                throw new IOException("Relay launch setup failed", e);
            }
        } else {
            // §RESUME-STALE（LD-020）：經 relay 的 /resume 也可能遇到 host 已經沒有 app 在跑（回應本文在、沒有 sessionUrl0）。
            // 同直連那一條，改送 /launch 一次（verb 換成 launch 之後不會再進這個分支）。
            if ("resume".equals(verb) && LaunchFailure.isNoRunningAppToResumeXml(launchResp)) {
                LimeLog.warning("[VIPLE-RESUME] host has no running app (status 503, via relay) but its serverinfo just"
                        + " reported app " + appId + " running - retrying as /launch");
                return tryRelayLaunch("launch", appId, ctx);
            }
            LimeLog.info("[VIPLE-NAT] Relay " + verb + " failed (no gamesession in response)");
            throw new IOException("Relay " + verb + " failed");
        }
    }

    // 每次新的 /launch、/resume 嘗試（含換路備援與 stale resume 改 launch）先產生這一個 TCP 隧道
    // peer UUID；NvHTTP 會把它放進請求的 viplerelay_tunnels 宣告，成功後隧道沿用同一個值。
    private void prepareRelayTunnelPeer(ConnectionContext ctx, String verb) {
        ctx.relayTcpPeerUuid = RelayTunnelPeers.makeTcpUuid(
                ctx.serverUuid, RelayTunnelPeers.randomHex(RelayTunnelPeers.RANDOM_CHARS));
        LimeLog.info("[VIPLE-RELAY-BIND] declaring relay tunnel peer="
                + RelayTunnelPeers.logId(ctx.relayTcpPeerUuid) + " for /" + verb);
    }

    private static boolean asksFlatFruc(ConnectionContext ctx) {
        return FlatFrucLaunch.shouldAsk(ctx.streamConfig.getVrLaunch() != null,
                ctx.streamConfig.getFrucServerAssist(), ctx.serverVipleStreamVr);
    }

    // §Q-DUP：每條路同時送要使用者選了排程值 3、啟用 MPQUIC、非 VR。Android
    // 沒有平面多連線，host 支不支援由回應的 <VipleStreamQuicDup>1 決定。
    private static boolean quicDupAsked(ConnectionContext ctx) {
        return ctx.streamConfig.getVrLaunch() == null
                && ctx.streamConfig.getMpQuicEnabled()
                && ctx.streamConfig.getMpQuicScheduler() == 3;
    }

    // §Q-PUNCH：啟用 MPQUIC、非 VR 就提（不要求排程值 3）；host 支不支援由回應元素決定。
    private static boolean quicPunchAsked(ConnectionContext ctx) {
        return ctx.streamConfig.getVrLaunch() == null
                && ctx.streamConfig.getMpQuicEnabled();
    }

    // §CLIENT-CURSOR：設定開、非 VR 才提 clientCursor=1；成不成立由 host 回應元素決定。
    private static boolean clientCursorAsked(ConnectionContext ctx) {
        return ctx.streamConfig.getClientCursor()
                && ctx.streamConfig.getVrLaunch() == null;
    }

    private String buildRelayLaunchPath(String verb, int appId, ConnectionContext ctx) {
        // §REVIEW-1104：relay launch 參數組改與 NvHTTP.launchApp 一致（FPS、SOPS、HDR、音訊模式與聲道等）
        int fps = ctx.isNvidiaServerSoftware && ctx.streamConfig.getLaunchRefreshRate() > 60 ?
                0 : ctx.streamConfig.getLaunchRefreshRate();

        boolean enableSops = ctx.streamConfig.getSops();
        if (ctx.isNvidiaServerSoftware) {
            if (ctx.negotiatedWidth * ctx.negotiatedHeight > 1280 * 720 &&
                    ctx.negotiatedWidth * ctx.negotiatedHeight != 1920 * 1080 &&
                    ctx.negotiatedWidth * ctx.negotiatedHeight != 3840 * 2160) {
                enableSops = false;
            }
        }

        String hdrParam = !ctx.negotiatedHdr ? "" :
                "&hdrMode=1&clientHdrCapVersion=0&clientHdrCapSupportedFlagsInUint32=0&clientHdrCapMetaDataId=NV_STATIC_METADATA_TYPE_1&clientHdrCapDisplayData=0x0x0x0x0x0x0x0x0x0x0";

        return "/" + verb + "?appid=" + appId +
                "&mode=" + ctx.negotiatedWidth + "x" + ctx.negotiatedHeight + "x" + fps +
                "&additionalStates=1&sops=" + (enableSops ? 1 : 0) +
                "&rikey=" + bytesToHex(ctx.riKey.getEncoded()) +
                "&rikeyid=" + ctx.riKeyId +
                hdrParam +
                "&localAudioPlayMode=" + (ctx.streamConfig.getPlayLocalAudio() ? 1 : 0) +
                "&surroundAudioInfo=" + ctx.streamConfig.getAudioConfiguration().getSurroundAudioInfo() +
                "&remoteControllersBitmap=" + ctx.streamConfig.getAttachedGamepadMask() +
                "&gcmap=" + ctx.streamConfig.getAttachedGamepadMask() +
                "&gcpersist=" + (ctx.streamConfig.getPersistGamepadsAfterDisconnect() ? 1 : 0) +
                MoonBridge.getLaunchUrlQueryParameters() +
                "&uniqueid=0123456789ABCDEF" +
                NvHTTP.vipleStreamQuery(ctx) +  // §STREAM-ID
                (RelayTunnelPeers.validId(ctx.relayTcpPeerUuid)
                        ? "&" + RelayTunnelPeers.PARAM_NAME + "=" + ctx.relayTcpPeerUuid
                        : "") +
                FlatFrucLaunch.query(asksFlatFruc(ctx), ctx.streamConfig.getFrucServerAssistCodec(),
                        ctx.streamConfig.getFrucServerAssistRatio()) +
                (quicDupAsked(ctx) ? "&quicDup=1&quicDupInput=1" : "") // §Q-DUP、§Q-DUP-INPUT
                + (quicPunchAsked(ctx) ? "&quicPunch=1" : "") // §Q-PUNCH
                + (clientCursorAsked(ctx) ? "&clientCursor=1" : ""); // §CLIENT-CURSOR
    }

    private static String bytesToHex(byte[] bytes) {
        char[] hexChars = new char[bytes.length * 2];
        final char[] hexArray = "0123456789ABCDEF".toCharArray();
        for (int j = 0; j < bytes.length; j++) {
            int v = bytes[j] & 0xFF;
            hexChars[j * 2] = hexArray[v >>> 4];
            hexChars[j * 2 + 1] = hexArray[v & 0x0F];
        }
        return new String(hexChars);
    }

    // Simple XML tag extraction for relay responses (avoids needing package-private NvHTTP.getXmlString)
    private static String extractXmlTag(String xml, String tagName) {
        if (xml == null) return null;
        String openTag = "<" + tagName + ">";
        String closeTag = "</" + tagName + ">";
        int start = xml.indexOf(openTag);
        if (start < 0) return null;
        start += openTag.length();
        int end = xml.indexOf(closeTag, start);
        if (end < 0) return null;
        return xml.substring(start, end);
    }

    // §REVIEW-1104：判斷連線目標是否為 loopback、RFC1918 私網、link-local 或 100.64.0.0/10 (CGNAT)
    private static boolean isPrivateOrLoopbackAddress(String addressStr) {
        if (addressStr == null || addressStr.isEmpty()) {
            return false;
        }
        try {
            InetAddress addr = InetAddress.getByName(addressStr);
            if (addr.isLoopbackAddress() || addr.isSiteLocalAddress() || addr.isLinkLocalAddress()) {
                return true;
            }
            byte[] bytes = addr.getAddress();
            if (bytes.length == 4) {
                // 100.64.0.0/10 (CGNAT RFC 6598: 100.64.0.0 ~ 100.127.255.255)
                int b0 = bytes[0] & 0xFF;
                int b1 = bytes[1] & 0xFF;
                if (b0 == 100 && ((b1 & 0xC0) == 64)) {
                    return true;
                }
            } else if (bytes.length == 16) {
                // IPv6 Unique Local Address (fc00::/7, RFC 4193)
                if (((bytes[0] & 0xFF) & 0xFE) == 0xFC) {
                    return true;
                }
            }
        } catch (Exception ignored) {
        }
        return false;
    }

    // §PERF-1113 A22：Tailscale 的位址（IPv4 100.64.0.0/10、IPv6 fd7a:115c:a1e0::/48）
    private static boolean isTailscaleAddress(String addressStr) {
        if (addressStr == null || addressStr.isEmpty()) {
            return false;
        }
        try {
            byte[] bytes = InetAddress.getByName(addressStr).getAddress();
            if (bytes.length == 4) {
                return (bytes[0] & 0xFF) == 100 && (bytes[1] & 0xC0) == 0x40;
            } else if (bytes.length == 16) {
                return (bytes[0] & 0xFF) == 0xFD && (bytes[1] & 0xFF) == 0x7A
                        && (bytes[2] & 0xFF) == 0x11 && (bytes[3] & 0xFF) == 0x5C
                        && (bytes[4] & 0xFF) == 0xA1 && (bytes[5] & 0xFF) == 0xE0;
            }
        } catch (Exception ignored) {
        }
        return false;
    }

    // §PERF-1113 A22：走 VPN 時影像封包預設 1024，那是「不知道這條 VPN 的 MTU」時的保守值。Tailscale 兩端的 MTU
    // 固定 1280，可以用 1184（IPv4 封包 1228 B、IPv6 1248 B；common-c 對遠端 IPv6 用的也是這個值），同碼率下
    // 每秒少約一成的封包。下面的條件缺一個就回 0（呼叫端維持 1024）：
    //   - 目前的網路是 VPN，主機位址是 Tailscale 的位址
    //   - VPN 介面的 MTU ≥ 1280（讀不到＝不知道，也回 0）
    //   - 沒有走 relay、沒有開 MP-QUIC（QUIC 的 datagram 上限另外算）、使用者設定的封包大小沒有比 1184 小
    private int tailscaleVideoPacketSize() {
        final int tailscalePacketSize = 1184;
        try {
            ConnectivityManager connMgr = (ConnectivityManager) appContext.getSystemService(Context.CONNECTIVITY_SERVICE);
            if (connMgr == null) {
                return 0;
            }
            Network activeNetwork = connMgr.getActiveNetwork();
            if (activeNetwork == null) {
                return 0;
            }
            NetworkCapabilities netCaps = connMgr.getNetworkCapabilities(activeNetwork);
            if (netCaps == null || !netCaps.hasTransport(NetworkCapabilities.TRANSPORT_VPN)) {
                // 不是 VPN（行動網路等）：原本的 1024 另有理由，不動也不印
                return 0;
            }

            int size = 0;
            int mtu = 0;
            String reason;
            if (!isTailscaleAddress(context.serverAddress.address)) {
                reason = "VPN with unknown MTU";
            }
            else {
                LinkProperties linkProperties = connMgr.getLinkProperties(activeNetwork);
                String ifName = linkProperties != null ? linkProperties.getInterfaceName() : null;
                java.net.NetworkInterface nif = ifName != null ? java.net.NetworkInterface.getByName(ifName) : null;
                mtu = nif != null ? nif.getMTU() : 0;
                if (mtu <= 0) {
                    mtu = 0;
                    reason = "Tailscale host, interface MTU unknown";
                }
                else if (mtu < 1280) {
                    reason = "Tailscale host, interface MTU below 1280";
                }
                else if (usedRelay || relayTunnel != null) {
                    reason = "Tailscale host, relay in use";
                }
                else if (context.streamConfig.getMpQuicEnabled()) {
                    reason = "Tailscale host, MP-QUIC enabled";
                }
                else if (context.streamConfig.getMaxPacketSize() < tailscalePacketSize) {
                    reason = "Tailscale host, packet size setting below 1184";
                }
                else {
                    size = tailscalePacketSize;
                    reason = "Tailscale host, interface MTU at least 1280";
                }
            }
            LimeLog.info("[VIPLE-PKTSIZE] video packet size " + (size > 0 ? size : 1024) + " over VPN ("
                    + reason + "; host " + context.serverAddress.address + ", interface MTU " + mtu + ")");
            return size;
        } catch (Exception e) {
            LimeLog.warning("[VIPLE-PKTSIZE] could not check the VPN interface, keeping 1024: " + e.getMessage());
            return 0;
        }
    }

    public void start(final AudioRenderer audioRenderer, final VideoDecoderRenderer videoDecoderRenderer, final NvConnectionListener connectionListener)
    {
        synchronized (releaseLock) {
            startThreadActive = true;
        }
        new Thread(new Runnable() {
            public void run() {
                try {
                    runStart();
                } finally {
                    hostPunch.stop();  // §TS-PUNCH：場次建立、開場失敗或離開，都不再叫
                    finishStartThread();
                }
            }

            private void runStart() {
                context.connListener = connectionListener;
                context.videoCapabilities = videoDecoderRenderer.getCapabilities();

                String appName = context.streamConfig.getApp().getAppName();

                context.connListener.stageStarting(appName);

                // §RELEASE-GATE：連線中對話框已經在畫面上。主機分不出 /cancel 是哪一場的，上一場的要先送完。
                if (!waitForPreviousRelease()) {
                    return;
                }

                // §TS-PUNCH：主機位址是 Tailscale（100.64.0.0/10 或 fd7a:115c:a1e0::/48）時，
                // 開場（/serverinfo、/launch）的同時在背景請主機先打一輪洞；不等結果、不影響開場。
                hostPunch.start();

                try {
                    if (!startAppOrTakeOver()) {
                        context.connListener.stageFailed(appName, 0, 0);
                        return;
                    }
                    // §CLIENT-CURSOR：協商結果先通知，LiStartConnection 之後的 0x5516 才接得上
                    context.connListener.clientCursorNegotiated(context.clientCursor);
                    // 主機在 /launch 的回覆裡拒絕補幀（直連與中繼都在這裡看）
                    if (plansInterpolation() && !FlatMvStore.negotiated) {
                        dropInterpolation(FrucSession.Reason.HostRefused);
                    }
                    context.connListener.stageComplete(appName);
                } catch (HostHttpResponseException e) {
                    e.printStackTrace();
                    // §LOGFIX-1215 LD-010：匿名 log 裡使用者只看到「Desktop failed: 403／503」，host 給的原因沒到畫面上。
                    // 原因來自網路，先清理（去控制字元、限長）再交給 UI；log 那一行另外遮掉別台裝置的名稱。
                    // displayMessage 照舊要送：Game 的 §CONSOLE-LOGIN 靠它認 NEEDS_LOGIN。
                    LimeLog.severe(LaunchFailure.logLine(e.getErrorCode(), e.getErrorMessage()));
                    context.connListener.launchRejected(e.getErrorCode(),
                            LaunchFailure.cleanReason(e.getErrorMessage()));
                    context.connListener.displayMessage(e.getMessage());
                    context.connListener.stageFailed(appName, 0, e.getErrorCode());
                    return;
                } catch (XmlPullParserException | IOException e) {
                    e.printStackTrace();
                    context.connListener.displayMessage(e.getMessage());
                    context.connListener.stageFailed(appName, MoonBridge.ML_PORT_FLAG_TCP_47984 | MoonBridge.ML_PORT_FLAG_TCP_47989, 0);
                    return;
                } catch (RuntimeException e) {
                    // §REVIEW-1215 R040：XML／欄位解析若還有未預期的 unchecked 例外，原本會讓這條執行緒
                    // 直接結束，UI 永遠停在「連線中」。至少要把失敗回報給 Game／VrStreamActivity。
                    e.printStackTrace();
                    if (e.getMessage() != null) {
                        context.connListener.displayMessage(e.getMessage());
                    }
                    context.connListener.stageFailed(appName, 0, 0);
                    return;
                }

                ByteBuffer ib = ByteBuffer.allocate(16);
                ib.putInt(context.riKeyId);

                // Acquire the connection semaphore to ensure we only have one
                // connection going at once.
                try {
                    connectionAllowed.acquire();
                } catch (InterruptedException e) {
                    context.connListener.displayMessage(e.getMessage());
                    context.connListener.stageFailed(appName, 0, 0);
                    return;
                }
                holdsConnectionPermit.set(true);
                // §REVIEW-1215 R040：取得 permit 之後的準備工作（setupBridge、打洞、JNI）若丟未預期的
                // RuntimeException，原本 permit 不會釋放、全域 bridge 也沒人拆；外層統一收尾並回報失敗。
                try {
                // §REVIEW-1104：連線還在準備時使用者就離開了（stop() 已跑過）：不要再建立連線，自己把 permit 還回去
                if (stopRequested) {
                    // §REVIEW-1215 R040：relay 的隧道是 startApp() 階段就建立好的。這裡直接返回前要先收掉，
                    // 不然 stop() 當時看到的 relayTunnel 還是 null，WebSocket 與 socket 會永遠留著。
                    if (relayTunnel != null) {
                        relayTunnel.stopTunnel();
                        relayTunnel = null;
                    }
                    if (holdsConnectionPermit.compareAndSet(true, false)) {
                        connectionAllowed.release();
                    }
                    // §REVIEW-1111：走到這裡代表 /launch 已經成功、遊戲已經在 host 上開起來了。離開時送的那一次 /cancel
                    // 比 /launch 早到（那時 host 上還沒有東西可關），所以這裡要再送一次，不然遊戲會留在 host 上
                    // 佔著約 60 秒，別的裝置這段時間連不進去。
                    final SessionReleaseGate.Ticket ticket;
                    synchronized (releaseLock) {
                        ticket = lateCancelTicket;
                    }
                    if (cancelsViaRelay()) {
                        LimeLog.info("Left while the app was still launching: sending /cancel via the relay");
                        cancelViaRelay(ticket);
                        return;
                    }
                    if (!mayStillCancel(ticket)) {
                        return;
                    }
                    try {
                        new NvHTTP(context.serverAddress, context.httpsPort, uniqueId, context.serverCert, cryptoProvider).quitApp();
                        LimeLog.info("Left while the app was still launching: sent /cancel after the launch finished");
                    } catch (Exception e) {
                        LimeLog.warning("Could not cancel the app that finished launching after we left: " + e.getMessage());
                    }
                    return;
                }

                // Moonlight-core is not thread-safe with respect to connection start and stop, so
                // we must not invoke that functionality in parallel.
                synchronized (MoonBridge.class) {
                    // §REVIEW-1207：上面檢查 stopRequested 之後到這裡之間（STUN、relay 準備）stop() 可能整個跑完了：
                    // 它的 stopConnection 那時沒東西可停、permit 也還了，這裡再建連線就沒人會關。stop() 也拿
                    // MoonBridge.class，所以在鎖內再看一次：沒看到旗標＝stop 的停止一定排在 startConnection 之後。
                    if (stopRequested) {
                        if (relayTunnel != null) {
                            relayTunnel.stopTunnel();
                            relayTunnel = null;
                        }
                        if (holdsConnectionPermit.compareAndSet(true, false)) {
                            connectionAllowed.release();
                        }
                        // §REVIEW-1215 R040：跟上面取得 permit 後的分支一樣，/launch 已在 host 上完成，
                        // 這裡只拆本機不送 /cancel 的話遊戲會留在 host 上佔 session。
                        cancelLaunchedAppInBackground();
                        LimeLog.info("Left before the stream connection started; not connecting");
                        return;
                    }
                    MoonBridge.setupBridge(videoDecoderRenderer, audioRenderer, connectionListener);

                    // VipleStream: if ComputerManagerService didn't pre-populate stunAddress
                    // (happens when LAN direct connect succeeds and the fallback branch never
                    // runs), do an on-demand relay lookup so hole punch can still be attempted.
                    // §PUNCH-LOOKUP（2026-12-28）：直連私有位址時下面不會打洞，就不要問：原本設了 relay 的人每次在區網開場
                    // 都多等這一次（relay 連不上時最多 5 秒）。走 relay 時 UDP 要靠這個位址，照問
                    boolean stunAddressUseful = relayTunnel != null || !isPrivateOrLoopbackAddress(context.serverAddress.address);
                    if (stunAddressUseful && (context.stunAddress == null || context.stunAddress.isEmpty())
                            && context.relayUrl != null && !context.relayUrl.isEmpty()
                            && context.serverUuid != null) {
                        LimeLog.info("[VIPLE-NAT] stunAddress empty — on-demand relay lookup");
                        try {
                            com.limelight.relay.RelayClient.LookupResult r =
                                    com.limelight.relay.RelayClient.lookup(context.relayUrl,
                                            context.relayPsk, context.serverUuid, 5000);
                            if (r != null && r.success && r.stunIp != null) {
                                context.stunAddress = r.stunIp;
                                context.stunPunchPort = r.stunPort;  // §REVIEW-1104
                                // §REVIEW-1104：走 relay 時 lookup 得到 stunIp 後，將 UDP serverAddress 更新為該位址
                                if (relayTunnel != null) {
                                    context.serverAddress = new ComputerDetails.AddressTuple(r.stunIp, context.serverAddress.port);
                                }
                                LimeLog.info("[VIPLE-NAT] Relay lookup OK: stunAddress="
                                        + r.stunIp);
            
                            } else {
                                LimeLog.warning("[VIPLE-NAT] Relay lookup returned no stunIp");
                            }
                        } catch (Exception e) {
                            LimeLog.warning("[VIPLE-NAT] Relay lookup failed: "
                                    + e.getMessage());
                        }
                    }

                    // §REVIEW-1104：relay 連線且無 STUN 位址又無 UDP relay 時直接中止，避免 UDP 打向 loopback
                    if (relayTunnel != null && (context.stunAddress == null || context.stunAddress.isEmpty())) {
                        LimeLog.severe("[VIPLE-NAT] Relay connection has no STUN address and no UDP relay; aborting");
                        context.connListener.displayMessage(appContext.getString(R.string.conn_relay_requires_stun));
                        context.connListener.stageFailed(appName, MoonBridge.ML_PORT_FLAG_UDP_47998 | MoonBridge.ML_PORT_FLAG_UDP_47999, 0);
                        relayTunnel.stopTunnel();
                        relayTunnel = null;
                        if (holdsConnectionPermit.compareAndSet(true, false)) {
                            connectionAllowed.release();
                        }
                        // §REVIEW-1215 R040：不修——這一支是連線失敗而不是使用者離開，不送 /cancel；送了會把使用者接續中的遊戲關掉。
                        return;
                    }

                    // VipleStream: NAT hole punch before LiStartConnection so ENet control
                    // socket reuses the bound local port. Best-effort — failure is non-fatal.
                    // §REVIEW-1104：連線目標為私網、loopback 或 CGNAT (100.64.0.0/10) 時跳過打洞，避免無謂等待 3 秒超時
                    if (isPrivateOrLoopbackAddress(context.serverAddress.address)) {
                        LimeLog.info("[VIPLE-NAT] Skipping hole punch: direct private address "
                                + context.serverAddress.address);
                    } else
                    if (context.stunAddress != null && !context.stunAddress.isEmpty()
                            && context.serverUuid != null) {
                        // §REVIEW-1104（使用者決策 B）：有 STUN 回報的實際埠就打它（NAT 換埠時 +10 會打錯）；舊版 server 沒給才 +10
                        int controlPort = context.stunPunchPort != 0 ? context.stunPunchPort : context.serverAddress.port + 10;
                        byte[] srvU = new byte[16];
                        byte[] srvSrc = context.serverUuid.getBytes(java.nio.charset.StandardCharsets.UTF_8);
                        System.arraycopy(srvSrc, 0, srvU, 0, Math.min(16, srvSrc.length));
                        byte[] cliU = new byte[16]; // placeholder — server intercept doesn't verify
                        LimeLog.info("[VIPLE-NAT] Attempting hole punch to "
                                + context.stunAddress + ":" + controlPort);
                        int punchResult = MoonBridge.holePunch(context.stunAddress, controlPort,
                                srvU, cliU, 3000);
                        if (punchResult == 0) {
                            LimeLog.info("[VIPLE-NAT] Hole punch succeeded!");
        
                        } else {
                            LimeLog.warning("[VIPLE-NAT] Hole punch failed (" + punchResult
                                    + "), proceeding with direct connection");
                        }
                        LimeLog.info("[VIPLE-NAT] LocalControlPort = "
                                + MoonBridge.getLocalControlPort());
                    }

                    // §QUEST-VR：沒有談成的 session 時 vrFlags 是 0，下面 QUIC 的條件與改動前相同。
                    int vrFlags = 0;
                    if (context.streamConfig.getVrLaunch() != null && context.vrSession != null && context.vrSession.valid) {
                        vrFlags = context.vrSession.toVrFlags();
                        videoDecoderRenderer.setVrSession(true);
                    }

                    // VipleStream §Q: inject network interfaces before starting
                    // so QUIC multipath can create subflows for WiFi + Cellular.
                    // §QUEST-VR：VR 不走 QUIC 視訊，所以不進這個區塊（ticket、行動網路待命都是 QUIC）。
                    if (context.streamConfig.getMpQuicEnabled() && vrFlags == 0) {
                        try {
                            ConnectivityManager cm = (ConnectivityManager)
                                    appContext.getSystemService(Context.CONNECTIVITY_SERVICE);
                            if (cm != null) {
                                injectNetInterfaces(cm);
                                // §REVIEW-1104：開了多路徑＝要更流暢：讓行動網路保持待命並監看網路變動
                                if (!stopRequested) {
                                    startMultipathNetworkWatch(cm);
                                }
                            }
                        } catch (Exception e) {
                            LimeLog.warning("[VIPLE-MPQUIC] Failed to enumerate interfaces: " + e.getMessage());
                        }

                        // §5f: per-user 0-RTT ticket cache (sandboxed app storage).
                        // picoquic keys tickets by SNI so a single file handles all servers.
                        try {
                            java.io.File ticketDir = appContext.getFilesDir();
                            if (ticketDir != null) {
                                String ticketPath = ticketDir.getAbsolutePath() + "/quic-tickets.bin";
                                MoonBridge.setQuicTicketStorePath(ticketPath);
                                LimeLog.info("[VIPLE-MPQUIC] Ticket store: " + ticketPath);
                            } else {
            
                                MoonBridge.setQuicTicketStorePath(null);
                            }
                        } catch (Exception e) {
                            LimeLog.warning("[VIPLE-MPQUIC] Ticket store unavailable: " + e.getMessage());
                            MoonBridge.setQuicTicketStorePath(null);
                        }
                    }
                    else if ((vrFlags & VrSessionInfo.SF_MULTILINK) != 0) {
                        // §QUEST-VR：Android 的網卡清單只有這次注入。不開 QUIC 的 ticket，也不要求行動網路待命。
                        try {
                            ConnectivityManager cm = (ConnectivityManager)
                                    appContext.getSystemService(Context.CONNECTIVITY_SERVICE);
                            if (cm != null) {
                                injectNetInterfaces(cm);
                            }
                        } catch (Exception e) {
                            LimeLog.warning("[VIPLE-VR-LINK] Failed to enumerate interfaces: " + e.getMessage());
                        }
                    }

                    // §PERF-1113 A22：自動判定成遠端（VPN）而用了 1024 的保守值時，確定是 Tailscale 就改 1184。
                    // 放在這裡而不是 startApp()：要等 /launch 做完才知道有沒有改走 relay
                    if (context.streamConfig.getRemote() == StreamConfiguration.STREAM_CFG_AUTO
                            && context.negotiatedRemoteStreaming == StreamConfiguration.STREAM_CFG_REMOTE
                            && context.negotiatedPacketSize == 1024) {
                        int tailscaleSize = tailscaleVideoPacketSize();
                        if (tailscaleSize > 0) {
                            context.negotiatedPacketSize = tailscaleSize;
                        }
                    }

                    // §LAT-2D：host 宣告支援時，相對滑鼠改送累計位移封包（不等 ACK、每筆送兩份），
                    // 影像方向塞車時游標不會跟著卡。common-c 的開關是行程內的靜態值，每一場都要明確設一次。
                    boolean relMouseCumulative = RelativeMousePolicy.useCumulativePackets(context.serverVipleStreamInput);
                    MoonBridge.setRelativeMouseCumulative(relMouseCumulative);

                    // §REVIEW-1213 H4：host 的 QUIC 憑證指紋（舊 host 沒有＝null，不驗證）。每一場都要設一次
                    MoonBridge.setQuicPeerCertSha256(context.quicCertSha256);
                    // §Q-DUP：協商結果（host 回 <VipleStreamQuicDup>1 才 true）。每一場都要設一次，開或關。
                    MoonBridge.setQuicDup(context.quicDup);
                    // §Q-DUP-INPUT：輸入去重的協商結果，每一場也設一次（開或關）
                    MoonBridge.setQuicDupInput(context.quicDupInput);
                    // §Q-PUNCH：打洞的協商結果，每一場也設一次（開或關）
                    MoonBridge.setQuicPunch(context.quicPunch);
                    // §CLIENT-CURSOR：協商結果傳進 native，每一場都設一次（VR 場次 context 裡是 false）
                    MoonBridge.setClientCursor(context.clientCursor);
                    // §CELL-CAP：行動網路每場上限（MB 設定換成位元組；0＝不限）。每一場都要設一次。
                    {
                        int capMb = context.streamConfig.getMeteredCapMb();
                        MoonBridge.setQuicMeteredCapBytes(capMb <= 0 ? 0L : capMb * 1000000L);
                    }
                    LimeLog.info("[VIPLE-INPUT] relative mouse: " + (relMouseCumulative ? "cumulative packets" : "legacy reliable packets")
                            + " (host VipleStreamInput=" + context.serverVipleStreamInput + ")");

                    int ret = MoonBridge.startConnection(context.serverAddress.address,
                            context.serverAppVersion, context.serverGfeVersion, context.rtspSessionUrl,
                            context.serverCodecModeSupport,
                            context.negotiatedWidth, context.negotiatedHeight,
                            context.streamConfig.getRefreshRate(), context.streamConfig.getBitrate(),
                            context.negotiatedPacketSize, context.negotiatedRemoteStreaming,
                            context.streamConfig.getAudioConfiguration().toInt(),
                            context.streamConfig.getSupportedVideoFormats(),
                            context.streamConfig.getClientRefreshRateX100(),
                            context.riKey.getEncoded(), ib.array(),
                            context.videoCapabilities,
                            context.streamConfig.getColorSpace(),
                            context.streamConfig.getColorRange(),
                            vrFlags == 0 && context.streamConfig.getMpQuicEnabled(),
                            context.streamConfig.getMpQuicScheduler(),
                            context.streamConfig.getMpQuicPort(),
                            context.streamConfig.getAutoAdjustBitrate(),
                            vrFlags);
                    if (ret != 0) {
                        // §REVIEW-1104：startConnection 失敗時及時關閉 relay tunnel，避免洩漏 WebSocket 連線
                        if (relayTunnel != null) {
                            relayTunnel.stopTunnel();
                            relayTunnel = null;
                        }
                        // LiStartConnection() failed, so the caller is not expected
                        // to stop the connection themselves. We need to release their
                        // semaphore count for them.
                        if (holdsConnectionPermit.compareAndSet(true, false)) {  // §REVIEW-1104
                            connectionAllowed.release();
                        }
                        // §REVIEW-1223 R8：參數檢查沒過的那幾條路，native 不會回報 stageFailed，畫面會一直停在
                        // 「連線中」。沒有人回報過、使用者也還沒離開時，在這裡補報一次。
                        if (!MoonBridge.wasStageFailureReported() && !stopRequested) {
                            LimeLog.severe("Connection setup was rejected before the first stage: " + ret);
                            context.connListener.stageFailed(appName, 0, ret);
                        }
                        return;
                    }
                }
                } catch (RuntimeException e) {
                    // §REVIEW-1215 R040：取得 permit 後的未預期例外，統一走 stop() 拆掉已建立的部分
                    // （bridge、multipath callback、relay tunnel）並釋放 permit，再回報失敗。
                    e.printStackTrace();
                    try {
                        stop();
                    } catch (RuntimeException cleanupError) {
                        LimeLog.warning("Cleanup after connection failure also failed: " + cleanupError.getMessage());
                    }
                    if (e.getMessage() != null) {
                        context.connListener.displayMessage(e.getMessage());
                    }
                    context.connListener.stageFailed(appName, 0, 0);
                }
            }
        }).start();
    }
    
    private volatile Runnable relativeMoveHook;

    /** §CLIENT-CURSOR：每次送出相對位移時呼叫（任何執行緒）；要很快，不可碰 UI。 */
    public void setRelativeMoveHook(Runnable hook) {
        relativeMoveHook = hook;
    }

    private void onRelativeMove() {
        Runnable hook = relativeMoveHook;
        if (hook != null) {
            hook.run();
        }
    }

    public void sendMouseMove(final short deltaX, final short deltaY)
    {
        onRelativeMove();
        if (!isMonkey) {
            MoonBridge.sendMouseMove(deltaX, deltaY);
        }
    }

    public void sendMousePosition(short x, short y, short referenceWidth, short referenceHeight)
    {
        if (!isMonkey) {
            MoonBridge.sendMousePosition(x, y, referenceWidth, referenceHeight);
        }
    }

    // §CLIENT-CURSOR：告訴主機影像裡要不要畫游標（true＝本機指標已在顯示）。回 native 的結果（0＝已送出）。
    public int sendClientCursorDraw(boolean clientDraws)
    {
        if (!isMonkey) {
            return MoonBridge.sendClientCursorDraw(clientDraws);
        }
        return -1;
    }

    public void sendMouseMoveAsMousePosition(short deltaX, short deltaY, short referenceWidth, short referenceHeight)
    {
        onRelativeMove();
        if (!isMonkey) {
            MoonBridge.sendMouseMoveAsMousePosition(deltaX, deltaY, referenceWidth, referenceHeight);
        }
    }

    public void sendMouseButtonDown(final byte mouseButton)
    {
        if (!isMonkey) {
            MoonBridge.sendMouseButton(MouseButtonPacket.PRESS_EVENT, mouseButton);
        }
    }
    
    public void sendMouseButtonUp(final byte mouseButton)
    {
        if (!isMonkey) {
            MoonBridge.sendMouseButton(MouseButtonPacket.RELEASE_EVENT, mouseButton);
        }
    }
    
    public void sendControllerInput(final short controllerNumber,
            final short activeGamepadMask, final int buttonFlags,
            final byte leftTrigger, final byte rightTrigger,
            final short leftStickX, final short leftStickY,
            final short rightStickX, final short rightStickY)
    {
        if (!isMonkey) {
            MoonBridge.sendMultiControllerInput(controllerNumber, activeGamepadMask, buttonFlags,
                    leftTrigger, rightTrigger, leftStickX, leftStickY, rightStickX, rightStickY);
        }
    }

    public void sendKeyboardInput(final short keyMap, final byte keyDirection, final byte modifier, final byte flags) {
        if (!isMonkey) {
            MoonBridge.sendKeyboardInput(keyMap, keyDirection, modifier, flags);
        }
    }
    
    public void sendMouseScroll(final byte scrollClicks) {
        if (!isMonkey) {
            MoonBridge.sendMouseHighResScroll((short)(scrollClicks * 120)); // WHEEL_DELTA
        }
    }

    public void sendMouseHScroll(final byte scrollClicks) {
        if (!isMonkey) {
            MoonBridge.sendMouseHighResHScroll((short)(scrollClicks * 120)); // WHEEL_DELTA
        }
    }

    public void sendMouseHighResScroll(final short scrollAmount) {
        if (!isMonkey) {
            MoonBridge.sendMouseHighResScroll(scrollAmount);
        }
    }

    public void sendMouseHighResHScroll(final short scrollAmount) {
        if (!isMonkey) {
            MoonBridge.sendMouseHighResHScroll(scrollAmount);
        }
    }

    public int sendTouchEvent(byte eventType, int pointerId, float x, float y, float pressureOrDistance,
                              float contactAreaMajor, float contactAreaMinor, short rotation) {
        if (!isMonkey) {
            return MoonBridge.sendTouchEvent(eventType, pointerId, x, y, pressureOrDistance,
                    contactAreaMajor, contactAreaMinor, rotation);
        }
        else {
            return MoonBridge.LI_ERR_UNSUPPORTED;
        }
    }

    public int sendPenEvent(byte eventType, byte toolType, byte penButtons, float x, float y,
                            float pressureOrDistance, float contactAreaMajor, float contactAreaMinor,
                            short rotation, byte tilt) {
        if (!isMonkey) {
            return MoonBridge.sendPenEvent(eventType, toolType, penButtons, x, y, pressureOrDistance,
                    contactAreaMajor, contactAreaMinor, rotation, tilt);
        }
        else {
            return MoonBridge.LI_ERR_UNSUPPORTED;
        }
    }

    public int sendControllerArrivalEvent(byte controllerNumber, short activeGamepadMask, byte type,
                                          int supportedButtonFlags, short capabilities) {
        return MoonBridge.sendControllerArrivalEvent(controllerNumber, activeGamepadMask, type, supportedButtonFlags, capabilities);
    }

    public int sendControllerTouchEvent(byte controllerNumber, byte eventType, int pointerId,
                                        float x, float y, float pressure) {
        if (!isMonkey) {
            return MoonBridge.sendControllerTouchEvent(controllerNumber, eventType, pointerId, x, y, pressure);
        }
        else {
            return MoonBridge.LI_ERR_UNSUPPORTED;
        }
    }

    public int sendControllerMotionEvent(byte controllerNumber, byte motionType,
                                         float x, float y, float z) {
        if (!isMonkey) {
            return MoonBridge.sendControllerMotionEvent(controllerNumber, motionType, x, y, z);
        }
        else {
            return MoonBridge.LI_ERR_UNSUPPORTED;
        }
    }

    public void sendControllerBatteryEvent(byte controllerNumber, byte batteryState, byte batteryPercentage) {
        MoonBridge.sendControllerBatteryEvent(controllerNumber, batteryState, batteryPercentage);
    }

    public void sendUtf8Text(final String text) {
        if (!isMonkey) {
            MoonBridge.sendUtf8Text(text);
        }
    }

    public static String findExternalAddressForMdns(String stunHostname, int stunPort) {
        return MoonBridge.findExternalAddressIP4(stunHostname, stunPort);
    }
}
