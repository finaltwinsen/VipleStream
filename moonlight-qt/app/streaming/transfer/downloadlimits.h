/**
 * @file streaming/transfer/downloadlimits.h
 * @brief §REVIEW-1224 S3-9：收主機送來的檔時的上限（純邏輯，不依賴 Qt）。
 *
 * 檔案大小是主機宣告的，所以要看兩件事：收到的不能比宣告的多；磁碟也不能被寫滿，宣告得再大都一樣。
 * Android 的 transfer/DownloadLimits.java 是同一套規則，改一邊要改另一邊。單元測試：moonlight-qt/tests/xfer_download/。
 */
#pragma once

#include <algorithm>
#include <cstdint>

namespace DownloadLimits {

/// 輪詢、分段上傳這些端點的回應：正常的不到 1 KB
constexpr std::int64_t kMaxReplyBytes = 1024 * 1024;
/// 收完之後磁碟要剩這麼多，但最多留可用空間的一半：空間快滿的裝置照樣收得到小檔（host 收檔也是這個想法）
constexpr std::uint64_t kKeepFreeBytes = 1024ull * 1024 * 1024;
/// 每寫這麼多就重看一次剩餘空間（同時有別的程式在寫）
constexpr std::uint64_t kSpaceCheckStep = 64ull * 1024 * 1024;

/// 命令裡的 size（JSON 數字）。沒帶、負數、不是數字都當 0
inline std::uint64_t declaredSize(double v)
{
    if (!(v > 0)) {
        return 0;
    }
    constexpr double kMax = 9007199254740992.0;  // 2^53，double 能精確表示的上限
    return static_cast<std::uint64_t>(std::min(v, kMax));
}

class Guard {
public:
    explicit Guard(std::uint64_t declared = 0) : m_Declared(declared) {}

    /// 接下來要寫 n 位元組（開始前先用 0 問一次）。回 nullptr＝可以寫，否則是中止的原因。
    /// freeSpace()：可用空間的位元組數，負的＝查不到，這一項就不看
    template <class FreeSpace>
    const char* next(std::uint64_t n, FreeSpace&& freeSpace)
    {
        if (n > m_Declared - m_Done) {
            return "size_mismatch";
        }
        if (m_Done >= m_NextSpaceCheck) {
            m_NextSpaceCheck = m_Done + kSpaceCheckStep;
            const std::int64_t avail = freeSpace();
            const std::uint64_t left = m_Declared - m_Done;
            if (avail >= 0) {
                const std::uint64_t a = static_cast<std::uint64_t>(avail);
                if (a < left || a - left < std::min(kKeepFreeBytes, a / 2)) {
                    return "no_space";
                }
            }
        }
        m_Done += n;
        return nullptr;
    }

    /// 收完了。回 nullptr＝大小對得上。宣告 0 就是空的檔，收到任何東西都不對
    const char* finish() const { return m_Done == m_Declared ? nullptr : "size_mismatch"; }

    std::uint64_t done() const { return m_Done; }

    /// 進度，0～20（每 5% 一格）；-1＝空的檔，沒有進度
    int bucket() const
    {
        return m_Declared == 0 ? -1 : static_cast<int>(m_Done * 20 / m_Declared);
    }

private:
    std::uint64_t m_Declared;
    std::uint64_t m_Done = 0;  // 不會超過 m_Declared
    std::uint64_t m_NextSpaceCheck = 0;
};

}  // namespace DownloadLimits
