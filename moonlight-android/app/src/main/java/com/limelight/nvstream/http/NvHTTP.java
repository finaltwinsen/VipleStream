package com.limelight.nvstream.http;

import android.os.Build;

import java.io.FileNotFoundException;
import java.io.IOException;
import java.io.InputStream;
import java.io.InputStreamReader;
import java.io.Reader;
import java.io.StringReader;
import java.net.Inet4Address;
import java.net.InetAddress;
import java.net.Proxy;
import java.net.Socket;
import java.net.URLEncoder;
import java.security.KeyManagementException;
import java.security.KeyStore;
import java.security.KeyStoreException;
import java.security.NoSuchAlgorithmException;
import java.security.Principal;
import java.security.PrivateKey;
import java.security.SecureRandom;
import java.security.cert.Certificate;
import java.security.cert.CertificateException;
import java.security.cert.X509Certificate;
import java.util.LinkedList;
import java.util.ListIterator;
import java.util.Stack;
import java.util.UUID;
import java.util.concurrent.TimeUnit;

import javax.net.ssl.HostnameVerifier;
import javax.net.ssl.HttpsURLConnection;
import javax.net.ssl.KeyManager;
import javax.net.ssl.SSLContext;
import javax.net.ssl.SSLHandshakeException;
import javax.net.ssl.SSLPeerUnverifiedException;
import javax.net.ssl.SSLSession;
import javax.net.ssl.SSLSocket;
import javax.net.ssl.SSLSocketFactory;
import javax.net.ssl.TrustManager;
import javax.net.ssl.TrustManagerFactory;
import javax.net.ssl.X509KeyManager;
import javax.net.ssl.X509TrustManager;

import org.xmlpull.v1.XmlPullParser;
import org.xmlpull.v1.XmlPullParserException;
import org.xmlpull.v1.XmlPullParserFactory;

import com.limelight.BuildConfig;
import com.limelight.LimeLog;
import com.limelight.binding.video.FlatMvStore;
import com.limelight.nvstream.ConnectionContext;
import com.limelight.nvstream.http.PairingManager.PairState;
import com.limelight.nvstream.jni.MoonBridge;
import com.limelight.nvstream.vr.VrLaunchConfig;
import com.limelight.nvstream.vr.VrSessionInfo;

import okhttp3.Call;
import okhttp3.ConnectionPool;
import okhttp3.HttpUrl;
import okhttp3.OkHttpClient;
import okhttp3.Request;
import okhttp3.Response;
import okhttp3.ResponseBody;


public class NvHTTP {
    private String uniqueId;
    private PairingManager pm;

    private static final int DEFAULT_HTTPS_PORT = 47984;
    public static final int DEFAULT_HTTP_PORT = 47989;
    public static final int SHORT_CONNECTION_TIMEOUT = 3000;
    public static final int LONG_CONNECTION_TIMEOUT = 5000;
    public static final int READ_TIMEOUT = 7000;

    // Print URL and content to logcat on debug builds
    private static boolean verbose = BuildConfig.DEBUG;

    private HttpUrl baseUrlHttp;

    private int httpsPort;
    
    private OkHttpClient httpClientLongConnectTimeout;
    private OkHttpClient httpClientLongConnectNoReadTimeout;
    // §PAIR-BG（2026-11-26）：等使用者在電腦上輸入 PIN 的 getservercert。原本沒有讀取逾時：沒人輸入 PIN、或回應在
    // 路上丟了（切到別的 App 時行程被凍結），配對執行緒會永遠卡住，之後再按配對只會顯示「已在配對中」直到 App 重開。
    // server 端等 PIN 的配對只保留 3 分鐘（nvhttp.cpp k_pair_session_ttl），Android 14 的 shortService 前景服務也約 3 分鐘
    // 就被系統結束（之後行程又可能被凍結），所以等 170 秒就放棄，讓執行緒在服務還在時收尾
    private OkHttpClient httpClientPairPinWait;
    // §REVIEW-1104：/cancel 專用，讀取最多 60 秒（host 收 VR 約 20 秒；卡住的 host 不可讓「結束遊戲」永遠轉圈）
    private OkHttpClient httpClientQuitTimeout;
    private OkHttpClient httpClientShortConnectTimeout;

    private X509TrustManager defaultTrustManager;
    private PinnedTrustManager trustManager;
    private X509KeyManager keyManager;
    // volatile：交握在 OkHttp 的執行緒上比對，換發後的新憑證在發請求的執行緒寫回
    private volatile X509Certificate serverCert;

    // 憑證不符（TLS 對端不是釘選的那一台）用 401 加這個訊息回報；伺服器真的回的 401 是「沒有配對」，兩者處理不同
    static final String CERT_MISMATCH_MESSAGE = "Server certificate mismatch";

    // 明文 HTTP 的回應（/serverinfo、/pair、/unpair）沒有驗證過身分，不讓對端灌太多資料。我們自己的 host 給沒配對的人
    // 不到 2 KiB；舊版 host 會給完整的那一份，網卡最多 32 張、名稱最長、每個字元都要跳脫時也在 64 KiB 內。
    // 桌面的對應是 nvhttp.h 的 kMaxUnverifiedResponseBytes 與 nvhttp.cpp 的 kMaxResponseBytes
    static final long MAX_UNVERIFIED_RESPONSE_BYTES = 128 * 1024;
    static final long MAX_RESPONSE_BYTES = 16 * 1024 * 1024;

    void setServerCert(X509Certificate serverCert) {
        this.serverCert = serverCert;
    }

    X509Certificate getServerCert() {
        return serverCert;
    }

    public static boolean isCertMismatch(HostHttpResponseException e) {
        return e.getErrorCode() == 401 && CERT_MISMATCH_MESSAGE.equals(e.getErrorMessage());
    }

    private static X509TrustManager getDefaultTrustManager() {
        try {
            TrustManagerFactory tmf = TrustManagerFactory.getInstance(TrustManagerFactory.getDefaultAlgorithm());
            tmf.init((KeyStore) null);

            for (TrustManager tm : tmf.getTrustManagers()) {
                if (tm instanceof X509TrustManager) {
                    return (X509TrustManager) tm;
                }
            }
        } catch (NoSuchAlgorithmException e) {
            throw new RuntimeException(e);
        } catch (KeyStoreException e) {
            throw new RuntimeException(e);
        }

        throw new IllegalStateException("No X509 trust manager found");
    }

    private void initializeHttpState(final LimelightCryptoProvider cryptoProvider) {
        keyManager = new X509KeyManager() {
            public String chooseClientAlias(String[] keyTypes,
                    Principal[] issuers, Socket socket) { return "Limelight-RSA"; }
            public String chooseServerAlias(String keyType, Principal[] issuers,
                    Socket socket) { return null; }
            public X509Certificate[] getCertificateChain(String alias) {
                return new X509Certificate[] {cryptoProvider.getClientCertificate()};
            }
            public String[] getClientAliases(String keyType, Principal[] issuers) { return null; }
            public PrivateKey getPrivateKey(String alias) {
                return cryptoProvider.getClientPrivateKey();
            }
            public String[] getServerAliases(String keyType, Principal[] issuers) { return null; }
        };

        defaultTrustManager = getDefaultTrustManager();
        trustManager = new PinnedTrustManager(defaultTrustManager, () -> serverCert);

        HostnameVerifier hv = new HostnameVerifier() {
            public boolean verify(String hostname, SSLSession session) {
                try {
                    Certificate[] certificates = session.getPeerCertificates();
                    if (trustManager.isPinned(certificates)) {
                        // Allow any hostname if it's our pinned cert
                        return true;
                    }
                } catch (SSLPeerUnverifiedException e) {
                    e.printStackTrace();
                }

                // Fall back to default HostnameVerifier for validating CA-issued certs
                return HttpsURLConnection.getDefaultHostnameVerifier().verify(hostname, session);
            }
        };

        httpClientLongConnectTimeout = new OkHttpClient.Builder()
                .connectionPool(new ConnectionPool(0, 1, TimeUnit.MILLISECONDS))
                .hostnameVerifier(hv)
                .readTimeout(READ_TIMEOUT, TimeUnit.MILLISECONDS)
                .connectTimeout(LONG_CONNECTION_TIMEOUT, TimeUnit.MILLISECONDS)
                .proxy(Proxy.NO_PROXY)
                // §REVIEW-1224 S3-8：主機的端點都不用轉址，3xx 當成錯誤（openHttpConnection 丟 HostHttpResponseException）。
                // 下面衍生的 client 與 FileTransferClient 借用的那顆都由這顆 newBuilder()，一起生效；桌面是 hosthttprules.h
                .followRedirects(false)
                .followSslRedirects(false)
                // §OKHTTP5：okhttp 5 預設同時試多個位址，等待時執行緒被中斷會丟出沒有宣告的 InterruptedException——
                // ComputerManagerService 平行探測到主機後會中斷其餘幾條，app 就當掉。我們自己已經平行探測，照 4.x 一次試一個
                .fastFallback(false)
                .build();

        httpClientShortConnectTimeout = httpClientLongConnectTimeout.newBuilder()
                .connectTimeout(SHORT_CONNECTION_TIMEOUT, TimeUnit.MILLISECONDS)
                .build();

        // §REVIEW-1215 SV-R040：不修——/launch、/resume 用這顆沒有讀取逾時的 client，連線半斷（換網路、NAT 靜默丟掉）時
        // start 執行緒會一直等（成立）。加上限等於新增一個逾時值：host 帶起 SteamVR／遊戲的合法時間沒有量過，
        // 設短了會把慢啟動的場次判成失敗；改成可取消則要動 NvConnection 的 stop 流程。逾時值要使用者決定。
        httpClientLongConnectNoReadTimeout = httpClientLongConnectTimeout.newBuilder()
                .readTimeout(0, TimeUnit.MILLISECONDS)
                .build();

        httpClientPairPinWait = httpClientLongConnectTimeout.newBuilder()
                .readTimeout(170000, TimeUnit.MILLISECONDS)
                .build();

        httpClientQuitTimeout = httpClientLongConnectTimeout.newBuilder()
                .readTimeout(60000, TimeUnit.MILLISECONDS)
                .build();
    }

    /**
     * VipleStream §N — 提供已 SSL-pinned + paired-cert 配置的 OkHttpClient
     * 給 FileTransferClient 重用。
     *
     * **重要**：NvHTTP 內部的 `httpClientLongConnectTimeout` 沒有掛 SSL
     * trust manager，每次發 request 是經 `performAndroidTlsHack()` 動態
     * `client.newBuilder().sslSocketFactory(...)` 才有 self-signed pinned
     * cert 信任。直接 return 原 client 給 long-lived caller 用會踩
     * `CertPathValidatorException: Trust anchor for certification path not
     * found`。這裡跑一次 hack 把 SSL config baked-in。instance 不要在這個
     * 方法裡 cache；留著重用與握手失敗才重建是 FileTransferClient 的事。
     */
    public OkHttpClient getLongConnectClient() {
        // §N.5.bug fix (2026-05-14): 不再 cache OkHttpClient instance.
        // 原 cache 行為使 FileTransferClient hold 同一 OkHttpClient 跑數十個
        // request 整個 long-poll lifetime — Conscrypt/OkHttp 內部累積 SSL
        // state 在第 K 個 request 之後 TLS handshake corrupt → ConscryptEngine
        // throw TLSV1_ALERT_INTERNAL_ERROR (server-side verify_callback 完全
        // 沒對應 fire，確認 TCP/TLS layer 之前 fail).
        //
        // NvHTTP 其他 endpoint (short-lived call e.g. /serverinfo /launch) 經
        // openHttpConnection 每次都 performAndroidTlsHack 新 wrap
        // 一個 OkHttpClient — fresh SSLContext + SSLSocketFactory 一直工作正常.
        //
        // §REVIEW-1118B：這個方法仍每次回傳新的 SSLContext，不要在這裡 cache，
        // 也不要改基底 client 的 ConnectionPool(0)。FileTransferClient 會把
        // 回傳值留成一顆並自己換上會留閒置連線的 pool，讓 /transfer/poll 走
        // keep-alive；只有握手失敗才再呼叫一次。改這裡的 pool 會讓
        // /serverinfo、/launch 也開始留連線。
        return performAndroidTlsHack(httpClientLongConnectTimeout);
    }

    public HttpUrl getHttpsUrl(boolean likelyOnline) throws IOException {
        if (httpsPort == 0) {
            // Fetch the HTTPS port if we don't have it already
            String plaintext = openHttpConnectionToString(likelyOnline ? httpClientLongConnectTimeout : httpClientShortConnectTimeout,
                    baseUrlHttp, "serverinfo");
            httpsPort = getHttpsPort(plaintext);
            try {
                plaintextUuid = getXmlString(plaintext, "uniqueid", false);
            } catch (IOException | XmlPullParserException ignored) {
                // 解不開就當沒說；要用的時候再問一次
            }
        }

        return new HttpUrl.Builder().scheme("https").host(baseUrlHttp.host()).port(httpsPort).build();
    }
    
    public NvHTTP(ComputerDetails.AddressTuple address, int httpsPort, String uniqueId, X509Certificate serverCert, LimelightCryptoProvider cryptoProvider) throws IOException {
        // Use the same UID for all Moonlight clients so we can quit games
        // started by other Moonlight clients.
        this.uniqueId = "0123456789ABCDEF";

        this.serverCert = serverCert;

        initializeHttpState(cryptoProvider);

        this.httpsPort = httpsPort;

        try {
            // If this is an IPv4-mapped IPv6 address, OkHTTP will choke on it if it's
            // in IPv6 form, because InetAddress.getByName() will return an Inet4Address
            // for what OkHTTP thinks is an IPv6 address. Normalize it into IPv4 form
            // to avoid triggering this bug.
            String addressString = address.address;
            if (addressString.contains(":") && addressString.contains(".")) {
                InetAddress addr = InetAddress.getByName(addressString);
                if (addr instanceof Inet4Address) {
                    addressString = ((Inet4Address)addr).getHostAddress();
                }
            }

            this.baseUrlHttp = new HttpUrl.Builder()
                    .scheme("http")
                    .host(addressString)
                    .port(address.port)
                    .build();
        } catch (IllegalArgumentException e) {
            // Encapsulate IllegalArgumentException into IOException for callers to handle more easily
            throw new IOException(e);
        }

        this.pm = new PairingManager(this, cryptoProvider);
    }

    // VipleStream §M.parity W2 (2026-05-20). Sunshine emits one
    // <DisplayMode><Width/><Height/><RefreshRate/></DisplayMode> child
    // per active primary display under <root>. getXmlString() only
    // returns the first match so we need a dedicated multi-element
    // parser. Returns empty list for vanilla / older hosts.
    static java.util.List<ComputerDetails.DisplayMode> parseDisplayModes(String xml) throws XmlPullParserException, IOException {
        java.util.List<ComputerDetails.DisplayMode> modes = new java.util.ArrayList<>();
        XmlPullParserFactory factory = XmlPullParserFactory.newInstance();
        factory.setNamespaceAware(true);
        XmlPullParser xpp = factory.newPullParser();
        xpp.setInput(new StringReader(xml));
        int eventType = xpp.getEventType();
        boolean inMode = false;
        int curW = 0, curH = 0, curR = 0;
        String currentField = null;
        while (eventType != XmlPullParser.END_DOCUMENT) {
            switch (eventType) {
                case XmlPullParser.START_TAG: {
                    String name = xpp.getName();
                    if ("DisplayMode".equals(name)) {
                        inMode = true;
                        curW = curH = curR = 0;
                        currentField = null;
                    } else if (inMode) {
                        currentField = name;
                    }
                    break;
                }
                case XmlPullParser.TEXT: {
                    if (inMode && currentField != null) {
                        String text = xpp.getText();
                        if (text != null) {
                            try {
                                int val = Integer.parseInt(text.trim());
                                switch (currentField) {
                                    case "Width":       curW = val; break;
                                    case "Height":      curH = val; break;
                                    case "RefreshRate": curR = val; break;
                                }
                            } catch (NumberFormatException ignored) {}
                        }
                    }
                    break;
                }
                case XmlPullParser.END_TAG: {
                    String name = xpp.getName();
                    if ("DisplayMode".equals(name)) {
                        if (curW > 0 && curH > 0) {
                            modes.add(new ComputerDetails.DisplayMode(curW, curH, curR > 0 ? curR : 60));
                        }
                        inMode = false;
                        currentField = null;
                    } else if (inMode) {
                        currentField = null;
                    }
                    break;
                }
            }
            eventType = xpp.next();
        }
        return modes;
    }

    static String getXmlString(Reader r, String tagname, boolean throwIfMissing) throws XmlPullParserException, IOException {
        XmlPullParserFactory factory = XmlPullParserFactory.newInstance();
        factory.setNamespaceAware(true);
        XmlPullParser xpp = factory.newPullParser();

        xpp.setInput(r);
        int eventType = xpp.getEventType();
        Stack<String> currentTag = new Stack<String>();
        
        while (eventType != XmlPullParser.END_DOCUMENT) {
            switch (eventType) {
            case (XmlPullParser.START_TAG):
                if (xpp.getName().equals("root")) {
                    verifyResponseStatus(xpp);
                }
                currentTag.push(xpp.getName());
                break;
            case (XmlPullParser.END_TAG):
                currentTag.pop();
                break;
            case (XmlPullParser.TEXT):
                // §REVIEW-1215 R040：`<root>` 前或 `</root>` 後也可能有合法的空白文字節點，
                // 這時堆疊是空的；原本 currentTag.peek() 會丟 EmptyStackException 衝出呼叫端。
                if (!currentTag.isEmpty() && currentTag.peek().equals(tagname)) {
                    return xpp.getText();
                }
                break;
            }
            eventType = xpp.next();
        }

        if (throwIfMissing) {
            // We throw an XmlPullParserException here for ease of handling in all the various callers.
            // We could also throw an IOException, but some callers expect those in cases where the
            // host may not be reachable. We want to distinguish unreachable hosts vs. hosts that
            // are returning garbage XML to us, so we use XmlPullParserException instead.
            throw new XmlPullParserException("Missing mandatory field in host response: "+tagname);
        }

        return null;
    }

    static String getXmlString(String str, String tagname, boolean throwIfMissing) throws XmlPullParserException, IOException {
        return getXmlString(new StringReader(str), tagname, throwIfMissing);
    }

    // §LAN-PREF：同名 tag 會出現多次，順序照 host 給的。
    static java.util.List<String> getXmlStringList(String xml, String tagName) throws XmlPullParserException, IOException {
        java.util.ArrayList<String> out = new java.util.ArrayList<>();
        XmlPullParserFactory factory = XmlPullParserFactory.newInstance();
        factory.setNamespaceAware(true);
        XmlPullParser xpp = factory.newPullParser();
        xpp.setInput(new StringReader(xml));
        int eventType = xpp.getEventType();
        StringBuilder current = null;
        while (eventType != XmlPullParser.END_DOCUMENT) {
            if (eventType == XmlPullParser.START_TAG && tagName.equals(xpp.getName())) {
                current = new StringBuilder();
            } else if (eventType == XmlPullParser.TEXT && current != null) {
                String text = xpp.getText();
                if (text != null) {
                    current.append(text);
                }
            } else if (eventType == XmlPullParser.END_TAG && current != null && tagName.equals(xpp.getName())) {
                out.add(current.toString().trim());
                current = null;
            }
            eventType = xpp.next();
        }
        return out;
    }

    // §LAN-PREF：埠用這次連上的 HTTP 埠。只收私有 IPv4，上限 16，跟 Qt 一樣。
    private java.util.List<ComputerDetails.AddressTuple> parseLanAddresses(String serverInfo) throws XmlPullParserException, IOException {
        java.util.ArrayList<ComputerDetails.AddressTuple> out = new java.util.ArrayList<>();
        int port = baseUrlHttp.port();
        if (port <= 0 || port > 65535) {
            return out;
        }
        java.util.List<String> raw = getXmlStringList(serverInfo, "VipleStreamLanAddress");
        for (int i = 0; i < raw.size() && out.size() < 16; i++) {
            String address = raw.get(i);
            if (!ComputerDetails.isPrivateLanIpv4(address)) {
                continue;
            }
            out.add(new ComputerDetails.AddressTuple(address, port));
        }
        return out;
    }
    
    // §QUEST-VR：launch 的 HTTP 本文已經到手，錯誤在 XML 屬性，不會自己變成例外。
    private static void throwIfVrHostError(String xmlStr) throws XmlPullParserException, IOException {
        XmlPullParserFactory factory = XmlPullParserFactory.newInstance();
        XmlPullParser xpp = factory.newPullParser();
        xpp.setInput(new StringReader(xmlStr));
        int event = xpp.getEventType();
        while (event != XmlPullParser.END_DOCUMENT) {
            if (event == XmlPullParser.START_TAG && "root".equals(xpp.getName())) {
                // 沒有 status_code 就維持原本用 gamesession 判斷，不把舊版回應變成連線失敗。
                if (xpp.getAttributeValue(XmlPullParser.NO_NAMESPACE, "status_code") == null) {
                    return;
                }
                try {
                    verifyResponseStatus(xpp);
                } catch (NumberFormatException | XmlPullParserException e) {
                    // 為什麼吞掉：不是數字就交給 gamesession，不另外發明一種失敗。
                    // §REVIEW-1215 R040：verifyResponseStatus 已把 NumberFormatException 換成 XmlPullParserException；
                    // 這裡維持原本「格式不對就交給 gamesession」的行為。
                    return;
                }
                return;
            }
            event = xpp.next();
        }
    }

    private static void verifyResponseStatus(XmlPullParser xpp) throws HostHttpResponseException, XmlPullParserException {
        // We use Long.parseLong() because in rare cases GFE can send back a status code of
        // 0xFFFFFFFF, which will cause Integer.parseInt() to throw a NumberFormatException due
        // to exceeding Integer.MAX_VALUE. We'll get the desired error code of -1 by just casting
        // the resulting long into an int.
        // §REVIEW-1215 R040：屬性缺少或不是數字時 Long.parseLong 會丟 unchecked 例外，衝出連線執行緒；
        // 轉成既有錯誤處理認得的 XmlPullParserException（Malformed XML），UI 才會離開「連線中」。
        int statusCode;
        try {
            statusCode = (int)Long.parseLong(xpp.getAttributeValue(XmlPullParser.NO_NAMESPACE, "status_code"));
        } catch (NumberFormatException e) {
            throw new XmlPullParserException("Malformed host response status code");
        }
        if (statusCode != 200) {
            String statusMsg = xpp.getAttributeValue(XmlPullParser.NO_NAMESPACE, "status_message");
            if (statusCode == -1 && "Invalid".equals(statusMsg)) {
                // Special case handling an audio capture error which GFE doesn't
                // provide any useful status message for.
                statusCode = 418;
                statusMsg = "Missing audio capture device. Reinstall GeForce Experience.";
            }
            throw new HostHttpResponseException(statusCode, statusMsg);
        }
    }
    
    // 最近一次 getServerInfo() 的內容是不是從明文 HTTP 來的
    private boolean serverInfoUnverified;

    // 問 HTTPS 埠時，明文裡自稱的 uuid
    private String plaintextUuid;

    /** 這個位址用明文自稱是哪一台。沒有驗證過，只可以用來決定畫面上怎麼說明；問不到回 null。 */
    String getPlaintextUuid() {
        if (plaintextUuid == null) {
            try {
                plaintextUuid = getXmlString(openHttpConnectionToString(httpClientShortConnectTimeout, baseUrlHttp, "serverinfo"),
                        "uniqueid", false);
            } catch (IOException | XmlPullParserException e) {
                return null;
            }
        }
        return plaintextUuid;
    }

    /** 這個位址自稱是 uuid 這一台嗎（{@link #getPlaintextUuid} 的限制相同）。 */
    public boolean claimsToBe(String uuid) {
        return uuid != null && uuid.equals(getPlaintextUuid());
    }

    public String getServerInfo(boolean likelyOnline) throws IOException, XmlPullParserException {
        String resp;

        // If we believe the PC is online, give it a little extra time to respond
        OkHttpClient client = likelyOnline ? httpClientLongConnectTimeout : httpClientShortConnectTimeout;
        
        //
        // TODO: Shield Hub uses HTTP for this and is able to get an accurate PairStatus with HTTP.
        // For some reason, we always see PairStatus is 0 over HTTP and only 1 over HTTPS. It looks
        // like there are extra request headers required to make this stuff work over HTTP.
        //

        // When we have a pinned cert, use HTTPS to fetch serverinfo
        serverInfoUnverified = serverCert == null;
        if (serverCert != null) {
            try {
                try {
                    resp = openHttpConnectionToString(client, getHttpsUrl(likelyOnline), "serverinfo");
                } catch (SSLHandshakeException e) {
                    // Detect if we failed due to a server cert mismatch
                    if (e.getCause() instanceof CertificateException) {
                        throw new HostHttpResponseException(401, CERT_MISMATCH_MESSAGE);
                    }
                    else {
                        throw e;
                    }
                } catch (SSLPeerUnverifiedException e) {
                    // 系統的 CA 認得這張憑證，但不是簽給這個位址的
                    throw new HostHttpResponseException(401, CERT_MISMATCH_MESSAGE);
                }

                // This will throw an exception if the request came back with a failure status.
                // We want this because it will throw us into the HTTP case if the client is unpaired.
                getServerVersion(resp);
            }
            catch (HostHttpResponseException e) {
                // §REVIEW-1223 U1：憑證不符代表這個位址不是配對過的那一台，不再退回明文 HTTP（桌面 nvhttp.cpp 同一條規則；
                // 上游 moonlight-android 957a3805）。只有釘選的那一台自己回 401（配對紀錄被刪了）才用明文確認狀態
                if (e.getErrorCode() == 401 && !isCertMismatch(e)) {
                    serverInfoUnverified = true;
                    return openHttpConnectionToString(client, baseUrlHttp, "serverinfo");
                }

                // If it's not a cert validation error, throw it
                throw e;
            }

            return resp;
        }
        else {
            // No pinned cert, so use HTTP
            return openHttpConnectionToString(client, baseUrlHttp, "serverinfo");
        }
    }

    /**
     * §REVIEW-1223 R8 L3、R7 M2：只走釘選憑證的 HTTPS，憑證不符或沒有釘選憑證就是失敗，不像 getServerInfo 會退回明文。
     * 給「這個位址是不是那台已配對的主機」的判斷用。丟 HostHttpResponseException＝憑證相符、但主機拒絕這台裝置。
     */
    public String getServerInfoPinned() throws IOException, XmlPullParserException {
        if (serverCert == null) {
            throw new IOException("No pinned certificate");
        }
        HttpUrl httpsUrl;
        try {
            httpsUrl = getHttpsUrl(false);
        } catch (HostHttpResponseException e) {
            // 埠不知道時要先用明文問；這時還沒驗過對方是誰，不可以當成主機的拒絕
            throw new IOException(e);
        }
        String resp = openHttpConnectionToString(httpClientShortConnectTimeout, httpsUrl, "serverinfo");
        getServerVersion(resp);  // 回應是錯誤狀態時丟例外
        return resp;
    }

    private static ComputerDetails.AddressTuple makeTuple(String address, int port) {
        if (address == null) {
            return null;
        }

        // §REVIEW-1213 M1：host 回 0 或超出範圍的埠時，AddressTuple 會丟
        // IllegalArgumentException 一路衝出輪詢／連線執行緒。這只是顯示與
        // 候選位址用的資料，當成沒有這個位址就好。
        if (port <= 0 || port > 65535) {
            return null;
        }
        try {
            return new ComputerDetails.AddressTuple(address, port);
        } catch (IllegalArgumentException e) {
            return null;
        }
    }

    public ComputerDetails getComputerDetails(String serverInfo) throws IOException, XmlPullParserException {
        ComputerDetails details = new ComputerDetails();

        details.name = getXmlString(serverInfo, "hostname", false);
        if (details.name == null || details.name.isEmpty()) {
            details.name = "UNKNOWN";
        }

        // UUID is mandatory to determine which machine is responding
        details.uuid = getXmlString(serverInfo, "uniqueid", true);

        details.httpsPort = getHttpsPort(serverInfo);

        details.macAddress = getXmlString(serverInfo, "mac", false);

        // FIXME: Do we want to use the current port?
        details.localAddress = makeTuple(getXmlString(serverInfo, "LocalIP", false), baseUrlHttp.port());

        // This is missing on on recent GFE versions, but it's present on Sunshine
        details.externalPort = getExternalPort(serverInfo);
        details.remoteAddress = makeTuple(getXmlString(serverInfo, "ExternalIP", false), details.externalPort);

        details.pairState = getPairState(serverInfo);
        details.runningGameId = getCurrentGame(serverInfo);

        // The MJOLNIR codename was used by GFE but never by any third-party server
        details.nvidiaServer = getXmlString(serverInfo, "state", true).contains("MJOLNIR");

        // VipleStream: parse STUN/NAT traversal info from serverinfo
        details.stunNatType = getXmlString(serverInfo, "StunNatType", false);
        String stunEp = getXmlString(serverInfo, "StunEndpoint", false);
        if (stunEp != null && stunEp.contains(":")) {
            details.stunAddress = stunEp.substring(0, stunEp.lastIndexOf(':'));
            // §REVIEW-1104（使用者決策 B）：冒號後面是 host 控制埠在公網上的實際埠，打洞要打這個
            try {
                int p = Integer.parseInt(stunEp.substring(stunEp.lastIndexOf(':') + 1));
                if (p > 0 && p < 65536) {
                    details.stunPunchPort = p;
                }
            } catch (NumberFormatException ignored) {
            }
        }

        // VipleStream capability marker (v1.2.93). Non-blocking — vanilla
        // Sunshine / GFE don't emit this tag and the field stays null /
        // false; we still talk to those hosts normally.
        details.vipleStreamProtocol = getXmlString(serverInfo, "VipleStreamProtocol", false);
        details.vipleStreamVersion = getXmlString(serverInfo, "VipleStreamVersion", false);
        // §VIPLE-SRV-VER：開場 log 的 platform 與舊主機的平台推測；舊主機沒有這兩個元素
        details.vipleStreamPlatform = getXmlString(serverInfo, "VipleStreamPlatform", false);
        details.displayModeSwitchable = "1".equals(getXmlString(serverInfo, "DisplayModeSwitchable", false));
        details.isVipleStreamPeer = details.vipleStreamProtocol != null
                                    && !details.vipleStreamProtocol.isEmpty();

        // VipleStream §M.parity W1/W2 (2026-05-20). Surface host codec
        // capability bit field + advertised primary display modes from
        // /serverinfo so streamConfig negotiation can AND with server
        // caps and the UI can hint host native resolution. Vanilla
        // Sunshine emits since v1.4.x; older / non-VipleStream hosts
        // leave the field at 0 / empty and we degrade to existing
        // default behaviour.
        String scmStr = getXmlString(serverInfo, "ServerCodecModeSupport", false);
        if (scmStr != null) {
            try {
                details.serverCodecModeSupport = Integer.parseInt(scmStr.trim());
            } catch (NumberFormatException ignored) {
                details.serverCodecModeSupport = 0;
            }
        }
        // §QUEST-VR：沒有這兩個元素時維持 0，呼叫端才知道這台 host 不能開 VR。
        details.vipleStreamVr = getVipleStreamVr(serverInfo);
        details.vipleStreamVrProto = getVipleStreamVrProto(serverInfo);
        details.supportedDisplayModes = parseDisplayModes(serverInfo);
        // §LAN-PREF：可能有多個同名 tag。getXmlString 只會拿到第一個。
        details.lanAddresses = parseLanAddresses(serverInfo);

        // We could reach it so it's online
        details.state = ComputerDetails.State.ONLINE;

        return details;
    }
    
    public ComputerDetails getComputerDetails(boolean likelyOnline) throws IOException, XmlPullParserException {
        ComputerDetails details = getComputerDetails(getServerInfo(likelyOnline));
        details.unverified = serverInfoUnverified;
        // 主機用同一把金鑰換了自簽憑證時，openHttpConnection() 已經換成新的；帶出去讓輪詢存檔
        details.serverCert = serverCert;
        return details;
    }

    // §QUEST-VR：十進位 bitmask。元素不在、或不是整數，回 0（對齊 Qt QString::toInt() 失敗當 0）。
    public int getVipleStreamVr(String serverInfo) throws XmlPullParserException, IOException {
        return parseDecimalOrZero(getXmlString(serverInfo, "VipleStreamVR", false));
    }

    // §QUEST-VR：<VipleStreamVRProto>。沒有元素回 0。
    public int getVipleStreamVrProto(String serverInfo) throws XmlPullParserException, IOException {
        return parseDecimalOrZero(getXmlString(serverInfo, "VipleStreamVRProto", false));
    }

    // §LAT-2D：<VipleStreamInput>，十進位 bitmask。沒有元素（舊 host、上游 Sunshine）回 0。
    public int getVipleStreamInput(String serverInfo) throws XmlPullParserException, IOException {
        return parseDecimalOrZero(getXmlString(serverInfo, "VipleStreamInput", false));
    }

    private static int parseDecimalOrZero(String text) {
        if (text == null) {
            return 0;
        }
        try {
            return Integer.parseInt(text.trim());
        } catch (NumberFormatException e) {
            return 0;
        }
    }

    // This hack is Android-specific but we do it on all platforms
    // because it doesn't really matter
    private OkHttpClient performAndroidTlsHack(OkHttpClient client) {
        // Doing this each time we create a socket is required
        // to avoid the SSLv3 fallback that causes connection failures
        try {
            SSLContext sc = SSLContext.getInstance("TLS");
            sc.init(new KeyManager[] { keyManager }, new TrustManager[] { trustManager }, new SecureRandom());
            return client.newBuilder().sslSocketFactory(sc.getSocketFactory(), trustManager).build();
        } catch (NoSuchAlgorithmException | KeyManagementException e) {
            throw new RuntimeException(e);
        }
    }

    private HttpUrl getCompleteUrl(HttpUrl baseUrl, String path, String query) {
        // VipleStream H.4 v1.2.120: addPathSegments (plural) splits on '/'
        // and adds each segment separately.  The singular addPathSegment
        // URL-encodes any embedded '/' as %2F, which broke the new
        // multi-segment path "steamswitch/status" (SimpleWeb's regex
        // matched the literal path, not the encoded form, and returned
        // HTTP 404).  All existing callers pass single-word paths like
        // "applist" / "serverinfo" — those still produce exactly one
        // segment, so this change is backward-compatible.
        return baseUrl.newBuilder()
                .addPathSegments(path)
                .query(query)
                .addQueryParameter("uniqueid", uniqueId)
                .addQueryParameter("uuid", UUID.randomUUID().toString())
                .build();
    }

    private ResponseBody openHttpConnection(OkHttpClient client, HttpUrl baseUrl, String path) throws IOException {
        return openHttpConnection(client, baseUrl, path, null);
    }

    // Read timeout should be enabled for any HTTP query that requires no outside action
    // on the GFE server. Examples of queries that DO require outside action are launch, resume, and quit.
    // The initial pair query does require outside action (user entering a PIN) but subsequent pairing
    // queries do not.
    private ResponseBody openHttpConnection(OkHttpClient client, HttpUrl baseUrl, String path, String query) throws IOException {
        HttpUrl completeUrl = getCompleteUrl(baseUrl, path, query);
        Request request = new Request.Builder().url(completeUrl).get().build();
        // §REVIEW-1224 S3-8：client 憑證只給 HTTPS，明文請求用不到就不帶
        OkHttpClient requestClient = completeUrl.isHttps() ? performAndroidTlsHack(client) : client;
        Response response = requestClient.newCall(request).execute();

        ResponseBody body = response.body();

        // §REVIEW-1223 U1：主機用同一把金鑰換了自簽憑證——記下新的，輪詢會存檔（上游 moonlight-android 3b21c0a2）
        X509Certificate renewed = trustManager.takeReissued();
        if (renewed != null && PinnedCert.matches(serverCert, renewed)) {
            LimeLog.info("[VIPLE-HTTP] host certificate was reissued with the same key - updating the pinned copy");
            serverCert = renewed;
        }
        
        if (response.isSuccessful()) {
            return body;
        }
        
        // Unsuccessful, so close the response body
        if (body != null) {
            body.close();
        }
        
        if (response.code() == 404) {
            throw new FileNotFoundException(completeUrl.toString());
        }
        else {
            throw new HostHttpResponseException(response.code(), response.message());
        }
    }

    private String openHttpConnectionToString(OkHttpClient client, HttpUrl baseUrl, String path) throws IOException {
        return openHttpConnectionToString(client, baseUrl, path, null);
    }

    // §REVIEW-1215 R040：/pair、/launch、/resume 的 query 帶 rikey／配對握手資料，回應也有配對秘密。
    // debug build 的 verbose 原本把完整 URL 與回應印進 logcat／匿名 log；這幾個路徑改成不印敏感內容。
    private static boolean isSensitiveVerbosePath(String path) {
        // §REVIEW-1224 S4-3：steamprofiles、steamswitch 的 query 與回應是登入帳號
        return "pair".equals(path) || "launch".equals(path) || "resume".equals(path) || path.startsWith("steam");
    }

    // §REVIEW-1223 U1：以前整包讀進記憶體才解析，沒有上限。邊收邊看，超過就當成失敗
    public static String readLimited(ResponseBody body, long maxBytes) throws IOException {
        if (body.contentLength() > maxBytes || body.source().request(maxBytes + 1)) {
            LimeLog.warning("[VIPLE-HTTP] response larger than " + maxBytes + " bytes - aborted");
            throw new IOException("Response too large");
        }
        return body.string();
    }

    private String openHttpConnectionToString(OkHttpClient client, HttpUrl baseUrl, String path, String query) throws IOException {
        try {
            ResponseBody resp = openHttpConnection(client, baseUrl, path, query);
            String respString;
            try {
                respString = readLimited(resp, baseUrl.isHttps() ? MAX_RESPONSE_BYTES : MAX_UNVERIFIED_RESPONSE_BYTES);
            } finally {
                resp.close();
            }

            if (verbose && !path.equals("serverinfo")) {
                if (isSensitiveVerbosePath(path)) {
                    LimeLog.info(path + " -> <" + respString.length() + " chars; query and response redacted>");
                } else {
                    LimeLog.info(getCompleteUrl(baseUrl, path, query)+" -> "+respString);
                }
            }

            return respString;
        } catch (IOException e) {
            if (verbose && !path.equals("serverinfo")) {
                if (isSensitiveVerbosePath(path)) {
                    // 例外的 message 也可能帶完整 URL（含 rikey），只記類別名。
                    LimeLog.warning(path + " failed: " + e.getClass().getSimpleName());
                } else {
                    LimeLog.warning(getCompleteUrl(baseUrl, path, query)+" -> "+e.getMessage());
                    e.printStackTrace();
                }
            }
            
            throw e;
        }
    }

    /**
     * §TS-PUNCH：開場前請主機立刻對這條連線的來源位址打一輪洞（GET /viple/tspunch，不帶參數）。
     * 用跟 /launch 同一套釘選憑證與 client cert 的 HTTPS，但自己一顆短逾時 OkHttpClient；
     * 每次呼叫端都建獨立的 NvHTTP，不會跟 /launch 共用被鎖住的物件。gate 讓呼叫端在送出前後登記
     * 正在跑的 Call，取消時可以直接 cancel()。不印 URL／位址。
     */
    public interface HostPunchCallGate {
        /** 回 false＝已經停止，不要送出這個請求。 */
        boolean beforeExecute(Call call);

        /** 請求已結束（或沒送出），之後不必再取消這個 Call。 */
        void afterExecute(Call call);
    }

    String requestHostPunch(int connectTimeoutMs, int readTimeoutMs, int callTimeoutMs,
                            HostPunchCallGate gate) throws IOException {
        if (httpsPort <= 0) {
            throw new IOException("HTTPS port unknown");
        }
        HttpUrl httpsUrl = new HttpUrl.Builder()
                .scheme("https")
                .host(baseUrlHttp.host())
                .port(httpsPort)
                .build();
        OkHttpClient shortClient = httpClientLongConnectTimeout.newBuilder()
                .connectTimeout(connectTimeoutMs, TimeUnit.MILLISECONDS)
                .readTimeout(readTimeoutMs, TimeUnit.MILLISECONDS)
                .callTimeout(callTimeoutMs, TimeUnit.MILLISECONDS)
                .build();
        Request request = new Request.Builder()
                .url(httpsUrl.newBuilder().addPathSegments("viple/tspunch").build())
                .get()
                .build();
        Call call = performAndroidTlsHack(shortClient).newCall(request);
        if (gate != null && !gate.beforeExecute(call)) {
            throw new IOException("Host punch cancelled");
        }
        try {
            Response response = call.execute();
            try {
                X509Certificate renewed = trustManager.takeReissued();
                if (renewed != null && PinnedCert.matches(serverCert, renewed)) {
                    serverCert = renewed;
                }
                ResponseBody body = response.body();
                if (response.isSuccessful()) {
                    if (body == null) {
                        return "";
                    }
                    return readLimited(body, MAX_RESPONSE_BYTES);
                }
                int code = response.code();
                if (code == 404) {
                    throw new FileNotFoundException("viple/tspunch");
                }
                throw new HostHttpResponseException(code, response.message());
            } finally {
                response.close();
            }
        } finally {
            if (gate != null) {
                gate.afterExecute(call);
            }
        }
    }

    public String getServerVersion(String serverInfo) throws XmlPullParserException, IOException {
        // appversion is present in all supported GFE versions
        return getXmlString(serverInfo, "appversion", true);
    }

    public PairingManager.PairState getPairState() throws IOException, XmlPullParserException {
        return getPairState(getServerInfo(true));
    }

    public PairingManager.PairState getPairState(String serverInfo) throws IOException, XmlPullParserException {
        // appversion is present in all supported GFE versions
        return NvHTTP.getXmlString(serverInfo, "PairStatus", true).equals("1") ?
                PairState.PAIRED : PairState.NOT_PAIRED;
    }
    
    public long getMaxLumaPixelsH264(String serverInfo) throws XmlPullParserException, IOException {
        // MaxLumaPixelsH264 wasn't present on old GFE versions
        String str = getXmlString(serverInfo, "MaxLumaPixelsH264", false);
        if (str != null) {
            // §REVIEW-1215 R040：主機回了非數字時原本丟 unchecked NumberFormatException；當成沒這個欄位。
            try {
                return Long.parseLong(str.trim());
            } catch (NumberFormatException e) {
                return 0;
            }
        } else {
            return 0;
        }
    }
    
    public long getMaxLumaPixelsHEVC(String serverInfo) throws XmlPullParserException, IOException {
        // MaxLumaPixelsHEVC wasn't present on old GFE versions
        String str = getXmlString(serverInfo, "MaxLumaPixelsHEVC", false);
        if (str != null) {
            // §REVIEW-1215 R040：同上，非數字當成 0，不要讓輪詢或連線執行緒被 unchecked 例外結束。
            try {
                return Long.parseLong(str.trim());
            } catch (NumberFormatException e) {
                return 0;
            }
        } else {
            return 0;
        }
    }

    // Possible meaning of bits
    // Bit 0: H.264 Baseline
    // Bit 1: H.264 High
    // ----
    // Bit 8: HEVC Main
    // Bit 9: HEVC Main10
    // Bit 10: HEVC Main10 4:4:4
    // Bit 11: ???
    public long getServerCodecModeSupport(String serverInfo) throws XmlPullParserException, IOException {
        // ServerCodecModeSupport wasn't present on old GFE versions
        String str = getXmlString(serverInfo, "ServerCodecModeSupport", false);
        if (str != null) {
            // §REVIEW-1215 R040：startApp() 直接拿這個值做位元運算，主機回非數字時原本會讓連線執行緒
            // 以 NumberFormatException 結束、UI 卡在連線中；格式不對就當成不支援（0）。
            try {
                return Long.parseLong(str.trim());
            } catch (NumberFormatException e) {
                return 0;
            }
        } else {
            return 0;
        }
    }
    
    public String getGpuType(String serverInfo) throws XmlPullParserException, IOException {
        // ServerCodecModeSupport wasn't present on old GFE versions
        return getXmlString(serverInfo, "gputype", false);
    }

    public String getGfeVersion(String serverInfo) throws XmlPullParserException, IOException {
        // ServerCodecModeSupport wasn't present on old GFE versions
        return getXmlString(serverInfo, "GfeVersion", false);
    }
    
    public boolean supports4K(String serverInfo) throws XmlPullParserException, IOException {
        // Only allow 4K on GFE 3.x. GfeVersion wasn't present on very old versions of GFE.
        String gfeVersionStr = getXmlString(serverInfo, "GfeVersion", false);
        if (gfeVersionStr == null || gfeVersionStr.startsWith("2.")) {
            return false;
        }

        return true;
    }

    public int getCurrentGame(String serverInfo) throws IOException, XmlPullParserException {
        // GFE 2.8 started keeping currentgame set to the last game played. As a result, it no longer
        // has the semantics that its name would indicate. To contain the effects of this change as much
        // as possible, we'll force the current game to zero if the server isn't in a streaming session.
        if (getXmlString(serverInfo, "state", true).endsWith("_SERVER_BUSY")) {
            // §REVIEW-1213 M1：currentgame 不是數字時原本丟 NumberFormatException
            // （unchecked），輪詢執行緒會死掉、連線停在轉圈。當成沒有執行中的遊戲。
            return parseDecimalOrZero(getXmlString(serverInfo, "currentgame", true));
        }
        else {
            return 0;
        }
    }

    public int getHttpsPort(String serverInfo) {
        try {
            // §REVIEW-1207：欄位缺少或不是 1–65535 的數字時，原本會丟出 unchecked 例外（HttpUrl 也不收範圍外的埠），
            // 一路衝出輪詢執行緒；一律退回預設埠
            String v = getXmlString(serverInfo, "HttpsPort", true);
            int port = v != null ? Integer.parseInt(v.trim()) : DEFAULT_HTTPS_PORT;
            return (port > 0 && port <= 65535) ? port : DEFAULT_HTTPS_PORT;
        } catch (NumberFormatException e) {
            return DEFAULT_HTTPS_PORT;
        } catch (XmlPullParserException e) {
            e.printStackTrace();
            return DEFAULT_HTTPS_PORT;
        } catch (IOException e) {
            e.printStackTrace();
            return DEFAULT_HTTPS_PORT;
        }
    }

    public int getExternalPort(String serverInfo) {
        // This is an extension which is not present in GFE. It is present for Sunshine to be able
        // to support dynamic HTTP WAN ports without requiring the user to manually enter the port.
        try {
            // §REVIEW-1213 M1：非數字或超出範圍時原本丟 NumberFormatException（unchecked），
            // 讓輪詢／連線執行緒直接結束；一律退回目前的 HTTP 埠。
            String v = getXmlString(serverInfo, "ExternalPort", true);
            int port = Integer.parseInt(v.trim());
            return (port > 0 && port <= 65535) ? port : baseUrlHttp.port();
        } catch (NumberFormatException | NullPointerException e) {
            return baseUrlHttp.port();
        } catch (XmlPullParserException e) {
            // Expected on non-Sunshine servers
            return baseUrlHttp.port();
        } catch (IOException e) {
            e.printStackTrace();
            return baseUrlHttp.port();
        }
    }

    /**
     * Get an app by ID
     * @param appId The ID of the app
     * @see #getAppByName(String) for alternative.
     * @return app details, or null if no app with that ID exists
     */
    public NvApp getAppById(int appId) throws IOException, XmlPullParserException {
        LinkedList<NvApp> appList = getAppList();
        for (NvApp appFromList : appList) {
            if (appFromList.getAppId() == appId) {
                return appFromList;
            }
        }
        return null;
    }

    /**
     * Get an app by name
     * NOTE: It is perfectly valid for multiple apps to have the same name,
     * this function will only return the first one it finds.
     * Consider using getAppById instead.
     * @param appName The name of the app
     * @see #getAppById(int) for alternative.
     * @return app details, or null if no app with that name exists
     */
    public NvApp getAppByName(String appName) throws IOException, XmlPullParserException {
        LinkedList<NvApp> appList = getAppList();
        for (NvApp appFromList : appList) {
            if (appFromList.getAppName().equalsIgnoreCase(appName)) {
                return appFromList;
            }
        }
        return null;
    }

    public PairingManager getPairingManager() {
        return pm;
    }
    
    public static LinkedList<NvApp> getAppListByReader(Reader r) throws XmlPullParserException, IOException {
        XmlPullParserFactory factory = XmlPullParserFactory.newInstance();
        factory.setNamespaceAware(true);
        XmlPullParser xpp = factory.newPullParser();

        xpp.setInput(r);
        int eventType = xpp.getEventType();
        LinkedList<NvApp> appList = new LinkedList<NvApp>();
        Stack<String> currentTag = new Stack<String>();
        boolean rootTerminated = false;

        while (eventType != XmlPullParser.END_DOCUMENT) {
            switch (eventType) {
            case (XmlPullParser.START_TAG):
                if (xpp.getName().equals("root")) {
                    verifyResponseStatus(xpp);
                }
                currentTag.push(xpp.getName());
                if (xpp.getName().equals("App")) {
                    appList.addLast(new NvApp());
                }
                break;
            case (XmlPullParser.END_TAG):
                currentTag.pop();
                if (xpp.getName().equals("root")) {
                    rootTerminated = true;
                }
                break;
            case (XmlPullParser.TEXT):
                // §REVIEW-1215 R040：排版用的空白文字節點（`<root>` 與第一個 `<App>` 之間、或
                // `</root>` 之後）會讓 appList 還是空的，原本 appList.getLast() 丟 NoSuchElementException；
                // 堆疊為空時 currentTag.peek() 也會丟 EmptyStackException。兩個都先擋掉。
                if (currentTag.isEmpty() || appList.isEmpty()) {
                    break;
                }
                String tag = currentTag.peek();
                NvApp app = appList.getLast();
                if (tag.equals("AppTitle")) {
                    app.setAppName(xpp.getText());
                } else if (tag.equals("ID")) {
                    app.setAppId(xpp.getText());
                } else if (tag.equals("IsHdrSupported")) {
                    app.setHdrSupported(xpp.getText().equals("1"));
                } else if (tag.equals("IsVr")) {
                    app.setVr(xpp.getText().equals("1"));
                } else if (tag.equals("VrKind")) {
                    // §VR-UNIFY：only／optional；平面 app host 不送這個元素。
                    app.setVrKind(xpp.getText());
                } else if (tag.equals("AliasName")) {
                    // 各語言名稱（lang 不影響搜尋，不存）；空字串與每款上限在 NvApp 那邊擋
                    app.addAliasName(xpp.getText());
                }
                // VipleStream H Phase 2: parse provenance + Steam fields
                // emitted by Sunshine when the app comes from the
                // auto-import scanner. Upstream Sunshine never emits
                // these tags, so older hosts just don't trigger these
                // branches and the fields stay at their defaults.
                else if (tag.equals("Source")) {
                    app.setSource(xpp.getText());
                } else if (tag.equals("SteamAppId")) {
                    app.setSteamAppId(xpp.getText());
                } else if (tag.equals("SteamOwners")) {
                    app.setSteamOwners(xpp.getText());
                } else if (tag.equals("LastPlayed")) {
                    app.setLastPlayed(xpp.getText());
                } else if (tag.equals("Playtime")) {
                    app.setPlaytimeMinutes(xpp.getText());
                }
                break;
            }
            eventType = xpp.next();
        }
        
        // Throw a malformed XML exception if we've not seen the root tag ended
        if (!rootTerminated) {
            throw new XmlPullParserException("Malformed XML: Root tag was not terminated");
        }
        
        // Ensure that all apps in the list are initialized
        ListIterator<NvApp> i = appList.listIterator();
        while (i.hasNext()) {
            NvApp app = i.next();
            
            // Remove uninitialized apps
            if (!app.isInitialized()) {
                LimeLog.warning("GFE returned incomplete app: "+app.getAppId()+" "+app.getAppName());
                i.remove();
            }
        }
        
        return appList;
    }
    
    public String getAppListRaw() throws IOException {
        // locnames=1：請主機多送各語言名稱（<AliasName>，只供搜尋）；原始 XML 寫進快取檔時會一起存，
        // 舊快取沒有別名元素時解析出來是空的，搜尋照舊只比對名稱
        return openHttpConnectionToString(httpClientLongConnectTimeout, getHttpsUrl(true), "applist", "locnames=1");
    }

    // §VR-FLAT-HIDE：host 的一般清單不再列只能用 VR 玩的遊戲。能開 VR 的裝置（Quest、接了眼鏡）用 vr=1 抓，才看得到它們。
    public String getAppListRaw(boolean vr) throws IOException {
        if (!vr) {
            return getAppListRaw();
        }
        return openHttpConnectionToString(httpClientLongConnectTimeout, getHttpsUrl(true), "applist", "vr=1&locnames=1");
    }
    
    // §QUEST-VR：vr=1 時 host 在標準清單之外加上 VR 專用的 app（例如 SteamVR Home）。
    // 一般清單不帶這個參數，query 與原本相同。不寫進快取檔：快取是給 2D 介面用的。
    public LinkedList<NvApp> getVrAppList() throws HostHttpResponseException, IOException, XmlPullParserException {
        return getAppListByReader(new StringReader(
                openHttpConnectionToString(httpClientLongConnectTimeout, getHttpsUrl(true), "applist", "vr=1&locnames=1")));
    }

    public LinkedList<NvApp> getAppList() throws HostHttpResponseException, IOException, XmlPullParserException {
        if (verbose) {
            // Use the raw function so the app list is printed
            return getAppListByReader(new StringReader(getAppListRaw()));
        }
        else {
            try (final ResponseBody resp = openHttpConnection(httpClientLongConnectTimeout, getHttpsUrl(true), "applist", "locnames=1")) {
                return getAppListByReader(new InputStreamReader(resp.byteStream()));
            }
        }
    }

    String executePairingCommand(String additionalArguments, boolean enableReadTimeout) throws HostHttpResponseException, IOException {
        return openHttpConnectionToString(enableReadTimeout ? httpClientLongConnectTimeout : httpClientPairPinWait,
                baseUrlHttp, "pair", "devicename=roth&updateState=1&" + additionalArguments);
    }

    String executePairingChallenge() throws HostHttpResponseException, IOException {
        return openHttpConnectionToString(httpClientLongConnectTimeout, getHttpsUrl(true),
                "pair", "devicename=roth&updateState=1&phrase=pairchallenge");
    }

    public void unpair() throws IOException {
        openHttpConnectionToString(httpClientLongConnectTimeout, baseUrlHttp, "unpair");
    }
    
    public InputStream getBoxArt(NvApp app) throws IOException {
        ResponseBody resp = openHttpConnection(httpClientLongConnectTimeout, getHttpsUrl(true), "appasset", "appid=" + app.getAppId() + "&AssetType=2&AssetIdx=0");
        return resp.byteStream();
    }
    
    public int getServerMajorVersion(String serverInfo) throws XmlPullParserException, IOException {
        return getServerAppVersionQuad(serverInfo)[0];
    }
    
    public int[] getServerAppVersionQuad(String serverInfo) throws XmlPullParserException, IOException {
        String serverVersion = getServerVersion(serverInfo);
        if (serverVersion == null) {
            throw new IllegalArgumentException("Missing server version field");
        }
        String[] serverVersionSplit = serverVersion.split("\\.");
        if (serverVersionSplit.length != 4) {
            throw new IllegalArgumentException("Malformed server version field: "+serverVersion);
        }
        int[] ret = new int[serverVersionSplit.length];
        for (int i = 0; i < ret.length; i++) {
            // §REVIEW-1215 R040：主機回 "1.x.2.3" 這類非數字時原本丟 unchecked NumberFormatException，
            // 配對執行緒（PcView 只接 XmlPullParserException／IOException）會直接結束；改用宣告內的例外。
            try {
                ret[i] = Integer.parseInt(serverVersionSplit[i].trim());
            } catch (NumberFormatException e) {
                throw new XmlPullParserException("Malformed server version field: " + serverVersion);
            }
        }
        return ret;
    }

    final private static char[] hexArray = "0123456789ABCDEF".toCharArray();
    private static String bytesToHex(byte[] bytes) {
        char[] hexChars = new char[bytes.length * 2];
        for ( int j = 0; j < bytes.length; j++ ) {
            int v = bytes[j] & 0xFF;
            hexChars[j * 2] = hexArray[v >>> 4];
            hexChars[j * 2 + 1] = hexArray[v & 0x0F];
        }
        return new String(hexChars);
    }
    
    // §STREAM-ID：不含 0／O／1／I。32 個符號，byte & 31 沒有餘數偏差。
    private static final String VIPLE_STREAM_ALPHABET = "ABCDEFGHJKLMNPQRSTUVWXYZ23456789";

    public static boolean isVipleStreamId(String id) {
        if (id == null || id.length() != 12) {
            return false;
        }
        for (int i = 0; i < 12; i++) {
            if (VIPLE_STREAM_ALPHABET.indexOf(id.charAt(i)) < 0) {
                return false;
            }
        }
        return true;
    }

    // 同一個 ConnectionContext 只產生一次。不合格或還沒有才產生。
    public static String ensureVipleStreamId(ConnectionContext context) {
        if (context == null) {
            return null;
        }
        if (isVipleStreamId(context.vipleStreamId)) {
            return context.vipleStreamId;
        }
        byte[] raw = new byte[12];
        new SecureRandom().nextBytes(raw);
        char[] out = new char[12];
        for (int i = 0; i < 12; i++) {
            out[i] = VIPLE_STREAM_ALPHABET.charAt(raw[i] & 31);
        }
        context.vipleStreamId = new String(out);
        return context.vipleStreamId;
    }

    public static String vipleStreamQuery(ConnectionContext context) {
        String id = ensureVipleStreamId(context);
        if (!isVipleStreamId(id)) {
            return "";
        }
        return "&vipleStreamId=" + id;
    }

    public boolean launchApp(ConnectionContext context, String verb, int appId, boolean enableHdr) throws IOException, XmlPullParserException {
        // §QUEST-VR：Steam 自己的 VR 串流還開著時 host 回 VRLINK_ACTIVE。Qt 會把 vrForce 設上再送一次。
        VrLaunchConfig vrLaunch = context.streamConfig.getVrLaunch();
        try {
            return launchAppOnce(context, verb, appId, enableHdr, vrLaunch);
        } catch (HostHttpResponseException e) {
            String status = e.getErrorMessage();
            if (vrLaunch != null && !vrLaunch.force && status != null && status.contains("VRLINK_ACTIVE")) {
                vrLaunch.force = true;
                LimeLog.info("[VIPLE-VR-SESSION] host busy with Steam's own VR streaming; retrying " + verb + " with vrForce=1");
                return launchAppOnce(context, verb, appId, enableHdr, vrLaunch);
            }
            throw e;
        }
    }

    private boolean launchAppOnce(ConnectionContext context, String verb, int appId, boolean enableHdr, VrLaunchConfig vrLaunch) throws IOException, XmlPullParserException {
        // Using an FPS value over 60 causes SOPS to default to 720p60,
        // so force it to 0 to ensure the correct resolution is set. We
        // used to use 60 here but that locked the frame rate to 60 FPS
        // on GFE 3.20.3.
        int fps = context.isNvidiaServerSoftware && context.streamConfig.getLaunchRefreshRate() > 60 ?
                0 : context.streamConfig.getLaunchRefreshRate();

        boolean enableSops = context.streamConfig.getSops();
        if (context.isNvidiaServerSoftware) {
            // Using an unsupported resolution (not 720p, 1080p, or 4K) causes
            // GFE to force SOPS to 720p60. This is fine for < 720p resolutions like
            // 360p or 480p, but it is not ideal for 1440p and other resolutions.
            // When we detect an unsupported resolution, disable SOPS unless it's under 720p.
            // FIXME: Detect support resolutions using the serverinfo response, not a hardcoded list
            if (context.negotiatedWidth * context.negotiatedHeight > 1280 * 720 &&
                    context.negotiatedWidth * context.negotiatedHeight != 1920 * 1080 &&
                    context.negotiatedWidth * context.negotiatedHeight != 3840 * 2160) {
                LimeLog.info("Disabling SOPS due to non-standard resolution: "+context.negotiatedWidth+"x"+context.negotiatedHeight);
                enableSops = false;
            }
        }

        // §QUEST-VR：vrLaunch == null 時尾端是空字串，query 與改動前逐字相同。
        String vrQuery = vrLaunch != null ? vrLaunch.toQuery() : "";

        // §FLAT-FRUC-SRV（2026-12-01）：平面場次、補幀開著、server 宣告支援（0x1000）才要求。
        // 每次 /launch、/resume 前先清掉上一個場次的狀態；回應有 <VipleStreamFlatFrucSrv>1 才算成立。
        FlatMvStore.reset();
        final boolean flatFrucSrvAsked = FlatFrucLaunch.shouldAsk(vrLaunch != null,
                context.streamConfig.getFrucServerAssist(), context.serverVipleStreamVr);
        final int flatFrucCodec = context.streamConfig.getFrucServerAssistCodec();

        // §Q-DUP：使用者選了每條路同時送（排程值 3）、啟用 MPQUIC、非 VR 才提 quicDup=1。
        // Android 沒有平面多連線、也沒有 host MPQUIC 能力旗標，成不成立由 host 回應元素決定。
        final boolean quicDupAsked = vrLaunch == null
                && context.streamConfig.getMpQuicEnabled()
                && context.streamConfig.getMpQuicScheduler() == 3;
        // §Q-PUNCH：啟用 MPQUIC、非 VR 就提（不要求排程值 3；備援模式的第二條路也要能打洞）
        final boolean quicPunchAsked = vrLaunch == null
                && context.streamConfig.getMpQuicEnabled();
        context.quicDup = false;
        context.quicDupInput = false;  // §Q-DUP-INPUT：每次先清（比照 quicDup）
        context.quicPunch = false;  // §Q-PUNCH：每次先清（比照 quicDupInput）
        // §CLIENT-CURSOR：設定開、非 VR 才提 clientCursor=1；結果先清回 false（比照 quicDup）
        final boolean clientCursorAsked = context.streamConfig.getClientCursor() && vrLaunch == null;
        context.clientCursor = false;

        String xmlStr = openHttpConnectionToString(httpClientLongConnectNoReadTimeout, getHttpsUrl(true), verb,
            "appid=" + appId +
            "&mode=" + context.negotiatedWidth + "x" + context.negotiatedHeight + "x" + fps +
            "&additionalStates=1&sops=" + (enableSops ? 1 : 0) +
            "&rikey="+bytesToHex(context.riKey.getEncoded()) +
            "&rikeyid="+context.riKeyId +
            (!enableHdr ? "" : "&hdrMode=1&clientHdrCapVersion=0&clientHdrCapSupportedFlagsInUint32=0&clientHdrCapMetaDataId=NV_STATIC_METADATA_TYPE_1&clientHdrCapDisplayData=0x0x0x0x0x0x0x0x0x0x0") +
            "&localAudioPlayMode=" + (context.streamConfig.getPlayLocalAudio() ? 1 : 0) +
            "&surroundAudioInfo=" + context.streamConfig.getAudioConfiguration().getSurroundAudioInfo() +
            "&remoteControllersBitmap=" + context.streamConfig.getAttachedGamepadMask() +
            "&gcmap=" + context.streamConfig.getAttachedGamepadMask() +
            "&gcpersist="+(context.streamConfig.getPersistGamepadsAfterDisconnect() ? 1 : 0) +
            (context.takeover ? "&takeover=1" : "") +
            MoonBridge.getLaunchUrlQueryParameters() +
            vrQuery +
            vipleStreamQuery(context) +  // §STREAM-ID：字元集不含保留字，不必再編碼
            (com.limelight.relay.RelayTunnelPeers.validId(context.relayTcpPeerUuid)
                    ? "&" + com.limelight.relay.RelayTunnelPeers.PARAM_NAME + "=" + context.relayTcpPeerUuid
                    : "") +
            FlatFrucLaunch.query(flatFrucSrvAsked, flatFrucCodec, context.streamConfig.getFrucServerAssistRatio()) +
            (quicDupAsked ? "&quicDup=1&quicDupInput=1" : "")  // §Q-DUP-INPUT：帶了代表看得懂 <VipleStreamQuicDupInput>
            + (quicPunchAsked ? "&quicPunch=1" : "")  // §Q-PUNCH
            + (clientCursorAsked ? "&clientCursor=1" : ""));  // §CLIENT-CURSOR
        // §QUEST-VR：為什麼只在 VR 檢查——Sunshine 的錯誤是 HTTP 200，status_code 寫在 root。
        // 不檢查的話 VRLINK_ACTIVE 只會讓 launchApp 回 false，vrForce 重試不會發生。
        // 一般 session 不走這裡，成敗仍只看 gamesession／resume 是不是 0。
        if (vrLaunch != null) {
            throwIfVrHostError(xmlStr);
        }
        // §FLAT-FRUC-SRV：要求了才讀回應元素；沒談成的由 NvConnection 改收全幀。
        if (flatFrucSrvAsked) {
            FlatFrucLaunch.readAnswer(getXmlString(xmlStr, FlatFrucLaunch.ANSWER_TAG, false),
                    getXmlString(xmlStr, FlatFrucLaunch.REASON_TAG, false),
                    flatFrucCodec, context.serverVipleStreamVr);
        }
        // §REVIEW-1213 H4：每次都先清掉，不沿用上一台 host 的指紋
        context.quicCertSha256 = null;
        if ((verb.equals("launch") && !getXmlString(xmlStr, "gamesession", true).equals("0") ||
                (verb.equals("resume") && !getXmlString(xmlStr, "resume", true).equals("0")))) {
            // sessionUrl0 will be missing for older GFE versions
            context.rtspSessionUrl = getXmlString(xmlStr, "sessionUrl0", false);
            // §REVIEW-1213 H4：host（2.1.14 起）在已配對的回應帶 QUIC 憑證指紋；舊 host 沒有這個元素
            context.quicCertSha256 = getXmlString(xmlStr, "VipleStreamQuicCertSha256", false);
            // §Q-DUP：提了 quicDup=1 而且回 <VipleStreamQuicDup>1 才啟用；沒元素就照舊備援切換
            String quicDupReply = getXmlString(xmlStr, "VipleStreamQuicDup", false);
            context.quicDup = quicDupAsked && quicDupReply != null && "1".equals(quicDupReply.trim());
            // §Q-DUP-INPUT：host 另回 <VipleStreamQuicDupInput>1 才算（值不裝進 QuicDup，
            // 舊 client 只認精確的 "1"，改成 2 會連影音 dup 一起失去）；沒元素輸入維持單路
            String quicDupInputReply = getXmlString(xmlStr, "VipleStreamQuicDupInput", false);
            context.quicDupInput = context.quicDup && quicDupInputReply != null
                    && "1".equals(quicDupInputReply.trim());
            // §Q-PUNCH：另一個元素才算（不要求 quicDup；舊 host 沒有＝只試固定位址）
            String quicPunchReply = getXmlString(xmlStr, "VipleStreamQuicPunch", false);
            context.quicPunch = quicPunchAsked && quicPunchReply != null && "1".equals(quicPunchReply.trim());
            LimeLog.info("[VIPLE-MPQUIC] §Q-DUP: " + (context.quicDup ? "on" : "off")
                    + " (asked=" + quicDupAsked + ", scheduler="
                    + context.streamConfig.getMpQuicScheduler()
                    + ", dupInput=" + context.quicDupInput + ")");
            LimeLog.info("[VIPLE-MPQUIC] §Q-PUNCH: " + (context.quicPunch ? "on" : "off")
                    + " (asked=" + quicPunchAsked + ")");
            // §CLIENT-CURSOR：提了 clientCursor=1 而且 host 回 <VipleStreamClientCursor>1 才啟用；沒元素就維持關
            String clientCursorReply = getXmlString(xmlStr, "VipleStreamClientCursor", false);
            context.clientCursor = clientCursorAsked && clientCursorReply != null && "1".equals(clientCursorReply.trim());
            LimeLog.info("[VIPLE-CLIENT-CURSOR] " + (context.clientCursor ? "on" : "off")
                    + " (asked=" + clientCursorAsked + ", hostReply=" + (context.clientCursor ? "accepted" : "none") + ")");
            // §QUEST-VR：沒要求 VR 就不讀這個元素，避免多一次解析改到一般 session 的失敗路徑。
            if (vrLaunch != null) {
                context.vrSession = VrSessionInfo.parse(getXmlString(xmlStr, "VipleStreamVRSession", false));
            }
            return true;
        }
        else {
            return false;
        }
    }
    
    public boolean quitApp() throws IOException, XmlPullParserException {
        String xmlStr = openHttpConnectionToString(httpClientQuitTimeout, getHttpsUrl(true), "cancel");
        if (getXmlString(xmlStr, "cancel", true).equals("0")) {
            return false;
        }

        // Newer GFE versions will just return success even if quitting fails
        // if we're not the original requestor.
        if (getCurrentGame(getServerInfo(true)) != 0) {
            // Generate a synthetic GfeResponseException letting the caller know
            // that they can't kill someone else's stream.
            throw new HostHttpResponseException(599, "");
        }

        return true;
    }

    // ── VipleStream H.4: Steam profile + async account-switch endpoints ─────
    //
    // Mirrors moonlight-qt's NvHTTP::getSteamProfiles + startSteamSwitch +
    // pollSteamSwitchStatus.  Server-side spec lives in Sunshine/src/nvhttp.cpp
    // (steamprofiles<T>, steamswitch<T>, steamswitch_status<T>).
    //
    // All three return parsed Java objects on 200; throw HostHttpResponseException
    // on non-200 (caller toasts statusMessage and rolls back the dropdown).

    /**
     * Fetch the host's Steam profile list + currently-active steam_id3 in one
     * round-trip.  Returns empty list when the host isn't a VipleStream peer
     * (HTTPS endpoint missing → IOException on caller's side, NOT here).
     *
     * @return parsed profiles with `current=true` set on the active one.
     *         Empty list if host returned 200 but no <profile> entries.
     */
    public LinkedList<SteamProfile> getSteamProfiles() throws IOException, XmlPullParserException {
        String xml = openHttpConnectionToString(httpClientLongConnectTimeout, getHttpsUrl(true), "steamprofiles");
        return getSteamProfileListByReader(new StringReader(xml));
    }

    /**
     * POST-equivalent (we use GET to match Sunshine's existing endpoint
     * convention) to /steamswitch?account=X. Returns a status snapshot
     * containing the task_id the caller polls with
     * pollSteamSwitchStatus(). Server returns within ~50 ms regardless
     * of how long the actual switch will take.
     */
    public SteamSwitchStatus startSteamSwitch(String accountName) throws IOException, XmlPullParserException {
        String xml = openHttpConnectionToString(httpClientLongConnectTimeout, getHttpsUrl(true),
                "steamswitch", "account=" + URLEncoder.encode(accountName, "UTF-8"));
        return parseSteamSwitchXml(xml);
    }

    /**
     * Poll /steamswitch/status?id=task_id. Returns the live state. Caller
     * loops on this every ~1 s until status.isTerminal() is true.
     */
    public SteamSwitchStatus pollSteamSwitchStatus(String taskId) throws IOException, XmlPullParserException {
        String xml = openHttpConnectionToString(httpClientLongConnectTimeout, getHttpsUrl(true),
                "steamswitch/status", "id=" + URLEncoder.encode(taskId, "UTF-8"));
        return parseSteamSwitchXml(xml);
    }

    /**
     * Parse /steamswitch + /steamswitch/status response XML.  Schema is
     * a flat list of fields under <root>:
     *   task_id, state, message, error, account_name, persona_name,
     *   target_steam_id3, current_user_after, http_status, elapsed_ms,
     *   finished_ms.
     */
    static SteamSwitchStatus parseSteamSwitchXml(String xml) throws XmlPullParserException, IOException {
        SteamSwitchStatus s = new SteamSwitchStatus();
        s.taskId           = nullToEmpty(getXmlString(xml, "task_id", false));
        s.state            = nullToEmpty(getXmlString(xml, "state", false));
        s.message          = nullToEmpty(getXmlString(xml, "message", false));
        s.error            = nullToEmpty(getXmlString(xml, "error", false));
        s.accountName      = nullToEmpty(getXmlString(xml, "account_name", false));
        s.personaName      = nullToEmpty(getXmlString(xml, "persona_name", false));
        s.currentUserAfter = nullToEmpty(getXmlString(xml, "current_user_after", false));
        s.httpStatus       = parseIntOrZero(getXmlString(xml, "http_status", false));
        s.elapsedMs        = parseLongOrNeg(getXmlString(xml, "elapsed_ms", false));
        s.finishedMs       = parseLongOrNeg(getXmlString(xml, "finished_ms", false));
        return s;
    }

    private static String nullToEmpty(String s) { return s == null ? "" : s; }

    private static int parseIntOrZero(String s) {
        if (s == null || s.isEmpty()) return 0;
        try { return Integer.parseInt(s); } catch (NumberFormatException e) { return 0; }
    }

    private static long parseLongOrNeg(String s) {
        if (s == null || s.isEmpty()) return -1;
        try { return Long.parseLong(s); } catch (NumberFormatException e) { return -1; }
    }

    /**
     * Parse /steamprofiles XML.  Schema:
     *   <root status_code="200">
     *     <steam_running>1</steam_running>
     *     <current_user>12345678</current_user>       ← steam_id3
     *     <profiles>
     *       <profile>
     *         <steam_id3>...</steam_id3>
     *         <steam_id64>...</steam_id64>
     *         <account_name>...</account_name>
     *         <persona_name>...</persona_name>
     *         <remember_password>1</remember_password>
     *         <switchable>1</switchable>
     *         <most_recent>1</most_recent>
     *         <last_login>...</last_login>
     *       </profile>
     *       ...
     *     </profiles>
     *   </root>
     *
     * `current_user` is read first, then each <profile> block; profile.current
     * is set to (steam_id3 == current_user).  When current_user is empty we
     * just leave all current=false (UI shows no highlight).
     */
    public static LinkedList<SteamProfile> getSteamProfileListByReader(Reader r) throws XmlPullParserException, IOException {
        XmlPullParserFactory factory = XmlPullParserFactory.newInstance();
        factory.setNamespaceAware(true);
        XmlPullParser xpp = factory.newPullParser();
        xpp.setInput(r);

        int eventType = xpp.getEventType();
        LinkedList<SteamProfile> profiles = new LinkedList<>();
        Stack<String> currentTag = new Stack<>();
        boolean rootTerminated = false;
        String currentUserSteamId3 = "";

        while (eventType != XmlPullParser.END_DOCUMENT) {
            switch (eventType) {
            case XmlPullParser.START_TAG:
                if (xpp.getName().equals("root")) {
                    verifyResponseStatus(xpp);
                }
                currentTag.push(xpp.getName());
                if (xpp.getName().equals("profile")) {
                    profiles.addLast(new SteamProfile());
                }
                break;
            case XmlPullParser.END_TAG:
                currentTag.pop();
                if (xpp.getName().equals("root")) {
                    rootTerminated = true;
                }
                break;
            case XmlPullParser.TEXT: {
                // §REVIEW-1215 R040：文件前後的空白文字節點會讓堆疊是空的，currentTag.peek() 原本丟
                // EmptyStackException。沒有目前 tag 的文字節點直接忽略。
                if (currentTag.isEmpty()) {
                    break;
                }
                String tag = currentTag.peek();
                String text = xpp.getText();
                // current_user lives at root level (sibling of <profiles>)
                if (tag.equals("current_user") && profiles.isEmpty()) {
                    currentUserSteamId3 = text;
                } else if (!profiles.isEmpty()) {
                    SteamProfile p = profiles.getLast();
                    if      (tag.equals("steam_id3"))         p.steamId3 = text;
                    else if (tag.equals("steam_id64"))        p.steamId64 = text;
                    else if (tag.equals("account_name"))      p.accountName = text;
                    else if (tag.equals("persona_name"))      p.personaName = text;
                    else if (tag.equals("remember_password")) p.rememberPassword = "1".equals(text);
                    else if (tag.equals("switchable"))        { /* alias for remember_password */ }
                    else if (tag.equals("most_recent"))       p.mostRecent = "1".equals(text);
                    else if (tag.equals("last_login"))        {
                        try { p.lastLogin = Long.parseLong(text); } catch (NumberFormatException e) { /* keep 0 */ }
                    }
                }
                break;
            }
            }
            eventType = xpp.next();
        }
        if (!rootTerminated) {
            throw new XmlPullParserException("Malformed XML: Root tag was not terminated");
        }

        // Mark the active profile.  current_user MAY be empty (Steam not
        // logged in on host); in that case no profile gets current=true.
        if (currentUserSteamId3 != null && !currentUserSteamId3.isEmpty()) {
            for (SteamProfile p : profiles) {
                p.current = currentUserSteamId3.equals(p.steamId3);
            }
        }

        return profiles;
    }
}
