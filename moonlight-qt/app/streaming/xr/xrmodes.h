// VipleStream 2.0 §VR-MODES（2026-12-05）：設定是「自動」的 VR 場次在一張「模式表」上移動。一個模式＝
// （面板更新率、串流分頻、補不補幀）；表由上到下是偏好順序，撐不住就往下、線路變好再往上，底之下不再動作。
// 這裡只做「決定去哪個模式」與「分幾步走過去」；真的換面板與 host 更新率的是 HzLadder（xrratehz.h），換分頻的是
// AutoRate（xrrateauto.h），補幀跟著分頻開關（SynthGate）。header-only、不依賴 OpenXR／Qt，離線測試共用同一份。
//
// 使用者 12-05：「72 就最底了，撐不住乾脆別玩了，應該以網路、運算、體驗綜合排序，例如 144 > 120 > 72＋補幀 > 90 >
// 60＋補幀 > 72 > 45＋補幀，以上為舉例，請你根據指標設計」；流暢與跟手第一、畫質其次。
//
// 12-05 同一條遠端線路（RTT 約 27 ms、每眼 1440、HEVC、Eleven Table Tennis）各模式的量測（完整的表與算法在
// docs/steam_frame_client.md §16）：
//   模式（面板／串流）  內容年齡 p50   沒被補幀蓋住的重複格／10 s   同 10 Mbps 酬載的 QP   頭盔每格 GPU 餘裕
//   144/144              82.8 ms        58～172                       35.8                   4.3 ms
//   144/72＋補幀         72.1           1                             31.5                   3.4
//   120/120              89.4           11～86                        31.7                   5.5
//   120/60＋補幀         76.4           2                             31.0                   4.2
//   90/90                90.3           14                            30.2                   8.2
//   90/45＋補幀          84.0           8                             28.6                   5.7
//   72/72                98.9           4                             30.4                   11.0
// 讀法：
//   1. 面板留在高更新率、串流半速並補幀，比把面板降下來 1:1 跟手（runtime 的提前量約兩格，週期越長越久：144 Hz 20.9 ms、
//      72 Hz 30.6 ms，壓不掉），重複格也少得多，同酬載的 QP 相同或更好。所以「開場更新率半速＋補幀」排在所有降面板的
//      模式前面，而且它和全速之間的切換不必換面板（便宜）。
//   2. 往下一步要有用，串流幀率就要真的變低（每張的位元變多、晚到的影像有更多時間補）。排在某個模式後面、串流幀率
//      卻沒有比它低一成以上的模式不會被走到（buildChain 的 kReliefRatio）：有補幀可用時 120/120、90/90、72/72 都是這樣
//      （都排在 144/72＋補幀之後、串流不比 72 fps 低）；它們是「不能補幀」的場次用的 1:1 階梯。
//   3. 120/60＋補幀對 144/72＋補幀：QP 只好 0.5（量測的重複性約 ±1）、重複格一樣、內容年齡多 4 ms，還要換一次面板——
//      等於被壓過，不放進 144 Hz 開場的表；120 Hz 開場的場次它就是「開場更新率半速＋補幀」那一列。
// 表的順序與使用者的例子不同的地方（120 排在 72＋補幀之後、90／72 在有補幀時用不到、60＋補幀拿掉）理由都在上面；
// 要改回去只要調 kModeTable 的列順序（測試 modes_test.cpp 有一組用使用者例子的順序）。
//
// 移動的規則（5 秒一個視窗；重複格的視窗來自 AutoRate，QP 是 host 每秒回報的編碼器平均 QP）：
//   往下——重複格：最近 3 個視窗合計 ≥ 45 格、至少 2 個各 ≥ 10、沒有中斷（和 §VR-RATE-AUTO 同一條）→ 下一個模式。
//           頭盔端跟不上（重複格七成以上是影像到了來不及顯示）走同一條路，但試升的等待從 5 分鐘起算。
//   往下——畫質：最近 4 個視窗有 3 個 QP ≥ 31 → 第一個「預估 QP 夠低」的較低模式（預估＝QP＋6·log2(串流幀率比)，
//           補幀的模式另加 3：協力向量約佔 2.5 Mbps）。不必換面板的那一步預估 ≤ 30（不會再觸發）就接受；要換面板的
//           要 ≤ 29 才值得。都不符合、或 QP 已經頂到上限（≥ 35.5，真正需要多少不知道）：下一步便宜就走一步，否則到底。
//   往上——一次一個模式：停留滿（不換面板 60 秒、換面板 120 秒）、最近 30 秒平靜、每個視窗都有 QP 而且預估到上面那個
//           模式 ≤ 27，而且那個模式的「失敗記憶」已經到期。
//   失敗記憶——每個模式記上次為什麼撐不住、多久之內不再試：因重複格降下來的，光是畫質有餘裕不會升回去（12-05 上一輪
//           330 秒切了 5 次就是這個）。試升後 probe 時間內（不換面板 30 秒、換面板 60 秒）又撐不住＝試升失敗：直接回
//           原本的模式（不是再照規則往下找），那個模式的等待加倍（上限 10 分鐘）；撐過就還原。
//   底——表的最後一個模式之下不再動作（只記次數）。
//   切換成本——換面板每次凍 13～25 格、2～5 秒才生效：換面板的那一步停留拉長（往上 120 秒；往下，剛換過面板或下一步
//           要換面板時，在目前的模式至少停留 30 秒，不換面板的是 10 秒）；
//           只換分頻／補幀的那一步約 0.1 秒、不凍格。表的順序讓最常見的來回（開場更新率 全速 ↔ 半速＋補幀）是便宜的那種。
//
// 能力（Caps）不同的場次自動只用表的子集合：面板換不了（其他頭盔、runtime 與設定途徑都被拒、使用者自己在頭盔上改了
// 更新率）→ 只剩目前面板更新率的全速與半速；不能補幀 → 1:1 的階梯；host 不肯半速 → 沒有半速的模式；host 的協力向量
// 不會跟著更新率換預算（host 沒有回報旗標 VIPLE_VR_HZ_F_MV_LIVE）→ 不用「降面板＋補幀」的模式。
// 舊 host（不認得 C2S_HZ）與一幀兩張影像的場次完全不經過這裡，仍是 §VR-RATE-AUTO 原本的全速 ↔ 半速。
#pragma once

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdarg>
#include <cstdint>
#include <cstdio>

#include "xrrateauto.h"

namespace xrrate {

    // 模式表的一列。panelHz＝0 代表「這一場開場的更新率」（/launch 協商的值，也是這一場的上限）
    struct ModeRow {
        float panelHz;
        uint8_t div;   // 1＝每個顯示格一張新影像、2＝串流半速
        bool synth;    // 半速時補出中間那一格
    };

    // ★ 模式表：由上到下是偏好順序。調順序、加減模式只改這裡（規則見檔頭；每一列適不適用由 buildChain 依能力決定）
    inline constexpr ModeRow kModeTable[] = {
        {0.0f, 1, false},    // 開場更新率 1:1（144/144）
        {0.0f, 2, true},     // 開場更新率、串流半速＋補幀（144/72＋補幀；和上一列之間不必換面板）
        {120.0f, 1, false},  // 120/120 ┐ 有補幀可用時這三列不會被走到（串流不比上一步低）；
        {90.0f, 1, false},   // 90/90   ┘ 不能補幀的場次的 1:1 階梯
        {90.0f, 2, true},    // 90/45＋補幀（補幀時的底：45 fps 是 host 的下限）
        {72.0f, 1, false},   // 72/72（不補幀時的底）
        {0.0f, 2, false},    // 開場更新率半速、不補幀：只有面板換不了又不能補幀時才輪得到（原本的自動半速）
    };
    inline constexpr int kModeRows = static_cast<int>(sizeof(kModeTable) / sizeof(kModeTable[0]));

    struct Mode {
        float hz = 0.0f;
        int div = 1;
        bool synth = false;
        int row = -1;  // kModeTable 的第幾列（dev 指定的表外模式＝−1）
        float fps() const { return div > 0 ? hz / static_cast<float>(div) : hz; }
    };

    class ModeLadder {
    public:
        static constexpr int kMaxModes = 12;
        static constexpr int kMaxRungs = 8;
        static constexpr float kHzTolerance = 0.03f;
        static constexpr float kMinSynthFps = 45.0f;   // 補幀時串流最低（host 的下限，vr::refresh::k_min_stream_fps）
        static constexpr float kMinPlainFps = 72.0f;   // 不補幀時串流最低（使用者 12-05：「72 就最底了」）
        static constexpr double kReliefRatio = 0.90;   // 下一個模式的串流幀率要 ≤ 上一個的九成才算「有用的一步」
        static constexpr int kSynthQpX10 = 30;         // 補幀的模式同酬載 QP 多這麼多（協力向量佔掉的位元；12-05 實測 +2～+4）
        static constexpr int kQpDownX10 = 310;
        static constexpr int kQpAcceptCheapX10 = 300;  // 不換面板的一步：預估不會再觸發降階就接受
        static constexpr int kQpAcceptPanelX10 = 290;  // 要換面板的一步：預估到使用者說「畫質好」的範圍才值得
        static constexpr int kQpUpX10 = 270;
        static constexpr int kQpSaturatedX10 = 355;
        static constexpr int kQualityWindows = 4;
        static constexpr int kQualityBadWindows = 3;
        static constexpr int kMinQpSamples = 3;
        static constexpr int kUpWindows = AutoRate::kUpWindows;
        static constexpr uint64_t kStartSettleUs = 20000000ull;
        static constexpr uint64_t kQpSettleUs = 5000000ull;       // 切換後這段時間的 QP 不算（編碼器還在適應）
        static constexpr uint64_t kDownDwellCheapUs = 10000000ull;
        static constexpr uint64_t kDownDwellPanelUs = 30000000ull;
        static constexpr uint64_t kUpDwellCheapUs = 60000000ull;
        static constexpr uint64_t kUpDwellPanelUs = 120000000ull;
        static constexpr uint64_t kHeadsetBackoffUs = AutoRate::kUpDwellHeadsetUs;
        static constexpr uint64_t kBackoffMaxUs = 600000000ull;
        static constexpr uint64_t kProbeCheapUs = 30000000ull;
        static constexpr uint64_t kProbePanelUs = 60000000ull;
        static constexpr uint64_t kStepRetryUs = 5000000ull;      // 一步送出後這麼久還沒開始就再送
        static constexpr uint64_t kFlightTimeoutUs = 60000000ull;  // 一次切換這麼久沒走完＝放棄，留在實際的模式
        static constexpr uint64_t kBottomLogUs = 60000000ull;
        static constexpr int kHist = 8;

        enum class Cause : uint8_t { None = 0, Quality, Repeat, Headset, ProbeFail, Up, Dev, Adopt };

        struct Caps {
            float startHz = 0.0f;                    // 開場的更新率
            std::array<float, kMaxRungs> rungs {};   // 面板換得到的更新率（含開場值）
            int nRungs = 0;
            bool panelSwitch = false;  // 面板與 host 的更新率可以中途換
            float fixedHz = 0.0f;      // panelSwitch＝false 時面板現在的更新率
            bool synth = false;        // 半速時可以補幀
            bool half = false;         // host 接受半速
            bool synthLow = false;     // host 的協力向量照目前的更新率算預算（降面板之後補幀才撐得住）
        };

        struct Step {
            enum class Kind : uint8_t { None, Hz, Div };
            Kind kind = Kind::None;
            float hz = 0.0f;
            int div = 0;
            Cause cause = Cause::None;
            bool down = false;  // 這次切換是往下（Hz 那一步給 host 的原因用）
        };

        // ---- 純函式（測試直接用）----

        static bool sameHz(float a, float b) { return a > 0.0f && b > 0.0f && std::fabs(a - b) <= kHzTolerance * (std::max)(a, b); }
        static bool sameMode(const Mode& m, float hz, int div) { return sameHz(m.hz, hz) && m.div == (div >= 2 ? 2 : 1); }
        // 兩個模式之間的切換要不要換面板
        static bool cheap(const Mode& a, const Mode& b) { return sameHz(a.hz, b.hz); }

        // 換到模式 to 之後的預估 QP（×10）：每張的位元和串流幀率成反比（×2 ≈ QP −6），補幀的模式另加向量佔掉的位元
        static int predictQpX10(int qpX10, const Mode& from, const Mode& to)
        {
            if (!(from.fps() > 0.0f) || !(to.fps() > 0.0f)) {
                return qpX10;
            }
            return qpX10 + static_cast<int>(std::lround(60.0 * std::log2(static_cast<double>(to.fps()) / static_cast<double>(from.fps())))) +
                   (to.synth ? kSynthQpX10 : 0) - (from.synth ? kSynthQpX10 : 0);
        }

        // 這一場用得到的模式（由上到下）。第一個一定是「目前面板上限的 1:1」；之後每一個都要適用、而且串流幀率比前一個
        // 低一成以上（不然不是有用的一步）。回傳個數
        static int buildChain(const ModeRow* table, int nRows, const Caps& c, std::array<Mode, kMaxModes>& out)
        {
            const float top = c.panelSwitch ? c.startHz : c.fixedHz;
            int n = 0;
            if (!(top > 0.0f)) {
                return 0;
            }
            for (int i = 0; i < nRows && n < kMaxModes; ++i) {
                const ModeRow& r = table[i];
                Mode m;
                m.hz = r.panelHz > 0.0f ? r.panelHz : top;
                m.div = r.div >= 2 ? 2 : 1;
                m.synth = r.synth && m.div == 2;
                m.row = i;
                if (r.panelHz > 0.0f && !sameHz(m.hz, top)) {
                    if (!c.panelSwitch || m.hz > c.startHz) {
                        continue;  // 面板換不了，或比開場的更新率高
                    }
                    bool rung = false;
                    for (int k = 0; k < c.nRungs; ++k) {
                        rung = rung || sameHz(c.rungs[static_cast<size_t>(k)], m.hz);
                    }
                    if (!rung) {
                        continue;  // 這個面板沒有這個更新率
                    }
                }
                if (n == 0) {
                    if (m.div != 1) {
                        continue;  // 最上面一定是 1:1
                    }
                    out[static_cast<size_t>(n++)] = m;
                    continue;
                }
                if (m.div == 2 && !c.half) {
                    continue;
                }
                if (m.div == 2 && m.synth != c.synth) {
                    continue;  // 能補幀就不用不補幀的半速；不能補幀就沒有補幀的模式
                }
                if (m.fps() < (m.synth ? kMinSynthFps : kMinPlainFps) * (1.0f - kHzTolerance)) {
                    continue;
                }
                if (m.synth && !sameHz(m.hz, c.startHz) && !c.synthLow) {
                    continue;  // host 的向量預算還照開場的更新率算：降面板之後補幀撐不住
                }
                if (static_cast<double>(m.fps()) > static_cast<double>(out[static_cast<size_t>(n - 1)].fps()) * kReliefRatio) {
                    continue;  // 串流沒有比上一個模式低：往下走到這裡沒有用
                }
                out[static_cast<size_t>(n++)] = m;
            }
            return n;
        }

        // 從 (curHz, curDiv) 到 target 的下一步。兩樣都要換時：往半速去——現在的更新率半速不低於下限就先降分頻
        // （馬上減輕負擔），否則先換更新率；往全速去——目標更新率半速不低於下限就先換更新率（不經過「高更新率全速」
        // 那個最重的組合），否則先升分頻
        static Step planStep(float curHz, int curDiv, const Mode& target)
        {
            Step s;
            curDiv = curDiv >= 2 ? 2 : 1;
            const bool hzSame = sameHz(curHz, target.hz);
            if (hzSame && curDiv == target.div) {
                return s;
            }
            const auto hzStep = [&] {
                s.kind = Step::Kind::Hz;
                s.hz = target.hz;
            };
            const auto divStep = [&] {
                s.kind = Step::Kind::Div;
                s.div = target.div;
            };
            const float minFps = kMinSynthFps * (1.0f - kHzTolerance);
            if (hzSame) {
                divStep();
            }
            else if (curDiv == target.div) {
                hzStep();
            }
            else if (target.div == 2) {
                if (curHz / 2.0f >= minFps) {
                    divStep();
                }
                else {
                    hzStep();
                }
            }
            else {
                if (target.hz / 2.0f >= minFps) {
                    hzStep();
                }
                else {
                    divStep();
                }
            }
            return s;
        }

        // ---- 設定 ----

        // 開場（host 回了更新率的查詢之後）呼叫一次。manual＝dev 的時間表在控制，自己不做決定
        void configure(const Caps& caps, float actHz, int actDiv, uint64_t nowUs, bool manual = false,
                       const ModeRow* table = kModeTable, int nRows = kModeRows)
        {
            *this = ModeLadder();
            m_Table = table;
            m_Rows = (std::min)(nRows, kMaxModes);
            m_Manual = manual;
            m_Caps = caps;
            m_ActHz = actHz;
            m_ActDiv = actDiv >= 2 ? 2 : 1;
            m_StartUs = nowUs;
            m_SwitchUs = nowUs;
            m_QpSettleUntilUs = nowUs + kStartSettleUs;
            m_N = buildChain(m_Table, m_Rows, m_Caps, m_Chain);
            m_Configured = m_N > 0;
            m_Idx = locate(m_ActHz, m_ActDiv);
            if (m_Idx < 0) {
                m_Idx = 0;
            }
            m_Tgt = m_Chain[static_cast<size_t>(m_Idx)];
        }

        // 能力變了（面板換不了了、host 拒絕半速…）就重建這一場的模式。每格呼叫都可以；回傳有沒有變
        bool setCaps(const Caps& caps, uint64_t nowUs)
        {
            if (!m_Configured || sameCaps(caps, m_Caps)) {
                return false;
            }
            const Mode old = m_Tgt;
            m_Caps = caps;
            m_N = buildChain(m_Table, m_Rows, m_Caps, m_Chain);
            if (m_N <= 0) {
                m_Configured = false;
                return true;
            }
            if (m_Manual) {
                return true;
            }
            // 原本的目標還在就留著；不在了就留在（或回到）最接近實際狀態的模式
            int idx = -1;
            for (int i = 0; i < m_N; ++i) {
                if (sameMode(m_Chain[static_cast<size_t>(i)], old.hz, old.div)) {
                    idx = i;
                }
            }
            if (idx >= 0) {
                m_Idx = idx;
                m_Tgt = m_Chain[static_cast<size_t>(idx)];
            }
            else {
                adopt(nowUs);
            }
            return true;
        }

        // ---- 輸入 ----

        // host 每秒回報的編碼器平均 QP（×10；0＝不知道）
        void onQp(int qpX10, uint64_t nowUs)
        {
            if (qpX10 > 0 && nowUs >= m_QpSettleUntilUs) {
                m_QpSum += static_cast<uint32_t>(qpX10);
                ++m_QpCount;
                m_QpEver = true;
            }
        }

        // AutoRate 結算了一個有效的視窗（切換後的穩定期它自己會略過）
        void onWindow(const Window& w, uint64_t nowUs)
        {
            if (!m_Configured) {
                return;
            }
            Win x;
            x.shortRep = w.shortRep;
            x.stalls = w.stalls;
            x.headsetRep = w.headsetRep;
            x.qpX10 = m_QpCount >= static_cast<uint32_t>(kMinQpSamples) ? static_cast<int>(m_QpSum / m_QpCount) : 0;
            m_QpSum = 0;
            m_QpCount = 0;
            if (m_InFlight) {
                return;  // 切換中量到的不算
            }
            m_Hist[static_cast<size_t>(m_HistHead)] = x;
            m_HistHead = (m_HistHead + 1) % kHist;
            m_HistN = (std::min)(m_HistN + 1, kHist);
            decide(nowUs);
        }

        // 實際的狀態：host 的串流更新率、host 已套用的分頻、執行端（HzLadder／AutoRate）是不是正在換。每格呼叫
        void onActual(float hostHz, int div, bool busy, uint64_t nowUs)
        {
            if (!m_Configured) {
                return;
            }
            if (hostHz > 0.0f) {
                m_ActHz = hostHz;
            }
            m_ActDiv = div >= 2 ? 2 : 1;
            m_Busy = busy;
            if (m_InFlight && !busy && atTarget()) {
                // 走到了
                m_InFlight = false;
                m_LastSwitchMs = static_cast<uint32_t>((std::min<uint64_t>)((nowUs - m_FlightSinceUs) / 1000ull, 0xffffffffu));
                m_SwitchUs = nowUs;
                m_LastCheap = !m_FlightPanel;
                m_QpSettleUntilUs = nowUs + kQpSettleUs;
                clearWindows();
                if (m_FlightCause == Cause::Up) {
                    m_ProbeUntilUs = nowUs + (m_FlightPanel ? kProbePanelUs : kProbeCheapUs);
                }
                (m_FlightPanel ? m_PanelSwitches : m_CheapSwitches)++;
                say("switched to %s (%s) in %u ms%s; this session downs=%u ups=%u probeFails=%u panel switches=%u cheap switches=%u",
                    name(m_Tgt).s, causeName(m_FlightCause), m_LastSwitchMs, m_FlightPanel ? ", panel changed" : ", no panel change",
                    m_Downs, m_Ups, m_ProbeFails, m_PanelSwitches, m_CheapSwitches);
                m_JustSwitched = true;
            }
        }

        // dev（--vr-test-panel-hz）：直接指定目標（可以是表外的組合），走和自動切換完全相同的步驟。回傳有沒有開始
        bool forceTarget(float hz, int div, uint64_t nowUs)
        {
            if (!m_Configured || m_InFlight || !(hz > 0.0f)) {
                return false;
            }
            div = div >= 2 ? 2 : 1;
            if (sameHz(m_ActHz, hz) && m_ActDiv == div) {
                return false;
            }
            Mode m;
            m.hz = hz;
            m.div = div;
            m.synth = div == 2 && m_Caps.synth;
            const int idx = locate(hz, div);
            if (idx >= 0) {
                m = m_Chain[static_cast<size_t>(idx)];
                m_Idx = idx;
            }
            begin(m, Cause::Dev, false, nowUs);
            return true;
        }

        // 面板的更新率被別人換了（使用者在頭盔上改、host 跟上了）：以實際的狀態為準。呼叫端之後會把 panelSwitch 關掉
        void onExternalChange(uint64_t nowUs)
        {
            if (m_Configured && !m_InFlight) {
                clearWindows();
                m_SwitchUs = nowUs;
                m_ProbeUntilUs = 0;
            }
        }

        // 每格（或更疏）呼叫：下一步要執行端做什麼
        Step poll(uint64_t nowUs)
        {
            Step none;
            if (!m_Configured) {
                return none;
            }
            if (!m_InFlight) {
                if (!m_Manual && !m_Busy && !atTarget()) {
                    // 沒有在切換、實際的狀態卻不是目標（某一步被拒絕後能力變了、host 自己改了分頻）：以實際為準
                    adopt(nowUs);
                }
                return none;
            }
            if (m_Busy) {
                m_StepSentUs = 0;  // 執行端接手了；它做完還沒到目標（兩步的切換）就馬上送下一步
                return none;
            }
            if (nowUs - m_FlightSinceUs >= kFlightTimeoutUs) {
                ++m_StepFails;
                m_InFlight = false;
                say("switch to %s did not complete in %llu s: staying at %.0f Hz div=%d", name(m_Tgt).s,
                    static_cast<unsigned long long>(kFlightTimeoutUs / 1000000ull), static_cast<double>(m_ActHz), m_ActDiv);
                if (!m_Manual) {
                    adopt(nowUs);
                }
                return none;
            }
            if (m_StepSentUs != 0 && (!sameHz(m_ActHz, m_SentHz) || m_ActDiv != m_SentDiv)) {
                m_StepSentUs = 0;  // 上一步已經生效（執行端快到沒看見它在忙）：馬上送下一步
            }
            if (m_StepSentUs != 0 && nowUs - m_StepSentUs < kStepRetryUs) {
                return none;
            }
            Step s = planStep(m_ActHz, m_ActDiv, m_Tgt);
            if (s.kind == Step::Kind::None) {
                return none;
            }
            s.cause = m_FlightCause;
            s.down = m_FlightDown;
            m_StepSentUs = nowUs;
            m_SentHz = m_ActHz;
            m_SentDiv = m_ActDiv;
            return s;
        }

        // ---- 狀態（log 與測試）----
        struct Name {
            char s[24];
        };
        static Name name(const Mode& m)
        {
            Name n {};
            std::snprintf(n.s, sizeof(n.s), "%.0f/%.0f%s", static_cast<double>(m.hz), static_cast<double>(m.fps()),
                          m.div == 2 ? (m.synth ? "+synth" : " plain") : "");
            return n;
        }
        static const char* causeName(Cause c)
        {
            switch (c) {
                case Cause::None: return "none";
                case Cause::Quality: return "picture quality too low";
                case Cause::Repeat: return "repeated frames";
                case Cause::Headset: return "headset cannot keep up";
                case Cause::ProbeFail: return "the higher mode did not hold, back to the previous one";
                case Cause::Up: return "calm and quality has headroom, trying the next mode up";
                case Cause::Dev: return "dev schedule";
                case Cause::Adopt: return "following the actual state";
            }
            return "?";
        }
        bool configured() const { return m_Configured; }
        bool manual() const { return m_Manual; }
        bool inFlight() const { return m_InFlight; }
        int count() const { return m_N; }
        int index() const { return m_Idx; }
        const Mode& mode(int i) const { return m_Chain[static_cast<size_t>((std::max)(0, (std::min)(i, kMaxModes - 1)))]; }
        const Mode& target() const { return m_Tgt; }
        bool atTarget() const { return sameHz(m_ActHz, m_Tgt.hz) && m_ActDiv == m_Tgt.div; }
        bool atBottom() const { return m_Idx >= m_N - 1; }
        Cause flightCause() const { return m_FlightCause; }
        uint32_t downs() const { return m_Downs; }
        uint32_t ups() const { return m_Ups; }
        uint32_t probeFails() const { return m_ProbeFails; }
        uint32_t bottomHolds() const { return m_BottomHolds; }
        uint32_t panelSwitches() const { return m_PanelSwitches; }
        uint32_t cheapSwitches() const { return m_CheapSwitches; }
        uint32_t stepFails() const { return m_StepFails; }
        uint32_t lastSwitchMs() const { return m_LastSwitchMs; }
        int lastWindowQpX10() const { return m_HistN > 0 ? hist(0).qpX10 : 0; }
        bool probing(uint64_t nowUs) const { return m_ProbeUntilUs != 0 && nowUs < m_ProbeUntilUs; }
        // 第 row 列的失敗記憶還有多久到期（秒；0＝沒有）
        uint32_t blockedSecs(int row, uint64_t nowUs) const
        {
            if (row < 0 || row >= kMaxModes || m_Fail[static_cast<size_t>(row)].untilUs <= nowUs) {
                return 0;
            }
            return static_cast<uint32_t>((m_Fail[static_cast<size_t>(row)].untilUs - nowUs + 999999ull) / 1000000ull);
        }
        Cause failCause(int row) const { return row >= 0 && row < kMaxModes ? m_Fail[static_cast<size_t>(row)].cause : Cause::None; }
        bool takeSwitched()
        {
            const bool s = m_JustSwitched;
            m_JustSwitched = false;
            return s;
        }
        // 要印的一行（沒有就回 nullptr）；指標到下一次呼叫為止有效
        const char* takeMsg()
        {
            if (m_MsgN == 0) {
                return nullptr;
            }
            const char* p = m_Msgs[static_cast<size_t>(m_MsgHead)].data();
            m_MsgHead = (m_MsgHead + 1) % kMsgs;
            --m_MsgN;
            return p;
        }
        // 這一場的模式（由上到下）寫成一行
        void describe(char* buf, size_t size) const
        {
            size_t o = 0;
            if (size > 0) {
                buf[0] = '\0';
            }
            for (int i = 0; i < m_N && o + 26 < size; ++i) {
                o += static_cast<size_t>(std::snprintf(buf + o, size - o, "%s%s", i ? " > " : "", name(m_Chain[static_cast<size_t>(i)]).s));
            }
        }

    private:
        struct Win {
            uint32_t shortRep = 0, stalls = 0, headsetRep = 0;
            int qpX10 = 0;
        };
        struct Fail {
            Cause cause = Cause::None;
            uint64_t untilUs = 0;    // 這之前不試升到這個模式
            uint64_t backoffUs = 0;  // 目前的等待（試升失敗就加倍）
        };
        static constexpr int kMsgs = 6;

        const Win& hist(int back) const { return m_Hist[static_cast<size_t>((m_HistHead + kHist - 1 - back) % kHist)]; }
        static bool outage(const Win& w) { return w.stalls >= AutoRate::kOutageStalls; }

        static bool sameCaps(const Caps& a, const Caps& b)
        {
            if (a.panelSwitch != b.panelSwitch || a.synth != b.synth || a.half != b.half || a.synthLow != b.synthLow ||
                a.nRungs != b.nRungs || std::fabs(a.startHz - b.startHz) > 0.5f) {
                return false;
            }
            if (!a.panelSwitch && std::fabs(a.fixedHz - b.fixedHz) > 0.5f) {
                return false;
            }
            for (int i = 0; i < a.nRungs; ++i) {
                if (std::fabs(a.rungs[static_cast<size_t>(i)] - b.rungs[static_cast<size_t>(i)]) > 0.5f) {
                    return false;
                }
            }
            return true;
        }

        void say(const char* fmt, ...)
        {
            const int slot = (m_MsgHead + m_MsgN) % kMsgs;
            if (m_MsgN < kMsgs) {
                ++m_MsgN;
            }
            else {
                m_MsgHead = (m_MsgHead + 1) % kMsgs;  // 滿了：丟最舊的
            }
            va_list ap;
            va_start(ap, fmt);
            std::vsnprintf(m_Msgs[static_cast<size_t>(slot)].data(), m_Msgs[static_cast<size_t>(slot)].size(), fmt, ap);
            va_end(ap);
        }

        int locate(float hz, int div) const
        {
            for (int i = 0; i < m_N; ++i) {
                if (sameMode(m_Chain[static_cast<size_t>(i)], hz, div)) {
                    return i;
                }
            }
            return -1;
        }

        void clearWindows()
        {
            m_HistN = 0;
            m_QpSum = 0;
            m_QpCount = 0;
        }

        // 以實際的狀態為準：它在表上就留在那裡；不在（例如某一步被拒絕後卡在表外的組合）就走到串流幀率不比它高的第一個模式
        void adopt(uint64_t nowUs)
        {
            int idx = locate(m_ActHz, m_ActDiv);
            if (idx >= 0) {
                m_Idx = idx;
                m_Tgt = m_Chain[static_cast<size_t>(idx)];
                m_InFlight = false;
                m_SwitchUs = nowUs;
                m_ProbeUntilUs = 0;
                clearWindows();
                return;
            }
            const float actFps = m_ActHz / static_cast<float>(m_ActDiv);
            idx = m_N - 1;
            for (int i = 0; i < m_N; ++i) {
                if (m_Chain[static_cast<size_t>(i)].fps() <= actFps * (1.0f + kHzTolerance)) {
                    idx = i;
                    break;
                }
            }
            m_Idx = idx;
            begin(m_Chain[static_cast<size_t>(idx)], Cause::Adopt, true, nowUs);
        }

        void begin(const Mode& to, Cause cause, bool down, uint64_t nowUs)
        {
            m_FlightPanel = !sameHz(m_ActHz, to.hz);
            m_Tgt = to;
            m_InFlight = true;
            m_FlightSinceUs = nowUs;
            m_FlightCause = cause;
            m_FlightDown = down;
            m_StepSentUs = 0;
            clearWindows();
        }

        // 重複格的判定（和 AutoRate 降半速的那一條相同）：None／Repeat／Headset
        Cause repeatVerdict() const
        {
            if (m_HistN < 3) {
                return Cause::None;
            }
            uint32_t sum = 0, headset = 0;
            int each = 0;
            for (int i = 0; i < 3; ++i) {
                if (outage(hist(i))) {
                    return Cause::None;  // 中斷不觸發（半速、降面板都救不了）
                }
                sum += hist(i).shortRep;
                headset += hist(i).headsetRep;
                each += hist(i).shortRep >= AutoRate::kDownEach ? 1 : 0;
            }
            if (sum >= AutoRate::kDownSum && each >= 2) {
                return static_cast<double>(headset) >= AutoRate::kHeadsetShare * static_cast<double>(sum) ? Cause::Headset : Cause::Repeat;
            }
            return Cause::None;
        }

        // 試升期間：一個視窗就判（和 AutoRate 的試升失敗相同）
        bool probeFastFail() const
        {
            if (m_HistN < 1 || outage(hist(0))) {
                return false;
            }
            const uint32_t prev = m_HistN >= 2 && !outage(hist(1)) ? hist(1).shortRep : 0;
            return hist(0).shortRep >= AutoRate::kProbeFail && hist(0).shortRep + prev >= AutoRate::kProbeFailSum;
        }

        // 畫質的判定：最近 kQualityWindows 個視窗有 kQualityBadWindows 個 QP ≥ 門檻；回傳那幾個的平均（0＝沒有）
        int qualityVerdict() const
        {
            if (m_HistN < kQualityWindows) {
                return 0;
            }
            int bad = 0, sum = 0;
            for (int i = 0; i < kQualityWindows; ++i) {
                if (hist(i).qpX10 >= kQpDownX10) {
                    ++bad;
                    sum += hist(i).qpX10;
                }
            }
            return bad >= kQualityBadWindows ? sum / bad : 0;
        }

        bool calm() const
        {
            if (m_HistN < kUpWindows) {
                return false;
            }
            uint32_t sumA = 0, sumB = 0;
            for (int i = 0; i < kUpWindows; ++i) {
                if (hist(i).shortRep > AutoRate::kUpMax || hist(i).stalls > 0) {
                    return false;
                }
                (i < kUpWindows / 2 ? sumA : sumB) += hist(i).shortRep;
            }
            return sumA <= AutoRate::kUpSum15 && sumB <= AutoRate::kUpSum15;
        }

        int downTarget(Cause c, int qpX10) const
        {
            const Mode& cur = m_Chain[static_cast<size_t>(m_Idx)];
            if (c != Cause::Quality) {
                return m_Idx + 1;
            }
            if (qpX10 < kQpSaturatedX10) {
                for (int i = m_Idx + 1; i < m_N; ++i) {
                    const Mode& m = m_Chain[static_cast<size_t>(i)];
                    if (predictQpX10(qpX10, cur, m) <= (cheap(cur, m) ? kQpAcceptCheapX10 : kQpAcceptPanelX10)) {
                        return i;
                    }
                }
            }
            return cheap(cur, m_Chain[static_cast<size_t>(m_Idx + 1)]) ? m_Idx + 1 : m_N - 1;
        }

        void decide(uint64_t nowUs)
        {
            if (m_Manual || m_InFlight || m_Busy || !atTarget() || m_Idx < 0 || m_Idx >= m_N) {
                return;
            }
            const Mode cur = m_Chain[static_cast<size_t>(m_Idx)];
            // 撐過試升：那個模式的等待還原
            if (m_ProbeUntilUs != 0 && nowUs >= m_ProbeUntilUs) {
                m_ProbeUntilUs = 0;
                m_ProbeOriginRow = -1;
                if (cur.row >= 0) {
                    m_Fail[static_cast<size_t>(cur.row)] = Fail();
                }
            }
            const bool probe = m_ProbeUntilUs != 0;
            const uint64_t since = nowUs - m_SwitchUs;
            // 往下的最短停留：上一次切換換過面板、或下一步要換面板，都是 30 秒；兩邊都不換面板才是 10 秒
            const bool nextCheap = m_Idx + 1 < m_N && cheap(cur, m_Chain[static_cast<size_t>(m_Idx + 1)]);
            const uint64_t downDwell = (m_LastCheap && (nextCheap || m_Idx >= m_N - 1)) ? kDownDwellCheapUs : kDownDwellPanelUs;

            // 1. 往下
            Cause c = Cause::None;
            int qp = 0;
            if (probe && probeFastFail()) {
                c = Cause::Repeat;
            }
            else if (since >= downDwell || probe) {
                c = repeatVerdict();
                if (c == Cause::None) {
                    qp = qualityVerdict();
                    c = qp > 0 ? Cause::Quality : Cause::None;
                }
            }
            if (c != Cause::None) {
                if (m_Idx >= m_N - 1) {
                    // 底：不再往下
                    ++m_BottomHolds;
                    if (m_BottomLogUs == 0 || nowUs - m_BottomLogUs >= kBottomLogUs) {
                        m_BottomLogUs = nowUs;
                        say("at the lowest mode %s and it is still not holding (%s; short repeats last 15 s=%u, QP %.1f): nothing below, "
                            "staying (%u times this session)",
                            name(cur).s, causeName(c), hist(0).shortRep + (m_HistN > 1 ? hist(1).shortRep : 0) + (m_HistN > 2 ? hist(2).shortRep : 0),
                            hist(0).qpX10 / 10.0, m_BottomHolds);
                    }
                    return;
                }
                int to = downTarget(c, qp);
                bool probeFail = false;
                if (probe && m_ProbeOriginRow >= 0) {
                    // 試升失敗：直接回原本的模式
                    for (int i = m_Idx + 1; i < m_N; ++i) {
                        if (m_Chain[static_cast<size_t>(i)].row == m_ProbeOriginRow) {
                            to = i;
                            probeFail = true;
                        }
                    }
                }
                const Mode dst = m_Chain[static_cast<size_t>(to)];
                if (cur.row >= 0) {
                    Fail& f = m_Fail[static_cast<size_t>(cur.row)];
                    const uint64_t base = c == Cause::Headset ? kHeadsetBackoffUs : (cheap(cur, dst) ? kUpDwellCheapUs : kUpDwellPanelUs);
                    f.backoffUs = probeFail ? (std::min)((std::max)(f.backoffUs, base) * 2, kBackoffMaxUs) : (std::max)(f.backoffUs, base);
                    f.cause = c;
                    // 畫質降下來的（不是試升失敗）：往上時畫質的預估會擋，不另外計時（之前因重複格記下的等待照舊）
                    if (c != Cause::Quality || probeFail) {
                        f.untilUs = nowUs + f.backoffUs;
                    }
                }
                ++m_Downs;
                m_ProbeFails += probeFail ? 1u : 0u;
                m_ProbeUntilUs = 0;
                m_ProbeOriginRow = -1;
                say("%s -> %s (%s%s): short repeats last 15 s=%u (headset %u), encoder QP %.1f -> predicted %.1f; %s; %s not retried for %llu s",
                    name(cur).s, name(dst).s, causeName(c), probeFail ? ", during the trial of the higher mode: straight back" : "",
                    hist(0).shortRep + (m_HistN > 1 ? hist(1).shortRep : 0) + (m_HistN > 2 ? hist(2).shortRep : 0),
                    hist(0).headsetRep + (m_HistN > 1 ? hist(1).headsetRep : 0) + (m_HistN > 2 ? hist(2).headsetRep : 0),
                    (qp > 0 ? qp : hist(0).qpX10) / 10.0, predictQpX10(qp > 0 ? qp : hist(0).qpX10, cur, dst) / 10.0,
                    cheap(cur, dst) ? "no panel change" : "panel changes", name(cur).s,
                    static_cast<unsigned long long>(cur.row >= 0 && m_Fail[static_cast<size_t>(cur.row)].untilUs > nowUs
                                                        ? (m_Fail[static_cast<size_t>(cur.row)].untilUs - nowUs) / 1000000ull
                                                        : 0ull));
                m_Idx = to;
                begin(dst, probeFail ? Cause::ProbeFail : c, true, nowUs);
                return;
            }
            if (probe) {
                return;  // 試升期間不再往上
            }

            // 2. 往上：一次一個模式
            if (m_Idx == 0) {
                return;
            }
            const Mode up = m_Chain[static_cast<size_t>(m_Idx - 1)];
            if (since < (cheap(cur, up) ? kUpDwellCheapUs : kUpDwellPanelUs)) {
                return;
            }
            if (up.row >= 0 && nowUs < m_Fail[static_cast<size_t>(up.row)].untilUs) {
                return;  // 上次在那個模式撐不住，等待還沒到期
            }
            if (!calm()) {
                return;
            }
            int worst = 0;
            if (m_QpEver) {
                for (int i = 0; i < kUpWindows; ++i) {
                    if (hist(i).qpX10 <= 0) {
                        return;  // 缺一個視窗的 QP：先不升
                    }
                    worst = (std::max)(worst, hist(i).qpX10);
                }
                if (predictQpX10(worst, cur, up) > kQpUpX10) {
                    return;
                }
            }
            ++m_Ups;
            m_ProbeOriginRow = cur.row;
            say("%s -> %s (%s): last 30 s calm, worst encoder QP %.1f -> predicted %.1f; %s; back to %s directly if it does not hold",
                name(cur).s, name(up).s, causeName(Cause::Up), worst / 10.0, predictQpX10(worst, cur, up) / 10.0,
                cheap(cur, up) ? "no panel change" : "panel changes", name(cur).s);
            m_Idx = m_Idx - 1;
            begin(up, Cause::Up, false, nowUs);
        }

        const ModeRow* m_Table = kModeTable;
        int m_Rows = kModeRows;
        bool m_Configured = false;
        bool m_Manual = false;
        Caps m_Caps;
        std::array<Mode, kMaxModes> m_Chain {};
        int m_N = 0;
        int m_Idx = 0;   // 目標在 m_Chain 的位置
        Mode m_Tgt;

        float m_ActHz = 0.0f;
        int m_ActDiv = 1;
        bool m_Busy = false;
        float m_SentHz = 0.0f;  // 送出上一步時的實際狀態（看它生效了沒）
        int m_SentDiv = 1;

        bool m_InFlight = false;
        bool m_FlightPanel = false;
        bool m_FlightDown = false;
        bool m_LastCheap = true;
        bool m_JustSwitched = false;
        Cause m_FlightCause = Cause::None;
        uint64_t m_FlightSinceUs = 0;
        uint64_t m_StepSentUs = 0;
        uint64_t m_StartUs = 0;
        uint64_t m_SwitchUs = 0;
        uint64_t m_QpSettleUntilUs = 0;
        uint64_t m_ProbeUntilUs = 0;
        uint64_t m_BottomLogUs = 0;
        int m_ProbeOriginRow = -1;
        uint32_t m_LastSwitchMs = 0;

        std::array<Fail, kMaxModes> m_Fail {};
        std::array<Win, kHist> m_Hist {};
        int m_HistHead = 0;
        int m_HistN = 0;
        uint32_t m_QpSum = 0, m_QpCount = 0;
        bool m_QpEver = false;

        uint32_t m_Downs = 0, m_Ups = 0, m_ProbeFails = 0, m_BottomHolds = 0, m_PanelSwitches = 0, m_CheapSwitches = 0, m_StepFails = 0;

        std::array<std::array<char, 320>, kMsgs> m_Msgs {};
        int m_MsgHead = 0, m_MsgN = 0;
    };

}  // namespace xrrate
