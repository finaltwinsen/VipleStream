// §VR-SYNTH-TIMELINE（2026-12-26）：半速＋補幀時，每個顯示格該顯示「哪個時刻的內容」。
//
// 原本的規則：新影像一到就顯示真的那一張，下一格顯示往前推半個週期的那一張，再下一格還是同一張。線路穩定時正好每格往前走
// 一樣多；影像早到或晚到一格時就變成停一格、或一次跳兩三格。12-26 使用者三場外地半速場次（往返約 60 ms）：每 10 秒收到
// 720 張，有 80～200 張沒顯示過，每 15 秒約 500 格是多停的——補出來的影像都有，節拍卻是亂的，看起來仍然一頓一頓。
//
// 現在固定一條時間軸：每個顯示格的內容時刻＝這一格的序號 − 落後量 D（單位都是顯示格）。真的影像有自己的內容時刻 c（由主機的
// Present 時戳算），補出來的影像是 c＋1、c＋2、c＋3、c＋4、c＋5（往前推 0.5～2.5 個串流週期）。每格從手上的影像挑內容時刻最接近的：
//   - 晚到：先用上一張多推一格、兩格，不重複同一張；晚到的那一張來了以後直接接在時間軸該在的位置，不從頭顯示。
//   - 早到：先把上一張補出來的那一格顯示完。
// D 由最近的到達情形決定：慢規則每 36 張看一次、一次一格；連續 2 張往同一邊走就走快速規則，延遲慢慢漲落時才跟得上。
// 原本快速規則要連續 14 張才動，一次 85 ms 的漲落理論上只該付約 25 格不均，實際卻付了 160～180 格：調得比漲落慢，
// 中間就一直落後。兩個方向都要快——只快一邊，停頓後降回來時還是會留下第二輪的停與跳。
//
// 最多往前推的格數原本是 3：晚到超過三格時只能凍住（重複顯示真的那一張），是剩下不均的最大來源。離線拿頭盔錄到的真影像
// 比過：對 6 格後的真影像，會動的地方的誤差（停在真的那一張＝100）凍在第 3 步是 63～65、推到第 5 步是 44～52；加到 6
// 幾乎沒有再多。所以 kMaxStep 改成 5，另外留 maxStep 這個執行期上限（--vr-test-max-step）給同一支程式做新舊對照。
//
// 純邏輯：不依賴 OpenXR／Qt／libplacebo，沒有鎖；tests/xr_synth_auto/timeline_test.cpp 直接測（含整條流程的模擬）。
#pragma once

#include <algorithm>
#include <array>
#include <atomic>
#include <cmath>
#include <cstdint>

namespace xrtl {

constexpr int kMaxStep = 5;               // 最多往前推幾格（5 格＝2.5 個串流週期；6 格幾乎沒有再改善）
// 執行期上限（夾在 1～kMaxStep；預設 kMaxStep）：dev 的 --vr-test-max-step 調它，同一支程式才能新舊對照
inline std::atomic<int> maxStep{kMaxStep};
constexpr int64_t kNone = INT64_MIN / 4;  // 沒有內容時刻

// 串流影像的內容時刻（顯示格）。影像 render thread 每張呼叫一次。只累加相鄰兩張的差（各自取整數），主機與頭盔的時鐘差不會累積成
// 半格的來回跳；差掉的部分由 Clock 的 D 吸收
class FrameIndex
{
public:
    // pts90＝主機 Present 的時刻（90 kHz；< 0＝不知道）、slot90＝一個顯示格的長度（90 kHz）、div＝一張串流影像佔幾格
    int64_t onFrame(int64_t pts90, double slot90, int div)
    {
        int64_t step = std::max(1, div);
        if (m_Prev >= 0 && pts90 > m_Prev && slot90 > 1.0) {
            // 不足一格的帶到下一張（遊戲掉到每張 7.2 格時，每次都捨掉會越差越遠）；慢慢放掉，時刻的小抖動才不會變成多一格
            const double e = static_cast<double>(pts90 - m_Prev) / slot90 + m_Frac;
            step = std::max<int64_t>(1, std::llround(e));
            m_Frac = std::clamp(e - static_cast<double>(step), -0.5, 0.5) * 0.9;
        }
        else {
            m_Frac = 0.0;
        }
        m_Prev = pts90 >= 0 ? pts90 : -1;
        m_Index += step;
        return m_Index;
    }
    // 下一張若是 pts90，會比現在這張晚幾格（只看，不前進）
    int64_t peek(int64_t pts90, double slot90, int div) const
    {
        FrameIndex next = *this;
        return next.onFrame(pts90, slot90, div) - m_Index;
    }

private:
    int64_t m_Prev = -1;
    int64_t m_Index = 0;
    double m_Frac = 0.0;
};

// 顯示格的時鐘與落後量 D。frame thread 專用（或由呼叫端的鎖保護）
class Clock
{
public:
    void reset() { *this = Clock(); }

    // 每次挑影像一次。predNs＝這一格的預測顯示時刻、periodNs＝顯示週期。漏掉的格照時間補上，不足一格的留到下一次（顯示迴圈跑得
    // 比更新率快的 runtime，同一格會來兩次）；餘數慢慢放掉，預測時刻的小誤差才不會累積成多一格或少一格。更新率變了就從頭來：
    // 要連續 kOdd 次都是同一個新週期才算——漏掉一格的那一次，runtime 可能回報一個偏掉的週期，只憑一次就重來會把學到的 D 丟掉
    void onSlot(int64_t predNs, int64_t periodNs)
    {
        if (periodNs <= 0) {
            return;
        }
        if (m_Period != 0 && std::llabs(periodNs - m_Period) * 20 > m_Period) {
            m_Odd = m_Odd > 0 && std::llabs(periodNs - m_OddPeriod) * 20 <= m_OddPeriod ? m_Odd + 1 : 1;
            m_OddPeriod = periodNs;
            if (m_Odd >= kOdd) {
                reset();
            }
            else {
                periodNs = m_Period;
            }
        }
        else {
            m_Odd = 0;
        }
        if (m_Pred != 0) {
            const double e = static_cast<double>(predNs - m_Pred) / static_cast<double>(periodNs) + m_Frac;
            const int64_t n = std::max<int64_t>(0, std::llround(e));
            m_Slot += n;
            m_Frac = std::clamp(e - static_cast<double>(n), -0.5, 0.5) * 0.98;
        }
        m_Pred = predNs;
        m_Period = periodNs;
    }

    // 這一格第一次看到內容時刻是 content 的影像（skipped＝同一格裡更早到、被它蓋過的張數，div＝一張佔幾格）
    void onArrival(int64_t content, int skipped, int div)
    {
        const int64_t need = m_Slot - content;  // 要讓它剛好趕上，D 至少要這麼大
        if (!m_Have) {
            m_Have = true;
            m_D = need;
        }
        for (int i = std::min(skipped, 4); i >= 1; --i) {
            push(need + static_cast<int64_t>(i) * div);
        }
        push(need);
    }

    int64_t want() const { return m_Have ? m_Slot - m_D : kNone; }
    int64_t slot() const { return m_Slot; }
    int64_t delay() const { return m_D; }
    uint32_t ups() const { return m_Ups; }
    uint32_t downs() const { return m_Downs; }

private:
    static constexpr int kOdd = 4;         // 新週期要連續幾次才算換了更新率
    static constexpr int kWin = 144;       // 約 2 秒（72 fps）
    static constexpr int kEvery = 36;      // 約半秒看一次
    static constexpr int kRun = 2;         // 連續 2 張往同一邊走就調（原本要 14 張，追不上延遲慢慢漲落）
    static constexpr int kReach = 2;       // 晚到 2 格以內補幀接得住，不必動 D；超過才往上
    static constexpr double kLate = 0.30;  // 晚到的超過這個比例 → D 加一格
    static constexpr double kEasy = 0.12;  // D 少一格也只有這麼少會晚到 → 減一格（兩個門檻隔開才不會來回）

    void push(int64_t need)
    {
        m_Need[static_cast<size_t>(m_N++ % kWin)] = need;
        // 一次 85 ms 的延遲漲落，理論上只該付約 25 格不均，舊規則（連續 14 張才調）實際付了 160～180 格：調得比漲落慢
        // 就一直落後。兩個方向都要快，只快一邊會留下停頓後的第二輪停與跳。晚到 2 格以內補幀接得住，不必動 D，超過
        // kReach 才算晚到；早到 2 格以上（手上的四條放不下，要的那一格已經被蓋掉）才算早到。連續 kRun 張同側就調：
        // 往上取該批最小的 need 減一（那張只晚 1 格，補幀接得住），往下取該批最大的 need 加一（只早 1 格），之後照舊清視窗。
        const int side = need > m_D + kReach ? 1 : need <= m_D - 2 ? -1 : 0;
        m_RunWorst = side == 0 || side != m_RunSide ? need : side < 0 ? std::max(m_RunWorst, need) : std::min(m_RunWorst, need);
        m_Run = side == 0 ? 0 : side == m_RunSide ? m_Run + 1 : 1;
        m_RunSide = side;
        if (m_Run >= kRun) {
            (side > 0 ? m_Ups : m_Downs)++;
            m_D = m_RunWorst + (side > 0 ? -1 : 1);
            m_Run = m_RunSide = 0;
            m_Since = 0;
            m_N = 0;  // 之前的到達情形不再適用
            return;
        }
        if (++m_Since < kEvery) {
            return;
        }
        m_Since = 0;
        const int n = static_cast<int>(std::min<uint64_t>(m_N, kWin));
        int late = 0, lateLess = 0, away = 0;
        for (int i = 0; i < n; ++i) {
            late += m_Need[static_cast<size_t>(i)] > m_D ? 1 : 0;
            lateLess += m_Need[static_cast<size_t>(i)] > m_D - 1 ? 1 : 0;
            away += std::llabs(m_Need[static_cast<size_t>(i)] - m_D) > 4 ? 1 : 0;
        }
        if (away * 2 > n) {
            // 路徑換了（延遲一次差很多）：直接到中位數，不要一格一格走。只在大多數都差很遠時，一兩次停頓不算
            std::array<int64_t, kWin> v = m_Need;
            std::nth_element(v.begin(), v.begin() + n / 2, v.begin() + n);
            (v[static_cast<size_t>(n / 2)] > m_D ? m_Ups : m_Downs)++;
            m_D = v[static_cast<size_t>(n / 2)];
        }
        else if (late > kLate * n) {
            m_D++;
            m_Ups++;
        }
        else if (lateLess < kEasy * n) {
            m_D--;
            m_Downs++;
        }
    }

    double m_Frac = 0.0;
    int64_t m_Pred = 0, m_Period = 0, m_Slot = 0, m_D = 0;
    int64_t m_OddPeriod = 0;
    int m_Odd = 0;
    bool m_Have = false;
    std::array<int64_t, kWin> m_Need{};
    uint64_t m_N = 0;
    int m_Since = 0;
    int m_Run = 0, m_RunSide = 0;
    int64_t m_RunWorst = 0;
    uint32_t m_Ups = 0, m_Downs = 0;
};

// 手上的一張影像：at＝內容時刻（kNone＝這一格不能用）、step＝往前推了幾格（0＝真的那一張）
struct Image {
    int64_t at = kNone;
    int step = 0;
};

// 這一格顯示哪一張（回傳索引，沒有可用的回 -1）。last＝上一格顯示的內容時刻（kNone＝沒有）。
// 不往回走：比上一格更早的影像只有在沒有別的可用時才顯示。同樣接近時挑推得比較少的
inline int pick(const Image* im, int n, int64_t want, int64_t last)
{
    int best = -1;
    int64_t bestCost = 0;
    for (int i = 0; i < n; ++i) {
        if (im[i].at == kNone) {
            continue;
        }
        const bool back = last != kNone && im[i].at < last && last - im[i].at <= 8;
        const int64_t cost = (back ? 1000 + (last - im[i].at) : std::llabs(im[i].at - want)) * 8 + im[i].step;
        if (best < 0 || cost < bestCost) {
            best = i;
            bestCost = cost;
        }
    }
    return best;
}

// 真的那一張（內容時刻 content）發布之後，下一張要補的往前推幾格；0＝這一張不必再補。
// done＝已經補過的最大步數（0＝還沒）、wantNext＝趕得上的最近一格要的內容時刻（不知道時給 kNone）
inline int nextStep(int64_t content, int done, int64_t wantNext)
{
    const int cap = std::clamp(maxStep.load(std::memory_order_relaxed), 1, kMaxStep);
    if (done >= cap) {
        return 0;
    }
    int64_t s = done + 1;
    if (wantNext != kNone) {
        s = std::max<int64_t>(s, wantNext - content);
    }
    return static_cast<int>(std::min<int64_t>(s, cap));
}

// 顯示格的記錄（給 render thread 算期限用）：lastLatchUs＝上一次挑影像的時刻、want＝那一格要的內容時刻
struct Latch {
    uint64_t us = 0;
    uint32_t periodUs = 0;
    int64_t want = kNone;

    bool valid() const { return us != 0 && periodUs != 0 && want != kNone; }
    // 顯示迴圈還在跑嗎（太久沒挑影像＝畫面沒在顯示，不必趕）
    bool fresh(uint64_t t) const { return valid() && (t <= us || t - us < 4ull * periodUs); }
    // t 之後（含）的第一次挑影像要的內容時刻
    int64_t wantAfter(uint64_t t) const
    {
        if (!valid()) {
            return kNone;
        }
        const uint64_t j = t <= us ? 1 : std::max<uint64_t>(1, (t - us + periodUs - 1) / periodUs);
        return want + static_cast<int64_t>(j);
    }
    // 內容時刻 at 的那一格在什麼時候挑影像（已經過了就回 0）
    uint64_t whenUs(int64_t at) const { return !valid() || at <= want ? 0 : us + static_cast<uint64_t>(at - want) * periodUs; }
};

// 每 10 秒印一次的節拍統計：相鄰兩個顯示格的內容時刻差（應該等於格數差）
struct Cadence {
    uint32_t total = 0, even = 0, stuck = 0, back = 0, jump = 0, step[kMaxStep + 1] = {};
    int64_t last = kNone, lastSlot = 0;

    void onShown(int64_t at, int stepShown, int64_t slot)
    {
        if (slot < lastSlot) {
            last = kNone;  // 時鐘從頭來過：重新起算，不然要等新的格號追過舊的才會再計數
        }
        if (last != kNone) {
            const int64_t d = at - last, ds = slot - lastSlot;
            if (ds <= 0) {
                return;  // 同一格又來一次
            }
            total++;
            d == ds ? even++ : d == 0 ? stuck++ : d < 0 ? back++ : jump++;
        }
        step[std::clamp(stepShown, 0, kMaxStep)]++;
        last = at;
        lastSlot = slot;
    }
    Cadence take()
    {
        const Cadence out = *this;
        *this = Cadence();
        last = out.last;
        lastSlot = out.lastSlot;
        return out;
    }
};

}  // namespace xrtl
