// VipleStream 2.0 §VR-RATE-AUTO（2026-11-08）：網路不穩時自動把 VR 串流降成半速（host 每兩張送一張、頭盔每張顯示兩格），
// 穩定後試著升回全速。header-only、不依賴 OpenXR／Vulkan：XrContext（frame thread）與離線測試共用同一份邏輯。
//
// 量的是「預期外的重複格」：顯示格輪到時沒有新影像，而且這張已經顯示滿該佔的格數（全速 1 格、半速 2 格）。
// 一段連續的預期外重複超過 kShortRunSlots 格（約 50 ms）算「斷流」——那是整段網路停住（11-07 每 5 分鐘一次的那種），
// 半速救不了，不拿來判斷要不要降；只記下次數，升回全速前要求一段時間沒有斷流。
//
// 依據（2026-11-08 三場配戴，每 10 秒的重複格數）：00:33 全速 20～60、使用者「很糟」；00:48 全速 4～13、使用者「滑順很多」；
// 11-07 早上全速 0～6。遠端時半速能把補包的等待上限從約 8 ms 放寬到 14 ms，10-10 同路徑交替量：全速每 3 秒一張救不回、
// 半速 200 秒 1 張。
//
// 規則（5 秒一個視窗）：
//   降：全速時，最近 3 個視窗合計 ≥ kDownSum，而且至少 2 個視窗各 ≥ kDownEach；這 3 個視窗都不能是中斷
//       （斷流 ≥ kOutageStalls 次，11-08 使用者：中斷不觸發降速）。
//   升：半速滿 upDwell（起始 60 秒），而且最近 kUpWindows 個視窗每個都 ≤ kUpMax、每 15 秒合計 ≤ kUpSum15、沒有斷流 → 試著升回全速。
//   試升：升回後 kProbeUs 內最新視窗 ≥ kProbeFail、且和前一個合計 ≥ kProbeFailSum → 退回半速，upDwell 加倍（上限 10 分鐘）；撐過就把 upDwell 還原。
//   開場 kStartSettleUs、每次切換後 kSwitchSettleUs 內不判斷（切換那一刻的重複是切換本身造成的）。
//   要求送出後 kReplyTimeoutUs 沒有回覆就重送，連續 kMaxRetries 次沒回覆＝host 不支援，這一場不再自動切。
//
// §VR-RATE-CAUSE（2026-11-09）：預期外的重複格分兩種原因。呼叫端在每一格告訴這裡「有沒有一張已經收齊超過兩格、
// 卻還沒解出的影格」（headsetLate）：有＝頭盔端跟不上（解碼／顯示），沒有＝影格還沒到（網路）。11-09 每眼 2304 兩輪：
// 網路 0 丟失、每 10 秒 1444～1446 張全到，顯示端照樣每 10 秒跳格 29～63 次，舊版把它標成「network unstable」。
//   降速照樣做（流暢第一，半速讓解碼多一倍時間），但原因記成 Headset；頭盔端的上限不會自己變好，所以試升的等待
//   從 kUpDwellHeadsetUs 起算（每 60 秒試一次只會每次都頓一下）。
//   最近 3 個視窗的短段重複裡頭盔端佔 ≥ kHeadsetShare 才算頭盔端。
//
// §VR-RATE-CAUSE-HOST（2026-11-20）：第三種原因——host 那一格沒出畫格（遊戲／合成器掉幀、擷取放棄）。11-20 的實例：
// host 被別的程式佔住，10 秒只出 1054／1440 張、網路零丟包，舊版把每 15 秒 404 格重複全算成網路，20 分鐘內四度降到半速，
// 試升又必然失敗。半速換不回 host 沒出的畫格，所以這一種**不降、不判試升失敗，只記錄**（使用者 11-20 的決定）。
//   判斷（HostCadence，下面）：每張影像的時戳是 host 的 Present 時刻（90 kHz）、幀號連續（半速跳過的不佔號）。
//   「這一張與前一張幀號連號、Present 卻隔了 (div＋0.75) 格以上」＝中間 host 少出了 round(間隔)−div 格；網路造不出這個訊號
//   （掉一張幀號就不連號）。幀號不連號、拿不到幀號的一律不算 host（寧可少算）。host 重編上一張（REPEATED）的那一張
//   時戳不是 Present，另外處理（§RATE-CAUSE-HOST-REPEAT，見 HostCadence）。
//   一段預期外的重複在結束它的那張新影像到的時候結算：先扣掉 host 少出的格數（記進 hostRep），剩下的才照原本的規則
//   分短重複／補包／斷流、分頭盔端／網路。decide() 的式子沒有改——shortRep 本來就只剩網路＋頭盔端。
//
// §VR-RATE-GAMEHALF（2026-12-28）：遊戲自己穩定跑在面板的一半（144 Hz 面板只有 72 fps、持續兩分多鐘）時，少的格全是 host
// 沒出畫格（lateHost），依上面不降速、每張顯示兩次、也沒有補幀。這一種降半速合理：host 本來就只送一半的張數、不用多做事，
// 頭盔把中間那格補出來就是 72 張真的＋72 張補的。條件在 stableHalfWindow()：連續兩個 5 秒窗的新影像都在面板的
// 42%～58%、間隔大多數恰好 2 格（穩定跑一半，不是讀取或忽快忽慢）、沒有長空窗、也沒有網路／頭盔端的短重複或斷流，
// 而且至少一半少掉的格歸因給 host。只在補幀可用、自動模式、模式表有半速＋補幀時成立（呼叫端判斷，見 setGameHalfSynth 與
// ModeLadder 的同一條規則）；60%～95% 的遊戲不動。
#pragma once

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>

namespace xrrate {

    struct Window {
        uint32_t shortRep = 0;  // 預期外、而且屬於短段的重複格數
        uint32_t stalls = 0;    // 斷流（預期外的重複連續超過 kShortRunSlots 格）的次數
        uint32_t slotCount = 0; // 這個視窗顯示了幾格（太少＝沒在串流，不算數）；不叫 slots：Qt 把它定義成巨集
        uint32_t headsetRep = 0; // §VR-RATE-CAUSE：shortRep 裡屬於頭盔端（影格收到了還沒解出）的格數
        uint32_t hostRep = 0;    // §VR-RATE-CAUSE-HOST：host 沒出畫格造成的重複格數（不在 shortRep 裡，不進任何判斷）
        // §VR-MODES（2026-12-05 查核後）：補幀模式用的兩個訊號——使用者真的看得到的停頓。AutoRate 自己的判斷不看這兩個
        uint32_t holds = 0;      // 預期外的重複連續 ≥ kHoldRunSlots 格的段數（扣掉 host 沒出的；斷流、等補包的那幾段也算）
        uint32_t bareRep = 0;    // 正在補幀、這一格卻沒有補出來的影像可顯示（同一張真的影像再顯示一格）的格數
        // 同樣是沒有補幀可顯示的格，但原因是 §VR-SWAP-REUSE 自己決定不補（xrsynth::NoSynth::Reuse）：不在 bareRep 裡、
        // 不進任何判斷，只給 log
        uint32_t bareReuse = 0;
        // §VR-RATE-GAMEHALF：這一窗真的換上的新影像與間隔（遊戲自己跑多快）。間隔以「結算到這一窗的那張」為準：
        // gap＝與上一張新影像差幾格（N . N 是 2、N N 是 1）
        uint32_t newFrames = 0;
        uint32_t gaps = 0;
        uint32_t gapsTwo = 0;    // 間隔恰好 2 格
        uint32_t gapsLong = 0;   // 間隔 > 4 格（長空窗：讀取畫面、停頓）
    };

    // §VR-RATE-CAUSE-HOST：從每一張解出來的影像（依解碼順序，被跳過沒顯示的也要給）算「host 累計少出了幾個顯示格」。
    // 不依賴 OpenXR／FFmpeg；影像 render thread 餵、把累計值跟著影像發布，frame thread 拿「這一張的累計 − 上一張顯示的
    // 累計」當這一段重複裡 host 的份量——中間有影像被跳過也對得上。
    //
    // §RATE-CAUSE-HOST-REPEAT（2026-11-20 第三輪審查 C44／C45／C49）：帶 REPEATED 的那一張（host 重編上一張）的 RTP 時戳
    // **不是** Present 時刻。host 端（Sunshine/src/video.cpp 3019～3077）只有 pop 到新影像時才設 frame_timestamp；逾時重編
    // 與「要了 IDR、不等影像」重編都留空，stream.cpp 6102～6104 就把它填成 ratecontrol_next_frame_start——6294 在每一張
    // 送完時更新成「上一張開始送的時刻＋送完需要的時間」，閒置期間不會往前走。所以 REPEATED 那一張的時戳只比上一張的
    // Present 晚幾 ms，拿它量 Present 間隔永遠量不到缺口（第二輪的門檻讓整段算 host 的分支走不到）。新的判斷：
    //   1. REPEATED 的那一張不當 Present 的基準：下一張真的影像改跟「最後一張不是 REPEATED 的影像」（anchor）比 Present，
    //      期望的間隔是中間的張數 ×div（重編的那幾張也各佔 div 格顯示）。
    //   2. REPEATED、不是關鍵幀、而且到這裡的時間比上一張晚 ≥ kRepeatArrivalMinUs：這是 host 等滿 pop 逾時（VR 是 100 ms，
    //      video.cpp 2561～2563 的 def_fps_target=10）沒有新影像才重編的——host 在上一張之後至少 kHostRepeatWaitUs 沒出畫格。
    //      這一張先記 repeatSlots() 格（逾時長度換算的下限，不是整段），之後那張真的影像再補「Present 缺口 − 已記的」。
    //      關鍵幀＝要了 IDR 的那一種，不記；到得太快（< kRepeatArrivalMinUs）也不記：解碼器沒標關鍵幀的 IDR 重編、
    //      或 host 的 minimum_fps_target 設得比 10 高時，都可能是這種，寧可少算。
    // 寧可少算 host：多算會讓網路真的不穩時該降半速而不降。
    //
    // §RATE-CAUSE-HOST-DRIFT（2026-12-14）：遊戲「慢一點點」（CachyOS 雙卡 139～143 fps 對 144 Hz）時，每一組相鄰影像的
    // Present 間隔只多 0.7～3％ 格，永遠到不了「多 0.75 格」的門檻，可是每 10 秒仍少出 9～50 格——頭盔端看到的是相位慢慢
    // 滑掉、每隔一陣子多重複一格，全部被當成網路。c0 半速那一分鐘：host 每 10 秒送 714～717 張（該 720）、client 收到 712～716，
    // 網路的重複卻每 10 秒 10～19 格，正好是 host 少出的格數（1440－1431＝9 張、半速每張 2 格），lateHost 一格都沒動；
    // 半速升回全速要「每 15 秒 ≤22 格」，光 host 的滑動就吃掉大半，升不回去。
    // 改成整條連號的鏈一起算：從鏈的起點（一張真的 Present）到現在，Present 實際走了幾格 − 該走幾格（張數 × div）＝累計的
    // 滑動；滑動每超過一格（第一格同樣要過 0.75 的容忍值）就記一格 host，已記的不重記。單一相鄰組的行為與舊版相同（鏈只有一組
    // 時算式一樣），Present 的抖動不會累積（用的是絕對時戳，不是間隔相加）。幀號不連號、分頻或顯示週期換了＝鏈重來。
    // 鏈每 kChainRebaseFrames 張換一次起點（保留還沒記的那一截滑動；往負的方向最多帶一格，host 曾經快過的不會無限期抵銷之後的
    // 慢滑）。顯示週期只有整數 µs（144 Hz 約 0.006％）的誤差照樣會累積：最壞每 108 秒多記 1 格，遠低於任何門檻。
    class HostCadence {
    public:
        // Present 間隔要比該有的多出這麼多格才算少出（host 的 Present 時刻有抖動；沿用 xrlatchstats.h 配戴驗過的容忍值）
        static constexpr double kGapTolerance = 0.75;
        static constexpr int64_t kNoFrameNo = INT64_MIN;
        // host 的 VR 逾時重編間隔（video.cpp 2561～2563：captureSource==1 時 def_fps_target=10 → 100 ms）
        static constexpr double kHostRepeatWaitUs = 100000.0;
        // REPEATED 的那一張比上一張晚這麼久才到，才當成逾時重編（逾時 100 ms，留 20 ms 給到達時間的抖動）
        static constexpr uint64_t kRepeatArrivalMinUs = 80000;
        // §RATE-CAUSE-HOST-DRIFT：鏈換起點的張數
        static constexpr uint32_t kChainRebaseFrames = 2048;

        // §RATE-CAUSE-HOST-DRIFT：累計滑動（格）換成「到目前為止 host 少出的格數」。和 missedSlots 同一個式子：
        // 滑動 < 容忍值不算，過了就四捨五入
        static uint32_t slipSlots(double slip)
        {
            if (!(slip >= kGapTolerance)) {
                return 0;
            }
            const double n = std::floor(slip + 0.5);
            return n <= 0.0 ? 0u : static_cast<uint32_t>((std::min)(n, 65535.0));
        }

        // 一張真的影像（不是 REPEATED）與 anchor 之間 host 少出了幾個顯示格。frameNoDelta＝與 anchor 的幀號差
        // （中間都連號；1＝緊接著）；ptsDelta90＝與 anchor 的 Present 差（90 kHz，已經處理過 32 bit 繞回）；
        // periodUs＝顯示週期；div＝串流每張佔幾格。中間那幾張 REPEATED 已經記過的格數由呼叫端扣掉
        static uint32_t missedSlots(int64_t frameNoDelta, int64_t ptsDelta90, double periodUs, int div)
        {
            if (frameNoDelta < 1) {
                return 0;  // 幀號不可用
            }
            const double ptsPerPeriod = 90000.0 * periodUs / 1e6;
            if (!(ptsPerPeriod >= 1.0) || ptsDelta90 <= 0) {
                return 0;
            }
            const double d = (div >= 2 ? 2.0 : 1.0) * static_cast<double>(frameNoDelta);
            const double periods = static_cast<double>(ptsDelta90) / ptsPerPeriod;
            if (periods < d + kGapTolerance) {
                return 0;
            }
            const double missed = std::floor(periods + 0.5) - d;
            return missed <= 0.0 ? 0u : static_cast<uint32_t>((std::min)(missed, 65535.0));
        }

        // 逾時重編的那一張：host 在上一張之後至少 kHostRepeatWaitUs 沒出畫格，換算成「那一段重複裡 host 的份量」的下限
        // （上一張自己佔的 div 格不算）
        static uint32_t repeatSlots(double periodUs, int div)
        {
            if (!(periodUs >= 1.0)) {
                return 0;
            }
            const double n = std::floor(kHostRepeatWaitUs / periodUs + 1e-6) - (div >= 2 ? 2.0 : 1.0);
            return n <= 0.0 ? 0u : static_cast<uint32_t>(n);
        }

        // 32 bit 的 RTP 時戳（約 13 小時繞一圈）相減
        static int64_t ptsDelta(int64_t cur, int64_t prev)
        {
            int64_t d = cur - prev;
            if (d < -(static_cast<int64_t>(1) << 31)) {
                d += static_cast<int64_t>(1) << 32;
            }
            return d;
        }

        // 每一張解出來的影像一次。frameNo＝kNoFrameNo 表示拿不到幀號；repeated＝這一張帶 REPEATED；keyframe＝這一張是
        // 關鍵幀（解碼端拿不到時給 false）；arrivalUs＝這一張到這裡的時刻（單調時鐘，µs；0＝不知道，REPEATED 就不記）。
        // 回傳到這一張為止的累計（32 bit，會繞回，只拿來相減）
        uint32_t onFrame(int64_t frameNo, int64_t pts90, double periodUs, int div, bool repeated, bool keyframe = false,
                         uint64_t arrivalUs = 0)
        {
            bool chained = false;  // 與上一張連號
            if (m_Have && frameNo != kNoFrameNo && m_PrevFrameNo != kNoFrameNo) {
                const int64_t dn = frameNo - m_PrevFrameNo;
                chained = dn == 1;
                if (chained) {
                    ++m_Pairs;
                }
                else {
                    ++m_Breaks;
                }
            }
            const int d = div >= 2 ? 2 : 1;
            // 顯示週期是 runtime 每格回報的整數 µs，可能在 6944／6945 之間跳：差 0.5％ 以內當成同一個，鏈照舊用起鏈時的值
            if (m_AnchorValid && (d != m_ChainDiv || !(std::fabs(periodUs - m_ChainPeriodUs) <= 0.005 * m_ChainPeriodUs))) {
                // §RATE-CAUSE-HOST-DRIFT：分頻或顯示週期換了，舊的「該走幾格」不能用：這一張之後重新起鏈
                m_AnchorValid = false;
                chained = false;
            }
            if (chained && m_AnchorValid) {
                ++m_ChainFrames;
                // §REVIEW-1215 R074：不修——(1) 關鍵幀的 REPEATED 雖然不記 repeatSlots，等關鍵幀的那段時間仍會在下一張
                // 真影像的累計滑動裡算成 host 缺格；(2) dp <= 0 或 ptsPerPeriod < 1 時鏈沒有重置，之後時戳跳回來會一次記入
                // 很多 host 格。兩個都是 host／網路重複格的歸因規則，決定降半速與試升的時機，tests/xr_rate_hz 與頭盔實測
                // 調過；(1) 還要看 host 在等 IDR 時怎麼更新 Present 時戳（對 host 程式碼或實測 log）才知道實際差多少
                if (repeated) {
                    if (!keyframe && arrivalUs != 0 && m_PrevArrivalUs != 0 && arrivalUs >= m_PrevArrivalUs + kRepeatArrivalMinUs) {
                        const uint32_t c = repeatSlots(periodUs, div);
                        m_Cum += c;
                        m_ChainCredit += c;
                    }
                }
                else {
                    // 從鏈的起點算累計滑動（中間 REPEATED 的那幾張也各佔 div 格；它們的時戳不是 Present，不用）
                    const double ptsPerPeriod = 90000.0 * m_ChainPeriodUs / 1e6;
                    const int64_t dp = ptsDelta(pts90, m_AnchorPts);
                    if (ptsPerPeriod >= 1.0 && dp > 0) {
                        const double slip =
                            m_ChainBase + static_cast<double>(dp) / ptsPerPeriod - static_cast<double>(d) * static_cast<double>(m_ChainFrames);
                        const uint32_t owed = slipSlots(slip);
                        if (owed > m_ChainCredit) {
                            m_Cum += owed - m_ChainCredit;
                            m_ChainCredit = owed;
                        }
                        if (m_ChainFrames >= kChainRebaseFrames) {
                            // 換起點：還沒記的那一截滑動帶過去（已記的扣掉；往負的方向最多帶一格，host 曾經快過的不無限期抵銷）
                            m_ChainBase = (std::max)(-1.0, (std::min)(slip - static_cast<double>(m_ChainCredit), kGapTolerance));
                            m_AnchorPts = pts90;
                            m_ChainFrames = 0;
                            m_ChainCredit = 0;
                        }
                    }
                }
            }
            if (!repeated && !(chained && m_AnchorValid)) {
                // 起鏈：這一張真的 Present 當起點
                m_AnchorValid = true;
                m_AnchorPts = pts90;
                m_ChainFrames = 0;
                m_ChainCredit = 0;
                m_ChainBase = 0.0;
                m_ChainDiv = d;
                m_ChainPeriodUs = periodUs;
            }
            else if (repeated && !chained) {
                m_AnchorValid = false;  // 掉了一張之後第一張就是 REPEATED：沒有可以比的 Present，等下一張真的影像
            }
            m_Have = true;
            m_PrevFrameNo = frameNo;
            m_PrevArrivalUs = arrivalUs;
            return m_Cum;
        }

        uint32_t cumulative() const { return m_Cum; }
        uint32_t pairs() const { return m_Pairs; }    // 幀號連號的組數（累計）
        uint32_t breaks() const { return m_Breaks; }  // 幀號不連號的組數（累計；掉幀、被 mailbox 蓋掉、解碼丟幀）

    private:
        bool m_Have = false;
        int64_t m_PrevFrameNo = kNoFrameNo;
        uint64_t m_PrevArrivalUs = 0;
        // §RATE-CAUSE-HOST-DRIFT：anchor＝這條連號的鏈的起點（一張不是 REPEATED 的影像，它的時戳才是 Present）
        bool m_AnchorValid = false;
        int64_t m_AnchorPts = 0;
        uint32_t m_ChainFrames = 0;   // 起點之後連號的張數（含 REPEATED）
        uint32_t m_ChainCredit = 0;   // 這條鏈已經記進 m_Cum 的格數（REPEATED 逾時的下限也算）
        double m_ChainBase = 0.0;     // 換起點時帶過來、還沒記的滑動（格）
        int m_ChainDiv = 1;
        double m_ChainPeriodUs = 0.0;
        uint32_t m_Cum = 0;
        uint32_t m_Pairs = 0, m_Breaks = 0;
    };

    class AutoRate {
    public:
        static constexpr uint64_t kWindowUs = 5000000ull;
        static constexpr uint64_t kStartSettleUs = 15000000ull;
        static constexpr uint64_t kSwitchSettleUs = 4000000ull;
        static constexpr uint32_t kShortRunSlots = 6;
        // §VR-REPAIR-WAN（2026-11-15）：補包（遠端路徑）把缺封包的那一張拖晚一輪到兩輪往返才放行，放行前那一段重複最長約
        // 等待上限 80 ms＋一個幀週期（144 Hz 是 14 格）。那不是線路停住——補回來的畫面是乾淨的、而且正是「缺封包多」的訊號：
        // 算成一段短重複（封頂在 kShortRunSlots 格），不算斷流。否則缺封包越多（越該降半速）的線路越容易被當成「中斷」
        // 而跳過降速判斷，半速時只要有一次就不試升
        static constexpr uint32_t kRepairRunSlots = 14;
        // §RATE-HOST-CREDIT-1214：host 少出、還沒對到重複段的格數最多留這麼多（約 3 秒的慢滑；寧可少算）
        static constexpr uint32_t kHostCreditMax = 4;
        // §VR-MODES：一張影像多停了這麼多格以上算一次「看得到的停頓」（Window::holds；144 Hz 約 28 ms、90 Hz 約 44 ms）。
        // 補幀時晚一格到的影像（多停 1 格，那一格顯示的還是補出來的影像）不算；整張沒到（多停 2 格）也不算
        static constexpr uint32_t kHoldRunSlots = 4;
        static constexpr uint32_t kDownSum = 45;
        static constexpr uint32_t kDownEach = 10;
        static constexpr int kUpWindows = 6;  // 30 秒
        // 11-08 第二版：原本每個視窗 ≤ 4 太嚴（全速時網路順的那段每 5 秒也有 5～8 格），半速卡了 7 分鐘沒試過升。
        // 改成和降速對稱：最近 30 秒每 15 秒都低於降速門檻的一半、每個視窗 ≤ kUpMax、沒有斷流就試；失敗由試升的加倍退避擋住
        static constexpr uint32_t kUpMax = 10;
        static constexpr uint32_t kUpSum15 = kDownSum / 2;
        static constexpr uint64_t kUpDwellStartUs = 60000000ull;
        static constexpr uint64_t kUpDwellMaxUs = 600000000ull;
        static constexpr uint64_t kUpDwellHeadsetUs = 300000000ull;  // §VR-RATE-CAUSE：頭盔端降速後 5 分鐘才試升
        // §VR-RATE-GAMEHALF：遊戲穩定跑一半時降半速的試升等待。半速時看不到遊戲實際多快（現有訊息裡沒有主機回報的遊戲
        // 幀率：S2C_HZ 只有更新率／分頻／QP，STATS 也沒有），只能試升後看第一個視窗：30 秒起、失敗加倍、上限 4 分鐘。
        // 比照一般降速的 60 秒／10 分鐘短，因為這個模式撐不過就只是回到原來的「每張顯示兩次」，更重要的是保證升得回全速
        static constexpr uint64_t kGameHalfDwellStartUs = 30000000ull;
        static constexpr uint64_t kGameHalfDwellMaxUs = 240000000ull;
        static constexpr double kHeadsetShare = 0.7;
        // §VR-RATE-HOST-DOMINANT：最近 3 個視窗 host 沒出的格數 ≥ 短重複的這個倍數就不降（瓶頸在 host）
        static constexpr double kHostDominant = 2.0;
        static constexpr uint64_t kProbeUs = 30000000ull;
        // 試升失敗：最新一個視窗 ≥ kProbeFail 而且和前一個合計 ≥ kProbeFailSum。只看單一視窗時，網路正常（每秒 0.8 次）
        // 偶爾一個 5 秒冒出十幾格就會判失敗（離線模擬重現），白白退回半速再等兩倍時間
        static constexpr uint32_t kProbeFail = 12;
        static constexpr uint32_t kProbeFailSum = 22;
        // §VR-RATE-QUEST（2026-12-12）：上面這些「N 格」的門檻（kDownSum、kDownEach、kUpMax、kUpSum15、kProbeFail）
        // 是在 Steam Frame 144 Hz 的格數上量的。Quest 用 72 Hz 時每秒只有一半的格子；縮放（144 Hz＝1.0、72 Hz＝0.5）
        // 讓門檻維持跟 Frame 一樣的「重複格佔全部格數的比例」。注意：縮小門檻＝72 Hz 更容易降速、更難升回，
        // 並不會減少誤判降速；2026-12-13 Quest 72／90／120 Hz 各一場都是 rep=0、downs=0，門檻沒被碰到，縮放的效果
        // 未經驗證；12-13 決定 Quest 先不呼叫（見 xrcontext.cpp 的 pcvrRateSlot），目前沒有任何呼叫端＝1.0。
        void setSlotThresholdScale(double scale)
        {
            m_Scale = scale > 0.0 ? scale : 1.0;
        }
        double slotThresholdScale() const { return m_Scale; }
        // 11-08 使用者：網路中斷不要觸發降速（半速救不了）。一個視窗裡斷流 ≥ kOutageStalls 次＝這段是中斷，
        // 降速與試升失敗都不拿它判斷；最近 3 個視窗有中斷就先等（中斷過後 15 秒再看）。只有零星 1～2 次斷流的
        // 視窗照算——一直很差的網路（11-08 00:33）也常有零星長空檔，那正是半速有用的情況
        static constexpr uint32_t kOutageStalls = 3;
        // §RATE-UP-STALL-1214：試升前的 30 秒裡，每 15 秒最多容許這麼多次零星斷流（原本 0 次）。斷流不進降速判斷、半速也救不了
        // （整段線路停住，不管幾 fps 都一樣停），升速卻要求 30 秒一次都沒有——Wi-Fi 每 20～40 秒停一下的線路（12-14 CachyOS
        // c0／c1 半速時 repRun 8～51 格，大約每 20～40 秒一次）永遠升不回去。試升失敗本來就不看中斷視窗，放寬它不會讓試升更容易失敗
        static constexpr uint32_t kUpStallsPer15 = 1;
        static constexpr uint64_t kReplyTimeoutUs = 3000000ull;
        static constexpr int kMaxRetries = 3;
        static constexpr int kHist = 8;

        // GameHalf／GameHalfProbeFail 只在這個類別裡分（送給 host 時仍是 VIPLE_VR_RATE_REASON_AUTO_DOWN，見 xrcontext.cpp）
        enum class Reason : uint8_t { None = 0, Down = 1, Up = 2, ProbeFail = 3, HeadsetDown = 4, GameHalf = 5, GameHalfProbeFail = 6 };

        // §RATE-UP-WHY-1214：半速時這一刻為什麼還沒試升（log 用；decide() 也用它判斷）。之前 log 只看得到 short15s，
        // 看不出是哪一條擋住
        enum class UpBlock : uint8_t {
            None = 0,    // 條件都過了（或已經送出升速）
            NotHalf,     // 不是半速
            External,    // 模式表接手（§VR-MODES）
            Busy,        // 正在等 host 回覆、或已經有待送的決定
            Dwell,       // 還沒等滿 upDwell
            History,     // 切換後的視窗還不夠 kUpWindows 個
            WindowMax,   // 某個視窗短重複 > kUpMax
            Stalls,      // 斷流太多（某 15 秒 > kUpStallsPer15 次，或有中斷視窗）
            Sum15,       // 某 15 秒短重複合計 > kUpSum15
        };
        static const char* upBlockName(UpBlock b)
        {
            switch (b) {
            case UpBlock::None: return "none";
            case UpBlock::NotHalf: return "-";
            case UpBlock::External: return "modes";
            case UpBlock::Busy: return "busy";
            case UpBlock::Dwell: return "dwell";
            case UpBlock::History: return "history";
            case UpBlock::WindowMax: return "window";
            case UpBlock::Stalls: return "stalls";
            case UpBlock::Sum15: return "sum15";
            }
            return "?";
        }

        struct Request {
            int div = 0;  // 0＝不用送
            Reason reason = Reason::None;
            bool retry = false;
        };

        void reset(uint64_t nowUs)
        {
            const double scale = m_Scale;
            *this = AutoRate();
            m_Scale = scale;
            m_StartUs = nowUs;
            m_SettleUntilUs = nowUs + kStartSettleUs;
        }

        // 每個顯示格呼叫一次。newFrame＝這一格顯示的是新影像；headsetLate＝這一格有一張影格已經收齊超過兩格還沒解出
        //（§VR-RATE-CAUSE，只在預期外的重複格有意義）；repairReleased＝這一張新影像是被補包拖晚、剛放行的
        //（§VR-REPAIR-WAN，只在 newFrame 時有意義）；hostSlots＝這一張新影像與上一張顯示的影像之間 host 少出了幾格
        //（§VR-RATE-CAUSE-HOST，HostCadence 的累計值相減；只在 newFrame 時有意義）；bare＝正在補幀、這一格不是新影像、
        // 也沒有補出來的影像可顯示（§VR-MODES；只在 !newFrame 時有意義）；bareReuse＝同樣是沒有補幀可顯示的格，但是
        // §VR-SWAP-REUSE 自己決定不補的（呼叫端這時 bare 給 false：兩個不會同時成立；只計數、不進判斷）
        void onSlot(bool newFrame, uint64_t nowUs, bool headsetLate = false, bool repairReleased = false, uint32_t hostSlots = 0,
                    bool bare = false, bool bareReuse = false)
        {
            if (m_StartUs == 0) {
                reset(nowUs);
            }
            if (newFrame) {
                // §VR-RATE-GAMEHALF：這張與上一張新影像的間隔（m_SinceNew 是中間經過的非新影像格數，＋1 才是格差）
                if (m_HavePrevNew) {
                    const uint32_t gap = m_SinceNew + 1;
                    ++m_Cur.gaps;
                    if (gap == 2) {
                        ++m_Cur.gapsTwo;
                    }
                    if (gap > 4) {
                        ++m_Cur.gapsLong;
                    }
                }
                m_HavePrevNew = true;
                ++m_Cur.newFrames;
                closeRun(repairReleased, hostSlots);
                m_SinceNew = 0;
            }
            else {
                ++m_SinceNew;
                if (m_SinceNew >= static_cast<uint32_t>(m_Div)) {
                    // 已經顯示滿該佔的格數，這一格是預期外的重複。原因（host 沒出／頭盔端／網路）等這一段結束才分得出來，
                    // 整場累計也在結算時才加（closeRun／rollWindow）
                    ++m_RunUnexpected;
                    if (headsetLate) {
                        ++m_RunHeadset;
                    }
                }
                if (bare && m_RunUnexpected <= kShortRunSlots) {
                    // 長的停頓（斷流）裡只算前幾格：那一段已經記成一次 holds／stalls，不讓它把 bareRep 灌滿
                    ++m_Cur.bareRep;
                }
                else if (bareReuse && m_RunUnexpected <= kShortRunSlots) {
                    ++m_Cur.bareReuse;
                }
            }
            ++m_Cur.slotCount;
            if (m_WinStartUs == 0) {
                m_WinStartUs = nowUs;
            }
            if (nowUs - m_WinStartUs >= kWindowUs) {
                rollWindow(nowUs);
            }
        }

        // 每格（或每秒）呼叫：要不要送要求
        Request poll(uint64_t nowUs)
        {
            Request r;
            if (m_Disabled) {
                return r;
            }
            if (m_PendingDiv != 0) {
                if (nowUs - m_SentUs >= kReplyTimeoutUs) {
                    if (++m_Retries > kMaxRetries) {
                        m_Disabled = true;  // host 沒回：舊版，不支援
                        m_PendingDiv = 0;
                        return r;
                    }
                    m_SentUs = nowUs;
                    r.div = m_PendingDiv;
                    r.reason = m_PendingReason;
                    r.retry = true;
                }
                return r;
            }
            if (m_Decision.div != 0) {
                r = m_Decision;
                m_Decision = Request();
                m_PendingDiv = r.div;
                m_PendingReason = r.reason;
                if (r.div == 2) {
                    m_PendingCause = r.reason;
                }
                m_SentUs = nowUs;
                m_Retries = 0;
                ++m_Seq;
            }
            return r;
        }

        // host 回覆（S2C_RATE）。accepted＝false 時維持原本的分頻；seq＝0 且沒有在等回覆時代表 host 主動重設回全速
        void onApplied(int div, bool accepted, uint64_t nowUs, uint16_t seq = 0)
        {
            const int pendingBefore = m_PendingDiv;
            m_PendingDiv = 0;
            // §VR-RATE-LATE（2026-12-28）：host 要等遊戲交出下一張影像才套用並回覆；遊戲在讀取畫面卡住十幾秒時，等不到回覆而
            // 停用之後回覆才到。有回覆就是支援，恢復自動切換——不恢復的話 host 已經是半速，這一場再也升不回全速
            m_Disabled = false;
            m_Retries = 0;
            if (!accepted) {
                // 被拒（例如串流率太低）：這一場不再要求降速
                if (div == 1) {
                    m_DownRefused = true;
                }
                m_PendingCause = Reason::None;
                return;
            }
            const int normDiv = div >= 2 ? 2 : 1;
            // 情況 A：主機在重啟／等待畫面期間忽略了 auto-down，回覆 accepted=1 且維持 div=1。
            // 不鎖死 m_DownRefused、不停用整場；清掉舊視窗與重設穩定期，避免立刻拿同一批舊視窗重送
            if (pendingBefore == 2 && normDiv == 1 && m_Div == 1) {
                m_PendingCause = Reason::None;
                m_Decision = Request();
                m_RunUnexpected = 0;
                m_RunHeadset = 0;
                m_HostCredit = 0;
                m_HavePrevNew = false;  // §VR-RATE-GAMEHALF：視窗從頭量，間隔也從頭量
                m_GameHalfProbe = false;
                m_SettleUntilUs = (std::max)(m_SettleUntilUs, nowUs + kSwitchSettleUs);
                m_HistN = 0;
                m_Cur = Window();
                m_WinStartUs = nowUs;
                return;
            }
            // 情況 B：主機在相容性退回重啟完成後主動重設回全速（seq=0、client 沒在等回覆）。
            // 不進 30 秒試升期，也不算一次正常升回／失敗退避，讓單顯卡從乾淨狀態重新評估
            if (pendingBefore == 0 && normDiv == 1 && seq == 0 && m_Div == 2) {
                m_Div = 1;
                m_SinceNew = 0;
                m_RunUnexpected = 0;
                m_RunHeadset = 0;
                m_HostCredit = 0;
                m_HavePrevNew = false;  // §VR-RATE-GAMEHALF
                m_GameHalfHalf = false;
                m_GameHalfProbe = false;
                m_GameHalfDwellUs = kGameHalfDwellStartUs;
                m_SwitchUs = nowUs;
                m_SettleUntilUs = (std::max)(m_SettleUntilUs, nowUs + kSwitchSettleUs);
                m_HistN = 0;
                m_Cur = Window();
                m_WinStartUs = nowUs;
                m_ProbeUntilUs = 0;
                m_UpDwellUs = kUpDwellStartUs;
                m_Decision = Request();
                m_PendingCause = Reason::None;
                m_DownRefused = false;
                return;
            }
            setDiv(normDiv, nowUs);
            // §REVIEW-1119：原因只給這一次 setDiv 用。留著的話，下一次不是試升失敗的降速也會把退避再加倍。
            m_PendingCause = Reason::None;
        }

        // §VR-RATE-HZ（2026-12-05）：「該降半速」的決定改由別的方式處理（降面板更新率，xrratehz.h 的 HzLadder）時，
        // 呼叫端在 poll() 之前取走它，那一筆就不送。回傳取走的原因（None＝沒有待送的降半速）；升回全速的決定不受影響
        Reason takeDownDecision()
        {
            if (m_PendingDiv != 0 || m_Decision.div != 2) {
                return Reason::None;
            }
            const Reason r = m_Decision.reason;
            m_Decision = Request();
            return r;
        }

        // §VR-RATE-HZ-SETTING（2026-12-05）：HzLadder 進「底」的最後一步——面板與 host 已經回到開場的更新率，現在直接降半速
        // （不等重複格的視窗：降的理由是在最低一階量到的）。flap＝從底出來沒多久又回來：當成試升失敗，試升的等待加倍。
        // 回傳有沒有排進去（停用、正在等回覆、已經半速、host 拒絕過都不排）
        bool forceDown(bool flap)
        {
            if (m_Disabled || m_PendingDiv != 0 || m_Div != 1 || m_DownRefused) {
                return false;
            }
            m_Decision.div = 2;
            m_Decision.reason = flap ? Reason::ProbeFail : Reason::Down;
            m_Decision.retry = false;
            return true;
        }

        // §VR-MODES（2026-12-05）：升降改由模式表（xrmodes.h 的 ModeLadder）決定時設成 true——這裡照樣數重複格、
        // 結算視窗、收送要求，但自己不再做任何升降的決定（decide() 不跑）；視窗由 takeWindow() 交出去，
        // 分頻由 forceDown()／forceUp() 指定
        void setExternal(bool external)
        {
            m_External = external;
            if (external) {
                m_Decision = Request();
                m_ProbeUntilUs = 0;
            }
        }
        bool external() const { return m_External; }

        // §VR-RATE-GAMEHALF：補幀在半速時可不可用、且這一場是自動模式（呼叫端在 pcvrRateSlot 每格判斷：
        // 補幀備妥、雙卡整場補不了時不成立、面板沒有切換中）。模式表接手的場次不看這個——那裡由 Caps.synth 與模式表
        // 有沒有半速＋補幀那一列決定。使用者關掉自動幀率時 pcvrRateSlot 整段不跑，這裡也不會被設成 true
        void setGameHalfSynth(bool on) { m_GameHalfSynth = on; }
        bool gameHalfSynth() const { return m_GameHalfSynth; }

        // §VR-MODES：直接升回全速（模式表的決定）。回傳有沒有排進去
        bool forceUp()
        {
            if (m_Disabled || m_PendingDiv != 0 || m_Div != 2) {
                return false;
            }
            m_Decision.div = 1;
            m_Decision.reason = Reason::Up;
            m_Decision.retry = false;
            return true;
        }

        // §VR-MODES：上次呼叫之後有沒有結算出一個有效的視窗（切換後穩定期內開始的不算）；有就複製出來，只回一次
        bool takeWindow(Window* out)
        {
            if (!m_NewWindow) {
                return false;
            }
            m_NewWindow = false;
            if (out != nullptr) {
                *out = lastWindow();
            }
            return true;
        }

        // host 拒絕過降半速（這一場不會再要求，到更新率換了為止）
        bool downRefused() const { return m_DownRefused; }

        // §VR-RATE-HZ：串流的更新率換了（分頻沒變）。舊更新率量到的視窗不能拿來判斷新的，切換那幾秒的重複也不算
        //（和 setDiv 清視窗的那一段同一個道理）；升降的次數、試升的等待都不動
        // §REVIEW-1215 R074：不修——這裡（與 setExternal(true)）沒有清 m_NewWindow：rollWindow 剛結算、呼叫端還沒
        // takeWindow 就換更新率時，下一次 takeWindow 會把舊更新率的視窗交給模式表。清掉是改模式表收視窗的時機
        //（12-05 頭盔實測調過兩步切換的順序，見下面 m_Decision 那一段），要有「先結算、再換更新率、才 takeWindow」的
        // 測試案例加上頭盔實跑才敢動
        void noteRateChanged(uint64_t nowUs)
        {
            addTotals(m_RunUnexpected, m_RunHeadset);
            m_RunUnexpected = 0;
            m_RunHeadset = 0;
            m_HostCredit = 0;  // §RATE-HOST-CREDIT-1214
            m_SinceNew = 0;
            m_HavePrevNew = false;  // §VR-RATE-GAMEHALF：更新率換了，間隔從頭量（視窗下面清掉）
            m_SettleUntilUs = (std::max)(m_SettleUntilUs, nowUs + kSwitchSettleUs);
            m_HistN = 0;
            m_Cur = Window();
            m_WinStartUs = nowUs;
            if (!m_External) {
                // 模式表指定的分頻（forceDown／forceUp）不清：更新率剛換完的同一格它就排了下一步（12-05 頭盔實測：
                // 120/60 → 144/144 的第二步被這裡清掉，5 秒後重送才生效）
                m_Decision = Request();
            }
            // host 拒絕半速是因為那個更新率的一半低於它的下限（72 Hz → 36 fps）；更新率換了，之後可以再問
            m_DownRefused = false;
        }

        int div() const { return m_Div; }
        uint16_t seq() const { return m_Seq; }
        bool disabled() const { return m_Disabled; }
        bool pending() const { return m_PendingDiv != 0; }
        bool probing(uint64_t nowUs) const { return m_Div == 1 && m_ProbeUntilUs != 0 && nowUs < m_ProbeUntilUs; }
        uint64_t upDwellUs() const { return m_UpDwellUs; }
        // 送出這個原因的要求、host 也照做之後，要等多久才試升（規則在 setDiv；送出當下 m_UpDwellUs 還是舊值，只給 log 用）
        uint64_t upDwellAfter(Reason reason) const
        {
            if (reason == Reason::HeadsetDown) {
                return (std::max)(m_UpDwellUs, kUpDwellHeadsetUs);
            }
            if (reason == Reason::ProbeFail) {
                return (std::min)(m_UpDwellUs * 2, kUpDwellMaxUs);
            }
            if (reason == Reason::GameHalf) {
                return m_GameHalfDwellUs;
            }
            if (reason == Reason::GameHalfProbeFail) {
                return (std::min)(m_GameHalfDwellUs * 2, kGameHalfDwellMaxUs);
            }
            return m_UpDwellUs;
        }
        // 現在半速時要等多久才試升（遊戲跑一半造成的半速用它自己的等待，其餘照原本的）
        uint64_t effectiveUpDwellUs() const { return m_GameHalfHalf ? m_GameHalfDwellUs : m_UpDwellUs; }
        uint32_t downs() const { return m_Downs; }
        uint32_t ups() const { return m_Ups; }
        uint32_t probeFails() const { return m_ProbeFails; }
        uint32_t outageSkips() const { return m_OutageSkips; }
        uint32_t hostDominantSkips() const { return m_HostDominantSkips; }  // §VR-RATE-HOST-DOMINANT：瓶頸在 host 而沒降的次數  // 因為最近有中斷而沒做降速判斷的次數
        uint32_t repairRuns() const { return m_RepairRuns; }  // §VR-REPAIR-WAN：因為是等補包而沒算成斷流的段數（累計）
        // §VR-RATE-CAUSE：整場累計的預期外重複格，分網路（影格還沒到）與頭盔端（收到了還沒解出）
        uint64_t totalNetSlots() const { return m_TotNetSlots; }
        uint64_t totalHeadsetSlots() const { return m_TotHeadsetSlots; }
        // §VR-RATE-CAUSE-HOST：整場累計、host 沒出畫格造成的重複格（不算進上面兩個，也不進降速與試升的判斷）
        uint64_t totalHostSlots() const { return m_TotHostSlots; }
        // 歷史視窗夠 n 個了沒（換分頻後會清空；不夠時 recentHostSum 等於「沒有資料」，不是「host 恢復了」）
        bool hostHistoryReady(int n = 3) const { return m_HistN >= n; }
        uint32_t recentHostSum(int n) const
        {
            uint32_t sum = 0;
            for (int i = 0; i < (std::min)(n, m_HistN); ++i) {
                sum += hist(i).hostRep;
            }
            return sum;
        }
        uint32_t headsetDowns() const { return m_HeadsetDowns; }
        uint32_t gameHalfDowns() const { return m_GameHalfDowns; }            // §VR-RATE-GAMEHALF
        uint32_t gameHalfProbeFails() const { return m_GameHalfProbeFails; }  // 試升後又穩定跑一半的次數
        uint64_t gameHalfDwellUs() const { return m_GameHalfDwellUs; }
        bool gameHalfHalf() const { return m_GameHalfHalf; }  // 現在的半速是遊戲跑一半造成的
        // §RATE-UP-WHY-1214：最近一次結算視窗時，半速為什麼沒有試升（全速時是 NotHalf）
        UpBlock lastUpBlock() const { return m_LastUpBlock; }

        // §RATE-UP-WHY-1214：照現在的歷史視窗，半速能不能試升（純判斷，不改狀態）
        UpBlock upBlocker(uint64_t nowUs) const
        {
            if (m_Div != 2) {
                return UpBlock::NotHalf;
            }
            if (m_External) {
                return UpBlock::External;
            }
            if (m_PendingDiv != 0 || m_Decision.div != 0) {
                return UpBlock::Busy;
            }
            if (nowUs - m_SwitchUs < effectiveUpDwellUs()) {
                return UpBlock::Dwell;
            }
            if (m_HistN < kUpWindows) {
                return UpBlock::History;
            }
            uint32_t sumA = 0, sumB = 0, stallsA = 0, stallsB = 0;
            for (int i = 0; i < kUpWindows; ++i) {
                if (outage(hist(i))) {
                    return UpBlock::Stalls;
                }
                if (hist(i).shortRep > scaledSlotThreshold(kUpMax)) {
                    return UpBlock::WindowMax;
                }
                (i < kUpWindows / 2 ? sumA : sumB) += hist(i).shortRep;
                (i < kUpWindows / 2 ? stallsA : stallsB) += hist(i).stalls;
            }
            if (stallsA > kUpStallsPer15 || stallsB > kUpStallsPer15) {
                return UpBlock::Stalls;
            }
            if (sumA > scaledSlotThreshold(kUpSum15) || sumB > scaledSlotThreshold(kUpSum15)) {
                return UpBlock::Sum15;
            }
            return UpBlock::None;
        }
        uint32_t recentHeadsetSum(int n) const
        {
            uint32_t sum = 0;
            for (int i = 0; i < (std::min)(n, m_HistN); ++i) {
                sum += hist(i).headsetRep;
            }
            return sum;
        }
        // 最近一個完成的視窗（log 用）
        const Window& lastWindow() const { return m_Hist[(m_HistHead + kHist - 1) % kHist]; }
        uint32_t recentSum(int n) const
        {
            uint32_t sum = 0;
            for (int i = 0; i < (std::min)(n, m_HistN); ++i) {
                sum += hist(i).shortRep;
            }
            return sum;
        }

    private:
        const Window& hist(int back) const { return m_Hist[(m_HistHead + kHist - 1 - back) % kHist]; }
        static bool outage(const Window& w) { return w.stalls >= kOutageStalls; }

        // 整場累計：一段裡不是 host 的那幾格，分頭盔端與網路
        void addTotals(uint32_t slotsNotHost, uint32_t headset)
        {
            headset = (std::min)(headset, slotsNotHost);
            m_TotHeadsetSlots += headset;
            m_TotNetSlots += slotsNotHost - headset;
        }

        void closeRun(bool repairReleased = false, uint32_t hostSlots = 0)
        {
            // §RATE-HOST-CREDIT-1214：host 的格數不一定落在結束重複段的那一張上（慢滑時 HostCadence 在鏈的相位過 0.75 的那張
            // 記格，頭盔要等自己的顯示相位繞回來才多重複一格，兩者幾乎不會是同一張）。沒被這一段用掉的留著當額度
            // （m_HostCredit）：之後的段先用它，視窗結算時再把這個視窗裡同樣多的短重複改記成 host（rollWindow）
            const uint32_t avail = hostSlots + m_HostCredit;
            if (m_RunUnexpected == 0) {
                m_HostCredit = (std::min)(avail, kHostCreditMax);
            }
            if (m_RunUnexpected > 0) {
                // §VR-RATE-CAUSE-HOST：先扣掉 host 少出的格數（以這一段的長度為上限：多出來的仍算網路或頭盔端），
                // 剩下的才照原本的規則分類。host 卡 100 ms（整段都由 Present 的缺口解釋）不會記成斷流、不會擋試升
                const uint32_t host = (std::min)(m_RunUnexpected, avail);
                m_HostCredit = (std::min)(avail - host, kHostCreditMax);
                const uint32_t rest = m_RunUnexpected - host;
                const uint32_t headset = (std::min)(m_RunHeadset, rest);
                m_Cur.hostRep += host;
                m_TotHostSlots += host;
                addTotals(rest, headset);
                if (rest >= kHoldRunSlots) {
                    ++m_Cur.holds;
                }
                if (rest == 0) {
                    // 整段都是 host 沒出畫格
                }
                else if (rest <= kShortRunSlots) {
                    m_Cur.shortRep += rest;
                    m_Cur.headsetRep += headset;
                }
                else if (repairReleased && rest <= kRepairRunSlots) {
                    m_Cur.shortRep += kShortRunSlots;  // 等補包的那一段：一段短重複，不是斷流
                    ++m_RepairRuns;
                }
                else {
                    ++m_Cur.stalls;
                }
            }
            m_RunUnexpected = 0;
            m_RunHeadset = 0;
        }

        void setDiv(int div, uint64_t nowUs)
        {
            div = div >= 2 ? 2 : 1;
            if (div == m_Div) {
                return;
            }
            const int before = m_Div;
            m_Div = div;
            m_SinceNew = 0;
            m_HavePrevNew = false;  // §VR-RATE-GAMEHALF：分頻換了，間隔從頭量
            // §REVIEW-1120 第三輪 C48：進行中的那一段先算進整場累計（分不出是不是 host，照網路／頭盔端），再歸零。
            // 歷史視窗照舊清掉（舊分頻量到的不能拿來判斷新分頻）；「host 沒出畫格」那一行的結束判斷看 hostHistoryReady()
            addTotals(m_RunUnexpected, m_RunHeadset);
            m_RunUnexpected = 0;
            m_RunHeadset = 0;
            m_HostCredit = 0;  // §RATE-HOST-CREDIT-1214
            m_SwitchUs = nowUs;
            m_SettleUntilUs = (std::max)(m_SettleUntilUs, nowUs + kSwitchSettleUs);
            // 舊分頻量到的視窗不能拿來判斷新分頻
            m_HistN = 0;
            m_Cur = Window();
            m_WinStartUs = nowUs;
            if (div == 2 && before == 1) {
                ++m_Downs;
                if (m_PendingCause == Reason::GameHalf) {
                    ++m_GameHalfDowns;
                    m_GameHalfHalf = true;
                }
                if (m_PendingCause == Reason::GameHalfProbeFail) {
                    // §VR-RATE-GAMEHALF：試升後又穩定跑一半——等待加倍（上限 4 分鐘，見檔頭）
                    ++m_ProbeFails;
                    ++m_GameHalfProbeFails;
                    m_GameHalfDwellUs = (std::min)(m_GameHalfDwellUs * 2, kGameHalfDwellMaxUs);
                    m_GameHalfHalf = true;
                }
                // §REVIEW-1119：回覆的往返若跨過試升截止，單看 nowUs 已經不在試升期，退避不會加倍，60 秒後又試一次。
                // 送出當下的原因還在 m_PendingCause。
                else if (m_PendingCause == Reason::ProbeFail || (m_ProbeUntilUs != 0 && nowUs < m_ProbeUntilUs)) {
                    ++m_ProbeFails;
                    m_UpDwellUs = (std::min)(m_UpDwellUs * 2, kUpDwellMaxUs);
                    if (m_GameHalfProbe) {
                        // 試升是因網路（不是遊戲仍跑一半）失敗的：留在半速，升回的等待照原本一般降速的加倍
                        m_GameHalfHalf = true;
                    }
                }
                if (m_PendingCause == Reason::HeadsetDown) {
                    // §VR-RATE-CAUSE：頭盔端跟不上不會自己變好，試升至少等 5 分鐘
                    ++m_HeadsetDowns;
                    m_UpDwellUs = (std::max)(m_UpDwellUs, kUpDwellHeadsetUs);
                }
                m_GameHalfProbe = false;
                m_ProbeUntilUs = 0;
            }
            else if (div == 1 && before == 2) {
                ++m_Ups;
                if (m_GameHalfHalf) {
                    // §VR-RATE-GAMEHALF：這次試升是「遊戲是不是已經跑回全速」的那一種，要用第一個視窗判失敗
                    m_GameHalfHalf = false;
                    m_GameHalfProbe = !m_External;
                }
                m_ProbeUntilUs = m_External ? 0 : nowUs + kProbeUs;
            }
        }

        void rollWindow(uint64_t nowUs)
        {
            // §REVIEW-1119：新影像還沒到就切視窗的話，進行中的重複不會進 closeRun。整段斷流的視窗
            // shortRep 與 stalls 都是 0，半速會把它當成乾淨而升回全速。長過補包上限才在這裡算斷流並歸零；
            // 還可能是補包（7～14 格）的先留著，等 newFrame 的 repairReleased，避免把補包記成斷流。m_SinceNew 不重設。
            // §VR-RATE-CAUSE-HOST：這裡結算的段還沒等到結束它的那張新影像，分不出是不是 host，照舊算網路／頭盔端。
            // 每個視窗最多一段（短的 ≤ 6 格，低於 kDownEach），不會因此誤降；host 長時間停住而跨過視窗邊界的那一段
            // 會記成一次斷流（只影響試升，不觸發降速）。
            if (m_RunUnexpected > kRepairRunSlots) {
                ++m_Cur.stalls;
                ++m_Cur.holds;
                addTotals(m_RunUnexpected, m_RunHeadset);
                m_RunUnexpected = 0;
                m_RunHeadset = 0;
            }
            else if (m_RunUnexpected > 0 && m_RunUnexpected <= kShortRunSlots) {
                if (m_RunUnexpected >= kHoldRunSlots) {
                    ++m_Cur.holds;
                }
                m_Cur.shortRep += m_RunUnexpected;
                m_Cur.headsetRep += m_RunHeadset;
                addTotals(m_RunUnexpected, m_RunHeadset);
                m_RunUnexpected = 0;
                m_RunHeadset = 0;
            }
            // §REVIEW-1119：穩定期 4 秒、視窗 5 秒。用結算當下的 now 比，第一個視窗結算時穩定期已經過了，
            // 切換造成的重複會整段進 decide。改看這個視窗是不是在穩定期內開始的。
            // §RATE-HOST-CREDIT-1214：這個視窗裡先發生的短重複，host 的格數後來才到（見 closeRun）：用額度把同樣多的短重複
            // 改記成 host（頭盔端那幾格不動），剩下的額度帶到下一個視窗（上限 kHostCreditMax，寧可少算）
            // §REVIEW-1215 R074：不修——下面只把 shortRep 搬成 hostRep，closeRun 已經加過的 m_Cur.holds 不會撤回
            //（host 額度晚到、蓋住一段 4 格以上的重複時，holds 多算一次）。要撤回得記住每一段重複的歸因，
            // 是改視窗統計的口徑；holds 直接決定模式表往下走，門檻是頭盔上調的，沒有機器不能動
            if (m_HostCredit > 0 && m_Cur.shortRep > m_Cur.headsetRep) {
                const uint32_t moved = (std::min)(m_HostCredit, m_Cur.shortRep - m_Cur.headsetRep);
                m_Cur.shortRep -= moved;
                m_Cur.hostRep += moved;
                m_HostCredit -= moved;
                m_TotHostSlots += moved;
                const uint64_t fromNet = (std::min)(static_cast<uint64_t>(moved), m_TotNetSlots);
                m_TotNetSlots -= fromNet;
            }
            // §VR-RATE-GAMEHALF：試升後結算的第一個視窗就穩定跑一半＝試升失敗（第一個窗落在切換後的穩定期裡、
            // 平時會被略過，所以要在略過之前判）。lateHost 照 §VR-RATE-CAUSE-HOST 不算網路問題：
            // stableHalfWindow 本來就要求 shortRep（網路＋頭盔端）很低、斷流為零
            if (m_GameHalfProbe && m_Div == 1 && m_PendingDiv == 0 && m_Decision.div == 0 && stableHalfWindow(m_Cur)) {
                m_Decision = Request {2, Reason::GameHalfProbeFail, false};
            }
            const bool settling = m_WinStartUs < m_SettleUntilUs;
            if (!settling && m_Cur.slotCount > 0) {
                m_Hist[m_HistHead] = m_Cur;
                m_HistHead = (m_HistHead + 1) % kHist;
                m_HistN = (std::min)(m_HistN + 1, kHist);
                m_NewWindow = true;
                if (!m_External) {
                    decide(nowUs);
                }
            }
            m_Cur = Window();
            m_WinStartUs = nowUs;
        }

        uint32_t scaledSlotThreshold(uint32_t count) const
        {
            if (m_Scale == 1.0) {
                return count;
            }
            const double v = m_Scale * static_cast<double>(count);
            const uint32_t r = static_cast<uint32_t>(v + 0.5);
            return r < 1u ? 1u : r;
        }

    public:
        // §VR-RATE-QUEST：縮放後的降速門檻（給呼叫端判斷 host 沒出畫格的那一段用）
        uint32_t downSumThreshold() const { return scaledSlotThreshold(kDownSum); }

        // §VR-RATE-GAMEHALF：這一個 5 秒窗是不是「遊戲穩定跑在面板的一半」——全速（div=1）才有意義，呼叫端自己先確認：
        //   新影像佔顯示格的 42%～58%；連續新影像的間隔大多數恰好 2 格（忽快忽慢的平均值也會落在這裡，但間隔不是 2 格）；
        //   沒有 > 4 格的長空窗（讀取畫面）；沒有斷流、網路／頭盔端的短重複很少（≤ kUpMax，和升回全速的門檻同一條）；
        //   少掉的格至少一半歸因給 host（分不出是誰少出來的窗不算）。60%～95% 的遊戲落在第一條之外，不會進來。
        static bool stableHalfWindow(const Window& w)
        {
            if (w.slotCount < 100 || w.newFrames == 0 || w.gapsLong != 0 || w.stalls != 0 || w.shortRep > kUpMax) {
                return false;
            }
            if (w.newFrames * 100u < 42u * w.slotCount || w.newFrames * 100u > 58u * w.slotCount) {
                return false;
            }
            if (w.gaps < 50 || w.gapsTwo * 100u < 60u * w.gaps) {
                return false;
            }
            return w.hostRep * 2u >= w.slotCount - w.newFrames;
        }

    private:
        void decide(uint64_t nowUs)
        {
            if (m_PendingDiv != 0 || m_Decision.div != 0) {
                return;
            }
            if (m_Div == 1) {
                // 試升期間：一個視窗就判
                if (m_ProbeUntilUs != 0 && m_DownRefused) {
                    // §REVIEW-1111（第二輪）：host 已經拒絕過降速，這一場不會再要求——試升也到此為止。
                    // 原本這裡不看 m_DownRefused：試升期間每個視窗都重送一次降速要求（30 秒內最多 6 次）。
                    m_ProbeUntilUs = 0;
                    m_GameHalfProbe = false;  // §VR-RATE-GAMEHALF：試升到此為止，不留著等下一個窗誤判
                }
                m_LastUpBlock = UpBlock::NotHalf;
                if (m_ProbeUntilUs != 0) {
                    if (nowUs < m_ProbeUntilUs) {
                        const uint32_t prev = m_HistN >= 2 && !outage(hist(1)) ? hist(1).shortRep : 0;
                        const uint32_t prevHost = m_HistN >= 2 && !outage(hist(1)) ? hist(1).hostRep : 0;
                        const uint32_t sum2 = hist(0).shortRep + prev;
                        if (!outage(hist(0)) && hist(0).shortRep >= scaledSlotThreshold(kProbeFail) &&
                            sum2 >= scaledSlotThreshold(kProbeFailSum)) {
                            if (static_cast<double>(hist(0).hostRep + prevHost) >= kHostDominant * static_cast<double>(sum2)) {
                                // §RATE-PROBE-HOST-1214：和降速同一條（§VR-RATE-HOST-DOMINANT）——瓶頸在 host 時退回半速也換不回
                                // host 沒出的畫格（12-14 CachyOS 單卡 d0：半速時 host 反而從 67 掉到 48 fps、送出延遲 12→24 ms）
                                ++m_HostDominantSkips;
                            }
                            else {
                                m_Decision = Request {2, Reason::ProbeFail, false};
                            }
                        }
                        return;
                    }
                    m_ProbeUntilUs = 0;
                    m_UpDwellUs = kUpDwellStartUs;  // 撐過試升：下次從頭等
                    if (m_GameHalfProbe) {
                        // §VR-RATE-GAMEHALF：遊戲跑回全速並撐過試升——下一次遊戲再跑一半，等待重新從 30 秒起算
                        m_GameHalfProbe = false;
                        m_GameHalfDwellUs = kGameHalfDwellStartUs;
                    }
                }
                // §VR-RATE-GAMEHALF：遊戲穩定跑在面板的一半、補幀可用 → 半速＋補幀（見 stableHalfWindow）。
                // 與一般降速互斥（那要 shortRep 合計 ≥ kDownSum，這裡每個窗 ≤ kUpMax），順序不影響結果。
                // 最近 2 個視窗（約 10 秒）都要成立；第 1 個視窗若落在開場穩定期會被略過（rollWindow），不會湊數。
                if (m_GameHalfSynth && !m_DownRefused && m_HistN >= 2 && stableHalfWindow(hist(0)) &&
                    stableHalfWindow(hist(1))) {
                    m_Decision = Request {2, Reason::GameHalf, false};
                    return;
                }
                if (m_DownRefused || m_HistN < 3) {
                    return;
                }
                for (int i = 0; i < 3; ++i) {
                    if (outage(hist(i))) {
                        ++m_OutageSkips;
                        return;
                    }
                }
                uint32_t sum = 0;
                int each = 0;
                for (int i = 0; i < 3; ++i) {
                    sum += hist(i).shortRep;
                    each += hist(i).shortRep >= scaledSlotThreshold(kDownEach) ? 1 : 0;
                }
                if (sum >= scaledSlotThreshold(kDownSum) && each >= 2 && static_cast<double>(recentHostSum(3)) >= kHostDominant * static_cast<double>(sum)) {
                    // §VR-RATE-HOST-DOMINANT（2026-12-07）：host 沒出的格是短重複的好幾倍＝瓶頸在 host（遊戲或伺服器畫不動）。
                    // HostCadence 寧可少算，host 節奏不穩時一部分 host 的缺格會漏進 shortRep，看起來像網路。12-07 一卡一眼
                    // 每眼 2160@144：15 秒 host 565 格、短重複 117 格、網路 0 丟包，舊規則降成半速＝每張顯示兩次，配戴時
                    // 揮拍手感明顯變差；改全速（每秒約 120 張）使用者「物理正常許多」。半速換不回 host 沒出的畫格，不降。
                    ++m_HostDominantSkips;
                    return;
                }
                if (sum >= scaledSlotThreshold(kDownSum) && each >= 2) {
                    // §VR-RATE-CAUSE：頭盔端佔大多數就記成 HeadsetDown（一樣降速，只是原因與試升等待不同）
                    const bool headset = static_cast<double>(recentHeadsetSum(3)) >= kHeadsetShare * static_cast<double>(sum);
                    m_Decision = Request {2, headset ? Reason::HeadsetDown : Reason::Down, false};
                }
                return;
            }
            // 半速：等滿 upDwell、最近 30 秒都乾淨才試著升（條件在 upBlocker；§RATE-UP-STALL-1214 起容許零星斷流）
            m_LastUpBlock = upBlocker(nowUs);
            if (m_LastUpBlock != UpBlock::None) {
                return;
            }
            m_Decision = Request {1, Reason::Up, false};
        }

        int m_Div = 1;
        double m_Scale = 1.0;  // §VR-RATE-QUEST：格數門檻的縮放（Frame 不設定＝1.0）
        uint64_t m_StartUs = 0;
        uint64_t m_SettleUntilUs = 0;
        uint64_t m_SwitchUs = 0;
        uint64_t m_WinStartUs = 0;
        uint32_t m_SinceNew = 0;
        uint32_t m_RunUnexpected = 0;
        uint32_t m_RunHeadset = 0;  // §VR-RATE-CAUSE：這一段連續重複裡屬於頭盔端的格數
        uint32_t m_HostCredit = 0;  // §RATE-HOST-CREDIT-1214：host 少出、還沒對到任何一段重複的格數
        Window m_Cur;
        std::array<Window, kHist> m_Hist {};
        int m_HistHead = 0;
        int m_HistN = 0;

        Request m_Decision;
        int m_PendingDiv = 0;
        Reason m_PendingReason = Reason::None;
        uint64_t m_SentUs = 0;
        int m_Retries = 0;
        uint16_t m_Seq = 0;
        bool m_Disabled = false;
        bool m_DownRefused = false;

        uint64_t m_UpDwellUs = kUpDwellStartUs;
        bool m_External = false;   // §VR-MODES：升降由模式表決定（見 setExternal）
        bool m_NewWindow = false;  // §VR-MODES：有一個還沒被 takeWindow() 取走的新視窗
        uint64_t m_ProbeUntilUs = 0;
        uint32_t m_Downs = 0, m_Ups = 0, m_ProbeFails = 0;
        uint32_t m_OutageSkips = 0;
        uint32_t m_HostDominantSkips = 0;
        uint32_t m_RepairRuns = 0;
        Reason m_PendingCause = Reason::None;  // 最近一次送出的降速要求的原因
        uint64_t m_TotNetSlots = 0, m_TotHeadsetSlots = 0;
        uint64_t m_TotHostSlots = 0;  // §VR-RATE-CAUSE-HOST
        uint32_t m_HeadsetDowns = 0;
        UpBlock m_LastUpBlock = UpBlock::NotHalf;  // §RATE-UP-WHY-1214
        // §VR-RATE-GAMEHALF
        bool m_GameHalfSynth = false;
        bool m_GameHalfHalf = false;    // 現在的半速是遊戲跑一半造成的（試升等待用 gameHalf 的那一組）
        bool m_GameHalfProbe = false;   // 正在試升回全速（遊戲跑一半那一組試升）
        bool m_HavePrevNew = false;     // 已經有過一張新影像，可以量與下一張的間隔
        uint64_t m_GameHalfDwellUs = kGameHalfDwellStartUs;
        uint32_t m_GameHalfDowns = 0, m_GameHalfProbeFails = 0;
    };

    // §VR-SYNTH-AUTO（2026-12-05）：自動半速的那一段要不要補出中間那一格（§VR-SYNTH）。補幀原本開場就定死、只看
    // 「一開場就選半速並補幀」；設定是「自動」的場次降到半速時每張影像重複顯示兩格，看起來像 60／72 Hz（12-05 使用者：
    // 不跟手；12-04 手動選「半速並補幀」同一條線路明顯較好）。這裡把它拆成兩件事：
    //   備妥（armed）＝這一場「可以」補幀：設定是自動（全速、網路不穩時降半速）。整場不變，/launch 時就要決定
    //                 （向 host 要協力向量、留好接收的管道），但全速時什麼都不多做。
    //   正在用（on） ＝現在真的在補：host 已經套用半速（S2C_RATE 的 div＝2）連續 kOnHoldUs 之後才開；升回全速的那一刻
    //                 就關（全速時每張只顯示一格，補出來的那一格不會被顯示；而且補幀和多緩衝一格、relatch、等這一格的
    //                 影像都互斥，試升的 30 秒內要把那幾樣還給全速，不然試升比平常容易失敗）。
    // 遲滯：AutoRate 本身的升降已經有（降要 15 秒的證據、升要等 60 秒起跳、切換後 4 秒不判斷）；這裡再加兩條只管補幀的——
    //   開：半速要連續維持 kOnHoldUs（host 換分頻的那幾張還在路上；也擋掉 host 套用後馬上又被改回去的情況）；
    //   再開：上次關掉之後至少隔 kReOnMinUs（每切一次影像 swapchain 要重建，別讓它連著重建）。
    // header-only、不依賴 OpenXR：XrContext 的 frame thread 每個顯示格餵一次，離線測試共用同一份。
    class SynthGate {
    public:
        static constexpr uint64_t kOnHoldUs = 1000000ull;
        static constexpr uint64_t kReOnMinUs = 5000000ull;

        // 這一場備不備妥：設定是自動（rateAutoPref）而且不是開場就選半速（halfPref；那是手動，補不補照 synthPref）
        static constexpr bool armed(bool rateAutoPref, bool halfPref) { return rateAutoPref && !halfPref; }

        // 開場就選「半速並補幀」的場次補不補：半速要真的成立（顯示更新率的一半不低於協定下限 hzMin）。90 Hz 的頭盔
        // 一半是 45 Hz、低於下限，串流照全速跑、每張只顯示一格——補出來的那一格永遠不會被顯示，不要白做
        static constexpr bool manualOn(bool halfPref, bool synthPref, int displayHz, int hzMin)
        {
            return halfPref && synthPref && displayHz > 0 && displayHz / 2 >= hzMin;
        }

        // §VR-MV-HALF：備妥的場次要不要在 /launch 帶 vrMvHalf=1（要 host 的協力向量，但只在它把串流降成半速的那一段；
        // 全速時 host 不估、不送）。補幀方式（synthMode）是 auto（0）才帶：local（2）不用 host 的向量；server（1）、
        // game（3）的自動場次本來就不備妥（host 不同意時半速那一段一張都補不出來）。模擬頭盔沒有自動半速，不帶
        static constexpr bool asksHostHalfVectors(bool armedNow, int synthMode, bool emulate)
        {
            return armedNow && synthMode == 0 && !emulate;
        }

        // host 的回覆算不算同意：有要（asked）、回了 vrSrvFruc=1（會送向量）而且回了 vrMvHalf=1（確認只在半速時送）。
        // 舊 host 不認得 vrMvHalf、也沒收到 vrSrvFruc=1 → 兩個都不回 → false：半速的那一段用頭盔自己估的位移，
        // 也不向 host 開向量的管道
        static constexpr bool hostHalfVectorsAgreed(bool asked, bool replySrvFruc, bool replyMvHalf)
        {
            return asked && replySrvFruc && replyMvHalf;
        }

        // 每個顯示格（或更疏）呼叫一次。allowed＝現在可以補（備妥、不是一幀兩張影像的場次、影像路徑還在）；
        // div＝host 已套用的分頻。回傳 true＝on() 變了
        bool update(bool allowed, int div, uint64_t nowUs)
        {
            if (!allowed || div < 2) {
                m_HalfSinceUs = 0;
                m_HaveHalfSince = false;
                if (m_On) {
                    m_On = false;
                    m_OffUs = nowUs;
                    m_HaveOff = true;
                    ++m_Offs;
                    return true;
                }
                return false;
            }
            if (m_On) {
                return false;
            }
            // 時刻比記下的還早（時鐘來源換了；正常不會發生）：從這一格重新起算。無號相減會變成很大的數，
            // 不擋的話半速的第一格就開、5 秒的間隔也失效
            if (!m_HaveHalfSince || nowUs < m_HalfSinceUs) {
                m_HaveHalfSince = true;
                m_HalfSinceUs = nowUs;
            }
            if (m_HaveOff && nowUs < m_OffUs) {
                m_OffUs = nowUs;
            }
            if (nowUs - m_HalfSinceUs < kOnHoldUs) {
                return false;
            }
            if (m_HaveOff && nowUs - m_OffUs < kReOnMinUs) {
                return false;
            }
            m_On = true;
            ++m_Ons;
            return true;
        }

        bool on() const { return m_On; }
        uint32_t ons() const { return m_Ons; }
        uint32_t offs() const { return m_Offs; }

    private:
        bool m_On = false;
        bool m_HaveHalfSince = false;
        bool m_HaveOff = false;
        uint64_t m_HalfSinceUs = 0;
        uint64_t m_OffUs = 0;
        uint32_t m_Ons = 0, m_Offs = 0;
    };

    // §VR-SYNTH-LOADGUARD（2026-12-20）：補幀的運算頭盔負擔不起時暫時關掉補幀（半速照舊），過一陣子再試。
    // 只看量到的時間，不看顯示卡型號。給沒有更新率階梯（ModeLadder）接手的場次用——有階梯的場次由模式表自己往下走。
    //
    // 兩種證據（每 5 秒一個視窗，xrsynth::SlotWindow 與 xrsynth::TimeHist 給）：
    //   Late：該補的格裡有一成以上（至少 10 格）沒趕上，而且補幀那一批的中位數在半個顯示週期以上。
    //   Slow：補幀那一批的 p95 超過一個顯示週期（樣本至少 50 筆），而且真的有 3% 以上（至少 5 格）沒趕上。
    //         只超過時間、格子都有補成的不算：2026-12-20 真頭盔雙顯卡每眼 2160、144 Hz，p95 6.95 ms（週期 6.94 ms）時
    //         353 格補成 352 格，原本光看時間就關掉。
    // 沒趕上＝「還沒做完」；「下一張已經在等」只有在補幀那一批超過一個顯示週期時才算（真的那張＋補幀才會佔掉整個串流
    // 週期），否則是網路把兩張影像擠在一起，關補幀沒有用。
    // 關：最近 3 個視窗有 2 個 Late，或任一個 Slow。重試：60 秒後；重試又撐不過 60 秒就加倍，上限 600 秒。
    // frame thread 用；header-only、不依賴 OpenXR。
    class SynthLoadGuard {
    public:
        static constexpr uint64_t kRetryMinUs = 60000000ull;
        static constexpr uint64_t kRetryMaxUs = 600000000ull;
        static constexpr uint64_t kSurviveUs = 60000000ull;  // 開著撐過這麼久，下一次重試從 kRetryMinUs 起算
        static constexpr uint64_t kWindowUs = 5000000ull;
        static constexpr uint32_t kLateMin = 10;
        static constexpr uint32_t kSlowMinSamples = 50;
        static constexpr uint32_t kSlowLateMin = 5;

        struct Window {
            uint32_t due = 0;      // 應補的格數
            uint32_t pending = 0;  // 其中還沒做完的
            uint32_t skipped = 0;  // 其中下一張已經在等、決定不補的
            uint32_t samples = 0;  // 補幀那一批做了幾次
            uint32_t typUs = 0, p95Us = 0;
            uint32_t periodUs = 0;  // 顯示週期（場次中途可能換）
            constexpr bool over() const { return samples >= kSlowMinSamples && p95Us > periodUs; }
            constexpr uint32_t late() const { return pending + (over() ? skipped : 0u); }  // 算在補幀負擔上的
        };
        enum class Verdict : uint8_t { Ok, Late, Slow };

        static constexpr Verdict judge(const Window& w)
        {
            return w.periodUs == 0                                                                     ? Verdict::Ok
                   : (w.over() && w.late() >= kSlowLateMin && w.late() * 100ull >= w.due * 3ull)        ? Verdict::Slow
                   : (w.late() >= kLateMin && w.late() * 10ull >= w.due && w.typUs * 2ull >= w.periodUs) ? Verdict::Late
                                                                                                         : Verdict::Ok;
        }
        static const char* text(Verdict v) { return v == Verdict::Slow ? "slow" : v == Verdict::Late ? "late" : "ok"; }

        // 補幀開著時每結算一個視窗呼叫一次。回傳 true＝從這一刻起關掉（off() 變成 true）
        bool onWindow(const Window& w, uint64_t nowUs)
        {
            m_Verdict = judge(w);
            if (m_Off) {
                return false;  // 只記錄、沒有真的關的場次：等重試的時刻到了再重新判斷
            }
            m_OnUs += kWindowUs;
            m_LateBits = ((m_LateBits << 1) | (m_Verdict == Verdict::Late ? 1u : 0u)) & 7u;
            const uint32_t lates = (m_LateBits & 1u) + ((m_LateBits >> 1) & 1u) + ((m_LateBits >> 2) & 1u);
            if (m_Verdict != Verdict::Slow && lates < 2) {
                return false;
            }
            m_RetryUs = (m_Trips > 0 && m_OnUs < kSurviveUs) ? (std::min)(m_RetryUs * 2, kRetryMaxUs) : kRetryMinUs;
            m_Off = true;
            m_OffAtUs = nowUs;
            ++m_Trips;
            return true;
        }
        // 每個顯示格呼叫。回傳 true＝可以再試了（off() 變成 false）
        bool poll(uint64_t nowUs)
        {
            if (!m_Off) {
                return false;
            }
            if (nowUs < m_OffAtUs) {
                m_OffAtUs = nowUs;  // 時鐘來源換了：從這一格重新等
            }
            if (nowUs - m_OffAtUs < m_RetryUs) {
                return false;
            }
            m_Off = false;
            m_OnUs = 0;
            m_LateBits = 0;
            return true;
        }
        // 視窗從頭起算（補幀關了再開、換了更新率）：之前的視窗是另一段時間的，不可以和之後的湊成「3 個有 2 個」
        void onRestart() { m_LateBits = 0; }
        bool off() const { return m_Off; }
        uint32_t trips() const { return m_Trips; }
        int retrySec() const { return static_cast<int>(m_RetryUs / 1000000ull); }
        Verdict verdict() const { return m_Verdict; }

    private:
        bool m_Off = false;
        Verdict m_Verdict = Verdict::Ok;
        uint32_t m_LateBits = 0;  // 最近 3 個視窗是不是 Late（bit0＝最新）
        uint32_t m_Trips = 0;
        uint64_t m_OnUs = 0;      // 上次打開之後，實際在補的時間
        uint64_t m_OffAtUs = 0;
        uint64_t m_RetryUs = kRetryMinUs;
    };

}  // namespace xrrate
