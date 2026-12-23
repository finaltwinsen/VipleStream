/**
 * @file tests/unit/test_loggable_command.cpp
 * @brief 使用者指令寫進 log 的樣子（src/loggable_command.h）。§REVIEW-1224：參數、路徑與網址內容都不可以留下。
 */
#include "../tests_common.h"

#include <string>
#include <utility>

#include <src/loggable_command.h>

TEST(LoggableCommand, KeepsOnlyTheProgramNameAndLength) {
  const std::pair<const char *, const char *> cases[] = {
    {R"(curl.exe -H "Authorization: Bearer abc" https://example.test/on?token=abc)", "curl.exe +64 chars"},
    {R"("C:\Program Files\Tool Box\My Tool.exe" --password=hunter2)", "My Tool.exe +18 chars"},
    {R"(C:\Program Files\Tool Box\tool.exe --key abc)", "tool.exe +9 chars"},
    {R"(C:\Windows\System32\net use X: \\nas\share secret /user:bob)", "net +35 chars"},
    {"/usr/bin/setsid steam steam://rungameid/10", "setsid +26 chars"},
    {"steam://rungameid/10", "steam://... +20 chars"},
    {R"(C:\Tool Box\run.bat -x)", "run.bat +2 chars"},
    {R"(C:\Tool Box\My App.exe -x)", "<command> +25 chars"},
    {"notepad", "notepad"},
    {"  notepad  ", "notepad"},
    {"", "<empty>"},
  };
  for (const auto &[in, expect] : cases) {
    EXPECT_EQ(loggable::command(in), expect) << in;
  }
}

TEST(LoggableCommand, NeverPrintsSomethingThatIsNotAFileName) {
  const char *const cases[] = {
    "TOKEN=hunter2 ./run.sh",
    R"("curl https://example.test/on?token=hunter2")",
    R"("tool /flag hunter2")",
    "https://user:hunter2@example.test/x",
    "tool:hunter2",
    R"("unterminated hunter2)",
    R"(C:\tools\send hunter2 x.exe)",
    R"("C:\Tools\curl -u me:hunter2 x.exe")",
  };
  for (const auto *in : cases) {
    EXPECT_EQ(loggable::command(in).find("hunter2"), std::string::npos) << in << " -> " << loggable::command(in);
  }
}

TEST(LoggableFile, KeepsOnlyTheExtensionAndLength) {
  const std::pair<const char *, const char *> cases[] = {
    {R"(C:\Users\me\Documents\offer letter.PDF)", "ext=.pdf name_len=16"},
    {"/home/me/holiday.mp4", "ext=.mp4 name_len=11"},
    {"archive.tar.gz", "ext=.gz name_len=14"},
    {"Makefile", "ext=other name_len=8"},
    {".secret", "ext=other name_len=7"},
    {"note.confidential", "ext=other name_len=17"},
    {"trailing.", "ext=other name_len=9"},
    {"\xe5\xa0\xb1\xe5\x91\x8a.\xe6\xaa\x94", "ext=other name_len=10"},
    {"", "ext=other name_len=0"},
  };
  for (const auto &[in, expect] : cases) {
    EXPECT_EQ(loggable::file(in), expect) << in;
  }
}

TEST(LoggableCommand, ProgramTakesAWholePath) {
  EXPECT_EQ(loggable::program(R"(C:\Program Files\Tool Box\tool.exe)"), "tool.exe");
  EXPECT_EQ(loggable::program("/opt/x/run.sh"), "run.sh");
  EXPECT_EQ(loggable::program("steam://run/1"), "steam://...");
  EXPECT_EQ(loggable::program("/opt/x/"), "<command>");
}
