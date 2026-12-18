/**
 * @file streaming/transfer/chunkuploadplan.h
 * @brief §XFER-CHUNK：client → host 分段上傳的決策（純邏輯、不依賴 Qt）。
 *
 * 協定在 server 的 Sunshine/src/xfer_chunk.h。這裡決定：
 *   - 要不要分段：server 在 pick_upload 命令帶 chunk_size 才分段，沒帶（舊 server）照舊整檔 POST /transfer/blob；
 *   - 下一段從哪裡、送多長；server 回 200／409 offset_mismatch 時接著從哪裡送；
 *   - 網路錯誤（連線斷、逾時）與 409 busy 要不要重試、等多久；連續失敗太多次才放棄。
 * Android 的 ChunkUploadPlan.java 是同一套規則，改一邊要改另一邊。
 * 單元測試：moonlight-qt/tests/xfer_chunk_policy/。
 */
#pragma once

#include <algorithm>
#include <cmath>
#include <cstdint>

namespace ChunkUpload {

constexpr std::uint64_t kMinSegment = 64ULL * 1024;
constexpr std::uint64_t kMaxSegment = 16ULL * 1024 * 1024;  ///< server 的單段上限（xfer_chunk::k_max_segment_bytes）
/// 連續失敗幾次就放棄（成功一段就歸零）。退避 1、2、4、8、8、8 秒，合計約 31 秒，在 server 的閒置上限（120 秒）內
constexpr int kMaxConsecutiveRetries = 6;
/// 409 offset_mismatch 最多接受幾次（正常一次斷線只會有一次；一直對不上＝兩邊有問題，不要無限循環）
constexpr int kMaxResyncs = 64;
/// 一段的閒置逾時（毫秒）：這段時間內沒有任何位元組進出就當連線斷了、重試這一段
constexpr int kSegmentIdleTimeoutMs = 60000;

/// server 宣告的段大小 → 這次要用的段大小；0＝不分段（server 沒宣告）
inline std::uint64_t segmentSizeFromCommand(double announced)
{
    if (!(announced > 0) || std::isnan(announced)) {
        return 0;
    }
    if (announced < static_cast<double>(kMinSegment)) {
        return kMinSegment;
    }
    if (announced > static_cast<double>(kMaxSegment)) {
        return kMaxSegment;
    }
    return static_cast<std::uint64_t>(announced);
}

enum class Action {
    SendNext,    ///< 送下一段（offset()／nextLength()）
    Finish,      ///< 全部送完：POST /transfer/chunk/finish
    RetryAfter,  ///< 等 delayMs 後重送目前這一段
    Fail,        ///< 放棄
};

struct Step {
    Action action = Action::Fail;
    int delayMs = 0;
    const char *reason = "";  ///< Fail 時的原因（回報 server、寫 log）
};

/// 已知總長的分段上傳（Qt：本機檔案一定知道大小）
class Plan {
public:
    Plan(std::uint64_t total, std::uint64_t segment)
        : m_total(total), m_segment(segment > 0 ? segment : kMinSegment) {}

    std::uint64_t total() const { return m_total; }
    std::uint64_t offset() const { return m_offset; }
    int segmentsSent() const { return m_segments; }
    int retries() const { return m_totalRetries; }
    int resyncs() const { return m_resyncs; }

    /// 下一段的長度（零位元組的檔第一段是 0：要送一個空段讓 server 決定檔名）
    std::uint64_t nextLength() const { return std::min(m_segment, m_total - std::min(m_offset, m_total)); }

    /// 一開始要做什麼（一律先送第一段，即使檔案是空的）
    Step start() const { return {Action::SendNext, 0, ""}; }

    /// 200 {"ok":true,"next":N}：server 收完整段才回 200，N 一定是 offset＋這段長度；不是就是兩邊不同步，不猜
    Step onAccepted(std::uint64_t serverNext, std::uint64_t sentLength)
    {
        if (serverNext != m_offset + sentLength || serverNext > m_total) {
            return {Action::Fail, 0, "bad_next"};
        }
        m_offset = serverNext;
        m_consecutiveFailures = 0;
        ++m_segments;
        return afterProgress();
    }

    /// 409 {"error":"offset_mismatch","next":N}：server 已經有 N 位元組（例如上一段的回應掉了、或寫到一半斷線）
    Step onOffsetMismatch(std::uint64_t serverNext)
    {
        if (serverNext > m_total) {
            return {Action::Fail, 0, "bad_next"};
        }
        if (++m_resyncs > kMaxResyncs) {
            return {Action::Fail, 0, "resync_loop"};
        }
        m_offset = serverNext;
        return afterProgress();
    }

    /// 連線斷了、逾時、409 busy：退避後重送這一段（收尾請求也一樣：server 的收尾可以重送，成功過的會照樣回成功）
    Step onTransientError()
    {
        if (++m_consecutiveFailures > kMaxConsecutiveRetries) {
            return {Action::Fail, 0, "upload_failed"};
        }
        ++m_totalRetries;
        const int shift = std::min(m_consecutiveFailures - 1, 3);
        return {Action::RetryAfter, 1000 << shift, ""};
    }

private:
    Step afterProgress() const
    {
        if (m_offset >= m_total) {
            return {Action::Finish, 0, ""};
        }
        return {Action::SendNext, 0, ""};
    }

    std::uint64_t m_total;
    std::uint64_t m_segment;
    std::uint64_t m_offset = 0;
    int m_segments = 0;
    int m_consecutiveFailures = 0;
    int m_totalRetries = 0;
    int m_resyncs = 0;
};

/// HTTP 回應怎麼歸類（status＝0 表示沒有 HTTP 回應：連線失敗、逾時）
enum class Reply {
    Accepted,        ///< 200
    OffsetMismatch,  ///< 409 offset_mismatch（要帶 next）
    Transient,       ///< 沒有回應、409 busy
    Fatal,           ///< 其他：server 已經自己收掉這一筆（取消、長度不符、磁碟滿、寫入失敗…）
};

inline Reply classify(int httpStatus, bool errorIsOffsetMismatch, bool errorIsBusy)
{
    if (httpStatus == 200) {
        return Reply::Accepted;
    }
    if (httpStatus == 0) {
        return Reply::Transient;
    }
    if (httpStatus == 409 && errorIsOffsetMismatch) {
        return Reply::OffsetMismatch;
    }
    if (httpStatus == 409 && errorIsBusy) {
        return Reply::Transient;
    }
    return Reply::Fatal;
}

}  // namespace ChunkUpload
