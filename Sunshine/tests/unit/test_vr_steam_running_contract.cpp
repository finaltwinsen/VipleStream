/**
 * @file tests/unit/test_vr_steam_running_contract.cpp
 * @brief Windows 判斷 Steam 是否執行：查詢失敗要保留 unknown、只剩 steamwebhelper.exe 也算在跑，
 *        且既有 steam_running() 呼叫端維持只看 steam.exe（需要 Windows API，改以原始碼契約測試）。
 */
#include <gtest/gtest.h>

#include <filesystem>
#include <fstream>
#include <sstream>
#include <string>
#include <vector>

namespace fs = std::filesystem;

namespace {
  std::string read_source(const char *rel) {
    std::vector<fs::path> bases;
#ifdef SUNSHINE_SOURCE_DIR
    bases.emplace_back(SUNSHINE_SOURCE_DIR);
#endif
    bases.push_back(fs::path(__FILE__).parent_path() / "../../..");
    bases.emplace_back("Sunshine");
    for (const auto &b : bases) {
      std::ifstream in(b / rel, std::ios::binary);
      if (in) {
        std::ostringstream ss;
        ss << in.rdbuf();
        std::string out = ss.str();
        std::string lf;
        lf.reserve(out.size());
        for (const char c : out) {
          if (c != '\r') {
            lf.push_back(c);
          }
        }
        return lf;
      }
    }
    return {};
  }

  std::string between(const std::string &s, const std::string &from, const std::string &to) {
    const auto a = s.find(from);
    if (a == std::string::npos) {
      return {};
    }
    const auto b = s.find(to, a + from.size());
    if (b == std::string::npos) {
      return {};
    }
    return s.substr(a, b - a);
  }
}  // namespace

TEST(VrSteamRunningContract, ProcessFailureIsUnknownAndWebHelperCountsAsRunning) {
  const std::string win = read_source("src/platform/windows/vr_platform_win.cpp");
  ASSERT_FALSE(win.empty());
  EXPECT_NE(win.find("bool for_each_process(F &&f)"), std::string::npos);
  const std::string running = between(win, "bool steam_running()", "/// §VR-RELAUNCH-DIAG");
  ASSERT_FALSE(running.empty());
  EXPECT_NE(running.find("console_procs(L\"steam.exe\")"), std::string::npos) << running;

  const std::string client = between(win, "std::optional<bool> steam_client_running()", "namespace {");
  ASSERT_FALSE(client.empty());
  EXPECT_NE(client.find("L\"steam.exe\""), std::string::npos) << client;
  EXPECT_NE(client.find("L\"steamwebhelper.exe\""), std::string::npos) << client;
  EXPECT_NE(client.find("if (!listed) {\n        return std::nullopt;"), std::string::npos) << client;
  EXPECT_NE(client.find("if (steam || helper) {\n        return true;"), std::string::npos) << client;

  const std::string orch = read_source("src/vr/vr_orchestrator.cpp");
  ASSERT_FALSE(orch.empty());
  const std::string state = between(orch, "steam_client_state_e steam_client_state()", "previous_run_gate_t wait_for_previous_steam_run");
  ASSERT_FALSE(state.empty());
  EXPECT_NE(state.find("platform::steam_client_running()"), std::string::npos) << state;
  EXPECT_NE(state.find("return steam_client_state_e::unknown;"), std::string::npos) << state;
  EXPECT_EQ(state.find("platform::steam_running()"), std::string::npos) << state;
}
