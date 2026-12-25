/**
 * @file tests/unit/test_tailscale_cli.cpp
 * @brief Test src/tailscale_cli.h (§REVIEW-1224 S4-5).
 */
#include "../tests_common.h"

#include <utility>

#include <src/tailscale_cli.h>

TEST(TailscaleCli, TakesTheFolderOfTheService) {
  const std::pair<const wchar_t *, const wchar_t *> cases[] = {
    {LR"("C:\Program Files\Tailscale\tailscaled.exe")", LR"(C:\Program Files\Tailscale\tailscale.exe)"},
    {LR"("D:\Tools\Tail Scale\tailscaled.exe" --port 41641)", LR"(D:\Tools\Tail Scale\tailscale.exe)"},
    {LR"(C:\Program Files\Tailscale\tailscaled.EXE -x)", LR"(C:\Program Files\Tailscale\tailscale.exe)"},
    {LR"(  C:/ts/tailscaled.exe)", LR"(C:/ts/tailscale.exe)"},
  };
  for (const auto &[in, expect] : cases) {
    EXPECT_TRUE(tailscale_cli::beside_service(in) == expect);
  }
}

TEST(TailscaleCli, RejectsAnythingThatIsNotAFullPath) {
  const wchar_t *const cases[] = {
    L"",
    L"   ",
    L"tailscaled.exe",
    LR"(\tailscaled.exe)",
    LR"(..\tailscaled.exe)",
    LR"(C:tailscaled.exe)",
    LR"(\\server\share\tailscaled.exe)",
    LR"("C:\Program Files\Tailscale\tailscaled.exe)",
    LR"(C:\Program Files\Tailscale\)",
    LR"("")",
  };
  for (const auto *in : cases) {
    EXPECT_TRUE(tailscale_cli::beside_service(in).empty());
  }
}

TEST(TailscaleCli, WarnsOnlyWhenRunningAttended) {
  using tailscale_cli::stops_when_locked;
  EXPECT_TRUE(stops_when_locked("{\n\t\"WantRunning\": true,\n\t\"Hostname\": \"\"\n}"));
  EXPECT_TRUE(stops_when_locked("{\"WantRunning\":true,\"ForceDaemon\":false}"));
  EXPECT_FALSE(stops_when_locked("{\n\t\"WantRunning\": true,\n\t\"ForceDaemon\": true\n}"));
  EXPECT_FALSE(stops_when_locked("{\n\t\"WantRunning\": false\n}"));
  EXPECT_FALSE(stops_when_locked(""));
  EXPECT_FALSE(stops_when_locked("{\"WantRunning\""));
}
