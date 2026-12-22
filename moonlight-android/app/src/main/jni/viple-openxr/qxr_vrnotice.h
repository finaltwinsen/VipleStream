#pragma once

// §VR-PADMODE／§VR-DUALGPU／§VR-DXVK／§VR-STEAM-BUSY：S2C NOTICE（0x0A）的純解析與去重。
// 不依賴 Android 或 JNI，moonlight-qt/tests/vr_notice 用主機 g++ 測。

#include <cstdint>

namespace qxr_vrnotice {

struct Fields {
    uint8_t code = 0;
    uint8_t reason = 0;
    bool hasReason = false;
};

// payload 是 TLV 的內容（不含 type/len）。只有 {code} 是合法格式，reason 省略時為 0；
// 0 byte 或 pointer 為空就回 false，呼叫端不可再讀 payload。
inline bool parse(const uint8_t* payload, int len, Fields* out)
{
    if (payload == nullptr || out == nullptr || len < 1) {
        return false;
    }
    out->code = payload[0];
    out->reason = len >= 2 ? payload[1] : 0;
    out->hasReason = len >= 2;
    return true;
}

// reliable 重傳會送一模一樣的 code＋reason，同一則只提示一次。
// 只有 code 相同而 reason 不同（例如 NOTICE 10 從準備變成更新、NOTICE 6 換了原因）是新訊息。
class Deduper {
public:
    Deduper() = default;

    bool accept(const Fields& f)
    {
        if (seen && f.code == lastCode && f.reason == lastReason) {
            return false;
        }
        seen = true;
        lastCode = f.code;
        lastReason = f.reason;
        return true;
    }

    // 新的一場從頭算。
    void reset()
    {
        seen = false;
    }

private:
    bool seen = false;
    uint8_t lastCode = 0;
    uint8_t lastReason = 0;
};

}  // namespace qxr_vrnotice
