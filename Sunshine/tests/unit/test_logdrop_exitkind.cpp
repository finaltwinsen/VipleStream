/**
 * @file tests/unit/test_logdrop_exitkind.cpp
 * @brief §LOGFIX-1215 LD-005：上一輪留下標記時判定是哪一種結束（當機／啟動途中被要求停止／啟動階段中斷）。純函式。
 */
#include "../tests_common.h"

#include <string>

#include <src/logdrop_exitkind.h>

using namespace logdrop_exitkind;

namespace {
  svc_record_t svc(std::int64_t pid, std::string reason, std::string how, bool has_code = false, std::uint32_t code = 0) {
    svc_record_t r;
    r.pid = pid;
    r.reason = std::move(reason);
    r.how = std::move(how);
    r.has_code = has_code;
    r.code = code;
    return r;
  }

  verdict_t run(std::string_view phase, std::string_view how, const svc_record_t *rec, std::int64_t ran_s = 1, std::int64_t pid = 4242) {
    input_t in;
    in.phase = phase;
    in.how = how;
    in.marker_pid = pid;
    in.svc = rec;
    in.ran_s = ran_s;
    return classify(in);
  }
}  // namespace

TEST(LogdropExitKind, RecordRoundTrip) {
  auto r = svc(1234, "session-change", "helper-failed");
  r.wait_ms = 37;
  const auto text = format_svc_record(r);
  EXPECT_EQ(text, "pid=1234\nreason=session-change\nhow=helper-failed\nwait_ms=37\n");
  const auto back = parse_svc_record(text);
  EXPECT_TRUE(back.valid());
  EXPECT_EQ(back.pid, 1234);
  EXPECT_EQ(back.reason, "session-change");
  EXPECT_EQ(back.how, "helper-failed");
  EXPECT_FALSE(back.has_code);
  EXPECT_EQ(back.wait_ms, 37);

  auto self = svc(99, "self-exit", "", true, 0xC0000005u);
  const auto self_text = format_svc_record(self);
  EXPECT_EQ(self_text, "pid=99\nreason=self-exit\nhow=-\ncode=0xc0000005\n");
  const auto self_back = parse_svc_record(self_text);
  EXPECT_TRUE(self_back.how.empty());
  EXPECT_TRUE(self_back.has_code);
  EXPECT_EQ(self_back.code, 0xC0000005u);
  EXPECT_EQ(svc_text(self_back), "self-exit code=0xc0000005");
  EXPECT_EQ(svc_text(back), "session-change/helper-failed");
}

TEST(LogdropExitKind, RecordRejectsGarbage) {
  EXPECT_FALSE(parse_svc_record("").valid());
  EXPECT_FALSE(parse_svc_record("pid=abc\nreason=stop\n").valid());
  EXPECT_FALSE(parse_svc_record("pid=12\nreason=Stop Now!\n").valid());
  EXPECT_FALSE(parse_svc_record("pid=99999999999999\nreason=stop\n").valid());
  // 壞掉的欄位略過，其餘照讀；CRLF 也可以
  const auto r = parse_svc_record("pid=12\r\nreason=stop\r\nhow=<bad>\r\ncode=zz\r\nwait_ms=-4\r\n");
  EXPECT_TRUE(r.valid());
  EXPECT_TRUE(r.how.empty());
  EXPECT_FALSE(r.has_code);
  EXPECT_EQ(r.wait_ms, -1);
}

TEST(LogdropExitKind, RunningAndPlainStoppingStayCrash) {
  // 啟動完成之後的行為不變，有沒有包裝程式的記錄都一樣
  const auto stop = svc(4242, "stop", "timeout");
  EXPECT_EQ(run("running", "", nullptr).kind, kind_e::crash);
  EXPECT_EQ(run("running", "", &stop).kind, kind_e::crash);
  EXPECT_EQ(run("stopping", "sigint", &stop).kind, kind_e::crash);
  EXPECT_EQ(run("stopping", "endsession,sigint", nullptr).kind, kind_e::crash);
  EXPECT_EQ(run("stopping", "sigint,forced", nullptr).kind, kind_e::crash);
  // 舊版的空標記
  EXPECT_EQ(run("", "", nullptr).kind, kind_e::crash);
  EXPECT_EQ(run("", "", nullptr).cause, "phase-unknown");
}

TEST(LogdropExitKind, StartupWithoutRecordIsInterruptedNotDropped) {
  // MCR8EQE6K6：停在 Trying encoder [nvenc]、沒有任何旁證。不能丟（可能是探測時真的當掉），也不算進當機
  const auto v = run("startup", "", nullptr);
  EXPECT_EQ(v.kind, kind_e::startup_interrupted);
  EXPECT_EQ(v.cause, "no-record");
  EXPECT_EQ(trigger_of(v.kind), "startup-interrupted");
  // 記錄是別的行程的（pid 對不上）＝沒有記錄
  const auto other = svc(1, "stop", "ctrl-c");
  EXPECT_EQ(run("startup", "", &other).cause, "no-record");
  // 標記沒有 pid 時不拿記錄來對
  EXPECT_EQ(run("startup", "", &other, 1, 0).cause, "no-record");
  const auto bad = svc(4242, "", "ctrl-c");
  EXPECT_EQ(run("startup", "", &bad).cause, "no-record");
}

TEST(LogdropExitKind, StartupStoppedByServiceIsNotUploaded) {
  // A6ZQM7U76Q：處理常式還沒註冊就收到 Ctrl-C（預設處理直接結束）
  const auto ctrlc = svc(4242, "stop", "ctrl-c", true, kCtrlCExit);
  auto v = run("startup", "", &ctrlc);
  EXPECT_EQ(v.kind, kind_e::stop_requested);
  EXPECT_EQ(v.cause, "svc-stop");
  EXPECT_TRUE(trigger_of(v.kind).empty());
  // Ctrl-C 送不出去，包裝程式立刻強制終止（換工作階段重啟）
  const auto killed = svc(4242, "session-change", "helper-failed");
  v = run("startup", "", &killed);
  EXPECT_EQ(v.kind, kind_e::stop_requested);
  EXPECT_EQ(v.cause, "svc-killed");
  const auto shutdown = svc(4242, "shutdown", "ctrl-c", true, 0);
  EXPECT_EQ(run("startup", "", &shutdown).kind, kind_e::stop_requested);
  // 收到 Ctrl-C 之後出錯結束（存取違規）：不丟，另外標示上傳
  const auto fault = svc(4242, "stop", "ctrl-c", true, 0xC0000005u);
  v = run("startup", "", &fault);
  EXPECT_EQ(v.kind, kind_e::startup_interrupted);
  EXPECT_EQ(v.cause, "stop-fault");
}

TEST(LogdropExitKind, StartupHangStillUploaded) {
  // Ctrl-C 送了、20 秒沒結束、標記還是 startup：啟動卡住
  const auto timeout = svc(4242, "stop", "timeout");
  auto v = run("startup", "", &timeout);
  EXPECT_EQ(v.kind, kind_e::startup_interrupted);
  EXPECT_EQ(v.cause, "stop-timeout");
  // 啟動拖了很久才被停掉
  const auto killed = svc(4242, "stop", "helper-failed");
  v = run("startup", "", &killed, kSlowStartupSec);
  EXPECT_EQ(v.kind, kind_e::startup_interrupted);
  EXPECT_EQ(v.cause, "slow-startup");
  EXPECT_EQ(run("startup", "", &killed, kSlowStartupSec - 1).kind, kind_e::stop_requested);
  // 經過時間算不出來時不當成卡住
  EXPECT_EQ(run("startup", "", &killed, -1).kind, kind_e::stop_requested);
}

TEST(LogdropExitKind, SessionEndIsNotACrash) {
  // 登出或關機時被系統直接結束：啟動中、執行中都不是當機，不上傳
  const auto end = svc(4242, "self-exit", "", true, kSessionEndExit);
  for (const char *phase : {"startup", "running"}) {
    const auto v = run(phase, "", &end);
    EXPECT_EQ(v.kind, kind_e::stop_requested) << phase;
    EXPECT_EQ(v.cause, "session-end") << phase;
    EXPECT_EQ(trigger_of(v.kind), "") << phase;
  }
  // 記錄講的是別的行程時不採用
  const auto other = svc(99, "self-exit", "", true, kSessionEndExit);
  EXPECT_EQ(run("running", "", &other).kind, kind_e::crash);
}

TEST(LogdropExitKind, StartupSelfExit) {
  // 沒人要它停、結束碼是存取違規：真當機，照舊
  const auto av = svc(4242, "self-exit", "", true, 0xC0000005u);
  auto v = run("startup", "", &av);
  EXPECT_EQ(v.kind, kind_e::crash);
  EXPECT_EQ(v.cause, "self-exit-fault");
  EXPECT_EQ(trigger_of(v.kind), "crash");
  // fail-fast 也是
  const auto ff = svc(4242, "self-exit", "", true, 0xC0000409u);
  EXPECT_EQ(run("startup", "", &ff).kind, kind_e::crash);
  // 預設的 Ctrl-C 處理、被別的程式終止（結束碼 1）、拿不到結束碼：分不出來
  const auto cc = svc(4242, "self-exit", "", true, kCtrlCExit);
  v = run("startup", "", &cc);
  EXPECT_EQ(v.kind, kind_e::startup_interrupted);
  EXPECT_EQ(v.cause, "ctrl-c-exit");
  const auto one = svc(4242, "self-exit", "", true, 1);
  EXPECT_EQ(run("startup", "", &one).cause, "self-exit");
  const auto none = svc(4242, "self-exit", "");
  EXPECT_EQ(run("startup", "", &none).kind, kind_e::startup_interrupted);
}

TEST(LogdropExitKind, StoppingDuringStartup) {
  // 處理常式跑過（確定有人要求停止），啟動還沒完成
  auto v = run("stopping", "in-startup,sigint", nullptr);
  EXPECT_EQ(v.kind, kind_e::stop_requested);
  EXPECT_EQ(v.cause, "stop-in-startup");
  // 收尾途中出錯結束（包裝程式記到存取違規）：不能丟掉
  const auto av = svc(4242, "stop", "ctrl-c", true, 0xC0000005u);
  v = run("stopping", "in-startup,sigint", &av);
  EXPECT_EQ(v.kind, kind_e::startup_interrupted);
  EXPECT_EQ(v.cause, "stop-fault");
  // 暫時處理常式結束的碼是 3：照正常停止
  const auto three = svc(4242, "stop", "ctrl-c", true, 3);
  EXPECT_EQ(run("stopping", "in-startup,sigint", &three).kind, kind_e::stop_requested);
  EXPECT_EQ(run("stopping", "in-startup,endsession", nullptr).kind, kind_e::stop_requested);
  EXPECT_EQ(run("stopping", "in-startup,sigterm", nullptr).kind, kind_e::stop_requested);
  // 10 秒強制結束也出現：初始化卡著，留著上傳
  v = run("stopping", "in-startup,sigint,forced", nullptr);
  EXPECT_EQ(v.kind, kind_e::startup_interrupted);
  EXPECT_EQ(v.cause, "stop-forced");
  // 啟動拖很久
  EXPECT_EQ(run("stopping", "in-startup,sigint", nullptr, 600).cause, "slow-startup");
  // HTTP 起不來是真的啟動失敗，照舊
  EXPECT_EQ(run("stopping", "in-startup,http-init-failed", nullptr).kind, kind_e::crash);
  EXPECT_EQ(run("stopping", "in-startup,sigint,http-init-failed", nullptr).kind, kind_e::crash);
  // 只有 forced、沒有任何停止要求：照舊
  EXPECT_EQ(run("stopping", "in-startup,forced", nullptr).kind, kind_e::crash);
}

TEST(LogdropExitKind, HowHelpers) {
  EXPECT_TRUE(how_has("in-startup,sigint", "sigint"));
  EXPECT_TRUE(how_has("sigint", "sigint"));
  EXPECT_FALSE(how_has("sigint2,xsigint", "sigint"));
  EXPECT_FALSE(how_has("", "sigint"));
  EXPECT_TRUE(how_requested("forced,console-close"));
  EXPECT_FALSE(how_requested("forced,http-init-failed"));
}

TEST(LogdropExitKind, TriggerHelpers) {
  EXPECT_TRUE(sends_previous("crash"));
  EXPECT_TRUE(sends_previous("startup-interrupted"));
  EXPECT_FALSE(sends_previous("session-end"));
  EXPECT_FALSE(sends_previous("manual"));
  EXPECT_EQ(exit_word("crash"), "unclean-exit");
  EXPECT_EQ(exit_word("startup-interrupted"), "startup-interrupted");
  EXPECT_STREQ(kind_name(kind_e::stop_requested), "stop-requested");
  EXPECT_EQ(hex32(0x42bu), "0x0000042b");
}

TEST(LogdropExitKind, StartupStage) {
  EXPECT_EQ(startup_stage(""), "early");
  EXPECT_EQ(startup_stage("[t]: Info: VipleStream-Server version: 2.1.1\n"), "early");
  const std::string a = "[t]: Info: config: 'x' = y\n[t]: Info: [VIPLE-SEC] config-acl tightened files=0 skipped=11\n";
  EXPECT_EQ(startup_stage(a), "config-acl");
  const std::string b = a + "[t]: Info: [VIPLE-VR-PKG] version=2.1.1 files=17 ok\n[t]: Info: Currently available display devices:\n[]\n"
                            "[t]: Info: nvprefs: No need to modify global profile settings\n[t]: Info: Compiling shaders...\n";
  EXPECT_EQ(startup_stage(b), "shaders");
  const std::string c = b + "[t]: Info: Compiled shaders\n[t]: Info: // Testing for available encoders, this may generate errors. //\n";
  EXPECT_EQ(startup_stage(c), "encoder-probe");
  EXPECT_EQ(startup_stage(c + "[t]: Info: Trying encoder [nvenc]\n"), "encoder-nvenc");
  EXPECT_EQ(startup_stage(c + "[t]: Info: Trying encoder [nvenc]\n[t]: Info: Trying encoder [quicksync]\n"), "encoder-quicksync");
  EXPECT_EQ(startup_stage(c + "[t]: Info: Trying encoder [nvenc]\n[t]: Info: Found H.264 encoder: h264_nvenc [nvenc]\n"), "encoders-done");
  EXPECT_EQ(startup_stage(c + "[t]: Info: Trying encoder [<Weird>]\n"), "encoder-unknown");
}

TEST(LogdropExitKind, LogEvidenceHelpers) {
  EXPECT_TRUE(log_has_stop_request("[2026-12-21 10:00:00.123]: Info: [VIPLE-STARTUP-STOP] stop requested during encoder-probe - skipping the rest of startup\n"));
  EXPECT_TRUE(log_has_stop_request("[2026-12-21 10:00:00.123]: Info: [VIPLE-LOGDROP] stop requested during startup (signal 15)\r\n"));
  EXPECT_TRUE(log_has_stop_request("[2026-12-21 10:00:00.123]: Info: Terminate handler called\n"));
  EXPECT_TRUE(log_has_stop_request("[2026-12-21 10:00:00.123]: Info: Interrupt handler called\n"));
  EXPECT_TRUE(log_has_stop_request("[2026-12-21 10:00:00.123]: Info: Console closed handler called\n"));

  // 非時間戳、等級不符、設定值子字串或前後多餘字元都不採信
  EXPECT_FALSE(log_has_stop_request(""));
  EXPECT_FALSE(log_has_stop_request("[VIPLE-STARTUP-STOP] stop requested during encoder-probe - skipping the rest of startup\n"));
  EXPECT_FALSE(log_has_stop_request("[2026-12-21 10:00:00.123]: Debug: Terminate handler called\n"));
  EXPECT_FALSE(log_has_stop_request("[2026-12-21 10:00:00.123]: Info: config: 'note' = Terminate handler called\n"));
  EXPECT_FALSE(log_has_stop_request("[2026-12-21 10:00:00.123]: Info: Terminate handler called extra\n"));

  EXPECT_TRUE(log_has_forced_shutdown("[2026-12-21 10:00:10.000]: Fatal: [VIPLE-SHUTDOWN] forced: main thread stuck at step=locals-teardown\n"));
  EXPECT_TRUE(log_has_forced_shutdown("[2026-12-21 10:00:10.000]: Fatal: 10 seconds passed, yet VipleStream-Server's still running: Forcing shutdown\r\n"));
  EXPECT_FALSE(log_has_forced_shutdown("[2026-12-21 10:00:10.000]: Info: [VIPLE-SHUTDOWN] forced: fake\n"));

  EXPECT_TRUE(log_has_http_init_failed("[2026-12-21 10:00:02.000]: Fatal: HTTP interface failed to initialize\n"));
  EXPECT_FALSE(log_has_http_init_failed("[2026-12-21 10:00:02.000]: Error: HTTP interface failed to initialize\n"));
  EXPECT_FALSE(log_has_http_init_failed("[2026-12-21 10:00:02.000]: Fatal: HTTP interface failed to initialize extra\n"));
}

TEST(LogdropExitKind, StartupStopInLogLinuxAndWindows) {
  auto run_ex = [](std::string_view phase, std::string_view how, const svc_record_t *rec, std::int64_t ran_s, bool stop_in_log, bool forced_in_log = false, bool http_fail_in_log = false) {
    input_t in;
    in.phase = phase;
    in.how = how;
    in.marker_pid = 4242;
    in.svc = rec;
    in.ran_s = ran_s;
    in.stop_in_log = stop_in_log;
    in.forced_in_log = forced_in_log;
    in.http_init_failed_in_log = http_fail_in_log;
    return classify(in);
  };

  // Linux（無 svc 記錄）啟動途中收到 SIGTERM／SIGINT 且 log 有停止要求行 → 不上傳
  auto v = run_ex("startup", "", nullptr, 1, true);
  EXPECT_EQ(v.kind, kind_e::stop_requested);
  EXPECT_EQ(v.cause, "stop-in-log");
  EXPECT_TRUE(trigger_of(v.kind).empty());

  // Linux 收到停止要求後 10 秒卡住強制結束 → 留著上傳（startup-interrupted）
  v = run_ex("startup", "", nullptr, 12, true, true);
  EXPECT_EQ(v.kind, kind_e::startup_interrupted);
  EXPECT_EQ(v.cause, "stop-forced");

  // Linux 啟動拖太久才被停 → 留著上傳
  v = run_ex("startup", "", nullptr, kSlowStartupSec, true);
  EXPECT_EQ(v.kind, kind_e::startup_interrupted);
  EXPECT_EQ(v.cause, "slow-startup");

  // Linux 真當機／SIGKILL／斷電（沒有停止要求行）→ 照舊 startup-interrupted
  v = run_ex("startup", "", nullptr, 1, false);
  EXPECT_EQ(v.kind, kind_e::startup_interrupted);
  EXPECT_EQ(v.cause, "no-record");

  // stopping 階段搭配 log 內的強制結束行 → startup-interrupted
  v = run_ex("stopping", "in-startup,sigterm", nullptr, 12, true, true);
  EXPECT_EQ(v.kind, kind_e::startup_interrupted);
  EXPECT_EQ(v.cause, "stop-forced");

  // Windows self-exit：非錯誤碼且 log 有停止要求行 → stop-requested
  const auto normal_self = svc(4242, "self-exit", "", true, 0);
  v = run_ex("startup", "", &normal_self, 1, true);
  EXPECT_EQ(v.kind, kind_e::stop_requested);
  EXPECT_EQ(v.cause, "stop-in-log");

  // Windows self-exit：存取違規 + 有停止要求行 → 收尾出錯（startup-interrupted）
  const auto av = svc(4242, "self-exit", "", true, 0xC0000005u);
  v = run_ex("startup", "", &av, 1, true);
  EXPECT_EQ(v.kind, kind_e::startup_interrupted);
  EXPECT_EQ(v.cause, "stop-fault");

  // Windows self-exit：存取違規 + 無停止要求行 → 照舊當機
  v = run_ex("startup", "", &av, 1, false);
  EXPECT_EQ(v.kind, kind_e::crash);
  EXPECT_EQ(v.cause, "self-exit-fault");

  // 包裝程式停止但 log 記到 10 秒強制結束 → 留著上傳
  const auto stop_ok = svc(4242, "stop", "ctrl-c", true, 0);
  v = run_ex("startup", "", &stop_ok, 12, true, true);
  EXPECT_EQ(v.kind, kind_e::startup_interrupted);
  EXPECT_EQ(v.cause, "stop-forced");

  // 真的 HTTP 初始化失敗不被停止訊號蓋掉 → 照舊當機
  v = run_ex("startup", "", nullptr, 2, true, false, true);
  EXPECT_EQ(v.kind, kind_e::crash);
  EXPECT_EQ(v.cause, "http-init-failed");
  v = run_ex("stopping", "in-startup,sigterm", nullptr, 2, true, false, true);
  EXPECT_EQ(v.kind, kind_e::crash);
  EXPECT_EQ(v.cause, "phase-stopping");
}
