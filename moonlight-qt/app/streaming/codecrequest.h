/**
 * @file streaming/codecrequest.h
 * @brief §CODEC-LOG（2026-12-19）：使用者指定的影像編碼（設定頁的「影像編碼」或 --video-codec）有沒有被換掉。
 *        只給 log 用，不參與選擇。純邏輯（只靠 Limelight.h），單元測試在 tests/codec_request/。
 *
 * 背景：指定 AV1 連到編不出 AV1 的主機時，client 會安靜地改送 HEVC（選擇邏輯是對的：寧可退 HEVC 也不要連不上），
 * 但 log 裡沒有一行說明，事後只看得到「Video stream is …(format 0x100)」，要自己對格式碼才知道不是 AV1。
 */
#pragma once

#include <Limelight.h>

namespace CodecRequest {

// 使用者指定的編碼；Auto＝沒有指定（自動選的結果不算「被換掉」）
enum class Family {
    Auto,
    H264,
    Hevc,
    Av1,
    PyroWave,
};

// 這個編碼涵蓋的 VIDEO_FORMAT_* 位元；Auto 回 0
inline int familyMask(Family f)
{
    switch (f) {
    case Family::H264:
        return VIDEO_FORMAT_MASK_H264;
    case Family::Hevc:
        return VIDEO_FORMAT_MASK_H265;
    case Family::Av1:
        return VIDEO_FORMAT_MASK_AV1;
    case Family::PyroWave:
        return VIDEO_FORMAT_MASK_PYROWAVE;
    case Family::Auto:
        break;
    }
    return 0;
}

inline const char* familyName(Family f)
{
    switch (f) {
    case Family::H264:
        return "H.264";
    case Family::Hevc:
        return "HEVC";
    case Family::Av1:
        return "AV1";
    case Family::PyroWave:
        return "PyroWave";
    case Family::Auto:
        break;
    }
    return "Auto";
}

// 單一 VIDEO_FORMAT_* 屬於哪一種編碼（log 用的名稱）
inline const char* formatName(int videoFormat)
{
    if (videoFormat & VIDEO_FORMAT_MASK_H264) {
        return "H.264";
    }
    if (videoFormat & VIDEO_FORMAT_MASK_H265) {
        return "HEVC";
    }
    if (videoFormat & VIDEO_FORMAT_MASK_AV1) {
        return "AV1";
    }
    if (videoFormat & VIDEO_FORMAT_MASK_PYROWAVE) {
        return "PyroWave";
    }
    return "unknown";
}

// 使用者有指定，而這一場的格式不屬於那一種編碼
inline bool replaced(Family requested, int videoFormat)
{
    return requested != Family::Auto && (videoFormat & familyMask(requested)) == 0;
}

}  // namespace CodecRequest
