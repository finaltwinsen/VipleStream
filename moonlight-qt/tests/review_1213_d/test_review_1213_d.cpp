// §REVIEW-1213 批次 D 的單元測試（純邏輯，不依賴 Qt／SDL／OpenXR）：
//   H22／M6／M7  backend/relaywsframe.h（WS 訊框跨呼叫累積、64 位元長度、明文 ws:// 政策）
//   H26          streaming/xr/xrposeguard.h（頭部姿態有效性）
// 用 MSVC 直接編（見同目錄 run_tests.ps1）：
//   pwsh moonlight-qt\tests\review_1213_d\run_tests.ps1
#include "../../app/backend/relaywsframe.h"
#include "../../app/streaming/xr/xrposeguard.h"

#include <cstdio>
#include <limits>
#include <string>

static int g_failures = 0;
static int g_checks = 0;

#define CHECK(cond) do { \
    g_checks++; \
    if (!(cond)) { \
        printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); \
        g_failures++; \
    } \
} while (0)

// server→client 的訊框（不遮罩）
static std::string serverFrame(const std::string& payload, uint8_t opcode = 0x1)
{
    std::string f;
    f.push_back(static_cast<char>(0x80 | opcode));
    const uint64_t len = payload.size();
    if (len < 126) {
        f.push_back(static_cast<char>(len));
    }
    else if (len < 65536) {
        f.push_back(static_cast<char>(126));
        f.push_back(static_cast<char>((len >> 8) & 0xFF));
        f.push_back(static_cast<char>(len & 0xFF));
    }
    else {
        f.push_back(static_cast<char>(127));
        for (int i = 7; i >= 0; i--) {
            f.push_back(static_cast<char>((len >> (i * 8)) & 0xFF));
        }
    }
    f += payload;
    return f;
}

static void testDecoderBasics()
{
    using namespace RelayWs;
    FrameDecoder d;
    Frame f;
    CHECK(d.next(&f) == Status::NeedMore);

    // 一個完整訊框
    const std::string a = serverFrame("hello");
    d.feed(a.data(), a.size());
    CHECK(d.next(&f) == Status::Frame);
    CHECK(f.opcode == 0x1 && f.payload == "hello");
    CHECK(d.next(&f) == Status::NeedMore);
    CHECK(d.buffered() == 0);

    // 一次餵兩個，逐個交出
    const std::string two = serverFrame("one") + serverFrame("two", 0x2);
    d.feed(two.data(), two.size());
    CHECK(d.next(&f) == Status::Frame && f.payload == "one");
    CHECK(d.next(&f) == Status::Frame && f.payload == "two" && f.opcode == 0x2);
    CHECK(d.next(&f) == Status::NeedMore);
}

// H22：每次只給一個位元組（模擬讀到一半逾時），之後的訊框不可錯位
static void testDecoderByteByByte()
{
    using namespace RelayWs;
    std::string big(300, 'x');
    for (size_t i = 0; i < big.size(); i++) {
        big[i] = static_cast<char>('a' + (i % 26));
    }
    const std::string stream = serverFrame("first") + serverFrame(big, 0x2) + serverFrame("third");
    FrameDecoder d;
    Frame f;
    int got = 0;
    std::string seen[3];
    for (size_t i = 0; i < stream.size(); i++) {
        d.feed(&stream[i], 1);
        Status st;
        while ((st = d.next(&f)) == Status::Frame) {
            if (got < 3) {
                seen[got] = f.payload;
            }
            got++;
        }
        CHECK(st == Status::NeedMore);
    }
    CHECK(got == 3);
    CHECK(seen[0] == "first");
    CHECK(seen[1] == big);
    CHECK(seen[2] == "third");
}

// M6：len＝127 的長度欄位只到一半時不可越界、不可錯位
static void testDecoder64BitLength()
{
    using namespace RelayWs;
    const std::string payload(70000, 'q');
    const std::string fr = serverFrame(payload, 0x2);
    CHECK((static_cast<unsigned char>(fr[1]) & 0x7F) == 127);
    FrameDecoder d;
    Frame f;
    d.feed(fr.data(), 5);  // 2 位元組標頭＋3 位元組長度
    CHECK(d.next(&f) == Status::NeedMore);
    d.feed(fr.data() + 5, 5);  // 長度欄位齊了，內容還沒到
    CHECK(d.next(&f) == Status::NeedMore);
    d.feed(fr.data() + 10, fr.size() - 10);
    CHECK(d.next(&f) == Status::Frame);
    CHECK(f.payload.size() == 70000 && f.payload == payload);

    // 超過上限：協定錯誤（不是等更多資料）
    FrameDecoder small(1024);
    const std::string over = serverFrame(std::string(2000, 'z'));
    small.feed(over.data(), 4);
    CHECK(small.next(&f) == Status::Error);

    // 64 位元長度的最高位元非 0
    std::string bad;
    bad.push_back(static_cast<char>(0x82));
    bad.push_back(static_cast<char>(127));
    bad.push_back(static_cast<char>(0x80));
    for (int i = 0; i < 7; i++) {
        bad.push_back(0);
    }
    FrameDecoder d2;
    d2.feed(bad.data(), bad.size());
    CHECK(d2.next(&f) == Status::Error);
}

// client 端編碼（遮罩）→ 解碼回原文；≥ 65536 用 64 位元長度
static void testEncoderRoundTrip()
{
    using namespace RelayWs;
    const uint8_t mask[4] = {0x12, 0x34, 0x56, 0x78};
    for (size_t len : {size_t(0), size_t(5), size_t(125), size_t(126), size_t(65535), size_t(65536), size_t(100000)}) {
        std::string payload(len, '\0');
        for (size_t i = 0; i < len; i++) {
            payload[i] = static_cast<char>(i * 7 + 3);
        }
        const std::string fr = encodeClientFrame(payload, mask);
        const unsigned char b1 = static_cast<unsigned char>(fr[1]);
        CHECK((b1 & 0x80) != 0);  // 有遮罩
        if (len >= 65536) {
            CHECK((b1 & 0x7F) == 127);
        }
        else if (len >= 126) {
            CHECK((b1 & 0x7F) == 126);
        }
        FrameDecoder d(1u << 20);
        d.feed(fr.data(), fr.size());
        Frame f;
        CHECK(d.next(&f) == Status::Frame);
        CHECK(f.payload == payload);
        CHECK(d.buffered() == 0);
    }
}

// M7：明文 ws:// 的位址政策
static void testPlainWsPolicy()
{
    using RelayWs::plainWsAllowed;
    CHECK(plainWsAllowed("localhost"));
    CHECK(plainWsAllowed("LOCALHOST"));
    CHECK(plainWsAllowed("127.0.0.1"));
    CHECK(plainWsAllowed("::1"));
    CHECK(plainWsAllowed("[::1]"));
    CHECK(plainWsAllowed("10.1.2.3"));
    CHECK(plainWsAllowed("172.16.0.1"));
    CHECK(plainWsAllowed("172.31.255.255"));
    CHECK(!plainWsAllowed("172.32.0.1"));
    CHECK(plainWsAllowed("192.168.1.20"));
    CHECK(plainWsAllowed("169.254.10.1"));
    CHECK(plainWsAllowed("100.64.0.1"));
    CHECK(plainWsAllowed("100.127.255.254"));
    CHECK(!plainWsAllowed("100.128.0.1"));
    CHECK(plainWsAllowed("fe80::1"));
    CHECK(plainWsAllowed("fd12:3456::1"));
    CHECK(!plainWsAllowed("2001:db8::1"));
    CHECK(!plainWsAllowed("203.0.113.5"));
    CHECK(!plainWsAllowed("8.8.8.8"));
    CHECK(!plainWsAllowed("relay.example.com"));
    CHECK(!plainWsAllowed("192.168.1.1.example.com"));
    CHECK(!plainWsAllowed("192.168.1"));
    CHECK(!plainWsAllowed("192.168.1.1.5"));
    CHECK(!plainWsAllowed("192.168.1.256"));
    CHECK(!plainWsAllowed("1921.168.1.1"));
    CHECK(!plainWsAllowed(""));
    // §REVIEW-1215 R092：前導零一律拒收（有的解析器當八進位），單獨一個 0 照常
    CHECK(!plainWsAllowed("010.0.0.1"));
    CHECK(!plainWsAllowed("172.016.0.1"));
    CHECK(!plainWsAllowed("192.168.01.1"));
    CHECK(plainWsAllowed("10.0.0.1"));
}

// H26：頭部姿態
static void testHmdPoseGuard()
{
    using XrPoseGuard::hmdPoseUsable;
    const float pos[3] = {0.1f, 1.6f, -0.2f};
    const float rot[4] = {0.0f, 0.0f, 0.0f, 1.0f};
    CHECK(hmdPoseUsable(true, true, pos, rot));
    CHECK(!hmdPoseUsable(true, false, pos, rot));  // 只有方向（頭盔拿下）
    CHECK(!hmdPoseUsable(false, true, pos, rot));
    const float zeroPos[3] = {0.0f, 0.0f, 0.0f};
    const float zeroRot[4] = {0.0f, 0.0f, 0.0f, 0.0f};
    CHECK(!hmdPoseUsable(true, true, zeroPos, zeroRot));  // 全零
    CHECK(!hmdPoseUsable(true, true, pos, zeroRot));      // 四元數長度 0
    CHECK(hmdPoseUsable(true, true, zeroPos, rot));       // 位置剛好在原點、方向合法：可以用
    const float nan = std::numeric_limits<float>::quiet_NaN();
    const float inf = std::numeric_limits<float>::infinity();
    const float nanPos[3] = {nan, 1.0f, 0.0f};
    const float infRot[4] = {0.0f, inf, 0.0f, 1.0f};
    CHECK(!hmdPoseUsable(true, true, nanPos, rot));
    CHECK(!hmdPoseUsable(true, true, pos, infRot));
}

int main()
{
    testDecoderBasics();
    testDecoderByteByByte();
    testDecoder64BitLength();
    testEncoderRoundTrip();
    testPlainWsPolicy();
    testHmdPoseGuard();
    printf("%d checks, %d failures\n", g_checks, g_failures);
    return g_failures == 0 ? 0 : 1;
}
