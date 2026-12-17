// cli_exit_test 的假相依：common-c 的連外函式、視窗環境探測、封面快取、命令列剖析。
// 其餘（ComputerManager、NvHTTP、StreamingPreferences…）都是真的。
#include "backend/boxartmanager.h"
#include "backend/sfenv.h"
#include "cli/commandlineparser.h"
#include "utils.h"

#include <Limelight.h>
#include <QElapsedTimer>

#include <atomic>
#include <chrono>
#include <thread>

extern std::atomic<int> g_StunMs[2];
extern std::atomic<int> g_StunCalls;
extern std::atomic<long long> g_StunDoneAt;
extern std::atomic<int> g_PortTests;
extern QElapsedTimer g_Clock;

extern "C" {
// 真的那一份最多等幾秒，而且不能中斷
int LiFindExternalAddressIP4(const char*, unsigned short, unsigned int* wanAddr)
{
    const int n = g_StunCalls++;
    std::this_thread::sleep_for(std::chrono::milliseconds(g_StunMs[n == 0 ? 0 : 1].load()));
    *wanAddr = 0x0100007f;
    g_StunDoneAt = g_Clock.elapsed();
    return 0;
}
unsigned int LiTestClientConnectivity(const char*, unsigned short, unsigned int)
{
    g_PortTests++;
    return 0;
}
const char* LiGetLaunchUrlQueryParameters(void)
{
    return "";
}
}

void BoxArtManager::deleteBoxArt(NvComputer*) {}

bool SfEnv::isSteamFrame()
{
    return false;
}

namespace WMUtils {
bool isRunningX11() { return false; }
bool isRunningWayland() { return false; }
bool isRunningWindowManager() { return true; }
bool isRunningDesktopEnvironment() { return true; }
bool isGpuSlow() { return false; }
bool isEglZink() { return false; }
}

void Utils::logDevEnvOverride(const char*) {}

ListCommandLineParser::ListCommandLineParser() : m_PrintCSV(false), m_Verbose(true) {}
ListCommandLineParser::~ListCommandLineParser() = default;
bool ListCommandLineParser::isPrintCSV() const { return m_PrintCSV; }
bool ListCommandLineParser::isVerbose() const { return m_Verbose; }
