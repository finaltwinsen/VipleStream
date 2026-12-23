/**
 * @file tests/unit/test_logdrop_prevlog.cpp
 * @brief LD-005：異常結束上傳選哪一份 log、內容版本、去重。純函式，不碰檔案。
 */
#include "../tests_common.h"

#include <string>

#include <src/logdrop_prevlog.h>

using namespace logdrop_prevlog;

namespace {
  constexpr std::string_view kTag = "VipleStream-Server version: ";

  std::string line(std::string_view ts, std::string_view level, std::string_view msg) {
    return "[" + std::string {ts} + "]: " + std::string {level} + ": " + std::string {msg} + "\n";
  }

  std::string start(std::string_view ts, std::string_view ver) {
    return line(ts, "Info", "VipleStream-Server version: " + std::string {ver} + " commit: abc");
  }

  candidate_t cand(const std::string &text, std::int64_t mtime) {
    candidate_t c;
    c.present = !text.empty();
    c.mtime = mtime;
    c.text = text;
    c.head = text;
    return c;
  }
}  // namespace

TEST(LogdropPrevlog, StampsAndStartLine) {
  const std::string text = "garbage\n" + start("2026-11-26 07:50:16.597", "2.0.285") +
                           line("2026-11-26 07:50:17.000", "Info", "config: 'x' = VipleStream-Server version: 9.9.9") +
                           line("2026-11-26 09:47:57.672", "Info", "Interrupt handler called");
  EXPECT_EQ(first_stamp(text), "2026-11-26 07:50:16.597");
  EXPECT_EQ(last_stamp(text), "2026-11-26 09:47:57.672");
  EXPECT_EQ(last_stamp(text + "\n\n"), "2026-11-26 09:47:57.672");
  // config dump 裡剛好有同一段字不算啟動行
  EXPECT_EQ(run_version(last_run(text, kTag), "", kTag), "2.0.285");
  EXPECT_EQ(last_start_line("no version here\n", kTag), std::string_view::npos);
  EXPECT_TRUE(stamp_of_line("[2026-11-26 07:50:16.5x7]: Info: x").empty());
}

TEST(LogdropPrevlog, LastRunOfParkedFile) {
  // `.0` 會接著放好幾輪很短的啟動：要的是最後一段
  const std::string parked = start("2026-11-27 08:00:00.000", "2.0.300") + line("2026-11-27 08:00:05.000", "Error", "A") +
                             start("2026-11-29 18:46:00.000", "2.0.318") + line("2026-11-29 18:46:30.000", "Error", "B");
  const auto run = last_run(parked, kTag);
  EXPECT_EQ(run.find("Error: A"), std::string_view::npos);
  EXPECT_NE(run.find("Error: B"), std::string_view::npos);
  EXPECT_EQ(run_version(run, parked, kTag), "2.0.318");
  // 檔尾被截掉版本行時，退回檔頭第一個版本行
  EXPECT_EQ(run_version(line("2026-11-29 18:46:30.000", "Error", "B"), parked, kTag), "2.0.300");
}

TEST(LogdropPrevlog, ChoosesNewerFileAndRejectsCleanTail) {
  // 實例 9K535F：`.1` 是 11-26 正常停止的 2.0.285；真正沒正常結束的短輪被放進 `.0`
  const std::string old1 = start("2026-11-26 07:50:16.597", "2.0.285") +
                           line("2026-11-26 09:47:57.672", "Info", "Interrupt handler called") +
                           line("2026-11-26 09:47:57.687", "Info", "Unregistered Sunshine mDNS service") +
                           line("2026-11-26 09:47:58.700", "Warning", "session_monitor_join_thread_future reached timeout");
  const std::string old0 = start("2026-11-29 18:46:00.000", "2.0.318") + line("2026-11-29 18:46:10.000", "Info", "probe");
  marker_t legacy;
  auto c = choose_previous(cand(old0, 200), cand(old1, 100), "2026-11-29 18:47:22.000", legacy, kTag);
  EXPECT_TRUE(c.ok) << c.reason;
  EXPECT_EQ(c.source, source_e::old0);
  EXPECT_EQ(c.version, "2.0.318");

  // `.0` 是更早的殘留（比 `.1` 舊）：選 `.1`，但它是正常結束 → 不當成異常上傳
  c = choose_previous(cand(old0, 50), cand(old1, 100), "2026-11-29 18:47:22.000", legacy, kTag);
  EXPECT_FALSE(c.ok);
  EXPECT_EQ(c.source, source_e::old1);
  EXPECT_EQ(c.reason, "ended-clean");
  EXPECT_EQ(c.version, "2.0.285");

  // 新版的明確結束行
  const std::string clean_new = start("2026-11-30 10:00:00.000", "2.0.356") +
                                line("2026-11-30 11:00:00.000", "Info", "[VIPLE-LOGDROP] running marker removed");
  c = choose_previous(cand("", 0), cand(clean_new, 1), "", legacy, kTag);
  EXPECT_EQ(c.reason, "ended-clean");

  c = choose_previous(cand("", 0), cand("", 0), "", legacy, kTag);
  EXPECT_FALSE(c.ok);
  EXPECT_EQ(c.reason, "missing");
}

TEST(LogdropPrevlog, ForcedExitAfterCleanLineIsNotClean) {
  // LD-018：標記在 join 之前就清掉，之後卡住被強制結束的那一輪要送得出來
  const marker_t legacy;
  const std::string clean = start("2026-12-23 10:00:00.000", "2.1.140") +
                            line("2026-12-23 11:00:00.000", "Info", "[VIPLE-LOGDROP] running marker removed");
  const std::string forced = clean + line("2026-12-23 11:00:10.000", "Fatal", "10 seconds passed, yet VipleStream-Server's still running: Forcing shutdown") +
                             line("2026-12-23 11:00:10.000", "Fatal", "[VIPLE-SHUTDOWN] forced: main thread stuck at step=join-confighttp busy=none");
  EXPECT_FALSE(ended_clean(forced));
  EXPECT_TRUE(choose_previous(cand("", 0), cand(forced, 1), "", legacy, kTag).ok);
  // 解構階段才卡住：mDNS 解除註冊也已經印了
  const std::string forced_late = clean + line("2026-12-23 11:00:01.000", "Info", "Unregistered Sunshine mDNS service") +
                                  line("2026-12-23 11:00:46.000", "Fatal", "[VIPLE-SHUTDOWN] forced: main thread stuck at step=apps busy=none");
  EXPECT_FALSE(ended_clean(forced_late));
  EXPECT_TRUE(ended_clean(clean));
}

TEST(LogdropPrevlog, RejectsRunAfterCurrentStart) {
  const std::string old1 = start("2026-11-30 10:00:00.000", "2.0.356") + line("2026-11-30 12:00:00.000", "Info", "x");
  marker_t legacy;
  const auto c = choose_previous(cand("", 0), cand(old1, 1), "2026-11-30 11:00:00.000", legacy, kTag);
  EXPECT_FALSE(c.ok);
  EXPECT_EQ(c.reason, "after-current");
}

TEST(LogdropPrevlog, MarkerMustMatchRun) {
  const std::string run = start("2026-11-30 10:00:00.000", "2.0.356") + line("2026-11-30 10:05:00.000", "Info", "x");
  marker_t m;
  m.pid = 1234;
  m.version = "2.0.356";
  m.start = "2026-11-30 10:00:01";
  m.phase = "running";
  auto c = choose_previous(cand("", 0), cand(run, 1), "2026-11-30 11:00:00.000", m, kTag);
  EXPECT_TRUE(c.ok) << c.reason;

  m.version = "2.0.355";
  c = choose_previous(cand("", 0), cand(run, 1), "", m, kTag);
  EXPECT_EQ(c.reason, "marker-version");

  m.version = "2.0.356";
  m.start = "2026-11-30 09:00:00";  // 標記比這一輪的啟動早一小時：是別的行程留的
  c = choose_previous(cand("", 0), cand(run, 1), "", m, kTag);
  EXPECT_EQ(c.reason, "marker-start");

  // 執行中輪替出來的後半段：開頭不是啟動時間，標記只要不晚於它
  const std::string cont = start("2026-11-30 14:00:00.000", "2.0.356") +
                           line("2026-11-30 14:00:00.000", "Info", "[VIPLE-LOG] rotated after 33554432 bytes; the previous log is now sunshine.log.1") +
                           line("2026-11-30 14:30:00.000", "Info", "y");
  m.start = "2026-11-30 10:00:01";
  c = choose_previous(cand("", 0), cand(cont, 1), "", m, kTag);
  EXPECT_TRUE(c.ok) << c.reason;
}

// §REVIEW-1203 #6：上一輪超過讀取的尾端長度（4 MB），尾端截掉了啟動版本行
TEST(LogdropPrevlog, MarkerStartWithTruncatedTail) {
  const std::string head = start("2026-11-30 10:00:00.000", "2.0.356") + line("2026-11-30 10:00:02.000", "Info", "boot");
  const std::string tail = line("2026-11-30 11:37:00.000", "Info", "x") + line("2026-11-30 11:38:00.000", "Error", "crash");
  candidate_t c1;
  c1.present = true;
  c1.mtime = 1;
  c1.text = tail;
  c1.head = head;
  marker_t m;
  m.pid = 1234;
  m.version = "2.0.356";
  m.start = "2026-11-30 10:00:01";
  m.phase = "running";
  auto c = choose_previous(cand("", 0), c1, "2026-11-30 12:00:00.000", m, kTag);
  EXPECT_TRUE(c.ok) << c.reason;
  EXPECT_EQ(c.version, "2.0.356");

  // 標記是別的行程留的（比檔頭的啟動早一小時）：照樣擋下
  m.start = "2026-11-30 09:00:00";
  c = choose_previous(cand("", 0), c1, "2026-11-30 12:00:00.000", m, kTag);
  EXPECT_EQ(c.reason, "marker-start");

  // 檔頭也沒有啟動行、也不是續檔：不比啟動時間
  candidate_t bare = c1;
  bare.head = line("2026-11-30 10:30:00.000", "Info", "no start line");
  m.start = "2026-11-30 10:00:01";
  c = choose_previous(cand("", 0), bare, "2026-11-30 12:00:00.000", m, kTag);
  EXPECT_TRUE(c.ok) << c.reason;
}

// §REVIEW-1203 #6：32 MB 輪替出來的續檔超過 4 MB，尾端看不到輪替標記，要看檔頭
TEST(LogdropPrevlog, MarkerStartWithTruncatedContinuation) {
  const std::string head = start("2026-11-30 14:00:00.000", "2.0.356") +
                           line("2026-11-30 14:00:00.000", "Info", "[VIPLE-LOG] rotated after 33554432 bytes; the previous log is now sunshine.log.1") +
                           line("2026-11-30 14:00:01.000", "Info", "y");
  const std::string tail = line("2026-11-30 15:37:00.000", "Info", "x") + line("2026-11-30 15:38:00.000", "Error", "crash");
  candidate_t c1;
  c1.present = true;
  c1.mtime = 1;
  c1.text = tail;
  c1.head = head;
  marker_t m;
  m.pid = 1234;
  m.version = "2.0.356";
  m.start = "2026-11-30 10:00:01";
  m.phase = "running";
  auto c = choose_previous(cand("", 0), c1, "2026-11-30 16:00:00.000", m, kTag);
  EXPECT_TRUE(c.ok) << c.reason;

  // 標記比續檔開頭還晚：不是這個行程留的
  m.start = "2026-11-30 14:30:00";
  c = choose_previous(cand("", 0), c1, "2026-11-30 16:00:00.000", m, kTag);
  EXPECT_EQ(c.reason, "marker-start");
}

TEST(LogdropPrevlog, MarkerRoundTrip) {
  marker_t m;
  m.pid = 4242;
  m.version = "2.0.356";
  m.start = "2026-11-30 10:00:01";
  m.phase = "stopping";
  m.how = append_how(append_how("", "sigint"), "forced");
  EXPECT_EQ(m.how, "sigint,forced");
  EXPECT_EQ(append_how(m.how, "sigint"), "sigint,forced");
  EXPECT_EQ(append_how(m.how, "bad\nvalue"), "sigint,forced");
  const auto back = parse_marker(format_marker(m));
  EXPECT_EQ(back.pid, 4242);
  EXPECT_EQ(back.version, "2.0.356");
  EXPECT_EQ(back.start, "2026-11-30 10:00:01");
  EXPECT_EQ(back.phase, "stopping");
  EXPECT_EQ(back.how, "sigint,forced");
  EXPECT_FALSE(back.legacy());
  EXPECT_TRUE(parse_marker("").legacy());
  EXPECT_TRUE(parse_marker("garbage\r\n").legacy());
  EXPECT_EQ(parse_marker("pid=12x\n").pid, 0);
}

TEST(LogdropPrevlog, StampSeconds) {
  const auto a = stamp_seconds("2026-11-30 23:59:59");
  const auto b = stamp_seconds("2026-12-01 00:00:01.123");
  ASSERT_TRUE(a && b);
  EXPECT_EQ(*b - *a, 2);
  EXPECT_EQ(*stamp_seconds("1970-01-01 00:00:00"), 0);
  EXPECT_EQ(*stamp_seconds("2000-03-01 00:00:00") - *stamp_seconds("2000-02-28 00:00:00"), 2 * 86400);
  EXPECT_FALSE(stamp_seconds("2026-13-01 00:00:00"));
  EXPECT_FALSE(stamp_seconds("short"));
}

TEST(LogdropPrevlog, HashDedup) {
  const auto h1 = hex64(fnv1a64("same content"));
  const auto h2 = hex64(fnv1a64("other content"));
  EXPECT_EQ(h1.size(), 16u);
  EXPECT_NE(h1, h2);
  EXPECT_EQ(hex64(fnv1a64("")), "cbf29ce484222325");
  std::string stored;
  EXPECT_FALSE(hash_seen(stored, h1));
  stored = remember_hash(stored, h1);
  EXPECT_TRUE(hash_seen(stored, h1));
  EXPECT_FALSE(hash_seen(stored, h2));
  stored = remember_hash(stored, h1);  // 不重複記
  EXPECT_EQ(stored, h1 + "\n");
  for (int i = 0; i < 10; ++i) {
    stored = remember_hash(stored, hex64(fnv1a64(std::to_string(i))), 4);
  }
  EXPECT_FALSE(hash_seen(stored, h1));  // 只留最近 4 個
  EXPECT_TRUE(hash_seen(stored, hex64(fnv1a64("9"))));
  EXPECT_TRUE(hash_seen("garbage\r\n" + h2 + "\r\n", h2));
}
