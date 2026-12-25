// 碼率規則、排隊延遲、WSS 丟幀閘門（docs/specs/browser_streaming.md §6）
#include "check.h"
#include "rate_control.h"

#include <algorithm>
#include <tuple>

using namespace gw;

int main() {
  {  // 起始 60%；塞住持續 400 毫秒才 ×0.8；一秒內不再降；正在消化時不降
    rate_controller_t r;
    r.start(10000, true, 0);
    CHECK(r.current_kbps() == 6000);
    CHECK(r.take_update(0) == 6000);
    CHECK(!r.take_update(0));
    r.on_feedback({.now = 250, .delay_ms = 20});
    r.on_feedback({.now = 500, .delay_ms = 200});  // 排隊 180
    CHECK(r.queue_delay_ms() == 180);
    r.on_feedback({.now = 750, .delay_ms = 210});
    CHECK(!r.take_update(750));
    r.on_feedback({.now = 1000, .delay_ms = 220});
    CHECK(r.take_update(1000) == 4800);
    r.on_feedback({.now = 1250, .delay_ms = 300});
    CHECK(!r.take_update(1250));
    r.on_feedback({.now = 2000, .delay_ms = 250});  // 變短了
    CHECK(!r.take_update(2000));
    r.on_feedback({.now = 2250, .delay_ms = 250});
    CHECK(r.take_update(2250) == 3840);
  }
  {  // TCP 停頓：排隊變長但什麼都沒收到，之後一次補齊。不降
    rate_controller_t r;
    r.start(10000, true, 0);
    r.on_feedback({.now = 250, .delay_ms = 20});
    for (uint64_t t = 500; t <= 1500; t += 250) {
      r.on_feedback({.now = t, .delay_ms = static_cast<int64_t>(t - 200), .advanced = false});
    }
    CHECK(r.queue_delay_ms() == 1280);  // 丟幀閘門還是要知道
    r.on_feedback({.now = 1750, .delay_ms = 600});
    r.on_feedback({.now = 2000, .delay_ms = 20});
    CHECK(r.current_kbps() == 6000);
  }
  {  // 記得上次線路能力時從它的 85% 起，不超過上限；不自動調時不理
    rate_controller_t r;
    r.start(12000, true, 0, 8000);
    CHECK(r.current_kbps() == 6800);
    r.start(12000, true, 0, 50000);
    CHECK(r.current_kbps() == 7200);  // 比平常的起點高：先從平常的起點開始，見下面
    r.start(12000, true, 0, 500);
    CHECK(r.current_kbps() == 800);
    r.start(12000, false, 0, 8000);
    CHECK(r.current_kbps() == 12000);
  }
  {  // 記得的線路能力比平常的起點高：沒有排隊的話幾秒內走到，途中一塞就不再往那裡衝
    rate_controller_t r;
    r.start(12000, true, 0, 12000);
    uint64_t t = 0;
    for (; t <= 5000 && r.current_kbps() < 10200; t += 250) {
      const int before = r.current_kbps();
      r.on_feedback({.now = t, .delay_ms = 20});
      CHECK(r.current_kbps() <= before * 1.301);
    }
    CHECK(r.current_kbps() == 10200 && t >= 1500 && t <= 4000);
    r.start(12000, true, 0, 12000);
    r.on_feedback({.now = 0, .delay_ms = 20});
    for (t = 250; t <= 1000; t += 250) {
      r.on_feedback({.now = t, .delay_ms = 20 + static_cast<int64_t>(t) / 2});
    }
    CHECK(r.current_kbps() == 5760);
    for (; t <= 6000; t += 250) {
      r.on_feedback({.now = t, .delay_ms = 20});
      CHECK(r.current_kbps() < 6100);
    }
    r.start(12000, true, 0, 12000);  // 沒有任何樣本＝不知道有沒有塞住：照平常的步伐，不快走也不停在原地
    for (t = 0; t <= 5000; t += 250) {
      r.on_feedback({.now = t});
    }
    CHECK(r.current_kbps() == 7560);
    for (; t <= 60000; t += 250) {
      r.on_feedback({.now = t});
    }
    CHECK(r.current_kbps() == 12000);
    r.start(12000, true, 0, 12000);  // 主機的上限比較低
    r.on_host_rate(7200, 8000);
    for (t = 0; t <= 5000; t += 250) {
      r.on_feedback({.now = t, .delay_ms = 20});
      CHECK(r.current_kbps() <= 8000);
      if (const auto kbps = r.take_update(t)) {
        r.on_host_rate(*kbps, 8000);
      }
    }
    CHECK(r.current_kbps() == 8000);
  }
  {  // 固定延遲變長、之後一直是平的：降一兩步後看得出不是排隊，換成新的基準並還原；有掉封包、或越來越長就不行
    const auto moved = [](auto delay, int loss) {
      rate_controller_t r;
      r.start(10000, true, 0);
      uint64_t t = 0;
      for (; t < 5000; t += 250) {
        r.on_feedback({.now = t, .delay_ms = 20});
      }
      const int before = r.current_kbps();
      int lowest = before;
      for (; t < 9000; t += 250) {
        r.on_feedback({.now = t, .delay_ms = delay(t - 5000), .loss_permille = loss});
        lowest = std::min(lowest, r.current_kbps());
      }
      return std::tuple {r.current_kbps() >= before, lowest < before, r.queue_delay_ms()};
    };
    CHECK((moved([](uint64_t) { return 140; }, 0) == std::tuple {true, true, int64_t {0}}));
    CHECK(!std::get<0>(moved([](uint64_t) { return 140; }, 50)));
    CHECK(!std::get<0>(moved([](uint64_t t) { return 100 + static_cast<int64_t>(t) / 20; }, 0)));
  }
  {  // 延遲升到新的高度之後樣本停住，回報照樣每 250 毫秒來一次。停住的時間不是「延遲很平穩」的證據：這段期間不可以還原碼率。
     // 恢復之後照樣要認得出是路徑變長
    int restored = 0;
    int stuck = 0;
    for (const int step : {60, 120, 200}) {
      for (uint64_t lead = 0; lead <= 3000; lead += 125) {  // 新的高度先有這麼久的樣本才停住
        for (uint64_t pause = 500; pause <= 10000; pause += 250) {
          for (const bool growing : {false, true}) {  // 停住時的回報：沒有延遲，或「現在減送出時間」一直變大
            rate_controller_t r;
            r.start(10000, true, 0);
            uint64_t t = 0;
            for (; t < 5000; t += 250) {
              r.on_feedback({.now = t, .delay_ms = 20});
            }
            const int before = r.current_kbps();
            const auto moved = t;
            for (; t < moved + lead; t += 125) {
              r.on_feedback({.now = t, .delay_ms = 20 + step});
            }
            const auto stopped = t;
            for (; t < stopped + pause; t += 250) {
              const int was = r.current_kbps();
              feedback_t fb {.now = t, .advanced = false};
              if (growing) {
                fb.delay_ms = 20 + step + static_cast<int64_t>(t - stopped);
              }
              r.on_feedback(fb);
              // 還原至少一次 13%，剛開始停住時一般的往上調只有 5%。回報裡沒有延遲時本來就照一般的步伐往上調，不在這裡判斷
              restored += growing && r.current_kbps() > was * 1.06;
            }
            for (const auto end = t + 8000; t < end; t += 250) {
              r.on_feedback({.now = t, .delay_ms = 20 + step});
            }
            stuck += r.current_kbps() < before || r.queue_delay_ms() > 0;
          }
        }
      }
    }
    CHECK(restored == 0);
    CHECK(stuck == 0);
  }
  {  // 在下限反覆塞住不是線路的寬度：好了之後不可以卡在最低。換傳輸方式時，舊的那條路塞住的位置也不算
    const auto climb = [](bool change) {
      rate_controller_t r;
      r.start(5000, true, 0);
      r.on_feedback({.now = 0, .delay_ms = 20});
      uint64_t t = 250;
      for (; t < 60000; t += 250) {
        r.on_feedback({.now = t, .loss_permille = change && t > 5000 ? 0 : 100});
      }
      CHECK(change || r.current_kbps() == 800);
      if (change) {
        r.on_transport_change(t);
      }
      const auto from = t;
      for (; r.current_kbps() < 3000 && t < from + 400000; t += 250) {
        r.on_feedback({.now = t, .delay_ms = 20});
      }
      return t - from;
    };
    CHECK(climb(false) < 45000);
    CHECK(climb(true) < 45000);
  }
  {  // host 沒有照做：不能當成已經套用；一直失敗時越隔越久，成功一次就恢復
    rate_controller_t r;
    r.start(5000, true, 0);
    uint64_t t = 0;
    int asked = 0;
    uint64_t last = 0, longest = 0;
    for (; t < 200000; t += 100) {
      if (r.take_update(t)) {
        longest = std::max(longest, t - last);
        last = t;
        ++asked;
        r.on_host_rate(-1, 0);
      }
    }
    CHECK(asked >= 9 && asked < 14 && longest == rate_controller_t::retry_max_ms);
    const auto end = t + 60000;
    while (t < end && !r.take_update(t)) {
      t += 100;
    }
    r.on_host_rate(3000, 0);
    CHECK(!r.take_update(t + 60000));
    r.on_host_rate(1000, 0);
    CHECK(r.take_update(t + 1100) == 3000);
  }
  {  // 丟包剛好 3% 不降，超過才降；下限 800
    rate_controller_t r;
    r.start(2000, true, 0);
    r.on_feedback({.now = 100, .loss_permille = 30});
    CHECK(r.current_kbps() == 1200);
    for (int i = 0; i < 20; ++i) {
      r.on_feedback({.now = static_cast<uint64_t>(1000 + i * 1000), .loss_permille = 31});
    }
    CHECK(r.current_kbps() == 800);
  }
  {  // 塞得嚴重：直接降到送得到的量（留兩成），但一次最多砍到四成；輕微的、送達量不可信的照舊 ×0.8
    const auto fall = [](int64_t delay, std::optional<int> delivered, int offered) {
      rate_controller_t r;
      r.start(10000, true, 0);
      r.on_feedback({.now = 250, .delay_ms = 20});
      r.on_feedback({.now = 500, .delay_ms = delay, .delivered_kbps = delivered, .offered_kbps = offered});
      CHECK(r.current_kbps() == 6000);
      r.on_feedback({.now = 900, .delay_ms = delay, .delivered_kbps = delivered, .offered_kbps = offered});
      return r.current_kbps();
    };
    CHECK(fall(400, 3750, 6000) == 3000);
    CHECK(fall(900, 100, 6000) == 2400);
    CHECK(fall(200, 1000, 6000) == 4800);
    CHECK(fall(900, {}, 0) == 4800);
    CHECK(fall(900, 1000, 1100) == 4800);  // 畫面靜止，本來就只送這麼多
  }
  {  // 畫面有在動但用不到（桌面約 3 Mbps）：不往上爬；真的動起來才走上去，塞住之後不再當成「只是用不到」
    rate_controller_t r;
    r.start(30000, true, 0);
    uint64_t t = 250;
    for (; t < 60000; t += 250) {
      r.on_feedback({.now = t, .delay_ms = 20, .delivered_kbps = 3000, .offered_kbps = 3000});
    }
    CHECK(r.current_kbps() <= 8000);
    CHECK(r.climbing());
    const int resting = r.current_kbps();
    for (; t < 100000; t += 250) {
      r.on_feedback({.now = t, .delay_ms = 20, .delivered_kbps = r.current_kbps(), .offered_kbps = r.current_kbps()});
    }
    CHECK(r.current_kbps() > resting * 2);
    // 又回到桌面：真的順順送到過的量留著，再開始玩時不用重爬
    const int reached = r.current_kbps();
    for (const auto end = t + 30000; t < end; t += 250) {
      r.on_feedback({.now = t, .delay_ms = 20, .delivered_kbps = 3000, .offered_kbps = 3000});
    }
    CHECK(r.current_kbps() == reached);
    CHECK(r.worth_keeping() >= reached);
    for (const auto end = t + 10000; t < end; t += 250) {
      r.on_feedback({.now = t, .delay_ms = 20, .delivered_kbps = r.current_kbps(), .offered_kbps = r.current_kbps()});
    }
    CHECK(r.current_kbps() >= reached);
    for (const auto end = t + 20000; t < end; t += 250) {
      r.on_feedback({.now = t, .delay_ms = 20, .delivered_kbps = 3000, .offered_kbps = 3000});
    }
    // 塞住之後那個量就不算數，也不再當成「只是用不到」
    for (const auto end = t + 1500; t < end; t += 250) {
      r.on_feedback({.now = t, .delay_ms = 500, .delivered_kbps = 2000, .offered_kbps = 20000});
    }
    CHECK(!r.climbing());
    CHECK(r.current_kbps() < reached / 2);
  }
  {  // 沒驗過的起點因為用不到而退回來：不是塞車，也不可以記成「這條線路撐得住」
    rate_controller_t r;
    r.start(32947, true, 0);
    const int start = r.current_kbps();
    bool blamed = false;
    for (uint64_t t = 250; t < 20000; t += 250) {
      r.on_feedback({.now = t, .delay_ms = 20, .delivered_kbps = 3000, .offered_kbps = 3000});
      blamed |= r.backed_off_at(t);
    }
    CHECK(start > 8000);
    CHECK(r.current_kbps() == 8000);
    CHECK(r.worth_keeping() <= 8000);
    CHECK(!blamed);
  }
  {  // 頻寬恢復：40 秒內從谷底回到原本的四倍；快到上次塞住的碼率時放慢
    rate_controller_t r;
    r.start(5000, true, 0);
    r.on_feedback({.now = 250, .delay_ms = 20});
    r.on_feedback({.now = 500, .delay_ms = 900, .delivered_kbps = 1000, .offered_kbps = 3000});
    r.on_feedback({.now = 1000, .delay_ms = 900, .delivered_kbps = 1000, .offered_kbps = 3000});
    CHECK(r.current_kbps() == 1200);
    uint64_t t = 1250;
    int previous = r.current_kbps();
    double largest = 0;
    for (; t < 40000 && r.current_kbps() < 2800; t += 250) {
      r.on_feedback({.now = t, .delay_ms = 20});
      largest = std::max(largest, static_cast<double>(r.current_kbps()) / previous);
      previous = r.current_kbps();
    }
    CHECK(t < 30000);
    CHECK(largest > 1.13 && largest < 1.15);
    for (const auto end = t + 10000; t < end; t += 250) {
      const int before = r.current_kbps();
      r.on_feedback({.now = t, .delay_ms = 20});
      CHECK(r.current_kbps() <= before * 1.051);
    }
  }
  {  // host 的上限比較低：跟著收；host 還沒照做時不再往上調，一秒後再要求一次
    rate_controller_t r;
    r.start(5000, true, 0);
    CHECK(r.take_update(0) == 3000);
    r.on_host_rate(3000, 2000);
    CHECK(r.current_kbps() == 2000);
    CHECK(r.take_update(100) == 2000);
    r.on_host_rate(1000, 2000);
    CHECK(!r.take_update(500));
    CHECK(r.take_update(1100) == 2000);
    r.start(5000, true, 0);
    r.take_update(0);
    r.on_host_rate(2000, 5000);
    for (uint64_t t = 0; t < 30000; t += 250) {
      r.on_feedback({.now = t, .delay_ms = 20});
    }
    CHECK(r.current_kbps() == 3000);
    r.on_host_rate(0, 0);  // 舊的 host 什麼都沒說
    CHECK(r.current_kbps() == 3000);
  }
  {  // 換算：照 server 的 video_share() 扣回來，要剛好是使用者要的
    const auto video_share = [](int64_t kbps) {
      kbps /= 100.f / 80;
      kbps -= std::min<int64_t>(192, kbps / 5);
      kbps -= std::min<int64_t>(500, kbps / 10);
      return kbps;
    };
    for (int v = 500; v <= 50000; v += 7) {
      const auto got = video_share(stream_kbps_for(v));
      CHECK(got >= v && got <= v + 5);
    }
  }
  {  // 丟包率：要累積夠多才算
    loss_meter_t m;
    CHECK(m.on_report(0, 65500, 0) == 0);
    CHECK(m.on_report(250, 65516, 1) == 0);  // 16 個掉 1 個
    CHECK(m.on_report(1000, 160, 10) == 0);  // 196 個，序號繞回
    CHECK(m.on_report(1250, 164, 10) == 50);  // 200 個掉 10 個
    CHECK(m.on_report(1500, 170, 14) == 0);
    CHECK(m.on_report(4250, 194, 14) == 0);  // 三秒只有 30 個、掉 4 個：太少
    CHECK(m.on_report(7250, 234, 20) == 150);
    CHECK(m.on_report(8000, 700, 15) == 0);  // 重傳補回來，累計變小
  }
  {  // WebRTC 沒畫面：封包沒到是斷線，要重試；封包有到才是解不出來
    using verdict_e = rtc_health_t::verdict_e;
    const auto run = [](bool reports, int dec, bool feedback, bool lossy = false) {
      rtc_health_t h;
      h.start(10000, 100);
      uint64_t frames = 100;
      uint16_t seq = 0;
      uint64_t t = 10000;
      for (; t < 20000; t += 250) {
        const bool broken = t > 12000;
        frames += 15;
        if (t % 1000 == 0 && (!broken || reports)) {
          h.on_report(t, seq += 100, broken && lossy);
        }
        if (!broken || feedback) {
          h.on_feedback(t, broken ? dec : 15, frames);
        }
        if (h.check(t) != verdict_e::ok) {
          break;
        }
      }
      return std::pair {h.check(t), t - 12000};
    };
    CHECK(run(false, 0, true).first == verdict_e::lost);  // UDP 斷了，WebSocket 還通
    CHECK(run(false, 0, true).second <= 3000);
    CHECK(run(false, 0, false).first == verdict_e::lost);  // 兩條都斷
    CHECK(run(true, 0, true).first == verdict_e::undecodable);
    CHECK(run(true, 0, true, true).first == verdict_e::lost);  // 掉三成：解不出來是線路的問題
    CHECK(run(true, 0, false).first == verdict_e::ok);  // 只是回報送不過來
    CHECK(run(true, 15, true).first == verdict_e::ok);
    {  // 分頁在背景時瀏覽器不解，回到前景才重新算
      rtc_health_t h;
      h.start(10000, 100);
      uint64_t frames = 100;
      uint16_t seq = 0;
      for (uint64_t t = 10250; t < 22000; t += 250) {
        h.on_report(t, seq += 25, false);
        h.on_feedback(t, 0, frames += 15, t < 20000);
        CHECK(h.check(t) == verdict_e::ok);
      }
    }
    rtc_health_t h;  // 畫面靜止
    h.start(10000, 100);
    for (uint64_t t = 10250; t < 20000; t += 250) {
      h.on_report(t, 5, false);
      h.on_feedback(t, 0, 101);
      CHECK(h.check(t) == verdict_e::ok);
    }
  }
  {  // 送達量：用回報的那一幀算，不是用送出去的
    send_clock_t c;
    for (uint32_t i = 0; i <= 100; ++i) {
      c.on_sent(i * 20, i * 20, 5000);  // 2000 kbps
      if (i == 5) {
        CHECK(!c.acknowledge(0, 100).delivered_kbps);
      }
      if (i == 25) {
        CHECK(!c.acknowledge(200, 500).delivered_kbps);
      }
      if (i == 55) {
        const auto a = c.acknowledge(600, 1100);
        CHECK(a.delivered_kbps == 1200 && a.offered_kbps == 2000);  // 一秒內前進 30 幀 × 5000 位元組
      }
    }
    CHECK(!c.acknowledge(77, 1200).known);
  }
  {  // 連續 5 秒沒問題 +5%，到上限為止
    rate_controller_t r;
    r.start(10000, true, 0);
    r.take_update(0);
    uint64_t t = 0;
    for (; t < 4999; t += 250) {
      r.on_feedback({t, 20, 0});
    }
    CHECK(r.current_kbps() == 6000);
    r.on_feedback({5000, 20, 0});
    CHECK(r.current_kbps() == 6300);
    CHECK(r.take_update(5000) == 6300);
    for (t = 5250; t < 200000; t += 250) {
      r.on_feedback({t, 20, 0});
      r.take_update(t);
    }
    CHECK(r.current_kbps() == 10000);
  }
  {  // 上限低於下限：不可以超過使用者要的
    rate_controller_t r;
    r.start(500, true, 0);
    CHECK(r.current_kbps() == 500);
    r.on_feedback({100, {}, 500});
    CHECK(r.current_kbps() == 500);
  }
  {  // 固定碼率
    rate_controller_t r;
    r.start(8000, false, 0);
    CHECK(r.take_update(0) == 8000);
    r.on_feedback({100, 10, 0});
    r.on_feedback({2000, 900, 500});
    CHECK(r.current_kbps() == 8000);
    CHECK(r.queue_delay_ms() == 890);  // 丟幀閘門還是要知道
  }
  {  // 路徑變長之後，30 秒前的最小值要過期
    rate_controller_t r;
    r.start(10000, true, 0);
    r.on_feedback({0, 20, 0});
    for (uint64_t t = 1000; t <= 40000; t += 1000) {
      r.on_feedback({t, 220, 0});
    }
    CHECK(r.queue_delay_ms() == 0);
  }
  {  // 換傳輸方式：基準重來
    rate_controller_t r;
    r.start(10000, true, 0);
    r.on_feedback({0, 20, 0});
    r.on_transport_change(100);
    r.on_feedback({200, 400, 0});
    CHECK(r.queue_delay_ms() == 0);
  }
  {  // 改走直連：上限放寬但不跳上去；切回入口馬上收回來；主機自己的上限一直有效
    rate_controller_t r;
    r.start(6000, true, 0, 7000);
    const int before = r.current_kbps();
    r.set_limit(30000);
    CHECK(r.current_kbps() == before);
    r.on_feedback({0, 10, 0});
    for (uint64_t t = 100; t <= 60000; t += 100) {
      r.on_feedback({t, 10, 0});
    }
    CHECK(r.current_kbps() > 6000);
    r.on_host_rate(r.current_kbps(), 20000);
    r.set_limit(30000);
    CHECK(r.current_kbps() <= 20000);
    r.set_limit(6000);
    CHECK(r.current_kbps() <= 6000);
    r.start(8000, false, 0);
    r.set_limit(12000);
    CHECK(r.current_kbps() == 12000);  // 固定碼率：直接照新的上限
  }
  {  // 分散送出：平常的畫面立刻送完；關鍵幀不會一次整批，也不會拖太久
    burst_limit_t b;
    b.set_rate(6000);
    size_t sent = 0;
    while (sent < 25000 && b.take(1000, 1200)) {
      sent += 1200;
    }
    CHECK(sent >= 25000);
    for (const int kbps : {6000, 30000}) {
      for (const size_t frame : {130000u, 1000000u}) {
        burst_limit_t k;
        k.set_rate(kbps);
        uint64_t now = 5000000;
        size_t left = frame, first = 0, biggest = 0;
        k.on_queued(left);
        for (int step = 0; left > 0 && step < 1000; ++step, now += 1500) {
          size_t batch = 0;
          while (left > 0 && k.take(now, 1200)) {
            left -= std::min<size_t>(left, 1200);
            batch += 1200;
          }
          (step == 0 ? first : biggest) = std::max(step == 0 ? first : biggest, batch);
        }
        CHECK(first <= 34000);
        CHECK(biggest <= 34000);
        CHECK(now - 5000000 <= 65000);
      }
    }
    b.take(500, 1200);  // 時間倒退不可出錯
    CHECK(b.take(100000, 1200));
  }
  {  // 送出時刻表
    send_clock_t c;
    c.on_sent(1000, 1000);
    c.on_sent(1016, 1016);
    c.on_sent(1033, 1033);
    auto s = c.acknowledge(1016, 1100);
    CHECK(s.known && !s.drained && s.advanced && s.delay_ms == 84);
    s = c.acknowledge(1033, 1500);  // 最後一幀收到了：靜止畫面，不是延遲
    CHECK(s.known && s.drained && !s.delay_ms);
    CHECK(!c.acknowledge(1033, 1600).advanced);
    c.on_sent(2000, 2000);
    s = c.acknowledge(1033, 2050);  // 下一幀隔很久才送：這段時間不算傳輸
    CHECK(s.known && !s.delay_ms);
    CHECK(!c.acknowledge(77, 2050).known);
  }
  {  // 畫面有沒有在動：靜止時主機 200 毫秒才送一張，什麼線路都載得動
    send_clock_t c;
    for (uint32_t t = 0; t <= 100; t += 20) {
      c.on_sent(t, t);
    }
    CHECK(!c.acknowledge(0, 5).flowing);  // 沒有前一幀可比
    auto s = c.acknowledge(100, 105);
    CHECK(s.drained && s.flowing && !s.delay_ms);
    CHECK(!c.acknowledge(100, 200).flowing);  // 沒有收到新的東西
    c.on_sent(300, 300);
    s = c.acknowledge(300, 305);
    CHECK(s.advanced && s.drained && !s.flowing);
    c.on_sent(400, 400);  // 每秒 10 張的內容也算在動
    CHECK(c.acknowledge(400, 405).flowing);
  }
  {  // §REVIEW-1224 P10-2：沒有「線路載得動」的證據就不往上調；一有動作就照舊
    rate_controller_t r;
    r.start(10000, true, 0, 10000);
    const feedback_t still {.now = 0, .advanced = true, .flowing = false, .drained = true};
    for (uint64_t t = 200; t <= 60000; t += 200) {
      auto fb = still;
      fb.now = t;
      r.on_feedback(fb);
    }
    CHECK(r.current_kbps() == 6000);
    CHECK(r.worth_keeping() == 10000);  // 什麼都沒學到：維持原本記得的，不是把起點記回去
    for (uint64_t t = 60200; t <= 63000; t += 200) {
      r.on_feedback({.now = t, .drained = true});  // 區網：回報到的時候都收完了
    }
    CHECK(r.current_kbps() == 8500);
  }
  {  // 值得記的碼率：爬到一半離開，記得的比現在高；降過就只信現在的
    rate_controller_t r;
    r.start(10000, true, 0);
    CHECK(r.worth_keeping() == 0);  // 還不知道
    r.on_feedback({0, 20, 0});
    r.on_feedback({5000, 20, 0});
    CHECK(r.worth_keeping() == 6300);
    r.start(10000, true, 0, 9000);
    r.on_feedback({0, 20, 0});
    r.on_feedback({700, 20, 0});
    r.on_feedback({1400, 20, 0});
    CHECK(r.current_kbps() > 6000 && r.worth_keeping() == 9000);
    r.on_feedback({2000, 20, 200});
    CHECK(r.current_kbps() < 6500 && r.worth_keeping() == r.current_kbps());
  }
  {  // §REVIEW-1224 P10-6：接上直連時走回記得的碼率；沒有排隊才走，塞住就作廢；離開後不再往那裡爬
    rate_controller_t r;
    r.start(6000, true, 0, 6000);
    r.on_transport_change(1000);
    r.set_limit(30000);
    r.recall(30000);
    const int from = r.current_kbps();
    CHECK(from <= 6000);  // 不跳
    uint64_t t = 1000;
    for (; t <= 12000; t += 200) {
      r.on_feedback({t, 10, 0});
    }
    CHECK(r.current_kbps() == 25500);
    r.on_transport_change(t);
    r.set_limit(6000);
    r.recall(0);
    CHECK(r.current_kbps() == 6000 && r.worth_keeping() == 0);
    r.start(8000, false, 0);  // 固定碼率不受影響
    r.recall(30000);
    r.on_feedback({100, 10, 0});
    CHECK(r.current_kbps() == 8000);
    CHECK(r.worth_keeping() == 0);  // 也沒有學到東西
    r.start(8000, true, 0);  // 上限比記得的低（換了解析度）：記得的不可以被改低
    r.recall(30000);
    for (t = 200; t <= 6000; t += 200) {
      r.on_feedback({t, 10, 0});
    }
    CHECK(r.current_kbps() == 8000 && r.worth_keeping() == 30000);
  }
  {  // 直連的記憶
    direct_memory_t m;
    m.attach(0, "a", "net1", 20000);
    CHECK(m.kbps() == 20000);  // 還沒有自己的經驗：用頁面記的
    m.on_lowered(500);  // 開場時入口自己塞住，跟直連無關
    CHECK(m.kbps() == 20000);
    m.on_enter(1000);
    m.on_leave(60000, 25000);
    CHECK(m.kbps() == 25000);  // 斷了再接：用剛才撐住的
    m.on_enter(75000);
    m.on_lowered(90000);
    CHECK(m.kbps() == 0);
    m.on_leave(91000, 15000);  // 剛降過就斷：不可以又衝回去
    CHECK(m.kbps() == 0);
    m.attach(92000, "a", "net1", 20000);  // 頁面自動重連，帶的還是開場那個舊數字
    CHECK(m.kbps() == 0);
    m.on_enter(100000);
    m.on_leave(103000, 15000);  // 接上沒多久就斷
    CHECK(m.kbps() == 0);
    m.on_enter(110000);
    m.on_leave(120000, 15000);
    CHECK(m.kbps() == 15000);
    m.on_lowered(130000);  // 退回入口之後降的不算：入口自己比較窄
    CHECK(m.kbps() == 15000);
    m.on_enter(140000);
    m.on_leave(150000, 12000);
    m.attach(151000, "a", "net2", 20000);  // 換了網路
    CHECK(m.kbps() == 0);
    m.on_enter(152000);
    m.on_leave(160000, 9000);
    m.attach(161000, "a", "", 20000);  // 這次不知道從哪來：不當成換了網路
    CHECK(m.kbps() == 9000);
    m.attach(162000, "a", "net2", 20000);
    CHECK(m.kbps() == 9000);
    m.seen(700000);
    m.attach(1290000, "a", "net2", 20000);  // 一直在看，剛離開不久
    CHECK(m.kbps() == 9000);
    m.attach(1290000 + direct_memory_t::recent_ms + 1, "a", "net2", 21000);  // 隔很久：頁面記的比較新
    CHECK(m.kbps() == 21000);
    m.attach(1900000, "b", "net2", 0);  // 別的裝置
    CHECK(m.kbps() == 0);
    m.on_enter(1901000);
    m.on_leave(1960000, 0);  // 固定碼率：沒學到東西，之後改成自動時用頁面記的
    m.attach(1961000, "b", "net2", 18000);
    CHECK(m.kbps() == 18000);
  }
  {  // 直連沒接上：前兩次馬上重來，之後的退讓跟以前一樣
    rtc_retry_t r;
    CHECK(r.on_dropped(0, true) == 1000 && r.on_dropped(0, true) == 1000);
    for (const uint64_t s : {15, 30, 60, 120, 240, 480, 600, 600}) {
      CHECK(r.on_dropped(0, true) == s * 1000);
    }
    // 接上又斷：從 15 秒算起，但沒有馬上重來的額度；撐過一分鐘才有
    r.on_active(1000000);
    CHECK(r.on_dropped(1059000, false) == 15000);
    CHECK(r.on_dropped(1080000, true) == 30000);
    r.on_active(2000000);
    CHECK(r.on_dropped(2060000, false) == 1000);
    CHECK(r.on_dropped(2067000, true) == 1000);
    CHECK(r.on_dropped(2074000, true) == 15000);
  }
  {  // 通了卻沒有畫面：不是打洞的運氣，不馬上重來（每試一次都要一張關鍵幀）
    rtc_retry_t r;
    CHECK(r.on_dropped(0, false) == 15000 && r.on_dropped(0, false) == 30000 && r.on_dropped(0, true) == 1000);
  }
  {  // 碼率撐不起選的張數：減半，回來再恢復
    frame_rule_t r;
    const auto begin = [&r](int w, int h, int fps, double scale) {  // 下面的時間從碼率走穩之後起算
      r.start(0, w, h, fps, scale);
      CHECK(r.update(frame_rule_t::settle_ms - 1, 500, 30000) == fps);
    };
    const auto at = [](uint64_t t) {
      return frame_rule_t::settle_ms + t;
    };
    begin(1920, 1080, 60, 1);
    CHECK(r.update(at(0), 2500, 30000) == 60 && r.update(at(4900), 2500, 30000) == 60);
    CHECK(r.update(at(5000), 2500, 30000) == 30);
    CHECK(r.update(at(40000), 2500, 30000) == 30 && r.update(at(50000), 800, 30000) == 30);  // 30 就是底
    CHECK(r.update(at(60000), 5000, 30000) == 30 && r.update(at(80000), 5000, 30000) == 30);  // 兩個門檻中間：不動
    CHECK(r.update(at(90000), 6000, 30000) == 30 && r.update(at(99900), 6000, 30000) == 30);
    CHECK(r.update(at(100000), 6000, 30000) == 60);
    // 才剛換過：至少維持 20 秒
    CHECK(r.update(at(100250), 2500, 30000) == 60 && r.update(at(119900), 2500, 30000) == 60 && r.update(at(120000), 2500, 30000) == 30);
    // 沒有連續低於門檻：換基地台那種幾秒的不算
    begin(1920, 1080, 60, 1);
    for (uint64_t t = 0; t < 120000; t += 250) {
      CHECK(r.update(at(t), t / 1000 % 10 < 4 ? 2000 : 8000, 30000) == 60);
    }
    // 其他張數、解析度、編碼
    begin(1920, 1080, 120, 1);
    CHECK(r.update(at(0), 6000, 30000) == 120 && r.update(at(5000), 6000, 30000) == 60);
    CHECK(r.update(at(25000), 6000, 30000) == 60 && r.update(at(60000), 3000, 30000) == 60 && r.update(at(65000), 3000, 30000) == 30);
    CHECK(r.update(at(90000), 20000, 30000) == 30 && r.update(at(100000), 20000, 30000) == 60 && r.update(at(119000), 20000, 30000) == 60);
    CHECK(r.update(at(130000), 20000, 30000) == 120);
    begin(1920, 1080, 90, 1);
    CHECK(r.update(at(0), 1000, 30000) == 90 && r.update(at(5000), 1000, 30000) == 45 && r.update(at(60000), 1000, 30000) == 45);
    begin(1920, 1080, 30, 1);
    CHECK(r.update(at(0), 800, 30000) == 30 && r.update(at(60000), 800, 30000) == 30);
    begin(1280, 720, 60, 1);
    CHECK(r.update(at(0), 2500, 30000) == 60 && r.update(at(60000), 2500, 30000) == 60);
    begin(1920, 1080, 60, 1.5);
    CHECK(r.update(at(0), 4500, 30000) == 60 && r.update(at(5000), 4500, 30000) == 30);
    // 選的上限就只有 5 Mbps：到頂了就恢復，不可以從此停在一半
    begin(1920, 1080, 60, 1);
    CHECK(r.update(at(0), 2500, 5000) == 60 && r.update(at(5000), 2500, 5000) == 30);
    CHECK(r.update(at(30000), 4500, 5000) == 30 && r.update(at(50000), 4500, 5000) == 30);
    CHECK(r.update(at(51000), 5000, 5000) == 30 && r.update(at(61000), 5000, 5000) == 60);
    // 上限比減半的門檻還低：到頂了就是線路撐得起，不減；塞住了才減，回到頂就恢復
    begin(1920, 1080, 60, 1);
    CHECK(r.update(at(0), 3000, 3000) == 60 && r.update(at(60000), 3000, 3000) == 60);
    CHECK(r.update(at(61000), 2000, 3000) == 60 && r.update(at(66000), 2000, 3000) == 30);
    CHECK(r.update(at(90000), 2700, 3000) == 30 && r.update(at(101000), 2700, 3000) == 30);
    CHECK(r.update(at(102000), 3000, 3000) == 30 && r.update(at(112000), 3000, 3000) == 60);
    // 120 張時自動的上限不夠高（3440x1440 的 H.264 只給 20 Mbps）：也一樣
    begin(3440, 1440, 120, 1.5);
    CHECK(r.update(at(0), 20000, 20000) == 120 && r.update(at(60000), 20000, 20000) == 120);
    // 還在從起點往上走：不算撐不起
    begin(1920, 1080, 120, 1.5);
    CHECK(r.update(at(0), 7500, 50000, true) == 120 && r.update(at(10000), 9400, 50000, true) == 120);
    CHECK(r.update(at(20000), 9400, 50000) == 120 && r.update(at(25000), 9400, 50000) == 60);
    // 改成固定碼率再改回自動：重新判斷
    begin(1920, 1080, 60, 1);
    CHECK(r.update(at(91000), 2500, 30000) == 60 && r.update(at(96000), 2500, 30000) == 30);
    r.settle(at(200000));  // 重新連上
    CHECK(r.reset() == 60 && r.update(at(209000), 2500, 30000) == 60);
    CHECK(r.update(at(210000), 2500, 30000) == 60 && r.update(at(215000), 2500, 30000) == 30);
    r.disable();  // 舊的主機
    CHECK(r.update(at(216000), 4500, 30000) == 60 && r.update(at(260000), 800, 30000) == 60);
    frame_rule_t none;
    CHECK(none.update(0, 800, 30000) == 0);
  }
  {  // 30 秒一行的統計
    report_summary_t s;
    auto t = s.take();
    CHECK(t.loss_permille == 0 && t.rtt_ms == -1 && t.jitter_ms == -1);
    s.on_report(65000, 10, 900, 60);
    s.on_report(464, 30, 2700, std::nullopt);  // 繞回來：1000 個封包、掉 20 個
    t = s.take();
    CHECK(t.loss_permille == 20 && t.rtt_ms == 60 && t.jitter_ms == 20);
    s.on_report(1464, 25, 900, 80);  // 補回來 5 個
    t = s.take();
    CHECK(t.loss_permille == 0 && t.rtt_ms == 80 && t.jitter_ms == 10);
    s.on_report(1460, 25, 0, 80);  // 亂序的舊報告不算退回去
    s.on_report(2464, 125, 0, 80);
    CHECK(s.take().loss_permille == 100);
  }
  {  // 丟幀閘門
    ws_video_gate_t g;
    auto v = g.on_frame(0, false, 0);
    CHECK(!v.send && v.request_idr);  // 從關鍵幀開始
    CHECK(!g.on_frame(100, false, 0).request_idr);
    CHECK(g.on_frame(200, true, 0).send);
    CHECK(g.on_frame(216, false, 400).send);
    v = g.on_frame(233, false, 401);
    CHECK(!v.send && !v.request_idr);  // 還塞著：先不要關鍵幀
    CHECK(!g.on_frame(250, true, 450).send);
    CHECK(!g.on_frame(266, false, 300).send);  // 遲滯
    v = g.on_frame(1300, false, 150);
    CHECK(!v.send && v.request_idr);
    CHECK(!g.on_frame(1400, false, 0).request_idr);  // 至少隔 1 秒
    CHECK(g.on_frame(2300, false, 0).request_idr);
    CHECK(g.on_frame(2310, true, 0).send);
    CHECK(g.on_frame(2320, false, 0).send);
    g.require_key();
    g.open();  // 換到已經在送的那條路
    CHECK(g.on_frame(2330, false, 0).send);
  }
  {  // 系統送出緩衝大小：來回時間短有下限，長的照兩個來回的量放大，有上限；還不知道來回時間時給寬
    CHECK(ws_video_window_bytes(5000, 20) == ws_video_window_floor);  // 25 KB < 下限
    CHECK(ws_video_window_bytes(5000, 0) == ws_video_window_unknown);
    CHECK(ws_video_window_bytes(0, 100) == ws_video_window_unknown);
    CHECK(ws_video_window_bytes(5000, 100) == 125000);
    CHECK(ws_video_window_bytes(10000, 200) == 500000);
    CHECK(ws_video_window_bytes(60000, 300) == ws_video_window_max);
    CHECK(ws_video_window_bytes(5000, 60) > ws_video_window_bytes(5000, 30));
  }
  return report("rate_control");
}
