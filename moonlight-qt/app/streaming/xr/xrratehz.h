// VipleStream 2.0 §VR-RATE-HZ（2026-12-05）：設定是「自動」的 VR 場次，網路或畫質撐不住目前的更新率時，把「頭盔面板的
// 更新率」連同 host 的算圖與串流幀率一起降一階（144 → 120 → 90 → 72 Hz），線路變好再升回去。每個顯示格仍然是一張新影像
// （1:1），沒有半速那種「每張顯示兩格」的重複格；同碼率下 90 fps 每張影像的位元是 144 fps 的 1.6 倍。
// 降到最低一階還不夠，才輪到原本的半速（§VR-RATE-AUTO，xrrateauto.h 的 AutoRate；半速的那一段照舊可以補幀）。
// 注意 host 不接受低於 45 fps 的串流：最低一階是 72 Hz 時，再半速是 36 fps，host 會拒絕（AutoRate 記下後不再要求），
// 那一場的底就是 72 Hz 1:1——和原本的半速同樣是每秒 72 張，但每個顯示格都是新影像。最低一階是 90 Hz 以上時才真的會到半速。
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
#pragma once

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>

namespace xrrate {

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

        enum class Reason : uint8_t { Query = 0, QualityDown = 1, Up = 2, Follow = 3, Revert = 4, RepeatDown = 5 };
        enum class State : uint8_t { Idle, PanelPending, HostPending, Reverting };

        struct Action {
            enum class Kind : uint8_t { None, SendHost, RequestPanel };
            Kind kind = Kind::None;
            float hz = 0.0f;
            uint16_t seq = 0;
            Reason reason = Reason::Query;
            bool retry = false;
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
        void configure(const float* enumerated, int n, float startHz, uint64_t nowUs)
        {
            *this = HzLadder();
            m_Configured = startHz > 0.0f;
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
        void onPanelRequestResult(bool accepted, uint64_t nowUs)
        {
            if (accepted) {
                return;
            }
            if (m_State == State::PanelPending) {
                panelFailed(nowUs, false);  // 當場拒絕：面板沒動過，不必要求換回去
            }
            else if (m_State == State::Reverting) {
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
            return usable() && m_Div == 1 && lowerRung(m_HostHz) > 0.0f;
        }

        // AutoRate 該降半速、而且 ownsDown()：改成降更新率。回傳有沒有真的開始切換（正在切、停留時間還沒到都回 false，
        // 呼叫端照樣不送降半速；AutoRate 下一個視窗還會再判一次）
        bool requestRepeatDown(uint64_t nowUs)
        {
            if (!ownsDown() || m_State != State::Idle || m_PendingSeq != 0 || nowUs - m_SwitchUs < kDownDwellUs) {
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
                        return Action {Action::Kind::RequestPanel, m_TargetHz, 0, m_Cause, false};
                    }
                    if (sameHz(m_PanelHz, m_TargetHz)) {
                        m_State = State::HostPending;
                        return sendHost(m_TargetHz, m_Cause, nowUs);
                    }
                    if (nowUs - m_StateSinceUs >= kPanelTimeoutUs) {
                        panelFailed(nowUs, true);
                    }
                    return a;
                case State::Reverting:
                    if (!m_PanelAsked) {
                        // 面板可能已經換過去、或晚一點才換：明確要回 host 現在的值（runtime 不理會也無妨）
                        m_PanelAsked = true;
                        return Action {Action::Kind::RequestPanel, m_HostHz, 0, Reason::Revert, false};
                    }
                    if (sameHz(m_PanelHz, m_HostHz) || nowUs - m_StateSinceUs >= kPanelTimeoutUs) {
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
                if (usable() && m_Div == 1 && !sameHz(to, m_HostHz)) {
                    beginSwitch(to, why, nowUs);
                    m_PanelAsked = true;
                    return Action {Action::Kind::RequestPanel, m_TargetHz, 0, m_Cause, false};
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
        uint64_t upDwellUs() const { return m_UpDwellUs; }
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
        }

        void finishSwitch(uint64_t nowUs)
        {
            const bool down = m_TargetHz < m_FromHz;
            if (m_Cause == Reason::Follow) {
                ++m_Follows;
            }
            else if (down) {
                ++m_Downs;
                // 升上去沒多久又降＝試升失敗：下一次等更久
                if (m_ProbeUntilUs != 0 && nowUs < m_ProbeUntilUs) {
                    ++m_UpFails;
                    m_UpDwellUs = (std::min)(m_UpDwellUs * 2, kUpDwellMaxUs);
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
                m_UpDwellUs = kUpDwellStartUs;
            }
            if (!usable() || m_State != State::Idle || m_Div != 1 || m_Decision > 0.0f) {
                return;
            }
            // 降：最近 kDownWindows 個視窗裡至少 kDownBadWindows 個 QP ≥ 門檻（沒有 QP 的視窗不算壞）
            if (m_HistN >= kDownWindows && nowUs - m_SwitchUs >= kDownDwellUs) {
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
            if (m_HistN >= kUpWindows && nowUs - m_SwitchUs >= m_UpDwellUs) {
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
        bool m_Queried = false;
        bool m_HostCapable = false;
        bool m_PanelUnavailable = false;
        bool m_HostRefused = false;
        bool m_PanelAsked = false;
        bool m_JustSwitched = false;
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
    };

}  // namespace xrrate
