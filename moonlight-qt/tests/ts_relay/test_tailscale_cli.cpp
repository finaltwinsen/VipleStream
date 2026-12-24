// §REVIEW-1224 S4-5：從 Tailscale 服務的 ImagePath 推出同一個資料夾的 tailscale.exe。
//
// 受測的標頭由編譯命令的 -DTSCLI_HEADER 指定（client 的 app/backend/tailscalecli.h 與
// host 的 Sunshine/src/tailscale_cli.h 內容相同，兩份都跑；建置方式見同目錄的 run_tests.sh）。

#ifndef TSCLI_HEADER
#define TSCLI_HEADER "../../app/backend/tailscalecli.h"
#endif
#include TSCLI_HEADER

#include <cstdio>

namespace {

int g_Checks = 0;
int g_Failures = 0;
const char* g_Case = "";

void expect(const wchar_t* in, const wchar_t* want)
{
    const std::wstring got = tailscale_cli::beside_service(in);
    if (got != want) {
        g_Failures++;
        std::printf("FAIL %s: got [%ls], want [%ls]\n", g_Case, got.c_str(), want);
    }
    g_Checks++;
}

void testTakesFolderOfService()
{
    g_Case = "service path -> same folder tailscale.exe";
    expect(L"\"C:\\Program Files\\Tailscale\\tailscaled.exe\"",
           L"C:\\Program Files\\Tailscale\\tailscale.exe");
    expect(L"\"D:\\Tools\\Tail Scale\\tailscaled.exe\" --port 41641",
           L"D:\\Tools\\Tail Scale\\tailscale.exe");
    expect(L"\"C:\\Users\\some user\\AppData\\Local\\Tailscale\\tailscaled.exe\" --tun=userspace-networking",
           L"C:\\Users\\some user\\AppData\\Local\\Tailscale\\tailscale.exe");
    expect(L"C:\\Program Files\\Tailscale\\tailscaled.EXE -x",
           L"C:\\Program Files\\Tailscale\\tailscale.exe");
    expect(L"C:\\Program Files\\Tailscale\\tailscaled.exe",
           L"C:\\Program Files\\Tailscale\\tailscale.exe");
    expect(L"  C:/ts/tailscaled.exe",
           L"C:/ts/tailscale.exe");
    expect(L"  \"C:\\Tailscale\\tailscaled.exe\"  ",
           L"C:\\Tailscale\\tailscale.exe");
}

void testRejectsNotFullPath()
{
    g_Case = "rejects not a full path";
    const wchar_t* const cases[] = {
        L"",
        L"   ",
        L"tailscaled.exe",
        L"\\tailscaled.exe",
        L"..\\tailscaled.exe",
        L"C:tailscaled.exe",
        L"\\\\server\\share\\tailscaled.exe",
        L"\"C:\\Program Files\\Tailscale\\tailscaled.exe",
        L"\"C:\\Program Files\\Tailscale\\\"",
        L"\"\"",
        L"%ProgramFiles%\\Tailscale\\tailscaled.exe",
    };
    for (const auto* in : cases) {
        expect(in, L"");
    }
}

}  // namespace

int main()
{
    testTakesFolderOfService();
    testRejectsNotFullPath();
    std::printf("ts_relay tailscale cli: %d checks, %d failure(s)\n", g_Checks, g_Failures);
    return g_Failures == 0 ? 0 : 1;
}
