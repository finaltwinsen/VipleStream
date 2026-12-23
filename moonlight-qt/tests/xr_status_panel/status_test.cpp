// VipleStream 2.0 §VR-HUD：頭盔「串流狀態」面板的檢查（不需要頭盔、不需要 OpenXR）。
// 用法：status_test [輸出目錄 [languages 目錄]]。給了輸出目錄就另外把每個語系的面板畫成 PNG（同 xr-status-preview），
// 有任何語系放不下算失敗。跑之前設 QT_QPA_PLATFORM=offscreen。失敗回 1
#include "streaming/xr/xrstatuspanel.h"

#include <QCoreApplication>
#include <QGuiApplication>
#include <QImage>
#include <QTranslator>

#include <cmath>
#include <cstdio>
#include <thread>

using namespace xrstatus;

static int g_Fail = 0;
static int g_Checks = 0;
#define CHECK(c) \
    do { \
        g_Checks++; \
        if (!(c)) { \
            std::printf("FAIL line %d: %s\n", __LINE__, #c); \
            g_Fail++; \
        } \
    } while (0)

static_assert(sizeof(VIPLE_VR_TLV_STATS) == 56, "STATS is 56 bytes");
static_assert(offsetof(VIPLE_VR_TLV_STATS, renderW) == VIPLE_VR_STATS_LEN_V1, "the new fields start after the old 40 bytes");

static VIPLE_VR_TLV_STATS fullStats()
{
    VIPLE_VR_TLV_STATS st;
    std::memset(&st, 0, sizeof(st));
    st.renderW = 3240;
    st.renderH = 3240;
    st.targetKbps = 150000;
    st.qpX10 = 251;
    st.splitPermille = 874;
    st.gpuState = VIPLE_VR_GPU_DUAL;
    st.foveaState = VIPLE_VR_FOVEA_TILES;
    st.statusFlags = VIPLE_VR_STATUS_F_RENDER_MEASURED;
    return st;
}

static bool unknown(const HostInfo& h)
{
    return h.renderW == 0 && h.renderH == 0 && !h.renderMeasured && h.targetKbps == 0 && h.splitPermille == -1 &&
           h.gpuState == VIPLE_VR_GPU_UNKNOWN && h.foveaState == VIPLE_VR_FOVEA_UNKNOWN && !h.eyesDiffer;
}

static void testStats()
{
    const VIPLE_VR_TLV_STATS st = fullStats();
    const HostInfo h = parseStats(&st, sizeof(st));
    CHECK(h.renderW == 3240 && h.renderH == 3240 && h.renderMeasured);
    CHECK(h.targetKbps == 150000 && h.splitPermille == 874);
    CHECK(h.gpuState == VIPLE_VR_GPU_DUAL && h.foveaState == VIPLE_VR_FOVEA_TILES && !h.eyesDiffer);
    // 舊主機：40 B（以及任何沒有到齊的長度）什麼都不知道，分工不可以變成 0%
    for (size_t len = 0; len < sizeof(st); len++) {
        CHECK(unknown(parseStats(&st, len)));
    }
    CHECK(unknown(parseStats(nullptr, 56)));
    // 之後的版本往後加欄位：照樣讀得到前面的
    uint8_t longer[80] = {};
    std::memcpy(longer, &st, sizeof(st));
    CHECK(parseStats(longer, sizeof(longer)).splitPermille == 874);
    // 開發中的主機：56 B 但全是 0；或只填了 0xFFFF
    VIPLE_VR_TLV_STATS zero;
    std::memset(&zero, 0, sizeof(zero));
    CHECK(unknown(parseStats(&zero, sizeof(zero))));
    zero.splitPermille = 0xFFFF;
    CHECK(unknown(parseStats(&zero, sizeof(zero))));
    // 用兩張、分工是 0% 是有效的值；0xFFFF 不是；一張卡時的分工不看
    VIPLE_VR_TLV_STATS s2 = st;
    s2.splitPermille = 0;
    CHECK(parseStats(&s2, sizeof(s2)).splitPermille == 0);
    s2.splitPermille = 0xFFFF;
    CHECK(parseStats(&s2, sizeof(s2)).splitPermille == -1);
    s2 = st;
    s2.gpuState = VIPLE_VR_GPU_ONE;
    CHECK(parseStats(&s2, sizeof(s2)).splitPermille == -1);
    s2.gpuState = 200;  // 之後才有的狀態：當成不知道
    CHECK(parseStats(&s2, sizeof(s2)).gpuState == VIPLE_VR_GPU_UNKNOWN);
    s2 = st;
    s2.statusFlags = 0;
    CHECK(parseStats(&s2, sizeof(s2)).renderW == 3240 && !parseStats(&s2, sizeof(s2)).renderMeasured);
    s2.renderH = 0;
    CHECK(parseStats(&s2, sizeof(s2)).renderW == 0);
}

static State gpuOf(uint8_t state, uint8_t reason, bool negotiated, bool offered, int stopped, int unavail, DualMode mode = DualMode::Auto,
                   bool differ = false)
{
    HostInfo h;
    h.gpuState = state;
    h.gpuReason = reason;
    h.splitPermille = state == VIPLE_VR_GPU_DUAL ? 870 : -1;
    h.eyesDiffer = differ;
    State s;
    s.gpuMode = mode;
    mergeGpu(s, h, negotiated, offered, stopped, unavail);
    return s;
}

static void testMerge()
{
    const int none = kReasonNone;
    // 舊主機（STATS 沒有新欄位）：照 client 自己知道的
    State s = gpuOf(VIPLE_VR_GPU_UNKNOWN, 0, true, true, none, none);
    CHECK(s.gpu == Gpu::Two && s.splitPermille == -1);
    s = gpuOf(VIPLE_VR_GPU_UNKNOWN, 0, false, true, none, none);
    CHECK(s.gpu == Gpu::One && s.gpuReason == none);
    s = gpuOf(VIPLE_VR_GPU_UNKNOWN, 0, false, false, none, none);
    CHECK(s.gpu == Gpu::One && s.gpuReason == VIPLE_VR_DUAL_UNAVAIL_CLIENT_DECODER);
    s = gpuOf(VIPLE_VR_GPU_UNKNOWN, 0, false, true, none, VIPLE_VR_DUAL_UNAVAIL_ANTICHEAT, DualMode::On);
    CHECK(s.gpu == Gpu::One && s.gpuReason == VIPLE_VR_DUAL_UNAVAIL_ANTICHEAT);
    // 設定是「關閉」：原因一定是自己的設定
    s = gpuOf(VIPLE_VR_GPU_UNKNOWN, 0, false, false, none, none, DualMode::Off);
    CHECK(s.gpuReason == VIPLE_VR_DUAL_UNAVAIL_CLIENT_OFF);
    // 新主機
    s = gpuOf(VIPLE_VR_GPU_DUAL, 0, true, true, none, none, DualMode::Auto, true);
    CHECK(s.gpu == Gpu::Two && s.splitPermille == 870 && s.eyesDiffer);
    s = gpuOf(VIPLE_VR_GPU_ONE, VIPLE_VR_DUAL_UNAVAIL_PAIR, false, true, none, none);
    CHECK(s.gpu == Gpu::One && s.gpuReason == VIPLE_VR_DUAL_UNAVAIL_PAIR);
    s = gpuOf(VIPLE_VR_GPU_ONE, 0, false, true, none, none);
    CHECK(s.gpuReason == VIPLE_VR_DUAL_UNAVAIL_OTHER);
    s = gpuOf(VIPLE_VR_GPU_ONE, 0, false, true, none, VIPLE_VR_DUAL_UNAVAIL_FAILED_BEFORE);
    CHECK(s.gpuReason == VIPLE_VR_DUAL_UNAVAIL_FAILED_BEFORE);
    // 中途停用：NOTICE 先到、STATS 還在說兩張
    s = gpuOf(VIPLE_VR_GPU_DUAL, 0, true, true, 4, none, DualMode::On, true);
    CHECK(s.gpu == Gpu::Stopped && s.gpuReason == 4 && !s.eyesDiffer && s.splitPermille == -1);
    // NOTICE 掉了、只有 STATS；兩邊都有時 STATS 的原因優先，但它說不出原因時用 NOTICE 的
    s = gpuOf(VIPLE_VR_GPU_DUAL_STOPPED, VIPLE_VR_DUAL_NOTICE_SECOND_GPU, true, true, none, none);
    CHECK(s.gpu == Gpu::Stopped && s.gpuReason == VIPLE_VR_DUAL_NOTICE_SECOND_GPU);
    s = gpuOf(VIPLE_VR_GPU_DUAL_STOPPED, 0, true, true, VIPLE_VR_DUAL_NOTICE_NO_PICTURE, none);
    CHECK(s.gpuReason == VIPLE_VR_DUAL_NOTICE_NO_PICTURE);
    s = gpuOf(VIPLE_VR_GPU_DUAL_STOPPED, 0, true, true, none, none);
    CHECK(s.gpu == Gpu::Stopped && s.gpuReason == 0);
    // 重開遊戲之後主機說一張：這一場仍然是「改成一張」
    s = gpuOf(VIPLE_VR_GPU_ONE, 0, true, true, VIPLE_VR_DUAL_NOTICE_RELAUNCH_ONE_GPU, none);
    CHECK(s.gpu == Gpu::Stopped && s.gpuReason == VIPLE_VR_DUAL_NOTICE_RELAUNCH_ONE_GPU);

    const auto fovea = [](uint8_t hostState, bool requested, bool active) {
        HostInfo h;
        h.foveaState = hostState;
        State f;
        mergeFovea(f, h, requested, active);
        return f;
    };
    CHECK(fovea(VIPLE_VR_FOVEA_UNKNOWN, true, true).fovea == Fovea::On);
    CHECK(fovea(VIPLE_VR_FOVEA_UNKNOWN, false, false).fovea == Fovea::Off);
    CHECK(fovea(VIPLE_VR_FOVEA_UNKNOWN, true, false).fovea == Fovea::NotActive && fovea(VIPLE_VR_FOVEA_UNKNOWN, true, false).foveaReason == 0);
    CHECK(fovea(VIPLE_VR_FOVEA_OFF_RENDER, true, false).foveaReason == VIPLE_VR_FOVEA_OFF_RENDER);
    CHECK(fovea(VIPLE_VR_FOVEA_OFF_BY_CLIENT, true, false).foveaReason == 0);
    CHECK(fovea(VIPLE_VR_FOVEA_OFF_HOST, true, true).fovea == Fovea::On);  // 協商結果比主機的說法可信

    CHECK(snapHz(0, 143.2f, 144) == 144);
    CHECK(snapHz(144, 142.0f, 144) == 144);
    CHECK(snapHz(144, 120.3f, 144) == 120);
    CHECK(snapHz(120, 119.1f, 144) == 120);
    CHECK(snapHz(120, 0.0f, 144) == 120);
    CHECK(snapHz(0, 0.0f, 144) == 0);
    CHECK(!showTarget(92, 94) && !showTarget(92, 110) && showTarget(92, 150) && !showTarget(3, 10) && showTarget(3, 13) && !showTarget(-1, 150) &&
          !showTarget(50, 0));
}

static State baseState()
{
    State s;
    std::snprintf(s.codec, sizeof(s.codec), "AV1");
    s.streamHz = 144;
    s.shownFps = 142;
    s.eyeW = s.eyeH = 2160;
    s.renderW = s.renderH = 3240;
    s.renderMeasured = true;
    s.fovea = Fovea::On;
    s.gpu = Gpu::Two;
    s.splitPermille = 870;
    s.recvMbps = 92;
    s.targetMbps = 95;
    s.latencyMs = 48;
    s.link = Link::Hotspot;
    s.hotspotBand = 6;
    return s;
}

static void testStreamRate()
{
    // 開場第一筆立刻採用
    StreamRate first;
    CHECK(first.update(143.2f, 1, 144) == 144);
    StreamRate firstLow;
    CHECK(firstLow.update(90.0f, 1, 144) == 90);
    // 144 中間插一次 72（漏一格量成一半）：維持 144，不觸發影像類的變更
    {
        StreamRate r;
        ChangeTracker t;
        State s = baseState();
        s.streamHz = r.update(144.0f, 1, 144);
        CHECK(s.streamHz == 144 && t.update(s) == 0);
        s.streamHz = r.update(72.0f, 1, 144);
        CHECK(s.streamHz == 144 && t.update(s) == 0);
        s.streamHz = r.update(144.0f, 1, 144);
        CHECK(s.streamHz == 144 && t.update(s) == 0);
    }
    // 連續兩次 90 才換成 90
    {
        StreamRate r;
        ChangeTracker t;
        State s = baseState();
        s.streamHz = r.update(144.0f, 1, 144);
        CHECK(t.update(s) == 0);
        s.streamHz = r.update(90.0f, 1, 144);
        CHECK(s.streamHz == 144 && t.update(s) == 0);
        s.streamHz = r.update(90.0f, 1, 144);
        CHECK(s.streamHz == 90);
        CHECK(t.update(s) == (1u << kRowVideo) && t.update(s) == 0);
    }
    // x.div 1→2（真的切半速）立刻生效
    {
        StreamRate r;
        ChangeTracker t;
        State s = baseState();
        s.streamHz = r.update(144.0f, 1, 144);
        CHECK(t.update(s) == 0);
        s.halfRate = true;
        s.streamHz = r.update(144.0f, 2, 144);
        CHECK(s.streamHz == 72);
        CHECK(t.update(s) == (1u << kRowVideo) && t.update(s) == 0);
    }
}

static void testChanges()
{
    ChangeTracker t;
    CHECK(t.update(State()) == 0);       // 什麼都不知道
    CHECK(t.update(baseState()) == 0);   // 不知道 → 知道，不算改變
    State s = baseState();
    s.shownFps = 60;  // 數值跳動都不算
    s.recvMbps = 20;
    s.targetMbps = 150;
    s.latencyMs = 90;
    s.splitPermille = 500;
    s.dropped10s = 9;
    s.gpuReason = 3;
    CHECK(t.update(s) == 0);
    s.halfRate = true;
    s.streamHz = 72;
    CHECK(t.update(s) == 1u << kRowVideo);
    CHECK(t.update(s) == 0);
    s.synth = true;
    CHECK(t.update(s) == 1u << kRowVideo);
    s.synth = false;
    s.synthPaused = true;  // 補幀因負載暫停：算影像那一列的改變，只算一次
    CHECK(t.update(s) == 1u << kRowVideo);
    CHECK(t.update(s) == 0);
    s.synthPaused = false;
    CHECK(t.update(s) == 1u << kRowVideo);
    std::snprintf(s.codec, sizeof(s.codec), "HEVC");
    s.gpu = Gpu::Stopped;
    CHECK(t.update(s) == ((1u << kRowVideo) | (1u << kRowGpu)));
    s.fovea = Fovea::NotActive;
    CHECK(t.update(s) == 1u << kRowFovea);
    s.gpu = Gpu::Two;
    CHECK(t.update(s) == 1u << kRowGpu);
    s.eyesDiffer = true;
    CHECK(t.update(s) == 1u << kRowGpu);
    // 一時沒有資料不算改變，回來同一個值也不算
    State gone = s;
    gone.gpu = Gpu::Unknown;
    gone.link = Link::Unknown;
    gone.streamHz = 0;
    CHECK(t.update(gone) == 0 && t.update(s) == 0);

    // 連線：閃一下不算，連續三秒才算，而且只算一次
    s.link = Link::Wifi;
    CHECK(t.update(s) == 0);
    s.link = Link::Hotspot;
    CHECK(t.update(s) == 0);
    s.link = Link::Wifi;
    CHECK(t.update(s) == 0 && t.update(s) == 0);
    CHECK(t.update(s) == 1u << kRowLink);
    CHECK(t.update(s) == 0);

    // 渲染解析度：一成以內不算；動態解析度每秒跳也不算；穩定五秒才算
    s.renderW = s.renderH = 3000;
    for (int i = 0; i < 10; i++) {
        CHECK(t.update(s) == 0);
    }
    for (int i = 0; i < 20; i++) {
        s.renderW = s.renderH = (i % 2) ? 1513 : 2160;
        CHECK(t.update(s) == 0);
    }
    s.renderW = s.renderH = 1513;
    int hits = 0;
    for (int i = 0; i < 12; i++) {
        hits += t.update(s) == 1u << kRowResolution ? 1 : 0;
    }
    CHECK(hits == 1);
    // 建議值換成量到的值不算
    ChangeTracker t2;
    State a = baseState();
    a.renderMeasured = false;
    a.renderW = a.renderH = 2160;
    CHECK(t2.update(a) == 0);
    State b = baseState();
    for (int i = 0; i < 10; i++) {
        CHECK(t2.update(b) == 0);
    }
}

static int shownMs(Visibility& v, int totalMs, bool blocked = false, int step = 100)
{
    int on = 0;
    for (int t = 0; t < totalMs; t += step) {
        on += v.tick(step, true, blocked, 0) ? step : 0;
    }
    return on;
}

static void testVisibility()
{
    CHECK(modeFromString("on") == Mode::Always && modeFromString("off") == Mode::Off && modeFromString("auto") == Mode::Auto &&
          modeFromString("") == Mode::Auto && modeFromString("2") == Mode::Auto);
    {
        Visibility v(Mode::Auto);  // 自動：遊戲畫面之前不顯示，之後 10 秒
        for (int i = 0; i < 300; i++) {
            CHECK(!v.tick(100, false, false, 0));
        }
        CHECK(v.tick(100, true, false, 0));
        CHECK(shownMs(v, 30000) == 10000 - 100);
        // 改變：6 秒，只標記那一列
        CHECK(v.tick(100, true, false, 1u << kRowGpu) && v.marks() == 1u << kRowGpu);
        CHECK(shownMs(v, 30000) == 6000 - 100);
        CHECK(v.marks() == 0);
        // 被擋住的時候發生的改變：等看得到了才開始算
        CHECK(!v.tick(100, true, true, 1u << kRowLink));
        CHECK(shownMs(v, 20000, true) == 0);
        CHECK(v.marks() == 1u << kRowLink);
        CHECK(shownMs(v, 30000) == 6000 - 100);
        // 手動叫出來：一直顯示；再按收起來，之後的改變也不跳出來
        CHECK(v.toggle());
        CHECK(shownMs(v, 60000) == 60000);
        CHECK(!v.toggle());
        CHECK(!v.tick(100, true, false, 1u << kRowVideo) && shownMs(v, 5000) == 0);
        CHECK(v.toggle() && v.tick(0, true, false, 0));
    }
    {
        Visibility v(Mode::Auto);  // 開場的 10 秒遇到過場：過場結束後仍然有完整的 10 秒
        CHECK(!v.tick(100, true, true, 0));
        CHECK(shownMs(v, 8000, true) == 0);
        CHECK(shownMs(v, 30000) >= 9900);
    }
    {
        Visibility v(Mode::Auto);  // 遊戲畫面之前就改變的（載入途中改成一張）：標記留到看得到的時候
        v.tick(100, false, false, 1u << kRowGpu);
        for (int i = 0; i < 200; i++) {
            v.tick(100, false, false, 0);
        }
        CHECK(v.tick(100, true, false, 0) && v.marks() == 1u << kRowGpu);
    }
    {
        Visibility v(Mode::Always);
        CHECK(v.tick(100, false, false, 0) && shownMs(v, 60000) == 60000);
        CHECK(!v.tick(100, true, true, 0));
        // 被鍵盤擋住時按切換：看不到＝要顯示，不是收起來
        CHECK(v.toggle() && v.tick(100, true, false, 0));
        CHECK(!v.toggle() && shownMs(v, 10000) == 0);
    }
    {
        Visibility v(Mode::Off);
        CHECK(shownMs(v, 20000) == 0);
        CHECK(!v.tick(100, true, false, 1u << kRowGpu));
        shownMs(v, 7000);
        CHECK(v.marks() == 0);  // 沒在顯示也照時鐘扣：之後叫出來不會看到舊的標記
        CHECK(v.toggle() && shownMs(v, 20000) == 20000);
    }
}

static void testCombo()
{
    const uint32_t m = VIPLE_VR_BTN_MENU, st = VIPLE_VR_BTN_THUMBSTICK;
    CHECK(toggleHeld(m | st, 0) && toggleHeld(m | st | VIPLE_VR_BTN_A, VIPLE_VR_BTN_TRIGGER));
    CHECK(!toggleHeld(m, st) && !toggleHeld(m | st, st) && !toggleHeld(m | st, m));
    CHECK(!toggleHeld(m | st | VIPLE_VR_BTN_TRIGGER, 0) && !toggleHeld(m | st | VIPLE_VR_BTN_GRIP, 0));
    HoldOnce h;
    const uint64_t ms = 1000000ull;
    CHECK(!h.step(true, 5 * ms) && !h.step(true, 1004 * ms) && h.step(true, 1005 * ms) && !h.step(true, 5000 * ms));
    CHECK(!h.step(false, 5001 * ms) && !h.step(true, 5002 * ms) && !h.step(false, 5900 * ms) && !h.step(true, 6100 * ms));
    CHECK(h.step(true, 7100 * ms));
}

static void testLive()
{
    Live& l = live();
    l.reset();
    Live::Xr x;
    Live::Decoder d;
    l.read(5000, &x, &d);
    CHECK(!x.valid && !d.valid && d.dropped10s == 0);
    Live::Xr in;
    in.panelHz = 120.0f;
    in.div = 2;
    in.latencyUs = 48000;
    l.publishXr(in, 5000);
    l.read(6000, &x, &d);
    CHECK(x.valid && x.div == 2 && x.latencyUs == 48000);
    l.read(9000, &x, &d);
    CHECK(!x.valid);
    for (int i = 0; i < 30; i++) {
        l.publishDecoder(92.0, i == 25 ? 3 : 0, 10000 + 1000 * i);
    }
    l.read(39500, &x, &d);
    CHECK(d.valid && d.recvMbps == 92.0 && d.dropped10s == 3);
    l.read(46000, &x, &d);  // 影像斷了：實收是 0，10 秒前的掉幀不算
    CHECK(d.valid && d.recvMbps == 0.0 && d.dropped10s == 0);
    l.noteDecoderStall();
    CHECK(l.decoderStalls() == 1);
    // 兩條執行緒發布、一條讀（用 -fsanitize=thread 編時看有沒有競爭）
    std::thread a([&l] { for (int i = 1; i < 2000; i++) { Live::Xr v; v.div = i; l.publishXr(v, i); } });
    std::thread b([&l] { for (int i = 1; i < 2000; i++) { l.publishDecoder(i, 1, i); } });
    for (int i = 0; i < 2000; i++) {
        l.read(2000, &x, &d);
    }
    a.join();
    b.join();
    l.reset();
    CHECK(l.decoderStalls() == 0);
}

static void testProjection()
{
    const float fov[4] = {-1.0f, 1.0f, 1.0f, -1.0f};  // 90°
    const float zero[3] = {0, 0, 0}, unit[4] = {0, 0, 0, 1};
    float c[4][2];
    CHECK(projectPanel(fov, zero, unit, 2000, 2000, c));
    // 面板中心 (0, -0.432, -1.8)、寬 0.58、高 0.232 → x 838.9…1161.1、y 1175.6…1304.4（水平正中、垂直偏下 13.5°）
    CHECK(std::fabs(c[0][0] - 838.89f) < 0.2f && std::fabs(c[0][1] - 1175.56f) < 0.2f);
    CHECK(std::fabs(c[2][0] - 1161.11f) < 0.2f && std::fabs(c[2][1] - 1304.44f) < 0.2f);
    // 左眼在頭的左邊：面板往右移
    const float left[3] = {-0.032f, 0, 0};
    CHECK(projectPanel(fov, left, unit, 2000, 2000, c) && std::fabs(c[0][0] - 856.67f) < 0.2f);
    // 眼睛往外（左）轉 5°：面板往右移；轉到背後就看不到
    const float half = 2.5f * 3.14159265f / 180.0f;
    const float out5[4] = {0, std::sin(half), 0, std::cos(half)};
    float c2[4][2];
    CHECK(projectPanel(fov, zero, out5, 2000, 2000, c2) && c2[0][0] > 856.67f);
    const float back[4] = {0, 1, 0, 0};
    CHECK(!projectPanel(fov, zero, back, 2000, 2000, c2));
    const float bad[4] = {1.0f, -1.0f, 1.0f, -1.0f};
    CHECK(!projectPanel(bad, zero, unit, 2000, 2000, c2));

    QImage eye(1000, 1000, QImage::Format_RGB32);
    eye.fill(Qt::blue);
    const QImage panel = renderPanel(baseState(), 0);
    const QImage img = composeOnEye(eye, panel, fov, zero, unit);
    CHECK(img.size() == eye.size() && img.pixel(500, 500) == eye.pixel(500, 500));
    CHECK(img.pixel(500, 620) != eye.pixel(500, 620));  // 面板裡（中下方）
    CHECK(img.pixel(400, 620) == eye.pixel(400, 620) && img.pixel(600, 620) == eye.pixel(600, 620) && img.pixel(500, 670) == eye.pixel(500, 670));
}

static void testTexts()
{
    State s = baseState();
    QVector<RowText> r = rowTexts(s);
    CHECK(r.size() == kRowCount);
    for (const RowText& row : r) {
        CHECK(!row.label.isEmpty() && !row.segments.isEmpty());
    }
    const auto join = [](const RowText& row) {
        QStringList l;
        for (const Segment& g : row.segments) {
            l << g.full;
        }
        return l.join(QStringLiteral("|"));
    };
    CHECK(join(r[kRowVideo]) == "AV1|142 / 144 fps");
    CHECK(join(r[kRowResolution]) == QString::fromUtf8("per eye 2160×2160|render 3240×3240"));
    CHECK(join(r[kRowFovea]) == "On");
    CHECK(join(r[kRowGpu]) == "Two|split 87%");
    CHECK(join(r[kRowLink]) == "92 Mbps|48 ms|6 GHz hotspot");
    s.targetMbps = 150;
    s.dropped10s = 3;
    s.eyesDiffer = true;
    r = rowTexts(s);
    CHECK(join(r[kRowLink]) == "92 / 150 Mbps|48 ms|6 GHz hotspot|dropped 3" && r[kRowLink].segments.last().warn);
    CHECK(join(r[kRowGpu]) == "Two|split 87%|right eye may be wrong" && r[kRowGpu].segments.last().warn && !r[kRowGpu].segments.first().warn);
    // 沒資料的不寫：全部不知道時每一列都是空的
    for (const RowText& row : rowTexts(State())) {
        CHECK(row.segments.isEmpty() && !row.label.isEmpty());
    }
    // 要求了沒生效、改成一張：每一個代碼都有原因而且是琥珀色；不認得的代碼也有一句
    for (int code = 0; code < 256; code++) {
        State g = baseState();
        g.gpu = Gpu::One;
        g.gpuMode = DualMode::On;
        g.gpuReason = code;
        CHECK(rowTexts(g)[kRowGpu].segments.first().warn && rowTexts(g)[kRowGpu].segments.first().full.size() > 8);
        g.gpuMode = DualMode::Auto;
        CHECK(!rowTexts(g)[kRowGpu].segments.first().warn);
        g.gpu = Gpu::Stopped;
        CHECK(rowTexts(g)[kRowGpu].segments.first().warn && rowTexts(g)[kRowGpu].segments.first().full.size() > 18);
        g.fovea = Fovea::NotActive;
        g.foveaReason = code;
        CHECK(rowTexts(g)[kRowFovea].segments.first().warn && rowTexts(g)[kRowFovea].segments.first().full.size() > 14);
        CHECK(!dualUnavailableReason(code, DualMode::On).toast.isEmpty() && !dualStoppedReason(code).toast.isEmpty());
    }
    // 新代碼各有自己的一句（不落到預設那句）
    const QString unavailDefault = dualUnavailableReason(0, DualMode::On).toast;
    for (int code = 1; code <= VIPLE_VR_DUAL_UNAVAIL_CLIENT_OFF; code++) {
        CHECK(dualUnavailableReason(code, DualMode::On).toast != unavailDefault);
    }
    const QString stoppedDefault = dualStoppedReason(250).toast;
    for (const int code : {1, 2, 3, 4, 5, 6, VIPLE_VR_DUAL_NOTICE_RELAUNCH_ONE_GPU, VIPLE_VR_DUAL_NOTICE_SECOND_GPU, VIPLE_VR_DUAL_NOTICE_NO_PICTURE}) {
        CHECK(dualStoppedReason(code).toast != stoppedDefault);
    }
    // log：內容和面板相同
    s = baseState();
    CHECK(logFields(s) == "video=AV1 fps=142/144 half=0 synth=0 | eye=2160x2160 render=3240x3240(measured) | fovea=on | gpu=two setting=auto split=87.0% | "
                          "recv=92 target=95 Mbps latency=48 ms link=hotspot-6GHz dropped10s=0 decoderStalls=0");
    CHECK(logFields(State()).find("video=? fps=?/?") == 0);
    // 半速時補幀因負載暫停：面板寫出原因（和單純半速、補幀中都不同），log 也看得到
    s.halfRate = true;
    CHECK(rowTexts(s)[kRowVideo].segments.size() == 2);
    s.synthPaused = true;
    CHECK(rowTexts(s)[kRowVideo].segments.size() == 3 && rowTexts(s)[kRowVideo].segments.last().warn);
    CHECK(logFields(s).find("half=1 synth=0(paused: headset load) | eye=") != std::string::npos);
    // 用字：和設定頁、桌面一樣叫「frame interpolation」（補幀），不另外叫別的名字
    CHECK(join(rowTexts(s)[kRowVideo]) == "AV1|142 / 144 fps (half rate)|headset busy, frame interpolation paused");
    CHECK(rowTexts(s)[kRowVideo].segments.last().brief == "frame interpolation paused");
    s.synthPaused = false;
    s.synth = true;
    CHECK(join(rowTexts(s)[kRowVideo]) == "AV1|142 / 144 fps (half rate, frame interpolation)");
}

// 比任何語系都長的假譯文：不論多長都不可以被切掉（壓扁也算數），短的說法放得下就一定要用短的
class LongTranslator : public QTranslator
{
public:
    explicit LongTranslator(int factor, const QString& filler) : m_Factor(factor), m_Filler(filler) {}
    bool isEmpty() const override { return false; }
    QString translate(const char* context, const char* source, const char*, int) const override
    {
        if (qstrcmp(context, "XrStatusPanel") != 0 && qstrcmp(context, "Session") != 0) {
            return QString();
        }
        const QString src = QString::fromLatin1(source);
        QString out = src;
        while (out.size() < src.size() * m_Factor / 10) {
            out += m_Filler;
        }
        return out;
    }

private:
    int m_Factor;
    QString m_Filler;
};

// 面板的右緣內側（留白區）不可以有字：有的話就是畫出去了
static bool rightMarginClean(const QImage& img)
{
    const QRgb bg = img.pixel(kImageW - 10, kImageH / 2);
    for (int y = 40; y < kImageH - 40; y++) {
        for (int x = kImageW - 16; x < kImageW - 6; x++) {
            if (std::abs(qRed(img.pixel(x, y)) - qRed(bg)) > 24) {
                return false;
            }
        }
    }
    return true;
}

static void testFit()
{
    Fit fit;
    QImage img = renderPanel(baseState(), 0, &fit);
    CHECK(img.size() == QSize(kImageW, kImageH) && img.format() == QImage::Format_ARGB32_Premultiplied);
    CHECK(fit.ok() && rightMarginClean(img));
    CHECK(qAlpha(img.pixel(0, 0)) == 0 && qAlpha(img.pixel(kImageW / 2, 6)) > 150);
    // 標記畫在左緣
    const QImage marked = renderPanel(baseState(), 1u << kRowGpu);
    const int gpuY = 8 + 3 * 48 + 24;
    CHECK(qRed(marked.pixel(13, gpuY)) > 200 && qRed(img.pixel(13, gpuY)) < 80 && qRed(marked.pixel(13, gpuY - 48)) < 80);

    State worst = baseState();
    worst.halfRate = worst.synth = worst.tiles = worst.eyesDiffer = true;
    worst.renderMeasured = false;
    worst.fovea = Fovea::NotActive;
    worst.foveaReason = VIPLE_VR_FOVEA_OFF_RENDER;
    worst.targetMbps = 150;
    worst.dropped10s = 120;
    worst.decoderStalls = 12;
    for (const int factor : {10, 14, 18, 30, 60}) {
        for (const QString& filler : {QStringLiteral(" abcd"), QString::fromUtf8("測試"), QString::fromUtf8("ทดสอบ"), QString::fromUtf8("சோதனை"), QString::fromUtf8(" तर")}) {
            LongTranslator tr(factor, filler);
            QCoreApplication::installTranslator(&tr);
            Fit f;
            const QImage i = renderPanel(worst, 0x1F, &f);
            QCoreApplication::removeTranslator(&tr);
            CHECK(rightMarginClean(i));
            CHECK(f.minPx() >= 16);
        }
    }
}

int main(int argc, char** argv)
{
    QGuiApplication app(argc, argv);
    testStats();
    testMerge();
    testStreamRate();
    testChanges();
    testVisibility();
    testCombo();
    testLive();
    testProjection();
    testTexts();
    testFit();
    if (argc > 1) {
        const int bad = runPreview(QString::fromLocal8Bit(argv[1]), argc > 2 ? QString::fromLocal8Bit(argv[2]) : QStringLiteral("languages"));
        CHECK(bad == 0);
    }
    std::printf("%s: %d checks, %d failure(s)\n", g_Fail ? "FAILED" : "PASSED", g_Checks, g_Fail);
    return g_Fail ? 1 : 0;
}
