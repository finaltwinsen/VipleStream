package com.limelight.computers;

import java.io.IOException;
import java.io.OutputStream;
import java.io.StringReader;
import java.net.Inet4Address;
import java.net.InetAddress;
import java.net.InetSocketAddress;
import java.net.Socket;
import java.net.UnknownHostException;
import java.security.cert.CertificateEncodingException;
import java.security.cert.X509Certificate;
import java.util.ArrayList;
import java.util.Arrays;
import java.util.HashSet;
import java.util.LinkedList;
import java.util.List;
import java.util.concurrent.atomic.AtomicInteger;
import java.util.concurrent.locks.Lock;
import java.util.concurrent.locks.ReentrantLock;

import com.limelight.LimeLog;
import com.limelight.binding.PlatformBinding;
import com.limelight.discovery.DiscoveryService;
import com.limelight.nvstream.NvConnection;
import com.limelight.nvstream.http.ComputerDetails;
import com.limelight.nvstream.http.HostHttpResponseException;
import com.limelight.nvstream.http.NvApp;
import com.limelight.nvstream.http.NvHTTP;
import com.limelight.nvstream.http.PairingManager;
import com.limelight.nvstream.mdns.MdnsComputer;
import com.limelight.nvstream.mdns.MdnsDiscoveryListener;
import com.limelight.preferences.PreferenceConfiguration;
import com.limelight.relay.RelayClient;
import com.limelight.utils.CacheHelper;
import com.limelight.utils.NetHelper;
import com.limelight.utils.ServerHelper;

import android.app.Service;
import android.content.ComponentName;
import android.content.Context;
import android.content.Intent;
import android.content.ServiceConnection;
import android.net.ConnectivityManager;
import android.net.Network;
import android.net.NetworkCapabilities;
import android.os.Binder;
import android.os.Build;
import android.os.IBinder;
import android.os.Looper;
import android.os.SystemClock;

import org.xmlpull.v1.XmlPullParserException;

public class ComputerManagerService extends Service {
    private static final int SERVERINFO_POLLING_PERIOD_MS = 1500;
    private static final int APPLIST_POLLING_PERIOD_MS = 30000;
    private static final int APPLIST_FAILED_POLLING_RETRY_MS = 2000;
    private static final int MDNS_QUERY_PERIOD_MS = 1000;
    private static final int OFFLINE_POLL_TRIES = 3;
    private static final int INITIAL_POLL_TRIES = 2;
    private static final int EMPTY_LIST_THRESHOLD = 3;
    private static final int POLL_DATA_TTL_MS = 30000;
    // §LAN-PREF：跟 Qt 一樣，15 秒最多探一次，每次 TCP 400 ms。
    private static final int LAN_PROBE_INTERVAL_MS = 15000;
    private static final int LAN_PROBE_TIMEOUT_MS = 400;

    private final ComputerManagerBinder binder = new ComputerManagerBinder();

    private ComputerDatabaseManager dbManager;
    private final AtomicInteger dbRefCount = new AtomicInteger(0);

    private IdentityManager idManager;
    private final LinkedList<PollingTuple> pollingTuples = new LinkedList<>();
    private ComputerManagerListener listener = null;
    private final AtomicInteger activePolls = new AtomicInteger(0);
    private boolean pollingActive = false;
    private final Lock defaultNetworkLock = new ReentrantLock();

    private ConnectivityManager.NetworkCallback networkCallback;

    private DiscoveryService.DiscoveryBinder discoveryBinder;
    private final ServiceConnection discoveryServiceConnection = new ServiceConnection() {
        public void onServiceConnected(ComponentName className, IBinder binder) {
            synchronized (discoveryServiceConnection) {
                DiscoveryService.DiscoveryBinder privateBinder = ((DiscoveryService.DiscoveryBinder)binder);

                // Set us as the event listener
                privateBinder.setListener(createDiscoveryListener());

                // Signal a possible waiter that we're all setup
                discoveryBinder = privateBinder;
                discoveryServiceConnection.notifyAll();
            }
        }

        public void onServiceDisconnected(ComponentName className) {
            discoveryBinder = null;
        }
    };

    // 資料庫的「讀出來合併再寫回」與「刪除」不可交錯，否則剛刪掉的主機會被進行中的輪詢寫回去
    private final Object dbWriteLock = new Object();

    // 憑證和釘選的不同，每台只記一次（uuid）
    private final java.util.Set<String> certMismatchLogged =
            java.util.Collections.synchronizedSet(new HashSet<String>());

    // §REVIEW-1223 U1：這一輪輪詢有位址用別的憑證回應（uuid）。各位址的輪詢執行緒寫、runPoll 讀
    private final java.util.Set<String> certMismatchSeen =
            java.util.Collections.synchronizedSet(new HashSet<String>());

    // Returns true if the details object was modified
    private boolean runPoll(ComputerDetails details, boolean newPc, int offlineCount) throws InterruptedException {
        if (!getLocalDatabaseReference()) {
            return false;
        }
        try {
            final int pollTriesBeforeOffline = details.state == ComputerDetails.State.UNKNOWN ?
                    INITIAL_POLL_TRIES : OFFLINE_POLL_TRIES;

            activePolls.incrementAndGet();

            // Poll the machine
            try {
                if (details.uuid != null) {
                    certMismatchSeen.remove(details.uuid);
                }
                if (pollComputer(details)) {
                    // §VR-LAUNCH：直連成功就不算 relay-only。
                    details.onlineViaRelay = false;
                    details.certMismatch = false;
                }
                else {
                    if (!newPc && offlineCount < pollTriesBeforeOffline) {
                        // Return without calling the listener
                        return false;
                    }

                    details.state = ComputerDetails.State.OFFLINE;
                    // §VR-LAUNCH：先清掉 relay 標記；下面 relay 成功會再設回 true。
                    details.onlineViaRelay = false;

                    // VipleStream: If all direct addresses failed, try relay
                    // §REVIEW-1223 U1：加入主機（newPc）時不走 relay：這時 details 裡還有剛才明文查到的欄位，直連沒有通過釘選憑證就不可以存
                    if (!newPc) {
                        PreferenceConfiguration prefs = PreferenceConfiguration.readPreferences(ComputerManagerService.this);
                        if (prefs.relayUrl != null && !prefs.relayUrl.isEmpty() && details.uuid != null) {
                            LimeLog.info("[VIPLE-NAT] Direct poll failed, trying relay for " + details.name);
                            RelayClient.LookupResult result = RelayClient.lookup(prefs.relayUrl, prefs.relayPsk, details.uuid, 5000);
                            if (result != null && result.success) {
                                // Server is on relay. Get serverinfo via HTTP proxy.
                                String serverInfoResp = RelayClient.httpProxy(prefs.relayUrl, prefs.relayPsk, details.uuid,
                                        "/serverinfo?uniqueid=0123456789ABCDEF", 8000,
                                        PlatformBinding.getCryptoProvider(ComputerManagerService.this));
                                if (serverInfoResp != null && !serverInfoResp.isEmpty()) {
                                    // Parse serverinfo but preserve cached pair state
                                    // (relay proxy can't present client TLS cert, so PairStatus is always 0)
                                    PairingManager.PairState cachedPairState = details.pairState;
                                    String cachedAppList = details.rawAppList;

                                    try {
                                        NvHTTP tempHttp = new NvHTTP(details.activeAddress != null ? details.activeAddress :
                                                new ComputerDetails.AddressTuple("127.0.0.1", 47989),
                                                details.httpsPort, idManager.getUniqueId(), details.serverCert,
                                                PlatformBinding.getCryptoProvider(ComputerManagerService.this));
                                        ComputerDetails relayDetails = tempHttp.getComputerDetails(serverInfoResp);

                                        if (relayDetails != null && details.uuid.equals(relayDetails.uuid)) {
                                            // Update fields but preserve security state
                                            // 名稱會存檔，relay 轉來的內容沒有經過配對憑證驗證，沿用原本的（桌面 §REVIEW-1213 M4 同一條規則）
                                            if (details.name == null || details.name.isEmpty()) {
                                                details.name = relayDetails.name;
                                            }
                                            details.adoptServerVersion(relayDetails);
                                            details.state = ComputerDetails.State.ONLINE;
                                            details.onlineViaRelay = true;
                                            details.serverCert = details.serverCert; // keep cached

                                            // Preserve pair state: relay shows unpaired, but we trust cache
                                            if (cachedPairState == PairingManager.PairState.PAIRED) {
                                                details.pairState = PairingManager.PairState.PAIRED;
                                            }
                                            if (cachedAppList != null && !cachedAppList.isEmpty()) {
                                                details.pairState = PairingManager.PairState.PAIRED;
                                            }
                                            // §REVIEW-1104（使用者決策 B）：上面兩個快取只在記憶體，冷啟動後就沒了。
                                            // 釘選的 serverCert 只在配對成功時寫入、而且存在資料庫，有它就視為已配對
                                            if (details.serverCert != null) {
                                                details.pairState = PairingManager.PairState.PAIRED;
                                            }

                                            // Store STUN info from relay lookup
                                            if (result.stunIp != null && !result.stunIp.isEmpty()) {
                                                details.stunAddress = result.stunIp;
                                                details.stunPunchPort = result.stunPort;  // §REVIEW-1104：打洞用 relay 回報的實際埠
                                            }
                                            if (relayDetails.stunAddress != null) {
                                                details.stunAddress = relayDetails.stunAddress;
                                            }
                                            details.stunNatType = result.natType;

                                            LimeLog.info("[VIPLE-NAT] " + details.name + " ONLINE via relay");
                                        }
                                    } catch (Exception e) {
                                        // Parsing failed but server is reachable via relay
                                        details.state = ComputerDetails.State.ONLINE;
                                        details.onlineViaRelay = true;
                                        // §REVIEW-1104（使用者決策 B）：有釘選憑證＝配對過，冷啟動也成立
                                        if (cachedPairState == PairingManager.PairState.PAIRED || details.serverCert != null) {
                                            details.pairState = PairingManager.PairState.PAIRED;
                                        }
                                        LimeLog.info("[VIPLE-NAT] " + details.name + " online via relay (parse failed: " + e.getMessage() + ")");
                                    }
                                }
                            }
                        }
                    }

                    // §REVIEW-1223 U1：憑證不符時照樣當成離線，但要讓介面說得出原因，不然主機重裝後使用者只看到「離線」
                    details.certMismatch = details.state == ComputerDetails.State.OFFLINE &&
                            details.uuid != null && details.serverCert != null &&  // 清掉釘選憑證之後，上一輪較晚回來的結果不算
                            certMismatchSeen.contains(details.uuid);
                }
            } finally {
                activePolls.decrementAndGet();
            }

            // If it's online, update our persistent state
            if (details.state == ComputerDetails.State.ONLINE) {
                ComputerDetails existingComputer;
                // §REVIEW-1223 U1：從讀出來到寫回要在同一把鎖裡（上游 moonlight-android 75abc7d4 修的同一個競態）
                synchronized (dbWriteLock) {
                    existingComputer = dbManager.getComputerByUUID(details.uuid);

                    // Check if it's in the database because it could have been
                    // removed after this was issued
                    if (!newPc && existingComputer == null) {
                        // It's gone
                        return false;
                    }

                    // If we already have an entry for this computer in the DB, we must
                    // combine the existing data with this new data (which may be partially available
                    // due to detecting the PC via mDNS) without the saved external address. If we
                    // write to the DB without doing this first, we can overwrite our existing data.
                    if (existingComputer != null) {
                        // existingComputer 是剛從資料庫讀出來的，這裡先記下「資料庫裡現在的值」。
                        // 位址要抄成值再比：update() 會原地改 remoteAddress.port。
                        String persistedBefore = persistedFieldsOf(existingComputer);
                        X509Certificate certBefore = existingComputer.serverCert;

                        existingComputer.update(details);

                        // 輪詢每 1.5 秒一輪、多半什麼都沒變；要存的欄位（名稱、位址、MAC、憑證）
                        // 有變才寫，否則每輪每台主機都是一次內容相同的 INSERT OR REPLACE。
                        if (!persistedBefore.equals(persistedFieldsOf(existingComputer)) ||
                                !sameCert(certBefore, existingComputer.serverCert)) {
                            dbManager.updateComputer(existingComputer);
                            // 靜置時不該一直出現；一直出現表示有欄位每輪在變
                            LimeLog.info("[VIPLE-PCLIST] saved " + existingComputer.name + " (persisted fields changed)");
                        }
                    }
                }
                if (existingComputer == null) {
                    try {
                        // If the active address is a site-local address (RFC 1918),
                        // then use STUN to populate the external address field if
                        // it's not set already.
                        if (details.remoteAddress == null) {
                            InetAddress addr = InetAddress.getByName(details.activeAddress.address);
                            if (addr.isSiteLocalAddress()) {
                                populateExternalAddress(details);
                            }
                        }
                    } catch (UnknownHostException ignored) {}

                    dbManager.updateComputer(details);
                }
            }

            // §REVIEW-1215 R038：listener 改由呼叫端在放開 networkLock 後通知，避免 networkLock→pollingTuples 的反向鎖序（見 createPollingThread）。
            return true;
        } finally {
            // §REVIEW-1215 R038：不論 poll 或 DB 更新路徑拋例外，都要釋放資料庫參照，否則 dbRefCount 永不歸零、DB 永遠不關。
            releaseLocalDatabaseReference();
        }
    }

    // ComputerDatabaseManager.updateComputer 會寫的欄位（憑證另外比）串成一個字串，
    // 用來判斷這一輪輪詢有沒有東西要存。AddressTuple 的字串含位址與埠。
    private static String persistedFieldsOf(ComputerDetails d) {
        StringBuilder lan = new StringBuilder();
        if (d.lanAddresses != null) {
            for (int i = 0; i < d.lanAddresses.size(); i++) {
                if (i > 0) {
                    lan.append(';');
                }
                lan.append(d.lanAddresses.get(i));
            }
        }
        return d.name + '\0' + d.localAddress + '\0' + d.remoteAddress + '\0' +
                d.manualAddress + '\0' + d.ipv6Address + '\0' + d.macAddress + '\0' + lan;
    }

    // 釘選的憑證有沒有變（比 DER 內容，不比物件）。編不出 DER 就當成有變，照舊寫入。
    private static boolean sameCert(X509Certificate a, X509Certificate b) {
        if (a == b) {
            return true;
        }
        if (a == null || b == null) {
            return false;
        }
        try {
            return Arrays.equals(a.getEncoded(), b.getEncoded());
        } catch (CertificateEncodingException e) {
            return false;
        }
    }

    private Thread createPollingThread(final PollingTuple tuple) {
        Thread t = new Thread() {
            @Override
            public void run() {

                int offlineCount = 0;
                while (!isInterrupted() && pollingActive && tuple.thread == this) {
                    try {
                        // Only allow one request to the machine at a time
                        boolean modified;
                        synchronized (tuple.networkLock) {
                            // Check if this poll has modified the details
                            modified = runPoll(tuple.computer, false, offlineCount);
                        }
                        if (!modified) {
                            LimeLog.warning(tuple.computer.name + " is offline (try " + offlineCount + ")");
                            offlineCount++;
                        } else {
                            tuple.lastSuccessfulPollMs = SystemClock.elapsedRealtime();
                            offlineCount = 0;
                            // §REVIEW-1215 R038：listener 不能在持有 networkLock 時回呼：ShortcutTrampoline 的 listener 會呼叫 invalidateStateForComputer（pollingTuples→networkLock），與其他執行緒形成 ABBA 死鎖；改在鎖外通知。
                            ComputerManagerListener l = listener;
                            if (l != null) {
                                l.notifyComputerUpdated(tuple.computer);
                            }
                        }

                        // Wait until the next polling interval
                        Thread.sleep(SERVERINFO_POLLING_PERIOD_MS);
                    } catch (InterruptedException e) {
                        break;
                    }
                }
            }
        };
        t.setName("Polling thread for " + tuple.computer.name);
        return t;
    }

    public class ComputerManagerBinder extends Binder {
        public void startPolling(ComputerManagerListener listener) {
            // Polling is active
            pollingActive = true;

            // Set the listener
            ComputerManagerService.this.listener = listener;

            // Start mDNS autodiscovery too
            discoveryBinder.startDiscovery(MDNS_QUERY_PERIOD_MS);

            synchronized (pollingTuples) {
                for (PollingTuple tuple : pollingTuples) {
                    // Enforce the poll data TTL
                    if (SystemClock.elapsedRealtime() - tuple.lastSuccessfulPollMs > POLL_DATA_TTL_MS) {
                        LimeLog.info("Timing out polled state for "+tuple.computer.name);
                        tuple.computer.state = ComputerDetails.State.UNKNOWN;
                    }

                    // Report this computer initially
                    listener.notifyComputerUpdated(tuple.computer);

                    // This polling thread might already be there
                    if (tuple.thread == null) {
                        tuple.thread = createPollingThread(tuple);
                        tuple.thread.start();
                    }
                }
            }
        }

        public void waitForReady() {
            synchronized (discoveryServiceConnection) {
                try {
                    while (discoveryBinder == null) {
                        // Wait for the bind notification
                        discoveryServiceConnection.wait(1000);
                    }
                } catch (InterruptedException e) {
                    e.printStackTrace();

                    // InterruptedException clears the thread's interrupt status. Since we can't
                    // handle that here, we will re-interrupt the thread to set the interrupt
                    // status back to true.
                    Thread.currentThread().interrupt();
                }
            }
        }

        public void waitForPollingStopped() {
            while (activePolls.get() != 0) {
                try {
                    Thread.sleep(250);
                } catch (InterruptedException e) {
                    e.printStackTrace();

                    // InterruptedException clears the thread's interrupt status. Since we can't
                    // handle that here, we will re-interrupt the thread to set the interrupt
                    // status back to true.
                    Thread.currentThread().interrupt();
                }
            }
        }

        public boolean addComputerBlocking(ComputerDetails fakeDetails) throws InterruptedException {
            return ComputerManagerService.this.addComputerBlocking(fakeDetails);
        }

        public void removeComputer(ComputerDetails computer) {
            ComputerManagerService.this.removeComputer(computer);
        }

        /**
         * §REVIEW-1223 U1：使用者確認要和這台重新配對——清掉釘選的憑證（資料庫與輪詢中的那份），馬上再查一次狀態。
         * 會等網路，不可以在主執行緒呼叫。這台已經不在清單時回 null。
         */
        public ComputerDetails forgetPairing(String uuid) throws InterruptedException {
            return ComputerManagerService.this.forgetPairing(uuid);
        }

        public void stopPolling() {
            // Just call the unbind handler to cleanup
            ComputerManagerService.this.onUnbind(null);
        }

        public ApplistPoller createAppListPoller(ComputerDetails computer) {
            return new ApplistPoller(computer);
        }

        public String getUniqueId() {
            return idManager.getUniqueId();
        }

        public ComputerDetails getComputer(String uuid) {
            synchronized (pollingTuples) {
                for (PollingTuple tuple : pollingTuples) {
                    if (uuid.equals(tuple.computer.uuid)) {
                        return tuple.computer;
                    }
                }
            }

            return null;
        }

        public void invalidateStateForComputer(String uuid) {
            synchronized (pollingTuples) {
                for (PollingTuple tuple : pollingTuples) {
                    if (uuid.equals(tuple.computer.uuid)) {
                        // We need the network lock to prevent a concurrent poll
                        // from wiping this change out
                        synchronized (tuple.networkLock) {
                            tuple.computer.state = ComputerDetails.State.UNKNOWN;
                        }
                    }
                }
            }
        }
    }

    @Override
    public boolean onUnbind(Intent intent) {
        if (discoveryBinder != null) {
            // Stop mDNS autodiscovery
            discoveryBinder.stopDiscovery();
        }

        // Stop polling
        pollingActive = false;
        synchronized (pollingTuples) {
            for (PollingTuple tuple : pollingTuples) {
                if (tuple.thread != null) {
                    // Interrupt and remove the thread
                    tuple.thread.interrupt();
                    tuple.thread = null;
                }
            }
        }

        // Remove the listener
        listener = null;

        return false;
    }

    private void populateExternalAddress(ComputerDetails details) {
        boolean boundToNetwork = false;
        boolean activeNetworkIsVpn = NetHelper.isActiveNetworkVpn(this);
        ConnectivityManager connMgr = (ConnectivityManager) getSystemService(Context.CONNECTIVITY_SERVICE);

        /* VPN_CLEANUP_START
        // STUN request from an unexpected interface
，並以 try/finally 確保 unbind 與釋放鎖
        if (activeNetworkIsVpn) { defaultNetworkLock.lock(); }
        try {
            if (activeNetworkIsVpn) {

        if (activeNetworkIsVpn) {
            defaultNetworkLock.lock();
        }

        try {
            if (activeNetworkIsVpn) {

            defaultNetworkLock.lock();

        VPN_CLEANUP_END */
        // §REVIEW-1104：將 STUN 移至 if (activeNetworkIsVpn) 外，非 VPN 亦能進行 STUN，並以 try/finally 確保 unbind 與釋放鎖
        if (activeNetworkIsVpn) {
            defaultNetworkLock.lock();
        }

        try {
            if (activeNetworkIsVpn) {
                // On Lollipop or later, we can bind our process to the underlying interface
            // to ensure our STUN request goes out on that interface or not at all (which is
            // preferable to getting a VPN endpoint address back).
            Network[] networks = connMgr.getAllNetworks();
            for (Network net : networks) {
                NetworkCapabilities netCaps = connMgr.getNetworkCapabilities(net);
                if (netCaps != null) {
                    if (!netCaps.hasTransport(NetworkCapabilities.TRANSPORT_CELLULAR) &&
                            !netCaps.hasTransport(NetworkCapabilities.TRANSPORT_VPN)) {
                        // This network looks like an underlying multicast-capable transport,
                        // so let's guess that it's probably where our mDNS response came from.
                        if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.M) {
                            if (connMgr.bindProcessToNetwork(net)) {
                                boundToNetwork = true;
                                break;
                            }
                        } else if (ConnectivityManager.setProcessDefaultNetwork(net)) {
                            boundToNetwork = true;
                            break;
                        }
                    }
                }
            }

            }

            // Perform the STUN request if we're not on a VPN or if we bound to a network
            if (!activeNetworkIsVpn || boundToNetwork) {
                String stunResolvedAddress = NvConnection.findExternalAddressForMdns("stun.moonlight-stream.org", 3478);
                if (stunResolvedAddress != null) {
                    // We don't know for sure what the external port is, so we will have to guess.
                    // When we contact the PC (if we haven't already), it will update the port.
                    details.remoteAddress = new ComputerDetails.AddressTuple(stunResolvedAddress, details.guessExternalPort());
                }
            }

        } finally {
            // Unbind from the network
            if (boundToNetwork) {
                if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.M) {
                    connMgr.bindProcessToNetwork(null);
                } else {
                    ConnectivityManager.setProcessDefaultNetwork(null);
                }
            }

            // Unlock the network state
            /* VPN_CLEANUP_TAIL_START
    
        if (activeNetworkIsVpn) {
            defaultNetworkLock.lock();
        }

        try {
            if (activeNetworkIsVpn) {
            VPN_CLEANUP_TAIL_END */
            if (activeNetworkIsVpn) {
                defaultNetworkLock.unlock();
            }
        }
    }
    /* DUMMY_TAIL_START
            }
        }
    }

    DUMMY_TAIL_END */

    private MdnsDiscoveryListener createDiscoveryListener() {
        return new MdnsDiscoveryListener() {
            @Override
            public void notifyComputerAdded(MdnsComputer computer) {
                ComputerDetails details = new ComputerDetails();

                // Populate the computer template with mDNS info
                if (computer.getLocalAddress() != null) {
                    details.localAddress = new ComputerDetails.AddressTuple(computer.getLocalAddress().getHostAddress(), computer.getPort());

                    // Since we're on the same network, we can use STUN to find
                    // our WAN address, which is also very likely the WAN address
                    // of the PC. We can use this later to connect remotely.
                    if (computer.getLocalAddress() instanceof Inet4Address) {
                        populateExternalAddress(details);
                    }
                }
                if (computer.getIpv6Address() != null) {
                    details.ipv6Address = new ComputerDetails.AddressTuple(computer.getIpv6Address().getHostAddress(), computer.getPort());
                }

                try {
                    // Kick off a blocking serverinfo poll on this machine
                    if (!addComputerBlocking(details)) {
                        LimeLog.warning("Auto-discovered PC failed to respond: "+details);
                    }
                } catch (InterruptedException e) {
                    e.printStackTrace();

                    // InterruptedException clears the thread's interrupt status. Since we can't
                    // handle that here, we will re-interrupt the thread to set the interrupt
                    // status back to true.
                    Thread.currentThread().interrupt();
                }
            }

            @Override
            public void notifyDiscoveryFailure(Exception e) {
                LimeLog.severe("mDNS discovery failed");
                e.printStackTrace();
            }
        };
    }

    private void addTuple(ComputerDetails details) {
        synchronized (pollingTuples) {
            for (PollingTuple tuple : pollingTuples) {
                // Check if this is the same computer
                if (tuple.computer.uuid.equals(details.uuid)) {
                    // Update the saved computer with potentially new details
                    tuple.computer.update(details);

                    // Start a polling thread if polling is active
                    if (pollingActive && tuple.thread == null) {
                        tuple.thread = createPollingThread(tuple);
                        tuple.thread.start();
                    }

                    // Found an entry so we're done
                    return;
                }
            }

            // If we got here, we didn't find an entry
            PollingTuple tuple = new PollingTuple(details, null);
            if (pollingActive) {
                tuple.thread = createPollingThread(tuple);
            }
            pollingTuples.add(tuple);
            if (tuple.thread != null) {
                tuple.thread.start();
            }
        }
    }

    public boolean addComputerBlocking(ComputerDetails fakeDetails) throws InterruptedException {
        // Block while we try to fill the details

        // We cannot use runPoll() here because it will attempt to persist the state of the machine
        // in the database, which would be bad because we don't have our pinned cert loaded yet.
        final ComputerDetails.AddressTuple requestedLocal = fakeDetails.localAddress;
        final ComputerDetails.AddressTuple requestedRemote = fakeDetails.remoteAddress;
        if (pollComputer(fakeDetails)) {
            // See if we have record of this PC to pull its pinned cert
            synchronized (pollingTuples) {
                for (PollingTuple tuple : pollingTuples) {
                    if (tuple.computer.uuid.equals(fakeDetails.uuid)) {
                        fakeDetails.serverCert = tuple.computer.serverCert;
                        break;
                    }
                }
            }

            if (fakeDetails.serverCert != null) {
                // §REVIEW-1223 U1：這台已經配對過。上面那次是明文查的，會存檔的欄位先還原成呼叫端給的，只收下面通過釘選憑證的內容
                fakeDetails.localAddress = requestedLocal;
                fakeDetails.remoteAddress = requestedRemote;
                fakeDetails.macAddress = null;
                fakeDetails.stunAddress = null;
                fakeDetails.stunPunchPort = 0;
                fakeDetails.lanAddresses = new ArrayList<>();
            }

            // Poll again, possibly with the pinned cert, to get accurate pairing information.
            // This will insert the host into the database too.
            boolean polled = runPoll(fakeDetails, true, 0);
            if (polled && fakeDetails.state == ComputerDetails.State.ONLINE) {
                // §REVIEW-1215 R038：runPoll 不再回呼 listener，這裡補上（newPc=true 時只在 ONLINE 通知）。
                ComputerManagerListener l = listener;
                if (l != null) {
                    l.notifyComputerUpdated(fakeDetails);
                }
            }
        }

        // If the machine is reachable, it was successful
        if (fakeDetails.state == ComputerDetails.State.ONLINE) {
            LimeLog.info("New PC ("+fakeDetails.name+") is UUID "+fakeDetails.uuid);

            // Start a polling thread for this machine
            addTuple(fakeDetails);
            return true;
        }
        else {
            return false;
        }
    }

    public void removeComputer(ComputerDetails computer) {
        if (!getLocalDatabaseReference()) {
            return;
        }
        try {
            // §REVIEW-1223 U1：先從清單拿掉再刪資料庫，進行中的輪詢才不會在兩步之間又把它寫回去（上游 moonlight-android 75abc7d4）
            synchronized (pollingTuples) {
                // Remove the computer from the computer list
                for (PollingTuple tuple : pollingTuples) {
                    if (tuple.computer.uuid.equals(computer.uuid)) {
                        if (tuple.thread != null) {
                            // Interrupt the thread on this entry
                            tuple.thread.interrupt();
                            tuple.thread = null;
                        }
                        pollingTuples.remove(tuple);
                        break;
                    }
                }
            }

            // Remove it from the database
            synchronized (dbWriteLock) {
                dbManager.deleteComputer(computer);
            }
        } finally {
            // §REVIEW-1215 R038：deleteComputer 或後續例外也要釋放參照，否則 dbRefCount 不會歸零。
            releaseLocalDatabaseReference();
        }
    }

    private ComputerDetails forgetPairing(String uuid) throws InterruptedException {
        PollingTuple found = null;
        synchronized (pollingTuples) {
            for (PollingTuple tuple : pollingTuples) {
                if (tuple.computer.uuid.equals(uuid)) {
                    found = tuple;
                    break;
                }
            }
        }
        if (found == null || !getLocalDatabaseReference()) {
            return null;
        }
        try {
            // 進行中的輪詢帶著舊憑證，等它做完再清；清完到下一次查詢之間也不讓別的輪詢插進來
            synchronized (found.networkLock) {
                ComputerDetails computer = found.computer;
                synchronized (dbWriteLock) {
                    ComputerDetails saved = dbManager.getComputerByUUID(uuid);
                    if (saved == null) {
                        return null;  // 剛被刪掉
                    }
                    // ComputerDetails.update() 不會用空的憑證蓋掉舊的，所以資料庫這一份要自己清
                    saved.serverCert = null;
                    dbManager.updateComputer(saved);
                }
                computer.serverCert = null;
                computer.pairState = PairingManager.PairState.NOT_PAIRED;
                computer.rawAppList = null;  // 經 relay 查到時，有清單就會被當成已配對
                computer.certMismatch = false;
                computer.state = ComputerDetails.State.UNKNOWN;
                certMismatchLogged.remove(uuid);
                LimeLog.info("[VIPLE-HTTP] stored certificate removed at the user's request, pairing starts over");

                runPoll(computer, false, INITIAL_POLL_TRIES);
                return computer;
            }
        } finally {
            releaseLocalDatabaseReference();
        }
    }

    private boolean getLocalDatabaseReference() {
        // §REVIEW-1104：使用 CAS 迴圈確保「非 0 則遞增」為原子操作，避免與 onDestroy 競爭打到已關閉的資料庫
        while (true) {
            int current = dbRefCount.get();
            if (current <= 0) {
                return false;
            }
            if (dbRefCount.compareAndSet(current, current + 1)) {
                return true;
            }
        }
        /* OLD_REF_START
        if (dbRefCount.get() == 0) {
            return false;
        }

        // OLD_REF
        return true;
    }

        OLD_REF_END */
    }

    private void releaseLocalDatabaseReference() {
        if (dbRefCount.decrementAndGet() == 0) {
            dbManager.close();
        }
    }

    private ComputerDetails tryPollIp(ComputerDetails details, ComputerDetails.AddressTuple address) {
        NvHTTP http = null;
        try {
            // If the current address's port number matches the active address's port number, we can also assume
            // the HTTPS port will also match. This assumption is currently safe because Sunshine sets all ports
            // as offsets from the base HTTP port and doesn't allow custom HttpsPort responses for WAN vs LAN.
            boolean portMatchesActiveAddress = details.state == ComputerDetails.State.ONLINE &&
                    details.activeAddress != null && address.port == details.activeAddress.port;

            http = new NvHTTP(address, portMatchesActiveAddress ? details.httpsPort : 0, idManager.getUniqueId(), details.serverCert,
                    PlatformBinding.getCryptoProvider(ComputerManagerService.this));

            // If this PC is currently online at this address, extend the timeouts to allow more time for the PC to respond.
            boolean isLikelyOnline = details.state == ComputerDetails.State.ONLINE && address.equals(details.activeAddress);

            ComputerDetails newDetails = http.getComputerDetails(isLikelyOnline);

            // Check if this is the PC we expected
            if (newDetails.uuid == null) {
                LimeLog.severe("Polling returned no UUID!");
                return null;
            }
            // details.uuid can be null on initial PC add
            else if (details.uuid != null && !details.uuid.equals(newDetails.uuid)) {
                // We got the wrong PC!
                LimeLog.info("Polling returned the wrong PC!");
                return null;
            }

            if (details.serverCert != null && newDetails.unverified) {
                return ComputerDetails.unpairedStateOnly(details, newDetails);
            }

            return newDetails;
        } catch (HostHttpResponseException e) {
            // §REVIEW-1223 U1：自稱是這一台才向使用者說「身分和配對時不同」。同一個公網 IP 後面的另一台、或同一台電腦的另一套
            // 系統回應時，這台只是沒上線，維持顯示離線（桌面 tryPollComputer 同一條規則）
            if (NvHTTP.isCertMismatch(e) && http != null && http.claimsToBe(details.uuid)) {
                certMismatchSeen.add(details.uuid);
                if (certMismatchLogged.add(details.uuid)) {
                    LimeLog.warning("[VIPLE-HTTP] host answered with a different certificate than the paired one - " +
                            "treated as unreachable (if the host was reinstalled, pair with it again)");
                }
            }
            return null;
        } catch (XmlPullParserException e) {
            e.printStackTrace();
            return null;
        } catch (IOException e) {
            return null;
        } catch (RuntimeException e) {
            // §REVIEW-1213 M1：/serverinfo 是 LAN 上任何裝置都能回的資料。解析時的
            // unchecked 例外（數字格式、埠範圍等）若穿出去，parallelPollPc() 的
            // localInfo.wait() 沒有逾時，這台電腦的輪詢執行緒就永久卡住。當成這次沒回應。
            LimeLog.warning("Polling got malformed serverinfo: " + e);
            return null;
        }
    }

    private static class ParallelPollTuple {
        public ComputerDetails.AddressTuple address;
        public ComputerDetails existingDetails;

        public boolean complete;
        public Thread pollingThread;
        public ComputerDetails returnedDetails;

        public ParallelPollTuple(ComputerDetails.AddressTuple address, ComputerDetails existingDetails) {
            this.address = address;
            this.existingDetails = existingDetails;
        }

        public void interrupt() {
            if (pollingThread != null) {
                pollingThread.interrupt();
            }
        }
    }

    private void startParallelPollThread(ParallelPollTuple tuple, HashSet<ComputerDetails.AddressTuple> uniqueAddresses) {
        // Don't bother starting a polling thread for an address that doesn't exist
        // or if the address has already been polled with an earlier tuple
        if (tuple.address == null || !uniqueAddresses.add(tuple.address)) {
            tuple.complete = true;
            tuple.returnedDetails = null;
            return;
        }

        tuple.pollingThread = new Thread() {
            @Override
            public void run() {
                ComputerDetails details = tryPollIp(tuple.existingDetails, tuple.address);

                synchronized (tuple) {
                    tuple.complete = true; // Done
                    tuple.returnedDetails = details; // Polling result

                    tuple.notify();
                }
            }
        };
        tuple.pollingThread.setName("Parallel Poll - "+tuple.address+" - "+tuple.existingDetails.name);
        tuple.pollingThread.start();
    }

    private ComputerDetails parallelPollPc(ComputerDetails details) throws InterruptedException {
        ParallelPollTuple localInfo = new ParallelPollTuple(details.localAddress, details);
        ParallelPollTuple manualInfo = new ParallelPollTuple(details.manualAddress, details);
        ParallelPollTuple remoteInfo = new ParallelPollTuple(details.remoteAddress, details);
        ParallelPollTuple ipv6Info = new ParallelPollTuple(details.ipv6Address, details);

        // These must be started in order of precedence for the deduplication algorithm
        // to result in the correct behavior.
        HashSet<ComputerDetails.AddressTuple> uniqueAddresses = new HashSet<>();
        startParallelPollThread(localInfo, uniqueAddresses);
        startParallelPollThread(manualInfo, uniqueAddresses);
        startParallelPollThread(remoteInfo, uniqueAddresses);
        startParallelPollThread(ipv6Info, uniqueAddresses);

        try {
            // Check local first
            synchronized (localInfo) {
                while (!localInfo.complete) {
                    localInfo.wait();
                }

                if (localInfo.returnedDetails != null) {
                    localInfo.returnedDetails.activeAddress = localInfo.address;
                    return localInfo.returnedDetails;
                }
            }

            // Now manual
            synchronized (manualInfo) {
                while (!manualInfo.complete) {
                    manualInfo.wait();
                }

                if (manualInfo.returnedDetails != null) {
                    manualInfo.returnedDetails.activeAddress = manualInfo.address;
                    return manualInfo.returnedDetails;
                }
            }

            // Now remote IPv4
            synchronized (remoteInfo) {
                while (!remoteInfo.complete) {
                    remoteInfo.wait();
                }

                if (remoteInfo.returnedDetails != null) {
                    remoteInfo.returnedDetails.activeAddress = remoteInfo.address;
                    return remoteInfo.returnedDetails;
                }
            }

            // Now global IPv6
            synchronized (ipv6Info) {
                while (!ipv6Info.complete) {
                    ipv6Info.wait();
                }

                if (ipv6Info.returnedDetails != null) {
                    ipv6Info.returnedDetails.activeAddress = ipv6Info.address;
                    return ipv6Info.returnedDetails;
                }
            }
        } finally {
            // Stop any further polling if we've found a working address or we've been
            // interrupted by an attempt to stop polling.
            localInfo.interrupt();
            manualInfo.interrupt();
            remoteInfo.interrupt();
            ipv6Info.interrupt();
        }

        return null;
    }

    private boolean pollComputer(ComputerDetails details) throws InterruptedException {
        // §LAN-PREF：已經改走區網的話先維持那個位址。沒探測成功過的主機不會進這段。
        if (pollHeldLanAddress(details)) {
            return true;
        }
        if (tryLanPreferred(details)) {
            return true;
        }
        // Poll all addresses in parallel to speed up the process
        LimeLog.info("Starting parallel poll for "+details.name+" ("+details.localAddress +", "+details.remoteAddress +", "+details.manualAddress+", "+details.ipv6Address+")");
        ComputerDetails polledDetails = parallelPollPc(details);
        LimeLog.info("Parallel poll for "+details.name+" returned address: "+details.activeAddress);

        if (polledDetails != null) {
            details.update(polledDetails);
            if (!isHeldLan(details.activeAddress, details)) {
                details.lanPrefActive = false;
            }
            return true;
        }
        else {
            return false;
        }
    }

    // §LAN-PREF：換成區網之後，原本的位址順序可能下一輪又選回 Tailscale。只在探測成功之後才先問這個位址。
    private boolean pollHeldLanAddress(ComputerDetails details) {
        if (!details.lanPrefActive) {
            return false;
        }
        ComputerDetails.AddressTuple active = details.activeAddress;
        if (active == null || !ComputerDetails.isPrivateLanIpv4(active.address) || !details.hasLanAddress(active)) {
            details.lanPrefActive = false;
            return false;
        }
        if (isPollOnMainThread()) {
            return false;
        }
        ComputerDetails polled = tryPollIp(details, active);
        if (polled == null) {
            return false;
        }
        polled.activeAddress = active;
        details.update(polled);
        return true;
    }

    // §LAN-PREF：active 還沒選、或仍是 100.64.0.0/10 時，先確認區網走得通再拿它輪詢。
    // 探測在輪詢執行緒。失敗就回到下面原本的位址順序，多的只是這次 TCP。
    private boolean tryLanPreferred(ComputerDetails details) throws InterruptedException {
        if (details.lanAddresses == null || details.lanAddresses.isEmpty()) {
            return false;
        }
        ComputerDetails.AddressTuple active = details.activeAddress;
        boolean activeIsVpn = active != null && ComputerDetails.isTailscaleIpv4(active.address);
        if (active != null && !activeIsVpn) {
            return false;
        }
        if (isPollOnMainThread()) {
            android.util.Log.w("LimeLog", "[VIPLE-LAN-PREF] refused to probe on the main thread");
            return false;
        }
        long now = SystemClock.elapsedRealtime();
        if (details.lanProbeAtElapsed != 0L && now - details.lanProbeAtElapsed < LAN_PROBE_INTERVAL_MS) {
            return false;
        }
        details.lanProbeAtElapsed = now;
        ArrayList<ComputerDetails.AddressTuple> lans = new ArrayList<ComputerDetails.AddressTuple>(details.lanAddresses);
        for (int i = 0; i < lans.size(); i++) {
            if (Thread.currentThread().isInterrupted()) {
                throw new InterruptedException();
            }
            ComputerDetails.AddressTuple lan = lans.get(i);
            if (!tcpReachable(lan, LAN_PROBE_TIMEOUT_MS)) {
                continue;
            }
            ComputerDetails polled = tryPollIp(details, lan);
            if (polled == null) {
                continue;
            }
            polled.activeAddress = lan;
            details.update(polled);
            details.lanPrefActive = true;
            String name = details.name == null ? "" : details.name.replace('\n', ' ').replace('\r', ' ');
            // §LAN-PREF：這行要進 logcat。LimeLog 沒有接到 android.util.Log，上傳時才遮得到主機名稱。
            android.util.Log.i("LimeLog", "[VIPLE-LAN-PREF] " + name + " reachable on the LAN - using it instead of the VPN address");
            return true;
        }
        return false;
    }

    private static boolean isPollOnMainThread() {
        Looper main = Looper.getMainLooper();
        return main != null && main.isCurrentThread();
    }

    // §LAN-PREF：用字面 IPv4 連，避免主機名稱在這裡做 DNS。
    private static boolean tcpReachable(ComputerDetails.AddressTuple address, int timeoutMs) {
        if (address == null) {
            return false;
        }
        int[] parts = ComputerDetails.parseIpv4(address.address);
        if (parts == null || address.port <= 0 || address.port > 65535) {
            return false;
        }
        try {
            InetAddress inet = InetAddress.getByAddress(new byte[] {
                    (byte) parts[0], (byte) parts[1], (byte) parts[2], (byte) parts[3]
            });
            Socket socket = new Socket();
            try {
                socket.connect(new InetSocketAddress(inet, address.port), timeoutMs);
                return true;
            } finally {
                socket.close();
            }
        } catch (IOException error) {
            return false;
        }
    }

    private static boolean isHeldLan(ComputerDetails.AddressTuple active, ComputerDetails details) {
        return active != null
                && ComputerDetails.isPrivateLanIpv4(active.address)
                && details.hasLanAddress(active);
    }

    @Override
    public void onCreate() {
        // §REVIEW-1103：relay wss 的自簽憑證釘選需要儲存位置
        com.limelight.relay.RelayTls.init(this);

        // Bind to the discovery service
        bindService(new Intent(this, DiscoveryService.class),
                discoveryServiceConnection, Service.BIND_AUTO_CREATE);

        // Lookup or generate this device's UID
        idManager = new IdentityManager(this);

        // Initialize the DB
        dbManager = new ComputerDatabaseManager(this);
        dbRefCount.set(1);

        // Grab known machines into our computer list
        if (!getLocalDatabaseReference()) {
            return;
        }
        try {
            for (ComputerDetails computer : dbManager.getAllComputers()) {
                // Add tuples for each computer
                addTuple(computer);
            }
        } finally {
            // §REVIEW-1215 R038：同 runPoll／removeComputer，addTuple 中途拋例外也要釋放參照。
            releaseLocalDatabaseReference();
        }

        // Monitor for network changes to invalidate our PC state
        if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.N) {
            networkCallback = new ConnectivityManager.NetworkCallback() {
                @Override
                public void onAvailable(Network network) {
                    LimeLog.info("Resetting PC state for new available network");
                    synchronized (pollingTuples) {
                        for (PollingTuple tuple : pollingTuples) {
                            // §REVIEW-1104：先取得 networkLock 避免與並行輪詢競爭將狀態蓋回，鎖順序與 invalidateStateForComputer 一致
                            synchronized (tuple.networkLock) {
                                tuple.computer.state = ComputerDetails.State.UNKNOWN;
                                ComputerManagerListener l = listener;
                                if (l != null) {
                                    l.notifyComputerUpdated(tuple.computer);
                                }
                            }
                        }
                    }
                    if (false)
                    synchronized (pollingTuples) {
                        for (PollingTuple tuple : pollingTuples) {
                            tuple.computer.state = ComputerDetails.State.UNKNOWN;
                            if (listener != null) {
                                listener.notifyComputerUpdated(tuple.computer);
                            }
                        }
                    }
                }

                @Override
                public void onLost(Network network) {
                    LimeLog.info("Offlining PCs due to network loss");
                    synchronized (pollingTuples) {
                        for (PollingTuple tuple : pollingTuples) {
                            // §REVIEW-1104：先取得 networkLock 避免與並行輪詢競爭將狀態蓋回，鎖順序與 invalidateStateForComputer 一致
                            synchronized (tuple.networkLock) {
                                tuple.computer.state = ComputerDetails.State.OFFLINE;
                                ComputerManagerListener l = listener;
                                if (l != null) {
                                    l.notifyComputerUpdated(tuple.computer);
                                }
                            }
                        }
                    }
                    if (false)
                    synchronized (pollingTuples) {
                        for (PollingTuple tuple : pollingTuples) {
                            tuple.computer.state = ComputerDetails.State.OFFLINE;
                            if (listener != null) {
                                listener.notifyComputerUpdated(tuple.computer);
                            }
                        }
                    }
                }
            };

            ConnectivityManager connMgr = (ConnectivityManager) getSystemService(Context.CONNECTIVITY_SERVICE);
            connMgr.registerDefaultNetworkCallback(networkCallback);
        }
    }

    @Override
    public void onDestroy() {
        if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.N) {
            ConnectivityManager connMgr = (ConnectivityManager) getSystemService(Context.CONNECTIVITY_SERVICE);
            connMgr.unregisterNetworkCallback(networkCallback);
        }

        if (discoveryBinder != null) {
            // Unbind from the discovery service
            unbindService(discoveryServiceConnection);
        }

        // FIXME: Should await termination here but we have timeout issues in HttpURLConnection

        // Remove the initial DB reference
        releaseLocalDatabaseReference();
    }

    @Override
    public IBinder onBind(Intent intent) {
        return binder;
    }

    public class ApplistPoller {
        private Thread thread;
        private final ComputerDetails computer;
        private final Object pollEvent = new Object();
        private boolean receivedAppList = false;

        public ApplistPoller(ComputerDetails computer) {
            this.computer = computer;
        }

        public void pollNow() {
            synchronized (pollEvent) {
                pollEvent.notify();
            }
        }

        private boolean waitPollingDelay() {
            try {
                synchronized (pollEvent) {
                    if (receivedAppList) {
                        // If we've already reported an app list successfully,
                        // wait the full polling period
                        pollEvent.wait(APPLIST_POLLING_PERIOD_MS);
                    }
                    else {
                        // If we've failed to get an app list so far, retry much earlier
                        pollEvent.wait(APPLIST_FAILED_POLLING_RETRY_MS);
                    }
                }
            } catch (InterruptedException e) {
                return false;
            }

            return thread != null && !thread.isInterrupted();
        }

        private PollingTuple getPollingTuple(ComputerDetails details) {
            synchronized (pollingTuples) {
                for (PollingTuple tuple : pollingTuples) {
                    if (details.uuid.equals(tuple.computer.uuid)) {
                        return tuple;
                    }
                }
            }

            return null;
        }

        public void start() {
            thread = new Thread() {
                @Override
                public void run() {
                    int emptyAppListResponses = 0;
                    do {
                        // Can't poll if it's not online or paired
                        if (computer.state != ComputerDetails.State.ONLINE ||
                                computer.pairState != PairingManager.PairState.PAIRED) {
                            if (listener != null) {
                                listener.notifyComputerUpdated(computer);
                            }
                            continue;
                        }

                        // Can't poll if there's no UUID yet
                        if (computer.uuid == null) {
                            continue;
                        }

                        PollingTuple tuple = getPollingTuple(computer);

                        try {
                            NvHTTP http = new NvHTTP(ServerHelper.getCurrentAddressFromComputer(computer), computer.httpsPort, idManager.getUniqueId(),
                                    computer.serverCert, PlatformBinding.getCryptoProvider(ComputerManagerService.this));

                            // §VR-FLAT-HIDE：能開 VR 的裝置才要 VR 專用的項目
                            final boolean vrList = com.limelight.utils.QuestSupport.isQuest(ComputerManagerService.this) ||
                                    com.limelight.glasses.GlassesVrLaunch.canShowMenu(ComputerManagerService.this);
                            String appList;
                            if (tuple != null) {
                                // If we're polling this machine too, grab the network lock
                                // while doing the app list request to prevent other requests
                                // from being issued in the meantime.
                                synchronized (tuple.networkLock) {
                                    appList = http.getAppListRaw(vrList);
                                }
                            }
                            else {
                                // No polling is happening now, so we just call it directly
                                appList = http.getAppListRaw(vrList);
                            }

                            List<NvApp> list = NvHTTP.getAppListByReader(new StringReader(appList));
                            if (list.isEmpty()) {
                                LimeLog.warning("Empty app list received from "+computer.uuid);

                                // The app list might actually be empty, so if we get an empty response a few times
                                // in a row, we'll go ahead and believe it.
                                emptyAppListResponses++;
                            }
                            if (!appList.isEmpty() &&
                                    (!list.isEmpty() || emptyAppListResponses >= EMPTY_LIST_THRESHOLD)) {
                                // Open the cache file
                                try (final OutputStream cacheOut = CacheHelper.openCacheFileForOutput(
                                        getCacheDir(), "applist", computer.uuid)
                                ) {
                                    CacheHelper.writeStringToOutputStream(cacheOut, appList);
                                } catch (IOException e) {
                                    e.printStackTrace();
                                }

                                // Reset empty count if it wasn't empty this time
                                if (!list.isEmpty()) {
                                    emptyAppListResponses = 0;
                                }

                                // Update the computer
                                computer.rawAppList = appList;
                                receivedAppList = true;

                                // Notify that the app list has been updated
                                // and ensure that the thread is still active
                                if (listener != null && thread != null) {
                                    listener.notifyComputerUpdated(computer);
                                }
                            }
                            else if (appList.isEmpty()) {
                                LimeLog.warning("Null app list received from "+computer.uuid);
                            }
                        } catch (IOException e) {
                            e.printStackTrace();
                        } catch (XmlPullParserException e) {
                            e.printStackTrace();
                        } catch (RuntimeException e) {
                            // §REVIEW-1215 R038：畸形 applist XML 會讓 getAppListByReader 拋 NoSuchElementException／NumberFormatException 等 unchecked 例外，接住當本次失敗並走既有重試節奏，不能讓執行緒死掉終止 App。
                            LimeLog.warning("Malformed app list from " + computer.uuid + ": " + e);
                        }
                    } while (waitPollingDelay());
                }
            };
            thread.setName("App list polling thread for " + computer.name);
            thread.start();
        }

        public void stop() {
            if (thread != null) {
                thread.interrupt();

                // Don't join here because we might be blocked on network I/O

                thread = null;
            }
        }
    }
}

class PollingTuple {
    public Thread thread;
    public final ComputerDetails computer;
    public final Object networkLock;
    public long lastSuccessfulPollMs;

    public PollingTuple(ComputerDetails computer, Thread thread) {
        this.computer = computer;
        this.thread = thread;
        this.networkLock = new Object();
    }
}

class ReachabilityTuple {
    public final String reachableAddress;
    public final ComputerDetails computer;

    public ReachabilityTuple(ComputerDetails computer, String reachableAddress) {
        this.computer = computer;
        this.reachableAddress = reachableAddress;
    }
}