// VipleStream 2.0 §VR-AV1-LOSS（2026-12-04）：「恢復之後 decoder 有沒有真的出畫面」的純邏輯單元測試
// （不連 Qt、不連 OpenXR、不連 common-c）。建置與執行見 build.sh。
//
// 模型：decoder 是一個先進先出的佇列，每張送進去的幀不是「出來」就是「被吞」。被吞的幀要等到它後面有一張出來，
// 配對的程式才會發現（和 FFmpegVideoDecoder::vrPairDecodedFrame 用 pts 比對的時機相同）。
#include "streaming/vr/vrdecodeverify.h"

#include <cstdio>
#include <deque>
#include <vector>

using Action = VrDecodeVerify::Action;

static int g_Fail = 0;
#define CHECK(cond, ...)                                                   \
    do {                                                                   \
        if (!(cond)) {                                                     \
            g_Fail++;                                                      \
            std::printf("FAIL %s:%d %s | ", __FILE__, __LINE__, #cond);    \
            std::printf(__VA_ARGS__);                                      \
            std::printf("\n");                                             \
        }                                                                  \
    } while (0)

namespace {

struct Event {
    Action action;
    uint32_t first;
    uint32_t last;
};

// 把 VrDecodeVerify 接上一個假的 decoder，記下每一次要求的動作
class Rig {
public:
    VrDecodeVerify v;
    std::vector<Event> events;

    // 送一張進 decoder。swallow＝這一張永遠不會出來；delay＝decoder 固定落後幾張才輸出（0＝馬上）
    void submit(uint32_t frame, bool recoveryPoint, bool swallow, unsigned delay = 0) {
        uint32_t a = 0, b = 0;
        const Action act = v.onSubmit(frame, recoveryPoint, &a, &b);
        if (act != Action::None) {
            events.push_back({act, a, b});
        }
        m_Queue.push_back({frame, swallow});
        drain(delay);
    }

    // 連續送 [first, last]，全部正常輸出
    void run(uint32_t first, uint32_t last, unsigned delay = 0) {
        for (uint32_t f = first; f != last + 1; f++) {
            submit(f, false, false, delay);
        }
    }

    void flush() {
        drain(0);
    }

    int count(Action a) const {
        int n = 0;
        for (const Event& e : events) {
            n += (e.action == a);
        }
        return n;
    }

private:
    struct Item {
        uint32_t frame;
        bool swallow;
    };

    // 佇列裡超過 delay 張的部分往外送：找到下一張會輸出的幀，它前面被吞的那些這時才被發現
    void drain(unsigned delay) {
        while (m_Queue.size() > delay) {
            size_t i = 0;
            while (i < m_Queue.size() && m_Queue[i].swallow) {
                i++;
            }
            if (i >= m_Queue.size()) {
                return;  // 全是被吞的：沒有輸出，配對的程式什麼都不知道
            }
            if (i > 0) {
                uint32_t a = 0, b = 0;
                const Action act = v.onSwallowed(m_Queue[0].frame, m_Queue[i - 1].frame, &a, &b);
                if (act != Action::None) {
                    events.push_back({act, a, b});
                }
            }
            v.onDecoded(m_Queue[i].frame);
            m_Queue.erase(m_Queue.begin(), m_Queue.begin() + (long)i + 1);
        }
    }

    std::deque<Item> m_Queue;
};

}  // namespace

int main()
{
    // 1. 正常串流：什麼都不做
    {
        Rig r;
        r.submit(0, true, false);
        r.run(1, 2000);
        CHECK(r.events.empty(), "normal stream asked for %zu actions", r.events.size());
        CHECK(r.v.stats().swallowed == 0 && r.v.covered(), "swallowed=%u", r.v.stats().swallowed);
    }

    // 2. HEVC 的正常恢復：丟一張 → 下一張被吞（預期內）→ intra refresh 波 → 之後正常
    {
        Rig r;
        r.submit(0, true, false);
        r.run(1, 99);
        // 第 100 張在網路上丟了：沒有送進 decoder
        r.submit(101, false, true);   // 缺參考，被吞
        r.run(102, 108);              // 波裡的幀照常出來
        r.submit(109, true, false);   // 波的最後一張（REFRESH_DONE）
        r.run(110, 500);
        CHECK(r.events.empty(), "HEVC recovery asked for %zu actions", r.events.size());
        CHECK(r.v.stats().swallowed == 1 && r.v.stats().unexpected == 0, "swallowed=%u unexpected=%u",
              r.v.stats().swallowed, r.v.stats().unexpected);
    }

    // 3. 12-03 的情況：波送完了（狀態機記成恢復），decoder 還在吞一部分的幀
    {
        Rig r;
        r.submit(0, true, false);
        r.run(1, 99);
        for (uint32_t f = 101; f <= 108; f++) {
            r.submit(f, false, (f % 2) == 0);
        }
        r.submit(109, true, false);   // 波的最後一張有出來（拳擊那一場）
        CHECK(r.events.empty(), "before the recovery point: %zu actions", r.events.size());
        r.submit(110, false, false);
        r.submit(111, false, true);   // 恢復點之後還被吞
        r.submit(112, false, false);  // 這一張出來時才發現 111 被吞
        CHECK(r.events.size() == 1 && r.events[0].action == Action::ReportLoss, "events=%zu", r.events.size());
        CHECK(r.events.size() == 1 && r.events[0].first == 111 && r.events[0].last == 111, "range %u..%u",
              r.events.empty() ? 0 : r.events[0].first, r.events.empty() ? 0 : r.events[0].last);
        // 同一個恢復點只回報一次：之後繼續吞也不再報，等 host 的下一個恢復點
        for (uint32_t f = 113; f <= 140; f++) {
            r.submit(f, false, (f % 3) == 0);
        }
        CHECK(r.events.size() == 1, "kept reporting while waiting: %zu", r.events.size());
        // host 回應了一張 IDR（沒有停送，幀號連續）：之後正常
        r.submit(141, true, false);
        r.run(142, 400);
        CHECK(r.events.size() == 1, "after the IDR: %zu", r.events.size());
        CHECK(r.v.strikes() == 0, "strikes not cleared after a clean run: %d", r.v.strikes());
    }

    // 4. 恢復點那一張自己被吞（桌球那一場：帶 REFRESH_DONE 的幀沒有出來）
    {
        Rig r;
        r.submit(0, true, false);
        r.run(1, 99);
        r.submit(101, false, true);
        r.run(102, 108);
        r.submit(109, true, true);    // 恢復點被吞
        r.submit(110, false, false);  // 發現 109 被吞
        CHECK(r.events.size() == 1 && r.events[0].action == Action::ReportLoss && r.events[0].first == 109 &&
              r.events[0].last == 109, "events=%zu", r.events.size());
    }

    // 5. 離線重放看到的情況：恢復點之後一張都不出來（配對的程式沒有任何輸出可以比）
    {
        Rig r;
        r.submit(0, true, false);
        r.run(1, 99);
        r.submit(101, false, true);
        for (uint32_t f = 102; f <= 108; f++) {
            r.submit(f, false, true);
        }
        r.submit(109, true, true);
        uint32_t f = 110;
        while (r.events.empty() && f < 200) {
            r.submit(f++, false, true);
        }
        CHECK(r.events.size() == 1 && r.events[0].action == Action::ReportLoss, "no stall report (events=%zu)", r.events.size());
        // 恢復點算第 1 張，第 kStallFrames 張送進去時回報
        CHECK(f - 1 == 109 + VrDecodeVerify::kStallFrames - 1, "stall reported at f=%u", f - 1);
        CHECK(!r.events.empty() && r.events[0].first == 109 && r.events[0].last == f - 1, "stall range %u..%u",
              r.events.empty() ? 0 : r.events[0].first, r.events.empty() ? 0 : r.events[0].last);
        CHECK(r.v.stats().stalls == 1, "stalls=%u", r.v.stats().stalls);
        // host 給了 IDR，decoder 恢復輸出：先前沒出來的那些這時才被算成吞掉，不能再報
        r.submit(f, true, false);
        r.run(f + 1, f + 300);
        CHECK(r.events.size() == 1, "after the IDR: %zu", r.events.size());
    }

    // 6. 連續三個恢復點都救不回來：第三次直接要 IDR
    {
        Rig r;
        r.submit(0, true, false);
        r.run(1, 50);
        uint32_t f = 51;
        for (int round = 0; round < 3; round++) {
            r.submit(f++, false, true);   // 恢復點之後被吞
            r.submit(f++, false, false);  // 發現
            r.submit(f++, true, false);   // host 的下一個恢復點（intra refresh 波的最後一張）
            r.submit(f++, false, false);
        }
        CHECK(r.events.size() == 3, "events=%zu", r.events.size());
        CHECK(r.count(Action::ReportLoss) == 2 && r.count(Action::RequestIdr) == 1, "loss=%d idr=%d",
              r.count(Action::ReportLoss), r.count(Action::RequestIdr));
        CHECK(r.events.size() == 3 && r.events[2].action == Action::RequestIdr, "third action is not the IDR request");
        CHECK(r.v.stats().lossReports == 2 && r.v.stats().idrRequests == 1, "stats loss=%u idr=%u",
              r.v.stats().lossReports, r.v.stats().idrRequests);
    }

    // 7. 丟幀後停送（lossHold）：送進 decoder 的幀號從 99 直接跳到 IDR
    {
        Rig r;
        r.submit(0, true, false);
        r.run(1, 99);
        r.submit(130, true, false);   // 停送結束的那張 IDR
        r.run(131, 600);
        CHECK(r.events.empty() && r.v.stats().swallowed == 0, "hold: events=%zu swallowed=%u", r.events.size(),
              r.v.stats().swallowed);
        // IDR 之後 decoder 還吞：一樣要回報
        r.submit(601, false, true);
        r.submit(602, false, false);
        CHECK(r.events.size() == 1 && r.events[0].first == 601, "hold then swallow: events=%zu", r.events.size());
    }

    // 8. 沒有停送的 AV1（idr_feed）：丟幀到 IDR 之間的幀全被吞是預期內的，就算超過 kStallFrames 張
    {
        Rig r;
        r.submit(0, true, false);
        r.run(1, 99);
        for (uint32_t f = 101; f <= 143; f++) {   // IDR 冷卻 300 ms，144 Hz 約 43 張
            r.submit(f, false, true);
        }
        r.submit(144, true, false);
        r.run(145, 600);
        CHECK(r.events.empty(), "idr_feed: events=%zu", r.events.size());
        CHECK(r.v.stats().swallowed == 43 && r.v.stats().unexpected == 0 && r.v.stats().stalls == 0,
              "swallowed=%u unexpected=%u stalls=%u", r.v.stats().swallowed, r.v.stats().unexpected, r.v.stats().stalls);
    }

    // 9. decoder 只是慢（固定落後幾張，但一直有輸出）：不算
    {
        Rig r;
        r.submit(0, true, false, 6);
        r.run(1, 1500, 6);
        r.flush();
        CHECK(r.events.empty(), "slow decoder: events=%zu", r.events.size());
    }

    // 10. 回報之後 host 一直沒有給恢復點：kRearmFrames 張之後重新開始核對，再吞就再報
    {
        Rig r;
        r.submit(0, true, false);
        r.run(1, 50);
        r.submit(51, false, true);
        r.submit(52, false, false);
        CHECK(r.events.size() == 1, "first report: %zu", r.events.size());
        r.run(53, 53 + VrDecodeVerify::kRearmFrames + 5);
        CHECK(r.v.covered(), "not re-armed after %u frames", VrDecodeVerify::kRearmFrames);
        const uint32_t f = 53 + VrDecodeVerify::kRearmFrames + 6;
        r.submit(f, false, true);
        r.submit(f + 1, false, false);
        CHECK(r.events.size() == 2 && r.events[1].first == f, "second report: %zu", r.events.size());
    }

    // 11. 恢復點之前送進去的幀，恢復點之後才發現被吞：不算；範圍跨過恢復點時只回報恢復點之後的部分
    {
        VrDecodeVerify v;
        uint32_t a = 0, b = 0;
        v.onSubmit(0, true, &a, &b);
        for (uint32_t f = 1; f <= 20; f++) {
            v.onSubmit(f, false, &a, &b);
            v.onDecoded(f);
        }
        v.onSubmit(22, false, &a, &b);  // 21 丟了
        v.onSubmit(23, false, &a, &b);
        v.onSubmit(24, true, &a, &b);   // 恢復點
        CHECK(v.onSwallowed(22, 23, &a, &b) == Action::None, "frames before the recovery point were reported");
        v.onDecoded(24);
        v.onSubmit(25, false, &a, &b);
        v.onSubmit(26, false, &a, &b);
        // 另一個實例：範圍跨過恢復點
        VrDecodeVerify w;
        w.onSubmit(0, true, &a, &b);
        w.onDecoded(0);
        w.onSubmit(2, false, &a, &b);
        w.onSubmit(3, true, &a, &b);
        w.onSubmit(4, false, &a, &b);
        CHECK(w.onSwallowed(2, 4, &a, &b) == Action::ReportLoss && a == 3 && b == 4, "straddling range %u..%u", a, b);
    }

    // 12. 幀號迴繞
    {
        Rig r;
        const uint32_t base = 0xFFFFFF00u;
        r.submit(base, true, false);
        r.run(base + 1, base + 0x180);          // 跨過 0
        CHECK(r.events.empty(), "wrap: events=%zu", r.events.size());
        const uint32_t f = base + 0x181;        // 已經迴繞成很小的數字
        r.submit(f, false, true);
        r.submit(f + 1, false, false);
        CHECK(r.events.size() == 1 && r.events[0].first == f && r.events[0].last == f, "wrap report: events=%zu", r.events.size());
        // 恢復點在迴繞之前、被吞的幀在迴繞之後也要認得
        Rig q;
        q.submit(0xFFFFFFFEu, true, false);
        q.submit(0xFFFFFFFFu, false, false);
        q.submit(0, false, true);
        q.submit(1, false, false);
        CHECK(q.events.size() == 1 && q.events[0].first == 0, "wrap across the recovery point: events=%zu", q.events.size());
    }

    // 13. 還沒有任何恢復點（第一張 IDR 之前不該有幀；真的發生也不亂報），等 kRearmFrames 張之後才開始核對
    {
        Rig r;
        for (uint32_t f = 10; f < 40; f++) {
            r.submit(f, false, (f % 2) == 0);
        }
        CHECK(r.events.empty() && !r.v.covered(), "reported before any recovery point: %zu", r.events.size());
    }

    // 14. 清乾淨之後連續失敗的計數歸零：兩次失敗、長時間正常、再兩次失敗，都還不到要 IDR
    {
        Rig r;
        r.submit(0, true, false);
        uint32_t f = 1;
        for (int block = 0; block < 2; block++) {
            for (int round = 0; round < 2; round++) {
                r.submit(f++, false, true);
                r.submit(f++, false, false);
                r.submit(f++, true, false);
            }
            const uint32_t end = f + VrDecodeVerify::kCleanFramesToReset + 10;
            r.run(f, end);
            f = end + 1;
        }
        CHECK(r.count(Action::ReportLoss) == 4 && r.count(Action::RequestIdr) == 0, "loss=%d idr=%d",
              r.count(Action::ReportLoss), r.count(Action::RequestIdr));
    }

    // 15. decoder 剛建好：第一張輸出要等很久（初始化），這段時間送進去的幀不能當成「不出畫面」
    {
        Rig r;
        r.submit(0, true, false, 40);
        r.run(1, 39, 40);                 // 40 張都還在 decoder 裡，一張都沒出來
        CHECK(r.events.empty(), "reported during decoder start-up: %zu", r.events.size());
        r.run(40, 400, 2);                // 之後正常（落後 2 張）
        r.flush();
        CHECK(r.events.empty() && r.v.stats().stalls == 0, "after start-up: events=%zu stalls=%u", r.events.size(),
              r.v.stats().stalls);
        // 出過畫面之後才不出：要報
        for (uint32_t f = 401; f <= 401 + VrDecodeVerify::kStallFrames + 2 && r.events.empty(); f++) {
            r.submit(f, false, true);
        }
        CHECK(r.events.size() == 1 && r.v.stats().stalls == 1, "stall after start-up not reported: %zu", r.events.size());
        // 重設之後又回到「還沒出過畫面」
        r.v.reset();
        CHECK(!r.v.covered() && r.v.stats().stalls == 0, "reset did not clear the state");
    }

    // 16. decoder 沒有帶回幀號的輸出也算「有在出畫面」
    {
        VrDecodeVerify v;
        uint32_t a = 0, b = 0;
        v.onSubmit(0, true, &a, &b);
        v.onDecoded(0);  // 出過畫面了，之後的輸出都不帶幀號
        Action last = Action::None;
        for (uint32_t f = 1; f <= 200; f++) {
            const Action act = v.onSubmit(f, false, &a, &b);
            if (act != Action::None) {
                last = act;
            }
            v.onOutputWithoutFrameNumber();
        }
        CHECK(last == Action::None && v.stats().stalls == 0, "outputs without a frame number were treated as a stall");

        // 只出過不帶幀號的畫面，也算「出過畫面」：之後不出了要報
        VrDecodeVerify w;
        w.onSubmit(0, true, &a, &b);
        w.onOutputWithoutFrameNumber();
        Action got = Action::None;
        for (uint32_t f = 1; f <= VrDecodeVerify::kStallFrames + 2 && got == Action::None; f++) {
            got = w.onSubmit(f, false, &a, &b);
        }
        CHECK(got == Action::ReportLoss && w.stats().stalls == 1, "stall after number-less output was not reported");
    }

    if (g_Fail == 0) {
        std::printf("vr_decode_verify: ALL PASS\n");
        return 0;
    }
    std::printf("vr_decode_verify: %d FAILED\n", g_Fail);
    return 1;
}
