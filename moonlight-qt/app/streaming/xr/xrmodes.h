// VipleStream 2.0 §VR-MODES（2026-12-05）：設定是「自動」的 VR 場次在一張「模式表」上移動。一個模式＝
// （面板更新率、串流分頻、補不補幀）；表由上到下是偏好順序，撐不住就往下、線路變好再往上，底之下不再動作。
// 這裡只做「決定去哪個模式」與「分幾步走過去」；真的換面板與 host 更新率的是 HzLadder（xrratehz.h），換分頻的是
// AutoRate（xrrateauto.h），補幀跟著分頻開關（SynthGate）。header-only、不依賴 OpenXR／Qt，離線測試共用同一份。
//
// 使用者 12-05：「72 就最底了，撐不住乾脆別玩了，應該以網路、運算、體驗綜合排序，例如 144 > 120 > 72＋補幀 > 90 >
// 60＋補幀 > 72 > 45＋補幀，以上為舉例，請你根據指標設計」；流暢與跟手第一、畫質其次。
//
// 12-05 同一條遠端線路（RTT 約 27 ms、每眼 1440、HEVC、Eleven Table Tennis）各模式的量測（完整的表與算法在
// docs/steam_frame_client.md §16）。「晚到的格」＝預期外的重複格（一張影像多停的格數，§VR-RATE-AUTO 的定義）：
//   模式（面板／串流）  內容年齡 p50   晚到的格／10 s   多停 ≥4 格的段／10 s   沒有補幀可顯示的格／10 s   同 10 Mbps 酬載的 QP
//   144/144              82.8 ms        38～78           0～2                   –                          35.8
//   120/120              89.4           6～19            0～1                   –                          31.7
//   144/72＋補幀         72.1           68～111          0～5                   0～3                       31.5
//   120/60＋補幀         76.4           30～93           0～5                   0～7                       31.0
//   90/90                90.3           6～22            –                      –                          30.2
//   90/45＋補幀          84.0           10～41           0～1                   1～12                      28.6
//   72/72                98.9           2～4             –                      –                          30.4
// 讀法：
//   1. 補幀模式比同一個面板更新率的 1:1 跟手（144/72＋補幀 72 ms 對 144/144 83 ms、120/120 89 ms），但晚到的格反而多：
//      補幀時不排緩衝（它的內容年齡低，有一部分就是少了這段緩衝）。晚一格到的那一格顯示的仍是補出來的影像，畫面上是
//      「補出來的那一格多停一格」；它看不看得出來、補出來的畫面夠不夠好，都還沒有人配戴確認過。
//   2. 所以表的順序照使用者的例子：1:1 的 120 排在 72＋補幀前面（12-05 查核後改回；之前把 72＋補幀排在 120 前面，理由
//      拿「沒被補幀蓋住的重複格」比 1:1 的「重複格」，不是同一種數字）。配戴確認補幀畫面之後要不要對調，只改 kModeTable。
//   3. 往下一步要有用，串流幀率就要真的變低（每張的位元變多、晚到的影像有更多時間補）。排在某個模式後面、串流幀率
//      卻沒有比它低一成以上的模式不會被走到（buildChain 的 kReliefRatio）：有補幀可用時 90/90、72/72 是這樣（排在
//      144/72＋補幀之後、串流不比 72 fps 低）；它們是「不能補幀」的場次用的 1:1 階梯。
//   4. 120/60＋補幀對 144/72＋補幀：QP 只好 0.5（量測的重複性約 ±1）、內容年齡多 4 ms，還要換一次面板——不放進
//      144 Hz 開場的表；120 Hz 開場的場次它就是「開場更新率半速＋補幀」那一列。
//
// 移動的規則（5 秒一個視窗，來自 AutoRate；QP 是 host 每秒回報的編碼器平均 QP）。流暢與跟手第一、畫質其次：
//   撐不住（往下一個模式）——看的是使用者看得到的停頓，1:1 與補幀各用自己的訊號：
//     1:1 的模式：預期外的重複格，最近 3 個視窗合計 ≥ 45、至少 2 個各 ≥ 10（和 §VR-RATE-AUTO 同一條）。
//     補幀的模式：不看晚一格到的重複格（上面那條線路 144/72＋補幀每 15 秒 125～168 格，照 1:1 的條件一定成立，12-05 的
//       自動場次因此一分鐘內固定掉到底）。改看 (a) 一張影像多停 ≥ 4 格的段數（Window::holds）：3 個視窗合計 ≥ 15、至少
//       2 個各 ≥ 4；或 (b) 沒有補出來的影像可顯示的格數（Window::bareRep，同一張真的影像再顯示一格，和 1:1 的重複格是
//       同一種停頓）：合計 ≥ 45、至少 2 個各 ≥ 10。量測的線路每 15 秒 (a) 0～8、(b) 0～18；12-05 晚上線路差的幾場
//       144/72＋補幀 (a) 22～70。
//       (b) 不含 §VR-SWAP-REUSE 自己決定不補的格（2.0.437；Window::bareReuse，往下、平靜、試升失敗三處都不看）：那是
//       我們為了避開閃一格選擇不補的，不是線路撐不住的訊號。2.0.436 真頭盔把它算進去，144/72＋補幀三次往下與唯一一次
//       試升失敗全部是 (b) 46～101（(a) 只有 4～11），那個模式只撐 30～45 秒。補幀運算來不及（§VR-SYNTH-BUSY）、host 的
//       向量沒到的格照樣算。
//     兩種都一樣：3 個視窗裡有中斷（斷流 ≥ 3 次）就不判（降了也救不了）；重複格七成以上是影像到了來不及顯示＝頭盔
//       跟不上，照樣往下，但那個模式 5 分鐘後才再試。
//   畫質（最近 4 個視窗有 3 個 QP ≥ 31）——只有兩種情況才往下：
//     (a) 有一個較低的模式「體驗不比現在差」（neutral()：預估的內容年齡多不到 7 ms、真影像的幀率不低於現在的 74%，
//         也就是面板降一階的 1:1：144→120、120→90），而且預估 QP 會變好 → 去那個模式；
//     (b) QP 已經頂到上限（4 個視窗有 3 個 ≥ 35.5）→ 往下一個模式（一次一步）。
//     其他情況不動：不會因為 QP 31 就把真影像的幀率減半、或從 144/72＋補幀掉到 90/45＋補幀（內容年齡 72 → 84 ms）。
//   往上——一次一個模式：停留滿（不換面板 60 秒、換面板 120 秒）、最近 30 秒平靜（1:1：每個視窗重複格 ≤ 10、每 15 秒
//     ≤ 22；補幀：每個視窗多停 ≥4 格的段 ≤ 3、每 15 秒 ≤ 7，沒有補幀的格每個視窗 ≤ 12、每 15 秒 ≤ 30；都沒有斷流）、
//     那個模式的「失敗記憶」已經到期，而且預估到上面那個模式的 QP 不會讓它再因畫質掉下來：上面那個模式會在 QP 31 掉回來
//     的（neutral 的那一對）要 ≤ 27；只有頂到上限才會掉回來的要 ≤ 32.5。
//   預估 QP＝QP＋4.5×log2(串流幀率比)，補幀的模式另加 1.5（協力向量佔掉的位元）。係數是量測表的平均（每倍幀率
//     3.5～4.9、補幀 +1.1～+1.7）；原本的 6 與 3 高估了差距，往上的條件因此過嚴（90/45＋補幀要 QP ≤ 22.9 才回得去）。
//   失敗記憶——每個模式記上次為什麼撐不住、多久之內不再試：因停頓降下來的，光是畫質有餘裕不會升回去。試升後 probe
//     時間內（不換面板 30 秒、換面板 60 秒）又撐不住＝試升失敗：直接回原本的模式（不是再照規則往下找），那個模式的
//     等待加倍（上限 10 分鐘）；撐過就還原。
//   試升期間的快速判定（12-06）——除了平時那一條（3 個視窗），最近 2 個視窗的密度到了平時的門檻也判：合計 ≥ 平時合計
//     的 2/3（無條件進位：重複格與沒有補幀的格 30、長停頓 10）、而且最新一個 ≥ 平時「各 ≥」的那個數（10／4）。只有一個
//     視窗時它自己要到那個合計（密度是平時的兩倍）。原本是「最新 ≥ 4 且兩個合計 ≥ 8」（補幀）與「≥ 12 且合計 ≥ 22」
//     （1:1、沒有補幀的格），比平時的 15 秒 15 段／45 格還嚴：12-05 晚上真頭盔 4 次試升全部在 10～25 秒內被它判失敗，
//     其中兩次（兩個視窗合計 8、9 段）照平時的密度不算撐不住。
//   換面板後的第一個視窗不算（12-06）——AutoRate 已經略過切換後 4 秒內開始的那個視窗；面板換過的那一次再略過下一個
//     （kPanelSettleWindows）。來源在 host：換更新率時 latch 控制器重新起算、擷取節拍重新確認（host log 的 cadence
//     unsure → locked 約 10 秒），那 10 秒內 host 自己掉的格比平時多（12-05 a6 場：切換後 5～10 秒的那個視窗長停頓
//     14 段，之前同一個模式每個視窗 0～7）。頭盔端「面板到位」的判定沒有錯（顯示週期 0.6 秒就變了、之後每 10 秒的
//     格數也對）；SteamVR 設定「寫完」的時間只是那條執行緒讀回確認的耗時，不是面板的狀態，等它沒有用。
//   畫質往下之後核對（12-06）——因畫質往下的那一步到位約 20 秒後，QP 沒有比往下前好至少 1.5（kQualityGainX10）：
//     回原本的模式，這一場不再因畫質往下（12-05 晚上碼率釘在 14／10／5 Mbps 的三場：144/72＋補幀 → 90/45＋補幀之後
//     QP 35.7 → 36.6、36.9 → 36.9、36.9 → 36.9，內容年齡多 7～10 ms，白賠）。
//   底——表的最後一個模式之下不再動作（只記次數）。
//   切換成本——換面板每次凍 13～25 格、2～5 秒才生效：換面板的那一步停留拉長（往上 120 秒；往下，剛換過面板或下一步
//     要換面板時，在目前的模式至少停留 30 秒，不換面板的是 10 秒）；只換分頻／補幀的那一步約 0.1 秒、不凍格。
//
// 能力（Caps）不同的場次自動只用表的子集合：面板換不了（其他頭盔、runtime 與設定途徑都被拒、使用者自己在頭盔上改了
// 更新率）→ 只剩目前面板更新率的全速與半速；不能補幀 → 1:1 的階梯；host 不肯半速 → 沒有半速的模式；host 的協力向量
// 不會跟著更新率換預算（host 沒有回報旗標 VIPLE_VR_HZ_F_MV_LIVE）→ 不用「降面板＋補幀」的模式。
// 舊 host（不認得 C2S_HZ）完全不經過這裡，仍是 §VR-RATE-AUTO 原本的全速 ↔ 半速。一幀兩張影像（雙顯卡 VR 加速）的場次
// 2026-12-20 起 host 的 runtime 能換更新率時也走這裡（§VR-RT-PACE）。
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
        {120.0f, 1, false},  // 120/120：每一格都是真的影像；補幀的畫面配戴確認之前排在 72＋補幀前面（使用者的例子也是）
        {0.0f, 2, true},     // 開場更新率、串流半速＋補幀（144/72＋補幀）
        {90.0f, 1, false},   // 90/90：有補幀可用時走不到（串流不比上一步低）；不能補幀的場次的 1:1 階梯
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

    // 試升期間的快速判定看 2 個視窗、平時看 3 個：同樣的每秒密度＝平時合計的 2/3（無條件進位）
    constexpr uint32_t probeSum(uint32_t downSum) { return (downSum * 2u + 2u) / 3u; }

    class ModeLadder {
    public:
        static constexpr int kMaxModes = 12;
        static constexpr int kMaxRungs = 8;
        static constexpr float kHzTolerance = 0.03f;
        static constexpr float kMinSynthFps = 45.0f;   // 補幀時串流最低（host 的下限，vr::refresh::k_min_stream_fps）
        static constexpr float kMinPlainFps = 72.0f;   // 不補幀時串流最低（使用者 12-05：「72 就最底了」）
        static constexpr double kReliefRatio = 0.90;   // 下一個模式的串流幀率要 ≤ 上一個的九成才算「有用的一步」
        // 預估 QP 的係數（12-05 量測表，同 10／20 Mbps 酬載）：串流幀率每減半 QP −3.5～−4.9；補幀的模式同幀率多
        // 1.1～1.7（72/72 對 144/72＋補幀；協力向量佔掉的位元）
        static constexpr double kQpPerOctaveX10 = 45.0;
        static constexpr int kSynthQpX10 = 15;
        static constexpr int kQpDownX10 = 310;
        static constexpr int kQpUpX10 = 270;           // 往上：上面那個模式會在 kQpDownX10 因畫質掉回來（neutral 的那一對）
        static constexpr int kQpUpHardX10 = 325;       // 往上：上面那個模式只有頂到 kQpSaturatedX10 才會掉回來
        static constexpr int kQpSaturatedX10 = 355;
        // 畫質觸發的往下只走「體驗不比現在差」的模式：預估的內容年齡多不到這麼多（使用者說的約 5 ms；144→120 量到
        // 6.6 ms、估計式 5.9 ms，量測的重複性約 ±2 ms，所以門檻放在 7）、真影像的幀率不低於現在的這個比例（面板降一階）
        static constexpr double kQualityAgeTolMs = 7.0;
        static constexpr double kQualityFpsRatio = 0.74;
        // 內容年齡的估計式（只拿來比模式之間的差；12-05 量測表擬合，七個模式誤差 ≤ 2.7 ms）：
        //   相對年齡＝kAgePerPeriod×顯示週期＋（1:1 才有）kAgeBufShare×緩衝格數×顯示週期
        // 緩衝格數＝開場更新率 kAgeBufFrames 格，面板降下來後照時間換算（至少 1；和 XrContext 給影像緩衝的上限同一條）
        static constexpr double kAgePerPeriod = 2.85;
        static constexpr double kAgeBufShare = 0.7;
        static constexpr int kAgeBufFrames = 2;
        // 補幀模式「撐不住」的訊號（最近 3 個視窗；見檔頭）
        static constexpr uint32_t kSynthHoldSum = 15;   // 多停 ≥ AutoRate::kHoldRunSlots 格的段數合計
        static constexpr uint32_t kSynthHoldEach = 4;   // 至少 2 個視窗各這麼多
        static constexpr uint32_t kBareSum = AutoRate::kDownSum;    // 沒有補幀可顯示的格：和 1:1 的重複格同一種停頓、同一組門檻
        static constexpr uint32_t kBareEach = AutoRate::kDownEach;
        // 補幀模式的平靜（往上用；最近 kUpWindows 個視窗）
        static constexpr uint32_t kSynthHoldUpMax = 3;
        static constexpr uint32_t kSynthHoldUpSum15 = kSynthHoldSum / 2;
        static constexpr uint32_t kBareUpMax = 12;      // 90/45＋補幀在量測的線路上每 10 秒 1～12 格（補幀運算偶爾趕不上）
        static constexpr uint32_t kBareUpSum15 = 30;
        // 試升期間的快速判定（最近 2 個視窗）：和平時撐不住的門檻（3 個視窗）同樣的每秒密度，不更嚴——合計 ≥ 平時合計的
        // 2/3（無條件進位），最新一個 ≥ 平時「至少 2 個各 ≥」的那個數。只有一個視窗時它自己要到那個合計
        static constexpr uint32_t kSynthHoldProbe = kSynthHoldEach;
        static constexpr uint32_t kSynthHoldProbeSum = probeSum(kSynthHoldSum);  // 10
        static constexpr uint32_t kBareProbe = kBareEach;
        static constexpr uint32_t kBareProbeSum = probeSum(kBareSum);             // 30
        static constexpr uint32_t kRepProbe = AutoRate::kDownEach;
        static constexpr uint32_t kRepProbeSum = probeSum(AutoRate::kDownSum);    // 30
        // 面板換過之後，AutoRate 交出來的第一個視窗不算（host 的 latch 與擷取節拍還在重新鎖定，見檔頭）
        static constexpr int kPanelSettleWindows = 1;
        // 畫質往下之後的核對：到位後這麼久（第一個在這之後結算的視窗，實際約 20 秒）QP 要比往下前好這麼多，否則回原模式、
        // 這一場不再因畫質往下。核對時一個有 QP 的視窗都沒有就再等，最多再等 kQualityCheckGraceUs
        static constexpr uint64_t kQualityCheckUs = 18000000ull;
        static constexpr uint64_t kQualityCheckGraceUs = 15000000ull;
        static constexpr int kQualityGainX10 = 15;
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
        // §VR-RATE-GAMEHALF：遊戲穩定跑一半的試升等待（30 秒起、試升失敗加倍、上限 4 分鐘，和 AutoRate 同一組數）
        static constexpr uint64_t kGameHalfDwellStartUs = 30000000ull;
        static constexpr uint64_t kGameHalfDwellMaxUs = 240000000ull;
        static constexpr uint64_t kHeadsetBackoffUs = AutoRate::kUpDwellHeadsetUs;
        static constexpr uint64_t kBackoffMaxUs = 600000000ull;
        static constexpr uint64_t kProbeCheapUs = 30000000ull;
        static constexpr uint64_t kProbePanelUs = 60000000ull;
        static constexpr uint64_t kStepRetryUs = 5000000ull;      // 一步送出後這麼久還沒開始就再送
        static constexpr uint64_t kFlightTimeoutUs = 60000000ull;  // 一次切換這麼久沒走完＝放棄，留在實際的模式
        static constexpr uint64_t kBottomLogUs = 60000000ull;
        static constexpr int kHist = 8;

        // Stall＝補幀的模式撐不住（看得到的停頓）；QualityBack＝畫質往下之後 QP 沒有變好，回原本的模式。
        // GameHalf＝遊戲自己穩定跑在面板的一半（§VR-RATE-GAMEHALF，見 xrrateauto.h）：直接到同更新率的半速＋補幀。
        // 加在最後，前面的值不動
        enum class Cause : uint8_t { None = 0, Quality, Repeat, Headset, ProbeFail, Up, Dev, Adopt, Stall, QualityBack, GameHalf };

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
            return qpX10 +
                   static_cast<int>(std::lround(kQpPerOctaveX10 * std::log2(static_cast<double>(to.fps()) / static_cast<double>(from.fps())))) +
                   (to.synth ? kSynthQpX10 : 0) - (from.synth ? kSynthQpX10 : 0);
        }

        // 模式 m 的相對內容年齡（ms；只拿來比兩個模式的差，見 kAgePerPeriod）。startHz＝這一場開場的更新率
        static double relAgeMs(const Mode& m, float startHz)
        {
            if (!(m.hz > 0.0f)) {
                return 0.0;
            }
            const double periodMs = 1000.0 / static_cast<double>(m.hz);
            double age = kAgePerPeriod * periodMs;
            if (m.div == 1) {
                double frames = kAgeBufFrames;
                if (startHz > 0.0f && periodMs > 1.05 * 1000.0 / static_cast<double>(startHz)) {
                    frames = (std::max)(1.0, static_cast<double>(std::lround(kAgeBufFrames * (1000.0 / static_cast<double>(startHz)) / periodMs)));
                }
                age += kAgeBufShare * frames * periodMs;
            }
            return age;
        }

        // 從 from 換到 to，體驗（跟手與流暢）是不是「不比現在差」：畫質觸發的往下只走這種（QP 頂到上限除外）
        static bool neutral(const Mode& from, const Mode& to, float startHz)
        {
            return relAgeMs(to, startHz) - relAgeMs(from, startHz) <= kQualityAgeTolMs &&
                   static_cast<double>(to.fps()) >= kQualityFpsRatio * static_cast<double>(from.fps());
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
            clearGameHalf();  // §VR-RATE-GAMEHALF：表重建了，下面記的模式位置不能用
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
            x.holds = w.holds;
            x.bare = w.bareRep;
            x.bareReuse = w.bareReuse;
            x.qpX10 = m_QpCount >= static_cast<uint32_t>(kMinQpSamples) ? static_cast<int>(m_QpSum / m_QpCount) : 0;
            // §VR-RATE-GAMEHALF：這一窗是不是「遊戲穩定跑面板一半」（判定在 AutoRate，只有全速窗落入範圍）
            x.stableHalf = AutoRate::stableHalfWindow(w);
            x.newFrames = w.newFrames;
            x.slotCount = w.slotCount;
            x.gaps = w.gaps;
            x.gapsTwo = w.gapsTwo;
            m_QpSum = 0;
            m_QpCount = 0;
            if (m_InFlight) {
                return;  // 切換中量到的不算
            }
            if (m_SkipWindows > 0) {
                // 面板剛換過：這個視窗裡的停頓有一部分是 host 重新鎖定節拍造成的，不拿來判斷（試升的快速判定、平時的
                // 往下、往上的平靜都不看它）
                --m_SkipWindows;
                ++m_PanelSkips;
                say("first window after the panel change is not judged (the host is still re-locking its frame timing): rep=%u "
                    "holds=%u bare=%u stalls=%u (%u skipped this session)",
                    x.shortRep, x.holds, x.bare, x.stalls, m_PanelSkips);
                return;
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
                m_SkipWindows = m_FlightPanel ? kPanelSettleWindows : 0;
                if (m_FlightCause == Cause::Quality && m_QCheckArmed) {
                    m_QCheckUntilUs = nowUs + kQualityCheckUs;  // 這一步有沒有用，到時候核對
                }
                m_QCheckArmed = false;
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
                m_SkipWindows = kPanelSettleWindows;
                m_QCheckUntilUs = 0;
                clearGameHalf();  // §VR-RATE-GAMEHALF：面板更新率被別人換了，舊的配對不能用
            }
        }

        // §VR-RATE-AUTO：主機在相容性退回重啟完成後主動將分頻重設回 1（seq=0）。
        // 清掉各模式的失敗冷卻記憶（單顯卡與雙顯卡負載不同，舊的冷卻不能沿用）並對齊實際狀態重新評估
        void onHostRateReset(uint64_t nowUs)
        {
            if (!m_Configured) {
                return;
            }
            m_Fail.fill(Fail());
            m_InFlight = false;
            m_ProbeUntilUs = 0;
            m_ProbeOriginRow = -1;
            m_QCheckUntilUs = 0;
            m_QCheckArmed = false;
            clearGameHalf();  // §VR-RATE-GAMEHALF：host 重設回全速，配對從頭來
            clearWindows();
            adopt(nowUs);
        }

        // §VR-RATE-AUTO：主機在重啟／等待畫面期間忽略了降半速要求（維持 div=1）。
        // 取消目前這趟切換並對齊實際狀態，避免每 5 秒重試把降速要求再送出去
        void onDivIgnored(uint64_t nowUs)
        {
            if (!m_Configured) {
                return;
            }
            if (m_InFlight && m_Tgt.div == 2 && m_ActDiv == 1) {
                m_InFlight = false;
                m_ProbeUntilUs = 0;
                m_ProbeOriginRow = -1;
                m_QCheckUntilUs = 0;
                m_QCheckArmed = false;
                clearGameHalf();  // §VR-RATE-GAMEHALF：降半速被忽略（重啟／等待畫面）後從頭評估，不立刻重送
                clearWindows();
                adopt(nowUs);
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
            // §REVIEW-1215 R074：不修——m_Busy 時先 return，下面的切換逾時不會被檢查：執行端一直回報 busy 就永遠停在
            // 切換中。busy 是執行端回報的，HzLadder 的等待狀態各有自己的逾時（最長 20 秒），正常不會一直 busy。
            // 把 kFlightTimeoutUs（60 秒）的檢查搬到這之前是改狀態轉移：兩步的切換每一步都可能等到二十幾秒，
            // 加起來離 60 秒不遠，會不會把走得慢但會成功的切換判成失敗要 tests/xr_modes 加案例與頭盔實跑才知道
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
                case Cause::Stall: return "visible stalls while synthesizing";
                case Cause::Headset: return "headset cannot keep up";
                case Cause::ProbeFail: return "the higher mode did not hold, back to the previous one";
                case Cause::Up: return "calm and quality has headroom, trying the next mode up";
                case Cause::Dev: return "dev schedule";
                case Cause::Adopt: return "following the actual state";
                case Cause::QualityBack: return "stepping down did not improve the picture, back to the previous mode";
                case Cause::GameHalf: return "the game itself is running at half the panel rate, synthesizing the missing slots";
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
        uint32_t panelSkips() const { return m_PanelSkips; }          // 面板換過之後沒拿來判斷的視窗數
        uint32_t qualityReverts() const { return m_QualityReverts; }  // 畫質往下沒有用、回原模式的次數
        bool qualityDownOff() const { return m_QualityOff; }          // 這一場不再因畫質往下
        uint32_t gameHalfDowns() const { return m_GameHalfDowns; }            // §VR-RATE-GAMEHALF
        uint32_t gameHalfProbeFails() const { return m_GameHalfProbeFails; }  // 試升回去又穩定跑一半的次數
        bool gameHalfActive() const { return m_GameHalfActive; }
        uint64_t gameHalfDwellUs() const { return m_GameHalfDwellUs; }
        bool qualityCheckPending() const { return m_QCheckUntilUs != 0 || m_QCheckArmed; }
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
            uint32_t shortRep = 0, stalls = 0, headsetRep = 0, holds = 0, bare = 0;
            uint32_t bareReuse = 0;  // §VR-SWAP-REUSE 自己決定不補的格：只印在 log，任何判斷都不看
            int qpX10 = 0;
            // §VR-RATE-GAMEHALF：log 與判斷用（stableHalf 是 AutoRate::stableHalfWindow 的結果）
            bool stableHalf = false;
            uint32_t newFrames = 0, slotCount = 0, gaps = 0, gapsTwo = 0;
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

        // §VR-RATE-GAMEHALF：結束「遊戲跑一半」這一組（撐過試升、模式表重建、host 重設、面板被換掉…）。
        // 等待回到 30 秒起算——下一組的加倍從頭來
        void clearGameHalf()
        {
            m_GameHalfActive = false;
            m_GameHalfProbe = false;
            m_GameHalfOriginIdx = -1;
            m_GameHalfSynthIdx = -1;
            m_GameHalfDwellUs = kGameHalfDwellStartUs;
        }

        // §VR-RATE-GAMEHALF：同一個面板更新率的半速＋補幀模式在表上的位置（−1＝沒有：補幀不可用、或這一場的
        // 表沒有這一列）。不要求在目前模式之後：表是照串流幀率遞減排的，同更新率半速的幀率是現在的一半，
        // 有這一列的話它本來就在後面
        int gameHalfSynthIdx() const
        {
            if (m_Idx < 0 || m_Idx >= m_N) {
                return -1;
            }
            const float hz = m_Chain[static_cast<size_t>(m_Idx)].hz;
            for (int i = 0; i < m_N; ++i) {
                const Mode& m = m_Chain[static_cast<size_t>(i)];
                if (m.div == 2 && m.synth && sameHz(m.hz, hz)) {
                    return i;
                }
            }
            return -1;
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
                m_QCheckUntilUs = 0;
                m_QCheckArmed = false;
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
            m_SkipWindows = 0;      // 到位時再依有沒有換面板設定
            m_QCheckUntilUs = 0;    // 任何新的切換都取消還沒做的畫質核對（因畫質往下的那一步由 decide() 在這之後設）
            m_QCheckArmed = false;
            clearWindows();
        }

        float topHz() const { return m_Caps.panelSwitch ? m_Caps.startHz : m_Caps.fixedHz; }

        // 最近 n 個視窗的合計
        struct Sums {
            uint32_t shortRep = 0, headset = 0, holds = 0, bare = 0, bareReuse = 0;
        };
        Sums sums(int n) const
        {
            Sums t;
            for (int i = 0; i < (std::min)(n, m_HistN); ++i) {
                t.shortRep += hist(i).shortRep;
                t.headset += hist(i).headsetRep;
                t.holds += hist(i).holds;
                t.bare += hist(i).bare;
                t.bareReuse += hist(i).bareReuse;
            }
            return t;
        }

        // 「撐不住」的判定：None／Repeat（1:1：預期外的重複格，和 AutoRate 降半速的那一條相同）／Stall（補幀：看得到的
        // 停頓）／Headset
        Cause holdVerdict(const Mode& cur) const
        {
            if (m_HistN < 3) {
                return Cause::None;
            }
            int eachRep = 0, eachHold = 0, eachBare = 0;
            for (int i = 0; i < 3; ++i) {
                if (outage(hist(i))) {
                    return Cause::None;  // 中斷不觸發（半速、降面板都救不了）
                }
                eachRep += hist(i).shortRep >= AutoRate::kDownEach ? 1 : 0;
                eachHold += hist(i).holds >= kSynthHoldEach ? 1 : 0;
                eachBare += hist(i).bare >= kBareEach ? 1 : 0;
            }
            const Sums t = sums(3);
            const bool headset = t.shortRep > 0 && static_cast<double>(t.headset) >= AutoRate::kHeadsetShare * static_cast<double>(t.shortRep);
            if (!cur.synth) {
                if (t.shortRep >= AutoRate::kDownSum && eachRep >= 2) {
                    return headset ? Cause::Headset : Cause::Repeat;
                }
                return Cause::None;
            }
            // 補幀：晚一格到的重複格（shortRep 的大宗）不算；看多停很久的段數與沒有補幀可顯示的格
            const bool holdBad = t.holds >= kSynthHoldSum && eachHold >= 2;
            const bool bareBad = t.bare >= kBareSum && eachBare >= 2;
            if (!holdBad && !bareBad) {
                return Cause::None;
            }
            return holdBad && headset ? Cause::Headset : Cause::Stall;
        }

        // 試升期間的快速判定：最近 2 個視窗的密度到了平時撐不住的門檻就判（常數與理由見 kSynthHoldProbeSum 那一段；1:1 看重複格，補幀看
        // 它自己的兩個訊號）。AutoRate 自己的 kProbeFail／kProbeFailSum（12／22）只剩沒有模式表的場次在用
        static constexpr bool probePairFails(uint32_t newest, uint32_t prev, uint32_t each, uint32_t sum)
        {
            return newest >= each && newest + prev >= sum;
        }
        bool probeFastFail(const Mode& cur) const
        {
            if (m_HistN < 1 || outage(hist(0))) {
                return false;
            }
            const bool prevOk = m_HistN >= 2 && !outage(hist(1));
            if (!cur.synth) {
                return probePairFails(hist(0).shortRep, prevOk ? hist(1).shortRep : 0, kRepProbe, kRepProbeSum);
            }
            return probePairFails(hist(0).holds, prevOk ? hist(1).holds : 0, kSynthHoldProbe, kSynthHoldProbeSum) ||
                   probePairFails(hist(0).bare, prevOk ? hist(1).bare : 0, kBareProbe, kBareProbeSum);
        }

        // 畫質的判定：最近 kQualityWindows 個視窗有 kQualityBadWindows 個 QP ≥ 門檻；qpX10＝那幾個的平均（0＝沒有），
        // saturated＝有 kQualityBadWindows 個頂到上限（真正需要多少位元不知道）
        struct Quality {
            int qpX10 = 0;
            bool saturated = false;
        };
        Quality qualityVerdict() const
        {
            Quality q;
            if (m_HistN < kQualityWindows) {
                return q;
            }
            int bad = 0, sat = 0, sum = 0;
            for (int i = 0; i < kQualityWindows; ++i) {
                if (hist(i).qpX10 >= kQpDownX10) {
                    ++bad;
                    sum += hist(i).qpX10;
                }
                sat += hist(i).qpX10 >= kQpSaturatedX10 ? 1 : 0;
            }
            if (bad >= kQualityBadWindows) {
                q.qpX10 = sum / bad;
                q.saturated = sat >= kQualityBadWindows;
            }
            return q;
        }

        // 平靜（往上用）：目前的模式是 1:1 就看重複格，是補幀就看它自己的訊號。
        // §RATE-UP-STALL-1214：與 AutoRate::upBlocker() 一致，不能是中斷視窗，每 15 秒容許 kUpStallsPer15 次零星斷流
        bool calm(const Mode& cur) const
        {
            if (m_HistN < kUpWindows) {
                return false;
            }
            Sums a, b;
            uint32_t stallsA = 0, stallsB = 0;
            for (int i = 0; i < kUpWindows; ++i) {
                const Win& w = hist(i);
                if (outage(w)) {
                    return false;
                }
                if (cur.synth ? (w.holds > kSynthHoldUpMax || w.bare > kBareUpMax) : w.shortRep > AutoRate::kUpMax) {
                    return false;
                }
                Sums& t = i < kUpWindows / 2 ? a : b;
                t.shortRep += w.shortRep;
                t.holds += w.holds;
                t.bare += w.bare;
                (i < kUpWindows / 2 ? stallsA : stallsB) += w.stalls;
            }
            if (stallsA > AutoRate::kUpStallsPer15 || stallsB > AutoRate::kUpStallsPer15) {
                return false;
            }
            if (cur.synth) {
                return a.holds <= kSynthHoldUpSum15 && b.holds <= kSynthHoldUpSum15 && a.bare <= kBareUpSum15 && b.bare <= kBareUpSum15;
            }
            return a.shortRep <= AutoRate::kUpSum15 && b.shortRep <= AutoRate::kUpSum15;
        }

        // 往下去哪個模式（−1＝不動）。停頓：下一個。畫質：頂到上限就下一個（一次一步）；否則只去「體驗不比現在差」
        // 而且預估 QP 會變好的第一個模式，沒有就不動（流暢與跟手第一、畫質其次）
        int downTarget(Cause c, const Quality& q) const
        {
            if (m_Idx >= m_N - 1) {
                return -1;
            }
            if (c != Cause::Quality || q.saturated) {
                return m_Idx + 1;
            }
            const Mode& cur = m_Chain[static_cast<size_t>(m_Idx)];
            for (int i = m_Idx + 1; i < m_N; ++i) {
                const Mode& m = m_Chain[static_cast<size_t>(i)];
                if (neutral(cur, m, topHz()) && predictQpX10(q.qpX10, cur, m) < q.qpX10) {
                    return i;
                }
            }
            return -1;
        }

        // log 用：最近 15 秒的訊號寫成一段
        struct Text {
            char s[176];
        };
        Text signalText(const Mode& cur) const
        {
            Text t {};
            const Sums x = sums(3);
            if (cur.synth) {
                // 行尾的 swapchain skips＝§VR-SWAP-REUSE 自己決定不補的格（不在前面那個數字裡）
                std::snprintf(t.s, sizeof(t.s),
                              "last 15 s: long holds=%u, slots with no synthesized frame=%u (late repeats %u, not judged; own swapchain "
                              "skips %u, not judged)",
                              x.holds, x.bare, x.shortRep, x.bareReuse);
            }
            else {
                std::snprintf(t.s, sizeof(t.s), "short repeats last 15 s=%u (headset %u)", x.shortRep, x.headset);
            }
            return t;
        }
        // log 用：QP 與預估。還沒有 QP 視窗（qpX10 ≤ 0）就照實寫，不印「0.0 -> 負數」
        static Text qpText(int qpX10, const Mode& from, const Mode& to)
        {
            Text t {};
            if (qpX10 > 0) {
                std::snprintf(t.s, sizeof(t.s), "encoder QP %.1f -> predicted %.1f", qpX10 / 10.0, predictQpX10(qpX10, from, to) / 10.0);
            }
            else {
                std::snprintf(t.s, sizeof(t.s), "encoder QP not measured yet");
            }
            return t;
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
                if (m_GameHalfProbe) {
                    // §VR-RATE-GAMEHALF：遊戲跑回全速並撐過試升——配對結束，等待回到 30 秒起算
                    clearGameHalf();
                }
            }
            // §VR-RATE-GAMEHALF：配對還在、卻已經不在配對的兩個模式上（被別的原因降到更下面、adopt 換了位置…）：
            // 配對作廢，照原本的模式表規則走，不留著舊的 index 硬升回去
            if (m_GameHalfActive && !m_GameHalfProbe && m_Idx != m_GameHalfSynthIdx) {
                clearGameHalf();
            }
            const bool probe = m_ProbeUntilUs != 0;
            const uint64_t since = nowUs - m_SwitchUs;
            // 0. 因畫質往下的那一步有沒有用：QP 沒有變好就回原本的模式，這一場不再因畫質往下
            if (m_QCheckUntilUs != 0 && nowUs >= m_QCheckUntilUs) {
                int sum = 0, n = 0;
                for (int i = 0; i < (std::min)(m_HistN, kQualityWindows); ++i) {
                    if (hist(i).qpX10 > 0) {
                        sum += hist(i).qpX10;
                        ++n;
                    }
                }
                if (n == 0) {
                    if (nowUs - m_QCheckUntilUs >= kQualityCheckGraceUs) {
                        m_QCheckUntilUs = 0;  // host 一直沒有給 QP：核對不了，照現狀
                    }
                }
                else {
                    const int after = sum / n;
                    const uint64_t took = since / 1000000ull;
                    m_QCheckUntilUs = 0;
                    int back = -1;
                    for (int i = 0; i < m_Idx; ++i) {
                        if (m_Chain[static_cast<size_t>(i)].row == m_QCheckOriginRow) {
                            back = i;
                        }
                    }
                    if (after > m_QCheckBeforeX10 - kQualityGainX10 && back >= 0) {
                        const Mode dst = m_Chain[static_cast<size_t>(back)];
                        m_QualityOff = true;
                        ++m_QualityReverts;
                        say("%s -> %s (%s): encoder QP %.1f before the step, %.1f after %llu s (needs to be at least %.1f better); %s; "
                            "picture quality no longer moves the mode down in this session",
                            name(cur).s, name(dst).s, causeName(Cause::QualityBack), m_QCheckBeforeX10 / 10.0, after / 10.0,
                            static_cast<unsigned long long>(took), kQualityGainX10 / 10.0,
                            cheap(cur, dst) ? "no panel change" : "panel changes");
                        m_ProbeUntilUs = 0;
                        m_ProbeOriginRow = -1;
                        m_Idx = back;
                        begin(dst, Cause::QualityBack, false, nowUs);
                        return;
                    }
                    say("the step down for picture quality helped: encoder QP %.1f -> %.1f after %llu s at %s", m_QCheckBeforeX10 / 10.0,
                        after / 10.0, static_cast<unsigned long long>(took), name(cur).s);
                }
            }
            // 往下的最短停留：上一次切換換過面板、或下一步要換面板，都是 30 秒；兩邊都不換面板才是 10 秒
            const bool nextCheap = m_Idx + 1 < m_N && cheap(cur, m_Chain[static_cast<size_t>(m_Idx + 1)]);
            const uint64_t downDwell = (m_LastCheap && (nextCheap || m_Idx >= m_N - 1)) ? kDownDwellCheapUs : kDownDwellPanelUs;

            // §VR-RATE-GAMEHALF 試升失敗：試升回原模式後的視窗又穩定跑面板的一半（第一個窗就判，不等試升期滿）。
            // 直接回半速＋補幀，等待加倍（上限 4 分鐘——保證升得回全速，也不會每 30 秒試一次一直頓）。
            // lateHost 不算網路問題：stableHalf 本來就要求 shortRep 很低、沒有斷流
            if (probe && m_GameHalfProbe && m_GameHalfActive && m_HistN >= 1 && hist(0).stableHalf) {
                const Mode dst = m_Chain[static_cast<size_t>(m_GameHalfSynthIdx)];
                ++m_Downs;
                ++m_ProbeFails;
                ++m_GameHalfProbeFails;
                m_GameHalfDwellUs = (std::min)(m_GameHalfDwellUs * 2, kGameHalfDwellMaxUs);
                say("%s -> %s (%s, during the trial of the higher mode: straight back): last 5 s new frames %u of %u slots, "
                    "%u of %u gaps exactly 2 slots; the game is still running at half the panel rate; %s not retried for %llu s",
                    name(cur).s, name(dst).s, causeName(Cause::GameHalf), hist(0).newFrames, hist(0).slotCount, hist(0).gapsTwo,
                    hist(0).gaps, name(cur).s, static_cast<unsigned long long>(m_GameHalfDwellUs / 1000000ull));
                m_GameHalfProbe = false;
                m_ProbeUntilUs = 0;
                m_ProbeOriginRow = -1;
                m_Idx = m_GameHalfSynthIdx;
                begin(dst, Cause::GameHalf, true, nowUs);
                return;
            }

            // §VR-RATE-GAMEHALF 降：現在是 1:1、最近 2 個視窗（約 10 秒）都穩定跑面板的一半、表上有同更新率的
            // 半速＋補幀 → 直接到那個模式（跳過中間只換面板的模式：遊戲少掉的張數降面板換不回來）。
            // 60%～95% 的遊戲、讀取畫面落在 stableHalf 外，不會進來；切換中／面板切換中 decide 開頭就 return 了
            if (!probe && !m_GameHalfActive && since >= downDwell && cur.div == 1 && !cur.synth && m_HistN >= 2 &&
                hist(0).stableHalf && hist(1).stableHalf) {
                const int synthIdx = gameHalfSynthIdx();
                if (synthIdx >= 0) {
                    const Mode dst = m_Chain[static_cast<size_t>(synthIdx)];
                    m_GameHalfActive = true;
                    m_GameHalfOriginIdx = m_Idx;
                    m_GameHalfSynthIdx = synthIdx;
                    ++m_Downs;
                    ++m_GameHalfDowns;
                    say("%s -> %s (%s): last 10 s new frames %u+%u of %u+%u slots, %u+%u of %u+%u gaps exactly 2 slots, no long "
                        "gaps, no network/headset trouble; the stream was already only sending half the frames it could, so this "
                        "costs the host nothing; no panel change",
                        name(cur).s, name(dst).s, causeName(Cause::GameHalf), hist(0).newFrames, hist(1).newFrames,
                        hist(0).slotCount, hist(1).slotCount, hist(0).gapsTwo, hist(1).gapsTwo, hist(0).gaps, hist(1).gaps);
                    m_Idx = synthIdx;
                    begin(dst, Cause::GameHalf, true, nowUs);
                    return;
                }
            }

            // 1. 往下
            Cause c = Cause::None;
            Quality q;
            if (probe && probeFastFail(cur)) {
                c = cur.synth ? Cause::Stall : Cause::Repeat;
            }
            else if (since >= downDwell || probe) {
                c = holdVerdict(cur);
                if (c == Cause::None && !m_QualityOff) {
                    q = qualityVerdict();
                    c = q.qpX10 > 0 ? Cause::Quality : Cause::None;
                }
            }
            const bool bottom = m_Idx >= m_N - 1;
            int to = -1;
            if (c != Cause::None && !bottom) {
                to = downTarget(c, q);
            }
            if (c == Cause::Quality && (bottom ? !q.saturated : to < 0)) {
                c = Cause::None;  // 畫質不夠好、但沒有「體驗不比現在差」的模式可去，也還沒頂到上限：不動
            }
            if (c != Cause::None) {
                const int qpNow = q.qpX10 > 0 ? q.qpX10 : hist(0).qpX10;
                if (bottom) {
                    // 底：不再往下
                    ++m_BottomHolds;
                    if (m_BottomLogUs == 0 || nowUs - m_BottomLogUs >= kBottomLogUs) {
                        m_BottomLogUs = nowUs;
                        say("at the lowest mode %s and it is still not holding (%s; %s, QP %.1f): nothing below, staying (%u times this session)",
                            name(cur).s, causeName(c), signalText(cur).s, qpNow / 10.0, m_BottomHolds);
                    }
                    return;
                }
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
                    // 畫質降下來的（不是試升失敗）：往上時畫質的預估會擋，不另外計時（之前因停頓記下的等待照舊）
                    if (c != Cause::Quality || probeFail) {
                        f.untilUs = nowUs + f.backoffUs;
                    }
                }
                ++m_Downs;
                m_ProbeFails += probeFail ? 1u : 0u;
                m_ProbeUntilUs = 0;
                m_ProbeOriginRow = -1;
                if (probeFail) {
                    m_GameHalfProbe = false;  // §VR-RATE-GAMEHALF：一般試升失敗（網路）結束配對試升，配對本身還在
                }
                say("%s -> %s (%s%s): %s, %s; %s; %s not retried for %llu s", name(cur).s, name(dst).s, causeName(c),
                    probeFail ? ", during the trial of the higher mode: straight back" : "", signalText(cur).s, qpText(qpNow, cur, dst).s,
                    cheap(cur, dst) ? "no panel change" : "panel changes", name(cur).s,
                    static_cast<unsigned long long>(cur.row >= 0 && m_Fail[static_cast<size_t>(cur.row)].untilUs > nowUs
                                                        ? (m_Fail[static_cast<size_t>(cur.row)].untilUs - nowUs) / 1000000ull
                                                        : 0ull));
                m_Idx = to;
                begin(dst, probeFail ? Cause::ProbeFail : c, true, nowUs);
                if (c == Cause::Quality && !probeFail && cur.row >= 0 && q.qpX10 > 0) {
                    // 到位之後核對這一步有沒有用（onActual 設時間、decide 開頭判）
                    m_QCheckArmed = true;
                    m_QCheckOriginRow = cur.row;
                    m_QCheckBeforeX10 = q.qpX10;
                }
                return;
            }
            if (probe) {
                return;  // 試升期間不再往上
            }

            // §VR-RATE-GAMEHALF 升回：直接回配對的原模式（不照表往上一個一個走——中間的模式是只換面板的，
            // 試升它的面板成本白花）。等待用遊戲跑一半那一組（30 秒起、失敗加倍、上限 4 分鐘），之後升得回全速。
            // 畫質預估不擋這一步：擋住的話永遠升不回全速；升上去畫質不夠，原本的畫質規則會再往下
            if (m_GameHalfActive && m_Idx == m_GameHalfSynthIdx && cur.synth) {
                if (since < m_GameHalfDwellUs) {
                    return;
                }
                if (!calm(cur)) {
                    return;
                }
                const Mode origin = m_Chain[static_cast<size_t>(m_GameHalfOriginIdx)];
                if (origin.row >= 0 && nowUs < m_Fail[static_cast<size_t>(origin.row)].untilUs) {
                    return;  // 一般原因（網路）試升失敗的那一組等待還適用，見下面 tail 的 probeFail
                }
                ++m_Ups;
                m_GameHalfProbe = true;
                m_ProbeOriginRow = cur.row;
                say("%s -> %s (%s): last 30 s calm while synthesizing (%s); the stream was at half rate, so the game's true "
                    "rate is checked by this trial; straight back to %s if the first windows are still at half the panel rate",
                    name(cur).s, name(origin).s, causeName(Cause::Up), signalText(cur).s, name(cur).s);
                m_Idx = m_GameHalfOriginIdx;
                begin(origin, Cause::Up, false, nowUs);
                return;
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
            if (!calm(cur)) {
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
                // 上去之後不可以馬上又因畫質掉回來：上面那個模式會在 QP 31 回到這裡的（neutral）留 4 的餘裕；
                // 只有頂到上限才會回來的（回來要賠跟手或流暢）留 3
                if (predictQpX10(worst, cur, up) > (neutral(up, cur, topHz()) ? kQpUpX10 : kQpUpHardX10)) {
                    return;
                }
            }
            ++m_Ups;
            m_ProbeOriginRow = cur.row;
            say("%s -> %s (%s): last 30 s calm (%s), worst %s; %s; back to %s directly if it does not hold", name(cur).s, name(up).s,
                causeName(Cause::Up), signalText(cur).s, qpText(worst, cur, up).s, cheap(cur, up) ? "no panel change" : "panel changes",
                name(cur).s);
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
        // §VR-RATE-GAMEHALF：遊戲跑一半配對（原模式 ↔ 同更新率半速＋補幀）。升回直接回原模式，不經過表中間的模式
        bool m_GameHalfActive = false;
        bool m_GameHalfProbe = false;   // 正在試升回原模式（第一個窗又穩定跑一半就退回）
        int m_GameHalfOriginIdx = -1;
        int m_GameHalfSynthIdx = -1;
        uint64_t m_GameHalfDwellUs = kGameHalfDwellStartUs;
        uint32_t m_GameHalfDowns = 0, m_GameHalfProbeFails = 0;
        uint64_t m_BottomLogUs = 0;
        int m_ProbeOriginRow = -1;
        int m_SkipWindows = 0;           // 面板換過之後還要略過幾個視窗
        // 畫質往下之後的核對
        bool m_QCheckArmed = false;      // 因畫質往下的那一步正在走
        uint64_t m_QCheckUntilUs = 0;    // 到位後這個時刻起核對（0＝沒有）
        int m_QCheckOriginRow = -1;      // 往下前的模式（kModeTable 的列）
        int m_QCheckBeforeX10 = 0;       // 往下前的 QP
        bool m_QualityOff = false;       // 核對不過：這一場不再因畫質往下
        uint32_t m_LastSwitchMs = 0;

        std::array<Fail, kMaxModes> m_Fail {};
        std::array<Win, kHist> m_Hist {};
        int m_HistHead = 0;
        int m_HistN = 0;
        uint32_t m_QpSum = 0, m_QpCount = 0;
        bool m_QpEver = false;

        uint32_t m_Downs = 0, m_Ups = 0, m_ProbeFails = 0, m_BottomHolds = 0, m_PanelSwitches = 0, m_CheapSwitches = 0, m_StepFails = 0;
        uint32_t m_PanelSkips = 0, m_QualityReverts = 0;

        std::array<std::array<char, 448>, kMsgs> m_Msgs {};
        int m_MsgHead = 0, m_MsgN = 0;
    };

}  // namespace xrrate
