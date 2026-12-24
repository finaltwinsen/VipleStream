// VIPLE §REVIEW-1224 S3-4：位址查詢重送的排程（純計算，不依賴 Qt／網路；測試直接 include）。
#ifndef QMDNSENGINE_RESOLVER_RETRY_H
#define QMDNSENGINE_RESOLVER_RETRY_H

namespace QMdnsEngine
{
namespace ResolverRetry
{

// 初始查詢之外最多再重送 4 次：1、2、4、8 秒，總共約 15 秒。
constexpr int maxRetries = 4;
constexpr int initialDelayMs = 1000;
constexpr int maxDelayMs = 8000;

inline int delayMs(int retryIndex)
{
    int delay = initialDelayMs;
    for (int i = 0; i < retryIndex && delay < maxDelayMs; ++i) {
        delay *= 2;
    }
    return delay < maxDelayMs ? delay : maxDelayMs;
}

}
}

#endif // QMDNSENGINE_RESOLVER_RETRY_H
