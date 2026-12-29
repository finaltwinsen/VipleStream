/**
 * @file streaming/vr/vrlaunchparams.h
 * @brief VipleStream 2.0 §VR：/launch 的 VR 參數編碼與 <VipleStreamVRSession> 解析。
 *
 * 只有直連（NvHTTP::startApp，Session 把 toQuery() 接在 query 尾端）會用到；relay（Session::tryRelayLaunch）
 * 自己組 /launch、不帶 VR 參數（relay 路徑目前不要求 VR，以平面串流）。格式見
 * docs/vr_protocol.md §4.2：全部是十進位定點數（vrCaps 是十六進位），不用 base64。
 * server 端的嚴格解析在 Sunshine/src/vr/vr_session.cpp，兩邊要一起改。
 */
#pragma once

#include <QString>

#include <array>
#include <cstdint>

struct VrLaunchConfig {
    int eyeWidth = 1728;
    int eyeHeight = 1728;
    int refreshHz = 90;
    qint64 periodNs = 0;           // 0：由 refreshHz 推算
    std::array<int, 8> fovTan;     // tan×10000：左眼 left,right,up,down，右眼同順序
    int ipd = 6300;                // mm×100
    std::array<int, 14> eyeToHead; // 每眼 pos(mm×100)×3＋quat x,y,z,w(×10000)×4，左眼在前
    uint32_t caps = 0;             // VIPLE_VR_CLIENT_CAP_*
    uint32_t codecs = 0;           // VIPLE_VR_CODEC_*
    QString controller = QStringLiteral("touch");
    int overscan = 0;              // deg×10
    int fovea = 100;               // §VR-FOVEA：正前方的像素密度是均勻取樣的幾 %（100＝關）
    // §VR-FOVEA-TILES：「每眼兩塊影像」的大小（1 small、2 medium、3 large＝設定頁的小／中／大；0＝這一場不分塊，
    // dev 的 --vr-fovea-tiles off）；-1＝不帶 vrFoveaTiles（注視點關著），host 照它自己的 vr_fovea_tiles
    int foveaTilesReq = -1;
    // §VR-FRUC-SRV：是否向 host 要求 server 協力向量補幀（vrSrvFruc=1）
    bool srvFruc = false;
    // §VR-MV-HALF（2026-12-05）：要協力向量，但只在 host 把串流降成半速的那一段（vrMvHalf=1；設定是「自動」的場次用）。
    // 不和 srvFruc 一起帶：舊 host 不認得這個 key、又沒收到 vrSrvFruc=1，整場就不算不送（全速時不會白付流量）
    bool mvHalf = false;
    bool dual = false;        // §VR-DUAL-EYE：這個 client 解得了一幀兩張影像（&vrDual=1）；只在 codecs 是 HEVC 時設
    // §VR-DUAL-OFFER（2026-12-09）：codecs 是 AV1 時另外提的「這些格式也解得了、而且解得了一幀兩張」（&vrDualCodecs=；
    // VIPLE_VR_CODEC_* 遮罩，目前只會是 HEVC）。0＝不帶。不和 dual 一起設：舊 host 只看 vrCodecs、vrDual，兩者維持跟以前一樣
    uint32_t dualCodecs = 0;
    // §VR-DUALGPU（2026-12-10）：client 選的雙顯卡模式（0＝auto、1＝on、2＝off；/launch 帶 vrDualGpu=auto|on|off）
    int dualGpuMode = 0;
    // §VR-HALF-RATE：頭盔的顯示更新率（Hz）。半速串流時 refreshHz 是串流的更新率（顯示的一半），host 光看
    // vrHz 分不出「60 Hz 的顯示器」和「120 Hz 顯示器跑半速」。0 或等於 refreshHz＝不帶 vrDispHz
    int displayHz = 0;
    bool force = false;
    // §VR-DEV-NOLEARN（2026-12-19）：開發用的姿態／時序替代遮罩（vrdevsession.h）。0＝一般場次，不帶 vrDev；
    // 不是 0 時帶 &vrDev=<遮罩>，host 這一場不把學到的姿態預測時間寫回（舊 host 不認得、略過）
    uint32_t devMask = 0;

    // §VR-PLAYAREA（2026-10-30）：真實遊玩區與坐姿零點（未知時 0／false，不帶參數）
    int playAreaWidthMm = 0;       // 0＝未知（不帶 vrPlayArea）
    int playAreaDepthMm = 0;
    bool hasSeated = false;        // true＝已知坐姿零點（帶 vrSeated）
    std::array<int, 3> seatedPosMm = {}; // x, y, z (mm)
    int seatedYawMdeg = 0;         // 繞 +Y 的 yaw（毫度，deg×1000）

    // 預設值：對稱 90° FOV、IPD 63 mm、兩眼只有水平位移
    VrLaunchConfig();

    // dev（§VR-EMU-FOV，2026-11-30）：--vr-fov 指定的每眼視野（tan×10000，同 fovTan 的順序）。[0]＝0＝沒指定。
    // 建構子拿它當預設，所以只影響 --vr-emulate（真的 XR 會在 setupXrPcvr 用 runtime 的視野蓋掉）
    static std::array<int, 8>& emuFovOverride();

    // 以 IPD 重算 eyeToHead 的位置（旋轉維持單位四元數）
    void setIpd(int ipdMmX100);

    // §VR-DUAL-OFFER：這一場有提 HEVC 的一幀兩張（舊的 vrDual=1，或新的 vrDualCodecs 帶 HEVC）
    bool offeredDualHevc() const;
    // §VR-DUAL-AV1：這一場有提 AV1 的一幀兩張（vrCodecs 含 AV1 且 vrCaps 帶 VIPLE_VR_CLIENT_CAP_DUAL_AV1）
    bool offeredDualAv1() const;
    // 這一場有提任何格式的一幀兩張
    bool offeredDual() const;
    // 依 host 回覆的 codec 判斷這一場是否有提過對應格式的雙眼解碼
    bool offeredDualForCodec(const QString& replyCodec) const;

    // "&vr=1&vrEye=…"，直接接在 /launch 的 query 後面
    QString toQuery() const;
};

// server 在 launch 回應裡的 <VipleStreamVRSession>，內容是 ';' 分隔的 key=value
struct VrSessionInfo {
    bool valid = false;
    int proto = 0;
    int packedWidth = 0;
    int packedHeight = 0;
    int refreshHz = 0;
    QString codec;
    QString layout;
    int overscan = 0;
    int fovea = 100;          // §VR-FOVEA：server 回了 fovea=N 才是 N（否則 100：影像沒有壓縮，不必還原）
    int foveaInsetU0 = 0;     // §VR-FOVEA-INSET：server 回了 foveaInset=N（u0×10000）＝分段曲線；0＝三次曲線
    // §VR-FOVEA-TILES：server 回了 foveaTiles=WxH 與 foveaRender=WxH＝每眼兩塊影像（packed＝2W×2H：上排左右眼的全視野、
    // 下排左右眼的注視點裁切，裁切＝每眼 foveaRender 尺寸的影像裡 W×H 的一塊）。tileW＝0＝沒有分塊
    int tileW = 0;
    int tileH = 0;
    int tileRenderW = 0;
    int tileRenderH = 0;
    bool tilesInvalid = false;  // server 回了分塊但尺寸對不上（valid 會是 false：照畫一定是錯的）
    bool recoveryIntra = false;
    bool multilink = false;   // §VR-MULTILINK：server 回了 multilink=1（雙方都支援）
    bool gazeUplink = false;  // server 回了 gazeUp=1：沒有注視點編碼也要送視線（雙卡的弱眼清晰範圍）
    bool gazeFovea = false;   // §VR-GAZE-FOVEA：server 回了 gazeFovea=1
    bool srvFruc = false;     // §VR-FRUC-SRV：server 回了 vrSrvFruc=1（同意送殘差 MV）
    bool mvHalf = false;      // §VR-MV-HALF：server 回了 vrMvHalf=1（向量只在串流半速的那一段才算、才送）
    bool dualEye = false;     // §VR-DUAL-EYE：server 回了 dual=1（一幀兩張影像，格式見 VipleVr.h）
    bool lossHold = false;    // §VR-AV1-LOSS：server 回了 lossHold=1（掉幀照樣送 LOSS，但 IDR 到之前不把幀送進 decoder）
    bool holdRfi = false;     // §VR-AV1-RFI：server 回了 holdRfi=1（停送也可以由作廢參考的恢復幀結束）
    int irFrames = 0;
    QString transport;
    QString universeId;
    QString sessionGuid;
    QString mode;

    static VrSessionInfo parse(const QString& text);
    QString describe() const;
};
