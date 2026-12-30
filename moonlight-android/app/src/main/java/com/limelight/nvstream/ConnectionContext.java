package com.limelight.nvstream;

import com.limelight.nvstream.http.ComputerDetails;
import com.limelight.nvstream.vr.VrSessionInfo;

import java.security.cert.X509Certificate;

import javax.crypto.SecretKey;

public class ConnectionContext {
    public ComputerDetails.AddressTuple serverAddress;
    public int httpsPort;
    public boolean isNvidiaServerSoftware;
    public X509Certificate serverCert;
    public StreamConfiguration streamConfig;
    public NvConnectionListener connListener;
    public SecretKey riKey;
    public int riKeyId;
    
    // This is the version quad from the appversion tag of /serverinfo
    public String serverAppVersion;
    public String serverGfeVersion;
    public int serverCodecModeSupport;

    // §FLAT-FRUC-SRV：/serverinfo 的 <VipleStreamVR> 能力 bit（VIPLE_VR_SERVER_CAP_FLAT_FRUC_SRV = 0x1000）。
    // /launch 要不要帶 flatFrucSrv=1 看它。
    public int serverVipleStreamVr;

    // §LAT-2D：/serverinfo 的 <VipleStreamInput>（bit 0＝host 收累計位移的相對滑鼠封包）。沒有這個元素是 0。
    public int serverVipleStreamInput;

    // This is the sessionUrl0 tag from /resume and /launch
    public String rtspSessionUrl;
    
    public int negotiatedWidth, negotiatedHeight;
    public boolean negotiatedHdr;

    // §TAKEOVER-ASK：使用者確認過要接手別台裝置開的場次，之後的 /launch、/resume 帶 takeover=1
    public boolean takeover;

    public int negotiatedRemoteStreaming;
    public int negotiatedPacketSize;

    public int videoCapabilities;

    // VipleStream: NAT traversal relay
    public String relayUrl;
    public String relayPsk;
    public String serverUuid;
    public String stunAddress;  // STUN public IP from serverinfo
    public int stunPunchPort;   // §REVIEW-1104：STUN 回報的實際控制埠（0＝不知道，退回 HTTP 埠＋10）
    // 這一場 /launch、/resume 宣告、RelayTcpTunnel 實際用來註冊的中繼 TCP peer UUID（整場沿用）。
    public String relayTcpPeerUuid;

    // §QUEST-VR：這次 /launch 或 /resume 的 <VipleStreamVRSession>。沒要求 VR 時維持 null。
    public VrSessionInfo vrSession;

    // §STREAM-ID：這一次連線的編號。/launch、/resume、vrForce 與 relay 沿用同一筆。不落地。
    public String vipleStreamId;

    // §REVIEW-1213 H4：這次 /launch 或 /resume 回應的 <VipleStreamQuicCertSha256>（host 的 QUIC 憑證指紋，
    // 64 個十六進位字元）。舊 host 沒回就是 null＝不驗證；有回就交給 common-c，QUIC 握手時一定要對上。
    public String quicCertSha256;

    // §Q-DUP：這次 /launch 或 /resume 的協商結果（host 回 <VipleStreamQuicDup>1）。
    // 使用者沒選每條路同時送、或舊 host 沒回就是 false＝照舊備援切換。
    public boolean quicDup;
    // §Q-DUP-INPUT：host 另回 <VipleStreamQuicDupInput>1 的協商結果（輸入也逐路徑複製、host 去重）。
    public boolean quicDupInput;
    // §Q-PUNCH：host 另回 <VipleStreamQuicPunch>1 的協商結果（加開路徑經主連線打洞）；不要求 quicDup。
    public boolean quicPunch;

    // §CLIENT-CURSOR：這場協商結果（提了 clientCursor=1 而且 host 回 <VipleStreamClientCursor>1）。
    // 每次 /launch、/resume 嘗試先清回 false，成功才設；Game 在連線執行緒外讀得到（volatile）。
    public volatile boolean clientCursor;
}
