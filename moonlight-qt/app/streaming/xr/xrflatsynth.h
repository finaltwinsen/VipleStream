// VipleStream §FLAT-SYNTH（2026-12-27）：頭盔虛擬螢幕（平面桌面）補幀的繪製端純邏輯——主機送來的 FlatMv 向量場
// 能不能用、轉成 shader 吃的 RG16F、一個顯示格要往前推幾個向量間隔。
//
// 只用標準函式庫與 FlatMv::Field／flat_mv_wire 的常數（header-only）：可單獨編譯測試，不依賴 Qt／OpenXR／libplacebo。
#pragma once

#include "../video/flatmvstore.h"
#include "../video/flatmvwire.h"

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <vector>

namespace xrflat {

inline uint16_t floatToHalf(float f) noexcept
{
    // 與 vrgamemv::floatToHalf（Sunshine/src/vr/vr_mv_codec.cpp）相同：round-to-nearest-even、次正規數、Inf/NaN。
    // 這裡放一份是因為本檔要能單獨編譯（vrgamemv.cpp 還帶了環與其他實作）。
    uint32_t bits = 0;
    std::memcpy(&bits, &f, sizeof(bits));
    const uint32_t sign = (bits >> 16) & 0x8000u;
    const int32_t exp = static_cast<int32_t>((bits >> 23) & 0xFFu) - 127 + 15;
    uint32_t mant = bits & 0x007FFFFFu;
    if (((bits >> 23) & 0xFFu) == 0xFFu) {
        if (mant != 0) {
            return static_cast<uint16_t>(sign | 0x7E00u | (mant >> 13));
        }
        return static_cast<uint16_t>(sign | 0x7C00u);
    }
    if (exp <= 0) {
        if (exp < -10) {
            return static_cast<uint16_t>(sign);
        }
        mant |= 0x00800000u;
        const uint32_t shift = static_cast<uint32_t>(14 - exp);
        const uint32_t round_bit = 1u << (shift - 1);
        const uint32_t sticky = (mant & (round_bit - 1)) != 0 ? 1u : 0u;
        uint32_t half_mant = mant >> shift;
        if ((mant & round_bit) != 0 && (sticky != 0 || (half_mant & 1u) != 0)) {
            ++half_mant;
        }
        return static_cast<uint16_t>(sign | half_mant);
    }
    if (exp >= 31) {
        return static_cast<uint16_t>(sign | 0x7C00u);
    }
    uint32_t half_exp = static_cast<uint32_t>(exp) << 10;
    uint32_t half_mant = mant >> 13;
    const uint32_t rem = mant & 0x1FFFu;
    if (rem > 0x1000u || (rem == 0x1000u && (half_mant & 1u) != 0)) {
        ++half_mant;
        if (half_mant == 0x0400u) {
            half_mant = 0;
            half_exp += 0x0400u;
            if (half_exp >= 0x7C00u) {
                return static_cast<uint16_t>(sign | 0x7C00u);
            }
        }
    }
    return static_cast<uint16_t>(sign | half_exp | half_mant);
}

inline bool gridOk(const FlatMv::Field& f)
{
    if (f.gridW <= 0 || f.gridH <= 0 || f.srcW <= 0 || f.srcH <= 0 || f.cell <= 0) {
        return false;
    }
    const long long cells = static_cast<long long>(f.gridW) * static_cast<long long>(f.gridH);
    if (cells <= 0 || cells > 65536) {
        return false;
    }
    return f.xy.size() == static_cast<size_t>(cells) * 2u;
}

// 這一張能不能照向量補（回 false＝直接重複真的那一張；靜止時內容一樣，省一次 GPU）。
inline bool wantsSynth(const FlatMv::Field& f)
{
    // §FLAT-FRUC-SRV-AUTO：host_off 同時帶 k_flag_static（表示主機停止計算、沒有位元流），一樣不能用。
    const uint8_t reject = flat_mv_wire::k_flag_host_off | flat_mv_wire::k_flag_reset |
                           flat_mv_wire::k_flag_static | flat_mv_wire::k_flag_low_confidence;
    if ((f.flags & reject) != 0) {
        return false;
    }
    if (!gridOk(f)) {
        return false;
    }
    for (size_t i = 0; i + 1 < f.xy.size(); i += 2) {
        if ((std::isfinite(f.xy[i]) && f.xy[i] != 0.0f) ||
            (std::isfinite(f.xy[i + 1]) && f.xy[i + 1] != 0.0f)) {
            return true;
        }
    }
    return false;
}

// §FLAT-OCCLUDE：畫面大半都在動＝鏡頭在轉或在走，這時不動的是前景（第三人稱的角色、介面）；反過來，只有一小部分在動時，
// 動的才是前景（視窗、2D 角色）。兩個門檻隔開，才不會在邊界上每張換一次（was＝上一張的結果）
inline bool backgroundMoves(const FlatMv::Field& f, bool was)
{
    if (!gridOk(f)) {
        return false;
    }
    size_t moving = 0;
    for (size_t i = 0; i + 1 < f.xy.size(); i += 2) {
        const float m2 = f.xy[i] * f.xy[i] + f.xy[i + 1] * f.xy[i + 1];
        moving += std::isfinite(m2) && m2 > 4.0f ? 1u : 0u;
    }
    return static_cast<double>(moving) > (was ? 0.5 : 0.6) * static_cast<double>(f.xy.size() / 2u);
}

// 轉成 RG16F（每格位移除以 srcW／srcH，整張影像的 UV；符號不變：上一張的位置 − 這一張的位置）。
// 網格覆蓋的 cell*gridW／cell*gridH 可能大於 srcW／srcH（1080/16→68 格、覆蓋 1088）：shader 直接用影像 uv 取向量貼圖，
// 所以先在 CPU 雙線性重取樣成同樣格數，讓第 i 格中心對到影像 uv (i+0.5)/gridW（座標換算同 srv_warp.comp 的 p/gridCell−0.5）。
inline void toUv(const FlatMv::Field& f, std::vector<uint16_t>& half)
{
    half.clear();
    if (!gridOk(f)) {
        return;
    }
    const int gw = f.gridW;
    const int gh = f.gridH;
    const size_t cells = static_cast<size_t>(gw) * static_cast<size_t>(gh);
    half.resize(cells * 2u);
    const bool resample = static_cast<long long>(f.cell) * gw != f.srcW ||
                          static_cast<long long>(f.cell) * gh != f.srcH;
    const float invW = 1.0f / static_cast<float>(f.srcW);
    const float invH = 1.0f / static_cast<float>(f.srcH);
    const auto cell = [&](int x, int y, int comp) -> double {
        x = std::clamp(x, 0, gw - 1);
        y = std::clamp(y, 0, gh - 1);
        const float v = f.xy[(static_cast<size_t>(y) * gw + x) * 2u + comp];
        return std::isfinite(v) ? static_cast<double>(v) : 0.0;
    };
    for (int j = 0; j < gh; ++j) {
        for (int i = 0; i < gw; ++i) {
            double vx = 0.0, vy = 0.0;
            if (!resample) {
                vx = cell(i, j, 0);
                vy = cell(i, j, 1);
            }
            else {
                const double u = (static_cast<double>(i) + 0.5) / static_cast<double>(gw);
                const double v = (static_cast<double>(j) + 0.5) / static_cast<double>(gh);
                const double gx = (u * static_cast<double>(f.srcW)) / static_cast<double>(f.cell) - 0.5;
                const double gy = (v * static_cast<double>(f.srcH)) / static_cast<double>(f.cell) - 0.5;
                const int x0 = static_cast<int>(std::floor(gx));
                const int y0 = static_cast<int>(std::floor(gy));
                const double fx = gx - static_cast<double>(x0);
                const double fy = gy - static_cast<double>(y0);
                const double w00 = (1.0 - fx) * (1.0 - fy);
                const double w10 = fx * (1.0 - fy);
                const double w01 = (1.0 - fx) * fy;
                const double w11 = fx * fy;
                const auto bil = [&](int comp) {
                    const double r = w00 * cell(x0, y0, comp) + w10 * cell(x0 + 1, y0, comp) +
                                     w01 * cell(x0, y0 + 1, comp) + w11 * cell(x0 + 1, y0 + 1, comp);
                    return std::isfinite(r) ? r : 0.0;
                };
                vx = bil(0);
                vy = bil(1);
            }
            float ox = static_cast<float>(vx * invW);
            float oy = static_cast<float>(vy * invH);
            if (!std::isfinite(ox)) {
                ox = 0.0f;
            }
            if (!std::isfinite(oy)) {
                oy = 0.0f;
            }
            const auto toHalf = [](float v) -> uint16_t {
                if (!std::isfinite(v)) {
                    return 0;
                }
                const uint16_t h = floatToHalf(v);
                // floatToHalf 對超出範圍的有限值回 Inf：這裡也當非有限值歸 0
                return (h & 0x7C00u) == 0x7C00u ? 0u : h;
            };
            const size_t o = (static_cast<size_t>(j) * gw + i) * 2u;
            half[o + 0] = toHalf(ox);
            half[o + 1] = toHalf(oy);
        }
    }
}

// 內容的節奏。主機每秒固定送面板的一半，內容不一定那麼快：60 fps 的遊戲用 72 送，每 6 張就有 1 張是重複的（主機標 static）。
// 只看「這一張有沒有向量」的話，有動的那張往前推了半步，下一張重複的又退回原位，畫面一直前進後退。這裡
//   1) 用最近幾張真的有動的影像算內容的週期，每個顯示格推「一格佔內容週期的比例」，不是固定半步；
//   2) 規律出現的重複影像接著上一張往前推（base＝已經過了幾格），不退回去；重複得比平常久＝真的停了，才顯示原畫面；
//   3) 內容太慢（影片、30 fps 的遊戲）整段不補：推太遠，瑕疵比好處多。
enum class Kind { Moving, Still, Other };  // 有可用向量／主機說畫面相同／不能用（掉了、不可信、重設）

struct Plan {
    bool draw = false;  // 這一張要補
    int base = 0;       // > 0：重複的影像，從 base 格之前那一張有動的接著推（真的那一格也要推）
    float k = 0.5f;     // 一個顯示格推幾個向量
    float lead = 0.0f;  // 真的那一格就要先推幾個向量（內容比主機慢時，主機送出這一張時它已經過了多久）
};

constexpr float kMaxPush = 1.25f;  // 60 fps 用 72 送時，重複那一張的後半格正好在 1.25

// 這一張顯示後第 step 格要推幾個向量
inline float pushAt(float lead, float k, int step) { return std::min(kMaxPush, lead + k * static_cast<float>(step)); }

class Cadence
{
public:
    // pts90：主機時戳（90 kHz，< 0＝不知道）；at：這一張在時間軸上的格；slot90：一個顯示格（<= 0＝不知道）
    Plan onFrame(Kind kind, int64_t pts90, bool haveNo, uint32_t no, int64_t at, double slot90)
    {
        if (!haveNo || !m_HaveNo || no != m_No + 1u) {
            m_Broken = true;  // 中間少了幾張，不知道裡面有沒有動
        }
        m_HaveNo = haveNo;
        m_No = no;
        Plan out;
        if (kind == Kind::Other) {
            m_CanHold = false;
            m_Broken = true;
            return out;
        }
        if (kind == Kind::Still) {
            m_Run++;
            count(1.0);
            if (m_Run > kStopRun) {
                m_N = m_RepN = 0;  // 停了一陣子：之前的節奏不算數
                m_Slow = false;
            }
            const int64_t base = at - m_MoveAt;
            if (m_CanHold && !m_Broken && !m_Slow && m_N >= kLearn && m_Run <= maxRun() && base > 0 && base <= 16) {
                out.draw = true;
                out.base = static_cast<int>(base);
                out.k = m_K;
                out.lead = m_Lead;
            }
            else {
                m_CanHold = false;
            }
            return out;
        }
        count(0.0);
        const double span = static_cast<double>(pts90 - m_MovePts);
        if (!m_Broken && m_MovePts >= 0 && pts90 >= 0 && m_Run <= kStopRun && span > 0.0 && span < 45000.0) {
            m_Span[m_Next] = span;
            m_Runs[m_Next] = m_Run;
            m_Next = (m_Next + 1) % kWin;
            m_N = std::min(m_N + 1, kWin);
        }
        const double period = this->period();
        m_K = period > 0.0 && slot90 > 0.0 ? static_cast<float>(std::clamp(slot90 / period, 0.125, 0.5)) : 0.5f;
        if (m_N >= kLearn) {
            const double limit = std::max(2.2 * slot90, kSlow90);
            m_Slow = period > (m_Slow ? 0.92 * limit : limit);
        }
        m_Lead = leadOf(pts90, period);
        m_MovePts = pts90;
        m_MoveAt = at;
        m_Run = 0;
        m_Broken = !haveNo;
        m_CanHold = true;
        out.draw = !m_Slow;
        out.k = m_K;
        out.lead = out.draw ? m_Lead : 0.0f;
        return out;
    }
    bool slow() const { return m_Slow; }
    // 內容比主機慢，中間規律夾著重複的影像。這時主機的時戳忽快忽慢（最多差兩格），時間軸要改用主機的節拍，見 stamp()。
    // 看最近約 2 秒有多少張是重複的（66 送 72 是 8％）：遊戲每秒一百多張、偶爾重複一張時原本也算，接下來 24 張真的影像全被往前推到上限，補的那幾格也
    // 頂到上限、彼此一樣，等於沒有補（12-27 用 Remnant II 實測錄到）
    bool repeats() const { return m_N >= kLearn && maxRun() > 0 && m_Under; }
    // 給時間軸的時戳（每張都要叫，在 onFrame 之前）。每張新內容都到得了時用主機的時戳；有重複時用主機的節拍（每張固定兩格），
    // 內容和節拍差多少由 Plan::lead 補上。逐張累加：直接用幀號乘格長的話，格長微調一點就會跳好幾格。
    // 回傳 -1＝剛換一種，這一張不要和上一張比
    int64_t stamp(int64_t pts90, bool haveNo, uint32_t no, double slot90)
    {
        const uint32_t gap = no - m_TickNo;
        if (!haveNo || slot90 <= 1.0 || !m_HaveTick || gap == 0 || gap > 72) {
            m_Tick = 0.0;
            m_AgeN = m_AgeNext = 0;
        }
        else {
            m_Tick += gap * 2.0 * slot90;
        }
        m_HaveTick = haveNo && slot90 > 1.0;
        m_TickNo = no;
        const bool ticks = repeats() && m_HaveTick;
        const bool switched = ticks != m_Ticks;
        m_Ticks = ticks;
        return switched ? -1 : ticks ? static_cast<int64_t>(std::llround(m_Tick)) : pts90;
    }
    double period() const  // 內容的週期（90 kHz；0＝還不知道）
    {
        double sum = 0.0;
        for (int i = 0; i < m_N; i++) {
            sum += m_Span[(m_Next - 1 - i + kWin) % kWin];
        }
        return m_N > 0 ? sum / m_N : 0.0;
    }

private:
    static constexpr int kWin = 24;
    static constexpr int kLearn = 3;
    static constexpr int kStopRun = 6;
    static constexpr int kRepWin = 144;
    static constexpr double kSlow90 = 2070.0;  // 23 ms（約 43 fps）

    // 重複的影像佔幾成（最近約 kRepWin 張）。兩個門檻隔開才不會來回換
    void count(double repeated)
    {
        m_RepN = std::min(m_RepN + 1, kRepWin);
        m_Rep = m_RepN == 1 ? repeated : m_Rep + (repeated - m_Rep) / m_RepN;
        m_Under = m_Under ? m_Rep > 0.045 : m_Rep > 0.065 && m_Rep * m_RepN > 3.5;  // 至少看過四張重複，才不會被開頭的一兩張帶走
    }

    // 主機在節拍上送出這一張時，內容已經過了幾個週期。時鐘的差不知道，拿最近最小的當 0（取第三小，免得被一張怪的帶走）
    float leadOf(int64_t pts90, double period)
    {
        if (!m_HaveTick || pts90 < 0) {
            return 0.0f;
        }
        const double age = m_Tick - static_cast<double>(pts90);
        m_Age[m_AgeNext] = age;
        m_AgeNext = (m_AgeNext + 1) % kAges;
        m_AgeN = std::min(m_AgeN + 1, kAges);
        if (!m_Ticks || m_AgeN < 12 || period <= 0.0) {
            return 0.0f;
        }
        double low[kAges];
        std::copy(m_Age, m_Age + m_AgeN, low);
        std::nth_element(low, low + 2, low + m_AgeN);
        return static_cast<float>(std::clamp((age - low[2]) / period, 0.0, 0.9));
    }

    int maxRun() const
    {
        int r = 0;
        for (int i = 0; i < m_N; i++) {
            r = std::max(r, m_Runs[(m_Next - 1 - i + kWin) % kWin]);
        }
        return r;
    }

    double m_Span[kWin] = {};
    int m_Runs[kWin] = {};
    int m_N = 0, m_Next = 0, m_Run = 0;
    int64_t m_MovePts = -1, m_MoveAt = 0;
    uint32_t m_No = 0;
    static constexpr int kAges = 32;
    double m_Age[kAges] = {};
    int m_AgeN = 0, m_AgeNext = 0;
    double m_Tick = 0.0;
    uint32_t m_TickNo = 0;
    float m_Lead = 0.0f;
    double m_Rep = 0.0;
    int m_RepN = 0;
    bool m_Ticks = false, m_HaveTick = false, m_Under = false;
    bool m_HaveNo = false, m_Broken = true, m_CanHold = false, m_Slow = false;
    float m_K = 0.5f;
};

}  // namespace xrflat
