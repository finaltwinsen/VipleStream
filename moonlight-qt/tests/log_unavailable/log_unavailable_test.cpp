// §LOGFIX-1215 LD-042：匿名 log 讀不到檔時的原因碼（backend/logunavailable.h）
#include "backend/logunavailable.h"
#include "backend/logdrop_exitmark.h"

#include <cstdio>
#include <cstring>
#include <string>

using namespace LogUnavailable;

static int s_Failed = 0;

static void expectStr(const char* what, const std::string& got, const std::string& want)
{
    if (got != want) {
        std::printf("FAIL %s: got \"%s\" want \"%s\"\n", what, got.c_str(), want.c_str());
        ++s_Failed;
    }
}

static void expectTrue(const char* what, bool ok)
{
    if (!ok) {
        std::printf("FAIL %s\n", what);
        ++s_Failed;
    }
}

int main()
{
    // 收件端用這個子字串判斷「整份都讀不到」：這次行程的每一種原因都要以它開頭
    const std::string mark = "[VIPLE-LOGDROP] log unavailable";
    const std::string prevMark = "[VIPLE-LOGDROP] previous log unavailable";

    // 這次行程沒有路徑：原因看開檔狀態
    expectStr("current/stderr", line(false, FileLogState::StderrRedirected, ReadFailure::NoPath),
              "[VIPLE-LOGDROP] log unavailable: stderr-redirected\n");
    expectStr("current/create", line(false, FileLogState::CreateFailed, ReadFailure::NoPath),
              "[VIPLE-LOGDROP] log unavailable: create-failed\n");
    expectStr("current/nobuild", line(false, FileLogState::NotCompiled, ReadFailure::NoPath),
              "[VIPLE-LOGDROP] log unavailable: no-file-log-build\n");
    expectStr("current/notstarted", line(false, FileLogState::NotStarted, ReadFailure::NoPath),
              "[VIPLE-LOGDROP] log unavailable: not-started\n");
    expectStr("current/open-nopath", line(false, FileLogState::Open, ReadFailure::NoPath),
              "[VIPLE-LOGDROP] log unavailable: no-path\n");

    // 有路徑但讀不到：原因看卡在哪一步，跟開檔狀態無關
    const FileLogState states[] = {FileLogState::NotStarted, FileLogState::Open, FileLogState::NotCompiled,
                                   FileLogState::StderrRedirected, FileLogState::CreateFailed};
    for (FileLogState st : states) {
        for (int prev = 0; prev < 2; ++prev) {
            expectStr("missing", reasonCode(prev != 0, st, ReadFailure::Missing), "file-missing");
            expectStr("open", reasonCode(prev != 0, st, ReadFailure::OpenFailed), "open-failed");
            expectStr("seek", reasonCode(prev != 0, st, ReadFailure::SeekFailed), "seek-failed");
        }
        // 上一輪的 log 找不到：不受這次行程的開檔狀態影響
        expectStr("previous/none", line(true, st, ReadFailure::NoPath),
                  "[VIPLE-LOGDROP] previous log unavailable: no-previous-file\n");
    }

    // 前綴、單行、沒有路徑分隔字元
    const ReadFailure failures[] = {ReadFailure::NoPath, ReadFailure::Missing, ReadFailure::OpenFailed, ReadFailure::SeekFailed};
    for (FileLogState st : states) {
        for (ReadFailure f : failures) {
            const std::string cur = line(false, st, f);
            const std::string prev = line(true, st, f);
            expectTrue("current prefix", cur.compare(0, mark.size() + 2, mark + ": ") == 0);
            expectTrue("previous prefix", prev.compare(0, prevMark.size() + 2, prevMark + ": ") == 0);
            for (const std::string& s : {cur, prev}) {
                expectTrue("one line", !s.empty() && s.back() == '\n' && s.find('\n') == s.size() - 1);
                expectTrue("no path chars", s.find('/') == std::string::npos && s.find('\\') == std::string::npos);
                expectTrue("has reason", s.size() > s.find(": ") + 3);
            }
        }
    }

    // 整數往返（main.cpp 以整數存狀態）；不認得的值當成還沒開始
    for (FileLogState st : states) {
        expectTrue("roundtrip", stateFromInt(static_cast<int>(st)) == st);
    }
    expectTrue("unknown int", stateFromInt(99) == FileLogState::NotStarted);
    expectTrue("negative int", stateFromInt(-1) == FileLogState::NotStarted);
    expectStr("stateName open", stateName(FileLogState::Open), "open");

    // ---- 執行中標記與「上次怎麼結束」的判定（backend/logdrop_exitmark.h）
    {
        using namespace LogDropExitMark;
        // 前景的內容和改之前一模一樣（其他平台不變）
        expectStr("compose fg", compose("VipleStream-1.log", Background::None), "log=VipleStream-1.log\n");
        expectStr("compose fg noname", compose("", Background::None), "1\n");
        expectStr("compose idle", compose("VipleStream-1.log", Background::Idle), "log=VipleStream-1.log\nbg=idle\n");
        expectStr("compose stream", compose("", Background::Stream), "1\nbg=stream\n");

        const Background all[] = {Background::None, Background::Idle, Background::Stream};
        for (Background b : all) {
            const Marker m = parse(compose("VipleStream-42.log", b));
            expectStr("roundtrip name", m.logName, "VipleStream-42.log");
            expectTrue("roundtrip bg", m.background == b);
        }
        // 舊格式、空檔、寫到一半、不認得的值：都當成前景＝當機
        expectTrue("old marker", classify(parse("1\n").background) == PreviousExit::Crash);
        expectTrue("empty marker", classify(parse("").background) == PreviousExit::Crash);
        expectTrue("torn marker", classify(parse("log=VipleStream-1.log\nbg=st").background) == PreviousExit::Crash);
        expectTrue("unknown bg", classify(parse("log=a\nbg=other\n").background) == PreviousExit::Crash);
        expectTrue("crlf", parse("log=a.log\r\nbg=idle\r\n").background == Background::Idle);
        expectStr("crlf name", parse("log=a.log\r\nbg=idle\r\n").logName, "a.log");
        expectStr("first log wins", parse("log=a\nlog=b\n").logName, "a");

        expectTrue("idle clean", classify(Background::Idle) == PreviousExit::Clean);
        expectTrue("stream killed", classify(Background::Stream) == PreviousExit::KilledInBackground);
        expectTrue("fg crash", classify(Background::None) == PreviousExit::Crash);

        expectTrue("worse 1", worse(PreviousExit::Clean, PreviousExit::Clean) == PreviousExit::Clean);
        expectTrue("worse 2", worse(PreviousExit::Clean, PreviousExit::KilledInBackground) == PreviousExit::KilledInBackground);
        expectTrue("worse 3", worse(PreviousExit::KilledInBackground, PreviousExit::Crash) == PreviousExit::Crash);
        expectTrue("worse 4", worse(PreviousExit::Crash, PreviousExit::Clean) == PreviousExit::Crash);

        expectTrue("prev crash", readsPreviousLog("crash"));
        expectTrue("prev killed", readsPreviousLog("killed-in-background"));
        expectTrue("prev session-end", !readsPreviousLog("session-end"));
        expectTrue("prev manual", !readsPreviousLog("manual"));
    }

    if (s_Failed != 0) {
        std::printf("log_unavailable: %d FAILED\n", s_Failed);
        return 1;
    }
    std::printf("log_unavailable: all passed\n");
    return 0;
}
