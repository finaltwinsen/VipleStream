// VipleStream 2.0 §VR-RATE-HZ（2026-12-05）：設定是「自動」的 VR 場次，網路或畫質撐不住目前的更新率時，把「頭盔面板的
// 更新率」連同 host 的算圖與串流幀率一起降一階（144 → 120 → 90 → 72 Hz），線路變好再升回去。每個顯示格仍然是一張新影像
// （1:1），沒有半速那種「每張顯示兩格」的重複格；同碼率下 90 fps 每張影像的位元是 144 fps 的 1.6 倍。
// 降到最低一階還不夠，才輪到原本的半速（§VR-RATE-AUTO，xrrateauto.h 的 AutoRate；半速的那一段照舊可以補幀）。
// 注意 host 不接受低於 45 fps 的串流：最低一階是 72 Hz 時，再半速是 36 fps，host 會拒絕。所以在 72 Hz 1:1 還有重複格時
// 走「底」：回開場的更新率、串流半速（下面的決策表；12-05 第二輪加的）。最低一階的一半不低於 45（例如 90 Hz）時照舊直接半速。
// 面板或 host 換不了更新率的場次（見下面「停用」）完全是原本的行為：全速 ↔ 半速。
// header-only、不依賴 OpenXR／Qt：XrContext（frame thread）與離線測試共用同一份邏輯。
//
// 使用者 12-05 在外地配戴：「半速畫質好但是有跳動跟破圖，全速流暢但糊」「動態降幀率就是一併降成 steam frame 面板設定的
// 120、90 等」。同一天兩場的 host 紀錄（每眼 1440、HEVC，每 10 秒一筆的碼率目標與編碼器平均 QP）：
//   144 fps、4.8 Mbps（每張 33 kbit）以下：QP 35～37（編碼器的上限，畫面糊）；
//   144 fps、8.0～9.5 Mbps（每張 56～66 kbit）：QP 18～23；
//   72 fps（半速）、9.8～15.4 Mbps（每張 136～214 kbit）：QP 14～29（使用者：畫質好）。
// 所以用 host 回報的平均 QP 當畫質訊號：持續 ≥ kQpDownX10 就降，降到「預估 QP ≤ kQpGoodX10」的最高一階
// （每張的位元 ×2 約等於 QP −6：換到更新率 r 的預估 QP＝QP ＋ 6·log2(r／目前)）；QP 已經頂到上限（≥ kQpSaturatedX10，
// 真正需要的 QP 不知道有多高）就直接到最低一階。升：預估 QP ≤ kQpUpX10 持續 kUpWindows 個視窗、而且這段時間顯示端
// 沒有異常的重複格。兩個門檻差 6（＝碼率兩倍）當遲滯。
//
// 兩個觸發來源：
//   畫質（QP）：上面那一條。
//   重複格（AutoRate 判定該降半速：網路不穩或頭盔跟不上）：還有更低的一階時，由這裡接手改成降更新率
//       （requestRepeatDown；一次降到 ≤ 目前 × kRepeatStepRatio 的最高一階，沒有就到最低一階），AutoRate 那一筆不送。
//       已經在最低一階才照舊降半速。
//
// 切換的順序（面板先、host 後）：
//   1. RequestPanel(目標)：呼叫端向 runtime 要求面板更新率（XR_FB_display_refresh_rate）。runtime 當場拒絕
//      （onPanelRequestResult(false)）、或 kPanelTimeoutUs 內量到的顯示週期沒有變成目標 → 這一場的面板換不了：
//      不再自己發起切換（panelUnavailable），回到原本的半速行為。host 完全沒動過。
//   2. 量到面板已經是目標（onPanel）→ SendHost(目標)：要求 host 把 SteamVR 的顯示頻率與串流幀率換成同一個值。
//      host 拒絕或連續不回 → RequestPanel(原本的值) 把面板換回去，這一場停用。
//   面板不是我們換的（使用者在頭盔的 SteamVR 設定改了這個程式的更新率）時也走第 2 步：量到的面板更新率和 host 的
//   串流幀率不同、而且穩定 kFollowStableUs（任何一次切換之後 kFollowMinGapUs 內不跟：runtime 暫時把這個程式節流、顯示
//   週期短暫變成兩倍時不來回換）→ 要求 host 跟上（reason＝Follow）；host 拒絕就維持現狀（和這個功能加入之前一樣）。
//
// 新舊版互通：開場先送一筆查詢（reason＝Query，hz＝目前值）。舊 host 不認得 → 不回 → 重送 kMaxRetries 次後這一場停用；
// 新 host 但 driver 不支援（或 Linux host）→ 回覆沒有 capable 旗標 → 停用。停用＝完全是原本的 144／半速行為。
//
// 遲滯與最短停留：任何一次切換之後 kDownDwellUs 內不再降、upDwell（起始 kUpDwellStartUs）內不升；升上去之後
// kProbeUs 內又降＝試升失敗，upDwell 加倍（上限 kUpDwellMaxUs），撐過就還原。開場 kStartSettleUs 內不判斷。
//
// §VR-RATE-HZ-SETTING（2026-12-05 第二輪）：面板的兩條途徑。
//   Runtime ＝XR_FB_display_refresh_rate（xrRequestDisplayRefreshRateFB）。runtime 列舉到開場值以外的更新率時先走這條。
//   Settings＝SteamVR 的「這個程式偏好的更新率」設定（steam.app.<id> 的 preferredRefreshRate；呼叫端在 xrpanelsetting.h）。
//            Steam Frame 的 runtime 只列舉目前值、要求別的值會被拒絕，但這個設定一改，合成器幾秒內就把面板換過去
//            （12-05 實測約 9 秒內，場次維持 FOCUSED）。只列舉到目前值時直接走這條；Runtime 被拒絕或逾時也改走這條。
//   確認一律看量到的顯示週期。Settings 比較慢：逾時 kPanelSettingsTimeoutUs；每切一次有成本（面板重設的那一下掉約 20 格），
//   所以走這條的場次停留時間拉長（kDownDwellSlowUs／kUpDwellSlowStartUs）。寫進去的是使用者頭盔上會留下來的設定，
//   結束時還原由呼叫端負責（HzLadder 只管場次中的判斷）。
//
// 最低一階之下的底（決策表；流暢與跟手優先，畫質其次）：
//   撐不住的原因      現在的位置            動作
//   畫質（QP 高）     比最低一階高          降到預估 QP 夠低的最高一階（1:1，每格都是新影像）
//   畫質（QP 高）     最低一階 1:1          不動。再往下只剩「開場更新率半速＋補幀」，每張的位元和 72 Hz 1:1 一樣，畫質不會變好
//   重複格            比最低一階高          降一階以上（requestRepeatDown）
//   重複格            最低一階 1:1          回到開場的更新率、串流半速（補幀照 §VR-SYNTH-AUTO）：FloorDown。
//                     （72 Hz 的一半 36 fps     72 Hz 1:1 時晚到的影像只能整格（13.9 ms）重複；144 Hz 半速是同樣的 72 fps、
//                       低於 host 的下限）      網路負載相同，但顯示端每 6.9 ms 就有一次機會換上晚到的那一張，中間那格是補出來的
//                                           （使用者 12-04：這個模式體感不錯）。順序：面板 → host 更新率 → host 分頻 2
//   重複格            最低一階的一半 ≥ 45   照舊由 AutoRate 降半速（例如 runtime 的階梯最低是 90 Hz）
//   線路變好          底（開場更新率半速）   AutoRate 照舊試升回全速；升上去的那一刻用半速時的 QP 預估全速的 QP（＋6），
//                                           不夠好就馬上降到預估夠好的那一階，不等 20 秒的畫質視窗
//   從底出來 kFloorFlapUs 內又進底＝來回：告訴呼叫端（takeWantHalf 回 2），AutoRate 把試升的等待加倍。
//
// §VR-MODES（2026-12-05 第三輪）：「什麼時候換、換到哪裡」改由模式表（xrmodes.h 的 ModeLadder）決定，XrContext 一律用
// manual＝true 設定這個類別，只用它的執行部分：開場的查詢、面板先 host 後的切換（modeSwitch）、失敗時換回、跟上使用者
// 在頭盔上改的更新率。下面「畫質／重複格的決定」「底」那幾段（decide、requestRepeatDown、requestFloor…）在 manual
// 模式不會跑，留著是因為離線測試（tests/xr_rate_hz）還在驗它們；之後確定不回頭就可以刪。
#pragma once

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>

namespace xrrate {

    // §VR-RT-PACE（2026-12-20）：host 說「可以中途換」（capable）這一場能不能信。一幀兩張影像（雙顯卡 VR 加速）的場次要 host 同時說
    // 它走的是自己的 OpenXR runtime（runtimePath）才算：沒有這個旗標的是更早的 host，或開發用的 SteamVR 雙影像（driver 說能換，
    // 但兩張影像那條路徑沒有跟著換）。單顯卡的場次照舊只看 capable
    constexpr bool hostCanSwitch(bool capable, bool runtimePath, bool dual) { return capable && (!dual || runtimePath); }

    class HzLadder {
    public:
        static constexpr int kMaxRungs = 8;
        static constexpr float kMinHz = 71.0f;  // 最低一階（72 Hz，留量測誤差）
        static constexpr float kHzTolerance = 0.03f;  // 量到的更新率與目標差 3% 以內算同一個
        static constexpr uint64_t kWindowUs = 5000000ull;
        static constexpr uint64_t kStartSettleUs = 20000000ull;
        static constexpr uint64_t kSwitchSettleUs = 5000000ull;  // 切換後這段時間的 QP 不算（編碼器還在適應新的每張位元）
        static constexpr uint64_t kDownDwellUs = 20000000ull;
        static constexpr uint64_t kUpDwellStartUs = 45000000ull;
        static constexpr uint64_t kUpDwellMaxUs = 600000000ull;
        static constexpr uint64_t kProbeUs = 60000000ull;
        static constexpr uint64_t kReplyTimeoutUs = 3000000ull;
        static constexpr int kMaxRetries = 3;
        static constexpr uint64_t kPanelTimeoutUs = 4000000ull;
        // §VR-RATE-HZ-SETTING：改 SteamVR 設定的那條途徑，合成器要幾秒才把面板換過去（12-05 Steam Frame 實測 9 秒內）
        static constexpr uint64_t kPanelSettingsTimeoutUs = 20000000ull;
        // 走設定途徑的場次每切一次面板重設一下（約 20 格沒畫面可換）：停留久一點
        static constexpr uint64_t kDownDwellSlowUs = 30000000ull;
        static constexpr uint64_t kUpDwellSlowStartUs = 60000000ull;
        static constexpr int kMinStreamFps = 45;  // host 的串流幀率下限（Sunshine 的 vr::refresh::k_min_stream_fps）
        static constexpr uint64_t kWantHalfUs = 10000000ull;   // 進底：host 換到開場更新率之後，等分頻變 2 最多這麼久
        static constexpr uint64_t kFloorFlapUs = 180000000ull;  // 從底出來這麼久內又進底＝來回
        static constexpr uint64_t kFollowStableUs = 3000000ull;  // 不是我們換的面板更新率要穩定這麼久才要求 host 跟上
        // 任何一次切換之後這段時間內不「跟上」：runtime 暫時把這個程式節流（顯示週期短暫變成兩倍）時不跟著來回換
        static constexpr uint64_t kFollowMinGapUs = 10000000ull;
        static constexpr uint64_t kQueryDelayUs = 2000000ull;
        static constexpr uint64_t kStatusHoldUs = 2000000ull;
        static constexpr int kQpDownX10 = 310;
        static constexpr int kQpGoodX10 = 270;
        static constexpr int kQpUpX10 = 250;
        static constexpr int kQpSaturatedX10 = 355;
        static constexpr int kDownWindows = 4;   // 最近 4 個視窗（20 秒）裡
        static constexpr int kDownBadWindows = 3;  // 至少 3 個 ≥ kQpDownX10
        static constexpr int kUpWindows = 6;     // 30 秒每個視窗都要符合
        static constexpr int kMinQpSamples = 3;  // 一個視窗至少要有幾筆 host 的 QP 才算數（host 每秒一筆）
        static constexpr double kRepeatStepRatio = 0.70;
        static constexpr int kHist = 8;

        // FloorDown＝最低一階還有重複格：回開場的更新率、之後串流半速；Test＝dev 的時間表（--vr-test-panel-hz）
        enum class Reason : uint8_t { Query = 0, QualityDown = 1, Up = 2, Follow = 3, Revert = 4, RepeatDown = 5, FloorDown = 6, Test = 7 };
        enum class State : uint8_t { Idle, PanelPending, HostPending, Reverting };
        enum class PanelPath : uint8_t { Runtime = 0, Settings = 1 };

        struct Action {
            enum class Kind : uint8_t { None, SendHost, RequestPanel };
            Kind kind = Kind::None;
            float hz = 0.0f;
            uint16_t seq = 0;
            Reason reason = Reason::Query;
            bool retry = false;
            PanelPath path = PanelPath::Runtime;  // RequestPanel：走哪一條途徑
        };

        // ---- 純函式（測試直接用）----

        static bool sameHz(float a, float b) { return a > 0.0f && b > 0.0f && std::fabs(a - b) <= kHzTolerance * (std::max)(a, b); }

        // 換到更新率 toHz 之後的預估 QP（×10）：每張的位元和幀率成反比，位元 ×2 ≈ QP −6
        static int predictQpX10(int qpX10, float fromHz, float toHz)
        {
            if (!(fromHz > 0.0f) || !(toHz > 0.0f)) {
                return qpX10;
            }
            return qpX10 + static_cast<int>(std::lround(60.0 * std::log2(static_cast<double>(toHz) / static_cast<double>(fromHz))));
        }

        // 階梯：runtime 列舉到兩個以上的值就用它（只留 [kMinHz, startHz] 之間的）；只列舉到目前值（Steam Frame 的
        // SteamVR 就是這樣）或沒有列舉時，用面板的標準值 144／120／90／72 裡不高於 startHz 的。startHz 一定在裡面。
        // 回傳階數，out 由高到低
        static int buildRungs(const float* enumerated, int n, float startHz, std::array<float, kMaxRungs>& out)
        {
            int count = 0;
            const auto add = [&](float hz) {
                if (!(hz >= kMinHz) || hz > startHz * (1.0f + kHzTolerance) || count >= kMaxRungs) {
                    return;
                }
                for (int i = 0; i < count; ++i) {
                    if (sameHz(out[static_cast<size_t>(i)], hz)) {
                        return;
                    }
                }
                out[static_cast<size_t>(count++)] = hz;
            };
            if (startHz > 0.0f) {
                out[static_cast<size_t>(count++)] = startHz;
            }
            int usable = 0;
            for (int i = 0; enumerated != nullptr && i < n; ++i) {
                usable += (enumerated[i] >= kMinHz && !sameHz(enumerated[i], startHz)) ? 1 : 0;
            }
            if (usable > 0) {
                for (int i = 0; i < n; ++i) {
                    add(enumerated[i]);
                }
            }
            else {
                static constexpr float kStandard[] = {144.0f, 120.0f, 90.0f, 72.0f};
                for (float hz : kStandard) {
                    add(hz);
                }
            }
            std::sort(out.begin(), out.begin() + count, [](float a, float b) { return a > b; });
            return count;
        }

        // ---- 設定 ----

        // 開場（顯示週期穩定之後）呼叫一次。enumerated＝runtime 列舉的更新率（可以是 nullptr）；startHz＝這一場
        // /launch 協商的更新率（host 的 SteamVR 與串流現在跑的值，也是這一場的上限）
        // settingsPath＝呼叫端有「改 SteamVR 設定」那條途徑可用（xrpanelsetting.h）；manual＝dev 的時間表在控制，
        // 自己不發起任何切換（只做 forceSwitch／forceFloor 要的）
        void configure(const float* enumerated, int n, float startHz, uint64_t nowUs, bool settingsPath = false, bool manual = false)
        {
            *this = HzLadder();
            m_Configured = startHz > 0.0f;
            m_SettingsAvail = settingsPath;
            m_Manual = manual;
            for (int i = 0; enumerated != nullptr && i < n; ++i) {
                m_EnumUsable = m_EnumUsable || (enumerated[i] >= kMinHz && !sameHz(enumerated[i], startHz));
            }
            m_UpDwellUs = upDwellStart();
            m_StartUs = nowUs;
            m_SettleUntilUs = nowUs + kStartSettleUs;
            m_N = buildRungs(enumerated, n, startHz, m_Rungs);
            m_HostHz = startHz;
            m_PanelHz = startHz;
            m_WinStartUs = nowUs;
            m_QueryAtUs = nowUs + kQueryDelayUs;
        }

        // ---- 輸入 ----

        // host 每秒的狀態（S2C_HZ，result＝0）：目前的串流更新率、能不能中途換、編碼器的平均 QP（×10，0＝不知道）
        void onHostStatus(float hostHz, bool capable, int qpX10, uint64_t nowUs)
        {
            m_HostCapable = capable;
            // 剛切換完的那兩秒不看：切換前送出的狀態（不保證順序）可能晚到
            if (m_State == State::Idle && hostHz > 0.0f && (m_SwitchUs == 0 || nowUs - m_SwitchUs >= kStatusHoldUs)) {
                m_HostHz = hostHz;
            }
            if (qpX10 > 0 && nowUs >= m_SettleUntilUs) {
                m_QpSum += static_cast<uint32_t>(qpX10);
                ++m_QpCount;
            }
        }

        // §VR-RT-PACE（2026-12-20）：查詢時 host 說不能換、而停用了這一場的階梯。host 走自己 OpenXR runtime 的場次
        // （VIPLE_VR_HZ_F_RUNTIME）那時遊戲常常還沒接上 runtime，之後的每秒狀態才說可以；呼叫端看到那一則時呼叫這裡，階梯
        // 重新開始（判斷從頭收集）。回傳有沒有真的重新打開。host 沒有回覆查詢（更早的版本）而停用的不會打開
        bool hostBecameCapable(uint64_t nowUs)
        {
            if (!m_DisabledByReply) {
                return false;
            }
            m_DisabledByReply = false;
            m_Disabled = false;
            m_HostCapable = true;
            m_StartUs = nowUs;
            m_SettleUntilUs = nowUs + kStartSettleUs;
            m_WinStartUs = nowUs;
            return true;
        }

        // host 對要求的回覆（S2C_HZ，result≠0）。applied＝照要求換了（或本來就是）；capable 同上
        void onHostReply(uint16_t seq, bool applied, float hostHz, bool capable, uint64_t nowUs)
        {
            m_HostCapable = capable;
            if (m_PendingSeq == 0 || seq != m_PendingSeq) {
                return;  // 不是在等的那一筆（重送之後才到的舊回覆）
            }
            m_PendingSeq = 0;
            m_Retries = 0;
            if (m_PendingReason == Reason::Query) {
                m_Queried = true;
                if (hostHz > 0.0f) {
                    m_HostHz = hostHz;
                }
                if (!capable) {
                    m_Disabled = true;
                    m_DisabledByReply = true;
                }
                return;
            }
            if (m_State != State::HostPending) {
                return;
            }
            if (applied && sameHz(hostHz, m_TargetHz)) {
                finishSwitch(nowUs);
                return;
            }
            // host 拒絕
            ++m_HostRefusals;
            if (m_PendingReason == Reason::Follow) {
                m_FollowRefusedHz = m_TargetHz;  // 這個值不再問；面板維持使用者設的
                m_State = State::Idle;
                return;
            }
            beginRevert(nowUs);
        }

        // 量到的面板更新率（顯示週期穩定之後的值；每格或變動時呼叫都可以）
        void onPanel(float measuredHz, uint64_t nowUs)
        {
            if (!(measuredHz > 0.0f)) {
                return;
            }
            if (!sameHz(measuredHz, m_PanelHz)) {
                m_PanelHz = measuredHz;
                m_PanelSinceUs = nowUs;
            }
        }

        // 呼叫端執行 RequestPanel 的結果：runtime 當場接受（XR_SUCCESS）或拒絕
        // 設定途徑是非同步的：呼叫端送出時先回 accepted＝true，寫入失敗時再用 accepted＝false 呼叫一次
        void onPanelRequestResult(bool accepted, uint64_t nowUs)
        {
            if (accepted) {
                return;
            }
            if (m_State != State::PanelPending && m_State != State::Reverting) {
                return;
            }
            if (m_AskPath == PanelPath::Runtime && m_SettingsAvail && !m_PathProven) {
                // runtime 不肯：改走設定途徑再問一次（下一輪 poll 送出，逾時從那時起算）
                m_AskPath = PanelPath::Settings;
                m_PanelAsked = false;
                return;
            }
            if (m_State == State::PanelPending) {
                panelFailed(nowUs, false);  // 當場拒絕：面板沒動過，不必要求換回去
            }
            else {
                m_State = State::Idle;
            }
        }

        // AutoRate 的分頻（1＝全速、2＝半速）與這段時間顯示端平不平靜（沒有異常的重複格與斷流；呼叫端從 AutoRate 的
        // 視窗算）。每格呼叫都可以
        void setStreamState(int div, bool calm)
        {
            m_Div = div >= 2 ? 2 : 1;
            if (!calm) {
                m_WinCalm = false;
            }
        }

        // AutoRate 判定該降半速時先問這個：true＝這裡還有更低的一階可以降（那一筆降半速的決定由呼叫端取走、不送）
        bool ownsDown() const
        {
            return usable() && !m_Manual && m_Div == 1 && m_WantHalfUntilUs == 0 && lowerRung(m_HostHz) > 0.0f;
        }

        // 正在切換（或 dev 的時間表在控制）：AutoRate 這時候判定的「該降半速」不算數（面板與串流暫時不是 1:1，重複格是
        // 切換造成的），呼叫端取走不送。進底的最後一步（等分頻變 2）不算在內——那一筆降半速就是我們要的
        bool holdsDown() const
        {
            return m_Configured && !m_Disabled && m_WantHalfUntilUs == 0 && (m_State != State::Idle || (m_Manual && m_Div == 1));
        }

        // 已經在最低一階 1:1、它的一半低於 host 的下限、開場更新率的一半不低於：AutoRate 判定該降半速時改走「底」
        bool floorWanted() const
        {
            return usable() && !m_Manual && floorPossible();
        }

        // AutoRate 該降半速、而且 floorWanted()：回開場的更新率，host 換好之後 takeWantHalf() 會要呼叫端送降半速。
        // 回傳有沒有真的開始（停留時間還沒到回 false；呼叫端照樣不送那一筆降半速——host 會拒絕 36 fps）
        bool requestFloor(uint64_t nowUs)
        {
            if (!floorWanted() || m_State != State::Idle || m_PendingSeq != 0 || nowUs - m_SwitchUs < downDwell()) {
                return false;
            }
            beginSwitch(m_Rungs[0], Reason::FloorDown, nowUs);
            return true;
        }

        // 進底的最後一步：host 已經換到開場的更新率，現在要 AutoRate 送降半速。0＝沒有；1＝要；2＝要，而且這是
        // 從底出來沒多久又進底（AutoRate 把試升的等待加倍）。只回一次
        int takeWantHalf()
        {
            const int w = m_WantHalf;
            m_WantHalf = 0;
            return w;
        }

        // dev（--vr-test-panel-hz）：照時間表直接切到 hz，走和自動切換完全相同的路徑。回傳有沒有開始
        bool forceSwitch(float hz, uint64_t nowUs)
        {
            if (!m_Configured || m_Disabled || !m_Queried || !m_HostCapable || m_PanelUnavailable || m_HostRefused ||
                m_State != State::Idle || m_PendingSeq != 0 || m_Div != 1 || !(hz >= kMinHz) || sameHz(hz, m_HostHz)) {
                return false;
            }
            beginSwitch(hz, Reason::Test, nowUs);
            return true;
        }

        // §VR-MODES（2026-12-05）：模式表（xrmodes.h 的 ModeLadder）要換到 hz。和 forceSwitch 同一條路（面板先、host 後），
        // 差別是串流半速中也可以換——只要換過去之後的串流幀率（hz ÷ 2）不低於 host 的下限（host 的 judge() 同一條規則）。
        // why 只用在 log 與給 host 的原因。回傳有沒有開始
        bool modeSwitch(float hz, uint64_t nowUs, Reason why)
        {
            if (!m_Configured || m_Disabled || !m_Queried || !m_HostCapable || m_PanelUnavailable || m_HostRefused ||
                m_State != State::Idle || m_PendingSeq != 0 || !(hz >= kMinHz) || sameHz(hz, m_HostHz) ||
                (m_Div == 2 && hz / 2.0f < static_cast<float>(kMinStreamFps) * (1.0f - kHzTolerance))) {
                return false;
            }
            beginSwitch(hz, why, nowUs);
            return true;
        }

        // dev：照時間表進底（不看重複格）
        bool forceFloor(uint64_t nowUs)
        {
            if (!usable() || !floorPossible() || m_State != State::Idle || m_PendingSeq != 0) {
                return false;
            }
            beginSwitch(m_Rungs[0], Reason::FloorDown, nowUs);
            return true;
        }

        // AutoRate 該降半速、而且 ownsDown()：改成降更新率。回傳有沒有真的開始切換（正在切、停留時間還沒到都回 false，
        // 呼叫端照樣不送降半速；AutoRate 下一個視窗還會再判一次）
        bool requestRepeatDown(uint64_t nowUs)
        {
            if (!ownsDown() || m_State != State::Idle || m_PendingSeq != 0 || nowUs - m_SwitchUs < downDwell()) {
                return false;
            }
            const float to = repeatTarget(m_HostHz);
            if (!(to > 0.0f)) {
                return false;
            }
            beginSwitch(to, Reason::RepeatDown, nowUs);
            return true;
        }

        // 每格（或更疏）呼叫：要做什麼
        Action poll(uint64_t nowUs)
        {
            Action a;
            if (!m_Configured || m_Disabled) {
                return a;
            }
            if (m_Div != m_PrevDiv) {
                onDivChanged(nowUs);
            }
            if (m_WantHalfUntilUs != 0 && nowUs >= m_WantHalfUntilUs) {
                m_WantHalfUntilUs = 0;  // 分頻沒有變成 2（AutoRate 停用之類）：放棄，回一般的判斷
            }
            rollWindow(nowUs);

            // 1. 等 host 回覆：逾時重送，連續沒回＝舊 host
            if (m_PendingSeq != 0) {
                if (nowUs - m_SentUs >= kReplyTimeoutUs) {
                    if (++m_Retries > kMaxRetries) {
                        m_PendingSeq = 0;
                        if (m_PendingReason == Reason::Query) {
                            m_Disabled = true;  // 舊 host：不認得 C2S_HZ
                            return a;
                        }
                        if (m_PendingReason == Reason::Follow) {
                            m_FollowRefusedHz = m_TargetHz;
                            m_State = State::Idle;
                            return a;
                        }
                        ++m_HostRefusals;
                        beginRevert(nowUs);
                        return a;  // 下一輪由 Reverting 送出換回面板的要求
                    }
                    m_SentUs = nowUs;
                    return Action {Action::Kind::SendHost, m_PendingHz, m_PendingSeq, m_PendingReason, true};
                }
                return a;
            }

            // 2. 開場的查詢
            if (!m_Queried) {
                if (nowUs >= m_QueryAtUs) {
                    return sendHost(m_HostHz, Reason::Query, nowUs);
                }
                return a;
            }

            switch (m_State) {
                case State::PanelPending:
                    if (!m_PanelAsked) {
                        m_PanelAsked = true;
                        m_StateSinceUs = nowUs;  // 逾時從真的送出要求起算（換途徑重問時也是）
                        return Action {Action::Kind::RequestPanel, m_TargetHz, 0, m_Cause, false, m_AskPath};
                    }
                    if (sameHz(m_PanelHz, m_TargetHz)) {
                        m_PathProven = true;
                        m_PanelPath = m_AskPath;
                        m_State = State::HostPending;
                        return sendHost(m_TargetHz, m_Cause, nowUs);
                    }
                    if (nowUs - m_StateSinceUs >= panelTimeout(m_AskPath)) {
                        if (m_AskPath == PanelPath::Runtime && m_SettingsAvail && !m_PathProven) {
                            // runtime 接受了要求但面板沒動：改走設定途徑再問一次
                            m_AskPath = PanelPath::Settings;
                            m_PanelAsked = false;
                            return a;
                        }
                        panelFailed(nowUs, true);
                    }
                    return a;
                case State::Reverting:
                    if (!m_PanelAsked) {
                        // 面板可能已經換過去、或晚一點才換：明確要回 host 現在的值（runtime 不理會也無妨）
                        m_PanelAsked = true;
                        m_StateSinceUs = nowUs;
                        return Action {Action::Kind::RequestPanel, m_HostHz, 0, Reason::Revert, false, m_AskPath};
                    }
                    if (sameHz(m_PanelHz, m_HostHz) || nowUs - m_StateSinceUs >= panelTimeout(m_AskPath)) {
                        m_State = State::Idle;
                    }
                    return a;
                case State::HostPending:
                    return a;  // 上面第 1 步處理
                case State::Idle:
                    break;
            }

            // 3. 面板不是我們換的：穩定之後要求 host 跟上。半速中不跟：host 的串流是「更新率 ÷ 2」，144 Hz 半速時跟到 72 Hz
            //    會變成 36 fps（host 的下限是 45），而且 runtime 把這個程式節流成每兩格一張時，半速的 72 fps 本來就對得上；
            //    回到全速之後還不一樣才跟
            // §REVIEW-1215 R074：不修——這一步沒有看 m_HostRefused／m_PanelUnavailable：自己切換失敗、Reverting 逾時後面板
            // 還停在目標值時，會再向 host 送一次 Follow。它同時也是「使用者自己在頭盔上改更新率」要走的路，加條件會讓
            // host 拒絕過一次的場次之後都不跟使用者的手動變更；多送的這一次 Follow 若又被拒，m_FollowRefusedHz 會記住那個值、不會一直重送
            if (m_Div == 1 && m_HostCapable && !sameHz(m_PanelHz, m_HostHz) && !sameHz(m_PanelHz, m_FollowRefusedHz) &&
                nowUs - m_PanelSinceUs >= kFollowStableUs && m_PanelHz >= 60.0f &&
                (m_SwitchUs == 0 || nowUs - m_SwitchUs >= kFollowMinGapUs)) {
                m_TargetHz = m_PanelHz;
                m_FromHz = m_HostHz;
                m_Cause = Reason::Follow;
                m_State = State::HostPending;
                m_StateSinceUs = nowUs;
                return sendHost(m_TargetHz, Reason::Follow, nowUs);
            }

            // 4. 畫質的決定（rollWindow 定的）
            if (m_Decision > 0.0f) {
                const float to = m_Decision;
                const Reason why = m_DecisionReason;
                m_Decision = 0.0f;
                if (usable() && !m_Manual && m_Div == 1 && !sameHz(to, m_HostHz)) {
                    beginSwitch(to, why, nowUs);
                    m_PanelAsked = true;
                    return Action {Action::Kind::RequestPanel, m_TargetHz, 0, m_Cause, false, m_AskPath};
                }
            }
            return a;
        }

        // ---- 狀態（log 與測試）----
        bool configured() const { return m_Configured; }
        bool disabled() const { return m_Disabled; }
        bool queried() const { return m_Queried; }
        bool hostCapable() const { return m_HostCapable; }
        bool panelUnavailable() const { return m_PanelUnavailable; }
        // 可以自己發起切換：已設定、沒停用、host 支援、面板換得動、階梯不只一階
        bool usable() const
        {
            return m_Configured && !m_Disabled && m_Queried && m_HostCapable && !m_PanelUnavailable && !m_HostRefused && m_N >= 2;
        }
        bool hostRefused() const { return m_HostRefused; }
        bool manual() const { return m_Manual; }
        bool settingsPathAvailable() const { return m_SettingsAvail; }
        // 這一場的面板走（或會先走）哪一條途徑
        PanelPath panelPath() const { return m_PathProven ? m_PanelPath : firstPath(); }
        bool slowPanel() const { return panelPath() == PanelPath::Settings; }
        uint64_t downDwell() const { return slowPanel() ? kDownDwellSlowUs : kDownDwellUs; }
        uint64_t upDwellStart() const { return slowPanel() ? kUpDwellSlowStartUs : kUpDwellStartUs; }
        static uint64_t panelTimeout(PanelPath p) { return p == PanelPath::Settings ? kPanelSettingsTimeoutUs : kPanelTimeoutUs; }
        // 在底：開場的更新率、串流半速（進底完成之後到升回全速為止）
        bool onFloor() const { return m_OnFloor; }
        uint32_t floors() const { return m_Floors; }
        uint32_t floorFlaps() const { return m_FloorFlaps; }
        State state() const { return m_State; }
        float hostHz() const { return m_HostHz; }
        float panelHz() const { return m_PanelHz; }
        float targetHz() const { return m_TargetHz; }
        int rungCount() const { return m_N; }
        float rung(int i) const { return i >= 0 && i < m_N ? m_Rungs[static_cast<size_t>(i)] : 0.0f; }
        uint32_t downs() const { return m_Downs; }
        uint32_t ups() const { return m_Ups; }
        uint32_t follows() const { return m_Follows; }
        uint32_t upFails() const { return m_UpFails; }
        uint32_t panelFails() const { return m_PanelFails; }
        uint32_t hostRefusals() const { return m_HostRefusals; }
        uint64_t upDwellUs() const { return (std::max)(m_UpDwellUs, upDwellStart()); }
        int lastWindowQpX10() const { return m_HistN > 0 ? hist(0).qpX10 : 0; }
        // 這次（或最近一次）切換的起點與原因
        float fromHz() const { return m_FromHz; }
        Reason cause() const { return m_Cause; }
        // 最近一次切換是剛完成的那一格回 true 一次（呼叫端印 log、重設別的統計用）
        bool takeSwitched()
        {
            const bool s = m_JustSwitched;
            m_JustSwitched = false;
            return s;
        }

        // 畫質觸發的降：目前 curHz、平均 QP qpX10 時該降到哪一階（0＝沒有更低的）。QP 頂到上限就到最低一階
        float qualityDownTarget(float curHz, int qpX10) const
        {
            float lowest = 0.0f;
            for (int i = 0; i < m_N; ++i) {
                const float r = m_Rungs[static_cast<size_t>(i)];
                if (r < curHz && !sameHz(r, curHz)) {
                    if (qpX10 < kQpSaturatedX10 && predictQpX10(qpX10, curHz, r) <= kQpGoodX10) {
                        return r;  // 由高到低：第一個符合的就是最高的
                    }
                    lowest = r;
                }
            }
            return lowest;
        }

        // 升：預估 QP ≤ kQpUpX10 的最高一階（0＝沒有）。qpX10＝0（host 沒給 QP）時只升一階
        float upTarget(float curHz, int qpX10) const
        {
            float next = 0.0f;
            for (int i = 0; i < m_N; ++i) {
                const float r = m_Rungs[static_cast<size_t>(i)];
                if (r > curHz && !sameHz(r, curHz)) {
                    if (qpX10 > 0 && predictQpX10(qpX10, curHz, r) <= kQpUpX10) {
                        return r;
                    }
                    next = r;  // 最後留下的是比 curHz 高的最低一階
                }
            }
            return qpX10 > 0 ? 0.0f : next;
        }

        // 重複格觸發的降：≤ cur × kRepeatStepRatio 的最高一階，沒有就到最低一階（0＝沒有更低的）
        float repeatTarget(float curHz) const
        {
            float lowest = 0.0f;
            for (int i = 0; i < m_N; ++i) {
                const float r = m_Rungs[static_cast<size_t>(i)];
                if (r < curHz && !sameHz(r, curHz)) {
                    if (static_cast<double>(r) <= static_cast<double>(curHz) * kRepeatStepRatio) {
                        return r;
                    }
                    lowest = r;
                }
            }
            return lowest;
        }

    private:
        struct Win {
            int qpX10 = 0;      // 這個視窗 host 回報的平均 QP（0＝樣本不夠）
            bool calm = true;   // 這個視窗顯示端平靜
        };

        const Win& hist(int back) const { return m_Hist[static_cast<size_t>((m_HistHead + kHist - 1 - back) % kHist)]; }

        PanelPath firstPath() const { return (m_EnumUsable || !m_SettingsAvail) ? PanelPath::Runtime : PanelPath::Settings; }

        // 現在在最低一階 1:1（不是開場的那一階），它的一半低於 host 的下限、開場更新率的一半不低於
        bool floorPossible() const
        {
            return m_N >= 2 && m_Div == 1 && m_WantHalfUntilUs == 0 && lowerRung(m_HostHz) <= 0.0f && !sameHz(m_HostHz, m_Rungs[0]) &&
                   m_HostHz / 2.0f < static_cast<float>(kMinStreamFps) && m_Rungs[0] / 2.0f >= static_cast<float>(kMinStreamFps);
        }

        // AutoRate 的分頻變了
        void onDivChanged(uint64_t nowUs)
        {
            const int before = m_PrevDiv;
            m_PrevDiv = m_Div;
            if (m_Div == 2) {
                if (m_WantHalfUntilUs != 0) {
                    m_WantHalfUntilUs = 0;
                    m_OnFloor = true;
                }
                return;
            }
            if (before != 2) {
                return;
            }
            // 半速 → 全速。半速時量到的 QP 是「每張的位元兩倍」的值：全速的預估＝＋6。不夠好就馬上降到預估夠好的那一階
            //（不等 kDownWindows 個視窗；剛升上來的這一刻本來就是一次切換，停留時間也不擋）
            const int qHalf = m_HistN > 0 ? hist(0).qpX10 : 0;
            if (m_OnFloor) {
                m_OnFloor = false;
                m_FloorExitUs = nowUs;
            }
            clearWindows(nowUs);
            m_SettleUntilUs = (std::max)(m_SettleUntilUs, nowUs + kSwitchSettleUs);
            if (qHalf > 0 && usable() && !m_Manual && m_State == State::Idle) {
                const int qFull = qHalf + 60;
                if (qFull >= kQpDownX10) {
                    const float to = qualityDownTarget(m_HostHz, qFull);
                    if (to > 0.0f) {
                        m_Decision = to;
                        m_DecisionReason = Reason::QualityDown;
                    }
                }
            }
        }

        float lowerRung(float curHz) const
        {
            for (int i = 0; i < m_N; ++i) {
                const float r = m_Rungs[static_cast<size_t>(i)];
                if (r < curHz && !sameHz(r, curHz)) {
                    return r;
                }
            }
            return 0.0f;
        }

        Action sendHost(float hz, Reason reason, uint64_t nowUs)
        {
            if (++m_Seq == 0) {
                m_Seq = 1;  // 0 留給「沒有在等」
            }
            m_PendingSeq = m_Seq;
            m_PendingHz = hz;
            m_PendingReason = reason;
            m_SentUs = nowUs;
            m_Retries = 0;
            return Action {Action::Kind::SendHost, hz, m_Seq, reason, false};
        }

        void beginSwitch(float to, Reason why, uint64_t nowUs)
        {
            m_TargetHz = to;
            m_FromHz = m_HostHz;
            m_Cause = why;
            m_State = State::PanelPending;
            m_StateSinceUs = nowUs;
            m_PanelAsked = false;
            m_AskPath = m_PathProven ? m_PanelPath : firstPath();
        }

        void finishSwitch(uint64_t nowUs)
        {
            const bool down = m_TargetHz < m_FromHz;
            if (m_Cause == Reason::Follow) {
                ++m_Follows;
            }
            else if (m_Cause == Reason::Test) {
                ++m_Tests;  // dev 的時間表：不算升降，不動試升的等待
            }
            else if (m_Cause == Reason::FloorDown) {
                // 進底的前半（面板與 host 回到開場的更新率）完成：接著要 AutoRate 送降半速
                ++m_Floors;
                const bool flap = m_FloorExitUs != 0 && nowUs - m_FloorExitUs < kFloorFlapUs;
                m_FloorFlaps += flap ? 1u : 0u;
                m_WantHalf = flap ? 2 : 1;
                m_WantHalfUntilUs = nowUs + kWantHalfUs;
                m_ProbeUntilUs = 0;
            }
            else if (down) {
                ++m_Downs;
                // 升上去沒多久又降＝試升失敗：下一次等更久
                if (m_ProbeUntilUs != 0 && nowUs < m_ProbeUntilUs) {
                    ++m_UpFails;
                    m_UpDwellUs = (std::min)((std::max)(m_UpDwellUs, upDwellStart()) * 2, kUpDwellMaxUs);
                }
                m_ProbeUntilUs = 0;
            }
            else {
                ++m_Ups;
                m_ProbeUntilUs = nowUs + kProbeUs;
            }
            m_HostHz = m_TargetHz;
            m_State = State::Idle;
            m_SwitchUs = nowUs;
            m_SettleUntilUs = (std::max)(m_SettleUntilUs, nowUs + kSwitchSettleUs);
            m_JustSwitched = true;
            clearWindows(nowUs);
        }

        void beginRevert(uint64_t nowUs)
        {
            // host 不肯換：把面板換回 host 現在的值，這一場不再自己發起（usable() 變 false：之後完全是原本的半速行為）
            m_HostRefused = true;
            m_State = State::Reverting;
            m_StateSinceUs = nowUs;
            m_PanelAsked = false;
            m_SwitchUs = nowUs;
            clearWindows(nowUs);
        }

        void panelFailed(uint64_t nowUs, bool askBack)
        {
            ++m_PanelFails;
            m_PanelUnavailable = true;
            m_State = askBack ? State::Reverting : State::Idle;
            m_StateSinceUs = nowUs;
            m_PanelAsked = false;
            clearWindows(nowUs);
        }

        void clearWindows(uint64_t nowUs)
        {
            m_HistN = 0;
            m_QpSum = 0;
            m_QpCount = 0;
            m_WinCalm = true;
            m_WinStartUs = nowUs;
            m_Decision = 0.0f;
        }

        void rollWindow(uint64_t nowUs)
        {
            if (nowUs - m_WinStartUs < kWindowUs) {
                return;
            }
            const bool settling = m_WinStartUs < m_SettleUntilUs;
            Win w;
            w.qpX10 = m_QpCount >= static_cast<uint32_t>(kMinQpSamples) ? static_cast<int>(m_QpSum / m_QpCount) : 0;
            w.calm = m_WinCalm;
            m_QpSum = 0;
            m_QpCount = 0;
            m_WinCalm = true;
            m_WinStartUs = nowUs;
            if (settling) {
                return;
            }
            m_Hist[static_cast<size_t>(m_HistHead)] = w;
            m_HistHead = (m_HistHead + 1) % kHist;
            m_HistN = (std::min)(m_HistN + 1, kHist);
            decide(nowUs);
        }

        void decide(uint64_t nowUs)
        {
            // 撐過試升：下次從頭等
            if (m_ProbeUntilUs != 0 && nowUs >= m_ProbeUntilUs) {
                m_ProbeUntilUs = 0;
                m_UpDwellUs = upDwellStart();
            }
            if (!usable() || m_Manual || m_State != State::Idle || m_Div != 1 || m_Decision > 0.0f || m_WantHalfUntilUs != 0) {
                return;
            }
            // 降：最近 kDownWindows 個視窗裡至少 kDownBadWindows 個 QP ≥ 門檻（沒有 QP 的視窗不算壞）
            if (m_HistN >= kDownWindows && nowUs - m_SwitchUs >= downDwell()) {
                int bad = 0;
                int sum = 0;
                for (int i = 0; i < kDownWindows; ++i) {
                    if (hist(i).qpX10 >= kQpDownX10) {
                        ++bad;
                        sum += hist(i).qpX10;
                    }
                }
                if (bad >= kDownBadWindows) {
                    const float to = qualityDownTarget(m_HostHz, sum / bad);
                    if (to > 0.0f) {
                        m_Decision = to;
                        m_DecisionReason = Reason::QualityDown;
                        return;
                    }
                }
            }
            // 升：等滿 upDwell，最近 kUpWindows 個視窗都平靜；有 QP 時用最差的那個視窗預估
            if (m_HistN >= kUpWindows && nowUs - m_SwitchUs >= (std::max)(m_UpDwellUs, upDwellStart())) {
                int worst = 0;
                bool haveAll = true;
                for (int i = 0; i < kUpWindows; ++i) {
                    if (!hist(i).calm) {
                        return;
                    }
                    if (hist(i).qpX10 <= 0) {
                        haveAll = false;
                    }
                    worst = (std::max)(worst, hist(i).qpX10);
                }
                // host 這一場從來沒給過 QP（不是 NVENC 之類）→ 只看平靜，一次升一階；偶爾缺一個視窗時不升
                const float to = haveAll ? upTarget(m_HostHz, worst) : (worst == 0 ? upTarget(m_HostHz, 0) : 0.0f);
                if (to > 0.0f) {
                    m_Decision = to;
                    m_DecisionReason = Reason::Up;
                }
            }
        }

        bool m_Configured = false;
        bool m_Disabled = false;
        bool m_DisabledByReply = false;  // 停用的原因是查詢的回覆說不能換（hostBecameCapable 看）
        bool m_Queried = false;
        bool m_HostCapable = false;
        bool m_PanelUnavailable = false;
        bool m_HostRefused = false;
        bool m_PanelAsked = false;
        bool m_JustSwitched = false;
        bool m_SettingsAvail = false;   // 呼叫端有設定途徑
        bool m_EnumUsable = false;      // runtime 列舉到開場值以外的更新率
        bool m_PathProven = false;      // m_PanelPath 這條途徑真的把面板換過
        bool m_Manual = false;
        bool m_OnFloor = false;
        PanelPath m_PanelPath = PanelPath::Runtime;
        PanelPath m_AskPath = PanelPath::Runtime;  // 這一次（或最近一次）要求走的途徑
        int m_PrevDiv = 1;
        int m_WantHalf = 0;
        uint64_t m_WantHalfUntilUs = 0;
        uint64_t m_FloorExitUs = 0;
        State m_State = State::Idle;
        std::array<float, kMaxRungs> m_Rungs {};
        int m_N = 0;
        int m_Div = 1;
        float m_HostHz = 0.0f;
        float m_PanelHz = 0.0f;
        float m_TargetHz = 0.0f;
        float m_FromHz = 0.0f;
        float m_FollowRefusedHz = 0.0f;
        Reason m_Cause = Reason::Query;
        uint64_t m_StartUs = 0;
        uint64_t m_SettleUntilUs = 0;
        uint64_t m_SwitchUs = 0;
        uint64_t m_StateSinceUs = 0;
        uint64_t m_PanelSinceUs = 0;
        uint64_t m_QueryAtUs = 0;
        uint64_t m_UpDwellUs = kUpDwellStartUs;
        uint64_t m_ProbeUntilUs = 0;

        // host 的要求
        uint16_t m_Seq = 0;
        uint16_t m_PendingSeq = 0;
        float m_PendingHz = 0.0f;
        Reason m_PendingReason = Reason::Query;
        uint64_t m_SentUs = 0;
        int m_Retries = 0;

        // 視窗
        uint64_t m_WinStartUs = 0;
        uint32_t m_QpSum = 0;
        uint32_t m_QpCount = 0;
        bool m_WinCalm = true;
        std::array<Win, kHist> m_Hist {};
        int m_HistHead = 0;
        int m_HistN = 0;
        float m_Decision = 0.0f;
        Reason m_DecisionReason = Reason::Query;

        uint32_t m_Downs = 0, m_Ups = 0, m_Follows = 0, m_UpFails = 0, m_PanelFails = 0, m_HostRefusals = 0;
        uint32_t m_Floors = 0, m_FloorFlaps = 0, m_Tests = 0;
    };

}  // namespace xrrate
