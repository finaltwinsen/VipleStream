#include "ViewPhase.h"  // §VIEW-PHASE
#include "session.h"
#include "startupsummary.h"
#include "autoreconnect.h"         // §AUTO-RECONNECT
#include "transitiontips.h"        // §TIPS
#include "launcherrorpolicy.h"
#include "frucfpspolicy.h"
#include "frucsrvtriple.h"  // §FRUC-SRV-3X
#include "frucpresentpace.h"  // §REVIEW-1224 P6-1
#include "video/flatmvstore.h"  // §FLAT-FRUC-SRV
#include "settings/defaultbitrate.h"  // §FLAT-SYNTH：頭盔一律兩倍，不讀存的三倍
#include "netpathcount.h"
#include "flatmlpolicy.h"        // §FLAT-ML／§FLAT-REPAIR-TS
#include "displaymodepolicy.h"   // §STALL-MODESET
#include "inputstallpolicy.h"    // §LOGFIX-1215 LD-040
#include <chrono>
#include <cstdlib>
#include <thread>
#include <mutex>
#include <condition_variable>
#include "backend/nvcomputer.h"
#include "backend/identitymanager.h"
#include "backend/relaylookup.h"
#include "backend/relaytcptunnel.h"
#include "backend/relayudptunnel.h"
#include "backend/relaystreamplan.h"
#include "backend/relaytunnelpeers.h"
#include "settings/streamingpreferences.h"
#include "streaming/streamutils.h"
#include "streaming/transfer/filetransferclient.h"
#include "streaming/video/overlaymanager.h"
#include "backend/richpresencemanager.h"
#include "backend/hidprobe.h"   // §HID-PROBE
#include "backend/sfenv.h"      // §SF-ENV（M2a）
#include "backend/logdrop.h"    // §LOGDROP
#include "backend/hostoutdated.h"  // §REVIEW-1224 P6-1：太舊的主機不送精確幀率
#include "backend/vrhosthold.h" // §VR-HOST-ACTION
#include "backend/vrcompatretry.h" // §VR-COMPAT-RETRY
#include <cstdio>
#include <QCryptographicHash>
#include <QRandomGenerator>
#include <QSet>
#include <QJsonDocument>
#include <QJsonObject>
#include <QStandardPaths>
#include <QDir>
#include <QFile>
#ifdef HAVE_OPENXR
#include "streaming/xr/xrcontext.h"  // §VR M3a X1
#include "streaming/xr/xrhotkeyspanel.h"  // §XR-HOTKEYS
#include <QFile>
#endif

#include <Limelight.h>
#ifdef VIPLE_MPQUIC
#include "QuicCertPin.h"  // §QUIC-PIN（T59）：經中繼的指紋可信度
#endif
#include "HolePunch.h"  // VipleStream: LocalControlPort global
#include "SDL_compat.h"
#include "utils.h"
#include "decprobestore.h"  // §DEC-PROBE-STORE
#include "version_string.h"
#include "streaming/codecrequest.h"  // §CODEC-LOG：指定的影像編碼有沒有被換掉（只靠 Limelight.h）
#include "streaming/vr/vrcodecoffer.h"  // §VR-DUAL-OFFER（只靠 Limelight.h、VipleVr.h）
#include "streaming/vr/vrdecstall.h"  // §VR-DEC-STALL：VrDecStallStats
#include "streaming/vr/vrdechang.h"  // §VR-DEC-HANG：VrDecHangStats
#include "streaming/vr/vrdevsession.h"  // §VR-DEV-NOLEARN：/launch 的 vrDev 遮罩
#include "streaming/xr/xrendnotice.h"  // §VR-GAME-STUCK-NOTIFY：IDLE 帶的結束原因（23／28）
#include "streaming/xr/xrstatuspanel.h"  // §VR-HUD：「串流狀態」面板（不依賴 OpenXR）
#include "streaming/xr/xrloopwait.h"  // §XR-LOOP-WAIT：XR 主迴圈等待（純邏輯，不依賴 SDL／Qt）

#include <map>
#include <memory>
#include <tuple>
#ifdef Q_OS_UNIX
#include <cerrno>
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>
#endif

#ifdef HAVE_FFMPEG
#include "video/ffmpeg.h"
#include "backend/tailscalepath.h"
#include "streaming/batterymonitor.h"  // §VR-LOWBATT
#include "streaming/vr/vrnetmode.h"  // §VR-NETSEL
#include "streaming/vr/vrnetbench.h"  // §VR-NETBENCH
#include "streaming/vr/vrgamemv.h"  // §VR-GAME-MV（M-MV2）
#include "streaming/vr/vrdualeye.h"  // §VR-DUAL-EYE
#include "streaming/vr/vrlosshold.h"  // §VR-LOSS-HOLD-SHOW
#include "streaming/audio/miccapture.h"  // §VR-MIC
#endif

#include "streaming/xr/xrrateauto.h"  // §VR-SYNTH-AUTO：xrrate::SynthGate（header-only，不依賴 OpenXR）

// §VR-SYNTH-AUTO／§VR-MV-HALF（2026-12-05）：設定是「自動」的場次怎麼向 host 要協力向量。
// 協力向量只能在開場協商，而 vrSrvFruc=1 是「每一張都算、都送」（向量的流量照影像碼率給預算，10～20 Mbps 時約一成五，
// 另外佔 host 的 GPU）；自動的場次大部分時間在全速，那一段用不到向量。所以自動的場次不帶 vrSrvFruc=1，改帶
// vrMvHalf=1：懂的 host 回 vrSrvFruc=1;vrMvHalf=1，只在它把串流降成半速的那一段才算、才送，全速的那一段在線路上和
// 以前一個位元組都不差；舊 host 不認得這個 key（等於沒要向量）→ 回覆裡沒有 → 半速的那一段照舊用頭盔自己估的位移。
// 要不要帶、host 同不同意的規則在 xrrate::SynthGate（asksHostHalfVectors／hostHalfVectorsAgreed）。

#ifdef HAVE_SLVIDEO
#include "video/slvid.h"
#endif

#ifdef Q_OS_WIN32
#include <windows.h>
#include <SDL_syswm.h>   // §INPUT-STALL watchdog 需要 HWND
#include "video/renderwindow.h"  // §WIN-RESCUE
#include <dbghelp.h>     // §INPUT-STALL 主執行緒堆疊擷取
#include <wct.h>         // §INPUT-STALL 等待鏈（Wait Chain Traversal，advapi32）
#include <cstdarg>
#include <string>
#include <QDateTime>
#include <QCoreApplication>
#include "path.h"        // §INPUT-STALL 不輪替的紀錄檔放在 log 目錄
#ifdef _MSC_VER
#pragma comment(lib, "dbghelp.lib")
#pragma comment(lib, "advapi32.lib")
#endif
// Scaling the icon down on Win32 looks dreadful, so render at lower res
#define ICON_SIZE 32
#else
#define ICON_SIZE 64
#endif

// §INPUT-STALL 診斷（2026-09-21 鍵鼠斷續事故）：主執行緒是鍵鼠事件唯一入口，
// 影像卻由 Pacer 執行緒繪製——主執行緒短暫卡住時畫面照常、鍵鼠「短暫失控後
// 恢復」。既有 log 沒有主迴圈節拍，這裡用獨立 watchdog 執行緒量測：主迴圈
// 每圈更新 s_LoopBeat / s_LoopPhase（-1 = 在 SDL_WaitEventTimeout 內；否則為
// 正在分派的 SDL 事件型別，SDL_USEREVENT 以 0x10000|code 表示）。watchdog 每
// 10 ms 檢查，節拍停滯 ≥50 ms 且「停滯期間有使用者輸入」（GetLastInputInfo，
// 合成輸入也算）且本視窗在前景時記一筆 [VIPLE-INPUT-STALL]，恢復時再記總長。
// 停在 wait 相位＝卡在 SDL 內部（PumpEvents／joystick／hidapi 列舉）；停在
// 事件相位＝我們自己的 handler。純閒置不會誤報。
// §LOGFIX-1215 LD-040：「純閒置不會誤報」當時並不成立——游標沒被擷取時，使用者在視窗外移動滑鼠就會被算成
// 「有輸入」，而主執行緒只是照常在等。判定已搬到 inputstallpolicy.h：wait 相位要停滯超過「等待上限＋50 ms」
// 才算，其他相位不變；一筆停頓只印一行（恢復時），第 10 筆以後進 60 秒摘要。
// 只在 Windows 啟動：「停滯期間有使用者輸入」與「本視窗在前景」都靠 Win32 API 判斷，堆疊擷取也是。其他平台
// 沒有這兩個條件，只能退成「事件處理 ≥50 ms 就報」——重建解碼器、XR session 重建這類本來就會超過 50 ms 的
// 正常處理全被印成 "with user input pending"，又沒有堆疊可查，是純誤報。所以非 Windows 不開 watchdog 執行緒
// （節拍與相位照樣更新，只是兩次 atomic 寫入，沒有人讀）。
#include <atomic>


namespace {
std::atomic<uint32_t> s_LoopBeat {0};
std::atomic<int32_t>  s_LoopPhase {-2};   // -3 迴圈開頭（等待之前的輪詢）, -2 未啟動, -1 wait, >=0 事件
std::atomic<bool>     s_StallWatchdogRun {false};
// §INPUT-STALL-WAKE（12-03）：主迴圈每次從 SDL 等待回來時記下的狀態（主執行緒寫、watchdog 的 recovered 行讀）。
//   s_WakeKind：1＝被事件叫醒、2＝逾時；s_WakeWaitMs：這次等了多久；
//   s_WakeQueuedInput：醒來當下 SDL 佇列裡還在排隊的鍵鼠事件數（含這次拿到的那筆）；
//   s_WakeOldestQueuedMs：其中最舊一筆在 SDL 佇列裡等了多久（SDL 的時間戳＝推進佇列的時刻）；
//   s_WakeRelMouse：relative mouse 狀態。
std::atomic<int>      s_WakeKind {0};
std::atomic<uint32_t> s_WakeWaitMs {0};
std::atomic<int>      s_WakeQueuedInput {0};
std::atomic<uint32_t> s_WakeOldestQueuedMs {0};
std::atomic<int>      s_WakeRelMouse {-1};
// §LOGFIX-1215 LD-040：主迴圈等待事件的上限。看門狗的判定要用同一個數字（等待相位要停滯超過
// 「這個上限＋50 ms」才算停頓，見 inputstallpolicy.h），所以從主迴圈裡搬出來共用。數值的理由見主迴圈的
// SDL_WaitEventTimeout 上方。
#ifdef Q_OS_WIN32
constexpr int kMainLoopWaitCapMs = 16;
#else
constexpr int kMainLoopWaitCapMs = 1000;
#endif
// §XR-LOOP-WAIT（2026-12-24）：SDL 的 offscreen／dummy video driver 沒有平台事件等待，SDL_WaitEventTimeout 會退成
// 每 1 ms 醒一次輪詢（開發機量到待機約 1.4% 單核心）。這兩個 driver 沒有 OS 事件、所有事件都經 SDL_PushEvent 進來
// （XR frame thread、控制器讀取執行緒、連線／結束回呼），所以 XR 主迴圈改用自己的條件變數等：SDL event watch
// 叫醒，最久等 kMainLoopWaitCapMs。
std::mutex              s_LoopWakeMutex;
std::condition_variable s_LoopWakeCv;
std::atomic<uint32_t>   s_LoopWakeGen {0};

int SDLCALL loopEventWatchWake(void*, SDL_Event* event)
{
    if (event == nullptr) {
        return 0;
    }
    {
        std::lock_guard<std::mutex> lk(s_LoopWakeMutex);
        s_LoopWakeGen.fetch_add(1, std::memory_order_acq_rel);
    }
    s_LoopWakeCv.notify_all();
    return 0;
}

// §XR-LOOP-WAIT：等事件（回傳值同 SDL_WaitEventTimeout：1＝拿到事件、0＝逾時）。waitMs 一定有上限。
static int waitEventOwn(uint32_t waitMs, SDL_Event* event)
{
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(waitMs);
    uint32_t seen = s_LoopWakeGen.load(std::memory_order_acquire);
    for (;;) {
        if (SDL_PollEvent(event) > 0) {
            return 1;
        }
        if (waitMs == 0 || std::chrono::steady_clock::now() >= deadline) {
            return 0;
        }
        bool woke = false;
        {
            // 不持 s_LoopWakeMutex 呼叫任何 SDL API：推事件的執行緒可能拿著 SDL 的佇列鎖再進 event watch 等這把鎖
            std::unique_lock<std::mutex> lk(s_LoopWakeMutex);
            woke = s_LoopWakeCv.wait_until(lk, deadline, [&] {
                return s_LoopWakeGen.load(std::memory_order_acquire) != seen;
            });
            if (woke) {
                seen = s_LoopWakeGen.load(std::memory_order_acquire);
            }
        }
        if (woke) {
            // SDL 2 先叫 event watch 才把事件放進佇列：剛醒來可能還看不到，讓一下再看。
            // 事件被過濾掉、始終沒入列時最多多花幾毫秒，回上面繼續等
            for (int i = 0; i < 5; ++i) {
                if (SDL_PollEvent(event) > 0) {
                    return 1;
                }
                if (std::chrono::steady_clock::now() >= deadline) {
                    return 0;
                }
                if (i == 0) {
                    std::this_thread::yield();
                }
                else {
                    std::this_thread::sleep_for(std::chrono::milliseconds(1));
                }
            }
        }
    }
}
#ifdef Q_OS_WIN32
// §LOGFIX-1215 LD-040 late wake：等待逾時回來的那一刻，輸入其實已經在排隊的次數（主執行緒寫、watchdog 讀；只有 Windows 量）。
//   s_LateWakeSdl：已經在 SDL 佇列裡（別的執行緒推進來、沒叫醒等待）；
//   s_LateWakeWin：還在 Win32 訊息佇列裡（被看過的訊息不再喚醒 MsgWaitForMultipleObjects）；
//   s_LateWakeMaxQueuedMs：其中 SDL 佇列那一類最舊一筆等了多久的最大值。
std::atomic<uint32_t> s_LateWakeSdl {0};
std::atomic<uint32_t> s_LateWakeWin {0};
std::atomic<uint32_t> s_LateWakeMaxQueuedMs {0};
std::atomic<uint32_t> s_LateWakeSamples {0};   // 逾時回來的次數＝量了幾次（分母）
HWND                  s_StallWatchdogHwnd = nullptr;
DWORD                 s_StallMainThreadId = 0;
static uint32_t stallNowMs() { return GetTickCount(); }   // 與 GetLastInputInfo 同時基

// §INPUT-STALL-DISPLAY：高位 bit 32 表示收過螢幕變更事件，低 32 位是 stallNowMs() 時戳。
// 用單一 atomic 寫入避免 event watch 與 watchdog 之間讀到一半狀態；回呼內不做其他事。
std::atomic<uint64_t> s_LastDisplayChange {0};

static int SDLCALL stallDisplayEventWatch(void*, SDL_Event* event)
{
    if (event == nullptr) {
        return 0;
    }
    // 任何非 NONE 的 SDL_DISPLAYEVENT（含 CONNECTED／DISCONNECTED／ORIENTATION／MOVED 及 sdl2-compat 轉送的模式變更）
    // 或視窗換螢幕都算螢幕變更，讓改解析度觸發的 WM_DISPLAYCHANGE 停頓也能標記為 displayChange=1。
    const bool isDisplay =
        (event->type == SDL_DISPLAYEVENT && event->display.event != SDL_DISPLAYEVENT_NONE)
#if SDL_VERSION_ATLEAST(2, 0, 18)
        || (event->type == SDL_WINDOWEVENT &&
            event->window.event == SDL_WINDOWEVENT_DISPLAY_CHANGED)
#endif
        ;
    if (isDisplay) {
        s_LastDisplayChange.store((1ULL << 32) | static_cast<uint64_t>(stallNowMs()), std::memory_order_relaxed);
    }
    return 0;
}

// §INPUT-STALL 堆疊擷取（2026-09-22；2026-11-20 改寫）：儀器化第一晚抓到 26 次主迴圈停頓，每次都
// 固定 ≈2016 ms、phase 全是 SDL_WaitEventTimeout（卡在 SDL 內部），log 前後沒有任何
// 觸發事件。要知道是 SDL 的哪條路（hidapi 列舉／DirectInput／WGI／訊息泵）只能看堆疊。
// 兩個月下來證據一筆都沒留住（log 只保留幾份、CLI 串流只寫 stdout），所以 11-20 起：
//   - 一次停頓抄兩次（≥300 ms 與 ≥1000 ms，兩次至少相隔 700 ms）：最上面幾格相同＝卡在同一個呼叫；不同＝一連串慢呼叫。
//   - 每一格都印「模組+RVA」，SDL3.dll 沒有 PDB 也能拿同版符號離線解；解得到符號時一併印。
//   - 印主執行緒的等待鏈（Wait Chain Traversal）：跨行程的等待（輸入法／hook／SendMessage／ALPC）
//     鏈上會出現別的行程；卡在同步 IOCTL 時鏈上只有本執行緒。
//   - 同樣內容附加寫進 log 目錄下不輪替的 input-stall.log（上限 1 MB，滿了只留後半）。
// §LOGHYG-STALL（2026-11-27）：這批 log 顯示一位使用者 90 分鐘內 19 次停頓、每次 24 行堆疊、單檔 454 行。
//   完整堆疊改成「這次執行第一次停頓」與之後「每 60 秒最多一次」，其餘只印觸發行與 recovered 行
//   （時間、時長、phase 都還在），input-stall.log 也只收真的有抄堆疊的那幾筆。
// 全部在 watchdog 執行緒上做。主執行緒被暫停的那一小段只做三件不拿使用者態鎖、不配置記憶體的事：
// GetThreadContext、VirtualQuery（都是系統呼叫）、把堆疊記憶體 memcpy 到靜態緩衝區。展開堆疊
// （StackWalk64 會進 dbghelp，可能配置記憶體、拿 loader 相關的鎖）一律等恢復主執行緒之後，
// 對著那份副本做——主執行緒若正拿著 heap 鎖被暫停，在暫停期間配置記憶體就是死結。
// dbghelp 非 thread-safe，只在 watchdog 執行緒使用。
// §REVIEW-1120 第三輪 C43：等待鏈在恢復主執行緒後立刻抓（展開堆疊、解符號之前），節點先放靜態緩衝區、晚點才格式化
struct StallWaitChain {
    bool ok = false;
    const char* failed = nullptr;  // 失敗的 API 名稱
    DWORD err = 0;
    DWORD count = 0;
    BOOL cycle = FALSE;
    bool beatMoved = false;        // 抓完時主迴圈已經恢復（這份等待鏈可能已經不是停頓當下的狀態）
};

struct StallStack {
    DWORD64 pcs[32];
    int n;
    bool movedAtSuspend;  // §REVIEW-1120 第三輪 C43：暫停主執行緒當下節拍已經變了＝抄到的不是停頓現場
    StallWaitChain wct;
};

static constexpr uint32_t kStallCapture1Ms = 300;
static constexpr uint32_t kStallCapture2Ms = 1000;
// §REVIEW-1120 第三輪 C38：第二次至少要比第一次晚這麼久。停頓常在主迴圈閒置（SDL_WaitEventTimeout 最多約 1 秒）之後才被
// 回報，那時 stale 早就過了 300 ms，兩個門檻會在相鄰兩輪（約 10 ms）先後成立，兩份堆疊必然相同，看不出是不是同一個呼叫
static constexpr uint32_t kStallCaptureGapMs = 700;
// 等待鏈的節點（只有 watchdog 執行緒讀寫）
static WAITCHAIN_NODE_INFO s_StallWctNodes[WCT_MAX_NODE_COUNT];
static constexpr qint64 kStallFileMaxBytes = 1024 * 1024;

// 主執行緒堆疊的副本（只有 watchdog 執行緒讀寫；256 KB 足夠涵蓋 32 格）
static BYTE    s_StallStackCopy[256 * 1024];
static DWORD64 s_StallStackCopyBase = 0;
static SIZE_T  s_StallStackCopyLen = 0;

// StackWalk64 的記憶體讀取：落在副本範圍內的從副本讀（主執行緒已經繼續跑，現場的堆疊內容可能變了），
// 其餘（程式碼、unwind 資料）直接讀行程本身。
static BOOL CALLBACK stallReadMemory(HANDLE hProcess, DWORD64 addr, PVOID buf, DWORD size, LPDWORD bytesRead)
{
    if (addr >= s_StallStackCopyBase) {
        const DWORD64 off = addr - s_StallStackCopyBase;
        if (off < s_StallStackCopyLen && size <= s_StallStackCopyLen - off) {
            memcpy(buf, s_StallStackCopy + off, size);
            if (bytesRead) *bytesRead = size;
            return TRUE;
        }
    }
    SIZE_T got = 0;
    const BOOL ok = ReadProcessMemory(hProcess, (LPCVOID)(uintptr_t)addr, buf, size, &got);
    if (bytesRead) *bytesRead = (DWORD)got;
    return ok;
}

// 印一行到一般 log，同時（rec 不為空時）累積到要寫進 input-stall.log 的文字
static void stallEmit(std::string* rec, const char* fmt, ...)
{
    char line[640];
    va_list ap;
    va_start(ap, fmt);
    SDL_vsnprintf(line, sizeof(line), fmt, ap);
    va_end(ap);
    SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION, "[VIPLE-INPUT-STALL] %s", line);
    if (rec != nullptr) {
        rec->append(line);
        rec->push_back('\n');
    }
}

// §LOGFIX-1215 LD-040：只累積到 input-stall.log 的文字、不印到一般 log（限量後被省略的堆疊格）
static void stallEmitFileOnly(std::string* rec, const char* fmt, ...)
{
    if (rec == nullptr) return;
    char line[640];
    va_list ap;
    va_start(ap, fmt);
    SDL_vsnprintf(line, sizeof(line), fmt, ap);
    va_end(ap);
    rec->append(line);
    rec->push_back('\n');
}

// 附加寫入 input-stall.log（watchdog 執行緒；主執行緒此時沒有被暫停）。超過上限時只留後半。
static void stallAppendToFile(const std::string& rec)
{
    if (rec.empty()) return;
    static const QString s_path = QDir(Path::getLogDir()).filePath(QStringLiteral("input-stall.log"));
    QFile f(s_path);
    if (f.size() > kStallFileMaxBytes) {
        QByteArray tail;
        if (f.open(QIODevice::ReadOnly)) {
            f.seek(f.size() - kStallFileMaxBytes / 2);
            tail = f.readAll();
            f.close();
            const int nl = tail.indexOf('\n');
            if (nl >= 0) tail.remove(0, nl + 1);   // 從完整的一行開始
        }
        if (f.open(QIODevice::WriteOnly | QIODevice::Truncate)) {
            f.write("[older entries trimmed]\n");
            f.write(tail);
            f.close();
        }
    }
    if (f.open(QIODevice::WriteOnly | QIODevice::Append)) {
        f.write(rec.data(), (qint64)rec.size());
        f.close();
    }
}

// 主執行緒的等待鏈（同步查詢、唯讀；不需要暫停主執行緒）。只抓、不格式化（節點放 s_StallWctNodes）：
// 要在主執行緒剛恢復、還沒做任何慢的事（載入符號、展開堆疊）之前呼叫，才是停頓當下的狀態。
// COM 的等待要另外註冊 ole32 的 callback 才展得開，這裡沒有做：鏈上會停在 COM 節點，看得到「在等 COM」但看不到對方是誰。
static void stallReadWaitChain(StallWaitChain* w, uint32_t stalledBeat)
{
    *w = StallWaitChain();
    if (s_StallMainThreadId == 0) return;
    HWCT wct = OpenThreadWaitChainSession(0, nullptr);
    if (wct == nullptr) {
        w->failed = "OpenThreadWaitChainSession";
        w->err = GetLastError();
        return;
    }
    DWORD count = WCT_MAX_NODE_COUNT;
    if (!GetThreadWaitChain(wct, 0, WCTP_GETINFO_ALL_FLAGS, s_StallMainThreadId, &count, s_StallWctNodes, &w->cycle)) {
        w->failed = "GetThreadWaitChain";
        w->err = GetLastError();
    }
    else {
        w->ok = true;
        w->count = count > WCT_MAX_NODE_COUNT ? WCT_MAX_NODE_COUNT : count;   // 鏈比緩衝區長時 count 回報實際長度
    }
    CloseThreadWaitChainSession(wct);
    w->beatMoved = s_LoopBeat.load() != stalledBeat;
}

// 暫停主執行緒、抄暫存器與堆疊記憶體、恢復，之後才展開。回傳格數（0 = 沒抄到）。
// stalledBeat＝停頓中的節拍值：暫停當下（ResumeThread 之前）就比對，抄到的是不是停頓現場以那一刻為準（C43）
static void stallCaptureMainThreadStack(StallStack* out, uint32_t stalledBeat)
{
    out->n = 0;
    out->movedAtSuspend = false;
    out->wct = StallWaitChain();
    if (s_StallMainThreadId == 0) return;
    HANDLE hThread = OpenThread(THREAD_GET_CONTEXT | THREAD_SUSPEND_RESUME | THREAD_QUERY_INFORMATION,
                                FALSE, s_StallMainThreadId);
    if (hThread == nullptr) {
        stallReadWaitChain(&out->wct, stalledBeat);  // 堆疊抄不到，等待鏈照樣抓
        return;
    }

    // 符號引擎先初始化好（會配置記憶體、載入模組清單），不可留到暫停期間
    static bool s_symInit = false;
    if (!s_symInit) {
        SymSetOptions(SYMOPT_UNDNAME | SYMOPT_DEFERRED_LOADS | SYMOPT_NO_PROMPTS);
        SymInitialize(GetCurrentProcess(), nullptr, TRUE);
        s_symInit = true;
    }

    CONTEXT ctx;
    ZeroMemory(&ctx, sizeof(ctx));
    ctx.ContextFlags = CONTEXT_CONTROL | CONTEXT_INTEGER;
    bool haveCtx = false;
    s_StallStackCopyBase = 0;
    s_StallStackCopyLen = 0;

    // ── 暫停期間：不配置記憶體、不印 log、不呼叫 dbghelp ──
    if (SuspendThread(hThread) != (DWORD)-1) {
        if (GetThreadContext(hThread, &ctx)) {
            haveCtx = true;
#if defined(_M_X64)
            const uintptr_t sp = (uintptr_t)ctx.Rsp;
#elif defined(_M_ARM64)
            const uintptr_t sp = (uintptr_t)ctx.Sp;
#else
            const uintptr_t sp = (uintptr_t)ctx.Esp;
#endif
            // 堆疊已提交的部分（sp 所在頁到堆疊底）是同一個區域；只抄到區域結尾，不會讀到未提交的頁
            MEMORY_BASIC_INFORMATION mbi;
            if (VirtualQuery((LPCVOID)sp, &mbi, sizeof(mbi)) == sizeof(mbi) && mbi.State == MEM_COMMIT &&
                    !(mbi.Protect & (PAGE_GUARD | PAGE_NOACCESS))) {
                const uintptr_t end = (uintptr_t)mbi.BaseAddress + mbi.RegionSize;
                SIZE_T len = end > sp ? (SIZE_T)(end - sp) : 0;
                if (len > sizeof(s_StallStackCopy)) len = sizeof(s_StallStackCopy);
                memcpy(s_StallStackCopy, (const void*)sp, len);
                s_StallStackCopyBase = (DWORD64)sp;
                s_StallStackCopyLen = len;
            }
        }
        out->movedAtSuspend = s_LoopBeat.load() != stalledBeat;   // atomic 讀取：不拿鎖、不配置記憶體
        ResumeThread(hThread);
    }
    // ── 主執行緒已恢復 ──
    // 等待鏈立刻抓：下面的 SymRefreshModuleList／StackWalk64 第一次碰到某個模組時要載入符號，可能花上幾百毫秒
    stallReadWaitChain(&out->wct, stalledBeat);

    if (haveCtx && s_StallStackCopyLen > 0) {
        // §REVIEW-1120：SymInitialize 只在第一次擷取時列模組，之後才載入的 DLL（驅動的 user-mode 元件、輸入法、
        // 外掛）不在清單裡，StackWalk64 查不到 unwind 資料就在那一格斷掉。每次展開前補一次。
        // 放在恢復主執行緒之後：暫停期間不可呼叫 dbghelp（它會配置記憶體、可能等 loader lock）；暫存器與堆疊也已經
        // 抄好，這裡就算被擋住也只是延後展開，不影響擷取時刻。失敗就照舊用舊清單，回傳值不看。
        SymRefreshModuleList(GetCurrentProcess());
        STACKFRAME64 sf;
        ZeroMemory(&sf, sizeof(sf));
#if defined(_M_X64)
        const DWORD machine = IMAGE_FILE_MACHINE_AMD64;
        sf.AddrPC.Offset = ctx.Rip;
        sf.AddrFrame.Offset = ctx.Rbp;
        sf.AddrStack.Offset = ctx.Rsp;
#elif defined(_M_ARM64)
        const DWORD machine = IMAGE_FILE_MACHINE_ARM64;
        sf.AddrPC.Offset = ctx.Pc;
        sf.AddrFrame.Offset = ctx.Fp;
        sf.AddrStack.Offset = ctx.Sp;
#else
        const DWORD machine = IMAGE_FILE_MACHINE_I386;
        sf.AddrPC.Offset = ctx.Eip;
        sf.AddrFrame.Offset = ctx.Ebp;
        sf.AddrStack.Offset = ctx.Esp;
#endif
        sf.AddrPC.Mode = sf.AddrFrame.Mode = sf.AddrStack.Mode = AddrModeFlat;
        while (out->n < (int)(sizeof(out->pcs) / sizeof(out->pcs[0])) &&
               StackWalk64(machine, GetCurrentProcess(), hThread, &sf, &ctx, stallReadMemory,
                           SymFunctionTableAccess64, SymGetModuleBase64, nullptr) &&
               sf.AddrPC.Offset != 0) {
            out->pcs[out->n++] = sf.AddrPC.Offset;
        }
    }
    CloseHandle(hThread);
}

// 每一格印「模組+RVA」，解得到符號再加「(符號+位移)」。prev 不為空時在標題列註明和上一次相同的格數。
static void stallLogStack(std::string* rec, const StallStack& st, uint32_t staleMs, int index, const StallStack* prev)
{
    char same[64] = "";
    if (prev != nullptr) {
        int top = 0;
        while (top < st.n && top < prev->n && st.pcs[top] == prev->pcs[top]) top++;
        // 由最外層往內比對：兩次堆疊深度不同時，共同的呼叫者也看得出來
        int bottom = 0;
        while (bottom < st.n && bottom < prev->n &&
               st.pcs[st.n - 1 - bottom] == prev->pcs[prev->n - 1 - bottom]) bottom++;
        SDL_snprintf(same, sizeof(same), ", same as capture 1: top %d, outermost %d", top, bottom);
    }
    // §LOGFIX-1215 LD-040 限量（一般 log；input-stall.log 照舊收完整堆疊）：
    //   - 最上格是閒置等訊息（MsgWaitForMultipleObjects*）：主執行緒只是在等，堆疊沒有資訊，只印一行。
    //     匿名 log 的 91 份堆疊有 89 份是這一種，每份 22 格。
    //   - 其餘只印到第一格 Qt 為止：再往外固定是 Qt 的事件迴圈與程式進入點。
    bool logFrames = true;      // 這一格還要不要印到一般 log
    int omitted = 0;
    for (int i = 0; i < st.n; i++) {
        char modName[MAX_PATH] = "?";
        HMODULE hMod = nullptr;
        if (GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                               (LPCSTR)(uintptr_t)st.pcs[i], &hMod) && hMod != nullptr) {
            char full[MAX_PATH];
            const DWORD n = GetModuleFileNameA(hMod, full, sizeof(full));
            if (n > 0 && n < sizeof(full)) {
                const char* base = strrchr(full, '\\');
                SDL_strlcpy(modName, base ? base + 1 : full, sizeof(modName));
            }
        }
        const unsigned long long rva =
            (unsigned long long)(hMod ? st.pcs[i] - (DWORD64)(uintptr_t)hMod : st.pcs[i]);
        char symBuf[sizeof(SYMBOL_INFO) + 256];
        SYMBOL_INFO* sym = (SYMBOL_INFO*)symBuf;
        ZeroMemory(symBuf, sizeof(symBuf));
        sym->SizeOfStruct = sizeof(SYMBOL_INFO);
        sym->MaxNameLen = 255;
        DWORD64 disp = 0;
        const bool haveSym = SymFromAddr(GetCurrentProcess(), st.pcs[i], &disp, sym) != FALSE;
        if (i == 0) {
            const bool idleWait = haveSym && InputStallPolicy::isIdleWaitSymbol(sym->Name);
            if (idleWait) {
                stallEmit(rec, "main thread stack %d at %u ms: idle in the message wait (%s), %d frames not shown%s",
                          index, staleMs, sym->Name, st.n, same);
                logFrames = false;
            }
            else {
                stallEmit(rec, "main thread stack %d at %u ms (%d frames%s):", index, staleMs, st.n, same);
            }
        }
        char line[512];
        if (haveSym) {
            SDL_snprintf(line, sizeof(line), "  #%02d %s+0x%llx (%s+0x%llx)", i, modName, rva, sym->Name,
                         (unsigned long long)disp);
        }
        else {
            SDL_snprintf(line, sizeof(line), "  #%02d %s+0x%llx", i, modName, rva);
        }
        if (logFrames) {
            stallEmit(rec, "%s", line);
            if (InputStallPolicy::isQtModule(modName)) {
                logFrames = false;   // 這一格（第一格 Qt）印完就停
                omitted = st.n - 1 - i;
            }
        }
        else {
            stallEmitFileOnly(rec, "%s", line);
        }
    }
    if (st.n == 0) {
        stallEmit(rec, "main thread stack %d at %u ms (0 frames%s):", index, staleMs, same);
    }
    else if (omitted > 0) {
        stallEmit(rec, "  (+%d outer frames in input-stall.log)", omitted);
    }
}

static const char* stallWctTypeName(int t)
{
    switch (t) {
    case WctCriticalSectionType: return "CriticalSection";
    case WctSendMessageType:     return "SendMessage";
    case WctMutexType:           return "Mutex";
    case WctAlpcType:            return "ALPC";
    case WctComType:             return "COM";
    case WctThreadWaitType:      return "ThreadWait";
    case WctProcessWaitType:     return "ProcessWait";
    case WctThreadType:          return "Thread";
    case WctComActivationType:   return "ComActivation";
    case WctSocketIoType:        return "SocketIo";
    case WctSmbIoType:           return "SmbIo";
    default:                     return "Unknown";
    }
}

static const char* stallWctStatusName(int s)
{
    switch (s) {
    case WctStatusNoAccess:     return "no-access";
    case WctStatusRunning:      return "running";
    case WctStatusBlocked:      return "blocked";
    case WctStatusPidOnly:      return "pid-only";
    case WctStatusPidOnlyRpcss: return "pid-only-rpcss";
    case WctStatusOwned:        return "owned";
    case WctStatusNotOwned:     return "not-owned";
    case WctStatusAbandoned:    return "abandoned";
    case WctStatusError:        return "error";
    default:                    return "unknown";
    }
}

// 印 stallReadWaitChain 抓到的等待鏈（節點在 s_StallWctNodes；這一筆紀錄格式化完之前不可以再抓下一次）
static void stallLogWaitChain(std::string* rec, const StallWaitChain& w)
{
    if (s_StallMainThreadId == 0) return;
    if (!w.ok) {
        if (w.failed != nullptr) {
            stallEmit(rec, "wait chain: %s failed (%lu)", w.failed, w.err);
        }
        return;
    }
    const DWORD count = w.count;
    stallEmit(rec, "wait chain (%lu node(s)%s)%s:", count, w.cycle ? ", DEADLOCK CYCLE" : "",
              w.beatMoved ? " (main loop resumed before the wait chain was read)" : "");
    const DWORD myPid = GetCurrentProcessId();
    for (DWORD i = 0; i < count; i++) {
        const WAITCHAIN_NODE_INFO& n = s_StallWctNodes[i];
        if (n.ObjectType == WctThreadType) {
            char procName[MAX_PATH] = "";
            const DWORD pid = n.ThreadObject.ProcessId;
            if (pid == myPid) {
                SDL_strlcpy(procName, "self", sizeof(procName));
            }
            else if (HANDLE hp = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid)) {
                char full[MAX_PATH];
                DWORD len = sizeof(full);
                if (QueryFullProcessImageNameA(hp, 0, full, &len)) {
                    const char* base = strrchr(full, '\\');
                    SDL_strlcpy(procName, base ? base + 1 : full, sizeof(procName));
                }
                CloseHandle(hp);
            }
            stallEmit(rec, "  [%lu] Thread pid=%lu (%s) tid=%lu %s wait=%lu ms ctxsw=%lu",
                      i, pid, procName[0] ? procName : "?", n.ThreadObject.ThreadId,
                      stallWctStatusName(n.ObjectStatus), n.ThreadObject.WaitTime, n.ThreadObject.ContextSwitches);
        }
        else {
            // ObjectName 不保證有結尾的 0：先抄到自己的緩衝區補上
            WCHAR wname[WCT_OBJNAME_LENGTH + 1];
            memcpy(wname, n.LockObject.ObjectName, sizeof(n.LockObject.ObjectName));
            wname[WCT_OBJNAME_LENGTH] = 0;
            char objName[WCT_OBJNAME_LENGTH * 3 + 1] = "";
            WideCharToMultiByte(CP_UTF8, 0, wname, -1, objName, sizeof(objName), nullptr, nullptr);
            objName[sizeof(objName) - 1] = '\0';
            stallEmit(rec, "  [%lu] %s %s name=\"%s\"%s",
                      i, stallWctTypeName(n.ObjectType), stallWctStatusName(n.ObjectStatus), objName,
                      n.LockObject.Alertable ? " alertable" : "");
        }
    }
}

// §LOGFIX-1215 LD-040：這筆輸入看起來是不是給我們的——相對模式擷取中，或游標在本視窗的 client 區內。
// 只印在停頓那一行給分析用，不參與判定（鍵盤輸入與游標位置無關）。1＝是、0＝不是、-1＝查不到。
// watchdog 執行緒呼叫：GetCursorPos／GetClientRect／ClientToScreen 都不送訊息給視窗，主執行緒卡住時不會跟著卡
// （WindowFromPoint 不用，避免任何對卡住的執行緒送訊息的可能）。
static int stallInputForUs()
{
    if (s_WakeRelMouse.load() == 1) return 1;
    if (s_StallWatchdogHwnd == nullptr) return -1;
    POINT pt;
    RECT rc;
    POINT origin = { 0, 0 };
    if (!GetCursorPos(&pt) || !GetClientRect(s_StallWatchdogHwnd, &rc) || !ClientToScreen(s_StallWatchdogHwnd, &origin)) {
        return -1;
    }
    OffsetRect(&rc, origin.x, origin.y);
    return PtInRect(&rc, pt) ? 1 : 0;
}

static void stallPhaseName(int32_t phase, char* buf, size_t len)
{
    if (phase == -2) SDL_snprintf(buf, len, "not-started");
    else if (phase == -3) SDL_snprintf(buf, len, "loop-top");
    else if (phase == -1) SDL_snprintf(buf, len, "SDL_WaitEventTimeout");
    else if (phase & 0x10000) SDL_snprintf(buf, len, "SDL_USEREVENT code=%d", phase & 0xFFFF);
    else SDL_snprintf(buf, len, "event 0x%x", phase);
}

static int inputStallWatchdogProc(void*)
{
    uint32_t lastBeat = s_LoopBeat.load();
    uint32_t lastBeatChangeMs = stallNowMs();
    bool reported = false;
    int captures = 0;          // 這次停頓已經抄了幾次堆疊（0～2）
    uint32_t cap1Ms = 0;       // 第一次抄的時刻（C38：第二次至少晚 kStallCaptureGapMs）
    StallStack firstStack = {};
    int32_t reportedPhase = -2;
    uint32_t stallCount = 0;
    // §INPUT-STALL-WAKE：停頓期間第一次看到的使用者輸入時刻（GetLastInputInfo；OS 層的「最舊一筆輸入」）
    uint32_t firstInputAfterStallMs = 0;
    // §LOGHYG-STALL：完整堆疊（每次 20 幾行）只在這次執行第一次停頓、之後每 60 秒最多一筆。
    // 其餘停頓只印觸發行與 recovered 行（時間、時長、phase 都在裡面），單檔 454 行降到約 50 行。
    // 真正的證據仍有 input-stall.log；但只在真的抄堆疊的那幾次寫，避免同一個檔案也被洗版。
    // §STALL-ONE-PER-PHASE（12-12）：改成「同一個相位，這次連線只抄一份堆疊」。停在同一種相位
    // （例如全部是 SDL_WaitEventTimeout）時，第 2 次以後的堆疊幾乎一樣，抄了只是洗版；時長與次數
    // 每一筆都還在（觸發行的 phaseStalls、recovered 行的總長）。不同相位（SDL 等待 vs 我們自己的
    // 事件處理 vs loop-top）各留一份，才看得出是哪一條路徑。
    bool captureStacks = false;
    int stackDumpCount = 0;
    uint32_t lastStackDumpMs = 0;
    struct PhaseTally {
        int32_t phase;
        int dumps;
        int stalls;
    };
    PhaseTally phaseTallies[16] = {};
    int phaseTallyCount = 0;
    auto tallyFor = [&](int32_t phase) -> PhaseTally& {
        for (int i = 0; i < phaseTallyCount; i++) {
            if (phaseTallies[i].phase == phase) {
                return phaseTallies[i];
            }
        }
        if (phaseTallyCount < (int)(sizeof(phaseTallies) / sizeof(phaseTallies[0]))) {
            PhaseTally& t = phaseTallies[phaseTallyCount++];
            t.phase = phase;
            t.dumps = 0;
            t.stalls = 0;
            return t;
        }
        return phaseTallies[sizeof(phaseTallies) / sizeof(phaseTallies[0]) - 1];   // 相位種類太多就共用最後一格
    };
    // §LOGFIX-1215 LD-040：log 限量與 late wake 摘要用的狀態（只有 watchdog 執行緒讀寫）
    uint32_t reportedAtStaleMs = 0;   // 判定成停頓的當下已經停了多久
    int reportedInputForUs = -1;      // 判定當下：游標在本視窗內或相對模式擷取中（只印出來，不參與判定）
    bool inProgressPrinted = false;   // 這次停頓已經印過「進行中」的行
    uint32_t lastSummaryMs = stallNowMs();
    unsigned sumStalls = 0;           // 第 kDetailedStallLines 筆以後、還沒進摘要的停頓數
    unsigned sumDisplayChangeStalls = 0;  // §INPUT-STALL-DISPLAY：同一窗內被排除的螢幕變更停頓數
    uint32_t sumMaxMs = 0;
    int32_t sumMaxPhase = -2;
    uint32_t lateSdlSeen = s_LateWakeSdl.load();
    uint32_t lateWinSeen = s_LateWakeWin.load();
    uint32_t lateSamplesSeen = s_LateWakeSamples.load();
    // 每 60 秒：有新的 late wake、或有被併進摘要的停頓才各印一行。結束時（atEnd）[VIPLE-INPUT-WAKE] 一律印，
    // late=0 也印——之後的匿名 log 才分得出「量了、是 0」與「這一版沒有量」；samples 是量了幾次（分母）。
    auto flushSummaries = [&](uint32_t nowMs, bool atEnd) {
        const uint32_t lateSdl = s_LateWakeSdl.load();
        const uint32_t lateWin = s_LateWakeWin.load();
        if (atEnd || lateSdl != lateSdlSeen || lateWin != lateWinSeen) {
            const int rel = s_WakeRelMouse.load();
            const uint32_t samples = s_LateWakeSamples.load();
            SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                        "[VIPLE-INPUT-WAKE] late=%u (sdlQueue=%u winQueue=%u) samples=%u maxQueued=%u ms relMouse=%s waitCap=%d ms%s",
                        (lateSdl - lateSdlSeen) + (lateWin - lateWinSeen), lateSdl - lateSdlSeen, lateWin - lateWinSeen,
                        samples - lateSamplesSeen, s_LateWakeMaxQueuedMs.exchange(0), rel < 0 ? "?" : rel ? "on" : "off",
                        kMainLoopWaitCapMs, atEnd ? " (end of session)" : "");
            lateSdlSeen = lateSdl;
            lateWinSeen = lateWin;
            lateSamplesSeen = samples;
        }
        if (sumStalls > 0) {
            char pn[48]; stallPhaseName(sumMaxPhase, pn, sizeof(pn));
            if (sumDisplayChangeStalls > 0) {
                SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION,
                            "[VIPLE-INPUT-STALL] summary: %u more stall(s) in the last %u s, longest %u ms (phase=%s), #%u so far (excluded %u displayChange)",
                            sumStalls, (nowMs - lastSummaryMs + 500) / 1000, sumMaxMs, pn, stallCount, sumDisplayChangeStalls);
            }
            else {
                SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION,
                            "[VIPLE-INPUT-STALL] summary: %u more stall(s) in the last %u s, longest %u ms (phase=%s), #%u so far",
                            sumStalls, (nowMs - lastSummaryMs + 500) / 1000, sumMaxMs, pn, stallCount);
            }
            sumStalls = 0;
            sumMaxMs = 0;
        }
        sumDisplayChangeStalls = 0;
        lastSummaryMs = nowMs;
    };
    while (s_StallWatchdogRun.load()) {
        SDL_Delay(10);
        uint32_t now = stallNowMs();
        uint32_t beat = s_LoopBeat.load();
        if (beat != lastBeat) {
            if (reported) {
                char pn[48]; stallPhaseName(reportedPhase, pn, sizeof(pn));
                // 有抄過堆疊的停頓，把總長也寫進 input-stall.log，一筆紀錄才完整
                std::string rec;
                // §INPUT-STALL-WAKE：等待是被事件叫醒還是逾時、佇列裡的鍵鼠事件、最舊輸入等了多久、relative mouse
                const int wk = s_WakeKind.load();
                const int rel = s_WakeRelMouse.load();
                const uint32_t totalMs = now - lastBeatChangeMs;
                const uint64_t dcRaw = s_LastDisplayChange.load(std::memory_order_relaxed);
                const bool displayChange = InputStallPolicy::hadDisplayChange(
                    (dcRaw >> 32) != 0, static_cast<uint32_t>(dcRaw), lastBeatChangeMs);
                // §LOGFIX-1215 LD-040：原本一筆停頓印兩行（判定當下一行、恢復一行），合併成恢復時的這一行；
                // 「reported at」是判定當下已經停了多久（舊的第一行的數字）。抄過堆疊的那一筆，總長含看門狗自己
                // 抄堆疊、載入符號的時間（那段時間它沒有在看節拍），所以另外註明。
                // 每場第 kDetailedStallLines 筆以後不再各印一行，改進 60 秒一次的摘要（有抄堆疊的仍照印）。
                if (InputStallPolicy::printsOwnLine(stallCount) || captures > 0) {
                    stallEmit(captures > 0 ? &rec : nullptr,
                              "main loop blocked %u ms (phase=%s, reported at %u ms) #%u phaseStalls=%d inputForUs=%d wake=%s "
                              "waited=%u ms queuedInput=%d oldestQueued=%u ms firstInputWaited=%u ms relMouse=%s%s displayChange=%d",
                              totalMs, pn, reportedAtStaleMs, stallCount, tallyFor(reportedPhase).stalls,
                              reportedInputForUs,
                              wk == 1 ? "event" : wk == 2 ? "timeout" : "none", s_WakeWaitMs.load(),
                              s_WakeQueuedInput.load(), s_WakeOldestQueuedMs.load(),
                              firstInputAfterStallMs != 0 ? now - firstInputAfterStallMs : 0u,
                              rel < 0 ? "?" : rel ? "on" : "off",
                              captures > 0 ? " (total includes the watchdog's stack capture)" : "",
                              displayChange ? 1 : 0);
                }
                else if (InputStallPolicy::countsInSummary(displayChange)) {
                    sumStalls++;
                    if (totalMs >= sumMaxMs) {
                        sumMaxMs = totalMs;
                        sumMaxPhase = reportedPhase;
                    }
                }
                else {
                    sumDisplayChangeStalls++;
                }
                stallAppendToFile(rec);
                reported = false;
                captures = 0;
                captureStacks = false;
                inProgressPrinted = false;
            }
            firstInputAfterStallMs = 0;
            lastBeat = beat;
            lastBeatChangeMs = now;
            if (now - lastSummaryMs >= InputStallPolicy::kSummaryIntervalMs) {
                flushSummaries(now, false);
            }
            continue;
        }
        uint32_t stale = now - lastBeatChangeMs;
        if (reported && captureStacks &&
                ((captures == 0 && stale >= kStallCapture1Ms) ||
                 (captures == 1 && stale >= kStallCapture2Ms && now - cap1Ms >= kStallCaptureGapMs))) {
            if (captures == 0) cap1Ms = now;
            StallStack st;
            stallCaptureMainThreadStack(&st, lastBeat);
            // §REVIEW-1120 第三輪 C43：是不是停頓現場看「暫停主執行緒的當下」節拍有沒有變（抄完、展開之後才看會把
            // 展開堆疊、載入符號那段時間內恢復的停頓也標成不可信——暫存器與堆疊副本是暫停時抄的，一定是現場）
            const bool stillStalled = !st.movedAtSuspend;
            char pn[48]; stallPhaseName(reportedPhase, pn, sizeof(pn));
            std::string rec;
            if (captures == 0) {
                rec = "==== " + QDateTime::currentDateTime().toString(Qt::ISODateWithMs).toStdString() +
                      " v" + QCoreApplication::applicationVersion().toStdString() +
                      " pid=" + std::to_string(GetCurrentProcessId()) + " ====\n";
                stallEmit(&rec, "stall #%u: main loop blocked %u ms so far (phase=%s)", stallCount, stale, pn);
                inProgressPrinted = true;
            }
            else {
                rec = "---- " + QDateTime::currentDateTime().toString(Qt::ISODateWithMs).toStdString() + " ----\n";
            }
            stallLogStack(&rec, st, stale, captures + 1, captures == 1 ? &firstStack : nullptr);
            if (!stillStalled) {
                stallEmit(&rec, "  (main loop resumed before the thread was suspended; this stack is past the stall)");
            }
            stallLogWaitChain(&rec, st.wct);
            stallAppendToFile(rec);
            if (captures == 0) {
                firstStack = st;
                stackDumpCount++;
                lastStackDumpMs = now;
                // §STALL-ONE-PER-PHASE：這個相位已經留過一份堆疊，之後只記時長與次數
                tallyFor(reportedPhase).dumps++;
            }
            captures++;
        }
        // §LOGFIX-1215 LD-040：合併成一行之後，停很久還沒恢復的（或再也不恢復的）在恢復前先留一行，
        // 否則行程被結束時 log 裡什麼都沒有。不受「第 10 筆以後進摘要」限制：超過 1 秒的很少，也最重要。
        if (reported && !inProgressPrinted && stale >= InputStallPolicy::kInProgressLineMs) {
            char pn[48]; stallPhaseName(reportedPhase, pn, sizeof(pn));
            SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION,
                        "[VIPLE-INPUT-STALL] stall #%u: main loop blocked %u ms so far (phase=%s)", stallCount, stale, pn);
            inProgressPrinted = true;
        }
        if (now - lastSummaryMs >= InputStallPolicy::kSummaryIntervalMs) {
            flushSummaries(now, false);
        }
        if (stale < InputStallPolicy::kStallThresholdMs || reported) continue;
        // §LOGFIX-1215 LD-040：判定搬到 inputstallpolicy.h（純函式，有單元測試）。與舊版的差別只有一條：
        // 等待相位（主執行緒在 SDL_WaitEventTimeout 裡）要停滯超過「等待上限＋50 ms」才算——等待本來就可以
        // 整段不回來，匿名 log 的 237 筆幾乎全是游標沒被擷取時的閒置等待被印成 "user input pending"。
        // 其他相位（迴圈開頭、事件處理）的門檻與條件完全不變。相位在節拍之後才寫，這裡讀到的可能是下一個
        // 相位的值，與舊版相同（舊版在同一個位置讀）；讀到等待相位時只是多等 kMainLoopWaitCapMs 才報。
        InputStallPolicy::Sample sample;
        sample.nowMs = now;
        sample.lastBeatChangeMs = lastBeatChangeMs;
        sample.phase = s_LoopPhase.load();
        sample.waitCapMs = (uint32_t)kMainLoopWaitCapMs;
        LASTINPUTINFO lii; lii.cbSize = sizeof(lii); lii.dwTime = 0;
        if (GetLastInputInfo(&lii)) {
            // 只有「節拍停滯後仍有使用者輸入且已等 ≥50 ms」才算鍵鼠受影響；嚴格晚於節拍停滯起點、兩個差值都用
            // 有號比較（§REVIEW-1203 的下溢），細節在 InputStallPolicy::inputWaiting
            sample.haveLastInput = true;
            sample.lastInputMs = lii.dwTime;
            if ((int32_t)(lii.dwTime - lastBeatChangeMs) > 0 && firstInputAfterStallMs == 0) {
                firstInputAfterStallMs = lii.dwTime;
            }
        }
        // 使用者在別的視窗操作，主迴圈閒置是正常的
        sample.foreground = s_StallWatchdogHwnd == nullptr || GetForegroundWindow() == s_StallWatchdogHwnd;
        if (!InputStallPolicy::isStall(sample)) continue;
        reported = true;
        reportedPhase = sample.phase;
        reportedAtStaleMs = stale;
        reportedInputForUs = stallInputForUs();
        stallCount++;
        PhaseTally& tally = tallyFor(reportedPhase);
        tally.stalls++;
        // §STALL-ONE-PER-PHASE：這個相位這次連線還沒抄過堆疊才抄（另外仍保留「每 60 秒最多一份」的上限）
        captureStacks = tally.dumps == 0 && (stackDumpCount == 0 || now - lastStackDumpMs >= 60000);
        // §LOGFIX-1215 LD-040：這裡原本印 "main loop unresponsive … with user input pending"；併進恢復時的那一行
    }
    // 結束時還有一筆停頓沒恢復（未滿 1 秒、沒印過進行中的行）：補一行，否則這筆在 log 裡完全沒有痕跡
    if (reported && !inProgressPrinted) {
        char pn[48]; stallPhaseName(reportedPhase, pn, sizeof(pn));
        SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION,
                    "[VIPLE-INPUT-STALL] stall #%u: main loop blocked %u ms so far (phase=%s), session ending",
                    stallCount, stallNowMs() - lastBeatChangeMs, pn);
    }
    flushSummaries(stallNowMs(), true);
    return 0;
}
#endif // Q_OS_WIN32
} // namespace


#define SDL_CODE_FLUSH_WINDOW_EVENT_BARRIER 100
#define SDL_CODE_GAMECONTROLLER_RUMBLE 101
#define SDL_CODE_GAMECONTROLLER_RUMBLE_TRIGGERS 102
#define SDL_CODE_GAMECONTROLLER_SET_MOTION_EVENT_STATE 103
#define SDL_CODE_GAMECONTROLLER_SET_CONTROLLER_LED 104
#define SDL_CODE_GAMECONTROLLER_SET_ADAPTIVE_TRIGGERS 105
#define SDL_CODE_VR_MESSAGE 106  // §VR：data1＝長度、data2＝SDL_malloc 的 TLV 副本
// §REVIEW-1119：還在 SDL 佇列裡、沒被主迴圈處理的 VR 訊息數（見 clVrMessage）
static std::atomic<int> s_VrMsgQueued{0};
static constexpr int kVrMsgQueueMax = 256;
// §VR M3a X3：XR 事件（X4 的 xrinput 會從 XR thread 推這些事件到 main loop）
#define SDL_CODE_XR_RECENTER 107
// §VR M3a X4：XR 射線滑鼠（XR frame thread → main loop → SdlInputHandler::handleXr*）
#define SDL_CODE_XR_POINTER 108  // data1＝(u16 << 16) | v16
#define SDL_CODE_XR_BUTTON 109   // data1＝Limelight BUTTON_*、data2＝1 按下／0 放開
#define SDL_CODE_XR_SCROLL 110   // data1＝高解析捲動量（intptr_t）
// §VR M3a X5：XR session 被 runtime 結束（data1＝XrContext::kEndedLoss／kEndedExit）；
// 重建計時到期（data1＝generation，過期的忽略）
#define SDL_CODE_XR_ENDED 111
#define SDL_CODE_XR_REBUILD 112
// §VR M3a 虛擬鍵盤：data1＝VK | (modifiers << 16)、data2＝1 按下／0 放開
#define SDL_CODE_XR_KEY 113
// §VR-WHEEL：快捷鍵切換了方向盤模式（XR frame thread 推），data1＝1 開／0 關
#define SDL_CODE_XR_WHEEL 114
// §XR-PADMODE：2D 串流的手把模式。PAD＝手把狀態（data1＝SDL_malloc 的 XrPadState，收的那一邊釋放）；
// PADMODE＝模式切換了（data1＝1 開／0 關）
#define SDL_CODE_XR_PAD 115
#define SDL_CODE_XR_PADMODE 116
// §REVIEW-1127 qt_stream #3：連線狀態的 overlay 改由主執行緒畫（data1＝CONN_STATUS_*）。
// 回呼在收影像的執行緒上，直接畫 TTF 會和其他執行緒同時用同一個字型，也會拖慢收包。
#define SDL_CODE_CONNECTION_STATUS 117
// §XR-HOTKEYS（2026-12-01）：118 組合鍵、119 組合鍵前綴按住／放開（定義在 streaming/xr/xrhotkeyevent.h，各輸入端共用）
// §XFER-PICK（2026-12-07）：檔案傳輸要在 client 端跳選檔視窗（data1＝1 開／0 關）。FileTransferClient 的 worker 推過來，
// 主執行緒放開／恢復滑鼠擷取，並把串流視窗交給選檔視窗當父視窗
#define SDL_CODE_XFER_PICKER 120
// §VR-HUD：頭盔控制器按了「開關串流狀態面板」（XR frame thread 推）
#define SDL_CODE_XR_STATUS 121
// §CLIENT-CURSOR：data2＝clClientCursor 配置的 ClientCursorEventPayload（主執行緒釋放）
#define SDL_CODE_CLIENT_CURSOR 122
// §CLIENT-CURSOR：還在 SDL 佇列裡、沒被主執行緒處理的游標訊息數（形狀一段恰一則，上限比照 VR）
static std::atomic<int> s_ClientCursorQueued{0};
static constexpr int kClientCursorQueueMax = 1024;  // 丟了一段那個形狀就湊不齊，主機也不會重送，所以放寬（約 1 MB）

#include <openssl/rand.h>
#include "streaming/xr/xrhotkeyevent.h"  // §XR-HOTKEYS
#include <QSettings>
#include <algorithm>
#include <QNetworkInterface>  // §FLAT-ML
#include <QUdpSocket>  // §VR-HUD：到主機走哪一張網卡
#include <cmath>

#include <QtEndian>
#include <QCoreApplication>
#include <QThreadPool>
#include <QTimer>
#include <QSvgRenderer>
#include <QPainter>
#include <QImage>
#include <QGuiApplication>
#include <QCursor>
#include <QScreen>
#include <QStandardPaths>
#include <QDir>
#include <QHostAddress>

#ifdef VIPLE_MPQUIC
// §Q Phase 5 (5f): 0-RTT ticket store setter from moonlight-common-c.
// Forward-declared to avoid pulling QuicTransport.h (which transitively
// includes picoquic platform headers that conflict with Qt's net stack).
extern "C" void quicSetTicketStorePath(const char* path);
#endif

#if QT_VERSION >= QT_VERSION_CHECK(6, 0, 0)
#include <QQuickOpenGLUtils>
#endif

// §VR-HALF-RATE：頭盔的顯示更新率（追蹤樣本的送出頻率用；半速串流時 m_StreamConfig.fps 是一半）
static int s_VrTrackingHz = 0;

// §VR-RATE-HZ（dev，--vr-test-hz，只在 --vr-emulate）：沒有面板可以換的模擬頭盔照時間表直接向 host 要求換更新率，用來在沒有
// 頭盔的時候驗 host 那一段（C2S_HZ → SteamVR driver 換顯示頻率 → S2C_HZ，以及編碼碼率、LATCH、姿態預測跟著換）。
// 開場 2 秒先送一筆查詢（和真的頭盔一樣），之後每一項在追蹤開始後的那一秒送出（原因＝「面板被換了」）。
// 狀態只有計時器的執行緒在跑的時候讀寫；主執行緒在啟動前填、停止後才清。
namespace {
struct VrTestHzState {
    SDL_TimerID timer = 0;
    std::vector<std::pair<double, int>> plan;  // 追蹤開始後第幾秒、要求的更新率（Hz）
    size_t next = 0;
    uint16_t seq = 0;
    bool queried = false;
    int startHz = 0;
    Uint32 startTicks = 0;
};
VrTestHzState s_VrTestHz;
std::atomic<bool> s_VrTestHzStopped {false};
// §REVIEW-1215 R057：SDL_RemoveTimer 不會 join 正在跑的回呼；停止／重設與回呼用同一把鎖和 generation 界定場次，
// 舊場次的回呼即使晚到也只看得到 generation 不符，不會碰到下一場重建中的 plan。
std::mutex s_VrTestHzMutex;
uint32_t s_VrTestHzGeneration = 0;

void vrTestHzSend(int hz, uint8_t reason)
{
    VIPLE_VR_TLV_HZ req;
    memset(&req, 0, sizeof(req));
    req.hzX10 = static_cast<uint16_t>(hz * 10);
    req.reason = reason;
    req.seq = ++s_VrTestHz.seq;
    uint8_t tlv[2 + sizeof(req)];
    tlv[0] = VIPLE_VR_C2S_HZ;
    tlv[1] = sizeof(req);
    memcpy(tlv + 2, &req, sizeof(req));
    const int rc = LiSendVrMessage(tlv, sizeof(tlv), true);
    SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION, "[VIPLE-VR-HZ] dev --vr-test-hz: %s %d Hz seq=%u%s",
                reason == VIPLE_VR_HZ_REASON_QUERY ? "query, stream is at" : "asking the host for", hz, req.seq,
                rc == 0 ? "" : " - send failed");
}

Uint32 vrTestHzTimer(Uint32 interval, void* param)
{
    const uint32_t generation = static_cast<uint32_t>(reinterpret_cast<uintptr_t>(param));
    std::lock_guard<std::mutex> lock(s_VrTestHzMutex);
    if (generation != s_VrTestHzGeneration ||
            s_VrTestHzStopped.load(std::memory_order_acquire)) {
        return 0;  // 場次結束了（或已被下一場取代）：不再送，計時器也停
    }
    const double elapsed = (SDL_GetTicks() - s_VrTestHz.startTicks) / 1000.0;
    if (!s_VrTestHz.queried && elapsed >= 2.0) {
        s_VrTestHz.queried = true;
        vrTestHzSend(s_VrTestHz.startHz, VIPLE_VR_HZ_REASON_QUERY);
    }
    while (s_VrTestHz.queried && s_VrTestHz.next < s_VrTestHz.plan.size() && elapsed >= s_VrTestHz.plan[s_VrTestHz.next].first) {
        vrTestHzSend(s_VrTestHz.plan[s_VrTestHz.next].second, VIPLE_VR_HZ_REASON_FOLLOW);
        ++s_VrTestHz.next;
    }
    return interval;
}

void vrTestHzStop()
{
    SDL_TimerID timer = 0;
    {
        std::lock_guard<std::mutex> lock(s_VrTestHzMutex);
        if (s_VrTestHz.timer != 0) {
            s_VrTestHzStopped.store(true, std::memory_order_release);
            timer = s_VrTestHz.timer;
            s_VrTestHz.timer = 0;
            s_VrTestHzGeneration++;
        }
    }
    if (timer != 0) {
        SDL_RemoveTimer(timer);
    }
}
}  // namespace

// §FLAT-SYNTH（2026-12-27）：頭盔虛擬螢幕的平面串流（DT_XR_DESKTOP），這條路會補幀。
// 不含 NetBench、--vr-host-action 的主機操作場次與 Android（Android 頭盔不補）。
static bool isHeadsetDesktopSession(const StreamingPreferences* prefs)
{
#if defined(HAVE_OPENXR) && defined(HAVE_XR_VIDEO) && !defined(Q_OS_ANDROID)
    return prefs->displayTarget == StreamingPreferences::DT_XR_DESKTOP &&
           !NetBench::config().active() && !VrHostHold::childMode();
#else
    Q_UNUSED(prefs);
    return false;
#endif
}

// §VR-10BIT：要不要向 host 要 10-bit 的格式。一般串流看「HDR」設定；PCVR 沒有 HDR，10-bit 只是編碼精度，
// 由自己的設定（vr10bit）決定——HDR 開著不會讓 PCVR 變成 10-bit，反過來也不會。
//
// Steam Frame（Linux arm64）目前不行：iris 解碼器（V4L2）在 FFmpeg 的 v4l2m2m 路徑上只協商得到 8-bit 的輸出格式
// （NV12），Main10 的串流解出來的影格版面和 dmabuf 匯入對不上，client 會在第一幀崩潰（2026-10-08 頭盔實測）。
// 所以真的頭盔上一律不要求 10-bit；--vr-emulate（不解到 XR）不受限，用來驗 host 端。
static bool wants10Bit(const StreamingPreferences* prefs)
{
    if (prefs->displayTarget != StreamingPreferences::DT_PCVR) {
        return prefs->enableHdr;
    }
#if defined(Q_OS_LINUX) && defined(Q_PROCESSOR_ARM_64)
    if (!prefs->vrEmulate) {
        return false;
    }
#endif
    return prefs->vr10Bit;
}

#define CONN_TEST_SERVER "qt.conntest.moonlight-stream.org"

// [VIPLE-STARTUP]（A44，量測）：client log 的時間戳只到秒，開場各階段的時間點自己帶毫秒。steady clock 的絕對值：
// 和 xrcontext.cpp 的 bring-up 行、同一台機器上的另一個行程（VR 介面與它生出的串流子行程）都是同一個時鐘，可以直接相減
static long long startupNowMs()
{
    return static_cast<long long>(std::chrono::duration_cast<std::chrono::milliseconds>(
                                      std::chrono::steady_clock::now().time_since_epoch()).count());
}

// §CLIENT-CURSOR：clClientCursor 從 common-c 的接收執行緒把一則 0x5516 複製成 payload
// 推 SDL_USEREVENT，主執行緒在 handleClientCursorEvent 處理（SDL cursor 只能在主執行緒動）。
// payload 是自有副本、不指回 Session，所以串流結束後才到的事件在主迴圈排水時就地回收
// （freeQueuedUserPayloads），不會碰已釋放的東西。
struct ClientCursorEventPayload {
    bool isState = false;
    VipleCcState state{};
    VipleCcShapeChunk chunk{};
    uint8_t chunkData[VIPLE_CC_SHAPE_CHUNK_MAX] = {};
};

CONNECTION_LISTENER_CALLBACKS Session::k_ConnCallbacks = {
    Session::clStageStarting,
    nullptr,
    Session::clStageFailed,
    nullptr,
    Session::clConnectionTerminated,
    Session::clLogMessage,
    Session::clRumble,
    Session::clConnectionStatusUpdate,
    Session::clSetHdrMode,
    Session::clRumbleTriggers,
    Session::clSetMotionEventState,
    Session::clSetControllerLED,
    Session::clSetAdaptiveTriggers,
    Session::clScHidFeatureRequest,  // §SC-HID feature tunnel
    Session::clVrMessage,            // §VR 0x5508（Limelight.h 的 struct 尾端）
    nullptr,                         // §CELL-CAP displayTransientMessage（fixupMissingCallbacks 換空函式）
    Session::clClientCursor          // §CLIENT-CURSOR 0x5516（Limelight.h 的 struct 尾端）
};

Session* Session::s_ActiveSession;
QSemaphore Session::s_ActiveSessionSemaphore(1);

void Session::clStageStarting(int stage)
{
    // [VIPLE-STARTUP]：連線各階段開始的時刻（下一個階段開始＝這一個結束；最後一個結束看「LiStartConnection returned」）
    const long long stageMs = startupNowMs();
    SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION, "[VIPLE-STARTUP] t=%lld stage %s", stageMs, LiGetStageName(stage));
    StartupSummary::current().mark(StartupSummary::FirstStage, stageMs);  // §STARTUP-SUM：只記第一個階段

    // We know this is called on the same thread as LiStartConnection()
    // which happens to be the main thread, so it's cool to interact
    // with the GUI in these callbacks.
    emit s_ActiveSession->stageStarting(QString::fromLocal8Bit(LiGetStageName(stage)));
}

void Session::clStageFailed(int stage, int errorCode)
{
    // Perform the port test now, while we're on the async connection thread and not blocking the UI.
    unsigned int portFlags = LiGetPortFlagsFromStage(stage);
    s_ActiveSession->m_PortTestResults = LiTestClientConnectivity(CONN_TEST_SERVER, 443, portFlags);

    char failingPorts[128];
    LiStringifyPortFlags(portFlags, ", ", failingPorts, sizeof(failingPorts));
    emit s_ActiveSession->stageFailed(QString::fromLocal8Bit(LiGetStageName(stage)), errorCode, QString(failingPorts));
}

void Session::clConnectionTerminated(int errorCode)
{
    unsigned int portFlags = LiGetPortFlagsFromTerminationErrorCode(errorCode);
    s_ActiveSession->m_PortTestResults = LiTestClientConnectivity(CONN_TEST_SERVER, 443, portFlags);

    // Display the termination dialog if this was not intended
    //
    // 使用者已主動退出（quit combo／關窗／UI 中斷）後才到達的終止錯誤，
    // 是 teardown 期間的預期副作用（例如畫面凍結按 quit 後 ENet 逾時），
    // 只記 log、不彈錯誤對話框，避免主動退出卻看到誤導性的錯誤訊息。
    if (errorCode != ML_ERROR_GRACEFUL_TERMINATION &&
        s_ActiveSession->m_UserInitiatedQuit.load()) {
        // 不設 m_UnexpectedTermination：使用者主動退出＝預期終止，讓收尾
        // 照送 HTTP /cancel（HTTP 通道與壞掉的串流 socket 獨立，凍結時通常
        // 仍可達），否則 host 端 ownership 不清、下一台裝置吃 §M.1 503。
        SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION,
                    "Suppressing termination dialog after user-initiated quit (error: %d)",
                    errorCode);
    }
    else switch (errorCode) {
    case ML_ERROR_GRACEFUL_TERMINATION:
        break;

    case ML_ERROR_NO_VIDEO_TRAFFIC:
        s_ActiveSession->m_UnexpectedSeen = true; s_ActiveSession->m_UnexpectedTermination = true;

        char ports[128];
        SDL_assert(portFlags != 0);
        LiStringifyPortFlags(portFlags, ", ", ports, sizeof(ports));
        emit s_ActiveSession->displayLaunchError(tr("No video received from host.") + "\n\n"+
                                                 tr("Check your firewall and port forwarding rules for port(s): %1").arg(ports));
        break;

    case ML_ERROR_NO_VIDEO_FRAME:
        s_ActiveSession->m_UnexpectedSeen = true; s_ActiveSession->m_UnexpectedTermination = true;
        emit s_ActiveSession->displayLaunchError(tr("Your network connection isn't performing well. Reduce your video bitrate setting or try a faster connection."));
        break;

    case ML_ERROR_PROTECTED_CONTENT:
    case ML_ERROR_UNEXPECTED_EARLY_TERMINATION:
        s_ActiveSession->m_UnexpectedSeen = true; s_ActiveSession->m_UnexpectedTermination = true;
        emit s_ActiveSession->displayLaunchError(tr("Something went wrong on your host PC when starting the stream.") + "\n\n" +
                                                 tr("Make sure you don't have any DRM-protected content open on your host PC. You can also try restarting your host PC."));
        break;

    case ML_ERROR_FRAME_CONVERSION:
        s_ActiveSession->m_UnexpectedSeen = true; s_ActiveSession->m_UnexpectedTermination = true;
        emit s_ActiveSession->displayLaunchError(tr("The host PC reported a fatal video encoding error.") + "\n\n" +
                                                 tr("Try disabling HDR mode, changing the streaming resolution, or changing your host PC's display resolution."));
        break;

    case ML_ERROR_CONTROL_STREAM_DISCONNECT:
        // 原本 -1 落入 default 只給 generic 錯誤碼，使用者無從行動。
        // （qmake mkspec 已注入 -utf-8，中文字面量可直寫。）
        s_ActiveSession->m_UnexpectedSeen = true; s_ActiveSession->m_UnexpectedTermination = true;
        emit s_ActiveSession->displayLaunchError(tr("The control connection to the host was lost. The network may have dropped briefly or the host went offline. You can try to resume the stream later."));
        break;

    default:
        s_ActiveSession->m_UnexpectedSeen = true; s_ActiveSession->m_UnexpectedTermination = true;

        // We'll assume large errors are hex values
        // §REVIEW-1119：qAbs(INT_MIN) 是有號溢位。錯誤碼來自終止封包，用範圍比較就好。
        bool hexError = errorCode > 1000 || errorCode < -1000;
        emit s_ActiveSession->displayLaunchError(tr("Connection terminated") + "\n\n" +
                                                 tr("Error code: %1").arg(errorCode, hexError ? 8 : 0, hexError ? 16 : 10, QChar('0')));
        break;
    }

    SDL_LogError(SDL_LOG_CATEGORY_APPLICATION,
                 "Connection terminated: %d",
                 errorCode);

    // §AUTO-RECONNECT：VR 場次有自己的重連與收尾，不走這條
    if (s_ActiveSession->m_UnexpectedSeen.load() && !s_ActiveSession->m_VrSession.valid
            && s_ActiveSession->m_VipleStreamStarted) {
        const uint32_t streamedSec = (SDL_GetTicks() - s_ActiveSession->m_VipleStreamStartTicks) / 1000;
        s_ActiveSession->m_AutoReconnect.store(autoreconnect::shouldTry(errorCode, streamedSec));
        // 頭盔 VR 介面開的子行程（XR 虛擬螢幕）沒有畫面可以等：告訴介面，由它等主機回來再重開
        if (VrHostHold::shellChild() && s_ActiveSession->canAutoReconnect()) {
            autoreconnect::ChildTarget target;
            target.appId = s_ActiveSession->m_App.id;
            {
                QReadLocker lock(&s_ActiveSession->m_Computer->lock);
                target.httpPort = s_ActiveSession->m_Computer->activeAddress.port();
                target.address = s_ActiveSession->m_Computer->activeAddress.address().toStdString();
            }
            fprintf(stderr, "%s\n", autoreconnect::childLine(target).c_str());
            fflush(stderr);
        }
    }

    // Push a quit event to the main loop
    SDL_Event event;
    event.type = SDL_QUIT;
    event.quit.timestamp = SDL_GetTicks();
    SDL_PushEvent(&event);
}

bool Session::canAutoReconnect() const
{
    // 使用者先按了結束的話，斷線回呼不會設 m_AutoReconnect。這裡不可以再看 m_UserInitiatedQuit：
    // 斷線回呼自己推的 SDL_QUIT 也會把它設起來
    if (!m_AutoReconnect.load() || m_ShouldExit) {
        return false;
    }
    // 只能經中繼連到的主機，直接問 serverinfo 一定沒有回應，不必讓使用者空等
    QReadLocker lock(&m_Computer->lock);
    return !m_Computer->onlineViaRelay;
}

void Session::clLogMessage(const char* format, ...)
{
    va_list ap;

    va_start(ap, format);
    SDL_LogMessageV(SDL_LOG_CATEGORY_APPLICATION,
                    SDL_LOG_PRIORITY_INFO,
                    format,
                    ap);
    va_end(ap);
}

void Session::clRumble(unsigned short controllerNumber, unsigned short lowFreqMotor, unsigned short highFreqMotor)
{
    // We push an event for the main thread to handle in order to properly synchronize
    // with the removal of game controllers that could result in our game controller
    // going away during this callback.
    SDL_Event rumbleEvent = {};
    rumbleEvent.type = SDL_USEREVENT;
    rumbleEvent.user.code = SDL_CODE_GAMECONTROLLER_RUMBLE;
    rumbleEvent.user.data1 = (void*)(uintptr_t)controllerNumber;
    // §REVIEW-1111（第二輪）：先轉無號再位移；原本 ≥0x8000 的值位移後是負的 int，轉成指標寬度時高位全是 1
    rumbleEvent.user.data2 = (void*)(uintptr_t)(((uint32_t)lowFreqMotor << 16) | highFreqMotor);
    SDL_PushEvent(&rumbleEvent);
}

void Session::clConnectionStatusUpdate(int connectionStatus)
{
    SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                "Connection status update: %d",
                connectionStatus);

    switch (connectionStatus)
    {
    case CONN_STATUS_POOR:
        s_ActiveSession->m_ConnectionPoor.store(true);
        SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION,
                    "[VIPLE-NET] Connection status: POOR — FRUC will reduce latency mode");
        break;
    case CONN_STATUS_OKAY:
        s_ActiveSession->m_ConnectionPoor.store(false);
        SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                    "[VIPLE-NET] Connection status: OKAY — FRUC resuming normal mode");
        break;
    default:
        return;
    }

    // §REVIEW-1215 R057：下面兩個 gate 只決定要不要畫 overlay；m_ConnectionPoor 是 FRUC 的輸入，
    // 必須在早退之前先更新，不然關掉警告或滑鼠模擬期間網路變差／恢復都不會被補幀看到。
    if (!s_ActiveSession->m_Preferences->connectionWarnings) {
        return;
    }

    if (s_ActiveSession->m_MouseEmulationRefCount > 0) {
        // Don't display the overlay if mouse emulation is already using it
        return;
    }

    // §REVIEW-1127 qt_stream #3：m_ConnectionPoor 照舊在這裡即時更新（FRUC 依賴它），
    // overlay 交給主執行緒（handleConnectionStatusOverlay），比照 rumble／LED 的寫法。
    SDL_Event statusEvent = {};
    statusEvent.type = SDL_USEREVENT;
    statusEvent.user.code = SDL_CODE_CONNECTION_STATUS;
    statusEvent.user.data1 = (void*)(intptr_t)connectionStatus;
    // 11-27 驗證時有兩輪提示沒出現、主執行緒也沒收到事件（之後重跑 6 輪都正常、重現不出來）。
    // 推送失敗才印；處理端另有一行 log，兩者都沒有＝事件在佇列裡遺失
    const int pushRc = SDL_PushEvent(&statusEvent);
    if (pushRc != 1) {
        SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION, "[VIPLE-NET] connection status event not queued: rc=%d %s",
                    pushRc, pushRc < 0 ? SDL_GetError() : "");
    }
}

// §REVIEW-1127 qt_stream #3：主執行緒上畫連線狀態的 overlay。事件排隊期間設定或滑鼠模式可能變了，所以再檢查一次。
void Session::handleConnectionStatusOverlay(int connectionStatus)
{
    SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                "[VIPLE-NET] connection status overlay: status=%d warnings=%d mouseEmu=%d",
                connectionStatus, (int)m_Preferences->connectionWarnings, (int)m_MouseEmulationRefCount);
    if (!m_Preferences->connectionWarnings || m_MouseEmulationRefCount > 0) {
        return;
    }

    switch (connectionStatus)
    {
    case CONN_STATUS_POOR:
        m_OverlayManager.updateOverlayText(Overlay::OverlayStatusUpdate,
                                           m_StreamConfig.bitrate > 5000 ?
                                               "Slow connection to PC\nReduce your bitrate" : "Poor connection to PC");
        m_OverlayManager.setOverlayState(Overlay::OverlayStatusUpdate, true);
        break;
    case CONN_STATUS_OKAY:
        m_OverlayManager.setOverlayState(Overlay::OverlayStatusUpdate, false);
        break;
    }
}

void Session::clSetHdrMode(bool enabled)
{
    // If we're in the process of recreating our decoder when we get
    // this callback, we'll drop it. The main thread will make the
    // callback when it finishes creating the new decoder.
    if (SDL_TryLockMutex(s_ActiveSession->m_DecoderLock) == 0) {
        IVideoDecoder* decoder = s_ActiveSession->m_VideoDecoder;
        if (decoder != nullptr) {
            decoder->setHdrMode(enabled);
        }
        SDL_UnlockMutex(s_ActiveSession->m_DecoderLock);
    }
}

void Session::clRumbleTriggers(uint16_t controllerNumber, uint16_t leftTrigger, uint16_t rightTrigger)
{
    // We push an event for the main thread to handle in order to properly synchronize
    // with the removal of game controllers that could result in our game controller
    // going away during this callback.
    SDL_Event rumbleEvent = {};
    rumbleEvent.type = SDL_USEREVENT;
    rumbleEvent.user.code = SDL_CODE_GAMECONTROLLER_RUMBLE_TRIGGERS;
    rumbleEvent.user.data1 = (void*)(uintptr_t)controllerNumber;
    rumbleEvent.user.data2 = (void*)(uintptr_t)(((uint32_t)leftTrigger << 16) | rightTrigger);
    SDL_PushEvent(&rumbleEvent);
}

void Session::clSetMotionEventState(uint16_t controllerNumber, uint8_t motionType, uint16_t reportRateHz)
{
    // We push an event for the main thread to handle in order to properly synchronize
    // with the removal of game controllers that could result in our game controller
    // going away during this callback.
    SDL_Event setMotionEventStateEvent = {};
    setMotionEventStateEvent.type = SDL_USEREVENT;
    setMotionEventStateEvent.user.code = SDL_CODE_GAMECONTROLLER_SET_MOTION_EVENT_STATE;
    setMotionEventStateEvent.user.data1 = (void*)(uintptr_t)controllerNumber;
    setMotionEventStateEvent.user.data2 = (void*)(uintptr_t)((motionType << 16) | reportRateHz);
    SDL_PushEvent(&setMotionEventStateEvent);
}

void Session::clSetControllerLED(uint16_t controllerNumber, uint8_t r, uint8_t g, uint8_t b)
{
    // We push an event for the main thread to handle in order to properly synchronize
    // with the removal of game controllers that could result in our game controller
    // going away during this callback.
    SDL_Event setControllerLEDEvent = {};
    setControllerLEDEvent.type = SDL_USEREVENT;
    setControllerLEDEvent.user.code = SDL_CODE_GAMECONTROLLER_SET_CONTROLLER_LED;
    setControllerLEDEvent.user.data1 = (void*)(uintptr_t)controllerNumber;
    setControllerLEDEvent.user.data2 = (void*)(uintptr_t)(r << 16 | g << 8 | b);
    SDL_PushEvent(&setControllerLEDEvent);
}

void Session::clSetAdaptiveTriggers(uint16_t controllerNumber, uint8_t eventFlags, uint8_t typeLeft, uint8_t typeRight, uint8_t *left, uint8_t *right){
    // We push an event for the main thread to handle in order to properly synchronize
    // with the removal of game controllers that could result in our game controller
    // going away during this callback.
    SDL_Event setControllerLEDEvent = {};
    setControllerLEDEvent.type = SDL_USEREVENT;
    setControllerLEDEvent.user.code = SDL_CODE_GAMECONTROLLER_SET_ADAPTIVE_TRIGGERS;
    setControllerLEDEvent.user.data1 = (void*)(uintptr_t)controllerNumber;

    // Based on the following SDL code:
    // https://github.com/libsdl-org/SDL/blob/120c76c84bbce4c1bfed4e9eb74e10678bd83120/test/testgamecontroller.c#L286-L307
    DualSenseOutputReport *state = (DualSenseOutputReport *) SDL_malloc(sizeof(DualSenseOutputReport));
    if (state == nullptr) {
        return;
    }
    SDL_zero(*state);
    state->validFlag0 = (eventFlags & DS_EFFECT_RIGHT_TRIGGER) | (eventFlags & DS_EFFECT_LEFT_TRIGGER);
    state->rightTriggerEffectType = typeRight;
    SDL_memcpy(state->rightTriggerEffect, right, sizeof(state->rightTriggerEffect));
    state->leftTriggerEffectType = typeLeft;
    SDL_memcpy(state->leftTriggerEffect, left, sizeof(state->leftTriggerEffect));

    setControllerLEDEvent.user.data2 = (void *) state;
    // 佇列滿或被過濾時事件沒進去，report 要自己收（opt B045；同 clVrMessage）
    if (SDL_PushEvent(&setControllerLEDEvent) <= 0) {
        SDL_free(state);
    }
}

// §REVIEW-1111：clVrMessage 收下的最新震動 eventId（分左右手；bit 32＝已有值）。回呼是靜態函式、會在收影像的
// 執行緒與 async 回呼執行緒上被呼叫，所以放檔案層級；每一場開始時（startConnectionAsync）歸零。
static std::atomic<uint64_t> s_VrHapticSeenCb[2];

void Session::clVrMessage(const uint8_t* tlv, int length)
{
    // common-c 的 async callback 執行緒：複製 payload，一律包成 SDL_USEREVENT
    // 交給主執行緒處理（docs/vr_protocol.md §4.5）
    // §REVIEW-1119：呼叫端目前有擋 251，這裡再擋一次。長度來自封包，不能直接拿去 SDL_malloc。
    if (tlv == nullptr || length <= 0 || length > VIPLE_VR_MAX_CTRL_PAYLOAD) {
        return;
    }
    // §REVIEW-1119：主執行緒停住（或 host 灌訊息）時，這裡每一則配置一塊、SDL 佇列可以堆到六萬多筆。
    // 佇列裡已經有 kVrMsgQueueMax 則還沒處理就丟掉新的（震動、狀態通知晚到也沒有用）。只多一次原子讀。
    if (s_VrMsgQueued.load(std::memory_order_relaxed) >= kVrMsgQueueMax) {
        return;
    }
    // §REVIEW-1111：震動的重複副本在這裡就丟掉。host 預設每一則震動送三份（0／8／20 ms），每一份又走視訊連線與 ENet
    // 各一次；原本六份都在這裡配置、複製、推 SDL 事件（其中一半發生在收影像的執行緒上），到主執行緒才用 eventId
    // 丟掉五份。兩手連續震動時是每秒上千次配置與事件。這裡只看「整則訊息就是一個震動 TLV」的情況，序號比對與
    // 主執行緒的去重相同（分左右手、32-bit 迴繞安全）；第一份照常往下送。
    // §REVIEW-1127 qt_stream #8：原本在這裡就用 CAS 記下 eventId，後面配置或推送失敗時，同一則的重送也會被當成
    // 已收而全部丟掉。改成這裡只比對；推送成功後才記下（見下面）。兩條執行緒同時通過比對最多多推一份，
    // 主執行緒還有第二層去重，不會重複震動。
    int hapticDev = -1;
    uint32_t hapticEventId = 0;
    if (length == 2 + (int)sizeof(VIPLE_VR_TLV_HAPTIC) && tlv[0] == VIPLE_VR_S2C_HAPTIC && tlv[1] == sizeof(VIPLE_VR_TLV_HAPTIC)) {
        VIPLE_VR_TLV_HAPTIC h;
        memcpy(&h, tlv + 2, sizeof(h));
        const unsigned dev = (unsigned)h.device - VIPLE_VR_POSE_LEFT;
        if (dev < 2) {
            const uint64_t seen = s_VrHapticSeenCb[dev].load(std::memory_order_relaxed);
            if ((seen >> 32) != 0 && (int32_t)(h.eventId - (uint32_t)seen) <= 0) {
                return;  // 已經收下過這一則（或更新的）
            }
            hapticDev = (int)dev;
            hapticEventId = h.eventId;
        }
    }
    void* copy = SDL_malloc((size_t)length);
    if (copy == nullptr) {
        return;
    }
    memcpy(copy, tlv, (size_t)length);

    // §REVIEW-1119：沒清掉的話 windowID 等欄位是堆疊殘值，SDL 會整筆複製進佇列。
    SDL_Event event = {};
    event.type = SDL_USEREVENT;
    event.user.code = SDL_CODE_VR_MESSAGE;
    event.user.data1 = (void*)(uintptr_t)length;
    event.user.data2 = copy;
    if (SDL_PushEvent(&event) <= 0) {
        SDL_free(copy);
    }
    else {
        s_VrMsgQueued.fetch_add(1, std::memory_order_relaxed);
        if (hapticDev >= 0) {
            // §REVIEW-1127 qt_stream #8：推送成功才記下 eventId；別的執行緒已經記了更新的值就不覆蓋
            uint64_t seen = s_VrHapticSeenCb[hapticDev].load(std::memory_order_relaxed);
            while (!((seen >> 32) != 0 && (int32_t)(hapticEventId - (uint32_t)seen) <= 0)) {
                if (s_VrHapticSeenCb[hapticDev].compare_exchange_weak(seen, (1ull << 32) | hapticEventId,
                                                                      std::memory_order_relaxed)) {
                    break;
                }
            }
        }
    }
}

void Session::clClientCursor(const VipleCcState* state, const VipleCcShapeChunk* chunk)
{
    // §CLIENT-CURSOR：在 common-c 控制接收執行緒上呼叫。只複製成 payload 推 SDL_USEREVENT
    // 給主執行緒，絕對不在這裡碰 SDL cursor／滑鼠模式（那些只能在主執行緒）。
    // payload 是自有副本，所以串流收尾後才到的事件由 freeQueuedUserPayloads 就地回收。
    if ((state == nullptr) == (chunk == nullptr)) {
        return;  // 恰一個要非 NULL（common-c 的解析保證；這裡再擋一次，長度不可信）
    }
    if (chunk != nullptr &&
            (chunk->data == nullptr || chunk->length == 0 || chunk->length > VIPLE_CC_SHAPE_CHUNK_MAX)) {
        return;
    }
    if (s_ClientCursorQueued.load(std::memory_order_relaxed) >= kClientCursorQueueMax) {
        return;  // 佇列堆積時丟棄新的一則（形狀晚到就靠主機重送／下一張，狀態下一則會蓋過去）
    }
    ClientCursorEventPayload* payload = (ClientCursorEventPayload*)SDL_malloc(sizeof(*payload));
    if (payload == nullptr) {
        return;
    }
    SDL_zero(*payload);
    payload->isState = state != nullptr;
    if (state != nullptr) {
        payload->state = *state;
    }
    else {
        payload->chunk = *chunk;
        memcpy(payload->chunkData, chunk->data, chunk->length);
        payload->chunk.data = payload->chunkData;  // data 指回 payload 自己，釋放只需 free 整塊
    }
    SDL_Event event = {};
    event.type = SDL_USEREVENT;
    event.user.code = SDL_CODE_CLIENT_CURSOR;
    event.user.data2 = payload;
    if (SDL_PushEvent(&event) <= 0) {
        SDL_free(payload);
    }
    else {
        s_ClientCursorQueued.fetch_add(1, std::memory_order_relaxed);
    }
}

// §CLIENT-CURSOR：主執行緒處理（由 SDL_CODE_CLIENT_CURSOR 事件呼叫）
void Session::handleClientCursorEvent(bool isState, const VipleCcState& state, const VipleCcShapeChunk& chunk)
{
    if (m_InputHandler == nullptr) {
        return;
    }
    if (isState) {
        m_InputHandler->handleClientCursorState(state);
    }
    else {
        m_InputHandler->handleClientCursorChunk(chunk);
    }
}

// §VR-RSCALE-AUTO：server 送來的 reason 代碼 → 短名稱（log 用；顯示文字在 handleVrMessage 裡翻）
static const char* vrRscaleReasonName(uint8_t reason)
{
    switch (reason) {
    case VIPLE_VR_RSCALE_REASON_REMEMBERED: return "remembered";
    case VIPLE_VR_RSCALE_REASON_DOWN: return "down";
    case VIPLE_VR_RSCALE_REASON_UP: return "up";
    case VIPLE_VR_RSCALE_REASON_AT_MIN: return "at-min";
    case VIPLE_VR_RSCALE_REASON_FIXED: return "fixed";
    case VIPLE_VR_RSCALE_REASON_CLAMPED: return "clamped";
    case VIPLE_VR_RSCALE_REASON_REVERT: return "revert";
    default: return "none";
    }
}

#ifdef HAVE_OPENXR
// §VR-RSCALE-AUTO：XrHelpState 定義在檔案後段（§XR-HOTKEYS 區），但 handleVrMessage 會先用到它。
// 用一個小 setter 宣告在這裡，定義在 s_XrHelp 之後，避免把整個說明面板狀態搬上來。
void xrHelpSetRenderPct(int pct);
#endif

// ── §VR-HUD（2026-12-17）：VR 場次的「串流狀態」面板 ──
// 規則與判讀在 xr/xrstatuslogic.h、文字與貼圖在 xr/xrstatuspanel.cpp；這裡只負責收集與交給 XrContext。都在主執行緒。
// 模擬頭盔（--vr-emulate）沒有 XrContext、沒有面板，[VIPLE-VR-HUD] 照印，無人也能對主機送來的值
namespace {
struct VrStatusState {
    xrstatus::HostInfo host;                       // 最近一則 STATS
    int hzTargetKbps = 0;                          // S2C_HZ 帶的目標碼率（STATS 沒有新欄位的主機用）
    int rscalePct = 0;                             // S2C_RSCALE 的建議算圖比例；0＝沒收過
    int stoppedReason = xrstatus::kReasonNone;     // NOTICE 6
    int unavailReason = xrstatus::kReasonNone;     // NOTICE 7
    int hotspotBand = 0;                           // 熱點資訊裡的頻段
    bool hostActive = false;                       // 主機說遊戲接上了
    uint64_t framesAtActive = 0;                   // 那一刻已經換上幾張（之前的是黑幀）
    uint32_t firstFrameMs = 0;
    xrstatus::ChangeTracker changes;
    xrstatus::Visibility vis;
    xrstatus::State cur;
    // §VR-HUD T56：不順原因的判斷與 log
    xrstatus::CauseTracker cause;
    xrstatus::Cause lastLoggedCause = xrstatus::Cause::Normal;
    bool haveServerState = false;                  // 收過主機的 S2C_STATE
    uint8_t serverState = 0;                       // 最近一次 STATE.state
    uint32_t hostHintUntilMs = 0;                  // 主機提示（Steam 忙、雙顯卡重啟等）期間：不報主機沒出幀
    uint32_t lastRepairTotal = 0;                  // 上一秒的補包累計（LiGetVrRepairStats）
    bool haveRepairTotal = false;
    struct RepairSample {
        uint32_t ms = 0;
        uint32_t n = 0;
    };
    RepairSample repairs[12] = {};
    size_t repairAt = 0;
    bool haveSample = false;
    bool resample = false;                         // 狀態剛變（收到通知）：不等下一秒
    uint32_t lastTickMs = 0;
    uint32_t lastSampleMs = 0;
    uint32_t lastFpsMs = 0;
    uint32_t lastLogMs = 0;
    uint32_t lastLinkMs = 0;
    uint64_t lastFrames = 0;
    xrstatus::StreamRate rate;
    xrstatus::Link localLink = xrstatus::Link::Unknown;
    const void* ctx = nullptr;                     // 面板的貼圖交給了哪一個 XrContext
    bool sentVisible = false;
    bool drawn = false;                            // 目前的內容（cur＋marks）已經畫過、交出去了
    uint32_t drawnMarks = 0;
    uint32_t lastHostStatsMs = 0;                  // 最近收到主機 STATS 的時刻（SDL_GetTicks）
    bool haveHostStats = false;
    bool prefPerfOverlay = false;                  // 開場時的 showPerformanceOverlay 設定
    bool visLogged = false;                        // 顯示／隱藏狀態是否印過
    bool lastVisShown = false;
    int lastVisReason = -1;
    int lastBlockReason = -1;
};
VrStatusState s_VrStatus;

// 到 hostAddress 的路走的是無線還是有線。分不出來回 Unknown（面板就不寫），不猜
xrstatus::Link probeLocalLink(const QString& hostAddress)
{
    QUdpSocket probe;  // UDP 的 connect 只查路由表，不送封包
    probe.connectToHost(hostAddress, 9);
    const QHostAddress local = probe.localAddress();
    if (local.isNull() || local.isLoopback()) {
        return xrstatus::Link::Unknown;
    }
    for (const QNetworkInterface& nif : QNetworkInterface::allInterfaces()) {
        for (const QNetworkAddressEntry& e : nif.addressEntries()) {
            if (!e.ip().isEqual(local)) {
                continue;
            }
#ifdef Q_OS_LINUX
            // Qt 靠 wireless extensions 分辨，Wi-Fi 7 的驅動已經不支援、會被當成有線；看 sysfs
            const QString sys = QStringLiteral("/sys/class/net/") + nif.name();
            if (QFile::exists(sys + QStringLiteral("/phy80211")) || QFile::exists(sys + QStringLiteral("/wireless"))) {
                return xrstatus::Link::Wifi;
            }
            return QFile::exists(sys + QStringLiteral("/device")) && nif.type() == QNetworkInterface::Ethernet ? xrstatus::Link::Wired
                                                                                                               : xrstatus::Link::Unknown;
#else
            return nif.type() == QNetworkInterface::Wifi       ? xrstatus::Link::Wifi
                   : nif.type() == QNetworkInterface::Ethernet ? xrstatus::Link::Wired
                                                               : xrstatus::Link::Unknown;
#endif
        }
    }
    return xrstatus::Link::Unknown;
}
}  // namespace

void Session::handleVrMessage(const uint8_t* tlv, int length)
{
    int off = 0;
    while (off + 2 <= length) {
        const uint8_t type = tlv[off];
        const uint8_t len = tlv[off + 1];
        if (off + 2 + len > length) {
            SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION,
                        "[VIPLE-VR-SESSION] truncated VR_S2C TLV (type=%u len=%u remaining=%d)",
                        type, len, length - off - 2);
            break;
        }
        const uint8_t* payload = tlv + off + 2;

        switch (type) {
        case VIPLE_VR_S2C_NOTICE:
            // §VR-PADMODE：server 切換了 Xbox 手把模式（或建不了虛擬手把），頭盔裡提示 3 秒
            if (len >= 1) {
                QString text;
                int toastMs = 3000;
                switch (payload[0]) {
                case VIPLE_VR_NOTICE_PAD_ON_AUTO:
                    text = tr("This game doesn't use VR controllers - switched to Xbox controller mode");
                    m_VrPadModeOn = true;
                    break;
                case VIPLE_VR_NOTICE_PAD_ON_MANUAL:
                    text = tr("Xbox controller mode: on");
                    m_VrPadModeOn = true;
                    break;
                case VIPLE_VR_NOTICE_PAD_OFF_MANUAL:
                    text = tr("Xbox controller mode: off (VR controllers)");
                    m_VrPadModeOn = false;
                    break;
                case VIPLE_VR_NOTICE_PAD_UNAVAILABLE:
                    text = tr("Xbox controller mode unavailable: install ViGEmBus on the host");
                    break;
                case VIPLE_VR_NOTICE_MIC_UNAVAILABLE:
                    text = tr("Microphone not available on the host: Steam's \"Steam Streaming Microphone\" device was not found");
                    break;
                case VIPLE_VR_NOTICE_DUAL_GPU_DEGRADED: {
                    // §VR-DUALGPU B5：host 的一卡一眼中途停了，第一張卡改畫兩眼（畫面不斷）；下一場這款遊戲用單卡
                    const unsigned reason = len >= 2 ? payload[1] : 0;
                    s_VrStatus.stoppedReason = static_cast<int>(reason);  // §VR-HUD：提示過了就不見，面板一直看得到
                    s_VrStatus.resample = true;
                    // 原因的文字和面板共用（xrstatuspanel.cpp）；重開遊戲的那幾種（0x80 起）句子裡就有說
                    text = tr("Dual-GPU VR acceleration: turned off (%1)").arg(xrstatus::dualStoppedReason(static_cast<int>(reason)).toast);
                    toastMs = reason >= VIPLE_VR_DUAL_NOTICE_RELAUNCH_ONE_GPU ? 5000 : 4000;
                    // §VR-HUD T56：重啟遊戲的空檔主機不出幀，提示期間不可以報「主機沒有出幀」
                    s_VrStatus.hostHintUntilMs = SDL_GetTicks() + static_cast<uint32_t>(toastMs) + 500u;
#ifdef HAVE_OPENXR
                    if (m_XrContext != nullptr) {
                        m_XrContext->dualIntroDegraded();  // §VR-DUAL-INTRO：過場還在播的話右眼闔上、不播同調
                    }
#endif
                    SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION,
                                "[VIPLE-VR-DUAL] host stopped one GPU per eye mid-session (reason=%u); the first GPU now renders both eyes",
                                reason);
                    break;
                }
                case VIPLE_VR_NOTICE_GAME_VIDEO_BLANK:
                    // §VR-DXVK（2026-12-18）：選了「啟用」，這款遊戲的影片在雙顯卡加速下顯示不出來（主機的 DXVK 開不了共用貼圖）。
                    // 照使用者的選擇繼續用兩張卡，只說明怎麼看得到影片
                    text = tr("Videos in this game can't be shown while Dual-GPU VR acceleration is On. "
                              "To watch them, set Dual-GPU VR acceleration to Auto or Off.");
                    toastMs = 6000;
                    SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION, "[VIPLE-VR-DXVK] host: videos in this game are blank with two GPUs (Dual-GPU VR is On)");
                    break;
                case VIPLE_VR_NOTICE_GAME_NOT_IN_VR:
                    // §VR-GAME-NOT-IN-VR：主機走 SteamVR 時啟動的遊戲開著卻沒進 VR。結束 VR 串流時主機會把這款遊戲一起關掉
                    //（/cancel → quit_steam_game），所以不能寫「結束串流去桌面看」：要講明遊戲會關、到桌面要重開一次。
                    // 提示框只放得下三行，句子要短（譯文會更長）
                    text = tr("This game hasn't entered VR. If it isn't still loading, end the stream (that also closes the game), then open it from Desktop to answer its prompt or turn on VR.");
                    toastMs = 8000;
                    s_VrStatus.hostHintUntilMs = SDL_GetTicks() + static_cast<uint32_t>(toastMs) + 500u;
                    SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION, "[VIPLE-VR-FOCUS] host: the game is open but has not entered VR");
                    break;
                case VIPLE_VR_NOTICE_STEAM_BUSY: {
                    // §VR-STEAM-BUSY：主機上的 Steam 正在更新遊戲或做啟動前準備，完成後會自動啟動
                    const unsigned kind = len >= 2 ? payload[1] : 0;
                    text = (kind == 1)
                        ? tr("Steam on the host is updating this game. The game starts by itself when the update is done.")
                        : tr("Steam on the host is getting this game ready. The game starts by itself when that is done.");
                    toastMs = 8000;
                    s_VrStatus.hostHintUntilMs = SDL_GetTicks() + static_cast<uint32_t>(toastMs) + 500u;
                    SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                                "[VIPLE-VR-HOLD] host: Steam is busy before it starts the game (kind=%u)",
                                kind);
                    break;
                }
                case VIPLE_VR_NOTICE_DUAL_GPU_UNAVAILABLE: {
                    // §VR-DUALGPU（2026-12-10）：client 選「啟用」但這一場協商改用單卡
                    m_VrDualUnavailableNoticed = true;
                    const unsigned reason = len >= 2 ? payload[1] : VIPLE_VR_DUAL_UNAVAIL_OTHER;
                    SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                                "[VIPLE-VR-DUAL] host chose single GPU despite Dual-GPU VR=On (reason=%u)",
                                reason);
                    s_VrStatus.unavailReason = static_cast<int>(reason);  // §VR-HUD
                    s_VrStatus.resample = true;
                    if (m_VrLaunch.dualGpuMode != 1) {
                        break;  // 「自動」「關閉」只用一張卡是正常的：不跳提示，面板看得到
                    }
                    if (reason == VIPLE_VR_DUAL_UNAVAIL_CLIENT_DECODER && !m_VrLaunch.offeredDual()) {
                        break;  // 我們自己沒提：exec() 開頭已經用同一句說過
                    }
                    text = tr("Dual-GPU VR acceleration is on, but this session uses one GPU: %1")
                               .arg(xrstatus::dualUnavailableReason(static_cast<int>(reason), xrstatus::DualMode::On).toast);
                    toastMs = 5000;
                    break;
                }
                default:
                    break;
                }
                SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION, "[VIPLE-VR-PADMODE] server notice %u", payload[0]);
#ifdef HAVE_OPENXR
                if (!text.isEmpty() && m_XrContext != nullptr) {
                    m_XrContext->showToast(text, toastMs);
                }
#endif
            }
            break;
        case VIPLE_VR_S2C_STATE:
            if (len >= sizeof(VIPLE_VR_TLV_STATE)) {
                VIPLE_VR_TLV_STATE st;
                memcpy(&st, payload, sizeof(st));
                SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                            "[VIPLE-VR-SESSION] server state=%u progress=%u code=%u",
                            st.state, st.progress, st.code);
                // §VR-HUD T56：編排中（載入）與 IDLE（暫停／結束）不算主機沒出幀
                s_VrStatus.haveServerState = true;
                s_VrStatus.serverState = st.state;
                if (st.state == VIPLE_VR_STATE_HMD_ACTIVE || st.state == VIPLE_VR_STATE_STUB_ECHO) {
                    s_VrStatus.hostHintUntilMs = 0;
                }
                // §VR-HUD：之後換上的新影像才是遊戲畫面（編排期間主機照送黑幀）
                if ((st.state == VIPLE_VR_STATE_HMD_ACTIVE || st.state == VIPLE_VR_STATE_STUB_ECHO) && !s_VrStatus.hostActive) {
                    s_VrStatus.hostActive = true;
#ifdef HAVE_OPENXR
                    s_VrStatus.framesAtActive = m_XrContext != nullptr ? m_XrContext->pcvrNewFrames() : 0;
#endif
                }
#ifdef HAVE_OPENXR
                // §VR-DUAL-INTRO：遊戲接上了（host 的編排器進 ACTIVE）→ 過場收尾（沒在播就只記時刻）
                if (st.state == VIPLE_VR_STATE_HMD_ACTIVE && m_XrContext != nullptr) {
                    m_XrContext->dualIntroHostActive();
                }
#endif
                // §VR-LAUNCHER：編排器失敗（例：host 上有 VR 遊戲在跑、SteamVR 要重啟）時 server 只送 STATE ERROR、
                // 串流照常送黑幀，client 會一直停在 loading。顯示原因，經 SDL_QUIT 走正常退出（送 /cancel）。
                if (st.state == VIPLE_VR_STATE_ERROR && !m_VrServerErrorHandled) {
                    m_VrServerErrorHandled = true;
                    SDL_LogError(SDL_LOG_CATEGORY_APPLICATION,
                                 "[VIPLE-VR-SESSION] server could not start VR (code=%u) - ending the stream", st.code);
                    // §VR-HOST-ACTION：Steam 在主機桌面跳了對話框（授權合約等），server 把這次啟動留著（HOLD）。
                    // 頭盔 VR 介面開的子行程：先在 stderr 印記號（要在下面的 "Stream error:" 之前），介面看到就不當錯誤，
                    // 改開主機桌面讓使用者處理。不是 VR 介面開的（命令列直接開）就只是一般的錯誤訊息
                    if (st.code == VIPLE_VR_STATE_CODE_HOST_ACTION_REQUIRED) {
                        SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION,
                                    "[VIPLE-VR-HOST-ACTION] Steam on the host is waiting for the user - ending the VR stream");
                        if (VrHostHold::shellChild()) {
                            fprintf(stderr, "%s\n", VrHostHold::kChildHostActionMarker);
                            fflush(stderr);
                        }
                    }
                    // §VR-COMPAT-RETRY：主機記下了這款遊戲改走 SteamVR。頭盔 VR 介面開的子行程印記號（同樣要在 "Stream error:" 之前），
                    // 介面看到就自動對同一款遊戲再開一次（每次點遊戲最多一次，backend/vrcompatretry.h）
                    if (st.code == VIPLE_VR_STATE_CODE_COMPAT_NEXT_MODE && VrHostHold::shellChild()) {
                        SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                                    "[VIPLE-VR-COMPAT-RETRY] the host will use a more compatible mode for this game - telling the VR shell");
                        fprintf(stderr, "%s\n", vrcompatretry::kChildMarker);
                        fflush(stderr);
                    }
                    emit displayLaunchError(vrServerErrorText(st.code));
                    SDL_Event quit = {};
                    quit.type = SDL_QUIT;
                    SDL_PushEvent(&quit);
                }
                // §VR-GAME-CRASH：遊戲在 host 上自己當掉，server 正常收串流、並用 IDLE 帶這個 code 說明。不顯示的話
                // 使用者只看到串流自己退出（2026-12-05 配戴）。這裡只留訊息；結束由 server 接著送的結束通知處理
                // §VR-GAME-STUCK-NOTIFY（2026-12-13）：遊戲離開 VR 後卡住、host 把它關掉並收場（code 28）走同一條路。
                // 認得哪些 code、訊息與翻譯都在 xrendnotice.h；不認得的 IDLE code 照舊只記上面那行 log
                else if (st.state == VIPLE_VR_STATE_IDLE && xrendnotice::isEndReason(st.code) && !m_VrServerErrorHandled) {
                    m_VrServerErrorHandled = true;
                    SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION, "%s", xrendnotice::logLine(st.code));
                    QString hostName;
                    {
                        QReadLocker computerLock(&m_Computer->lock);  // §REVIEW-1215 R057：name 會被輪詢執行緒整份換掉
                        hostName = m_Computer->name;
                    }
                    emit displayLaunchError(xrendnotice::text(st.code, hostName));
                }
            }
            break;
        case VIPLE_VR_S2C_RATE:
            // §VR-RATE-AUTO：host 套用（或拒絕）了「每幾張送一張」。只有 OpenXR 的 PCVR 會送要求；沒有 OpenXR 的建置
            // （Windows、Linux x64）XrContext 只有前向宣告，不能碰它的成員（2.0.96～2.0.121 這裡少了保護，那幾版在這些平台編不過）
#ifdef HAVE_OPENXR
            if (len >= sizeof(VIPLE_VR_TLV_RATE_APPLIED) && m_XrContext != nullptr) {
                VIPLE_VR_TLV_RATE_APPLIED a;
                memcpy(&a, payload, sizeof(a));
                m_XrContext->onPcvrRateApplied(a.div, a.accepted != 0, a.seq);
            }
#endif
            break;
        case VIPLE_VR_S2C_HZ:
            // §VR-RATE-HZ：host 的串流更新率與畫質狀態（C2S_HZ 的回覆，或每秒一則）。OpenXR 的 PCVR 交給 XrContext 的判斷器；
            // --vr-emulate（dev，--vr-test-hz）沒有判斷器，只把 host 回的內容印出來
            if (len >= sizeof(VIPLE_VR_TLV_HZ_STATUS)) {
                VIPLE_VR_TLV_HZ_STATUS hs;
                memcpy(&hs, payload, sizeof(hs));
                s_VrStatus.hzTargetKbps = static_cast<int>((std::min<uint32_t>)(hs.targetKbps, 10000000u));  // §VR-HUD
#ifdef HAVE_OPENXR
                if (m_XrContext != nullptr) {
                    m_XrContext->onPcvrHzStatus(hs.hzX10, hs.seq, hs.result, hs.flags, hs.div, hs.qpX10, hs.targetKbps);
                }
#endif
                if (m_Preferences->vrEmulate) {
                    SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                                "[VIPLE-VR-HZ] dev: host %s seq=%u: stream %.1f Hz div=%u, can change mid-session=%d, encoder QP %.1f, "
                                "bitrate target %u kbps, first frame %u",
                                hs.result == VIPLE_VR_HZ_RESULT_STATUS ? "status" : (hs.result == VIPLE_VR_HZ_RESULT_APPLIED ? "applied" : "refused"),
                                hs.seq, hs.hzX10 / 10.0, hs.div, (hs.flags & VIPLE_VR_HZ_F_CAPABLE) ? 1 : 0, hs.qpX10 / 10.0, hs.targetKbps,
                                hs.firstFrame);
                }
            }
            break;
        case VIPLE_VR_S2C_RSCALE: {
            // §VR-RSCALE-AUTO：server 這一場的建議算圖比例與原因。比例只影響遊戲算圖（下一次啟動生效），
            // 不改串流尺寸；使用者可在 server 設定頁改成固定比例。
            if (len >= sizeof(VIPLE_VR_TLV_RSCALE)) {
                VIPLE_VR_TLV_RSCALE r;
                memcpy(&r, payload, sizeof(r));
                m_VrRscaleApplied = r.appliedPct;
                m_VrRscaleNext = r.nextPct;
                m_VrRscaleBase = r.basePct;
                m_VrRscaleMode = r.mode;
                m_VrRscaleReason = r.reason;
                s_VrStatus.rscalePct = r.appliedPct;  // §VR-HUD
                SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                            "[VIPLE-VR-RSCALE] server applied=%u%% next=%u%% base=%u%% mode=%s reason=%s",
                            r.appliedPct, r.nextPct, r.basePct, r.mode == 0 ? "auto" : "fixed", vrRscaleReasonName(r.reason));
#ifdef HAVE_OPENXR
                xrHelpSetRenderPct(r.appliedPct);
                const auto reasonText = [this](uint8_t reason) -> QString {
                    switch (reason) {
                    case VIPLE_VR_RSCALE_REASON_REMEMBERED:
                        return tr("auto: kept from the previous session");
                    case VIPLE_VR_RSCALE_REASON_DOWN:
                        return tr("auto: the host measured dropped frames");
                    case VIPLE_VR_RSCALE_REASON_UP:
                        return tr("auto: the host had headroom again");
                    case VIPLE_VR_RSCALE_REASON_AT_MIN:
                        return tr("auto: already at the minimum");
                    case VIPLE_VR_RSCALE_REASON_CLAMPED:
                        return tr("auto: limited by the configured maximum");
                    case VIPLE_VR_RSCALE_REASON_REVERT:
                        return tr("auto: the higher scale did not hold");
                    case VIPLE_VR_RSCALE_REASON_FIXED:
                        return tr("fixed by the host setting");
                    default:
                        return QString();
                    }
                };
                if (m_XrContext != nullptr && (!m_VrRscaleToasted || r.nextPct != m_VrRscaleToastedNext)) {
                    QString text;
                    if (r.appliedPct != r.nextPct) {
                        text = tr("Render scale: %1% now, %2% next time (%3)").arg(r.appliedPct).arg(r.nextPct).arg(reasonText(r.reason));
                    } else if (r.mode == 0 && r.reason != VIPLE_VR_RSCALE_REASON_NONE) {
                        text = tr("Render scale: %1% (%2)").arg(r.appliedPct).arg(reasonText(r.reason));
                    }
                    // §REVIEW-1215 R057：沒有可顯示的文字就別鎖住，否則之後真正調整比例時不會再提示。
                    if (!text.isEmpty()) {
                        m_VrRscaleToasted = true;
                        m_VrRscaleToastedNext = r.nextPct;
                        m_XrContext->showToast(text, 5000);
                    }
                }
#endif
            }
            break;
        }
        case VIPLE_VR_S2C_STATS: {
            // 欄位只往後加：依 len 能讀多少算多少。計數欄位是 session 累計值
            //（STATS 走 UNSEQUENCED，掉一筆不會漏算），區間值 = 兩個快照相減
            VIPLE_VR_TLV_STATS st;
            memset(&st, 0, sizeof(st));
            memcpy(&st, payload, (size_t)len < sizeof(st) ? (size_t)len : sizeof(st));
            m_VrServerStatsLatest = st;
            s_VrStatus.host = xrstatus::parseStats(payload, len);  // §VR-HUD：新欄位要看 len 與每一欄自己的「不知道」
            s_VrStatus.lastHostStatsMs = SDL_GetTicks();
            s_VrStatus.haveHostStats = true;
            m_VrServerStatsCount++;
            const uint32_t now = SDL_GetTicks();
            if (m_VrServerStatsLastLogMs == 0) {
                m_VrServerStatsAtLog = st;
                m_VrServerStatsLastLogMs = now;
            }
            else if (now - m_VrServerStatsLastLogMs >= 10000) {
                const VIPLE_VR_TLV_STATS& a = m_VrServerStatsAtLog;
                SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                            "[VIPLE-VR-STATS] server %.1fs (%u msgs): poseRx=%u ooo=%u gap=%u tagged=%u fallback=%u "
                            "lossRx=%u waves=%u | refreshStartRx=%u | haptics rx=%u queued=%u dupDrop=%u expiredDrop=%u",
                            (now - m_VrServerStatsLastLogMs) / 1000.0, m_VrServerStatsCount,
                            st.poseRx - a.poseRx, st.poseOutOfOrder - a.poseOutOfOrder,
                            st.poseGap - a.poseGap, st.framesTagged - a.framesTagged,
                            st.framesFallback - a.framesFallback, st.lossRx - a.lossRx,
                            st.refreshWaves - a.refreshWaves, m_VrRefreshStartRx,
                            m_VrHapticRx, m_VrHapticQueued, m_VrHapticDroppedDup, m_VrHapticDroppedExpired);
                m_VrServerStatsAtLog = st;
                m_VrServerStatsCount = 0;
                m_VrRefreshStartRx = 0;
                m_VrServerStatsLastLogMs = now;
            }
            break;
        }
        case VIPLE_VR_S2C_REFRESH_START:
            // 恢復狀態機已在 common-c 的控制接收執行緒處理，這裡只計數
            m_VrRefreshStartRx++;
            break;
        case VIPLE_VR_S2C_HAPTIC:
            // M4a R2：控制器震動 → XrContext haptic 佇列 → XR frame thread xrApplyHapticFeedback。
            // 本函式與 destroyXrContext 都在 main thread，不會與拆除競爭
            if (len >= 20) {
                VIPLE_VR_TLV_HAPTIC h;
                memset(&h, 0, sizeof(h));
                memcpy(&h, payload, (std::min)((size_t)len, sizeof(h)));
                m_VrHapticRx++;
#if defined(Q_OS_ANDROID) && defined(HAVE_OPENXR)
                if (m_XrPcvr && m_XrContext != nullptr) {
                    m_XrContext->noteQuestHapticRx();
                }
#endif

                // §VR-HAPTIC-REDUNDANT：去重（分左右手，32-bit 序號安全迴繞比對）。device 是 VIPLE_VR_POSE_LEFT(1)／RIGHT(2)
                const unsigned dev = (unsigned)h.device - VIPLE_VR_POSE_LEFT;
                if (dev >= 2) {
                    break;  // §REVIEW-1111（第二輪）：不是左右手的裝置編號，不往下送（也不經過去重）
                }
                if (dev < 2) {
                    if (m_VrHapticHaveEventId[dev]) {
                        if ((int32_t)(h.eventId - m_VrHapticLastEventId[dev]) <= 0) {
                            m_VrHapticDroppedDup++;
                            break;
                        }
                    }
                    m_VrHapticLastEventId[dev] = h.eventId;
                    m_VrHapticHaveEventId[dev] = true;
                }

                // §REVIEW-1127 qt_xr #10：震動長度夾在 2 秒（和 server vr_bridge_win 的上限相同，合法 server 不會超過）。
                // 原本 host 送來的值直接變成 OpenXR duration，下面的過期寬限也用它算，值很大時過期判斷等於失效
                if (h.durationUs > 2000000u) {
                    static uint32_t s_HapticClamped = 0;  // 只在主執行緒（handleVrMessage）
                    if (s_HapticClamped++ < 3) {
                        SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION,
                                    "[VIPLE-VR-HAPTIC] duration %u us from host clamped to 2000000 us (count=%u)",
                                    h.durationUs, s_HapticClamped);
                    }
                    h.durationUs = 2000000u;
                }

                // §VR-HAPTIC-REDUNDANT：過期判定（超過 durationUs + 50 ms 寬限丟棄）。寬限要蓋過正常的單程延遲與時鐘
                // 估計誤差，否則短促的震動（幾 ms）在一般網路下第一份就會被丟掉
                if (h.timestampNs != 0) {
                    const uint64_t nowNs = (uint64_t)std::chrono::duration_cast<std::chrono::nanoseconds>(
                        std::chrono::steady_clock::now().time_since_epoch()).count();
                    if (nowNs > h.timestampNs) {
                        const uint64_t ageNs = nowNs - h.timestampNs;
                        const uint64_t maxAgeNs = ((uint64_t)h.durationUs + 50000ull) * 1000ull;
                        if (ageNs > maxAgeNs) {
                            m_VrHapticDroppedExpired++;
                            break;
                        }
                    }
                }
#ifdef HAVE_OPENXR
                if (m_XrPcvr && m_XrContext != nullptr) {
                    m_XrContext->queueHaptic(h.device, h.durationUs, h.frequencyHz, h.amplitude);
                    m_VrHapticQueued++;
                }
#endif
                if (m_VrHapticRx <= 3 || m_VrHapticRx % 50 == 0) {
                    SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                                "[VIPLE-VR-HAPTIC] rx=%u queued=%u dupDrop=%u expiredDrop=%u device=%u dur=%u us freq=%.0f Hz amp=%.2f id=%u",
                                m_VrHapticRx, m_VrHapticQueued, m_VrHapticDroppedDup, m_VrHapticDroppedExpired, h.device, h.durationUs,
                                (double)h.frequencyHz, (double)h.amplitude, h.eventId);
                }
            }
            break;
        default:
            // 不認得的 subtype 依 len 跳過（前向相容）
            break;
        }
        off += 2 + len;
    }
}

bool Session::pcvrCannotFallBackToFlat() const
{
#if defined(Q_OS_LINUX) && !defined(Q_OS_ANDROID) && !defined(STEAM_LINK)
    return m_Preferences->displayTarget == StreamingPreferences::DT_PCVR && !m_Preferences->vrEmulate &&
           qEnvironmentVariableIsEmpty("DISPLAY") && qEnvironmentVariableIsEmpty("WAYLAND_DISPLAY");
#else
    return false;
#endif
}

void Session::vrFallBackToFlat(const QString& userMessage)
{
    if (m_VrNoFlatError.isEmpty() && pcvrCannotFallBackToFlat()) {
        m_VrNoFlatError = userMessage;
    }
}

QString Session::vrServerErrorText(unsigned code) const
{
    QString host;
    {
        QReadLocker computerLock(&m_Computer->lock);  // §REVIEW-1215 R057：name 會被輪詢執行緒整份換掉
        host = m_Computer->name;
    }
    switch (code) {
    case VIPLE_VR_STATE_CODE_VRLINK_ACTIVE:
    case VIPLE_VR_STATE_CODE_OTHER_HMD_ACTIVE:
        return tr("Another headset is using SteamVR on %1 (for example Steam Link). Disconnect it, then try again.").arg(host);
    case VIPLE_VR_STATE_CODE_VR_APP_RUNNING:
        return tr("A VR game is already running on %1 without VipleStream. Quit it, then try again.").arg(host);
    case VIPLE_VR_STATE_CODE_STEAMVR_RESTART_REQUIRED:
        return tr("SteamVR on %1 has to restart, but a VR game is still running there. Quit the game first "
                  "(Quit Game in the app list), then try again.").arg(host);
    case VIPLE_VR_STATE_CODE_SAFE_MODE:
        return tr("SteamVR on %1 started in safe mode and blocked the VipleStream driver. Restart SteamVR on the host, then try again.").arg(host);
    case VIPLE_VR_STATE_CODE_STEAMVR_NOT_INSTALLED:
        return tr("SteamVR is not installed on %1.").arg(host);
    case VIPLE_VR_STATE_CODE_STEAM_NOT_LOGGED_IN:
        return tr("Steam is not signed in on %1. Sign in to Steam on the host (for example in desktop mode), then try again.").arg(host);
    case VIPLE_VR_STATE_CODE_NO_USER_SESSION:
        return tr("Nobody is signed in to Windows on %1.").arg(host);
    case VIPLE_VR_STATE_CODE_HOST_LOCKED:
        return tr("%1 is on the Windows sign-in or lock screen. Sign in on the host, then try again.").arg(host);
    case VIPLE_VR_STATE_CODE_HMD_TIMEOUT:
    case VIPLE_VR_STATE_CODE_STEAMVR_LAUNCH_FAILED:
        return tr("SteamVR on %1 did not start in time. Try again.").arg(host);
    case VIPLE_VR_STATE_CODE_HOST_ACTION_REQUIRED:
        // §VR-HOST-ACTION：平面視窗版不自動切桌面，只說明
        return tr("Steam on %1 is waiting for you to respond to a dialog on the host (for example a license agreement). "
                  "Respond to it on the host, then try again.").arg(host)
               + QStringLiteral(" ")
               + tr("If there is no dialog on the host, the same Steam account is playing a game on another device: quit that game, then try again.");
    case VIPLE_VR_STATE_CODE_STEAM_LIBRARY_LOCKED:
        // §VR-LIBRARY-LOCKED：Steam 直接拒絕啟動，主機桌面上沒有東西可以按
        return tr("This game comes from the Steam Family library, and another account is playing it now. Try again when that account has quit the game.");
    case VIPLE_VR_STATE_CODE_DUAL_GPU_FAILED:
        // §VR-DUALGPU B5：一卡一眼場次中第二張顯示卡出錯，host 收掉了這一場。§DUAL-RULES（2.1.28）：下一場用幾張卡看使用者的設定
        //（「啟用」每場都再用兩張），不可以說「下次會用一張」
        return tr("Dual-GPU VR acceleration failed on the second graphics card on %1, so this session ended.").arg(host);
    case VIPLE_VR_STATE_CODE_COMPAT_NEXT_MODE:
        // §VR-COMPAT：這款遊戲用 host 自己的 VR runtime 起不來；host 記下來了，下一次啟動改用較相容的方式（Windows：SteamVR）。
        // 頭盔 VR 介面會自動重開一次（§VR-COMPAT-RETRY），看到這句的是命令列，或自動重開之後又失敗。
        // HITMAN 那種「遊戲開了、卻一直沒有進入 VR」常是遊戲在主機桌面上等人操作（啟動器、選單），補一句說明
        return tr("This game did not start correctly with the VipleStream VR runtime on %1. "
                  "The host remembered this and will use a more compatible mode next time. Start the game again.").arg(host) +
               QStringLiteral("\n\n") +
               tr("If the game opened on the host but never switched to VR, it may be waiting for input on the host's desktop "
                  "(for example a launcher or a menu). Check it in desktop mode, then start the game again.");
    case VIPLE_VR_STATE_CODE_COMPAT_UNSUPPORTED:
        // §VR-COMPAT：遊戲要的 OpenVR 介面，host 隨附的轉換層沒有，也沒有別的方式可退
        return tr("This game uses OpenVR features that the VipleStream VR runtime on %1 does not support yet. "
                  "Details are on the host's web UI, VR tab.").arg(host);
    default:
        return tr("%1 could not start VR (error %2).").arg(host).arg(code);
    }
}

void Session::decideVrRequest()
{
    m_VrRequested = false;
    vrStatusReset();  // §VR-HUD
    VrDualEye::setActive(false);  // §VR-DUAL-EYE：/launch 的回應確認了才打開
    VrLossHold::setWaveFrames(0);  // §VR-LOSS-HOLD-SHOW：同上，/launch 回應之後才設
    if (m_Preferences->displayTarget != StreamingPreferences::DT_PCVR) {
        return;
    }

    // §REVIEW-1215 R057：以下 host 能力／名稱／relay 狀態都在寫鎖下被輪詢執行緒整份替換，先一次讀鎖內複製。
    int hostVrCaps = 0;
    int hostVrProto = 0;
    QString hostName;
    bool hostViaRelay = false;
    {
        QReadLocker computerLock(&m_Computer->lock);
        hostVrCaps = m_Computer->vipleStreamVr;
        hostVrProto = m_Computer->vipleStreamVrProto;
        hostName = m_Computer->name;
        hostViaRelay = m_Computer->onlineViaRelay;
    }

    // 不變式 5：XR 在 /launch 之前就不可用 → 退回平面模式，不中斷串流
#ifndef HAVE_OPENXR
    if (!m_Preferences->vrEmulate) {
        SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION,
                    "[VIPLE-VR-SESSION] display target PCVR needs an XR runtime, which this build "
                    "does not have (CONFIG+=openxr); use --vr-emulate. Streaming flat.");
        return;
    }
#endif
    if (!(hostVrCaps & VIPLE_VR_SERVER_CAP_PCVR) ||
            hostVrProto < VIPLE_VR_PROTO_VERSION) {
        SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION,
                    "[VIPLE-VR-SESSION] host does not offer PCVR (VipleStreamVR=0x%x proto=%d) — streaming flat",
                    hostVrCaps, hostVrProto);
        vrFallBackToFlat(tr("%1 doesn't offer VR streaming. It needs VipleStream Server 2.0 or later with PCVR enabled.")
                             .arg(hostName));
        return;
    }
    // 下面兩種情況在 /launch 之後才退回平面的話，平面串流會留著 VR 的形狀（2W×H@Hz、
    // 沒做 FRUC 減半），所以在套用 VR 形狀之前就擋下
    if (hostViaRelay || m_Preferences->forceRelayStream) {
        SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION,
                    "[VIPLE-VR-SESSION] host is reachable only via relay — VR not requested "
                    "(transport unsupported before GA), streaming flat");
        vrFallBackToFlat(tr("%1 is only reachable through the relay. VR streaming needs a direct connection.")
                             .arg(hostName));
        return;
    }
    // §VR-AV1（2026-12-02）：以前 AV1 還沒有 VR 解碼路徑，這裡直接把「強制 AV1＋PCVR」退回平面。
    // 現在頭盔的 iris 有 AV1 硬解、VR 也完成協商；強制 AV1 交給下面 initialize() 的硬解探測
    // （沒有硬解就移除 AV1、照使用者原則退回 HEVC），不再於 /launch 前擋掉。

    m_VrLaunch = VrLaunchConfig();
    m_VrLaunch.eyeWidth = m_Preferences->vrEyeWidth;
    m_VrLaunch.eyeHeight = m_Preferences->vrEyeHeight;
    // vrRefreshHz 0＝頭盔最高：XR 路徑在 setupXrPcvr() 換成量到的更新率；模擬頭盔沒有 runtime 可問，用 90
    m_VrLaunch.refreshHz = m_Preferences->vrRefreshHz > 0 ? m_Preferences->vrRefreshHz : 90;
    m_VrLaunch.fovea = m_Preferences->vrFoveation;  // §VR-FOVEA
    m_VrLaunch.dualGpuMode = m_Preferences->vrDualGpuMode;  // §VR-DUALGPU
    // §VR-FOVEA-TILES：注視點開著時帶上設定頁選的大小（1 小、2 中、3 大）；dev 的 --vr-fovea-tiles 優先（0＝這一場不分塊）。
    // 注視點關著就不帶。舊 host 不認得這個參數（略過），照它原本的注視點做法
    m_VrLaunch.foveaTilesReq = m_Preferences->vrFoveaTilesReq >= 0 ? m_Preferences->vrFoveaTilesReq
                               : (m_Preferences->vrFoveation > 100 ? qBound(1, m_Preferences->vrFoveaTiles, 3) : -1);
    // §VR-FRUC-SRV：半速＋補幀且未指定 local/game 時，向 host 提出 server 協力殘差 MV
    // §VR-SYNTH-AUTO（2026-12-05）：設定是「自動」（全速、網路不穩時降半速）的場次，降到半速的那一段也會補幀
    //（XrContext 的 xrrate::SynthGate）。協力向量只能在 /launch 協商，要用就得開場提——這種場次不帶 vrSrvFruc=1
    //（每一張都算、都送），改帶 vrMvHalf=1（§VR-MV-HALF：只在 host 把串流降成半速的那一段；原因見檔頭）。
    // 模擬頭盔（--vr-emulate）沒有自動半速，一律不提
    m_VrLaunch.srvFruc = (m_Preferences->vrHalfRate && m_Preferences->vrSynth &&
                          m_Preferences->vrSynthMode != 2 && m_Preferences->vrSynthMode != 3);
    m_VrLaunch.mvHalf = xrrate::SynthGate::asksHostHalfVectors(
        xrrate::SynthGate::armed(m_Preferences->vrRateAuto, m_Preferences->vrHalfRate), m_Preferences->vrSynthMode,
        m_Preferences->vrEmulate);
    // §VR-DEV-NOLEARN（2026-12-19）：開發用的無人場次告訴 host（&vrDev=<遮罩>），host 這一場不把學到的姿態預測時間寫回
    //（以前要重啟 server 才清得掉）。一般場次遮罩是 0、不帶這個鍵
    {
        VrDevSession::Flags dev;
        dev.emulate = m_Preferences->vrEmulate;
        dev.syntheticHmd = m_Preferences->vrSyntheticHmd;
        dev.puppet = !m_Preferences->vrPuppetFile.isEmpty();
        dev.syntheticHands = m_Preferences->vrSyntheticHands;
        dev.syntheticToss = m_Preferences->vrSyntheticToss;
        dev.menuAt = m_Preferences->vrSyntheticMenuAtSec > 0.0;
        dev.uplinkGap = VrTrackingSender::uplinkGapTestActive();
        dev.testJitter = !m_Preferences->vrTestJitter.isEmpty();
        dev.uplinkReplay = VrTrackingSender::uplinkReplayActive();
        m_VrLaunch.devMask = VrDevSession::mask(dev);
    }
#ifdef HAVE_OPENXR
    if (!m_Preferences->vrEmulate && !setupXrPcvr()) {
        return;  // 已記原因；不變式 5（/launch 前）→ 平面
    }
#endif
    m_VrRequested = true;
    if (m_VrLaunch.devMask != 0) {  // §VR-DEV-NOLEARN：真的要送 PCVR 的 /launch 才印（XR 起不來退回平面時不印）
        SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                    "[VIPLE-VR-DEV-NOLEARN] dev session: vrDev=%u - the host keeps its learned pose prediction for later sessions",
                    m_VrLaunch.devMask);
    }
    SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                "[VIPLE-VR-SESSION] requesting PCVR (%s): eye=%dx%d hz=%d serverCaps=0x%x",
                m_Preferences->vrEmulate ? "emulated pose" : "XR runtime",
                m_VrLaunch.eyeWidth, m_VrLaunch.eyeHeight, m_VrLaunch.refreshHz,
                hostVrCaps);
}

void Session::clScHidFeatureRequest(uint8_t reportId, uint8_t op, uint8_t seq,
                                    const uint8_t* query, uint8_t queryLen) {
    // §SC-HID Phase 2C: host relays a Steam feature op to the real SC (transparent
    // proxy). forwardFeatureRequest replays it and returns the SC's response via
    // LiSendScHidFeatureReport (0x55000008), tagged with the same seq.
    if (s_ActiveSession == nullptr) {
        return;
    }
    // §REVIEW-1119：sc_hid 只截長度就對實體裝置下 feature。
    // op 不是 GET(1)/SET(2)、或 SET 卻沒有 type 位元組的，不要送出去。
    // report id 不擋：不同世代的 Steam 手把與接收器用的 id 沒有實機清單，擋錯會讓手把失效。
    // feature type 的白名單不在這裡做：Steam 正常會送的 opcode 沒有完整清單，擋錯會讓手把失效。
    if ((op != 1 && op != 2) ||
            (op == 2 && (query == nullptr || queryLen < 2))) {
        static bool s_rejectLogged = false;
        static Uint32 s_lastRejectLog = 0;
        const Uint32 now = SDL_GetTicks();
        if (!s_rejectLogged || (Uint32)(now - s_lastRejectLog) >= 1000) {
            s_rejectLogged = true;
            s_lastRejectLog = now;
            SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION,
                        "[SC-HID] dropping feature request id=0x%02x op=%u seq=%u qlen=%u",
                        reportId, (unsigned)op, seq, (unsigned)queryLen);
        }
        return;
    }
    s_ActiveSession->m_ScHid.forwardFeatureRequest(reportId, op, seq, query, queryLen);
}


bool Session::chooseDecoder(StreamingPreferences::VideoDecoderSelection vds,
                            SDL_Window* window, int videoFormat, int width, int height,
                            int frameRate, bool enableVsync, bool enableFramePacing, bool testOnly, IVideoDecoder*& chosenDecoder,
                            XrContext* xr, bool viewPhase)
{
    DECODER_PARAMETERS params;

    // We should never have vsync enabled for test-mode.
    // It introduces unnecessary delay for renderers that may
    // block while waiting for a backbuffer swap.
    SDL_assert(!enableVsync || !testOnly);

    params.width = width;
    params.height = height;
    params.frameRate = frameRate;
    params.videoFormat = videoFormat;
    params.window = window;
    params.enableVsync = enableVsync;
    params.enableFramePacing = enableFramePacing;
    params.testOnly = testOnly;
    params.vds = vds;
    // §VR M3a X2：只有真正串流的 decoder 才接 XR（能力探測的 testOnly 實例一律平面）
    params.xr = testOnly ? nullptr : xr;
    params.viewPhase = !testOnly && xr == nullptr && viewPhase;  // §VIEW-PHASE

    // [VIPLE-STARTUP]：這一次（探測或真的解碼器）花多久，出函式時印，成功與失敗都印
    struct StartupTimer {
        long long t0Ms;
        bool testOnly;
        int fmt, w, h, fps;
        IVideoDecoder** chosen;  // 呼叫端的變數：成功時是新的解碼器，失敗時下面會設成 nullptr
        ~StartupTimer()
        {
            const long long nowMs = startupNowMs();
            SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                        "[VIPLE-STARTUP] t=%lld chooseDecoder testOnly=%d fmt=0x%x %dx%d@%d ok=%d took=%lld ms",
                        nowMs, testOnly ? 1 : 0, fmt, w, h, fps, *chosen != nullptr ? 1 : 0, nowMs - t0Ms);
        }
    } startupTimer{startupNowMs(), testOnly, videoFormat, width, height, frameRate, &chosenDecoder};

    SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                "V-sync %s",
                enableVsync ? "enabled" : "disabled");

#ifdef HAVE_SLVIDEO
    chosenDecoder = new SLVideoDecoder(testOnly);
    if (chosenDecoder->initialize(&params)) {
        SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                    "SLVideo video decoder chosen");
        return true;
    }
    else {
        SDL_LogError(SDL_LOG_CATEGORY_APPLICATION,
                     "Unable to load SLVideo decoder");
        delete chosenDecoder;
        chosenDecoder = nullptr;
    }
#endif

#ifdef HAVE_FFMPEG
    chosenDecoder = new FFmpegVideoDecoder(testOnly);
    if (chosenDecoder->initialize(&params)) {
        SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                    "FFmpeg-based video decoder chosen");
        return true;
    }
    else {
        SDL_LogError(SDL_LOG_CATEGORY_APPLICATION,
                     "Unable to load FFmpeg decoder");
        delete chosenDecoder;
        chosenDecoder = nullptr;
    }
#endif

#if !defined(HAVE_FFMPEG) && !defined(HAVE_SLVIDEO)
#error No video decoding libraries available!
#endif

    // If we reach this, we didn't initialize any decoders successfully
    return false;
}

// §CODEC-LOG：設定頁的「影像編碼」（或 --video-codec）對應到哪一種編碼；「自動」＝沒有指定
static CodecRequest::Family requestedCodecFamily(StreamingPreferences::VideoCodecConfig vcc)
{
    switch (vcc) {
    case StreamingPreferences::VCC_FORCE_H264:
        return CodecRequest::Family::H264;
    case StreamingPreferences::VCC_FORCE_HEVC:
    case StreamingPreferences::VCC_FORCE_HEVC_HDR_DEPRECATED:
        return CodecRequest::Family::Hevc;
    case StreamingPreferences::VCC_FORCE_AV1:
        return CodecRequest::Family::Av1;
    case StreamingPreferences::VCC_FORCE_PYROWAVE:
        return CodecRequest::Family::PyroWave;
    case StreamingPreferences::VCC_AUTO:
        break;
    }
    return CodecRequest::Family::Auto;
}

int Session::drSetup(int videoFormat, int width, int height, int frameRate, void *, int)
{
    s_ActiveSession->m_ActiveVideoFormat = videoFormat;
    s_ActiveSession->m_ActiveVideoWidth = width;
    s_ActiveSession->m_ActiveVideoHeight = height;
    s_ActiveSession->m_ActiveVideoFrameRate = frameRate;

    // Defer decoder setup until we've started streaming so we
    // don't have to hide and show the SDL window (which seems to
    // cause pointer hiding to break on Windows).

    SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION, "Video stream is %dx%dx%d (format 0x%x)",
                width, height, frameRate, videoFormat);

    // §CODEC-LOG：總檢查。連線談出來的格式不是使用者指定的那一種編碼就講一行（原因在串流開始前的 [VIPLE-CODEC] 或
    // [VIPLE-VR-SESSION]／[VIPLE-VR-DUAL] 那幾行；這一行保證不管是哪一條路換掉的，log 裡一定看得到）。只記錄、不改行為
    {
        const CodecRequest::Family requested = requestedCodecFamily(s_ActiveSession->m_Preferences->videoCodecConfig);
        if (CodecRequest::replaced(requested, videoFormat)) {
            SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION,
                        "[VIPLE-CODEC] %s was requested, but the stream is %s (format 0x%x)",
                        CodecRequest::familyName(requested), CodecRequest::formatName(videoFormat), videoFormat);
        }
    }

    return 0;
}

int Session::drSubmitDecodeUnit(PDECODE_UNIT du)
{
    // Use a lock since we'll be yanking this decoder out
    // from underneath the session when we initiate destruction.
    // We need to destroy the decoder on the main thread to satisfy
    // some API constraints (like DXVA2). If we can't acquire it,
    // that means the decoder is about to be destroyed, so we can
    // safely return DR_OK and wait for the IDR frame request by
    // the decoder reinitialization code.

    if (SDL_TryLockMutex(s_ActiveSession->m_DecoderLock) == 0) {
        IVideoDecoder* decoder = s_ActiveSession->m_VideoDecoder;
        if (decoder != nullptr) {
            int ret = decoder->submitDecodeUnit(du);
            SDL_UnlockMutex(s_ActiveSession->m_DecoderLock);
            return ret;
        }
        else {
            SDL_UnlockMutex(s_ActiveSession->m_DecoderLock);
            return DR_OK;
        }
    }
    else {
        // Decoder is going away. Ignore anything coming in until
        // the lock is released.
        return DR_OK;
    }
}

void Session::getDecoderInfo(SDL_Window* window,
                             bool& isHardwareAccelerated, bool& isFullScreenOnly,
                             bool& isHdrSupported, QSize& maxResolution)
{
    IVideoDecoder* decoder;

    // VIPLE patch (§K.dd.probe.1) — default-assume HW.
    //
    // 修兩個 historical bugs 造成 AMD APU / Intel new GPU client 啟動時誤出
    // "No functioning hardware accelerated video decoder" popup (即使 stream
    // 實際用 HW decode 順暢):
    //
    //   (a) DecoderInfoThread::run() 的 stack-local `bool hasHardwareAcceleration;`
    //       沒初始化 (systemproperties.cpp:28). 若 getDecoderInfo cascade 任何
    //       path 沒 explicit set `isHardwareAccelerated` (如所有 HEVC HW probe
    //       fail 然後 fallthrough), local var 是 UB garbage, 可能 false.
    //
    //   (b) 原本 cascade design 中 AV1 HW probe success 只 set isHdrSupported,
    //       *不* set isHardwareAccelerated (line 431). 對 AMD 780M 這種 HEVC HW
    //       缺 ext 但 AV1/H.264 Vulkan video work 的 GPU, AV1 succeed 不算分,
    //       最後落到 line 481 H.264 VDS_AUTO. 若 H.264 cascade race 到 SW path,
    //       明確 set false → emit signal → popup 跳出.
    //
    // 觀察根據: AMD Radeon 780M (v1.4.158) client log 顯示 H.264 + AV1 Vulkan
    // video HW 都 work + stream 順暢, 但 popup 還是出來.
    //
    // Patch:
    //   1. 開頭 default isHardwareAccelerated = true (修 bug (a) 的 UB).
    //   2. AV1 Main10 HW probe success 順便 set true (修 bug (b)).
    // 兩道防線, 即使其中一道沒擋到 (e.g., AV1 在 AMD APU probe fail) 另一道
    // (default true) 仍能保住 final value 是 true unless 真的全 HW path 都
    // explicit set false.
    isHardwareAccelerated = true;
    // §REVIEW-1215 R057：不修——「軟體解碼仍回報硬體加速」未查證；拿掉上面的預設 true 會讓 AMD APU 這類
    // 實際走硬解的機器在啟動時又跳「沒有硬體解碼」警告（§K.dd.probe.1 的第二道防線），維持原行為。
    // 只補其餘輸出參數的預設值：全部探測失敗時呼叫端原本會讀到未初始化的值。
    isFullScreenOnly = false;
    isHdrSupported = false;
    maxResolution = QSize(0, 0);

    // Since AV1 support on the host side is in its infancy, let's not consider
    // _only_ a working AV1 decoder to be acceptable and still show the warning
    // dialog indicating lack of hardware decoding support.

    // Try an HEVC Main10 decoder first to see if we have HDR support
    if (chooseDecoder(StreamingPreferences::VDS_FORCE_HARDWARE,
                      window, VIDEO_FORMAT_H265_MAIN10, 1920, 1080, 60,
                      false, false, true, decoder)) {
        isHardwareAccelerated = decoder->isHardwareAccelerated();
        isFullScreenOnly = decoder->isAlwaysFullScreen();
        isHdrSupported = decoder->isHdrSupported();
        maxResolution = decoder->getDecoderMaxResolution();
        delete decoder;

        return;
    }

    // Try an AV1 Main10 decoder next to see if we have HDR support
    if (chooseDecoder(StreamingPreferences::VDS_FORCE_HARDWARE,
                      window, VIDEO_FORMAT_AV1_MAIN10, 1920, 1080, 60,
                      false, false, true, decoder)) {
        // If we've got a working AV1 Main 10-bit decoder, we'll enable the HDR checkbox
        // but we will still continue probing to get other attributes for HEVC or H.264
        // decoders. See the AV1 comment at the top of the function for more info.
        isHdrSupported = decoder->isHdrSupported();
        // VIPLE patch (§K.dd.probe.1) bug (b) fix: AV1 HW probe success 也算
        // HW acceleration. 對 AMD 780M / Intel new GPU 這種 HEVC HW 缺 ext
        // 但 AV1 HW work 的 case, AV1 succeed 是真實 HW decode 證據.
        if (decoder->isHardwareAccelerated()) {
            isHardwareAccelerated = true;
        }
        delete decoder;
    }
    else {
        // If we found no hardware decoders with HDR, check for a renderer
        // that supports HDR rendering with software decoded frames.
        if (chooseDecoder(StreamingPreferences::VDS_FORCE_SOFTWARE,
                          window, VIDEO_FORMAT_H265_MAIN10, 1920, 1080, 60,
                          false, false, true, decoder) ||
            chooseDecoder(StreamingPreferences::VDS_FORCE_SOFTWARE,
                          window, VIDEO_FORMAT_AV1_MAIN10, 1920, 1080, 60,
                          false, false, true, decoder)) {
            isHdrSupported = decoder->isHdrSupported();
            delete decoder;
        }
        else {
            // We weren't compiled with an HDR-capable renderer or we don't
            // have the required GPU driver support for any HDR renderers.
            isHdrSupported = false;
        }
    }

    // Try a regular hardware accelerated HEVC decoder now
    if (chooseDecoder(StreamingPreferences::VDS_FORCE_HARDWARE,
                      window, VIDEO_FORMAT_H265, 1920, 1080, 60,
                      false, false, true, decoder)) {
        isHardwareAccelerated = decoder->isHardwareAccelerated();
        isFullScreenOnly = decoder->isAlwaysFullScreen();
        maxResolution = decoder->getDecoderMaxResolution();
        delete decoder;

        return;
    }


#if 0 // See AV1 comment at the top of this function
    if (chooseDecoder(StreamingPreferences::VDS_FORCE_HARDWARE,
                      window, VIDEO_FORMAT_AV1_MAIN8, 1920, 1080, 60,
                      false, false, true, decoder)) {
        isHardwareAccelerated = decoder->isHardwareAccelerated();
        isFullScreenOnly = decoder->isAlwaysFullScreen();
        maxResolution = decoder->getDecoderMaxResolution();
        delete decoder;

        return;
    }
#endif

    // If we still didn't find a hardware decoder, try H.264 now.
    // This will fall back to software decoding, so it should always work.
    if (chooseDecoder(StreamingPreferences::VDS_AUTO,
                      window, VIDEO_FORMAT_H264, 1920, 1080, 60,
                      false, false, true, decoder)) {
        // VIPLE patch (§K.dd.probe.1) bug (c) fix: H.264 VDS_AUTO 可能 cascade
        // 走到 SW path (VDS_AUTO 容許 SW fallback). 原本直接覆寫:
        //   isHardwareAccelerated = decoder->isHardwareAccelerated();
        // 會把前面 AV1 / HEVC HW probe success set 的 true 覆寫成 false.
        // 改成 only-upgrade (HW set true, SW 不 demote), 保留前面 cascade 結果.
        if (decoder->isHardwareAccelerated()) {
            isHardwareAccelerated = true;
        }
        isFullScreenOnly = decoder->isAlwaysFullScreen();
        maxResolution = decoder->getDecoderMaxResolution();
        delete decoder;

        return;
    }

    SDL_LogError(SDL_LOG_CATEGORY_APPLICATION,
                 "Failed to find ANY working H.264 or HEVC decoder!");
}

// §DEC-PROBE-STORE：存在設定檔的這一個鍵（不屬於使用者設定，不經過 StreamingPreferences）
static const char* const kStoredProbesKey = "decoderprobes";

std::string Session::storedProbeKey(StreamingPreferences::VideoDecoderSelection vds,
                                    int videoFormat, int width, int height, int frameRate) const
{
#ifdef HAVE_FFMPEG
    if (!SfEnv::isSteamFrame() || FFmpegVideoDecoder::hardwareDecoderNomemSeen()) {
        return std::string();
    }
    // 開發用的環境變數會換掉解碼器或它的屬性：那種場次照舊每次探測，也不留下結果
    for (const char* name : {"H264_DECODER_HINT", "HEVC_DECODER_HINT", "AV1_DECODER_HINT", "DECODER_CAPS", "SEPARATE_TEST_DECODER",
                             "GL_IS_SLOW", "VULKAN_IS_SLOW", "PREFER_VULKAN", "VIPLE_USE_VK_DECODER", "VIPLE_VKFRUC_SW",
                             "VIPLE_VKFRUC_DUMP_DIR", "H264_V4L2M2M_AVOPTIONS", "HEVC_V4L2M2M_AVOPTIONS", "AV1_V4L2M2M_AVOPTIONS"}) {
        if (qEnvironmentVariableIsSet(name)) {
            return std::string();
        }
    }
    DecProbeStore::Inputs in;
    in.clientVersion = VERSION_STR;
    in.driverStamp = SfEnv::driverStamp().toStdString();
    const char* videoDriver = SDL_GetCurrentVideoDriver();
    in.videoDriver = videoDriver != nullptr ? videoDriver : "";
    in.videoFormat = videoFormat;
    in.vds = (int)vds;
    in.width = width;
    in.height = height;
    in.frameRate = frameRate;
    in.renderer = (int)m_Preferences->rendererSelection;
    in.videoFrontend = (int)m_Preferences->linuxVideoFrontend;
    in.interpolation = FlatMv::planned();
    return DecProbeStore::makeKey(in);
#else
    Q_UNUSED(vds); Q_UNUSED(videoFormat); Q_UNUSED(width); Q_UNUSED(height); Q_UNUSED(frameRate);
    return std::string();
#endif
}

void Session::dropStoredProbes(const char* why)
{
    QSettings settings;
    if (settings.contains(QLatin1String(kStoredProbesKey))) {
        settings.remove(QLatin1String(kStoredProbesKey));
        SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION, "[VIPLE-DEC-PROBE] saved probe results dropped (%s) - probing again next time", why);
    }
}

Session::DecoderAvailability
Session::getDecoderAvailability(SDL_Window* window,
                                StreamingPreferences::VideoDecoderSelection vds,
                                int videoFormat, int width, int height, int frameRate)
{
    // §STARTUP-PERF：同一次 initialize() 裡同樣的探測會問好幾次（VCC_AUTO、validateLaunch 的各項檢查、VR 的 AV1 閘門），
    // 記下結果，不要每問一次就建一個測試解碼器（VkFrucRenderer 的建立與拆除）。
    // §REVIEW-1204 U015#1：記在這個 Session 的 m_ProbeCache（initialize() 開頭清掉），鍵含寬、高、fps。原本是行程層級的
    // static、鍵只有格式與解碼器選擇，上一場的結果（包括暫時性的失敗）會套到下一場、平面解析度的結果會給 VR 用（見 session.h）
    for (const ProbeCacheEntry& e : m_ProbeCache) {
        if (e.videoFormat == videoFormat && e.vds == (int)vds &&
                e.width == width && e.height == height && e.frameRate == frameRate) {
            SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                        "[VIPLE-CACHE] decoder probe cache hit format=0x%x %dx%d@%dfps vds=%d -> %s",
                        videoFormat, width, height, frameRate, (int)vds,
                        e.result == DecoderAvailability::Hardware ? "HARDWARE" :
                        e.result == DecoderAvailability::Software ? "SOFTWARE" : "None");
            return e.result;
        }
    }

    // §DEC-PROBE-STORE：以前同樣條件探測成功過就沿用，連同解碼器屬性（populateDecoderProperties() 會用到）
    const std::string storeKey = storedProbeKey(vds, videoFormat, width, height, frameRate);
    if (!storeKey.empty()) {
        QSettings settings;
        const std::vector<DecProbeStore::Entry> stored =
                DecProbeStore::parse(settings.value(QLatin1String(kStoredProbesKey)).toString().toStdString());
        if (const DecProbeStore::Entry* e = DecProbeStore::find(stored, storeKey)) {
            SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                        "[VIPLE-DEC-PROBE] format=0x%x %dx%d@%d vds=%d: HARDWARE from a previous session, not probed",
                        videoFormat, width, height, frameRate, (int)vds);
            m_ProbedDecoderProps.push_back({videoFormat, (int)vds, width, height, frameRate, e->props.capabilities,
                                            e->props.colorSpace, e->props.colorRange, e->props.alwaysFullScreen});
            m_ProbeCache.push_back({videoFormat, (int)vds, width, height, frameRate, DecoderAvailability::Hardware});
            return DecoderAvailability::Hardware;
        }
    }

    IVideoDecoder* decoder;

    SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                "[VIPLE-DIAG] getDecoderAvailability: probing format=0x%x %dx%d@%dfps vds=%d",
                videoFormat, width, height, frameRate, vds);

    if (!chooseDecoder(vds, window, videoFormat, width, height, frameRate, false, false, true, decoder)) {
        SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION,
                    "[VIPLE-DIAG] getDecoderAvailability: chooseDecoder returned FALSE for format=0x%x -> None",
                    videoFormat);
        // §REVIEW-1204 U015#1：失敗也記（只到這一場結束）：這一場後面的檢查看到同一個答案，不會前面照「沒有」刪掉格式、
        // 後面又照「有」留下；也不會每問一次就再付一次建立失敗的時間。下一場是新的 Session，會重新探測
        m_ProbeCache.push_back({videoFormat, (int)vds, width, height, frameRate, DecoderAvailability::None});
        return DecoderAvailability::None;
    }

    bool hw = decoder->isHardwareAccelerated();

    SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                "[VIPLE-DIAG] getDecoderAvailability: format=0x%x -> %s",
                videoFormat, hw ? "HARDWARE" : "SOFTWARE");

    // §PERF-1113 A5：趁這個測試解碼器還在，把 populateDecoderProperties() 要讀的屬性記在這個 Session 上
    // （m_ProbeCache 只記可用性；屬性另外記，理由見 session.h 的 m_ProbedDecoderProps）
    {
        ProbedDecoderProps props;
        props.videoFormat = videoFormat;
        props.vds = (int)vds;
        props.width = width;
        props.height = height;
        props.frameRate = frameRate;
        props.capabilities = decoder->getDecoderCapabilities();
        props.colorSpace = decoder->getDecoderColorspace();
        props.colorRange = decoder->getDecoderColorRange();
        props.alwaysFullScreen = decoder->isAlwaysFullScreen();
        m_ProbedDecoderProps.push_back(props);

        // §DEC-PROBE-STORE：只存硬體解碼成功的
        if (hw && !storeKey.empty()) {
            QSettings settings;
            std::vector<DecProbeStore::Entry> stored =
                    DecProbeStore::parse(settings.value(QLatin1String(kStoredProbesKey)).toString().toStdString());
            DecProbeStore::put(&stored, storeKey, {props.capabilities, props.colorSpace, props.colorRange, props.alwaysFullScreen});
            settings.setValue(QLatin1String(kStoredProbesKey), QString::fromStdString(DecProbeStore::serialize(stored)));
            SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION, "[VIPLE-DEC-PROBE] format=0x%x %dx%d@%d vds=%d: HARDWARE, saved (%d entries)",
                        videoFormat, width, height, frameRate, (int)vds, (int)stored.size());
        }
    }

    delete decoder;

    auto result = hw ? DecoderAvailability::Hardware : DecoderAvailability::Software;
    m_ProbeCache.push_back({videoFormat, (int)vds, width, height, frameRate, result});  // §REVIEW-1204 U015#1
    return result;
}

bool Session::populateDecoderProperties(SDL_Window* window)
{
    const int videoFormat = m_SupportedVideoFormats.first();
    const int vds = (int)m_Preferences->videoDecoderSelection;

    // §PERF-1113 A5：這一次 initialize() 的探測若已經用一模一樣的參數建過測試解碼器（同樣是 testOnly、沒有 V-sync、
    // 沒有節拍），就沿用它的屬性。沒有的情況照舊建一次：這個格式沒經過探測、或驗證時改過解析度
    // （§REVIEW-1204 U015#1 起探測快取也只在這一場內有效，不再有「命中上一場的快取、這一場沒建過」的情況）
    ProbedDecoderProps props {};
    bool reused = false;
    for (const ProbedDecoderProps& p : m_ProbedDecoderProps) {
        if (p.videoFormat == videoFormat && p.vds == vds &&
                p.width == m_StreamConfig.width && p.height == m_StreamConfig.height &&
                p.frameRate == m_StreamConfig.fps) {
            props = p;
            reused = true;
            break;
        }
    }

    if (!reused) {
        IVideoDecoder* decoder;

        if (!chooseDecoder(m_Preferences->videoDecoderSelection,
                           window,
                           videoFormat,
                           m_StreamConfig.width,
                           m_StreamConfig.height,
                           m_StreamConfig.fps,
                           false, false, true, decoder)) {
            return false;
        }

        props.videoFormat = videoFormat;
        props.vds = vds;
        props.width = m_StreamConfig.width;
        props.height = m_StreamConfig.height;
        props.frameRate = m_StreamConfig.fps;
        props.capabilities = decoder->getDecoderCapabilities();
        props.colorSpace = decoder->getDecoderColorspace();
        props.colorRange = decoder->getDecoderColorRange();
        props.alwaysFullScreen = decoder->isAlwaysFullScreen();

        delete decoder;
    }

    // 沿用與實建印同一個格式，兩條路徑的數值可以直接比
    SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                "[VIPLE-STARTUP] decoder props src=%s fmt=0x%x %dx%d@%d vds=%d caps=0x%x colorspace=%d range=%d alwaysFullScreen=%d",
                reused ? "probe" : "built", props.videoFormat, props.width, props.height, props.frameRate, props.vds,
                props.capabilities, props.colorSpace, props.colorRange, props.alwaysFullScreen ? 1 : 0);

    m_VideoCallbacks.capabilities = props.capabilities;
    if (m_VideoCallbacks.capabilities & CAPABILITY_PULL_RENDERER) {
        // It is an error to pass a push callback when in pull mode
        m_VideoCallbacks.submitDecodeUnit = nullptr;
    }
    else {
        m_VideoCallbacks.submitDecodeUnit = drSubmitDecodeUnit;
    }

    if (Utils::getEnvironmentVariableOverride("COLOR_SPACE_OVERRIDE", &m_StreamConfig.colorSpace)) {
        SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION,
                    "Using colorspace override: %d",
                    m_StreamConfig.colorSpace);
    }
    else {
        m_StreamConfig.colorSpace = props.colorSpace;
    }

    if (Utils::getEnvironmentVariableOverride("COLOR_RANGE_OVERRIDE", &m_StreamConfig.colorRange)) {
        SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION,
                    "Using color range override: %d",
                    m_StreamConfig.colorRange);
    }
    else {
        m_StreamConfig.colorRange = props.colorRange;
    }

    if (props.alwaysFullScreen) {
        m_IsFullScreen = true;
    }

    return true;
}

Session::Session(NvComputer* computer, NvApp& app, StreamingPreferences *preferences,
                 bool takeover)
    : m_Preferences(preferences ? preferences : StreamingPreferences::get()),
      m_IsFullScreen(m_Preferences->windowMode != StreamingPreferences::WM_WINDOWED || !WMUtils::isRunningDesktopEnvironment()),
      m_Computer(computer),
      m_App(app),
      m_Window(nullptr),
      m_VideoDecoder(nullptr),
      m_DecoderLock(SDL_CreateMutex()),
      m_AudioMuted(false),
      m_QtWindow(nullptr),
      m_UnexpectedTermination(true), // Failure prior to streaming is unexpected
      m_InputHandler(nullptr),
      m_MouseEmulationRefCount(0),
      m_FlushingWindowEventsRef(0),
      m_ShouldExit(false),
      m_AsyncConnectionSuccess(false),
      m_PortTestResults(0),
      m_OpusDecoder(nullptr),
      m_AudioRenderer(nullptr),
      m_AudioSampleCount(0),
      m_DropAudioEndTime(0),
      m_Takeover(takeover)
{
}

Session::~Session()
{
    // NB: This may not get destroyed for a long time! Don't put any non-trivial cleanup here.
    // Use Session::exec() or DeferredSessionCleanupTask instead.

    // §VR M3a X1：正常情況 exec() 已拆掉；這裡只防 exec() 沒跑到的路徑讓 XR session 殘留
    destroyXrContext();
    releaseXrOwner();

    // VipleStream: safety net for the relay UDP tunnel — normally torn
    // down in the deferred cleanup task after LiStopConnection, but
    // cover the early-failure path here too.
    if (m_UdpTunnel) {
        m_UdpTunnel->stop();
        m_UdpTunnel->wait(2000);
        delete m_UdpTunnel;
        m_UdpTunnel = nullptr;
    }

    SDL_DestroyMutex(m_DecoderLock);
}

// §REVIEW-1119：面積比較會把 1×16384 這類細長模式當成比 1080p 小，整組覆寫串流尺寸。
// 單邊低於一般桌面，或長寬比超過 8（比三個 16:9 並排還寬）的不拿來當上限。
// 偶數沒有強制：自訂解析度可以是奇數，這裡不改那種模式的行為。
static bool usableHostDisplayMode(int width, int height)
{
    if (width < 320 || height < 240 || width > 16384 || height > 16384) {
        return false;
    }
    if (width > height * 8 || height > width * 8) {
        return false;
    }
    return true;
}

// §REVIEW-1119：LiHolePunch 會對字串呼叫 getaddrinfo。網域名稱會發 DNS，
// 迴環、私網、鏈路本地、CGNAT、多播會對本機或內網送 UDP。打洞只留公網單播 IPv4。
static bool publicUnicastStunIpv4(const QString& text)
{
    if (text.size() > 64) {
        return false;
    }
    QHostAddress ha;
    if (!ha.setAddress(text) || !ha.scopeId().isEmpty()) {
        return false;
    }
    if (ha.protocol() == QAbstractSocket::IPv6Protocol) {
        bool isV4 = false;
        const quint32 v4 = ha.toIPv4Address(&isV4);
        if (!isV4) {
            return false;
        }
        ha = QHostAddress(v4);
    }
    if (ha.protocol() != QAbstractSocket::IPv4Protocol || ha.isLoopback() || ha.isLinkLocal() ||
            ha.isMulticast() || ha.isPrivateUse() ||
            ha == QHostAddress::Any || ha == QHostAddress::AnyIPv4 || ha == QHostAddress::Broadcast ||
            ha.isInSubnet(QHostAddress(QStringLiteral("0.0.0.0")), 8) ||
            ha.isInSubnet(QHostAddress(QStringLiteral("100.64.0.0")), 10)) {
        return false;
    }
    return true;
}

// §REVIEW-1119：alt peer 會交給 common-c 探測。迴環與多播會打到本機。
// 私網位址要留（區網第二張網卡）。不改寫成 toString()，送出去的字串維持原來的寫法。
static bool usableQuicAltPeer(const QString& ip)
{
    if (ip.size() > 64) {
        return false;
    }
    QHostAddress ha;
    if (!ha.setAddress(ip)) {
        // 不是位址字面值＝主機名稱（使用者手動加入的 DDNS 名稱會走到這裡）。照原本的行為放行，
        // 只擋掉不可能是主機名稱的字元。
        for (const QChar ch : ip) {
            if (!(ch.isLetterOrNumber() && ch.unicode() < 0x80) && ch != QLatin1Char('.') && ch != QLatin1Char('-')) {
                return false;
            }
        }
        return true;
    }
    if (!ha.scopeId().isEmpty()) {
        return false;
    }
    if (ha.protocol() == QAbstractSocket::IPv6Protocol) {
        bool isV4 = false;
        const quint32 v4 = ha.toIPv4Address(&isV4);
        if (isV4) {
            ha = QHostAddress(v4);
        }
    }
    if (ha.isLoopback() || ha.isLinkLocal() || ha.isMulticast() ||
            ha == QHostAddress::Any || ha == QHostAddress::AnyIPv4 ||
            ha == QHostAddress::AnyIPv6 || ha == QHostAddress::Broadcast ||
            (ha.protocol() == QAbstractSocket::IPv4Protocol &&
             ha.isInSubnet(QHostAddress(QStringLiteral("0.0.0.0")), 8))) {
        return false;
    }
    return ha.protocol() == QAbstractSocket::IPv4Protocol ||
           ha.protocol() == QAbstractSocket::IPv6Protocol;
}

bool Session::initialize(QQuickWindow* qtWindow)
{
    m_QtWindow = qtWindow;

    // [VIPLE-STARTUP]：initialize 的起點與終點（XR bring-up、解碼器探測、音訊測試都在這中間）；出函式時印，失敗的路徑也印
    struct StartupTimer {
        long long t0Ms;
        bool ok;
        ~StartupTimer()
        {
            const long long nowMs = startupNowMs();
            SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION, "[VIPLE-STARTUP] t=%lld initialize done ok=%d took=%lld ms",
                        nowMs, ok ? 1 : 0, nowMs - t0Ms);
            if (ok) {
                StartupSummary::current().mark(StartupSummary::InitDone, nowMs);  // §STARTUP-SUM
            }
        }
    } startupTimer{startupNowMs(), false};
    SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION, "[VIPLE-STARTUP] t=%lld initialize begin", startupTimer.t0Ms);
    // §STARTUP-SUM：新的一場從這裡起算（上一場的時間點與 IDR 計數清掉）
    StartupSummary::current().reset();
    StartupSummary::current().mark(StartupSummary::InitBegin, startupTimer.t0Ms);

    // §PERF-1113 A5：探測到的解碼器屬性只在這一次 initialize() 裡有效
    m_ProbedDecoderProps.clear();
    // §REVIEW-1204 U015#1：探測結果也一樣（原本是行程層級的快取，會把上一場的結果套到這一場）
    m_ProbeCache.clear();
    // §VR-DUAL-OFFER：同上，只給這一場（下面鎖定格式時才會設）
    m_VrDualHevcFormat = 0;
    m_VrDualHevcPropsValid = false;
    m_VrForcedAv1HevcFormat = 0;
    VrDecStallStats::beginSession();  // §VR-DEC-STALL：整場的卡住次數，解碼器中途重建不歸零
    VrDecHangStats::beginSession();   // §VR-DEC-HANG：同上，短卡與重建的次數

#ifdef Q_OS_DARWIN
    if (qEnvironmentVariableIntValue("I_WANT_BUGGY_FULLSCREEN") == 0) {
        // If we have a notch and the user specified one of the two native display modes
        // (notched or notchless), override the fullscreen mode to ensure it works as expected.
        // - SDL_HINT_VIDEO_MAC_FULLSCREEN_SPACES=0 will place the video underneath the notch
        // - SDL_HINT_VIDEO_MAC_FULLSCREEN_SPACES=1 will place the video below the notch
        bool shouldUseFullScreenSpaces = m_Preferences->windowMode != StreamingPreferences::WM_FULLSCREEN;
        SDL_DisplayMode desktopMode;
        SDL_Rect safeArea;
        for (int displayIndex = 0; StreamUtils::getNativeDesktopMode(displayIndex, &desktopMode, &safeArea); displayIndex++) {
            // Check if this display has a notch (safeArea != desktopMode)
            if (desktopMode.h != safeArea.h || desktopMode.w != safeArea.w) {
                // Check if we're trying to stream at the full native resolution (including notch)
                if (m_Preferences->width == desktopMode.w && m_Preferences->height == desktopMode.h) {
                    SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                                "Overriding default fullscreen mode for native fullscreen resolution");
                    shouldUseFullScreenSpaces = false;
                    break;
                }
                else if (m_Preferences->width == safeArea.w && m_Preferences->height == safeArea.h) {
                    SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                                "Overriding default fullscreen mode for native safe area resolution");
                    shouldUseFullScreenSpaces = true;
                    break;
                }
            }
        }

        // Using modesetting on modern versions of macOS is extremely unreliable
        // and leads to hangs, deadlocks, and other nasty stuff. The only time
        // people seem to use it is to get the full screen on notched Macs,
        // which setting SDL_HINT_VIDEO_MAC_FULLSCREEN_SPACES=1 also accomplishes
        // with much less headache.
        //
        // https://github.com/moonlight-stream/moonlight-qt/issues/973
        // https://github.com/moonlight-stream/moonlight-qt/issues/999
        // https://github.com/moonlight-stream/moonlight-qt/issues/1211
        // https://github.com/moonlight-stream/moonlight-qt/issues/1218
        SDL_SetHint(SDL_HINT_VIDEO_MAC_FULLSCREEN_SPACES, shouldUseFullScreenSpaces ? "1" : "0");
    }
#endif

#if defined(Q_OS_LINUX) && !defined(Q_OS_ANDROID) && defined(HAVE_OPENXR)
    // §VR M3a X5（設計 §2.4 ②）：XR 模式且沒有 Wayland／X11 顯示（例如 Frame 上從 SSH 啟動，
    // 或 Steam 以 OpenXR app 直接啟動）時改用 SDL offscreen driver，影像全在 XR 裡。
    if ((m_Preferences->displayTarget == StreamingPreferences::DT_XR_DESKTOP ||
         (m_Preferences->displayTarget == StreamingPreferences::DT_PCVR && !m_Preferences->vrEmulate)) &&
        qEnvironmentVariableIsEmpty("WAYLAND_DISPLAY") && qEnvironmentVariableIsEmpty("DISPLAY")) {
        qputenv("SDL_VIDEODRIVER", "offscreen");
        qputenv("SDL_VIDEO_DRIVER", "offscreen");
        SDL_SetHintWithPriority("SDL_VIDEODRIVER", "offscreen", SDL_HINT_OVERRIDE);
        // §VR-HEADLESS：gamescope 裡的 PCVR 是 main() 刻意清掉 DISPLAY／WAYLAND_DISPLAY（不開平面視窗）
        SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION, "[VIPLE-XR] no Wayland/X11 display - using the SDL offscreen video driver%s",
                    !qEnvironmentVariableIsEmpty("GAMESCOPE_WAYLAND_DISPLAY") ? " (PCVR under gamescope: headless, no flat window)" : "");
    }
#endif

    if (SDL_InitSubSystem(SDL_INIT_VIDEO) != 0) {
        SDL_LogError(SDL_LOG_CATEGORY_APPLICATION,
                     "SDL_InitSubSystem(SDL_INIT_VIDEO) failed: %s",
                     SDL_GetError());
        // §REVIEW-1104：SDL_InitSubSystem 失敗時補發 displayLaunchError，讓 GUI 與 CLI 都能拿到啟動錯誤原因
        emit displayLaunchError(tr("Failed to initialize video subsystem: %1").arg(QString::fromUtf8(SDL_GetError())));
        return false;
    }

    LiInitializeStreamConfiguration(&m_StreamConfig);
    m_StreamConfig.width = m_Preferences->width;
    m_StreamConfig.height = m_Preferences->height;
    // §RES-BITRATE：畫面 fps 與碼率的來源在任何改寫之前定下來；之後只改 m_StreamConfig 與這幾個成員，不寫 m_Preferences
    m_OriginalFps = m_Preferences->fps;
    m_BitrateYuv444 = m_Preferences->enableYUV444;
    m_BitrateFruc = false;  // §RES-BITRATE（C08）：下面補幀分支定案時才設
    // §FRUC-SESSION：上一場的補幀狀態不能帶進來（下面探測解碼器時就會看）
    m_InterpolationDropped = false;
    m_InterpolationNotice = static_cast<int>(FrucSession::Reason::NoReason);
    FlatMv::setPlanned(false);
    FlatMv::setDropReason(FrucSession::Reason::NoReason);
    FlatMv::setExpected(false, -1);
    // §FLAT-SYNTH：行程層級；其他場次一定要設回 false（上一場可能也是頭盔場次）
    const bool headsetSession = isHeadsetDesktopSession(m_Preferences);
    FlatMv::setHeadset(headsetSession);
    m_RelayOverWebSocket = false;
    m_BitrateVrKbps = 0;
    decideBitrateFollowsDefault();

    // §VR：PCVR 串流的是 SBS 打包畫面（2W×H），不受 host 顯示器解析度限制
    decideVrRequest();
    if (!m_VrNoFlatError.isEmpty()) {
        // §VR-LAUNCHER：無頭 PCVR 不能退回平面（看不到）——以啟動錯誤結束（CLI 印 "Stream error:"、rc 1）
        SDL_LogError(SDL_LOG_CATEGORY_APPLICATION,
                     "[VIPLE-VR-SESSION] PCVR has no flat window to fall back to: %s", qUtf8Printable(m_VrNoFlatError));
        emit displayLaunchError(m_VrNoFlatError);
        // §REVIEW-1119：decideVrRequest 可能已經佔住 XR。失敗直接 return 要等 QML 回收才還，下一場會拿不到。
        destroyXrContext();
        m_XrPcvr = false;
        releaseXrOwner();
        SDL_QuitSubSystem(SDL_INIT_VIDEO);
        return false;
    }
    if (m_VrRequested) {
        m_StreamConfig.width = 2 * m_VrLaunch.eyeWidth;
        m_StreamConfig.height = m_VrLaunch.eyeHeight;
    }

    // §H.4-AUTO：「自動（本機螢幕最佳）」在這裡換成實際值（PCVR 不經過）
    resolveAutoDisplayMode();

    // VipleStream §H.4 — host-display-aware resolution clamp.
    //
    // The settings page is global (no per-host context), so the user can pick
    // 1920×1200 even when the only paired host's primary display is 1920×1080.
    // Without this guard the host silently captures+encodes at 1080 and the user
    // is left wondering why their "1200p" stream is letterboxed.
    //
    // Sunshine builds advertise host-display modes in /serverinfo (see VipleStream
    // §H.4 patch in nvhttp.cpp); GFE / NVIDIA servers advertise encoder-capable
    // modes instead, so the clamp is gated on the non-NV path.
    // §REVIEW-1119：isEmpty() 與 isNvidiaServerSoftware 原本在鎖外讀。輪詢執行緒在寫鎖裡整份換掉
    // displayModes，鎖外讀 QVector 內部指標會用到已釋放的緩衝。先複製再判斷。
    // gpuModel／gfeVersion 也是 QString，這個函式後面還會讀；鎖外讀一樣會用到已釋放的緩衝，同一把鎖裡一起複製。
    bool hostIsNvidia = false;
    bool hostSwitchable = false;
    QVector<NvDisplayMode> hostModes;
    QString hostPlatform;
    QString hostGpuModel;
    QString hostGfeVersion;
    int hostCodecModes = 0;
    FrucSession::LaunchFacts frucFacts;  // §FRUC-SESSION：主機能不能配合補幀
    {
        QReadLocker computerLock(&m_Computer->lock);
        frucFacts.vipleHost = m_Computer->isVipleStreamPeer;
        frucFacts.hostChangesRate = HostOutdated::canChangeRateMidStream(m_Computer->vipleStreamVersion);
        frucFacts.hostOffersVectors = (m_Computer->vipleStreamVr & VIPLE_VR_SERVER_CAP_FLAT_FRUC_SRV) != 0;
        hostIsNvidia = m_Computer->isNvidiaServerSoftware;
        hostCodecModes = m_Computer->serverCodecModeSupport;
        hostGpuModel = m_Computer->gpuModel;
        hostGfeVersion = m_Computer->gfeVersion;
        if (!m_VrRequested) {
            hostSwitchable = m_Computer->displayModeSwitchable;
            hostModes = m_Computer->displayModes;
            hostPlatform = m_Computer->vipleStreamPlatform;
        }
    }
    if (!m_VrRequested && !hostIsNvidia && !hostModes.isEmpty()) {
        int hostMaxW = 0;
        int hostMaxH = 0;
        for (const NvDisplayMode &mode : std::as_const(hostModes)) {
            // §REVIEW-1119：<=0 與 >16384 在 nvcomputer 已拿掉。這裡再擋細長與過小的模式。
            if (!usableHostDisplayMode(mode.width, mode.height)) {
                continue;
            }
            if ((long long)mode.width * mode.height > (long long)hostMaxW * hostMaxH) {
                hostMaxW = mode.width;
                hostMaxH = mode.height;
            }
        }
        SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                    "[VIPLE-RES] Stream config requested: %dx%d; host advertises max: %dx%d (%s)",
                    m_StreamConfig.width, m_StreamConfig.height, hostMaxW, hostMaxH,
                    hostSwitchable ? "switchable max" : "current mode");
        if (hostMaxW > 0 && hostMaxH > 0 &&
            m_StreamConfig.width > 0 && m_StreamConfig.height > 0 &&
            (long long)m_StreamConfig.width * m_StreamConfig.height >
                (long long)hostMaxW * hostMaxH) {
            SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION,
                        "[VIPLE-RES] Requested %dx%d exceeds host display max %dx%d — "
                        "clamping stream to host maximum to avoid silent letterbox",
                        m_StreamConfig.width, m_StreamConfig.height, hostMaxW, hostMaxH);
            // §RES-CLAMP-NOTE：以前只寫進 log，選了 4K 卻一直看到 1280x800 的人不知道為什麼、也不知道哪裡可以改。
            // 自動解析度本來就是配合兩端挑的，不必說；主機已經會切換顯示模式時，這就是它的上限，也沒有設定可以改
            if (!m_Preferences->effectiveAutoResolution() && !hostSwitchable) {
                emitLaunchWarning(hostPlatform == QLatin1String("windows")
                    ? tr("The host's screen is %1x%2, so the stream uses that instead of %3x%4. To let the host switch its resolution, open Audio/Video in the host's web settings and set Device configuration to \"Activate the display automatically\".")
                          .arg(hostMaxW).arg(hostMaxH).arg(m_StreamConfig.width).arg(m_StreamConfig.height)
                    : tr("The host's screen is %1x%2, so the stream uses that instead of %3x%4.")
                          .arg(hostMaxW).arg(hostMaxH).arg(m_StreamConfig.width).arg(m_StreamConfig.height));
            }
            m_StreamConfig.width = hostMaxW;
            m_StreamConfig.height = hostMaxH;
        }
    } else {
        SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                    "[VIPLE-RES] Stream config requested: %dx%d (host-display clamp skipped: %s)",
                    m_StreamConfig.width, m_StreamConfig.height,
                    m_VrRequested ? "VR packed frame" :
                    (hostIsNvidia ? "NV server"
                                  : "host did not advertise DisplayMode"));
    }

    int x, y, width, height;
    getWindowDimensions(x, y, width, height);

    // Create a hidden window to use for decoder initialization tests
    SDL_Window* testWindow = SDL_CreateWindow("", x, y, width, height,
                                              SDL_WINDOW_HIDDEN | StreamUtils::getPlatformWindowFlags());
    if (!testWindow) {
        SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION,
                    "Failed to create test window with platform flags: %s",
                    SDL_GetError());

        testWindow = SDL_CreateWindow("", x, y, width, height, SDL_WINDOW_HIDDEN);
        if (!testWindow) {
            SDL_LogError(SDL_LOG_CATEGORY_APPLICATION,
                         "Failed to create window for hardware decode test: %s",
                         SDL_GetError());
            // §REVIEW-1104：測試視窗兩次建立都失敗時補發 displayLaunchError
            emit displayLaunchError(tr("Failed to create window for hardware decode test: %1").arg(QString::fromUtf8(SDL_GetError())));
            // §REVIEW-1119：同上，PCVR 的 XR 已經建好就不能留到 QML 回收。
            destroyXrContext();
            m_XrPcvr = false;
            releaseXrOwner();
            SDL_QuitSubSystem(SDL_INIT_VIDEO);
            return false;
        }
    }

    // §REVIEW-1119：這兩個字串來自 /serverinfo。換行與其他控制字元會把 log 拆成假的一行。
    auto scrubServerLog = [](QString s) {
        for (int i = 0; i < s.size(); ++i) {
            if (s.at(i).unicode() < 0x20 || s.at(i).unicode() == 0x7F) {
                s[i] = QChar(' ');
            }
        }
        return s;
    };
    qInfo() << "Server GPU:" << scrubServerLog(hostGpuModel);
    qInfo() << "Server GFE version:" << scrubServerLog(hostGfeVersion);
    // §DEC-CAPS（12-06）：host 宣告的編碼能力。自動選碼時 AV1 有沒有被試、HEVC 為何被跳過，一行就看得出來
    // （外部 log 只看得到「沒探測 AV1」，推不出是 host 沒有 AV1 編碼器還是設定關掉）。GPU 名稱上一行已印，這裡只是並列。
    SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                "[VIPLE-DEC-CAPS] host serverCodecModeSupport=0x%x (h264=%d hevc=%d hevcMain10=%d av1=%d av1Main10=%d yuv444=%d) gpu=\"%s\"",
                (unsigned)hostCodecModes,
                (hostCodecModes & SCM_H264) ? 1 : 0,
                (hostCodecModes & SCM_HEVC) ? 1 : 0,
                (hostCodecModes & SCM_HEVC_MAIN10) ? 1 : 0,
                (hostCodecModes & SCM_AV1_MAIN8) ? 1 : 0,
                (hostCodecModes & SCM_AV1_MAIN10) ? 1 : 0,
                (hostCodecModes & SCM_MASK_YUV444) ? 1 : 0,
                scrubServerLog(hostGpuModel).toUtf8().constData());
    {
        // §VIPLE-SRV-VER（12-03）：上面那行的四段版號（7.1.431.-1 這類）會被 log 匿名化當成 IPv4 遮成 <ip>，
        // 匿名 log 看不出 server 版本。另印一行：VipleStream 版號（三段，不會被遮）與點換成底線的 GFE 版號。
        //
        // §HOST-PLATFORM（12-12）：音訊整場無聲要先分清 host 是 Windows 還是 Linux（Linux 的擷取／sink 行為不同）。
        // 2.1.141 起 /serverinfo 有 VipleStreamPlatform。更舊的 server 只能用 DisplayModeSwitchable 推（只有 Windows 有）；
        // 沒有它就分不出來（顯示設定關著的 Windows 也沒有），寫 unknown。整行不含主機名稱、IP、uniqueid。
        QString vipleVer, platform;
        unsigned vrCaps = 0;
        bool switchable = false;
        bool viplePeer = false;
        {
            QReadLocker computerLock(&m_Computer->lock);
            vipleVer = m_Computer->vipleStreamVersion;
            platform = m_Computer->vipleStreamPlatform;
            vrCaps = (unsigned) m_Computer->vipleStreamVr;
            switchable = m_Computer->displayModeSwitchable;
            viplePeer = m_Computer->isVipleStreamPeer;
        }
        const char *hostPlatform = platform == QLatin1String("windows") ? "windows" :
                                   platform == QLatin1String("linux")   ? "linux" :
                                   platform == QLatin1String("macos")   ? "macos" :
                                   switchable                           ? "windows" : "unknown";
        QString gfeSafe = scrubServerLog(hostGfeVersion);
        gfeSafe.replace(QLatin1Char('.'), QLatin1Char('_'));
        SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                    "[VIPLE-SRV-VER] viplestream=%s gfe=%s platform=%s (pcvr=%d switchable=%d viple=%d)",
                    vipleVer.isEmpty() ? "none" : qPrintable(scrubServerLog(vipleVer)), qPrintable(gfeSafe),
                    hostPlatform,
                    (vrCaps & VIPLE_VR_SERVER_CAP_PCVR) ? 1 : 0,
                    switchable ? 1 : 0,
                    viplePeer ? 1 : 0);
    }

    LiInitializeVideoCallbacks(&m_VideoCallbacks);
    m_VideoCallbacks.setup = drSetup;

    // §K.15: checkpoint-save preferences before streaming starts.
    // If the app crashes during streaming, QSettings' lazy flush may
    // lose the user's last Settings-page changes (fps, FRUC toggle,
    // etc.).  Saving here guarantees the registry reflects the values
    // we are about to use for this session.
    // §VR-NETBENCH：網路測試的子行程用命令列帶的解析度，不能寫回使用者的設定
    if (!NetBench::config().active()) {
        m_Preferences->save();
    }

    // §RES-BITRATE：m_OriginalFps＝這一場的畫面 fps（自動模式由 resolveAutoDisplayMode 解析；否則＝偏好值）
    m_StreamConfig.fps = m_OriginalFps;

    // §FRUC-SESSION：補幀由主機算動態、這台裝置補畫面，主機只送畫面幀率的 1/2（或 1/3）。補不了的場次一律改要完整幀率，
    // 不留在半幀又沒有補。看得出來的在這裡就決定，/launch 的 mode 才會是完整的幀率；主機拒絕、PyroWave、渲染器不會補的在後面。
    // §REVIEW-1119：prefs 指標是行程位址，寫進會被分享的 log 就洩漏 ASLR。
    SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                "[VIPLE-PREFS] session FRUC gate: enableFrameInterpolation=%d",
                (int)m_Preferences->enableFrameInterpolation);
    if (m_VrRequested) {
        // §VR：fps 一個 session 固定為 HMD 顯示 Hz；VR 不做 FRUC（renderer 端也以
        // LiGetVrFlags() 關掉），偏好設定本身不動（會被 save() 寫回）
        m_StreamConfig.fps = m_VrLaunch.refreshHz;
        m_OriginalFps = m_VrLaunch.refreshHz;
        m_BitrateFruc = false;  // §RES-BITRATE（C08）：VR 不補幀（PCVR 碼率也不走 refreshSessionBitrate）
        SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                    "[VIPLE-VR-SESSION] VR request: stream %dx%d@%d (FRUC %s)",
                    m_StreamConfig.width, m_StreamConfig.height, m_StreamConfig.fps,
                    m_Preferences->enableFrameInterpolation ? "ignored" : "off");
    }
    else if (!m_Preferences->enableFrameInterpolation) {
        SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                    "[VIPLE-FRUC] FRUC disabled — requesting %d FPS from server (pass-through).",
                    m_StreamConfig.fps);
    }
    else {
#if !defined(Q_OS_WIN) && (!defined(HAVE_LIBPLACEBO_VULKAN) || defined(Q_OS_ANDROID))
        frucFacts.platformCan = false;  // Android（Quest）有 libplacebo，但沒有編會補幀的 vkfruc.cpp
#endif
        frucFacts.headsetDesktop = m_Preferences->displayTarget == StreamingPreferences::DT_XR_DESKTOP;
        frucFacts.headsetCan = headsetSession;  // §FLAT-SYNTH：頭盔虛擬螢幕這條路會補
        // §FRUC-444-FULLFPS（2026-11-12）：4:4:4 的畫面由 libplacebo 顯示，那條路沒有補幀。
        // §REVIEW-1215 R057：不修——這裡只看 host 有沒有任何一種 4:4:4，是刻意取捨（談不到 4:4:4 也維持全幀）；
        // 改成依實際談到的 codec 判斷要動 /launch 前的 fps 與碼率決定，沒有實測。
        frucFacts.yuv444 = m_Preferences->enableYUV444 &&
            (hostCodecModes &
             (SCM_H264_HIGH8_444 | SCM_HEVC_REXT8_444 | SCM_HEVC_REXT10_444 | SCM_AV1_HIGH8_444 | SCM_AV1_HIGH10_444)) != 0;
        const FrucSession::Reason blocker = FrucSession::launchBlocker(frucFacts);
        if (blocker != FrucSession::Reason::NoReason) {
            dropInterpolation(blocker);
        }
        else {
            // 抓 primary display refresh (best-effort, multi-monitor 可能不準).
            SDL_DisplayMode dispMode;
            int displayHz = 0;
            if (SDL_GetCurrentDisplayMode(0, &dispMode) == 0 && dispMode.refresh_rate > 0) {
                displayHz = dispMode.refresh_rate;
            }
            // §FRUC-FPS-FLOOR（2026-12-13）：3 倍與 2 倍的下限都在 frucfpspolicy.h。2 倍會讓 host 低於 30 fps、
            // 螢幕又跟得上時，改請 host 送完整畫面 fps（補幀照樣每張真實畫面配一張內插，顯示加倍），
            // 不再要 15 fps（12-12 匿名 log 推論：設定 30 fps 加補幀時向 host 要的是 15 fps；未經原始 log 證實）
            // §FLAT-SYNTH：頭盔場次一律兩倍（不讀使用者存的三倍）；真正的面板更新率要等 XrContext bring-up 後
            // 由 applyXrDesktopAutoFps 量，這裡只是暫定的規劃
            const bool tripleWanted = headsetSession ? false : m_Preferences->vkfrucEnableTriple;
            const FrucSrvTriple::SessionFpsPlan frucPlan =
                FrucSrvTriple::planSessionFps(m_OriginalFps, displayHz, tripleWanted);
            FlatMv::setPlanned(true);
            m_StreamConfig.fps = frucPlan.serverFps;
            // §RES-BITRATE（C08）：host 送完整幀率時預設碼率不砍半
            m_BitrateFruc = frucPlan.reason != FrucFpsPolicy::Reason::DualFloorFullRate;
            SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                        "[VIPLE-FRUC] mode=ACTIVE — server fps = %d "
                        "(UI %d fps target ÷ %dx FRUC, display=%dHz, reason: %s)",
                        m_StreamConfig.fps, m_OriginalFps, frucPlan.ratio,
                        displayHz, FrucFpsPolicy::reasonText(frucPlan.reason));
            if (headsetSession) {
                // §FLAT-SYNTH：面板更新率還沒量到，暫定值不送 capture rate hint
                m_StreamConfig.clientRefreshRateX100 = 0;
            }
            else {
                // §REVIEW-1224 P6-1：螢幕實際是 179.8 Hz、主機照整數 90 fps 送時，補幀後每秒多出 0.2 張沒有更新可用，
                // 送出佇列慢慢填滿（多等好幾格更新），再由 Pacer 丟掉真實畫面。把實際能亮的速度告訴主機。
                // 串流視窗還沒建立，用這時的螢幕；之後換到別的螢幕或模式，最多差 1%，等於主機少送一點點。
                const double exactHz = StreamUtils::getExactDisplayRefreshRate(
                    testWindow, m_QtWindow != nullptr ? m_QtWindow->screen() : nullptr);
                const int presentsPerFrame = frucPlan.tripleActive ? 3 : 2;  // 請主機送全幀時（ratio=1）仍是補成兩倍
                m_StreamConfig.clientRefreshRateX100 =
                    FrucPresentPace::captureFpsX100(exactHz, presentsPerFrame, m_StreamConfig.fps);
                SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                            "[VIPLE-FRUC] display %.3f Hz, %d presents per host frame -> capture rate hint %d.%02d fps%s",
                            exactHz, presentsPerFrame,
                            m_StreamConfig.clientRefreshRateX100 / 100, m_StreamConfig.clientRefreshRateX100 % 100,
                            m_StreamConfig.clientRefreshRateX100 > 0 ? "" :
                            (exactHz > 0.0 ? " (not needed)" : " (exact refresh rate unknown)"));
            }
        }
    }
    // §REVIEW-1104：算出的 server fps <= 0 時（含主動補幀整除變 0 或被動／直通偏好本身 <= 0）拒絕開串流
    if (m_StreamConfig.fps <= 0) {
        SDL_LogError(SDL_LOG_CATEGORY_APPLICATION,
                     "Invalid stream FPS: %d (preference FPS: %d)",
                     m_StreamConfig.fps, m_OriginalFps);
        emit displayLaunchError(tr("Invalid stream frame rate (%1 FPS).").arg(m_StreamConfig.fps));
        // §REVIEW-1119：同上，失敗就還 XR，不要等 QML 回收 Session。
        destroyXrContext();
        m_XrPcvr = false;
        releaseXrOwner();
        SDL_DestroyWindow(testWindow);
        SDL_QuitSubSystem(SDL_INIT_VIDEO);
        return false;
    }
    // §J.3.e.2.i.8 Phase 1.5c — note: ONLY mode + FRUC pref ON → FRUC pref
    // gives us 30fps stream (FRUC 2x halving above), which happens to match
    // ONLY mode's max stable submission rate on NV 596.84 + RTX 3060.  60fps
    // ONLY mode reproduces graphics-queue DEVICE_LOST on first render submit
    // (v1.3.282 testing).  Phase 1.5c-final needs Pacer-level submit rate
    // throttling to match swapchain/display rate; deferred.

    m_StreamConfig.bitrate = m_Preferences->bitrateKbps;
    // §ABR-AUTO：送給 server 的是「串流中依網路調整」，不是滑桿跟預設值的那個旗標
    m_StreamConfig.autoAdjustBitrate = m_Preferences->adaptiveBitrate ? 1 : 0;
    if (m_VrRequested) {
        // M4a 收尾（Frame 實測）：平面串流的位元率（預設 20 Mbps 上下）對 3456x1728@72～120 太低（清晰度差）。
        // VR 用自己的預設：以 3456x1728@90＝150 Mbps 按像素率線性縮放，上限 200 Mbps；只有 CLI 明確帶
        // --bitrate 才照指定值。ABR 照常可往下調。
        //
        // §VR-BITRATE（2026-10-02）：原本還要求「平面位元率偏好＝該解析度的預設值」才套 VR 預設，把平面設定
        // 當成使用者對 VR 的意思。Frame 實測那個偏好是 23000（平面 1080p120 的預設是 28000；CLI 參數會被
        // 存回設定，值對不上就被當成「使用者改過」），結果 VR 又用 23 Mbps。平面設定與 VR 無關，不再參考。
        const int flatDefault = StreamingPreferences::getDefaultBitrate(m_Preferences->width, m_Preferences->height,
                                                                        m_Preferences->fps, m_Preferences->enableYUV444,
                                                                        m_Preferences->enableFrameInterpolation);
        const char* source = "--bitrate";
        if (!m_Preferences->bitrateFromCli) {
            const double pixRate = static_cast<double>(m_StreamConfig.width) * m_StreamConfig.height * m_StreamConfig.fps;
            const double ref = 3456.0 * 1728.0 * 90.0;
            const double baseKbps = (m_Preferences->videoCodecConfig == StreamingPreferences::VCC_FORCE_PYROWAVE) ? 250000.0 : 150000.0;
            const int vrDefault = static_cast<int>(std::lround(baseKbps * pixRate / ref));
            const int maxKbps = (m_Preferences->videoCodecConfig == StreamingPreferences::VCC_FORCE_PYROWAVE) ? 350000 : 200000;
            m_StreamConfig.bitrate = std::clamp(vrDefault, 10000, maxKbps);
            source = "VR default";
        }
        // §RES-BITRATE：PCVR 的碼率在這裡定案，refreshSessionBitrate 不重算
        m_BitrateVrKbps = m_StreamConfig.bitrate;
        SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                    "[VIPLE-VR-SESSION] bitrate %d kbps (%s; %dx%d@%d, flat setting %d kbps / flat default %d kbps ignored, ABR %s)",
                    m_StreamConfig.bitrate, source, m_StreamConfig.width, m_StreamConfig.height, m_StreamConfig.fps,
                    m_Preferences->bitrateKbps, flatDefault, m_StreamConfig.autoAdjustBitrate ? "on" : "off");
    }
    else {
        // §RES-BITRATE：寬高這時已經過自動模式與 host 顯示器 clamp，fps 已是這一場的畫面 fps
        refreshSessionBitrate("initial");
    }

#ifndef STEAM_LINK
    // Opt-in to all encryption features if we detect that the platform
    // has AES cryptography acceleration instructions and more than 2 cores.
    if (StreamUtils::hasFastAes() && SDL_GetCPUCount() > 2) {
        m_StreamConfig.encryptionFlags = ENCFLG_ALL;
    }
    else {
        // Enable audio encryption as long as we're not on Steam Link.
        // That hardware can hardly handle Opus decoding at all.
        m_StreamConfig.encryptionFlags = ENCFLG_AUDIO;
    }
#endif

    SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                "Video bitrate: %d kbps",
                m_StreamConfig.bitrate);

    // §REVIEW-1111（第二輪）：亂數產生失敗時金鑰會是全 0，不能照樣串流
    if (RAND_bytes(reinterpret_cast<unsigned char*>(m_StreamConfig.remoteInputAesKey),
                   sizeof(m_StreamConfig.remoteInputAesKey)) != 1 ||
            // Only the first 4 bytes are populated in the RI key IV
            RAND_bytes(reinterpret_cast<unsigned char*>(m_StreamConfig.remoteInputAesIv), 4) != 1) {
        SDL_LogError(SDL_LOG_CATEGORY_APPLICATION, "RAND_bytes() failed; cannot create the input encryption key");
        // §REVIEW-1119：這條失敗路徑原本直接 return，測試視窗與 SDL video 參考計數都沒還，GUI／CLI 也看不到原因。
        // 第一個 RAND_bytes 成功時金鑰已經寫進 remoteInputAesKey，不清會留到 QML 回收。
        // PCVR 的 XR 在 decideVrRequest 就建好了，不還的話下一場拿不到 owner。
#if defined(_WIN32)
        SecureZeroMemory(m_StreamConfig.remoteInputAesKey, sizeof(m_StreamConfig.remoteInputAesKey));
        SecureZeroMemory(m_StreamConfig.remoteInputAesIv, sizeof(m_StreamConfig.remoteInputAesIv));
#elif defined(__linux__) && !defined(__ANDROID__)
        explicit_bzero(m_StreamConfig.remoteInputAesKey, sizeof(m_StreamConfig.remoteInputAesKey));
        explicit_bzero(m_StreamConfig.remoteInputAesIv, sizeof(m_StreamConfig.remoteInputAesIv));
#else
        // macOS 沒有 explicit_bzero，跟 wipeStdString 一樣用 volatile 寫，編譯器不能省略
        volatile unsigned char* wipe = reinterpret_cast<volatile unsigned char*>(m_StreamConfig.remoteInputAesKey);
        for (size_t wi = 0; wi < sizeof(m_StreamConfig.remoteInputAesKey); ++wi) {
            wipe[wi] = 0;
        }
        wipe = reinterpret_cast<volatile unsigned char*>(m_StreamConfig.remoteInputAesIv);
        for (size_t wi = 0; wi < sizeof(m_StreamConfig.remoteInputAesIv); ++wi) {
            wipe[wi] = 0;
        }
#endif
        destroyXrContext();
        m_XrPcvr = false;
        releaseXrOwner();
        emit displayLaunchError(tr("Failed to generate input encryption key."));
        SDL_DestroyWindow(testWindow);
        SDL_QuitSubSystem(SDL_INIT_VIDEO);
        return false;
    }

    switch (m_Preferences->audioConfig)
    {
    case StreamingPreferences::AC_STEREO:
        m_StreamConfig.audioConfiguration = AUDIO_CONFIGURATION_STEREO;
        break;
    case StreamingPreferences::AC_51_SURROUND:
        m_StreamConfig.audioConfiguration = AUDIO_CONFIGURATION_51_SURROUND;
        break;
    case StreamingPreferences::AC_71_SURROUND:
        m_StreamConfig.audioConfiguration = AUDIO_CONFIGURATION_71_SURROUND;
        break;
    }

    LiInitializeAudioCallbacks(&m_AudioCallbacks);
    m_AudioCallbacks.init = arInit;
    m_AudioCallbacks.cleanup = arCleanup;
    m_AudioCallbacks.decodeAndPlaySample = arDecodeAndPlaySample;
    m_AudioCallbacks.capabilities = getAudioRendererCapabilities(m_StreamConfig.audioConfiguration);

    SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                "Audio channel count: %d",
                CHANNEL_COUNT_FROM_AUDIO_CONFIGURATION(m_StreamConfig.audioConfiguration));
    SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                "Audio channel mask: %X",
                CHANNEL_MASK_FROM_AUDIO_CONFIGURATION(m_StreamConfig.audioConfiguration));

    // VipleStream DIAG: crash at second-connect with FRUC toggle was narrowed
    // down to somewhere between audio-mask-log and the decoder probe. These
    // milestone logs help pinpoint the exact failure when a user hits it.
    SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION, "[VIPLE-DIAG] session::initialize M1 before codec list");

    // Start with all codecs and profiles in priority order
    m_SupportedVideoFormats.append(VIDEO_FORMAT_AV1_HIGH10_444);
    m_SupportedVideoFormats.append(VIDEO_FORMAT_AV1_MAIN10);
    m_SupportedVideoFormats.append(VIDEO_FORMAT_H265_REXT10_444);
    m_SupportedVideoFormats.append(VIDEO_FORMAT_H265_MAIN10);
    m_SupportedVideoFormats.append(VIDEO_FORMAT_AV1_HIGH8_444);
    m_SupportedVideoFormats.append(VIDEO_FORMAT_AV1_MAIN8);
    m_SupportedVideoFormats.append(VIDEO_FORMAT_H265_REXT8_444);
    m_SupportedVideoFormats.append(VIDEO_FORMAT_H265);
    m_SupportedVideoFormats.append(VIDEO_FORMAT_H264_HIGH8_444);
    m_SupportedVideoFormats.append(VIDEO_FORMAT_H264);

    SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION, "[VIPLE-DIAG] session::initialize M2 codec list populated vcc=%d",
                (int)m_Preferences->videoCodecConfig);

    switch (m_Preferences->videoCodecConfig)
    {
    case StreamingPreferences::VCC_AUTO:
    {
        SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION, "[VIPLE-DIAG] session::initialize M3 VCC_AUTO entered");
        // Codecs are checked in order of ascending decode complexity to ensure
        // the the deprioritized list prefers lighter codecs for software decoding

        // H.264 is already the lowest priority codec, so we don't need to do
        // any probing for deprioritization for it here.

        auto hevcDA = getDecoderAvailability(testWindow,
                                             m_Preferences->videoDecoderSelection,
                                             m_Preferences->enableYUV444 ?
                                                 (wants10Bit(m_Preferences) ? VIDEO_FORMAT_H265_REXT10_444 : VIDEO_FORMAT_H265_REXT8_444) :
                                                 (wants10Bit(m_Preferences) ? VIDEO_FORMAT_H265_MAIN10 : VIDEO_FORMAT_H265),
                                             m_StreamConfig.width,
                                             m_StreamConfig.height,
                                             m_StreamConfig.fps);
        if (hevcDA == DecoderAvailability::None && wants10Bit(m_Preferences)) {
            // Remove all 10-bit HEVC profiles
            m_SupportedVideoFormats.removeByMask(VIDEO_FORMAT_MASK_H265 & VIDEO_FORMAT_MASK_10BIT);

            // Check if we have 10-bit AV1 support
            auto av1DA = getDecoderAvailability(testWindow,
                                                m_Preferences->videoDecoderSelection,
                                                m_Preferences->enableYUV444 ? VIDEO_FORMAT_AV1_HIGH10_444 : VIDEO_FORMAT_AV1_MAIN10,
                                                m_StreamConfig.width,
                                                m_StreamConfig.height,
                                                m_StreamConfig.fps);
            if (av1DA == DecoderAvailability::None) {
                // Remove all 10-bit AV1 profiles
                m_SupportedVideoFormats.removeByMask(VIDEO_FORMAT_MASK_AV1 & VIDEO_FORMAT_MASK_10BIT);

                // There are no available 10-bit profiles, so reprobe for 8-bit HEVC
                // and we'll proceed as normal for an SDR streaming scenario.
                SDL_assert(!(m_SupportedVideoFormats & VIDEO_FORMAT_MASK_10BIT));
                hevcDA = getDecoderAvailability(testWindow,
                                                m_Preferences->videoDecoderSelection,
                                                m_Preferences->enableYUV444 ? VIDEO_FORMAT_H265_REXT8_444 : VIDEO_FORMAT_H265,
                                                m_StreamConfig.width,
                                                m_StreamConfig.height,
                                                m_StreamConfig.fps);
            }
        }

        if (hevcDA != DecoderAvailability::Hardware) {
            // Deprioritize HEVC unless the user forced software decoding and enabled HDR.
            // We need HEVC in that case because we cannot support 10-bit content with H.264,
            // which would ordinarily be prioritized for software decoding performance.
            if (m_Preferences->videoDecoderSelection != StreamingPreferences::VDS_FORCE_SOFTWARE || !wants10Bit(m_Preferences)) {
                m_SupportedVideoFormats.deprioritizeByMask(VIDEO_FORMAT_MASK_H265);
            }
        }

        // §FLAT-FRUC-SRV-AV1（2026-12-01）：「自動」時維持 AV1 優先（雙方支援 AV1 且 client 可硬解 AV1，
        // 或 HDR＋軟體解碼時 dav1d 比 FFmpeg HEVC 軟體解碼更快）；只有任一端不支援或無硬解才把 AV1 降到後面，
        // 不再因為 HEVC 可硬解就無條件壓低 AV1。協力補幀亦不干預編碼選擇。
        const int targetAv1Fmt = wants10Bit(m_Preferences)
            ? (m_Preferences->enableYUV444 ? VIDEO_FORMAT_AV1_HIGH10_444 : VIDEO_FORMAT_AV1_MAIN10)
            : (m_Preferences->enableYUV444 ? VIDEO_FORMAT_AV1_HIGH8_444 : VIDEO_FORMAT_AV1_MAIN8);
        const int reqAv1Scm = wants10Bit(m_Preferences)
            ? (m_Preferences->enableYUV444 ? SCM_AV1_HIGH10_444 : SCM_AV1_MAIN10)
            : (m_Preferences->enableYUV444 ? SCM_AV1_HIGH8_444 : SCM_AV1_MAIN8);
        const bool hostSupportsAv1 = (hostCodecModes & reqAv1Scm) != 0;
        if (!hostSupportsAv1) {
            m_SupportedVideoFormats.deprioritizeByMask(VIDEO_FORMAT_MASK_AV1);
        }
        else {
            auto av1DA = getDecoderAvailability(testWindow,
                                                m_Preferences->videoDecoderSelection,
                                                targetAv1Fmt,
                                                m_StreamConfig.width,
                                                m_StreamConfig.height,
                                                m_StreamConfig.fps);
            if (av1DA == DecoderAvailability::None && wants10Bit(m_Preferences)) {
                m_SupportedVideoFormats.removeByMask(VIDEO_FORMAT_MASK_AV1 & VIDEO_FORMAT_MASK_10BIT);
            }
            if (av1DA != DecoderAvailability::Hardware &&
                (m_Preferences->videoDecoderSelection != StreamingPreferences::VDS_FORCE_SOFTWARE || !wants10Bit(m_Preferences))) {
                m_SupportedVideoFormats.deprioritizeByMask(VIDEO_FORMAT_MASK_AV1);
            }
        }

#ifdef Q_OS_DARWIN
        {
            // Prior to GFE 3.11, GFE did not allow us to constrain
            // the number of reference frames, so we have to fixup the SPS
            // to allow decoding via VideoToolbox on macOS. Since we don't
            // have fixup code for HEVC, just avoid it if GFE is too old.
            QVector<int> gfeVersion = NvHTTP::parseQuad(hostGfeVersion);
            if (gfeVersion.isEmpty() || // Very old versions don't have GfeVersion at all
                    gfeVersion.size() < 2 ||  // §REVIEW-1111（第二輪）：只有一段的版號不能讀第二段
                    gfeVersion[0] < 3 ||
                    (gfeVersion[0] == 3 && gfeVersion[1] < 11)) {
                SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION,
                            "Disabling HEVC on macOS due to old GFE version");
                m_SupportedVideoFormats.removeByMask(VIDEO_FORMAT_MASK_H265);
            }
        }
#endif
        break;
    }
    case StreamingPreferences::VCC_FORCE_H264:
        m_SupportedVideoFormats.removeByMask(~VIDEO_FORMAT_MASK_H264);
        break;
    case StreamingPreferences::VCC_FORCE_HEVC:
    case StreamingPreferences::VCC_FORCE_HEVC_HDR_DEPRECATED:
        m_SupportedVideoFormats.removeByMask(~VIDEO_FORMAT_MASK_H265);
        break;
    case StreamingPreferences::VCC_FORCE_AV1:
        SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION, "[VIPLE-DIAG] M3b VCC_FORCE_AV1 entered");
        // We'll try to fall back to HEVC first if AV1 fails. We'd rather not fall back
        // straight to H.264 if the user asked for AV1 and the host doesn't support it.
        m_SupportedVideoFormats.removeByMask(~(VIDEO_FORMAT_MASK_AV1 | VIDEO_FORMAT_MASK_H265));
        break;
    case StreamingPreferences::VCC_FORCE_PYROWAVE:
        SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION, "[VIPLE-DIAG] M3b VCC_FORCE_PYROWAVE entered");
        m_SupportedVideoFormats.prepend(VIDEO_FORMAT_PYROWAVE_MAIN8);
        m_SupportedVideoFormats.prepend(VIDEO_FORMAT_PYROWAVE_444_8);
        m_SupportedVideoFormats.prepend(VIDEO_FORMAT_PYROWAVE_MAIN10);
        m_SupportedVideoFormats.prepend(VIDEO_FORMAT_PYROWAVE_444_10);
        // Keep HEVC as fallback if the paired host does not support PyroWave
        m_SupportedVideoFormats.removeByMask(~(VIDEO_FORMAT_MASK_PYROWAVE | VIDEO_FORMAT_MASK_H265));
        break;
    }
    SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION, "[VIPLE-DIAG] session::initialize M3c switch exited");

    // NB: Since deprioritization puts codecs in reverse order (at the bottom of the list),
    // we want to deprioritize for the most critical attributes last to ensure they are the
    // lowest priority codecs during server negotiation. Here we do that with YUV 4:4:4 and
    // HDR to ensure we never pick a codec profile that doesn't meet the user's requirement
    // if we can avoid it.

    // Mask off YUV 4:4:4 codecs if the option is not enabled
    if (!m_Preferences->enableYUV444) {
        m_SupportedVideoFormats.removeByMask(VIDEO_FORMAT_MASK_YUV444);
    }
    else {
        // Deprioritize YUV 4:2:0 codecs if the user wants YUV 4:4:4
        //
        // NB: Since this happens first before deprioritizing HDR, we will
        // pick a YUV 4:4:4 profile instead of a 10-bit profile if they
        // aren't both available together for any codec.
        m_SupportedVideoFormats.deprioritizeByMask(~VIDEO_FORMAT_MASK_YUV444);
    }

    // Mask off 10-bit codecs if HDR is not enabled
    if (!wants10Bit(m_Preferences)) {
        m_SupportedVideoFormats.removeByMask(VIDEO_FORMAT_MASK_10BIT);
    }
    else {
        // Deprioritize 8-bit codecs if HDR is enabled
        m_SupportedVideoFormats.deprioritizeByMask(~VIDEO_FORMAT_MASK_10BIT);
    }

#if defined(Q_OS_LINUX) && defined(HAVE_LIBPLACEBO_VULKAN)
    // §FLAT-FRUC-SRV（2026-12-02）：Linux 的 server 協力後端走 YUV420P／NV12
    // （8-bit）CPU 上傳＋Vulkan compute；10-bit（P010）目前沒有上傳路徑。
    // 這裡主動只要求 8-bit，避免 host 送 10-bit 後 VkFruc 只能退回一般路徑。
    // PyroWave 的不拿：那種格式本來就不補幀，選到之後會改收完整幀率。
    {
        const int noUpload = VIDEO_FORMAT_MASK_10BIT & ~VIDEO_FORMAT_MASK_PYROWAVE;
        // §FLAT-SYNTH：頭盔場次不套用（頭盔自己會先轉成 8-bit sRGB 再補）
        if (FlatMv::planned() && !FlatMv::headset() && (m_SupportedVideoFormats & noUpload)) {
            m_SupportedVideoFormats.removeByMask(noUpload);
            SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                        "[VIPLE-FRUC-SRV] Linux server-assisted backend uploads 8-bit frames; "
                        "requesting 8-bit video instead of 10-bit");
        }
    }
#endif

    switch (m_Preferences->windowMode)
    {
    default:
        // Normally we'd default to fullscreen desktop when starting in windowed
        // mode, but in the case of a slow GPU, we want to use real fullscreen
        // to allow the display to assist with the video scaling work.
        if (WMUtils::isGpuSlow()) {
            m_FullScreenFlag = SDL_WINDOW_FULLSCREEN;
            break;
        }
        // Fall-through
    case StreamingPreferences::WM_FULLSCREEN_DESKTOP:
        // Only use full-screen desktop mode if we're running a desktop environment
        if (WMUtils::isRunningDesktopEnvironment()) {
            m_FullScreenFlag = SDL_WINDOW_FULLSCREEN_DESKTOP;
            break;
        }
        // Fall-through
    case StreamingPreferences::WM_FULLSCREEN:
#ifdef Q_OS_DARWIN
        if (qEnvironmentVariableIntValue("I_WANT_BUGGY_FULLSCREEN") == 0) {
            // Don't use "real" fullscreen on macOS by default. See comments above.
            m_FullScreenFlag = SDL_WINDOW_FULLSCREEN_DESKTOP;
        }
        else {
            m_FullScreenFlag = SDL_WINDOW_FULLSCREEN;
        }
#else
        m_FullScreenFlag = SDL_WINDOW_FULLSCREEN;
#endif
        break;
    }

#if !SDL_VERSION_ATLEAST(2, 0, 11)
    // HACK: Using a full-screen window breaks mouse capture on the Pi's LXDE
    // GUI environment. Force the session to use windowed mode (which won't
    // really matter anyway because the MMAL renderer always draws full-screen).
    if (qgetenv("DESKTOP_SESSION") == "LXDE-pi") {
        SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                    "Forcing windowed mode on LXDE-Pi");
        m_FullScreenFlag = 0;
    }
#endif

#ifdef Q_OS_LINUX
    // §F6 — G-α 驗收用：記錄最終的全螢幕旗標（isGpuSlow 為 true 時上面的
    // windowed/default 分支會強制 SDL_WINDOW_FULLSCREEN）。只記錄、不改行為。
    SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                "[VIPLE-LNXFE] windowMode=%d fullscreenFlag=%s isGpuSlow=%d",
                (int)m_Preferences->windowMode,
                m_FullScreenFlag == SDL_WINDOW_FULLSCREEN ? "FULLSCREEN" :
                (m_FullScreenFlag == SDL_WINDOW_FULLSCREEN_DESKTOP ? "FULLSCREEN_DESKTOP" :
                 (m_FullScreenFlag == 0 ? "NONE" : "OTHER")),
                WMUtils::isGpuSlow() ? 1 : 0);
#endif

    // §VR：VR profile 是 SDR 4:2:0。§VR-AV1（2026-12-02）：頭盔 0.5.11 起 iris 有 AV1 stateful 硬解，
    // Flatpak 的 FFmpeg 也補了 av1_v4l2m2m；AV1 與 HEVC 一樣留著，由上面的 VCC_AUTO／硬解探測決定。
    // 只拿掉 4:4:4 與（沒開 vr10bit 時的）10-bit；AV1 Main8 不在此列。
    if (m_VrRequested) {
        m_SupportedVideoFormats.removeByMask(VIDEO_FORMAT_MASK_YUV444 |
                                             (wants10Bit(m_Preferences) ? 0 : VIDEO_FORMAT_MASK_10BIT));
        if (m_Preferences->vr10Bit && !wants10Bit(m_Preferences)) {
            SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION,
                        "[VIPLE-VR-SESSION] 10-bit was requested (vr10bit) but this device's hardware decoder path only outputs 8-bit - streaming 8-bit");
        }
        if (m_SupportedVideoFormats.isEmpty()) {
            SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION,
                        "[VIPLE-VR-SESSION] no 8-bit AV1/HEVC/H.264 decoder available — streaming flat");
            m_VrRequested = false;
            if (m_XrPcvr) {
                destroyXrContext();  // M4a R1：平面串流不留 PCVR 的 XR session
                m_XrPcvr = false;
            }
            vrFallBackToFlat(tr("This device has no 8-bit AV1, HEVC, or H.264 video decoder for VR streaming."));
            if (!m_VrNoFlatError.isEmpty()) {
                emit displayLaunchError(m_VrNoFlatError);
                // §REVIEW-1119：上面拆了 context，owner 還沒還。
                releaseXrOwner();
                SDL_DestroyWindow(testWindow);
                SDL_QuitSubSystem(SDL_INIT_VIDEO);
                return false;
            }
        }
    }

    // Check for validation errors/warnings and emit
    // signals for them, if appropriate
    bool ret = validateLaunch(testWindow);

    if (ret) {
        // Video format is now locked in
        m_StreamConfig.supportedVideoFormats = m_SupportedVideoFormats.front();

        // §FRUC-SESSION：PyroWave 的畫面不經過補幀。格式到這裡才定案，幀率還沒送給主機，改得回來
        if (FlatMv::planned() && (m_StreamConfig.supportedVideoFormats & VIDEO_FORMAT_MASK_PYROWAVE)) {
            dropInterpolation(FrucSession::Reason::PyroWave);
        }

        // §CODEC-LOG：使用者指定了編碼，而鎖定的格式不是那一種（主機編不出來、這台解不了、VR 的限制…）——明講換成了什麼。
        // 原因在上面各自的 [VIPLE-CODEC]／[VIPLE-VR-SESSION] 行；這裡是「最後用哪個」。只記錄、不改選擇
        {
            const CodecRequest::Family requested = requestedCodecFamily(m_Preferences->videoCodecConfig);
            if (CodecRequest::replaced(requested, m_StreamConfig.supportedVideoFormats)) {
                SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION,
                            "[VIPLE-CODEC] %s requested but not usable for this session; using %s (format 0x%x)",
                            CodecRequest::familyName(requested),
                            CodecRequest::formatName(m_StreamConfig.supportedVideoFormats),
                            m_StreamConfig.supportedVideoFormats);
            }
        }

        // §VR：vrCodecs 告訴 server 這次實際會用的 codec（AV1 優先的結果由上面的格式選擇決定）
        if (m_VrRequested) {
            if (m_StreamConfig.supportedVideoFormats & VIDEO_FORMAT_MASK_AV1) {
                m_VrLaunch.codecs = VIPLE_VR_CODEC_AV1;
                // §VR-DUAL-OFFER（2026-12-09）：一卡一眼只能用 HEVC（GTX 1660 Ti 這類卡沒有 AV1 編碼器）。vrCodecs 照舊只帶 AV1、
                // 不帶 vrDual（舊 host 看到的跟以前一樣），另外以 vrDualCodecs 提「HEVC 也解得了一幀兩張」；host 判定一卡一眼時
                // 回 codec=hevc;dual=1，連線前再把格式換成 HEVC（startConnectionAsync）。條件跟 HEVC 那一支相同：驗證後的清單
                // 還有 HEVC（host 有 HEVC、使用者沒有強制 AV1；強制 AV1 但雙顯卡選「啟用」時用 validateLaunch 先記下的那個），
                // 而且這個尺寸的 HEVC 是硬體解碼。VCC_AUTO 時 initialize() 已經
                // 用同一個尺寸探過 HEVC（快取命中）；強制硬體解碼時照 HEVC 那一支的規則直接算數，探測只為了記下解碼器屬性
                int hevcFormat = 0;
                for (const int fmt : std::as_const(m_SupportedVideoFormats)) {
                    if (fmt & VIDEO_FORMAT_MASK_H265) {
                        hevcFormat = fmt;
                        break;
                    }
                }
                if (hevcFormat == 0 && m_VrForcedAv1HevcFormat != 0) {
                    hevcFormat = m_VrForcedAv1HevcFormat;
                    SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                                "[VIPLE-VR-DUAL] AV1 is forced, but dual GPU is set to enabled and needs HEVC - offering HEVC as well");
                }
                bool hevcHw = false;
                if (hevcFormat != 0) {
                    const DecoderAvailability hevcDA = getDecoderAvailability(testWindow, m_Preferences->videoDecoderSelection, hevcFormat,
                                                                              m_StreamConfig.width, m_StreamConfig.height, m_StreamConfig.fps);
                    hevcHw = hevcDA == DecoderAvailability::Hardware ||
                             (hevcDA != DecoderAvailability::None &&
                              m_Preferences->videoDecoderSelection == StreamingPreferences::VDS_FORCE_HARDWARE);
                }
#ifdef Q_OS_ANDROID
                // §REVIEW-1213 H14：Quest（AhbImporter）只有一張 targetTex，一幀兩張影像時右眼會蓋掉左眼、兩眼都顯示右眼。
                // 在 Android 補上第二張 target 之前不提一卡一眼（host 就不會回 dual=1）
                hevcHw = false;
#endif
                m_VrLaunch.dualCodecs = VrCodecOffer::dualCodecsBesideAv1(m_StreamConfig.supportedVideoFormats, hevcFormat, hevcHw);
                if (m_VrLaunch.dualCodecs != 0) {
                    m_VrDualHevcFormat = hevcFormat;
                    for (const ProbedDecoderProps& p : m_ProbedDecoderProps) {
                        if (p.videoFormat == hevcFormat && p.vds == (int)m_Preferences->videoDecoderSelection &&
                                p.width == m_StreamConfig.width && p.height == m_StreamConfig.height &&
                                p.frameRate == m_StreamConfig.fps) {
                            m_VrDualHevcProps = p;
                            m_VrDualHevcPropsValid = true;
                            break;
                        }
                    }
                }
                SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                            "[VIPLE-VR-DUAL] offer=%d beside AV1 (vrDualCodecs=0x%x; HEVC fmt=0x%x %dx%d@%d hardware decode %s)",
                            m_VrLaunch.dualCodecs != 0 ? 1 : 0, m_VrLaunch.dualCodecs, hevcFormat,
                            m_StreamConfig.width, m_StreamConfig.height, m_StreamConfig.fps,
                            hevcFormat == 0 ? "n/a (no HEVC left for this host or setting)" : (hevcHw ? "yes" : "no"));
                // §VR-DUAL-AV1：只在主機宣告 VIPLE_VR_SERVER_CAP_DUAL_AV1（0x8000）且雙顯卡未關閉時才探測兩個 AV1 硬體解碼器實例，
                // 避免單卡主機或舊主機白開解碼器引發記憶體洩漏或 ENOMEM；探測失敗不汙染後續單路解碼器狀態
#ifdef Q_OS_ANDROID
                SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                            "[VIPLE-VR-DUAL] AV1 dual decode probe: skipped (Android does not support dual-eye decode, vrCaps DUAL_AV1=0)");
#else
                uint32_t hostVrCaps = 0;
                {
                    QReadLocker computerLock(&m_Computer->lock);
                    hostVrCaps = (uint32_t)m_Computer->vipleStreamVr;
                }
                const bool forceSw = m_Preferences->videoDecoderSelection == StreamingPreferences::VDS_FORCE_SOFTWARE;
                if (VrDualEye::shouldProbeDualAv1(hostVrCaps, m_VrLaunch.dualGpuMode, forceSw)) {
                    bool dualAv1Hw = false;
                    const int eyeW = m_StreamConfig.width / 2;
                    const int eyeH = m_StreamConfig.height;
                    const int fps = m_StreamConfig.fps;
                    const bool hadNomem = FFmpegVideoDecoder::hardwareDecoderNomemSeen();
                    IVideoDecoder* dec1 = nullptr;
                    IVideoDecoder* dec2 = nullptr;
                    if (eyeW > 0 && eyeH > 0 &&
                            chooseDecoder(StreamingPreferences::VDS_FORCE_HARDWARE, testWindow,
                                          m_StreamConfig.supportedVideoFormats, eyeW, eyeH, fps,
                                          false, false, true, dec1) &&
                            dec1 != nullptr && dec1->isHardwareAccelerated()) {
                        if (chooseDecoder(StreamingPreferences::VDS_FORCE_HARDWARE, testWindow,
                                          m_StreamConfig.supportedVideoFormats, eyeW, eyeH, fps,
                                          false, false, true, dec2) &&
                                dec2 != nullptr && dec2->isHardwareAccelerated()) {
                            dualAv1Hw = true;
                        }
                    }
                    delete dec2;
                    delete dec1;
                    if (!dualAv1Hw && !hadNomem) {
                        FFmpegVideoDecoder::clearHardwareDecoderNomemSeen();
                    }
                    if (VrDualEye::offerDualAv1(true, dualAv1Hw)) {
                        m_VrLaunch.caps |= VIPLE_VR_CLIENT_CAP_DUAL_AV1;
                    }
                    SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                                "[VIPLE-VR-DUAL] AV1 dual decode probe: %s (%dx%d@%d per eye, vrCaps DUAL_AV1=%d)",
                                dualAv1Hw ? "two hardware AV1 decoders ok" : "unavailable (using HEVC fallback)",
                                m_StreamConfig.width / 2, m_StreamConfig.height, m_StreamConfig.fps,
                                (m_VrLaunch.caps & VIPLE_VR_CLIENT_CAP_DUAL_AV1) ? 1 : 0);
                }
                else {
                    const char* skipReason = !(hostVrCaps & VIPLE_VR_SERVER_CAP_DUAL_AV1)
                        ? "host did not advertise DUAL_AV1 (0x8000)"
                        : (m_VrLaunch.dualGpuMode == 2 ? "dual-GPU mode is off" : "software decoding forced");
                    SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                                "[VIPLE-VR-DUAL] AV1 dual decode probe: skipped (%s, vrCaps DUAL_AV1=0)",
                                skipReason);
                }
#endif
            }
            else if (m_StreamConfig.supportedVideoFormats & VIDEO_FORMAT_MASK_H265) {
                m_VrLaunch.codecs = VIPLE_VR_CODEC_HEVC;
                // §VR-DUAL-EYE：一幀兩張影像要兩個 HEVC 解碼器同時開著。這裡只表明「解得了」，用不用由 host 的
                // host 協商決定（client 的雙顯卡模式與主機規則）。條件＝這一場選到 HEVC，而且這個尺寸的 HEVC 已經探測到是硬體解碼
                // （只讀這一次 initialize() 已經做過的探測結果，不為了這個多建一個測試解碼器；使用者強制硬體解碼時不必探測）。
                // 每隻眼的影像是半張寬，硬體解得了整張就解得了半張；「同時開兩個」沒有辦法事先確認，第二個開不起來時
                // 解碼器建立失敗、log 有 [VIPLE-VR-DUAL] could not open the second decoder
                bool hevcHw = m_Preferences->videoDecoderSelection == StreamingPreferences::VDS_FORCE_HARDWARE;
                for (const ProbeCacheEntry& e : m_ProbeCache) {
                    hevcHw = hevcHw || ((e.videoFormat & VIDEO_FORMAT_MASK_H265) != 0 &&
                                        e.vds == (int)m_Preferences->videoDecoderSelection &&
                                        e.width == m_StreamConfig.width && e.height == m_StreamConfig.height &&
                                        e.frameRate == m_StreamConfig.fps && e.result == DecoderAvailability::Hardware);
                }
#ifdef Q_OS_ANDROID
                // §REVIEW-1213 H14：同上，Android 不提一卡一眼
                hevcHw = false;
#endif
                m_VrLaunch.dual = hevcHw;
                // 沒提的時候 host 不會回 dual=1，之後也就沒有任何 [VIPLE-VR-DUAL] 的行；留一行才看得出是這裡沒成立
                // （例如強制 HEVC 加 10-bit 時這個尺寸沒有探測過）
                SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION, "[VIPLE-VR-DUAL] offer=%d (HEVC %dx%d@%d hardware decode %s)",
                            hevcHw ? 1 : 0, m_StreamConfig.width, m_StreamConfig.height, m_StreamConfig.fps,
                            hevcHw ? "probed" : "not probed for this size");
            }
            else {
                m_VrLaunch.codecs = VIPLE_VR_CODEC_H264;
            }
            SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION, "[VIPLE-VR-SESSION] requested codec mask=0x%x (av1=%d hevc=%d h264=%d)",
                        m_VrLaunch.codecs,
                        (m_VrLaunch.codecs & VIPLE_VR_CODEC_AV1) ? 1 : 0,
                        (m_VrLaunch.codecs & VIPLE_VR_CODEC_HEVC) ? 1 : 0,
                        (m_VrLaunch.codecs & VIPLE_VR_CODEC_H264) ? 1 : 0);
        }

        // Populate decoder-dependent properties.
        // Must be done after validateLaunch() since m_StreamConfig is finalized.
        ret = populateDecoderProperties(testWindow);
        // §REVIEW-1104：populateDecoderProperties（chooseDecoder）失敗時補發 displayLaunchError
        if (!ret) {
            emit displayLaunchError(tr("Failed to initialize video decoder."));
        }
    }

    SDL_DestroyWindow(testWindow);

    if (!ret) {
        // §REVIEW-1119：validateLaunch 或解碼器探測失敗時 XR 還在，不要等 QML 回收。
        destroyXrContext();
        m_XrPcvr = false;
        releaseXrOwner();
        SDL_QuitSubSystem(SDL_INIT_VIDEO);
        return false;
    }

    startupTimer.ok = true;
    return true;
}

void Session::emitLaunchWarning(QString text)
{
    if (m_Preferences->configurationWarnings) {
        // Queue this launch warning to be displayed after validation
        m_LaunchWarnings.append(text);
        emit launchWarningsChanged();
    }
}

// 這則警告是不是第一次顯示（QML 只為第一次的警告多等 3.5 秒）。只存雜湊：文字裡有主機名稱。
// 設定改了之後警告的文字多半跟著變，會再等一次。
bool Session::noteLaunchWarningShown(QString text)
{
    const QString key = QString::fromLatin1(QCryptographicHash::hash(text.toUtf8(), QCryptographicHash::Sha256).toHex().left(16));
    QSettings settings;
    QStringList seen = settings.value("seenlaunchwarnings").toStringList();
    if (seen.contains(key)) {
        return false;
    }
    seen.append(key);
    while (seen.size() > 64) {
        seen.removeFirst();
    }
    settings.setValue("seenlaunchwarnings", seen);
    return true;
}

bool Session::validateLaunch(SDL_Window* testWindow)
{
    // §REVIEW-1119：name／gfeVersion 是 QString。輪詢執行緒在寫鎖裡整份換掉，鎖外讀會用到已釋放的緩衝。
    // 下面會做解碼器探測，不能一路持鎖。
    QString hostName;
    QString hostGfeVersion;
    bool hostSupported = false;
    int hostCodecModes = 0;
    int hostVrCaps = 0;
    int hostMaxLumaPixelsHevc = 0;
    int hostInputCaps = 0;
    bool hostIsNvidia = false;
    {
        QReadLocker computerLock(&m_Computer->lock);
        hostName = m_Computer->name;
        hostGfeVersion = m_Computer->gfeVersion;
        hostSupported = m_Computer->isSupportedServerVersion;
        // §REVIEW-1215 R057：以下能力欄位會在寫鎖下被輪詢執行緒更新，先一次讀鎖內複製，後面全程用複本。
        hostCodecModes = m_Computer->serverCodecModeSupport;
        hostVrCaps = m_Computer->vipleStreamVr;
        hostMaxLumaPixelsHevc = m_Computer->maxLumaPixelsHEVC;
        hostIsNvidia = m_Computer->isNvidiaServerSoftware;
        hostInputCaps = m_Computer->vipleStreamInput;
    }
    if (!hostSupported) {
        emit displayLaunchError(tr("The version of GeForce Experience on %1 is not supported by this build of Moonlight. You must update Moonlight to stream from %1.").arg(hostName));
        return false;
    }

    // §INPUT-OFF：主機設定關掉的輸入，封包送過去也不執行，在這一端看起來像滑鼠或鍵盤壞了。位元的意思見 server 的
    // nvhttp.cpp（舊主機沒有這幾個位元）。VR 遊戲不靠這幾種輸入，不提
    if (!m_XrPcvr) {
        QStringList off;
        if (hostInputCaps & 4) {
            off << tr("mouse and touch");
        }
        if (hostInputCaps & 2) {
            off << tr("keyboard");
        }
        if (hostInputCaps & 8) {
            off << tr("gamepad");
        }
        if (!off.isEmpty()) {
            SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION, "[VIPLE-INPUT] turned off in the host's settings (VipleStreamInput=%d)", hostInputCaps);
            emitLaunchWarning(tr("Turned off in the host's settings: %1. It does nothing in this stream.").arg(off.join(tr(", ", "between items in a list"))));
        }
    }

    // §SF-ABSMOUSE：Steam Frame 上絕對滑鼠是預設值（SteamVR 雷射給的是絕對位置），不是使用者特意選的，不警告
    if (m_Preferences->absoluteMouseMode && !m_App.isAppCollectorGame && !SfEnv::isSteamFrame()) {
        emitLaunchWarning(tr("Your selection to enable remote desktop mouse mode may cause problems in games."));
    }

    if (m_Preferences->videoDecoderSelection == StreamingPreferences::VDS_FORCE_SOFTWARE) {
        emitLaunchWarning(tr("Your settings selection to force software decoding may cause poor streaming performance."));
    }

    if (m_SupportedVideoFormats & VIDEO_FORMAT_MASK_PYROWAVE) {
        if (m_SupportedVideoFormats.maskByServerCodecModes(hostCodecModes & SCM_MASK_PYROWAVE) == 0) {
            if (m_Preferences->videoCodecConfig == StreamingPreferences::VCC_FORCE_PYROWAVE) {
                emitLaunchWarning(tr("Your host software or GPU doesn't support encoding PyroWave."));
                // §CODEC-LOG：launch warning 可以被關掉、也不進 log
                SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION,
                            "[VIPLE-CODEC] PyroWave requested but the host does not offer it (host codec modes 0x%x); falling back to HEVC/H.264",
                            (unsigned)hostCodecModes);
            }
            m_SupportedVideoFormats.removeByMask(VIDEO_FORMAT_MASK_PYROWAVE);
        }
        else {
            if (getDecoderAvailability(testWindow,
                                       m_Preferences->videoDecoderSelection,
                                       VIDEO_FORMAT_PYROWAVE_MAIN8,
                                       m_StreamConfig.width,
                                       m_StreamConfig.height,
                                       m_StreamConfig.fps) == DecoderAvailability::None) {
                emitLaunchWarning(tr("Your client GPU doesn't support PyroWave Vulkan 1.3 decoding. Falling back to HEVC/H.264."));
                // §CODEC-LOG：PyroWave 只有指定時才會在清單裡（initialize() 的 VCC_FORCE_PYROWAVE 那一支）
                SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION,
                            "[VIPLE-CODEC] PyroWave is in the format list but this device has no PyroWave decoder (needs Vulkan 1.3); falling back to HEVC/H.264");
                m_SupportedVideoFormats.removeByMask(VIDEO_FORMAT_MASK_PYROWAVE);
            }
            else if (m_Preferences->videoCodecConfig == StreamingPreferences::VCC_FORCE_PYROWAVE) {
                m_SupportedVideoFormats.removeByMask(~VIDEO_FORMAT_MASK_PYROWAVE);

                // §PYROWAVE-HINT（2026-11-18）：PyroWave 在一般碼率下整個畫面都是糊的（11-18 遠端 1080p60＠20 Mbps
                // 實際遇到），串流前先講。VR 場次的碼率另有 PyroWave 預設，不在這裡管
                const int recommended = StreamingPreferences::getPyroWaveRecommendedBitrate(m_StreamConfig.width, m_StreamConfig.height,
                                                                                            m_StreamConfig.fps);
                if (!m_VrRequested && m_StreamConfig.bitrate < recommended) {
                    SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION,
                                "[VIPLE-PYROWAVE] bitrate %d kbps is below the %d kbps PyroWave needs for %dx%d@%d - the picture will be blurry",
                                m_StreamConfig.bitrate, recommended, m_StreamConfig.width, m_StreamConfig.height, m_StreamConfig.fps);
                    emitLaunchWarning(tr("PyroWave needs a much higher bitrate than other codecs and is meant for a wired LAN. At %1 Mbps the picture will be blurry: raise the bitrate to at least %2 Mbps, or set the video codec to Automatic.")
                                          .arg(m_StreamConfig.bitrate / 1000.0).arg(recommended / 1000.0));
                }
            }
        }
    }

    if (m_SupportedVideoFormats & VIDEO_FORMAT_MASK_AV1) {
        if (m_SupportedVideoFormats.maskByServerCodecModes(hostCodecModes & SCM_MASK_AV1) == 0) {
            if (m_Preferences->videoCodecConfig == StreamingPreferences::VCC_FORCE_AV1) {
                emitLaunchWarning(tr("Your host software or GPU doesn't support encoding AV1."));
                // §CODEC-LOG：launch warning 可以被關掉、也不進 log。host 完全沒有 AV1，或有 AV1 但沒有這一場要的那種
                // （10-bit／4:4:4）都會走到這裡，所以把 host 宣告的 AV1 位元印出來
                SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION,
                            "[VIPLE-CODEC] AV1 requested but the host does not offer it (host codec modes 0x%x, AV1 bits 0x%x); falling back to HEVC/H.264",
                            (unsigned)hostCodecModes, (unsigned)(hostCodecModes & SCM_MASK_AV1));
            }

            // Moonlight-common-c will handle this case already, but we want
            // to set this explicitly here so we can do our hardware acceleration
            // check below.
            m_SupportedVideoFormats.removeByMask(VIDEO_FORMAT_MASK_AV1);
        }
        else {
            if (!wants10Bit(m_Preferences) && // HDR is checked below
                 m_Preferences->videoDecoderSelection == StreamingPreferences::VDS_AUTO && // Force hardware decoding checked below
                 m_Preferences->videoCodecConfig != StreamingPreferences::VCC_AUTO && // Auto VCC is already checked in initialize()
                 getDecoderAvailability(testWindow,
                                        m_Preferences->videoDecoderSelection,
                                        VIDEO_FORMAT_AV1_MAIN8,
                                        m_StreamConfig.width,
                                        m_StreamConfig.height,
                                        m_StreamConfig.fps) != DecoderAvailability::Hardware) {
                emitLaunchWarning(tr("Using software decoding due to your selection to force AV1 without GPU support. This may cause poor streaming performance."));
            }

            // §VR-AV1-CAP：server 沒宣告收 VR 的 AV1（v2.0.338 等舊版、雙態設定沒開的 2.1.27、Linux 主機、編碼卡沒有 AV1）時
            // VR 的 vrCodecs 不可帶 AV1，舊 server 對 AV1 一律回 400 CODEC_LIMIT 且 client 不會改送 HEVC 重試；這裡拿掉 AV1，
            // 退回 HEVC／H.264。§VR-AV1-DEFAULT：VIPLE_VR_SERVER_CAP_VR_AV1 與 …_VR_AV1_HOLD 任一個有就可以用。
            if (m_VrRequested && !VrCodecOffer::hostTakesVrAv1((uint32_t)hostVrCaps)) {
                SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                            "[VIPLE-VR-SESSION] host does not advertise VR AV1 (vr caps=0x%x) - keeping HEVC/H.264 for VR",
                            (unsigned)hostVrCaps);
                m_SupportedVideoFormats.removeByMask(VIDEO_FORMAT_MASK_AV1);
            }
            // §VR-AV1：VR 只接受 AV1 硬解；退回軟體 dav1d 在 2880x1440@90 跟不上（實測 720p 也只有約 1/3 的餘裕）。
            else if (m_VrRequested) {
                auto vrAv1DA = getDecoderAvailability(testWindow,
                                                      m_Preferences->videoDecoderSelection,
                                                      VIDEO_FORMAT_AV1_MAIN8,
                                                      m_StreamConfig.width,
                                                      m_StreamConfig.height,
                                                      m_StreamConfig.fps);
                if (vrAv1DA != DecoderAvailability::Hardware) {
                    SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION,
                                "[VIPLE-VR-SESSION] AV1 is not hardware-decoded here (%s) - keeping HEVC/H.264 for VR",
                                vrAv1DA == DecoderAvailability::None ? "no decoder" : "software only");
                    m_SupportedVideoFormats.removeByMask(VIDEO_FORMAT_MASK_AV1);
                }
                // §VR-AV1-DEFAULT：要 10-bit（--vr-10bit）的人要的是 HEVC Main10；host 的 AV1 一律 8-bit，AV1 排在前面會靜靜
                // 變成 8-bit。HEVC Main10 拿得到就拿掉 AV1（強制 AV1 時也一樣：這一場明講了要 10-bit），拿不到就留著並講清楚
                else if (wants10Bit(m_Preferences)) {
                    const bool inList = (m_SupportedVideoFormats & VIDEO_FORMAT_H265_MAIN10) != 0;
                    const bool hostMain10 = hostMaxLumaPixelsHevc != 0 && (hostCodecModes & SCM_HEVC_MAIN10) != 0;
                    bool main10Hw = false;
                    if (inList && hostMain10) {
                        const DecoderAvailability main10DA = getDecoderAvailability(testWindow, m_Preferences->videoDecoderSelection,
                                                                                    VIDEO_FORMAT_H265_MAIN10,
                                                                                    m_StreamConfig.width, m_StreamConfig.height, m_StreamConfig.fps);
                        // 使用者強制硬體解碼時，探測成功就算硬體（同下面 vrDualCodecs 那一支的規則）
                        main10Hw = main10DA == DecoderAvailability::Hardware ||
                                   (main10DA != DecoderAvailability::None &&
                                    m_Preferences->videoDecoderSelection == StreamingPreferences::VDS_FORCE_HARDWARE);
                    }
                    if (VrCodecOffer::dropAv1ForTenBit(true, inList, hostMain10, main10Hw)) {
                        SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                                    "[VIPLE-VR-SESSION] 10-bit VR needs HEVC Main10 (AV1 VR streams are 8-bit) - using HEVC instead of AV1");
                        m_SupportedVideoFormats.removeByMask(VIDEO_FORMAT_MASK_AV1);
                    }
                    else {
                        SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION,
                                    "[VIPLE-VR-SESSION] 10-bit VR was requested, but HEVC Main10 is not available (in list=%d host=%d hardware decode=%d) - AV1 streams 8-bit",
                                    inList ? 1 : 0, hostMain10 ? 1 : 0, main10Hw ? 1 : 0);
                    }
                }
            }

            if ((m_SupportedVideoFormats & VIDEO_FORMAT_MASK_AV1) &&
                m_Preferences->videoCodecConfig == StreamingPreferences::VCC_FORCE_AV1) {
                // §VR-AV1-DEFAULT：雙顯卡選「啟用」是強制的，而雙顯卡只能用 HEVC。拿掉 HEVC 之前先記下 host 編得出的 HEVC 格式，
                // 鎖定格式時照樣以 vrDualCodecs 提（host 判定兩張卡成立就回 HEVC；不成立照使用者選的 AV1）
                if (m_VrRequested && hostMaxLumaPixelsHevc != 0 &&
                        VrCodecOffer::offerHevcDespiteForcedAv1(m_Preferences->vrDualGpuMode)) {
                    const int hostFormats = m_SupportedVideoFormats.maskByServerCodecModes(hostCodecModes);
                    for (const int fmt : std::as_const(m_SupportedVideoFormats)) {
                        if (fmt & hostFormats & VIDEO_FORMAT_MASK_H265) {
                            m_VrForcedAv1HevcFormat = fmt;
                            break;
                        }
                    }
                }
                m_SupportedVideoFormats.removeByMask(~VIDEO_FORMAT_MASK_AV1);
            }
        }
    }

    if (m_SupportedVideoFormats & VIDEO_FORMAT_MASK_H265) {
        if (hostMaxLumaPixelsHevc == 0) {
            if (m_Preferences->videoCodecConfig == StreamingPreferences::VCC_FORCE_HEVC) {
                emitLaunchWarning(tr("Your host PC doesn't support encoding HEVC."));
            }
            // §CODEC-LOG：指定 HEVC（含舊的 HEVC HDR 選項）時留一行；指定 AV1／PyroWave 而退到 HEVC 的人走到這裡＝連 HEVC 也沒有
            if (m_Preferences->videoCodecConfig != StreamingPreferences::VCC_AUTO) {
                SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION,
                            "[VIPLE-CODEC] the host does not offer HEVC (requested %s, host codec modes 0x%x); falling back to H.264",
                            CodecRequest::familyName(requestedCodecFamily(m_Preferences->videoCodecConfig)),
                            (unsigned)hostCodecModes);
            }

            // Moonlight-common-c will handle this case already, but we want
            // to set this explicitly here so we can do our hardware acceleration
            // check below.
            m_SupportedVideoFormats.removeByMask(VIDEO_FORMAT_MASK_H265);
        }
        else {
            if (!wants10Bit(m_Preferences) && // HDR is checked below
                 m_Preferences->videoDecoderSelection == StreamingPreferences::VDS_AUTO && // Force hardware decoding checked below
                 m_Preferences->videoCodecConfig != StreamingPreferences::VCC_AUTO && // Auto VCC is already checked in initialize()
                 getDecoderAvailability(testWindow,
                                        m_Preferences->videoDecoderSelection,
                                        VIDEO_FORMAT_H265,
                                        m_StreamConfig.width,
                                        m_StreamConfig.height,
                                        m_StreamConfig.fps) != DecoderAvailability::Hardware) {
                emitLaunchWarning(tr("Using software decoding due to your selection to force HEVC without GPU support. This may cause poor streaming performance."));
            }

            if (m_Preferences->videoCodecConfig == StreamingPreferences::VCC_FORCE_HEVC) {
                m_SupportedVideoFormats.removeByMask(~VIDEO_FORMAT_MASK_H265);
            }
        }
    }

    if (!(m_SupportedVideoFormats & ~VIDEO_FORMAT_MASK_H264) &&
            m_Preferences->videoDecoderSelection == StreamingPreferences::VDS_AUTO &&
            getDecoderAvailability(testWindow,
                                   m_Preferences->videoDecoderSelection,
                                   VIDEO_FORMAT_H264,
                                   m_StreamConfig.width,
                                   m_StreamConfig.height,
                                   m_StreamConfig.fps) != DecoderAvailability::Hardware) {

        if (m_Preferences->videoCodecConfig == StreamingPreferences::VCC_FORCE_H264) {
            emitLaunchWarning(tr("Using software decoding due to your selection to force H.264 without GPU support. This may cause poor streaming performance."));
        }
        else {
            if (hostMaxLumaPixelsHevc == 0 &&
                    getDecoderAvailability(testWindow,
                                           m_Preferences->videoDecoderSelection,
                                           VIDEO_FORMAT_H265,
                                           m_StreamConfig.width,
                                           m_StreamConfig.height,
                                           m_StreamConfig.fps) == DecoderAvailability::Hardware) {
                emitLaunchWarning(tr("Your host PC and client PC don't support the same video codecs. This may cause poor streaming performance."));
            }
            else {
                emitLaunchWarning(tr("Your client GPU doesn't support H.264 decoding. This may cause poor streaming performance."));
            }
        }
    }

    if (wants10Bit(m_Preferences)) {
        if (m_Preferences->videoCodecConfig == StreamingPreferences::VCC_FORCE_H264) {
            emitLaunchWarning(tr("HDR is not supported using the H.264 codec."));
            m_SupportedVideoFormats.removeByMask(VIDEO_FORMAT_MASK_10BIT);
        }
        else if (!(m_SupportedVideoFormats & VIDEO_FORMAT_MASK_10BIT)) {
            emitLaunchWarning(tr("This PC's GPU doesn't support 10-bit HEVC or AV1 decoding for HDR streaming."));
        }
        // Check that the server GPU supports HDR
        else if (m_SupportedVideoFormats.maskByServerCodecModes(hostCodecModes & SCM_MASK_10BIT) == 0) {
            emitLaunchWarning(tr("Your host PC doesn't support HDR streaming."));
            m_SupportedVideoFormats.removeByMask(VIDEO_FORMAT_MASK_10BIT);
        }
        else if (m_Preferences->videoCodecConfig != StreamingPreferences::VCC_AUTO) { // Auto was already checked during init
            bool displayedHdrSoftwareDecodeWarning = false;

            // Check that the available HDR-capable codecs on the client and server are compatible
            if (m_SupportedVideoFormats.maskByServerCodecModes(hostCodecModes & SCM_PYROWAVE_MAIN10)) {
                auto da = getDecoderAvailability(testWindow,
                                                 m_Preferences->videoDecoderSelection,
                                                 VIDEO_FORMAT_PYROWAVE_MAIN10,
                                                 m_StreamConfig.width,
                                                 m_StreamConfig.height,
                                                 m_StreamConfig.fps);
                if (da == DecoderAvailability::None) {
                    emitLaunchWarning(tr("This PC's GPU doesn't support PyroWave Main10 decoding for HDR streaming."));
                    m_SupportedVideoFormats.removeByMask(VIDEO_FORMAT_PYROWAVE_MAIN10);
                }
            }
            if (m_SupportedVideoFormats.maskByServerCodecModes(hostCodecModes & SCM_AV1_MAIN10)) {
                auto da = getDecoderAvailability(testWindow,
                                                 m_Preferences->videoDecoderSelection,
                                                 VIDEO_FORMAT_AV1_MAIN10,
                                                 m_StreamConfig.width,
                                                 m_StreamConfig.height,
                                                 m_StreamConfig.fps);
                if (da == DecoderAvailability::None) {
                    emitLaunchWarning(tr("This PC's GPU doesn't support AV1 Main10 decoding for HDR streaming."));
                    m_SupportedVideoFormats.removeByMask(VIDEO_FORMAT_AV1_MAIN10);
                }
                else if (da == DecoderAvailability::Software &&
                           m_Preferences->videoDecoderSelection != StreamingPreferences::VDS_FORCE_SOFTWARE &&
                           !displayedHdrSoftwareDecodeWarning) {
                    emitLaunchWarning(tr("Using software decoding due to your selection to force HDR without GPU support. This may cause poor streaming performance."));
                    displayedHdrSoftwareDecodeWarning = true;
                }
            }
            if (m_SupportedVideoFormats.maskByServerCodecModes(hostCodecModes & SCM_HEVC_MAIN10)) {
                auto da = getDecoderAvailability(testWindow,
                                                 m_Preferences->videoDecoderSelection,
                                                 VIDEO_FORMAT_H265_MAIN10,
                                                 m_StreamConfig.width,
                                                 m_StreamConfig.height,
                                                 m_StreamConfig.fps);
                if (da == DecoderAvailability::None) {
                    emitLaunchWarning(tr("This PC's GPU doesn't support HEVC Main10 decoding for HDR streaming."));
                    m_SupportedVideoFormats.removeByMask(VIDEO_FORMAT_H265_MAIN10);
                }
                else if (da == DecoderAvailability::Software &&
                         m_Preferences->videoDecoderSelection != StreamingPreferences::VDS_FORCE_SOFTWARE &&
                         !displayedHdrSoftwareDecodeWarning) {
                    emitLaunchWarning(tr("Using software decoding due to your selection to force HDR without GPU support. This may cause poor streaming performance."));
                    displayedHdrSoftwareDecodeWarning = true;
                }
            }
        }

        // Check for compatibility between server and client codecs
        if ((m_SupportedVideoFormats & VIDEO_FORMAT_MASK_10BIT) && // Ignore this check if we already failed one above
            !(m_SupportedVideoFormats.maskByServerCodecModes(hostCodecModes) & VIDEO_FORMAT_MASK_10BIT)) {
            emitLaunchWarning(tr("Your host PC and client PC don't support the same HDR video codecs."));
            m_SupportedVideoFormats.removeByMask(VIDEO_FORMAT_MASK_10BIT);
        }
    }

    if (m_Preferences->enableYUV444) {
        if (!(hostCodecModes & SCM_MASK_YUV444)) {
            emitLaunchWarning(tr("Your host PC doesn't support YUV 4:4:4 streaming."));
            m_SupportedVideoFormats.removeByMask(VIDEO_FORMAT_MASK_YUV444);
        }
        else {
            m_SupportedVideoFormats.removeByMask(~m_SupportedVideoFormats.maskByServerCodecModes(hostCodecModes));

            if (!m_SupportedVideoFormats.isEmpty() &&
                !(m_SupportedVideoFormats.front() & VIDEO_FORMAT_MASK_YUV444)) {
                emitLaunchWarning(tr("Your host PC doesn't support YUV 4:4:4 streaming for selected video codec."));
            }
            else if (m_Preferences->videoDecoderSelection != StreamingPreferences::VDS_FORCE_SOFTWARE) {
                while (!m_SupportedVideoFormats.isEmpty() &&
                       (m_SupportedVideoFormats.front() & VIDEO_FORMAT_MASK_YUV444) &&
                       getDecoderAvailability(testWindow,
                                              m_Preferences->videoDecoderSelection,
                                              m_SupportedVideoFormats.front(),
                                              m_StreamConfig.width,
                                              m_StreamConfig.height,
                                              m_StreamConfig.fps) != DecoderAvailability::Hardware) {
                    if (m_Preferences->videoDecoderSelection == StreamingPreferences::VDS_FORCE_HARDWARE) {
                        m_SupportedVideoFormats.removeFirst();
                    }
                    else {
                        emitLaunchWarning(tr("Using software decoding due to your selection to force YUV 4:4:4 without GPU support. This may cause poor streaming performance."));
                        break;
                    }
                }
                if (!m_SupportedVideoFormats.isEmpty() &&
                    !(m_SupportedVideoFormats.front() & VIDEO_FORMAT_MASK_YUV444)) {
                    emitLaunchWarning(tr("This PC's GPU doesn't support YUV 4:4:4 decoding for selected video codec."));
                }
            }
        }
    }

    if (m_StreamConfig.width >= 3840) {
        // Only allow 4K on GFE 3.x+
        if (hostGfeVersion.isEmpty() || hostGfeVersion.startsWith("2.")) {
            emitLaunchWarning(tr("GeForce Experience 3.0 or higher is required for 4K streaming."));

            m_StreamConfig.width = 1920;
            m_StreamConfig.height = 1080;
            refreshSessionBitrate("GFE 4K limit");  // §RES-BITRATE
        }
    }

    SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION, "[VIPLE-DIAG] session::initialize M4 before testAudio");
    // Test if audio works at the specified audio configuration
    bool audioTestPassed = testAudio(m_StreamConfig.audioConfiguration);
    SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION, "[VIPLE-DIAG] session::initialize M5 after testAudio passed=%d", (int)audioTestPassed);

    // Gracefully degrade to stereo if surround sound doesn't work
    if (!audioTestPassed && CHANNEL_COUNT_FROM_AUDIO_CONFIGURATION(m_StreamConfig.audioConfiguration) > 2) {
        audioTestPassed = testAudio(AUDIO_CONFIGURATION_STEREO);
        if (audioTestPassed) {
            m_StreamConfig.audioConfiguration = AUDIO_CONFIGURATION_STEREO;
            emitLaunchWarning(tr("Your selected surround sound setting is not supported by the current audio device."));
        }
    }

    // If nothing worked, warn the user that audio will not work
    if (!audioTestPassed) {
        emitLaunchWarning(tr("Failed to open audio device. Audio will be unavailable during this session."));
    }

    // §HID-PROBE：每場開始前重測一次（正常機器 ~ms）：Puck 若在上一場串流中才卡死，
    // 啟動時的快照是「OK」，不重測就會在下面的 getUnmappedGamepads 卡死主執行緒；
    // 反過來使用者重插後也不必重啟程式。有無回應裝置 → 這場手把與 SC-HID 都停用，
    // 用 launch warning 提醒（GUI 與 CLI stream 都走這裡；受 configurationWarnings 偏好控制）。
    HidProbe::refresh();
    if (HidProbe::anyUnresponsive()) {
        emitLaunchWarning(tr("A HID device is not responding (%1). Gamepad input and Steam Controller passthrough are disabled for this session. Unplug and replug the device, then start the stream again.").arg(HidProbe::describeUnresponsive()));
    }
    // Check for unmapped gamepads
    else if (!SdlInputHandler::getUnmappedGamepads().isEmpty()) {
        emitLaunchWarning(tr("An attached gamepad has no mapping and won't be usable. Visit the Moonlight help to resolve this."));
    }

    // If we removed all codecs with the checks above, use H.264 as the codec of last resort.
    if (m_SupportedVideoFormats.empty()) {
        // §CODEC-LOG：清單被上面的檢查拿光了（指定與否都留一行，這條路平常不會走到）
        SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION,
                    "[VIPLE-CODEC] no video format left after the host and decoder checks (requested %s); using H.264 as the last resort",
                    CodecRequest::familyName(requestedCodecFamily(m_Preferences->videoCodecConfig)));
        m_SupportedVideoFormats.append(VIDEO_FORMAT_H264);
    }

    // NVENC will fail to initialize when any dimension exceeds 4096 using:
    // - H.264 on all versions of NVENC
    // - HEVC prior to Pascal
    //
    // However, if we aren't using Nvidia hosting software, don't assume anything about
    // encoding capabilities by using HEVC Main 10 support. It will likely be wrong.
    if ((m_StreamConfig.width > 4096 || m_StreamConfig.height > 4096) && hostIsNvidia) {
        // Pascal added support for 8K HEVC encoding support. Maxwell 2 could encode HEVC but only up to 4K.
        // We can't directly identify Pascal, but we can look for HEVC Main10 which was added in the same generation.
        if (hostMaxLumaPixelsHevc == 0 || !(hostCodecModes & SCM_HEVC_MAIN10)) {
            emit displayLaunchError(tr("Your host PC's GPU doesn't support streaming video resolutions over 4K."));
            return false;
        }
        else if ((m_SupportedVideoFormats & ~VIDEO_FORMAT_MASK_H264) == 0) {
            emit displayLaunchError(tr("Video resolutions over 4K are not supported by the H.264 codec."));
            return false;
        }
    }

    if (m_Preferences->videoDecoderSelection == StreamingPreferences::VDS_FORCE_HARDWARE &&
            !(m_SupportedVideoFormats & VIDEO_FORMAT_MASK_10BIT) && // HDR was already checked for hardware decode support above
            getDecoderAvailability(testWindow,
                                   m_Preferences->videoDecoderSelection,
                                   m_SupportedVideoFormats.front(),
                                   m_StreamConfig.width,
                                   m_StreamConfig.height,
                                   m_StreamConfig.fps) != DecoderAvailability::Hardware) {
        if (m_Preferences->videoCodecConfig == StreamingPreferences::VCC_AUTO) {
            emit displayLaunchError(tr("Your selection to force hardware decoding cannot be satisfied due to missing hardware decoding support on this PC's GPU."));
        }
        else {
            emit displayLaunchError(tr("Your codec selection and force hardware decoding setting are not compatible. This PC's GPU lacks support for decoding your chosen codec."));
        }

        // Fail the launch, because we won't manage to get a decoder for the actual stream
        return false;
    }

    return true;
}


// §REVIEW-1119：std::fill 寫完沒人再讀，最佳化可以整段刪掉。空字串的 data() 可能指到靜態結尾字元，不能寫。
// §REVIEW-1119：QByteArray 解構不會把內容清成 0。空的 data() 可能指到共用的結尾，不能寫。
static void wipeQByteArray(QByteArray& b)
{
    if (b.size() > 0) {
#if defined(_WIN32)
        SecureZeroMemory(b.data(), static_cast<size_t>(b.size()));
#elif defined(__linux__) && !defined(__ANDROID__)
        explicit_bzero(b.data(), static_cast<size_t>(b.size()));
#else
        volatile char* p = b.data();
        for (int i = 0; i < b.size(); ++i) {
            p[i] = 0;
        }
#endif
    }
    b.clear();
}

static void sendVrHotspotStateIfAny(FrameHotspot& hotspot);  // §HOTSPOT-ADAPT 第 3 步，定義在 readVrHotspotCreds 前面

static void wipeStdString(std::string& s)
{
    if (!s.empty()) {
#if defined(_WIN32)
        SecureZeroMemory(s.data(), s.size());
#elif defined(__linux__) && !defined(__ANDROID__)
        explicit_bzero(s.data(), s.size());
#else
        // macOS 沒有 explicit_bzero：透過 volatile 指標寫，編譯器不能省略
        volatile char* p = s.data();
        for (size_t i = 0; i < s.size(); i++) {
            p[i] = 0;
        }
#endif
    }
    s.clear();
}

// §REVIEW-1119：主迴圈結束後，clVrMessage、adaptive trigger、XR pad 的 SDL_malloc 不會再被釋放。
// §REVIEW-1215 R057：這些 SDL_USEREVENT 都屬於剛結束的場次（barrier、XR 輸入與結束、連線狀態、選檔、
// 解碼器 frame ready 等），清理時一律丟棄；不再排回全域 SDL 佇列，免得舊事件污染下一場（例如舊 barrier
// 把新場次的 m_FlushingWindowEventsRef 減成 -1，或舊 XR_ENDED 拆掉新 XR session）。
// producersStillRunning：主迴圈那次排水時控制執行緒還沒停，還在 SDL_PushEvent。不設上限的話對方一直灌，
// 這個迴圈不返回，主執行緒走不到 LiStopConnection。LiStopConnection 已 join 那些執行緒之後再排的那次
// 傳 false，佇列是有限的，要排完才不會漏掉最後一批配置的 payload。
static void freeQueuedUserPayloads(bool producersStillRunning)
{
    SDL_Event pending[64];
    int n = 0;
    int batches = 0;
    while ((n = SDL_PeepEvents(pending, SDL_arraysize(pending), SDL_GETEVENT,
                               SDL_USEREVENT, SDL_USEREVENT)) > 0) {
        for (int i = 0; i < n; i++) {
            if (pending[i].user.code == SDL_CODE_VR_MESSAGE ||
                    pending[i].user.code == SDL_CODE_GAMECONTROLLER_SET_ADAPTIVE_TRIGGERS ||
                    pending[i].user.code == SDL_CODE_CLIENT_CURSOR) {
                if (pending[i].user.code == SDL_CODE_VR_MESSAGE) {
                    s_VrMsgQueued.fetch_sub(1, std::memory_order_relaxed);
                }
                if (pending[i].user.code == SDL_CODE_CLIENT_CURSOR) {
                    s_ClientCursorQueued.fetch_sub(1, std::memory_order_relaxed);
                }
                SDL_free(pending[i].user.data2);
            }
            else if (pending[i].user.code == SDL_CODE_XR_PAD) {
                SDL_free(pending[i].user.data1);
            }
        }
        if (producersStillRunning && ++batches >= 16) {
            break;
        }
    }
}

// §STREAM-ID：12 字，字元集不含 0／O／1／I。32 個符號，bounded(32) 沒有餘數偏差。
// 每次 startConnectionAsync 產生一次，不寫進設定、不含身分。
static bool vipleStreamIdChar(QChar c)
{
    const ushort u = c.unicode();
    if (u >= '2' && u <= '9') {
        return true;
    }
    return u >= 'A' && u <= 'Z' && u != 'I' && u != 'O';
}

static QString makeVipleStreamId()
{
    static const char alphabet[] = "ABCDEFGHJKLMNPQRSTUVWXYZ23456789";
    QString id;
    id.reserve(12);
    QRandomGenerator *rng = QRandomGenerator::system();
    for (int i = 0; i < 12; ++i) {
        id.append(QLatin1Char(alphabet[rng->bounded(32)]));
    }
    return id;
}

static QByteArray vipleStreamIdForLog(const QString &id)
{
    if (id.size() != 12) {
        return QByteArray("-");
    }
    for (const QChar c : id) {
        if (!vipleStreamIdChar(c)) {
            return QByteArray("-");
        }
    }
    return id.toLatin1();
}

class DeferredSessionCleanupTask : public QRunnable
{
public:
    // §REVIEW-1215 R057：forceServerCancel 給「/launch 已成功但串流視窗建不起來」的路徑用；
    // 這時 m_UnexpectedTermination 還是初始的 true，不強制通知的話 host app 與 ownership 會留到看門狗逾時。
    DeferredSessionCleanupTask(Session* session, bool forceServerCancel = false) :
        m_Session(session),
        m_ForceServerCancel(forceServerCancel) {}

private:
    virtual ~DeferredSessionCleanupTask() override
    {
        // Allow another session to start now that we're cleaned up
        Session::s_ActiveSession = nullptr;
        Session::s_ActiveSessionSemaphore.release();

        // Notify that the session is ready to be cleaned up
        emit m_Session->readyForDeletion();
    }

    void run() override
    {
        // §M.1.f fix (2026-05-14) — split the original `shouldQuit` into two
        // independent concerns:
        //   (a) shouldNotifyServerCancel — does the client need to tell the
        //       server "stream is over" via HTTP /cancel?  Yes whenever this
        //       was a graceful exit (quit key combo, window close, etc),
        //       regardless of whether the client app itself is going to
        //       quit afterwards.  Sending /cancel triggers server-side
        //       proc.terminate() / proc.detach() which clears _owner_uuid,
        //       allowing other paired devices to /launch.  Without it the
        //       §M.1 ownership guard keeps rejecting the next client with
        //       "Server in use by another paired device" 503.
        //   (b) shouldQuitClientApp — does *this* moonlight-qt process exit
        //       after the stream ends?  Controlled by the `quitAppAfter`
        //       preference (default false).  Unchanged behaviour.
        //
        // Pre-fix code coupled these two concerns under one boolean, so
        // when a user pressed the quit key combo with quitAppAfter=false
        // (the default), /cancel was never sent and ownership stayed stuck
        // on the host.
        bool shouldNotifyServerCancel = m_ForceServerCancel || !m_Session->m_UnexpectedTermination;
        bool shouldQuitClientApp =
                !m_Session->m_UnexpectedTermination &&
                m_Session->m_Preferences->quitAppAfter;

        // Notify the UI (we'll emit sessionFinished later, after /cancel
        // round-trip, when we go through the quit-client-app path)
        if (shouldQuitClientApp) {
            emit m_Session->quitStarting();
        }
        else {
            emit m_Session->sessionFinished(m_Session->m_PortTestResults);
        }

        // The video decoder must already be destroyed, since it could
        // try to interact with APIs that can only be called between
        // LiStartConnection() and LiStopConnection().
        SDL_assert(m_Session->m_VideoDecoder == nullptr);

        // VipleStream §N — 停 file transfer 之後再 LiStopConnection。stop() 內部
        // 透過 BlockingQueuedConnection 等 worker thread cleanup 完才返回，所以
        // 這邊直接同步 call 即可，不需要再 queue 到別的 thread。
        if (m_Session->m_FileTransferClient) {
            m_Session->m_FileTransferClient->stop();
            m_Session->m_FileTransferClient->deleteLater();
            m_Session->m_FileTransferClient = nullptr;
        }
        // §XFER-IMPACT：傳檔在結束後 30 秒前就收場時也留一行（用已有樣本，after 可能不滿 30 筆）
        m_Session->flushFileTransferImpact();

        // §SC-HID: Stop Steam Controller passthrough before LiStopConnection
        m_Session->m_ScHid.stop();
        m_Session->m_WifiScanBlock.stop();  // §WIFI-SCANBLOCK
        // §FRAME-HOTSPOT-PAUSE 的 resume() 移到 LiStopConnection() 之後（見下方）
        // §VR：tracking 執行緒會呼叫 LiSendVrTracking，必須在 LiStopConnection 之前停
        m_Session->m_VrTracking.stop();
        vrTestHzStop();  // §VR-RATE-HZ（dev，--vr-test-hz）：計時器會呼叫 LiSendVrMessage，同理
        // §VR-GAME-MV：收包執行緒之後不會再交付 MV；sink 先拿掉，環也清掉（下一個場次在 LiStartConnection 前重設）
        LiSetVrGameMvSink(nullptr, nullptr);
        vrgamemv::Ring::instance().reset();
        m_Session->m_Mic.reset();  // §VR-MIC：編碼執行緒會呼叫 LiSendVrMessage，同理
        m_Session->m_InputTestStop = true;  // §LAT-2D（dev）
        if (m_Session->m_InputTestThread.joinable()) {
            m_Session->m_InputTestThread.join();
        }
        TailscalePath::stop();  // §TS-PATH

        // Finish cleanup of the connection state
        LiStopConnection();
        // §STARTUP-SUM：摘要在這裡就組好。下面送 /cancel 最久要 30 秒，這段時間使用者可能已經開了下一場，
        // 它的 initialize() 會把同一份時間軸歸零，等到最後才讀就是讀到下一場的
        const std::string startupSum = StartupSummary::format(StartupSummary::current(), LiGetIdrRequestCount());
        // §REVIEW-1119：主迴圈那次排水時連線執行緒還能再推進帶 SDL_malloc 的事件。
        // LiStopConnection 會等那些執行緒停，這裡再排一次才收得到最後那一批（視窗建立失敗、沒走到主迴圈排水的也靠這次）。
        // 這次執行緒已停，不設上限，避免主迴圈那次為了不被灌住而提早停、漏掉剩下的。
        freeQueuedUserPayloads(false);

        // §FRAME-HOTSPOT-PAUSE：這一場暫停過熱點就還原。§REVIEW-1120 第四輪：放在 LiStopConnection 之後——
        // resume() 可能同步等背景的「再開熱點」（最久約 19 秒），排在前面時 host 會一直對這台送影像。
        // 它只碰 softapmanager 與標記檔；要送 host 的 HOTSPOT_STATE 只由主迴圈送（主迴圈已經停了），不依賴連線
        m_Session->m_FrameHotspot.resume();

        // VipleStream: tear down the relay UDP tunnel. LiStopConnection
        // has already closed all moonlight-common-c sockets so nothing
        // is still sending to 127.0.0.1:47998/48000.
        if (m_Session->m_UdpTunnel) {
            m_Session->m_UdpTunnel->stop();
            m_Session->m_UdpTunnel->wait(3000);
            delete m_Session->m_UdpTunnel;
            m_Session->m_UdpTunnel = nullptr;
        }

        // §M.1.f fix: always notify server of graceful stream end via
        // /cancel — this releases server-side ownership so other paired
        // devices can /launch.  Independent of whether the client app
        // itself is going to quit afterwards.
        if (shouldNotifyServerCancel) {
            NvComputer* computer = m_Session->m_Computer;
            StreamingPreferences* prefs = m_Session->m_Preferences;

            // §REVIEW-1215 R057：清理執行緒讀 relay 狀態與 uuid 時輪詢仍在跑，先讀鎖內複製。
            bool onlineViaRelay = false;
            QString computerUuid;
            {
                QReadLocker computerLock(&computer->lock);
                onlineViaRelay = computer->onlineViaRelay;
                computerUuid = computer->uuid;
            }
            if (onlineViaRelay && prefs &&
                !prefs->relayUrl.isEmpty() && !computerUuid.isEmpty()) {
                // VipleStream: host is only reachable via relay — route /cancel
                // through the relay HTTP proxy. Direct /cancel would hang
                // for the full Qt network timeout.
                SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                            "[VIPLE-NAT] Sending /cancel via relay proxy");
                QString resp = RelayLookup::httpProxy(
                    prefs->relayUrl, prefs->relayPsk,
                    computerUuid,
                    QStringLiteral("/cancel?uniqueid=0123456789ABCDEF"),
                    35000);  // §T59：主機收遊戲與串流最久 30 秒
                if (resp.isEmpty()) {
                    SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION,
                                "[VIPLE-NAT] Relay /cancel returned empty response");
                }
            } else {
                NvHTTP http(computer);
                // Logging is already done inside NvHTTP
                try {
                    http.quitApp();
                } catch (const GfeHttpResponseException&) {
                } catch (const QtNetworkReplyException&) {
                }
            }
        }

        // §STREAM-ID：結束行要在 session-end 上傳讀檔之前寫進 log。沒印過 start 的（連線沒起來）不印。
        if (m_Session->m_VipleStreamStarted) {
            m_Session->m_VipleStreamStarted = false;
            const quint32 sec = (SDL_GetTicks() - m_Session->m_VipleStreamStartTicks) / 1000;
            const QByteArray streamIdLog = vipleStreamIdForLog(m_Session->m_VipleStreamId);
            // §STARTUP-SUM：開場各階段毫秒與整場 IDR 次數。LiStopConnection 之後就組好了（見上面）。
            // 排在 end 前面：logdrop 以 end 行切場次的範圍
            SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                        "[VIPLE-STARTUP-SUM] id=%s %s",
                        streamIdLog.constData(),
                        startupSum.c_str());
            SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                        "[VIPLE-STREAM-ID] end id=%s dur=%u",
                        streamIdLog.constData(),
                        static_cast<unsigned int>(sec));
        }

        // §LOGDROP：清理完成只會進這一次。延遲放在上傳執行緒，這裡睡會拖住下一場串流的 semaphore。
        // 必須排在 sessionFinished 與 quit() 前面：命令列串流收到 sessionFinished 就結束程式，
        // 排在後面的話主執行緒可能已經離開事件迴圈，這次上傳就不會開始。
        LogDrop::autoUpload(QStringLiteral("session-end"));

        if (shouldQuitClientApp) {
            // Session is finished now (the earlier UI emit was quitStarting,
            // emit the actual sessionFinished after the /cancel round-trip)
            emit m_Session->sessionFinished(m_Session->m_PortTestResults);
        }

        // Exit the entire program if requested
        if (m_Session->m_ShouldExit) {
            QCoreApplication::instance()->quit();
        }
    }

    Session* m_Session;
    bool m_ForceServerCancel;
};

// §H.4-AUTO：把「自動（本機螢幕最佳）」換成實際串流值。
//   本機值：一般＝串流視窗所在螢幕的桌面解析度／目前更新率；XR 桌面＝2560x1440，更新率先用
//           本機螢幕的值當暫定，XrContext bring-up 後由 applyXrDesktopAutoFps 換成 runtime 實際值。
//   與 host 取小：host 回報 DisplayModeSwitchable（串流前會把顯示器切到要求模式）時，解析度與
//           更新率都跟它回報的「可切換最高模式」取小；沒有時更新率不夾、解析度交給下面原本的
//           §H.4 clamp（夾到 host 目前模式）。
//   位元率：這裡不算（§RES-BITRATE）。後面還有 host 顯示器 clamp，由 refreshSessionBitrate 依最終值推導。
// 結果只放在 m_StreamConfig.width/height 與 m_OriginalFps，不寫回 m_Preferences（寫回會被 save() 存成使用者設定）。
void Session::resolveAutoDisplayMode()
{
    const bool autoRes = m_Preferences->effectiveAutoResolution();
    const bool autoFps = m_Preferences->effectiveAutoFps();
    if (!autoRes && !autoFps) {
        return;
    }
    if (m_VrRequested) {
        SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                    "[VIPLE-RES] auto display mode skipped: PCVR uses the HMD eye size / refresh");
        return;
    }

    const bool xrDesktop = m_Preferences->displayTarget == StreamingPreferences::DT_XR_DESKTOP;
    const int displayIndex = getStreamDisplayIndex();
    int localW = 0, localH = 0, localHz = 0;
    SDL_DisplayMode dm;
    if (SDL_GetDesktopDisplayMode(displayIndex, &dm) == 0) {
        localW = dm.w;
        localH = dm.h;
        localHz = dm.refresh_rate;
    }
    else {
        SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION,
                    "[VIPLE-RES] auto: SDL_GetDesktopDisplayMode(%d) failed: %s",
                    displayIndex, SDL_GetError());
    }
    // 與設定頁同樣的正規化（有些螢幕回報 59／119 之類的值）
    if (localHz >= 58 && localHz <= 62) {
        localHz = 60;
    }
    else if (localHz >= 28 && localHz <= 32) {
        localHz = 30;
    }
    if (xrDesktop) {
        localW = 2560;
        localH = 1440;
        if (localHz <= 0) {
            localHz = 60;  // 暫定值；XR runtime 量到後會取代
        }
    }

    int hostW = 0, hostH = 0, hostHz = 0;
    // §REVIEW-1215 R057：isNvidiaServerSoftware／displayModeSwitchable 也在鎖下更新，和 displayModes 同一次讀鎖內複製。
    bool hostSwitchable = false;
    QVector<NvDisplayMode> hostModesCopy;  // §REVIEW-1111（第二輪）：鎖內複製再走訪
    {
        QReadLocker computerLock(&m_Computer->lock);
        hostSwitchable = !m_Computer->isNvidiaServerSoftware && m_Computer->displayModeSwitchable;
        if (hostSwitchable) {
            hostModesCopy = m_Computer->displayModes;
        }
    }
    if (hostSwitchable) {
        for (const NvDisplayMode &mode : std::as_const(hostModesCopy)) {
            // §REVIEW-1119：負值已在 nvcomputer 拿掉。細長模式與 1 Hz／上千 Hz 仍會把自動解析度或更新率壓壞。
            if (!usableHostDisplayMode(mode.width, mode.height) ||
                    mode.refreshRate < 20 || mode.refreshRate > 1000) {
                continue;
            }
            const long long area = (long long)mode.width * mode.height;
            // §REVIEW-1215 R057：不修——host 更新率上限取面積最大模式的更新率是刻意保守（applyXrDesktopAutoFps 同）；
            // 改成依串流解析度挑模式會改變送給 host 的 fps，沒有實測。
            if (area > (long long)hostW * hostH || (area == (long long)hostW * hostH && mode.refreshRate > hostHz)) {
                hostW = mode.width;
                hostH = mode.height;
                hostHz = mode.refreshRate;
            }
        }
    }

    int newW = m_Preferences->width;
    int newH = m_Preferences->height;
    int newFps = m_Preferences->fps;
    if (autoRes && localW > 0 && localH > 0) {
        newW = localW;
        newH = localH;
        if (hostW > 0 && hostH > 0 && (long long)newW * newH > (long long)hostW * hostH) {
            newW = hostW;
            newH = hostH;
        }
    }
    if (autoFps && localHz > 0) {
        newFps = localHz;
        if (hostHz > 0 && newFps > hostHz) {
            newFps = hostHz;
        }
    }

    // §RES-BITRATE：結果只放在這一場（m_StreamConfig 與 m_OriginalFps），不寫 m_Preferences——那會被 save() 存成
    // 使用者的設定。碼率這時還沒定案（後面還有 host 顯示器 clamp），由 refreshSessionBitrate 依最終值算。
    m_StreamConfig.width = newW;
    m_StreamConfig.height = newH;
    m_OriginalFps = newFps;

    SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                "[VIPLE-RES] auto display mode: resolution=%s fps=%s local=%dx%d@%d (%s, display %d) "
                "host=%s%dx%d@%d -> stream %dx%d@%d (bitrate decided after the host display clamp: %s)",
                autoRes ? "auto" : "manual", autoFps ? "auto" : "manual",
                localW, localH, localHz, xrDesktop ? "XR desktop" : "desktop mode", displayIndex,
                hostSwitchable ? "switchable max " : "not switchable ", hostW, hostH, hostHz,
                newW, newH, newFps,
                m_BitrateFollowsDefault ? "follows default" : (m_Preferences->bitrateFromCli ? "--bitrate" : "user setting"));
}

// §H.4-AUTO：XR 桌面自動更新率。XrContext 在 startConnectionAsync（/launch 之前）才 bring-up，
// 所以更新率要在這裡、/launch 之前才換成 runtime 實際值。
// §FLAT-SYNTH（2026-12-27）：頭盔場次（FlatMv::planned()）連手動幀率也量，用 planHeadsetFps 重算；
// 補不了就設回完整幀率再放棄。非補幀的自動流程行為不變。
void Session::applyXrDesktopAutoFps()
{
#ifdef HAVE_OPENXR
    if (m_Preferences->displayTarget != StreamingPreferences::DT_XR_DESKTOP || m_VrRequested) {
        return;
    }
    const bool headsetPlan = FlatMv::planned();
    if (!headsetPlan && (!m_Preferences->effectiveAutoFps() || m_XrContext == nullptr)) {
        return;
    }
    if (headsetPlan) {
        int hostHz = 0;
        // §REVIEW-1215 R057：同 resolveAutoDisplayMode，能力旗標與 displayModes 一起在讀鎖內複製。
        bool hostSwitchable = false;
        QVector<NvDisplayMode> hostModesCopy;  // §REVIEW-1111（第二輪）：鎖內複製再走訪
        {
            QReadLocker computerLock(&m_Computer->lock);
            hostSwitchable = !m_Computer->isNvidiaServerSoftware && m_Computer->displayModeSwitchable;
            if (hostSwitchable) {
                hostModesCopy = m_Computer->displayModes;
            }
        }
        if (hostSwitchable) {
            int hostW = 0, hostH = 0;
            for (const NvDisplayMode &mode : std::as_const(hostModesCopy)) {
                // §REVIEW-1119：同 resolveAutoDisplayMode，不採用細長模式與不合理的更新率。
                if (!usableHostDisplayMode(mode.width, mode.height) ||
                        mode.refreshRate < 20 || mode.refreshRate > 1000) {
                    continue;
                }
                const long long area = (long long)mode.width * mode.height;
                if (area > (long long)hostW * hostH || (area == (long long)hostW * hostH && mode.refreshRate > hostHz)) {
                    hostW = mode.width;
                    hostH = mode.height;
                    hostHz = mode.refreshRate;
                }
            }
        }
        const int userFps = m_Preferences->effectiveAutoFps() ? 0 : m_Preferences->fps;
        const bool canMeasure = m_XrContext != nullptr && m_XrContext->video() != nullptr;
        const float measured = canMeasure ? m_XrContext->waitRefreshHz(3000) : 0.0f;
        const FrucSrvTriple::HeadsetPlan plan = FrucSrvTriple::planHeadsetFps(measured, hostHz, userFps);
        char userText[32];
        if (userFps > 0) {
            snprintf(userText, sizeof(userText), "%d", userFps);
        }
        else {
            snprintf(userText, sizeof(userText), "auto");
        }
        SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                    "[VIPLE-FLAT-SYNTH] plan: panel %.2f Hz, host max %d, user %s -> host %d fps, full %d (interpolate=%d)",
                    (double)measured, hostHz, userText, plan.hostFps, plan.fullFps, plan.interpolate ? 1 : 0);
        if (plan.interpolate) {
            m_OriginalFps = plan.fullFps;
            m_StreamConfig.fps = plan.hostFps;
            m_BitrateFruc = true;
            m_StreamConfig.clientRefreshRateX100 = FrucPresentPace::captureFpsX100(measured, 2, plan.hostFps);
            refreshSessionBitrate("XR desktop auto fps");
        }
        else {
            // 不成立：先把畫面幀率設成完整幀率，再放棄補幀（dropInterpolation 會把 m_StreamConfig.fps 設成它）
            if (plan.fullFps > 0) {
                m_OriginalFps = plan.fullFps;
            }
            bool notify = true;
            auto why = FrucSession::Reason::HeadsetDesktop;
            if (measured > 0.0f) {
                const int panel = static_cast<int>(std::lround(measured));
                const int half = panel / 2;
                const bool panelOk = (panel % 2) == 0 && half >= 45;
                if (panelOk && hostHz > 0 && hostHz < half) {
                    why = FrucSession::Reason::HostDisplaySlow;  // 頭盔沒問題，不要叫使用者去改頭盔的更新率
                }
                else if (panelOk && userFps > 0 && userFps < half) {
                    notify = false;  // 手動幀率太低，不是頭盔面板的問題
                }
            }
            if (!canMeasure) {
                SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION,
                            "[VIPLE-FLAT-SYNTH] cannot measure the headset panel (xr=%s video=%s) - receiving the full frame rate",
                            m_XrContext != nullptr ? "ok" : "missing",
                            m_XrContext != nullptr && m_XrContext->video() != nullptr ? "ok" : "missing");
            }
            else if (!(measured > 0.0f)) {
                SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION,
                            "[VIPLE-FLAT-SYNTH] headset panel refresh rate unknown - receiving the full frame rate");
            }
            dropInterpolation(why, notify);
        }
        return;
    }
    const float measured = m_XrContext->waitRefreshHz(3000);
    int fps = static_cast<int>(std::lround(measured));
    if (fps <= 0) {
        SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION,
                    "[VIPLE-RES] auto fps (XR desktop): runtime refresh unknown - keeping %d fps", m_StreamConfig.fps);
        return;
    }
    int hostHz = 0;
    // §REVIEW-1215 R057：同 resolveAutoDisplayMode，能力旗標與 displayModes 一起在讀鎖內複製。
    bool hostSwitchable = false;
    QVector<NvDisplayMode> hostModesCopy;  // §REVIEW-1111（第二輪）：鎖內複製再走訪
    {
        QReadLocker computerLock(&m_Computer->lock);
        hostSwitchable = !m_Computer->isNvidiaServerSoftware && m_Computer->displayModeSwitchable;
        if (hostSwitchable) {
            hostModesCopy = m_Computer->displayModes;
        }
    }
    if (hostSwitchable) {
        int hostW = 0, hostH = 0;
        for (const NvDisplayMode &mode : std::as_const(hostModesCopy)) {
            // §REVIEW-1119：同 resolveAutoDisplayMode，不採用細長模式與不合理的更新率。
            if (!usableHostDisplayMode(mode.width, mode.height) ||
                    mode.refreshRate < 20 || mode.refreshRate > 1000) {
                continue;
            }
            const long long area = (long long)mode.width * mode.height;
            if (area > (long long)hostW * hostH || (area == (long long)hostW * hostH && mode.refreshRate > hostHz)) {
                hostW = mode.width;
                hostH = mode.height;
                hostHz = mode.refreshRate;
            }
        }
        if (hostHz > 0 && fps > hostHz) {
            fps = hostHz;
        }
    }
    if (fps == m_StreamConfig.fps) {
        SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                    "[VIPLE-RES] auto fps (XR desktop): runtime %.2f Hz -> %d fps (unchanged)", (double)measured, fps);
        return;
    }
    // §RES-BITRATE：只改這一場的值，不寫 m_Preferences；碼率由 refreshSessionBitrate 依新的 fps 推導
    const int oldFps = m_StreamConfig.fps;
    m_StreamConfig.fps = fps;
    m_OriginalFps = fps;
    char hostDesc[48];
    if (hostHz > 0) {
        SDL_snprintf(hostDesc, sizeof(hostDesc), "host max %d Hz", hostHz);
    }
    else {
        SDL_strlcpy(hostDesc, "host not switchable", sizeof(hostDesc));  // 不印「0 Hz」：那不是 host 回報的值
    }
    SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                "[VIPLE-RES] auto fps (XR desktop): runtime %.2f Hz, %s -> stream %dx%d@%d (was %d)",
                (double)measured, hostDesc, m_StreamConfig.width, m_StreamConfig.height, fps, oldFps);
    refreshSessionBitrate("XR desktop auto fps");
#endif
}

// §RES-BITRATE：開場判定一次「碼率跟著預設值」。以 autoAdjustBitrate 旗標為準（拖滑桿→false、按「使用預設值」→true），
// 不再用「目前值＝某組寬高／fps 的預設值」去猜——三個改寫點各比各的，中間有一步沒重算就永遠對不上。
// 保守處理：旗標是 true、但存的碼率不是「偏好組合」的預設值（StreamingPreferences::bitrateLooksDefault，
// 和設定頁「使用預設值」按鈕的顯示條件相同）時，當成使用者的值保留，不蓋掉。
// §RES-BITRATE（第二輪審查 C06）：原本拿常見解析度 × 更新率 × 4:4:4 × 補幀、加上所有螢幕的桌面模式去比（約 2000 組），
// 預設值都是 1000 kbps 的整數倍，5～85 Mbps 每個 5 Mbps 的整數幾乎全中，舊版 CLI 存進來的 30000／50000 會被蓋掉，
// 設定頁卻還顯示 50 Mbps 與「使用預設值」按鈕。改成只比一組：按鈕看得到的時候，串流一定用存的值。
// 舊版場次寫回造成的不一致（例如 2560x1440@144 配 40000）也照存的值送（2.0.257 本來就是這樣），按一下「使用預設值」就回來。
void Session::decideBitrateFollowsDefault()
{
    m_BitrateFollowsDefault = false;
    if (m_Preferences->bitrateFromCli) {
        return;  // --bitrate：原樣
    }
    if (m_Preferences->bitrateDefaultFromCli) {
        m_BitrateFollowsDefault = true;  // CLI 改了解析度／fps 而沒帶 --bitrate：照舊跟著預設值
        return;
    }
    if (!m_Preferences->autoAdjustBitrate) {
        return;  // 使用者拖過滑桿
    }

    const bool looksDefault = m_Preferences->bitrateLooksDefault();
    m_BitrateFollowsDefault = looksDefault;
    if (!looksDefault) {
        // §FLAT-SYNTH：頭盔場次一律兩倍，這裡印的預設也不讀使用者存的三倍
        const int shownDefault = FlatMv::headset()
            ? DefaultBitrate::forSettings(m_Preferences->width, m_Preferences->height, m_Preferences->fps,
                                          m_Preferences->enableYUV444, m_Preferences->enableFrameInterpolation, false)
            : StreamingPreferences::getDefaultBitrate(m_Preferences->width, m_Preferences->height, m_Preferences->fps,
                                                      m_Preferences->enableYUV444,
                                                      m_Preferences->enableFrameInterpolation);
        SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION,
                    "[VIPLE-RES] bitrate: autoAdjustBitrate is on but the stored %d kbps is not the default of the saved mode "
                    "(%dx%d@%d yuv444=%d fruc=%d -> %d kbps) - keeping it as a user setting "
                    "(press \"Use Default\" in settings to follow the default again)",
                    m_Preferences->bitrateKbps, m_Preferences->width, m_Preferences->height, m_Preferences->fps,
                    (int)m_Preferences->enableYUV444, (int)m_Preferences->enableFrameInterpolation,
                    shownDefault);
    }
}

// §RES-BITRATE：碼率＝最終串流參數的函式，不是一路改上來的累積值。
//   PCVR（或 PCVR 晚退回平面）→ VR 段落定下的值，不重算
//   跟著預設值              → 預設(實際串流寬高, 畫面 fps, 這一場是否真的用 4:4:4, 補幀)
//   否則                    → 偏好值（使用者滑桿或 --bitrate），原樣
//   最後，經中繼的 WebSocket 時換成「起跑值＋上限」兩個值（§RELAY-WS-RATE，relaystreamplan.h）
// 畫面 fps＝補幀除 2／3 之前的 m_OriginalFps：getDefaultBitrate 自己會處理補幀。
// 補幀用 m_BitrateFruc（這一場 host 是不是真的送半幀），不讀偏好旗標：§FRUC-444-FULLFPS 時偏好開著補幀，
// host 卻送全幀（第二輪審查 C08）。
void Session::refreshSessionBitrate(const char* why)
{
    const int before = m_StreamConfig.bitrate;
    const char* source;
    int kbps;
    if (m_BitrateVrKbps > 0) {
        kbps = m_BitrateVrKbps;
        source = "VR";
    }
    else if (m_BitrateFollowsDefault) {
        if (FlatMv::headset()) {
            // §FLAT-SYNTH：頭盔場次一律兩倍，不讀使用者存的三倍
            kbps = DefaultBitrate::forSettings(m_StreamConfig.width, m_StreamConfig.height, m_OriginalFps,
                                               m_BitrateYuv444, m_BitrateFruc, false);
        }
        else {
            kbps = StreamingPreferences::getDefaultBitrate(m_StreamConfig.width, m_StreamConfig.height, m_OriginalFps,
                                                           m_BitrateYuv444, m_BitrateFruc);
        }
        source = "default";
    }
    else {
        kbps = m_Preferences->bitrateKbps;
        source = m_Preferences->bitrateFromCli ? "--bitrate" : "user setting";
    }
    const RelayStreamPlan::TunnelBitrate plan = RelayStreamPlan::tunnelBitrate(m_RelayOverWebSocket, kbps);
    m_StreamConfig.bitrate = plan.sdpKbps;
    m_StreamConfig.tunnelMaxBitrateKbps = plan.maxKbps;
    SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                "[VIPLE-RES] bitrate %d -> %d kbps (%s; %dx%d@%d, yuv444=%d fruc=%d, %s%s)", before, plan.sdpKbps, why,
                m_StreamConfig.width, m_StreamConfig.height, m_OriginalFps,
                (int)m_BitrateYuv444, (int)m_BitrateFruc, source,
                plan.maxKbps > 0 ? qPrintable(QString(", relay start, limit %1").arg(plan.maxKbps)) : "");
}

// §FRUC-SESSION：補幀沒有在用時給使用者看的一句話；空字串＝不用講（自己暫停的、頭盔設定頁上本來就看不到補幀）
static QString interpolationNotice(FrucSession::Reason reason)
{
    using FrucSession::Reason;
    switch (reason) {
    case Reason::HostUnsupported:
    case Reason::HostRefused:
        return Session::tr("This host does not support frame interpolation. Receiving the full frame rate instead.");
    case Reason::HostTooOld:
        return Session::tr("This host is too old for frame interpolation. Receiving the full frame rate instead. Update the host to use it.");
    case Reason::Yuv444:
        return Session::tr("Frame interpolation does not work with YUV 4:4:4. Turn off 4:4:4 to use it.");
    case Reason::PyroWave:
        return Session::tr("Frame interpolation does not work with PyroWave. Receiving the full frame rate instead.");
    case Reason::RendererCannot:
    case Reason::InitFailed:
    case Reason::ClientPlatform:
        return Session::tr("Frame interpolation is not available on this device. Receiving the full frame rate instead.");
    case Reason::NoVectors:
    case Reason::VectorsMissing:
        return Session::tr("The host is not sending the data frame interpolation needs. Receiving the full frame rate instead.");
    case Reason::HostBusy:
        return Session::tr("The host is too busy for frame interpolation. Receiving the full frame rate instead.");
    case Reason::WarpTooSlow:
    case Reason::RenderSlow:
        return Session::tr("This device is too slow for frame interpolation. Receiving the full frame rate instead.");
    case Reason::CannotKeepUp:
        return Session::tr("This device cannot keep up. Frame interpolation is off for this session.");
    case Reason::HeadsetDesktop:
        return Session::tr("Frame interpolation needs a headset refresh rate of at least 90 Hz. Receiving the full frame rate instead.");
    case Reason::HostDisplaySlow:
        return Session::tr("The host display refresh rate is too low for frame interpolation. Receiving the full frame rate instead.");
    case Reason::NoReason:
    case Reason::UserPaused:
        break;
    }
    return QString();
}

QByteArray Session::takeInterpolationNotice()
{
    const auto reason = static_cast<FrucSession::Reason>(
        m_InterpolationNotice.exchange(static_cast<int>(FrucSession::Reason::NoReason)));
    const QString text = interpolationNotice(reason);
    if (text.isEmpty()) {
        return QByteArray();
    }
    // 主機的事每一場都一樣，同一台主機每次啟動只講一次。只在主執行緒用
    if (reason == FrucSession::Reason::HostUnsupported || reason == FrucSession::Reason::HostTooOld ||
            reason == FrucSession::Reason::HostRefused) {
        static QSet<QString> s_ToldHosts;
        QString uuid;
        {
            QReadLocker computerLock(&m_Computer->lock);
            uuid = m_Computer->uuid;
        }
        if (s_ToldHosts.contains(uuid)) {
            return QByteArray();
        }
        s_ToldHosts.insert(uuid);
    }
    SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION, "[VIPLE-FRUC] showing the frame interpolation notice (reason=%s)",
                FrucSession::reasonCode(reason));
#ifdef HAVE_OPENXR
    // §FLAT-SYNTH：頭盔上看不到疊層，改用 XR 提示（主迴圈，和既有 showToast 用法一致）
    if (FlatMv::headset() && m_XrContext != nullptr) {
        m_XrContext->showToast(text, 6000);
        return QByteArray();
    }
#endif
    return text.toUtf8();
}

// §FRUC-SESSION：4:4:4、PyroWave、不支援的主機、主機拒絕……補不了的場次一律收完整幀率，不留在半幀又沒有補。
void Session::dropInterpolation(FrucSession::Reason reason, bool notify)
{
    m_StreamConfig.fps = m_OriginalFps;
    m_StreamConfig.clientRefreshRateX100 = 0;  // 照補幀的幀率算的，完整幀率用不到
    m_BitrateFruc = false;  // 主機送完整幀率，預設碼率不砍半
    FlatMv::setPlanned(false);
    if (m_InterpolationDropped) {
        return;
    }
    m_InterpolationDropped = true;
    FlatMv::setDropReason(reason);
    SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                "[VIPLE-FRUC] not interpolating this session (reason=%s): asking the host for the full %d fps",
                FrucSession::reasonCode(reason), m_StreamConfig.fps);
    refreshSessionBitrate("no frame interpolation");
    if (notify) {
        notifyInterpolation(reason);
    }
}

// 向量包裝方式跟編碼有關（server 的 flatFrucSrvCodec：0＝H.264、1＝HEVC、2＝AV1，其他主機會拒絕）
static int flatFrucCodec(int videoFormat)
{
    return (videoFormat & VIDEO_FORMAT_MASK_AV1)  ? 2 :
           (videoFormat & VIDEO_FORMAT_MASK_H265) ? 1 :
           (videoFormat & VIDEO_FORMAT_MASK_H264) ? 0 : 3;
}

void Session::decideViewPhaseLocked()
{
    m_ViewPhaseLocked = false;
#ifdef Q_OS_WIN32
    // Linux 的顯示路徑沒有等垂直同步的那一段，主機調了也沒有用
    if (m_VrRequested || m_Preferences->displayTarget == StreamingPreferences::DT_XR_DESKTOP ||
            !m_Preferences->framePacing || m_Preferences->enableFrameInterpolation || FlatMv::planned()) {
        return;
    }
    SDL_DisplayMode dm;
    const int hz = SDL_GetDesktopDisplayMode(getStreamDisplayIndex(), &dm) == 0 ? dm.refresh_rate : 0;
    m_ViewPhaseLocked = m_Preferences->assumeViewPhaseLocked || viewPhaseFpsWithin1Percent(hz, m_StreamConfig.fps);
    SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION, "[VIPLE-VIEW-PHASE] display %d Hz, stream %d fps: %s", hz, m_StreamConfig.fps,
                m_ViewPhaseLocked ? "asking the host to run its display at twice the rate" : "not one frame per refresh");
#endif
}

QString Session::interpolationLaunchQuery() const
{
    if (!FlatMv::planned()) {
        return QString();
    }
    // §FLAT-SYNTH：頭盔場次一律兩倍（不讀使用者存的三倍）
    const int ratio = FlatMv::headset() ? 2 : FrucSrvTriple::launchRatio(m_OriginalFps, m_StreamConfig.fps);
    return QStringLiteral("&flatFrucSrv=1&flatFrucSrvCodec=%1&flatFrucSrvRatio=%2")
        .arg(flatFrucCodec(m_StreamConfig.supportedVideoFormats))
        .arg(ratio);
}

void Session::applyInterpolationReply(const QString& response)
{
    if (!FlatMv::planned()) {
        return;
    }
    if (NvHTTP::getXmlString(response, "VipleStreamFlatFrucSrv") == QLatin1String("1")) {
        FlatMv::setExpected(true, flatFrucCodec(m_StreamConfig.supportedVideoFormats));
    }
    else {
        // 主機的原因只認得出來的才寫進 log（回應的內容不直接印）
        const QString reported = NvHTTP::getXmlString(response, "VipleStreamFlatFrucSrvReason");
        const char* why = reported.isEmpty() ? "none given" : "unknown";
        for (const char* known : {"disabled", "codec", "capture", "platform", "vr"}) {
            if (reported == QLatin1String(known)) {
                why = known;
            }
        }
        SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                    "[VIPLE-FRUC-SRV] the host did not accept flatFrucSrv (host reason: %s)", why);
        FlatMv::setExpected(false, -1);
        dropInterpolation(FrucSession::Reason::HostRefused);
    }
    // 談定之後的幀率才是主機要送的（被拒時已經改回完整幀率）
    FlatMv::beginHostRatio(m_OriginalFps, m_StreamConfig.fps, FlatMv::planned());
}

void Session::applyFrucDecision(const FlatMv::FrameDecision& decision)
{
    if (decision.requestFps > 0) {
        LiRequestFpsChange(decision.requestFps);
    }
    if (decision.notify != FrucSession::Reason::NoReason) {
        notifyInterpolation(decision.notify);
    }
}

int Session::getStreamDisplayIndex()
{
    int displayIndex = 0;

    if (m_Window != nullptr) {
        displayIndex = SDL_GetWindowDisplayIndex(m_Window);
        SDL_assert(displayIndex >= 0);
    }
    // Create our window on the same display that Qt's UI
    // was being displayed on.
    else {
        Q_ASSERT(m_QtWindow != nullptr);
        if (m_QtWindow != nullptr) {
            QScreen* screen = m_QtWindow->screen();
            if (screen != nullptr) {
                QRect displayRect = screen->geometry();

                SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                            "Qt UI screen is at (%d,%d)",
                            displayRect.x(), displayRect.y());
                for (int i = 0; i < SDL_GetNumVideoDisplays(); i++) {
                    SDL_Rect displayBounds;

                    if (SDL_GetDisplayBounds(i, &displayBounds) == 0) {
                        if (displayBounds.x == displayRect.x() &&
                            displayBounds.y == displayRect.y()) {
                            SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                                        "SDL found matching display %d",
                                        i);
                            displayIndex = i;
                            break;
                        }
                    }
                    else {
                        SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION,
                                    "SDL_GetDisplayBounds(%d) failed: %s",
                                    i, SDL_GetError());
                    }
                }
            }
            else {
                SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION,
                            "Qt window is not associated with a QScreen!");
            }
        }
    }

    return displayIndex;
}

void Session::getWindowDimensions(int& x, int& y,
                                  int& width, int& height)
{
    const int displayIndex = getStreamDisplayIndex();

    SDL_Rect usableBounds;
    if (SDL_GetDisplayUsableBounds(displayIndex, &usableBounds) == 0) {
        // If the stream resolution fits within the usable display area, use it directly
        if (m_StreamConfig.width <= usableBounds.w &&
            m_StreamConfig.height <= usableBounds.h) {
            width = m_StreamConfig.width;
            height = m_StreamConfig.height;
        } else {
            // Otherwise, use 80% of usable bounds and preserve aspect ratio
            SDL_Rect src, dst;
            src.x = src.y = dst.x = dst.y = 0;
            src.w = m_StreamConfig.width;
            src.h = m_StreamConfig.height;

            dst.w = ((int)(usableBounds.w * 0.80f)) & ~0x1;  // even width
            dst.h = ((int)(usableBounds.h * 0.80f)) & ~0x1;  // even height

            StreamUtils::scaleSourceToDestinationSurface(&src, &dst);

            width = dst.w;
            height = dst.h;
        }
    }
    else {
        SDL_LogError(SDL_LOG_CATEGORY_APPLICATION,
                     "SDL_GetDisplayUsableBounds() failed: %s",
                     SDL_GetError());

        width = m_StreamConfig.width;
        height = m_StreamConfig.height;
    }

    x = y = SDL_WINDOWPOS_CENTERED_DISPLAY(displayIndex);
}

// §STALL-MODESET（2026-12-12）：Windows client 主執行緒卡頓的第二條路徑。
// 匿名 log KKYG47WFBH（2.0.417）的停頓堆疊是：
//   SDL3 → ChangeDisplaySettingsExW →（同步回呼）→ EnumDisplayDevicesW／DXGI GetDisplayModeList
// 那一次停了 1313 ms，恢復時 queuedInput=1、那一筆輸入等了 1219 ms；同機的 DPT3PCR9VF 另一次
// 203 ms 也是「SDL_WaitEventTimeout 回報 waited=0」＝時間花在事件處理而不是等待。也就是說：
// 串流中收到顯示器相關的視窗事件時，主執行緒在換顯示模式，而換模式會同步回呼、重新列舉監視器
// 與更新率，鍵鼠在這段期間完全進不來。
//
// 這裡的作法：
//   1. 顯示裝置與模式列舉搬到背景執行緒（只用 Win32 API）並快取，主執行緒只讀數字。
//      SDL video 的 API 一律留在主執行緒（SDL 規定只能在建立 video 子系統的執行緒呼叫），
//      所以快取只存「寬、高、Hz」，真正要套用前才用 SDL 自己的模式清單核對一次。
//   2. 換模式（SDL_SetWindowDisplayMode → ChangeDisplaySettingsExW）不在事件處理裡做，改成
//      記下目標，等主迴圈裡「沒有鍵鼠在排隊、而且安靜 400 ms」才做。目標與目前模式相同就完全
//      不做——一次換模式會引發 WM_DISPLAYCHANGE，SDL 又發出視窗事件，很容易變成回授迴圈。
//   3. 真的換了模式時量耗時，超過 50 ms 印一行警告，之後的匿名 log 就有現場數字。
namespace {

bool s_PendingModeApply = false;
DisplayModePolicy::Mode s_PendingModeWanted;
Uint32 s_PendingModeSinceMs = 0;
Uint32 s_LastInputEventMs = 0;
DisplayModePolicy::ModeSetGate s_ModeSetGate;
bool s_ModeSnapshotMismatchLogged = false;
bool s_ModeApplyUnavailableLogged = false;

const char* modeSetReasonName(DisplayModePolicy::Reason reason)
{
    switch (reason) {
    case DisplayModePolicy::Reason::DesktopResolution: return "desktop-resolution";
    case DisplayModePolicy::Reason::VideoResolution: return "video-resolution";
    case DisplayModePolicy::Reason::Fallback: return "fallback-desktop";
    case DisplayModePolicy::Reason::None: break;
    }
    return "none";
}

// SDL 自己的模式清單裡找同一個（寬、高、Hz）。SDL 會快取整份清單，實測 37 個模式全走一遍 0.01 ms。
bool sdlFindDisplayMode(int displayIndex, const DisplayModePolicy::Mode& want, SDL_DisplayMode* out)
{
    if (displayIndex < 0) {
        return false;
    }
    const int count = SDL_GetNumDisplayModes(displayIndex);
    for (int i = 0; i < count; i++) {
        SDL_DisplayMode mode;
        if (SDL_GetDisplayMode(displayIndex, i, &mode) != 0) {
            continue;
        }
        if (mode.w == want.width && mode.h == want.height && mode.refresh_rate == want.refreshHz) {
            if (out != nullptr) {
                *out = mode;
            }
            return true;
        }
    }
    return false;
}

#ifdef Q_OS_WIN32
// 背景列舉執行緒：主執行緒只丟視窗與 display index 進來，慢的 Win32 呼叫都在這裡。
// Win32 的顯示列舉沒有「只能在建立它的執行緒呼叫」的限制（SDL 有），所以搬得動。
class DisplayModeProbeWorker {
public:
    struct Snapshot {
        bool ready = false;
        int displayIndex = -1;
        DisplayModePolicy::Mode desktop;
        std::vector<DisplayModePolicy::Mode> modes;
    };

    static DisplayModeProbeWorker& instance()
    {
        // 第一次用到才建執行緒；解構時 join（等最後一次列舉做完）
        static DisplayModeProbeWorker worker;
        return worker;
    }

    ~DisplayModeProbeWorker()
    {
        {
            std::lock_guard<std::mutex> lk(m_Lock);
            m_Quit = true;
        }
        m_Cv.notify_all();
        if (m_Thread.joinable()) {
            m_Thread.join();
        }
    }

    /// 主執行緒：請背景重探一次。連續呼叫會合併（只留最後一個視窗／display index）。
    void request(HWND window, int displayIndex)
    {
        bool start = false;
        {
            std::lock_guard<std::mutex> lk(m_Lock);
            m_PendingWindow = window;
            m_PendingDisplayIndex = displayIndex;
            m_HasPending = true;
            start = !m_Thread.joinable();
        }
        if (start) {
            m_Thread = std::thread(&DisplayModeProbeWorker::run, this);
        }
        m_Cv.notify_all();
    }

    /// 主執行緒：讀最近一次完成的快照（只接受同一個 display index）。
    bool read(int displayIndex, DisplayModePolicy::Mode* desktop,
              std::vector<DisplayModePolicy::Mode>* modes)
    {
        std::lock_guard<std::mutex> lk(m_Lock);
        if (!m_Snapshot.ready || m_Snapshot.displayIndex != displayIndex) {
            return false;
        }
        *desktop = m_Snapshot.desktop;
        if (modes != nullptr) {
            *modes = m_Snapshot.modes;
        }
        return true;
    }

private:
    void run()
    {
        for (;;) {
            HWND window = nullptr;
            int displayIndex = -1;
            {
                std::unique_lock<std::mutex> lk(m_Lock);
                m_Cv.wait(lk, [this] { return m_Quit || m_HasPending; });
                if (m_Quit) {
                    return;
                }
                window = m_PendingWindow;
                displayIndex = m_PendingDisplayIndex;
                m_HasPending = false;
            }

            Snapshot snap;
            snap.displayIndex = displayIndex;
            probe(window, &snap);

            {
                std::lock_guard<std::mutex> lk(m_Lock);
                if (m_Quit) {
                    return;
                }
                m_Snapshot = std::move(snap);
            }
        }
    }

    // 慢的都在這裡：MonitorFromWindow／GetMonitorInfoW／EnumDisplaySettingsExW 各一次（清單是上百次）
    static void probe(HWND window, Snapshot* snap)
    {
        HMONITOR monitor = MonitorFromWindow(window, MONITOR_DEFAULTTONEAREST);
        MONITORINFOEXW info;
        memset(&info, 0, sizeof(info));
        info.cbSize = sizeof(info);
        if (monitor == nullptr || !GetMonitorInfoW(monitor, &info)) {
            return;   // ready 保持 false：主執行緒照舊用 SDL 的列舉
        }

        DEVMODEW current;
        memset(&current, 0, sizeof(current));
        current.dmSize = sizeof(current);
        if (EnumDisplaySettingsExW(info.szDevice, ENUM_CURRENT_SETTINGS, &current, 0)) {
            snap->desktop.width = (int)current.dmPelsWidth;
            snap->desktop.height = (int)current.dmPelsHeight;
            snap->desktop.refreshHz = (int)current.dmDisplayFrequency;
        }

        std::vector<DisplayModePolicy::Mode> modes;
        for (DWORD i = 0; i < 4096; i++) {
            DEVMODEW mode;
            memset(&mode, 0, sizeof(mode));
            mode.dmSize = sizeof(mode);
            if (!EnumDisplaySettingsExW(info.szDevice, i, &mode, 0)) {
                break;
            }
            if (mode.dmBitsPerPel != 32) {
                continue;   // 與 SDL 的清單一致（只列 32-bit）
            }
            int hz = (int)mode.dmDisplayFrequency;
            if (hz <= 1) {
                hz = 60;    // DEVMODE 的 0／1 是「硬體預設」
            }
            DisplayModePolicy::Mode entry;
            entry.width = (int)mode.dmPelsWidth;
            entry.height = (int)mode.dmPelsHeight;
            entry.refreshHz = hz;
            modes.push_back(entry);
        }
        snap->modes = std::move(modes);
        snap->ready = true;
    }

    std::mutex m_Lock;
    std::condition_variable m_Cv;
    std::thread m_Thread;
    bool m_Quit = false;
    bool m_HasPending = false;
    HWND m_PendingWindow = nullptr;
    int m_PendingDisplayIndex = -1;
    Snapshot m_Snapshot;
};

/// 主執行緒：請背景重探（視窗或 display index 有變化時呼叫；連續呼叫會合併）
void requestDisplayModeProbe(SDL_Window* window, int displayIndex)
{
    if (window == nullptr) {
        return;
    }
    SDL_SysWMinfo info;
    SDL_VERSION(&info.version);
    if (!SDL_GetWindowWMInfo(window, &info)) {
        return;
    }
    DisplayModeProbeWorker::instance().request(info.info.win.window, displayIndex);
}

/// 主執行緒：讀快取。沒有可用快照就回 false，呼叫端照舊用 SDL 的列舉。
bool readDisplayModeSnapshot(int displayIndex, DisplayModePolicy::Mode* desktop,
                             std::vector<DisplayModePolicy::Mode>* modes)
{
    return DisplayModeProbeWorker::instance().read(displayIndex, desktop, modes);
}
#else
void requestDisplayModeProbe(SDL_Window* window, int displayIndex)
{
    Q_UNUSED(window);
    Q_UNUSED(displayIndex);
}

bool readDisplayModeSnapshot(int displayIndex, DisplayModePolicy::Mode* desktop,
                             std::vector<DisplayModePolicy::Mode>* modes)
{
    Q_UNUSED(displayIndex);
    Q_UNUSED(desktop);
    Q_UNUSED(modes);
    return false;
}
#endif

/// 主執行緒：算出「進全螢幕時該用哪個模式」。有快取就只讀數字，沒有才用 SDL 的列舉。
bool resolveDesiredWindowDisplayMode(SDL_Window* window, int videoW, int videoH, int fps,
                                    DisplayModePolicy::Mode* out, DisplayModePolicy::Reason* reasonOut)
{
    if (window == nullptr) {
        return false;
    }
    const int displayIndex = SDL_GetWindowDisplayIndex(window);
    if (displayIndex < 0) {
        return false;
    }

    // Try the current display mode first. On macOS, this will be the normal
    // scaled desktop resolution setting.
    SDL_DisplayMode sdlDesktop;
    if (SDL_GetDesktopDisplayMode(displayIndex, &sdlDesktop) != 0) {
        SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION,
                    "SDL_GetDesktopDisplayMode() failed: %s",
                    SDL_GetError());
        return false;
    }
    DisplayModePolicy::Mode desktop;
    desktop.width = sdlDesktop.w;
    desktop.height = sdlDesktop.h;
    desktop.refreshHz = sdlDesktop.refresh_rate;

    std::vector<DisplayModePolicy::Mode> modes;
    const auto enumerateSdlModes = [&]() {
        modes.clear();
        const int count = SDL_GetNumDisplayModes(displayIndex);
        for (int i = 0; i < count; i++) {
            SDL_DisplayMode mode;
            if (SDL_GetDisplayMode(displayIndex, i, &mode) == 0) {
                DisplayModePolicy::Mode entry;
                entry.width = mode.w;
                entry.height = mode.h;
                entry.refreshHz = mode.refresh_rate;
                modes.push_back(entry);
            }
        }
    };
    bool usedSnapshot = false;
    DisplayModePolicy::Mode cachedDesktop;
    if (readDisplayModeSnapshot(displayIndex, &cachedDesktop, &modes)) {
        // Win32 的桌面模式要跟 SDL 對得上才敢用快取（高 DPI 縮放時 SDL 可能回報邏輯點）
        if (cachedDesktop.width == desktop.width && cachedDesktop.height == desktop.height) {
            usedSnapshot = true;
            if (desktop.refreshHz <= 0) {
                desktop.refreshHz = cachedDesktop.refreshHz;
            }
        }
        else {
            if (!s_ModeSnapshotMismatchLogged) {
                s_ModeSnapshotMismatchLogged = true;
                SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                            "[VIPLE-MODESET] cached display list does not match SDL's desktop mode "
                            "(%dx%d vs %dx%d) - using SDL's own enumeration",
                            cachedDesktop.width, cachedDesktop.height, desktop.width, desktop.height);
            }
            // §REVIEW-1215 R057：log 說改用 SDL 列舉就要真的換掉被否決的快取清單；否則下面仍會拿快取模式
            // 去挑，而 !usedSnapshot 又讓 SDL 清單驗證被短路，挑到不存在的模式。
            enumerateSdlModes();
        }
    }

    // On devices with slow GPUs, we will try to match the display mode
    // to the video stream to offload the scaling work to the display.
    //
    // We also try to match the video resolution if we're using KMSDRM,
    // because scaling on the display is generally higher quality than
    // scaling performed by drmModeSetPlane().
    bool matchVideo;
    if (!Utils::getEnvironmentVariableOverride("MATCH_DISPLAY_MODE_TO_VIDEO", &matchVideo)) {
        matchVideo = WMUtils::isGpuSlow() || QString(SDL_GetCurrentVideoDriver()) == "KMSDRM";
    }

#ifdef Q_OS_LINUX
    // §F6 — G-α 驗收用（msm / Adreno 不再被判為慢 GPU → 不強制 matchVideo）
    SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                "[VIPLE-LNXFE] matchVideo=%d (isGpuSlow=%d videoDriver=%s)",
                matchVideo ? 1 : 0,
                WMUtils::isGpuSlow() ? 1 : 0,
                SDL_GetCurrentVideoDriver() ? SDL_GetCurrentVideoDriver() : "?");
#endif

    for (int attempt = 0; attempt < 2; attempt++) {
        const DisplayModePolicy::Pick pick = DisplayModePolicy::pickBestMode(
            desktop, modes.empty() ? nullptr : modes.data(), (int)modes.size(),
            videoW, videoH, fps, matchVideo);
        if (pick.reason == DisplayModePolicy::Reason::None) {
            return false;
        }
        if (!usedSnapshot || sdlFindDisplayMode(displayIndex, pick.mode, nullptr)) {
            *out = pick.mode;
            *reasonOut = pick.reason;
            return true;
        }

        // 快取（Win32）挑到的模式 SDL 的清單裡沒有：改用 SDL 的清單再算一次
        SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                    "[VIPLE-MODESET] %dx%d@%d from the cached list is unknown to SDL - recomputing",
                    pick.mode.width, pick.mode.height, pick.mode.refreshHz);
        enumerateSdlModes();
        usedSnapshot = false;
    }
    return false;
}

/// 主執行緒：唯一會呼叫 SDL_SetWindowDisplayMode 的地方（換模式是阻塞的）。
/// allowBlocking＝true 只在開場（還沒進主迴圈、使用者還沒在操作）使用。
void tickPendingWindowDisplayMode(SDL_Window* window, bool allowBlocking)
{
    if (!s_PendingModeApply || window == nullptr) {
        return;
    }

    const Uint32 now = SDL_GetTicks();
    const int displayIndex = SDL_GetWindowDisplayIndex(window);
    SDL_DisplayMode currentMode;
    DisplayModePolicy::Mode current;
    current.width = current.height = current.refreshHz = 0;
    if (SDL_GetWindowDisplayMode(window, &currentMode) == 0) {
        current.width = currentMode.w;
        current.height = currentMode.h;
        current.refreshHz = currentMode.refresh_rate;
    }

    // 等太久（遊戲中相對滑鼠一直在送事件，「安靜期」永遠等不到）就照換：更新率停在錯的檔位
    // 會讓補幀與節拍全部跟著錯，換一次、把耗時寫進 log 比一直不換好。
    const bool waitedLong = (Uint32)(now - s_PendingModeSinceMs) >= DisplayModePolicy::kModeSetMaxWaitMs;

    const Uint32 lastInputMs = (allowBlocking || waitedLong)
                               ? now - DisplayModePolicy::kModeSetQuietMs
                               : s_LastInputEventMs;
    DisplayModePolicy::ModeSetGate::Decision decision =
        s_ModeSetGate.evaluate(s_PendingModeWanted, current, now, lastInputMs);

    if (decision == DisplayModePolicy::ModeSetGate::Decision::Apply &&
        (SDL_GetWindowFlags(window) & SDL_WINDOW_FULLSCREEN) != 0) {
        // 全螢幕時：顯示器現在真的跑的模式已經就是目標（例如使用者自己先換過）→ 不必再換一次。
        // 視窗模式時不做這個判斷：那時 SDL_SetWindowDisplayMode 只是把模式記下來給進全螢幕用，
        // 略過會讓記住的值過期、之後進全螢幕反而換錯 Hz。
        SDL_DisplayMode actualMode;
        if (SDL_GetCurrentDisplayMode(displayIndex, &actualMode) == 0) {
            DisplayModePolicy::Mode actual;
            actual.width = actualMode.w;
            actual.height = actualMode.h;
            actual.refreshHz = actualMode.refresh_rate;
            if (DisplayModePolicy::sameMode(actual, s_PendingModeWanted)) {
                decision = DisplayModePolicy::ModeSetGate::Decision::SkipSameMode;
            }
        }
    }

    if (decision == DisplayModePolicy::ModeSetGate::Decision::Apply && !allowBlocking && !waitedLong) {
        // 佇列裡還有鍵鼠事件就先處理完：那些是使用者等一下就會感覺到的輸入
        SDL_Event queued[8];
        if (SDL_PeepEvents(queued, 8, SDL_PEEKEVENT, SDL_KEYDOWN, SDL_MOUSEWHEEL) > 0) {
            decision = DisplayModePolicy::ModeSetGate::Decision::SkipNotQuiet;
        }
    }

    if (decision != DisplayModePolicy::ModeSetGate::Decision::Apply) {
        if (decision == DisplayModePolicy::ModeSetGate::Decision::SkipSameMode) {
            // 目標就是目前模式：不要換。這一步是斷開 WM_DISPLAYCHANGE 回授迴圈的關鍵。
            s_PendingModeApply = false;
        }
        return;
    }

    SDL_DisplayMode target;
    if (!sdlFindDisplayMode(displayIndex, s_PendingModeWanted, &target)) {
        if (!s_ModeApplyUnavailableLogged) {
            s_ModeApplyUnavailableLogged = true;
            SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION,
                        "[VIPLE-MODESET] %dx%d@%d is not in SDL's display mode list - not changing the mode",
                        s_PendingModeWanted.width, s_PendingModeWanted.height, s_PendingModeWanted.refreshHz);
        }
        s_PendingModeApply = false;
        return;
    }

    const Uint32 startedMs = SDL_GetTicks();
    const int rc = SDL_SetWindowDisplayMode(window, &target);
    const Uint32 costMs = SDL_GetTicks() - startedMs;
    s_PendingModeApply = false;

    if (rc != 0) {
        SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION,
                    "[VIPLE-MODESET] SDL_SetWindowDisplayMode(%dx%d@%d) failed: %s",
                    target.w, target.h, target.refresh_rate, SDL_GetError());
        return;
    }
    s_ModeSetGate.noteApplied(now);

    // 現場若還是幾百 ms，這裡就會留數字（換模式是同步的，鍵鼠在這段期間進不來）
    if (costMs >= 50) {
        SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION,
                    "[VIPLE-MODESET] SDL_SetWindowDisplayMode(%dx%d@%d, was %dx%d@%d) blocked the main thread %u ms",
                    target.w, target.h, target.refresh_rate,
                    current.width, current.height, current.refreshHz, costMs);
    }
    else {
        SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                    "[VIPLE-MODESET] applied %dx%d@%d (was %dx%d@%d) in %u ms, %u ms after the last input",
                    target.w, target.h, target.refresh_rate,
                    current.width, current.height, current.refreshHz,
                    costMs, now - lastInputMs);
    }
}

} // namespace

void Session::updateOptimalWindowDisplayMode()
{
    DisplayModePolicy::Mode want;
    DisplayModePolicy::Reason reason = DisplayModePolicy::Reason::None;
    // 視窗在 /launch 之後才建，主機拒絕補幀時 m_StreamConfig.fps 這時已經是完整幀率、planned() 是 false
    const int fps = DisplayModePolicy::shownFps(m_OriginalFps, m_StreamConfig.fps, FlatMv::planned());
    if (!resolveDesiredWindowDisplayMode(m_Window, m_ActiveVideoWidth, m_ActiveVideoHeight,
                                         fps, &want, &reason)) {
        return;
    }

    // §STALL-MODESET：這裡只排隊，不換。真正的 SDL_SetWindowDisplayMode 在主迴圈
    // 等到鍵鼠安靜之後才做（見 tickPendingWindowDisplayMode）。
    s_PendingModeWanted = want;
    s_PendingModeApply = true;
    s_PendingModeSinceMs = SDL_GetTicks();
    SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                "[VIPLE-MODESET] queued %dx%d@%d for %d fps (%s) - the mode set waits for a quiet input period",
                want.width, want.height, want.refreshHz, fps, modeSetReasonName(reason));

    tickPendingWindowDisplayMode(m_Window, false);
}

void Session::handleXferPickerUi(bool open)
{
    // §XFER-PICK：主執行緒。open：放開滑鼠擷取、決定能不能跳視窗，再請 FileTransferClient 開；close：恢復擷取
    if (!open) {
        if (m_XferPickReleasedCapture) {
            m_XferPickReleasedCapture = false;
            if (m_Window != nullptr &&
                    (SDL_GetWindowFlags(m_Window) & (SDL_WINDOW_INPUT_FOCUS | SDL_WINDOW_FULLSCREEN)) != 0) {
                m_InputHandler->setCaptureActive(true);
            }
            SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION, "[VIPLE-XFER] file picker closed; mouse capture restored");
        }
        return;
    }
    if (m_FileTransferClient == nullptr) {
        return;
    }
    // 頭盔（XR 虛擬螢幕或 PCVR）裡看不到桌面的選檔視窗：不跳，回報 unsupported
    const bool supported = (m_XrContext == nullptr) && !(m_StreamConfig.vrFlags & VIPLE_VR_SF_ENABLED);
    quintptr owner = 0;
    if (supported) {
        if (m_InputHandler->isCaptureActive()) {
            m_InputHandler->setCaptureActive(false);
            m_XferPickReleasedCapture = true;
        }
#ifdef Q_OS_WIN32
        SDL_SysWMinfo info;
        SDL_VERSION(&info.version);
        if (m_Window != nullptr && SDL_GetWindowWMInfo(m_Window, &info) && info.subsystem == SDL_SYSWM_WINDOWS) {
            owner = reinterpret_cast<quintptr>(info.info.win.window);
        }
#endif
    }
    SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION, "[VIPLE-XFER] file picker requested: supported=%d releasedCapture=%d owner=%s",
                supported ? 1 : 0, m_XferPickReleasedCapture ? 1 : 0, owner != 0 ? "stream window" : "none");
    m_FileTransferClient->beginPick(owner, supported);
}

void Session::noteFileTransferActivity(bool active)
{
    const uint64_t nowMs = LiGetMicroseconds() / 1000ull;
    std::lock_guard<std::mutex> lk(m_XferImpactMutex);
    if (active) {
        m_XferImpact.onTransferStart(nowMs);
    }
    else {
        m_XferImpact.onTransferFinish(nowMs);
    }
}

void Session::sampleFileTransferImpact(uint64_t nowUs, double rttMs, double bitrateMbps)
{
    xferimpact::Result result;
    bool ready = false;
    {
        std::lock_guard<std::mutex> lk(m_XferImpactMutex);
        ready = m_XferImpact.onSample(nowUs / 1000ull, rttMs, bitrateMbps, &result);
    }
    if (ready) {
        const std::string line = xferimpact::formatLine(result);
        SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION, "%s", line.c_str());
    }
}

void Session::flushFileTransferImpact()
{
    xferimpact::Result result;
    bool ready = false;
    {
        std::lock_guard<std::mutex> lk(m_XferImpactMutex);
        ready = m_XferImpact.flush(LiGetMicroseconds() / 1000ull, &result);
    }
    if (ready) {
        const std::string line = xferimpact::formatLine(result);
        SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION, "%s", line.c_str());
    }
}

void Session::cancelFileTransfer()
{
    // §N.6 (v1.4.103) — in-session keystroke (Ctrl+Alt+Shift+T) hook.
    // Web UI 重新整理 / 等 stream 結束本來就能中止 transfer; 本路徑加快 user
    // 工作流程, 不必離開 stream session 切 Web UI.  m_FileTransferClient 在
    // session 啟動時 alloc (line 2241), stream 結束 stopAndFreeRendererStuff()
    // 內 stop+deleteLater (line 1435-1438).  null check 因 transfer client
    // 可能尚未 init 或已 teardown.
    if (m_FileTransferClient) {
        SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                    "[VIPLE-XFER] cancelFileTransfer hotkey invoked");
        m_FileTransferClient->cancelCurrent();
    } else {
        SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                    "[VIPLE-XFER] cancelFileTransfer hotkey: no active client");
    }
}

void Session::toggleFRUC()
{
    // 這裡只切渲染器的旗標；暫停時請主機改送完整幀率、恢復時改回來，由下一張畫面的 FlatMv::evaluateFrame() 決定
    // （§FRUC-SESSION）。這一場已經確定不能補的，切了也不會動。
    if (m_VideoDecoder) {
        auto* ffmpegDecoder = dynamic_cast<FFmpegVideoDecoder*>(m_VideoDecoder);
        if (ffmpegDecoder) {
            // §FLAT-SYNTH：頭盔場次的補幀在 frontend（XrRenderer），不是 backend
            auto* renderer = FlatMv::headset() ? ffmpegDecoder->getFrontendRenderer()
                                               : ffmpegDecoder->getBackendRenderer();
            if (renderer) {
                renderer->toggleFRUC();
            }
        }
    }
}

void Session::toggleFullscreen()
{
    bool fullScreen = !(SDL_GetWindowFlags(m_Window) & m_FullScreenFlag);

#if defined(Q_OS_WIN32) || defined(Q_OS_DARWIN)
    // Destroy the video decoder before toggling full-screen because D3D9 can try
    // to put the window back into full-screen before we've managed to destroy
    // the renderer. This leads to excessive flickering and can cause the window
    // decorations to get messed up as SDL and D3D9 fight over the window style.
    //
    // On Apple Silicon Macs, the AVSampleBufferDisplayLayer may cause WindowServer
    // to deadlock when transitioning out of fullscreen. Destroy the decoder before
    // exiting fullscreen as a workaround. See issue #973.
    SDL_LockMutex(m_DecoderLock);
    delete m_VideoDecoder;
    m_VideoDecoder = nullptr;
    SDL_UnlockMutex(m_DecoderLock);
#endif

    // Actually enter/leave fullscreen
    SDL_SetWindowFullscreen(m_Window, fullScreen ? m_FullScreenFlag : 0);

#ifdef Q_OS_DARWIN
    // SDL on macOS has a bug that causes the window size to be reset to crazy
    // large dimensions when exiting out of true fullscreen mode. We can work
    // around the issue by manually resetting the position and size here.
    if (!fullScreen && m_FullScreenFlag == SDL_WINDOW_FULLSCREEN) {
        int x, y, width, height;
        getWindowDimensions(x, y, width, height);
        SDL_SetWindowSize(m_Window, width, height);
        SDL_SetWindowPosition(m_Window, x, y);
    }
#endif

    // Input handler might need to start/stop keyboard grab after changing modes
    m_InputHandler->updateKeyboardGrabState();

    // Input handler might need stop/stop mouse grab after changing modes
    m_InputHandler->updatePointerRegionLock();
}

void Session::notifyMouseEmulationMode(bool enabled)
{
    const int refCount = (m_MouseEmulationRefCount += enabled ? 1 : -1);
    SDL_assert(refCount >= 0);

    // We re-use the status update overlay for mouse mode notification
    if (refCount > 0) {
        m_OverlayManager.updateOverlayText(Overlay::OverlayStatusUpdate, "Gamepad mouse mode active\nLong press Start to deactivate");
        m_OverlayManager.setOverlayState(Overlay::OverlayStatusUpdate, true);
    }
    else {
        m_OverlayManager.setOverlayState(Overlay::OverlayStatusUpdate, false);
    }
}

class AsyncConnectionStartThread : public QThread
{
public:
    AsyncConnectionStartThread(Session* session) :
        QThread(nullptr),
        m_Session(session)
    {
        setObjectName("Async Conn Start");
    }

    void run() override
    {
        m_Session->m_AsyncConnectionSuccess = m_Session->startConnectionAsync();
    }

    Session* m_Session;
};

// Called in a non-main thread
// §VR M3a X1：XR 虛擬螢幕（β）的 XrContext 在 /launch 與 relay 之前 bring-up（設計 §2.4 ①；
// PCVR 的 /launch 要先量 FOV 等，β 共用同一個時機）。失敗依不變式 5：/launch 前 → 記原因、
// 退回平面，不中斷連線。X1 只有 loading quad，影像仍畫在平面視窗（XrRenderer 在 X2）。
void Session::setupXrDesktop()
{
    if (m_Preferences->displayTarget != StreamingPreferences::DT_XR_DESKTOP) {
        return;
    }
#ifdef HAVE_OPENXR
    if (!m_Preferences->xrRuntimeJsonPath.isEmpty()) {
        // dev 覆寫（CLI --xr-runtime-json）：只影響這個行程，不是使用者設定（不變式 7）
        // §REVIEW-1119：log 只留檔名。完整路徑含家目錄，會進磁碟上的紀錄檔。
        const QString xrJson = m_Preferences->xrRuntimeJsonPath;
        const int slash = qMax(xrJson.lastIndexOf(QLatin1Char('/')), xrJson.lastIndexOf(QLatin1Char('\\')));
        qputenv("XR_RUNTIME_JSON", QFile::encodeName(xrJson));
        SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION, "[VIPLE-XR] dev override: XR_RUNTIME_JSON=%s (in-process)",
                    qUtf8Printable(slash >= 0 ? xrJson.mid(slash + 1) : xrJson));
    }
    m_XrRebuildAttempt = 0;
    QString err;
    if (!createXrContext(false, &err)) {
        SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION,
                    "[VIPLE-XR] xr-desktop unavailable (%s) - falling back to the flat window (invariant 5)",
                    qUtf8Printable(err));
        // §REVIEW-1103：createXrContext 一開頭就請 VR 介面讓出 XR；退回平面後原本要等整場結束才歸還，
        // 這段時間頭盔裡沒有任何 XR 畫面。退回平面就歸還。
        releaseXrOwner();
        return;
    }
    SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                "[VIPLE-XR] xr-desktop session running (video path %s)",
                m_XrContext->video() != nullptr ? "ready" : "unavailable - video stays in the flat window");
#else
    SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION,
                "[VIPLE-XR] xr-desktop requested but this build has no OpenXR - falling back to the flat window");
#endif
}

// §VR M3a X5：建立並 bring-up XrContext（首次與 LOSS 後重建共用）。失敗時 m_XrContext 維持 nullptr。
namespace {
std::function<void(bool)> s_XrOwnerHook;  // §VR-SHELL
}

void Session::setXrOwnerHook(std::function<void(bool sessionWantsXr)> hook)
{
    s_XrOwnerHook = std::move(hook);
}

void Session::releaseXrOwner()
{
    if (m_XrOwnerHeld) {
        m_XrOwnerHeld = false;
        if (s_XrOwnerHook) {
            s_XrOwnerHook(false);
        }
    }
}

bool Session::createXrContext(bool isRebuild, QString* error)
{
#ifdef HAVE_OPENXR
    if (!m_XrOwnerHeld && s_XrOwnerHook) {
        // §VR-SHELL：VR 介面先讓出它的 XR session（重建時已經拿著，不必再要）
        m_XrOwnerHeld = true;
        s_XrOwnerHook(true);
    }
    Q_UNUSED(isRebuild)
    XrContext::Options xo;
    xo.pcvr = m_XrPcvr;  // M4a R1
    // §FLAT-SYNTH（2026-12-27）：頭盔虛擬螢幕的平面串流補幀（PCVR 不走這條）
    xo.flatSynth = !m_XrPcvr && FlatMv::planned() && FlatMv::headset();
    xo.onFlatDecision = [this](const FlatMv::FrameDecision& d) { applyFrucDecision(d); };
    // M4a 收尾：PCVR 明確要求更新率（偏好 vrRefreshHz；0＝預設，取 runtime 列出的最高值，否則取最接近的）
    xo.preferredRefreshHz = !m_XrPcvr                         ? 0.0f
                            : m_Preferences->vrRefreshHz > 0 ? static_cast<float>(m_Preferences->vrRefreshHz)
                                                             : XrContext::kPreferHighestRefresh;
    xo.testVrInput = m_Preferences->vrTestInput;  // M4a R2（dev）：--vr-test-input
    // §VR-SYNTH：只在半速串流時有意義。半速成不成立要等量到更新率（setupXrPcvr）才知道：第一次建立時先照設定開，
    // 不成立的話 setupXrPcvr 會關掉（setPcvrSynthEnabled）；重建時已經知道了（displayHz 只有真的減半才有值）
    xo.pcvrSynth = m_XrPcvr && m_Preferences->vrHalfRate && m_Preferences->vrSynth && (!isRebuild || m_VrLaunch.displayHz != 0);
    // §VR-SYNTH-AUTO：設定是「自動」的場次備妥——降到半速的那一段才補幀，全速時和以前完全一樣。
    // 一卡一眼（雙顯卡）的場次也一樣；那一刻補不了的話 XrContext 不開，原因印在 [VIPLE-VR-SYNTH] unavailable
    // 補幀方式（vrSynthMode）是 server 或 game 時只用 host 的向量；自動的場次只在 auto 模式才向 host 要（vrMvHalf），
    // server／game 沒要、半速那一段一張都補不出來，換配置只會白白少掉緩衝——這種組合不備妥
    xo.pcvrSynthAuto = m_XrPcvr && xrrate::SynthGate::armed(m_Preferences->vrRateAuto, m_Preferences->vrHalfRate) &&
                       (m_Preferences->vrSynthMode == 0 || m_Preferences->vrSynthMode == 2);
    // §VR-GAME-MV／§VR-FRUC-SRV：--vr-synth-mode local 時不查外部 MV；server/auto 時啟用外部 MV 接收
    // §VR-MV-HALF：自動的場次向 host 要了半速時的向量（mvHalf）也要開；host 沒同意時查不到任何一筆，照舊走本地估計
    xo.pcvrGameMv = m_XrPcvr && (m_Preferences->vrSynthMode != 2) &&
                    (m_Preferences->vrGameMv != 0 || m_VrLaunch.srvFruc || m_VrLaunch.mvHalf);
    // §VR-FRUC-SRV（2026-12-02 定案）：auto（預設）與 server 都只走 server 協力／遊戲 MV；
    // server 模式在主機停用時只保留 runtime ATW 重投影；auto 在停用期間（約 60 秒）由頭盔自己估，向量回來就改回
    //（§VR-SRVMV-PAUSE，2026-12-20：原本也只剩重投影，手和球整段沒有補幀）。
    // §VR-FRUC-SRV-COMPAT（2026-12-03）：auto 模式下 host 在協商時沒同意送向量的話，/launch 之後會放寬成
    // 允許本地補幀（見 setPcvrServerMvAgreed）；這裡是協商結果出來之前的初值。
    xo.pcvrSynthServerOnly = m_XrPcvr && (m_Preferences->vrSynthMode == 0 || m_Preferences->vrSynthMode == 1);
    SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                "[VIPLE-VR-FRUC-SRV] synth source: %s (mode=%d srvAsked=%d halfOnlyAsked=%d synth=%s)",
                !xo.pcvrSynthServerOnly ? "local fallback allowed" :
                    (m_Preferences->vrSynthMode == 0 ?
                        "server/game MV once it arrives (local flow until then and while the host pauses it)" :
                        "server/game MV only, ATW fallback"),
                m_Preferences->vrSynthMode, m_VrLaunch.srvFruc ? 1 : 0, m_VrLaunch.mvHalf ? 1 : 0,
                // §VR-SYNTH-AUTO：這一場補幀怎麼開——整場（開場就選半速並補幀）、只在自動半速的那一段、或不補
                xo.pcvrSynth ? "always"
                             : (xo.pcvrSynthAuto ? (m_VrLaunch.mvHalf
                                                        ? "auto (only while the stream is at half rate and synthesis is available; host vectors requested for those periods)"
                                                        : "auto (only while the stream is at half rate and synthesis is available; host vectors not requested, the headset estimates motion)")
                                                 : "off"));
    xo.pcvrGameMvDepth = m_Preferences->vrGameMv != 2;  // §VR-GAME-MV（M-MV3）：nodepth＝A/B 對照組
    xo.pcvrGameMvHold = m_Preferences->vrGameMvHold;    // §VR-GAMEMV-HOLD（dev）：--vr-game-mv-hold off＝A/B 對照組
    // §VR-RATE-AUTO（2026-11-08）：全速串流時網路不穩就要求 host 中途改半速（開場就選半速時不作用）
    xo.pcvrRateAuto = m_XrPcvr && m_Preferences->vrRateAuto && !m_Preferences->vrHalfRate;
    // §VR-RATE-HZ（2026-12-05）：「自動」的場次先降頭盔面板的更新率（host 的 SteamVR 與串流跟著換），降到最低一階才輪到
    // 半速。固定全速、手動半速的場次不作用
    xo.pcvrRateHz = xo.pcvrRateAuto;
    xo.pcvrTestPanelHz = xo.pcvrRateHz ? m_Preferences->vrTestPanelHz : QString();  // §VR-RATE-HZ-SETTING（dev）
    // §VR-BUFFER：頭盔端多緩衝一格吸收到達抖動（設定 vrbufferframes，預設 1）。2.0.25 加了設定與 XR 端，這裡一直漏接，
    // 緩衝實際上從沒開過——遠端（行動網路，到達抖動約 10 ms＞一格 8.3 ms）每 10 s 約 200 張重複＋200 張跳過（2026-11-04）
    // §VR-BUFFER-AUTO（11-04）：自動時 swapchain 照最多 2 格配置，實際深度由 XrVideo 依重複幀在 1、2 之間切換
    xo.pcvrBufferAuto = m_XrPcvr && m_Preferences->vrBufferAuto && m_Preferences->vrBufferFrames > 0;
    xo.pcvrBufferFrames = m_XrPcvr ? (xo.pcvrBufferAuto ? 2 : m_Preferences->vrBufferFrames) : 0;
    if (m_XrPcvr && !isRebuild) {
        SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION, "[VIPLE-VR-LDIAG] buffer=%d%s (effective %d: off while synth is on)", xo.pcvrBufferFrames,
                    xo.pcvrBufferAuto ? " auto(1-2)" : "", xo.pcvrSynth ? 0 : xo.pcvrBufferFrames);
    }
    xo.pcvrTrackLock = m_XrPcvr && m_Preferences->vrTrackLock;  // §VR-TRACK-LOCK
    xo.pcvrLatchDelayUs = m_XrPcvr ? static_cast<uint32_t>(m_Preferences->vrLatchDelayMs * 1000.0) : 0u;  // §VR-LATE-LATCH
    xo.pcvrOverscanDeg = m_XrPcvr ? static_cast<float>(m_Preferences->vrOverscanDeg) : 0.0f;  // dev：--vr-overscan
    xo.dumpFramePath = isRebuild ? QString() : m_Preferences->xrDumpFramePath;  // dev：--xr-dump-frame
    xo.testStallMs = isRebuild ? 0 : m_Preferences->xrTestStallMs;             // dev：--xr-test-stall-ms
    xo.unwarpMax = static_cast<float>(m_Preferences->vrUnwarpMax);  // §VR-UNWARP-MAX（dev）
    xo.unwarpYuv = !m_Preferences->vrUnwarpRgb;                      // §VR-UNWARP-YUV
    xo.fovLayers = !m_Preferences->vrFovSingleLayer;                 // §VR-FOVEA-LAYERS
    xo.testJitter = (m_XrPcvr && !isRebuild) ? m_Preferences->vrTestJitter : QString();  // dev：--vr-test-jitter（§VR-LDIAG，只給 PCVR）
    xo.testRecenterSec = isRebuild ? 0 : m_Preferences->xrTestRecenterSec;     // dev：--xr-test-recenter-sec
    xo.testPointer = m_Preferences->xrTestPointer;                              // dev：--xr-test-pointer
    xo.testKeyboardText = isRebuild ? QString() : m_Preferences->xrTestKeyboard;   // dev：--xr-test-keyboard
    xo.dumpKeyboardPath = isRebuild ? QString() : m_Preferences->xrDumpKeyboardPath;  // dev：--xr-dump-keyboard
    if (m_XrPcvr) {
        // §VR-KBD-REMEMBER：VR 串流的鍵盤上次被拖到哪（xrkbplace.h）。重建時也重讀：拆舊的 XrContext 時已存過這一場的位置
        const QString kbPlace = QSettings().value(QLatin1String(xrkbplace::kPrefKey)).toString();
        if (!kbPlace.isEmpty()) {
            xo.vrKbPlaceSaved = xrkbplace::parse(kbPlace.toStdString(), &xo.vrKbPlace);
            if (!xo.vrKbPlaceSaved) {
                SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION, "[VIPLE-VR-KBD] saved keyboard position unreadable (%s) - using the default",
                            qUtf8Printable(kbPlace));
            }
        }
    }
    if (m_XrPcvr && !isRebuild) {
        // §VR-LDIAG：這一場 client 端和 latch 有關的設定值。事後看 log 要對得上是哪一組（延後挑影像幾毫秒只看
        // predictAhead 是猜不準的）。halfRate 是設定值，實際有沒有減半看 [VIPLE-VR-SESSION] half-rate 那一行
        SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                    "[VIPLE-VR-LDIAG] client cfg: latchDelay=%.1f ms trackLock=%d halfRate=%d synth=%d fovea=%d overscan=%.1f jitter=%s",
                    xo.pcvrLatchDelayUs / 1000.0, xo.pcvrTrackLock ? 1 : 0, m_Preferences->vrHalfRate ? 1 : 0, xo.pcvrSynth ? 1 : 0,
                    m_Preferences->vrFoveation, static_cast<double>(xo.pcvrOverscanDeg),
                    xo.testJitter.isEmpty() ? "off" : qUtf8Printable(xo.testJitter));
    }
    // X5（dev）：--xr-test-fail。首次：bringup＝直接失敗；loss／loss3／exit＝15 s 後模擬。
    // 重建：loss3＝每次都失敗（驗 3 次後退回平面）；loss＝重建成功且不再注入。
    const QString& tf = m_Preferences->xrTestFail;
    if (!isRebuild) {
        xo.testFailBringUp = (tf == QLatin1String("bringup"));
        if (tf == QLatin1String("loss") || tf == QLatin1String("loss3")) {
            xo.testFailAfterSec = 15;
            xo.testFailKind = XrContext::kEndedLoss;
        }
        else if (tf == QLatin1String("exit")) {
            xo.testFailAfterSec = 15;
            xo.testFailKind = XrContext::kEndedExit;
        }
        else if (tf == QLatin1String("gpuwedge")) {
            // M4a 收尾：模擬 GPU 等待逾時（runtime 串流中死掉）→ wedged 拆除＋loss 流程
            xo.testFailAfterSec = 15;
            xo.testFailKind = XrContext::kTestGpuWedge;
        }
    }
    else {
        xo.testFailBringUp = (tf == QLatin1String("loss3"));
    }
    // X4：射線滑鼠事件從 XR frame thread 推到 main loop（SDL_PushEvent 可跨執行緒）
    xo.inputSink.pointer = [](float u, float v) {
        const uint32_t u16 = (uint32_t)(std::clamp(u, 0.0f, 1.0f) * 65535.0f + 0.5f);
        const uint32_t v16 = (uint32_t)(std::clamp(v, 0.0f, 1.0f) * 65535.0f + 0.5f);
        SDL_Event ev = {};
        ev.type = SDL_USEREVENT;
        ev.user.code = SDL_CODE_XR_POINTER;
        ev.user.data1 = (void*)(uintptr_t)((u16 << 16) | v16);
        SDL_PushEvent(&ev);
    };
    xo.inputSink.button = [](int button, bool pressed) {
        SDL_Event ev = {};
        ev.type = SDL_USEREVENT;
        ev.user.code = SDL_CODE_XR_BUTTON;
        ev.user.data1 = (void*)(uintptr_t)button;
        ev.user.data2 = (void*)(uintptr_t)(pressed ? 1 : 0);
        SDL_PushEvent(&ev);
    };
    xo.inputSink.scroll = [](int amount) {
        SDL_Event ev = {};
        ev.type = SDL_USEREVENT;
        ev.user.code = SDL_CODE_XR_SCROLL;
        ev.user.data1 = (void*)(intptr_t)amount;
        SDL_PushEvent(&ev);
    };
    // 虛擬鍵盤：按鍵依序推到 main loop（SDL 事件佇列保序，修飾鍵與一般鍵的先後不會亂）
    // §KBD-IME-STATE：data1 的 bit24–31 是 LiSendKeyboardEvent2 的 flags（「中/英」才非 0）
    xo.inputSink.key = [](int vk, bool down, uint8_t modifiers, uint8_t flags) {
        SDL_Event ev = {};
        ev.type = SDL_USEREVENT;
        ev.user.code = SDL_CODE_XR_KEY;
        ev.user.data1 = (void*)(uintptr_t)(((uint32_t)flags << 24) | ((uint32_t)modifiers << 16) | ((uint32_t)vk & 0xFFFFu));
        ev.user.data2 = (void*)(uintptr_t)(down ? 1 : 0);
        SDL_PushEvent(&ev);
    };
    // §VR-EXIT-COMBO：頭盔手把 A＋X＋扳機＋握把＝結束串流（同手把的 Start+Select+L1+R1：推 SDL_QUIT）
    xo.inputSink.exitCombo = []() {
        SDL_Event ev = {};
        ev.type = SDL_QUIT;
        ev.quit.timestamp = SDL_GetTicks();
        SDL_PushEvent(&ev);
    };
    // §VR-WHEEL：方向盤模式的初始值（設定頁），串流中兩支搖桿同時按住 1.5 秒切換
    {
        const int range = qBound(90, m_Preferences->vrWheelRange, 900);
        xo.vrWheel = m_Preferences->vrWheel ? static_cast<uint8_t>(VIPLE_VR_WHEEL_ON | (range / 10)) : 0;
    }
    if (!xo.pcvr) {
        // §XR-PADMODE：2D 串流的 Xbox 手把模式（兩支選單鍵同時按住 2 秒切換，和 VR 串流同一個操作）
        xo.inputSink.gamepad = [](const XrPadState& s) {
            XrPadState* copy = static_cast<XrPadState*>(SDL_malloc(sizeof(XrPadState)));
            if (copy == nullptr) {
                return;
            }
            *copy = s;
            SDL_Event ev = {};
            ev.type = SDL_USEREVENT;
            ev.user.code = SDL_CODE_XR_PAD;
            ev.user.data1 = copy;
            if (SDL_PushEvent(&ev) != 1) {
                SDL_free(copy);
            }
        };
        xo.inputSink.padMode = [](bool on) {
            SDL_Event ev = {};
            ev.type = SDL_USEREVENT;
            ev.user.code = SDL_CODE_XR_PADMODE;
            ev.user.data1 = (void*)(uintptr_t)(on ? 1 : 0);
            SDL_PushEvent(&ev);
        };
    }
    xo.inputSink.wheelToggled = [](bool on) {
        SDL_Event ev = {};
        ev.type = SDL_USEREVENT;
        ev.user.code = SDL_CODE_XR_WHEEL;
        ev.user.data1 = (void*)(uintptr_t)(on ? 1 : 0);
        SDL_PushEvent(&ev);
    };
    // X5：runtime 結束 session（frame thread 呼叫，只推事件）
    xo.onEnded = [](int reason) {
        SDL_Event ev = {};
        ev.type = SDL_USEREVENT;
        ev.user.code = SDL_CODE_XR_ENDED;
        ev.user.data1 = (void*)(intptr_t)reason;
        SDL_PushEvent(&ev);
    };
    if (xo.pcvr) {
        // §VR-HUD：同一手按住選單鍵＋按下搖桿 1 秒＝開關「串流狀態」面板（frame thread 呼叫，只推事件）
        xo.inputSink.statusToggle = []() {
            SDL_Event ev = {};
            ev.type = SDL_USEREVENT;
            ev.user.code = SDL_CODE_XR_STATUS;
            SDL_PushEvent(&ev);
        };
    }
    if (!xo.pcvr) {
        // §XR-SCREEN-SIZE／§XR-HOTKEYS（2026-12-01）：按住選單鍵＋搖桿上下＝螢幕大小、＋按下搖桿＝快捷鍵說明；
        // 按住選單鍵 0.35 秒＝說明面板出現（frame thread 呼叫，只推事件）
        xo.inputSink.screenSize = [](int dir) {
            xrhotkeys::postAction(dir > 0 ? xrhotkeys::Action::SizeUp : xrhotkeys::Action::SizeDown, xrhotkeys::Kind::VrController);
        };
        xo.inputSink.helpToggle = []() { xrhotkeys::postAction(xrhotkeys::Action::Help, xrhotkeys::Kind::VrController); };
        xo.inputSink.menuHeld = [](bool held) { xrhotkeys::postPrefix(held, xrhotkeys::Kind::VrController); };
    }
    m_XrContext = new XrContext(xo);
    // 首次在 /launch 前（設計 §2.4 ①）逾時 5 s；重建在 main thread，也用 5 s
    if (!m_XrContext->bringUp(5000, error)) {
        // §XR-OWNER：bringUp() 失敗時 frame thread 還沒起跑，但影像 render thread 可能在前面就已起跑、
        // 在收尾時停不下來被放生；那時不可 delete（放生 thread 回來還會碰它），留著並讓行程收尾。
        xrexit::OwnerInput ownerIn;
        ownerIn.ownsContext = true;
        ownerIn.bringUpSucceeded = false;
        ownerIn.shutdownDone = true;
        ownerIn.threadDetached = m_XrContext->frameThreadDetached();
        const xrexit::OwnerPlan ownerPlan = xrexit::planOwner(ownerIn);
        if (ownerPlan.deleteContext) {
            delete m_XrContext;
        }
        else if (ownerPlan.keepLeaked) {
            SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION,
                        "[VIPLE-XR-WATCHDOG] keeping the failed XR context alive: a thread was detached during bring-up");
        }
        m_XrContext = nullptr;
        return false;
    }
    // §TIPS：從頭盔換成這個行程的畫面到串流出現之前（PCVR 可能要幾十秒），載入畫面上顯示一條操作說明。
    // VR 介面的遮罩挑好的就用同一條，直接開串流的自己挑
    if (!isRebuild && !NetBench::config().active()) {
        const unsigned place = xo.pcvr ? transitiontips::kVr : transitiontips::kFlat;
        const int handed = transitiontips::handoff();
        const bool same = transitiontips::usable(handed, place);
        const int tip = same ? handed : transitiontips::pickRandom(place, transitiontips::kNoPad);
        m_XrContext->setLoadingTip(transitiontips::text(tip));
        SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION, "[VIPLE-TIP] headset loading screen: tip=%d (%s, %s)", tip, xo.pcvr ? "vr" : "flat",
                    same ? "same as the VR interface" : "picked here");
    }
    if (!xo.pcvr) {
        xrHelpStart(isRebuild);  // §XR-HOTKEYS：首次與重建都要（重建後要重新套用大小與說明面板）
    }
    else {
        s_VrStatus.ctx = nullptr;  // §VR-HUD：新的 XrContext，貼圖要重新交一次
        xrstatus::g_PanelActive.store(true, std::memory_order_relaxed);
    }
    return true;
#else
    Q_UNUSED(isRebuild);
    if (error) *error = QStringLiteral("no OpenXR in this build");
    return false;
#endif
}

// §VR M3a X5：XR session 被 runtime 結束。decoder 綁著舊 XrContext 的 XrVideo，先刪 decoder
// 再拆 XrContext；之後一律經 SDL_RENDER_DEVICE_RESET 走既有的 decoder 重建流程（有 m_XrContext
// 就接回 XR，沒有就是平面）——重建 decoder 本來就需要 IDR，這條路徑已經過大量實戰；改成把
// XrRenderer 掛到新 context 則要處理舊 XrVideo 內 in-flight 幀的所有權，風險較高。
// PCVR（DT_PCVR）：VR session 建立後的 XR 失敗應送 /cancel 並顯示錯誤（不變式 5），M4a 接 PCVR XR 時做。
// §VR-NETBENCH：網路測試的一階。量滿（第一個視窗不算，之後 (秒數−10)/10 個 10 秒視窗）就寫結果並正常結束串流
// （SDL_QUIT → /cancel，host 停掉測試片段）；XR 一直沒起來或沒有視窗時，逾時寫一份「沒有結果」再結束
void Session::netBenchTick()
{
    if (m_NetBenchDone) {
        return;
    }
    const Uint32 now = SDL_GetTicks();
    if (m_NetBenchStartMs == 0) {
        m_NetBenchStartMs = now;
    }
    const NetBench::Config& cfg = NetBench::config();
    const auto windows = NetBench::Collector::get().windows();
    const size_t need = NetBench::kSkipWindows + static_cast<size_t>((std::max)(1, (cfg.seconds - 10) / 10));
    const bool full = windows.size() >= need;
    const bool timeout = SDL_TICKS_PASSED(now, m_NetBenchStartMs + static_cast<Uint32>(cfg.seconds + 60) * 1000u);
    if (!full && !timeout) {
        return;
    }
    m_NetBenchDone = true;
    NetBench::StepResult r = NetBench::summarize(m_Preferences->vrEyeWidth, windows, NetBench::Collector::get().sawHalf());
    if (!full) {
        r.error = QStringLiteral("timed out after %1 window(s)").arg(windows.size());
    }
    const bool ok = NetBench::writeResult(cfg.resultPath, r);
    SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                "[VIPLE-VR-NETBENCH] step eye=%d windows=%d deficit=%.3f%% rep10=%.1f run=%d half=%d mtp50=%.1f mtp95=%.1f "
                "recv=%.1f Mbps lateNet=%llu lateHeadset=%llu held=%d headsetLimited=%d%s%s -> %s",
                r.eye, r.windows, r.deficitPct, r.rep10, r.maxRun, r.half ? 1 : 0, r.mtp50, r.mtp95, r.recvMbps,
                static_cast<unsigned long long>(r.lateNet), static_cast<unsigned long long>(r.lateHeadset), r.held ? 1 : 0,
                r.headsetLimited ? 1 : 0, r.error.isEmpty() ? "" : " error=", qUtf8Printable(r.error),
                ok ? "written" : "could not write the result file");
    SDL_Event quit = {};
    quit.type = SDL_QUIT;
    SDL_PushEvent(&quit);
    // 結果已經寫好：正常收尾 20 秒還沒結束就直接結束程序。11-09 頭盔實測：硬體解碼器（v4l2m2m）整階沒解出任何影格時，
    // 收尾卡在 ~FFmpegVideoDecoder 等解碼執行緒（它卡在 v4l2 的 poll 裡），子行程永遠不退出，測試流程跟著停住
    std::thread([] {
        // §REVIEW-1111：20 → 45 秒。收尾裡的 /cancel 最多等 30 秒（網路測試當下線路常常就是慢的），加上解碼器收尾約 3 秒；
        // 20 秒就結束會把還沒送到的 /cancel 砍掉，host 還佔著這一場，下一階的 /launch 就被拒絕。
        std::this_thread::sleep_for(std::chrono::seconds(45));
        SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION, "[VIPLE-VR-NETBENCH] the stream did not shut down within 45 s after the result was written - exiting");
        fflush(nullptr);
        std::_Exit(0);
    }).detach();
}

void Session::handleXrEnded(int reason)
{
#ifdef HAVE_OPENXR
    if (m_XrContext == nullptr) {
        return;
    }
    if (m_XrPcvr) {
        // M4a R1／收尾：VR session 已建立後 XR 失效——不變式 5：送 /cancel 並顯示錯誤，不退回平面（平面留著
        // VR 形狀沒有意義）。/cancel：這裡推的 SDL_QUIT 走正常退出路徑（m_UnexpectedTermination=false →
        // shouldNotifyServerCancel），server 收到後結束 VR session、編排器 disarm。錯誤經 displayLaunchError
        // 顯示（GUI 對話框；CLI 印 stderr 並以 rc 1 結束，見 StreamSegue.qml／main.cpp）。
        emit displayLaunchError(tr("The XR runtime %1 after the VR session started, so the stream was ended.")
                                    .arg(reason == XrContext::kEndedExit ? tr("exited") : tr("stopped responding or was lost")));
        m_VrTracking.stop();
        SDL_LockMutex(m_DecoderLock);
        delete m_VideoDecoder;
        m_VideoDecoder = nullptr;
        SDL_UnlockMutex(m_DecoderLock);
        destroyXrContext();
        SDL_LogError(SDL_LOG_CATEGORY_APPLICATION,
                     "[VIPLE-VR-SESSION] XR session %s after the VR session started - ending the stream (invariant 5)",
                     reason == XrContext::kEndedExit ? "exited" : "lost");
        SDL_Event quit = {};
        quit.type = SDL_QUIT;
        SDL_PushEvent(&quit);
        return;
    }
    SDL_LockMutex(m_DecoderLock);
    delete m_VideoDecoder;
    m_VideoDecoder = nullptr;
    SDL_UnlockMutex(m_DecoderLock);
    destroyXrContext();

    if (reason == XrContext::kEndedExit) {
        // §REVIEW-1215 R057：不修——這裡（以及 PCVR 起不來、views 逾時、host 拒絕 VR、沒有解碼器退回平面）不提早
        // 歸還 XR owner：歸還會讓 VR 介面當場重開 XR，runtime 這時起不來就排程結束整個程式；沒有頭盔實測，
        // 維持到整場收尾才歸還。
        SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION,
                    "[VIPLE-XR] runtime ended the XR session (EXITING) - continuing in the flat window");
        requestDecoderRecreate();
        return;
    }
    SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION,
                "[VIPLE-XR] XR session lost - rebuilding (up to 3 attempts); video paused");
    m_XrRebuildAttempt = 0;
    scheduleXrRebuild();
#else
    Q_UNUSED(reason);
#endif
}

void Session::scheduleXrRebuild()
{
    // 退避 0.5／1／2 s；generation 讓 session 結束或被取代後的舊計時事件失效
    const uint32_t delayMs = 500u << (std::min)(m_XrRebuildAttempt, 2);
    const uint32_t gen = ++m_XrRebuildGeneration;
    m_XrRebuildTimer = SDL_AddTimer(delayMs, [](Uint32, void* param) -> Uint32 {
        SDL_Event ev = {};
        ev.type = SDL_USEREVENT;
        ev.user.code = SDL_CODE_XR_REBUILD;
        ev.user.data1 = param;
        SDL_PushEvent(&ev);
        return 0;  // 一次性
    }, (void*)(uintptr_t)gen);
}

void Session::handleXrRebuild(uint32_t generation)
{
    if (generation != m_XrRebuildGeneration || m_XrContext != nullptr) {
        return;  // 過期或已有 context
    }
    m_XrRebuildTimer = 0;
    m_XrRebuildAttempt++;
    QString err;
    if (createXrContext(true, &err)) {
        SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION, "[VIPLE-XR] XR session rebuilt (attempt %d/3)", m_XrRebuildAttempt);
        requestDecoderRecreate();
        return;
    }
    SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION, "[VIPLE-XR] XR rebuild attempt %d/3 failed: %s",
                m_XrRebuildAttempt, qUtf8Printable(err));
    if (m_XrRebuildAttempt < 3) {
        scheduleXrRebuild();
        return;
    }
    SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION,
                "[VIPLE-XR] giving up on XR after 3 attempts - falling back to the flat window");
    releaseXrOwner();  // §REVIEW-1103：同 setupXrDesktop，放棄 XR 就把它還給 VR 介面
    requestDecoderRecreate();
}

void Session::requestDecoderRecreate()
{
    // 走既有的 SDL_RENDER_DEVICE_RESET：刪舊 decoder、依 m_XrContext 重選 frontend、要 IDR
    SDL_Event ev = {};
    ev.type = SDL_RENDER_DEVICE_RESET;
    SDL_PushEvent(&ev);
}

bool Session::xrOwnsMouse() const
{
#ifdef HAVE_OPENXR
    return m_XrContext != nullptr && m_XrContext->inputFocused();
#else
    return false;
#endif
}

void Session::xrToggleKeyboard()
{
#ifdef HAVE_OPENXR
    if (m_XrContext != nullptr) {
        m_XrContext->requestKeyboardToggle();
        return;
    }
#endif
    SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION, "[VIPLE-XR] keyboard toggle ignored: no XR session");
}

void Session::xrRecenter()
{
#ifdef HAVE_OPENXR
    if (m_XrContext != nullptr) {
        m_XrContext->requestRecenter();
        return;
    }
#endif
    SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION, "[VIPLE-XR] recenter ignored: no XR session");
}

// ── §VR-HOST-ACTION（2026-12-07）──
// VR 介面為了主機上的 Steam 對話框開的 XR 桌面（--vr-host-action）：每 2 秒查一次 /viplevrhold（背景執行緒），
// 主迴圈每一輪來拿結果。結果放在檔案層級的 atomic：背景查詢回來時 Session 可能已經不在了
namespace {
std::atomic<int> s_HostHoldResult{-1};       // 最新一次查詢的 VrHostHold::State；-1＝沒有新結果
std::atomic<bool> s_HostHoldInFlight{false};
uint32_t s_HostHoldNextMs = 0;               // 以下都是主執行緒專用（子行程只跑一場，不必重設）
int s_HostHoldLastState = -1;
uint32_t s_HostHoldNextToastMs = 0;
int s_HostHoldToastCount = 0;
bool s_HostHoldReadySent = false;
constexpr uint32_t kHostHoldPollMs = 2000;

// 回傳剛拿到的結果（VrHostHold::State 的整數值），沒有新結果回 -1。到時間就再送一次查詢
int hostHoldChildPoll(NvComputer* computer)
{
    const int got = s_HostHoldResult.exchange(-1, std::memory_order_acq_rel);
    const uint32_t now = SDL_GetTicks();
    if (computer != nullptr && !s_HostHoldInFlight.load(std::memory_order_acquire) &&
            (s_HostHoldNextMs == 0 || SDL_TICKS_PASSED(now, s_HostHoldNextMs))) {
        s_HostHoldNextMs = now + kHostHoldPollMs;
        VrHostHold::Target target;
        {
            QReadLocker lock(&computer->lock);
            target.address = computer->activeAddress;
            target.httpsPort = computer->activeHttpsPort;
            target.serverCert = computer->serverCert;
        }
        if (target.valid()) {
            s_HostHoldInFlight.store(true, std::memory_order_release);
            QThreadPool::globalInstance()->start([target]() {
                const VrHostHold::Status st = VrHostHold::query(target, false);
                s_HostHoldResult.store(static_cast<int>(st.state), std::memory_order_release);
                s_HostHoldInFlight.store(false, std::memory_order_release);
            });
        }
    }
    return got;
}
}  // namespace

// ── §XR-HOTKEYS／§XR-SCREEN-SIZE（2026-12-01）──
// 使用者 12-01：「VR 做平面串流時，要可以調整虛擬螢幕尺寸，快捷鍵最好是 shift+ctrl+alt+"+" 跟 "-"」「將所有快捷鍵列在虛擬螢幕下方，
// 要根據當時使用的輸入工具來切換快捷鍵種類」。
// 說明面板的預設（設定 xrhotkeyhelp＝自動）：XR 桌面起來後顯示 10 秒；換了輸入工具顯示 6 秒；按住組合鍵的前綴（Ctrl+Alt+Shift、
// Back+LB+RB、View+L1+R1、頭盔的選單鍵）時一直顯示；組合鍵「開關說明」＝常駐／收起（這一場）。「一律顯示」＝除非收起都在；
// 「關閉」＝只有用組合鍵叫出來才顯示。
#ifdef HAVE_OPENXR
namespace {
struct XrHelpState {
    bool active = false;
    int scalePct = xrhotkeys::kScaleDefaultPct;
    int renderPct = 0;          // §VR-RSCALE-AUTO：server 回報的建議算圖比例（0＝還不知道）
    int mode = 0;
    xrhotkeys::Tracker tracker;
    int manual = -1;            // -1＝沒有手動、0＝收起、1＝常駐
    uint32_t untilMs = 0;       // 自動顯示到這個時刻
    uint32_t prefixMask = 0;    // 按著前綴的輸入工具（1 << Kind）
    uint32_t lastVrMs = 0;
    uint32_t lastScMs = 0;
    bool sentVisible = false;
    int shownKind = -1;
    int shownPct = -1;
    int shownRenderPct = -1;
    bool kbPrefix = false;
};
XrHelpState s_XrHelp;
}  // namespace

// §VR-RSCALE-AUTO：handleVrMessage 在檔案前段就要把 server 回報的算圖比例交給說明面板。
void xrHelpSetRenderPct(int pct) {
    s_XrHelp.renderPct = pct;
}
#endif

void Session::xrHelpStart(bool isRebuild)
{
#ifdef HAVE_OPENXR
    if (m_XrContext == nullptr) {
        return;
    }
    QSettings settings;
    // 重建（X5）沿用這一場的狀態（目前大小、手動開關）；新的一場一律從設定重讀——平面介面同一個行程會跑好幾場
    const bool rebuild = isRebuild && s_XrHelp.active;
    if (!rebuild) {
        s_XrHelp = XrHelpState();
        s_XrHelp.scalePct = xrhotkeys::clampScalePct(settings.value(QLatin1String(xrhotkeys::kPrefScreenScale), xrhotkeys::kScaleDefaultPct).toInt());
        s_XrHelp.mode = qBound(0, settings.value(QLatin1String(xrhotkeys::kPrefHelpMode), 0).toInt(), 2);
        s_XrHelp.tracker.force(xrhotkeys::Kind::VrController);
        s_XrHelp.untilMs = SDL_GetTicks() + 10000;
        s_XrHelp.active = true;
    }
    s_XrHelp.sentVisible = false;
    s_XrHelp.shownKind = -1;
    s_XrHelp.shownPct = -1;
    s_XrHelp.shownRenderPct = -1;
    if (s_XrHelp.scalePct != xrhotkeys::kScaleDefaultPct || rebuild) {
        m_XrContext->setDesktopScreenScale(s_XrHelp.scalePct);
    }
    xrhotkeys::g_Active.store(true, std::memory_order_relaxed);
    SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION, "[VIPLE-XR-HOTKEYS] xr-desktop hotkeys on: screen %d%%, help mode %d%s",
                s_XrHelp.scalePct, s_XrHelp.mode, rebuild ? " (rebuild)" : "");
    xrHelpTick();
#else
    Q_UNUSED(isRebuild);
#endif
}

void Session::xrHotkeyAction(int action, int source)
{
#ifdef HAVE_OPENXR
    if (!s_XrHelp.active || m_XrContext == nullptr) {
        return;
    }
    const uint32_t now = SDL_GetTicks();
    if (source >= 0 && source < static_cast<int>(xrhotkeys::Kind::Count)) {
        s_XrHelp.tracker.note(static_cast<xrhotkeys::Kind>(source), now);
    }
    switch (static_cast<xrhotkeys::Action>(action)) {
    case xrhotkeys::Action::SizeUp:
    case xrhotkeys::Action::SizeDown: {
        const int dir = static_cast<xrhotkeys::Action>(action) == xrhotkeys::Action::SizeUp ? 1 : -1;
        const int pct = xrhotkeys::stepScalePct(s_XrHelp.scalePct, dir);
        SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION, "[VIPLE-XR-HOTKEYS] screen size %d%% -> %d%% (%s)", s_XrHelp.scalePct, pct,
                    xrhotkeys::kindName(static_cast<xrhotkeys::Kind>(source)));
        s_XrHelp.scalePct = pct;
        QSettings().setValue(QLatin1String(xrhotkeys::kPrefScreenScale), pct);
        m_XrContext->setDesktopScreenScale(pct);
        m_XrContext->showToast(pct >= xrhotkeys::kScaleMaxPct ? tr("Screen size: %1% (largest)").arg(pct)
                               : pct <= xrhotkeys::kScaleMinPct ? tr("Screen size: %1% (smallest)").arg(pct)
                                                                : tr("Screen size: %1%").arg(pct),
                               1500);
        break;
    }
    case xrhotkeys::Action::Recenter:
        xrRecenter();
        break;
    case xrhotkeys::Action::Help: {
        const bool wasVisible = s_XrHelp.sentVisible;
        s_XrHelp.manual = wasVisible ? 0 : 1;
        s_XrHelp.untilMs = 0;
        SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION, "[VIPLE-XR-HOTKEYS] help panel %s by %s", wasVisible ? "hidden" : "pinned",
                    xrhotkeys::kindName(static_cast<xrhotkeys::Kind>(source)));
        break;
    }
    case xrhotkeys::Action::Quit: {
        SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION, "[VIPLE-XR-HOTKEYS] quit combo (%s)", xrhotkeys::kindName(static_cast<xrhotkeys::Kind>(source)));
        SDL_Event ev = {};
        ev.type = SDL_QUIT;
        ev.quit.timestamp = SDL_GetTicks();
        SDL_PushEvent(&ev);
        break;
    }
    default:
        break;
    }
    xrHelpTick();
#else
    Q_UNUSED(action);
    Q_UNUSED(source);
#endif
}

void Session::xrHotkeyPrefix(bool held, int source)
{
#ifdef HAVE_OPENXR
    if (!s_XrHelp.active || source < 0 || source >= static_cast<int>(xrhotkeys::Kind::Count)) {
        return;
    }
    const uint32_t bit = 1u << source;
    s_XrHelp.prefixMask = held ? (s_XrHelp.prefixMask | bit) : (s_XrHelp.prefixMask & ~bit);
    if (held) {
        s_XrHelp.tracker.note(static_cast<xrhotkeys::Kind>(source), SDL_GetTicks());
    }
    xrHelpTick();
#else
    Q_UNUSED(held);
    Q_UNUSED(source);
#endif
}

void Session::xrHelpNoteEvent(const SDL_Event& ev)
{
#ifdef HAVE_OPENXR
    if (!s_XrHelp.active) {
        return;
    }
    const uint32_t now = SDL_GetTicks();
    switch (ev.type) {
    case SDL_KEYDOWN:
    case SDL_KEYUP: {
        s_XrHelp.tracker.note(xrhotkeys::Kind::Keyboard, now);
        const SDL_Keymod m = SDL_GetModState();
        const bool held = (m & KMOD_CTRL) && (m & KMOD_ALT) && (m & KMOD_SHIFT);
        if (held != s_XrHelp.kbPrefix) {
            s_XrHelp.kbPrefix = held;
            xrHotkeyPrefix(held, static_cast<int>(xrhotkeys::Kind::Keyboard));
        }
        break;
    }
    case SDL_MOUSEBUTTONDOWN:
    case SDL_MOUSEWHEEL:
        s_XrHelp.tracker.note(xrhotkeys::Kind::Keyboard, now);
        break;
    case SDL_CONTROLLERBUTTONDOWN:
    case SDL_CONTROLLERAXISMOTION: {
        if (ev.type == SDL_CONTROLLERAXISMOTION && std::abs(static_cast<int>(ev.caxis.value)) < 16000) {
            break;
        }
        const SDL_JoystickID id = ev.type == SDL_CONTROLLERBUTTONDOWN ? ev.cbutton.which : ev.caxis.which;
        SDL_GameController* gc = SDL_GameControllerFromInstanceID(id);
        const bool sc = gc != nullptr && SDL_GameControllerGetVendor(gc) == 0x28DE && SDL_GameControllerGetProduct(gc) != 0x11FF;
        s_XrHelp.tracker.note(sc ? xrhotkeys::Kind::SteamController : xrhotkeys::Kind::Gamepad, now);
        break;
    }
    default:
        break;
    }
#else
    Q_UNUSED(ev);
#endif
}

void Session::xrHelpTick()
{
#ifdef HAVE_OPENXR
    if (!s_XrHelp.active || m_XrContext == nullptr) {
        return;
    }
    const uint32_t now = SDL_GetTicks();
    const uint32_t vr = m_XrContext->controllerActivityMs();
    if (vr != 0 && vr != s_XrHelp.lastVrMs) {
        s_XrHelp.lastVrMs = vr;
        s_XrHelp.tracker.note(xrhotkeys::Kind::VrController, now);
    }
    const uint32_t sc = xrhotkeys::g_ScActivityMs.load(std::memory_order_relaxed);
    if (sc != 0 && sc != s_XrHelp.lastScMs) {
        s_XrHelp.lastScMs = sc;
        s_XrHelp.tracker.note(xrhotkeys::Kind::SteamController, now);
    }
    s_XrHelp.tracker.tick(now);
    xrhotkeys::Kind kind = s_XrHelp.tracker.current();
    if (kind == xrhotkeys::Kind::VrController && m_VrPadModeOn) {
        kind = xrhotkeys::Kind::VrPadMode;
    }
    // 換了輸入工具：自動模式下再顯示 6 秒（使用者收起來的不再自動出現）
    if (s_XrHelp.shownKind >= 0 && static_cast<int>(kind) != s_XrHelp.shownKind && s_XrHelp.manual != 0) {
        s_XrHelp.untilMs = now + 6000;
    }
    const bool prefix = s_XrHelp.prefixMask != 0;
    bool visible = false;
    switch (static_cast<xrhotkeys::HelpMode>(s_XrHelp.mode)) {
    case xrhotkeys::HelpMode::Always:
        visible = s_XrHelp.manual != 0 || prefix;
        break;
    case xrhotkeys::HelpMode::Off:
        visible = s_XrHelp.manual == 1;
        break;
    default:
        visible = s_XrHelp.manual == 1 || prefix ||
                  (s_XrHelp.manual != 0 && s_XrHelp.untilMs != 0 && !SDL_TICKS_PASSED(now, s_XrHelp.untilMs));
        break;
    }
    const bool contentChanged = static_cast<int>(kind) != s_XrHelp.shownKind || s_XrHelp.scalePct != s_XrHelp.shownPct ||
                                s_XrHelp.renderPct != s_XrHelp.shownRenderPct;
    if (visible && contentChanged) {
        const QImage img = xrhotkeys::renderPanel(kind, s_XrHelp.scalePct, m_XrContext->shellImageFormat(), s_XrHelp.renderPct);
        m_XrContext->setHelpPanel(img, true);
        // dev（--xr-dump-keyboard <png>）：說明面板的貼圖也存一張（每一種輸入工具第一次出現時），無人驗看得到內容
        if (!m_Preferences->xrDumpKeyboardPath.isEmpty()) {
            static uint32_t s_Dumped = 0;
            if (!(s_Dumped & (1u << static_cast<int>(kind)))) {
                s_Dumped |= 1u << static_cast<int>(kind);
                QString path = m_Preferences->xrDumpKeyboardPath;
                const int dot = path.lastIndexOf(QLatin1Char('.'));
                path.insert(dot > 0 ? dot : path.size(), QStringLiteral("-hotkeys-") + QLatin1String(xrhotkeys::kindName(kind)));
                SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION, "[VIPLE-XR-HOTKEYS] dev dump %s (%s)", qUtf8Printable(path),
                            img.save(path, "PNG") ? "ok" : "FAILED");
            }
        }
        SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION, "[VIPLE-XR-HOTKEYS] help panel: %s, screen %d%%", xrhotkeys::kindName(kind),
                    s_XrHelp.scalePct);
        s_XrHelp.shownKind = static_cast<int>(kind);
        s_XrHelp.shownPct = s_XrHelp.scalePct;
        s_XrHelp.shownRenderPct = s_XrHelp.renderPct;
    }
    else if (!visible && s_XrHelp.shownKind != static_cast<int>(kind)) {
        // 收著的時候也記下目前的種類（下一次出現時不會把「換了工具」誤判成要自動顯示）
        if (s_XrHelp.shownKind < 0) {
            s_XrHelp.shownKind = static_cast<int>(kind);
        }
    }
    if (visible != s_XrHelp.sentVisible) {
        s_XrHelp.sentVisible = visible;
        m_XrContext->setHelpPanel(QImage(), visible);
        SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION, "[VIPLE-XR-HOTKEYS] help panel %s", visible ? "shown" : "hidden");
    }
#endif
}

void Session::vrStatusReset()
{
    const QString mode = QSettings().value(QLatin1String(xrstatus::kPrefKey)).toString();
    const bool perfOverlay = m_Preferences != nullptr && m_Preferences->showPerformanceOverlay;
    s_VrStatus = VrStatusState();
    s_VrStatus.prefPerfOverlay = perfOverlay;
    s_VrStatus.vis = xrstatus::Visibility(xrstatus::resolveMode(mode.toStdString(), perfOverlay));
    xrstatus::live().reset();
}

void Session::vrStatusToggle(const char* source)
{
    const bool pinned = s_VrStatus.vis.toggle();
    SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION, "[VIPLE-VR-HUD] panel %s by %s (this session only)", pinned ? "pinned" : "hidden", source);
    vrStatusTick();
}

void Session::vrStatusTick()
{
    if (!(m_StreamConfig.vrFlags & VIPLE_VR_SF_ENABLED) || !m_VrSession.valid || NetBench::config().active()) {
        return;
    }
    VrStatusState& v = s_VrStatus;
    const uint32_t now = SDL_GetTicks();
    const int dtMs = v.lastTickMs != 0 ? static_cast<int>(now - v.lastTickMs) : 0;
    v.lastTickMs = now != 0 ? now : 1;

    uint64_t frames = 0;
    bool blocked = false;
#ifdef HAVE_OPENXR
    if (m_XrContext != nullptr) {
        frames = m_XrContext->pcvrNewFrames();
        blocked = !m_XrContext->statusPanelAllowed();
    }
#endif
    if (frames > 0 && v.firstFrameMs == 0) {
        v.firstFrameMs = now != 0 ? now : 1;
    }
    // 「真正的遊戲畫面」＝主機說遊戲接上了、之後又換上了新影像。很舊的主機不送那則狀態：有影像 60 秒之後就當作是
    const bool gameShown = v.hostActive ? frames > v.framesAtActive : (v.firstFrameMs != 0 && now - v.firstFrameMs > 60000);
#ifdef HAVE_OPENXR
    if (gameShown && m_XrContext != nullptr) {
        m_XrContext->endLoadingTip();  // §TIPS：看得到遊戲了（之前是黑幀）
    }
#endif

    uint32_t changed = 0;
    // 主迴圈沒有事件時約 1 秒醒一次：門檻略小於 1 秒，不會變成兩秒才收一次
    if (!v.haveSample || v.resample || now - v.lastSampleMs >= 950) {
        v.lastSampleMs = now;
        v.resample = false;
        xrstatus::State s;
        // 影像
        const QString codec = m_VrSession.codec == QLatin1String("hevc")       ? QStringLiteral("HEVC")
                              : m_VrSession.codec == QLatin1String("av1")      ? QStringLiteral("AV1")
                              : m_VrSession.codec == QLatin1String("h264")     ? QStringLiteral("H.264")
                              : m_VrSession.codec == QLatin1String("pyrowave") ? QStringLiteral("PyroWave")
                                                                               : m_VrSession.codec.toUpper();
        qstrncpy(s.codec, codec.toLatin1().constData(), sizeof(s.codec));
        xrstatus::Live::Xr x;
        xrstatus::Live::Decoder d;
        xrstatus::live().read(xrstatus::Live::steadyMs(), &x, &d);
        const bool xrStale = !x.valid && v.haveSample;
        const bool hostStale = v.haveHostStats && (now - v.lastHostStatsMs > 5000);
        if (x.valid) {
            // 更新率會在場次中變（§VR-RATE-HZ 換面板、§VR-RATE-AUTO 半速），看這一刻量到的，不是 /launch 的值
            s.streamHz = v.rate.update(x.panelHz, x.div, m_VrLaunch.displayHz > 0 ? m_VrLaunch.displayHz : m_VrLaunch.refreshHz);
            s.halfRate = x.div > 1;
            s.synth = x.synth;
            s.synthPaused = x.synthPaused;
            s.latencyMs = x.latencyUs > 0 ? static_cast<int>((x.latencyUs + 500) / 1000) : -1;
        }
        else if (v.haveSample) {
            // 資料暫時沒更新（例如主機重啟遊戲、短暫卡頓）：保留最後一筆顯示，並標記為舊資料
            s.streamHz = v.cur.streamHz;
            s.halfRate = v.cur.halfRate;
            s.synth = v.cur.synth;
            s.synthPaused = v.cur.synthPaused;
            s.latencyMs = v.cur.latencyMs;
        }
        else if (!m_XrPcvr) {
            s.streamHz = m_VrSession.refreshHz;  // 模擬頭盔：沒有面板可量
        }
        s.stale = v.haveSample && (xrStale || hostStale);
        if (m_XrPcvr) {
            // 頭盔真正換上新影像的張數。收到通知提早收集時間隔太短，沿用上一個值
            const uint32_t fpsMs = now - v.lastFpsMs;
            s.shownFps = v.cur.shownFps;
            if (v.lastFpsMs == 0 || fpsMs >= 900) {
                if (v.lastFpsMs != 0 && frames >= v.lastFrames) {
                    s.shownFps = static_cast<int>(((frames - v.lastFrames) * 1000 + fpsMs / 2) / fpsMs);
                    // 收集的時刻與顯示格不同步，每秒會差一張：不要寫成 145 / 144
                    if (std::abs(s.shownFps - s.streamHz) <= 1) {
                        s.shownFps = s.streamHz;
                    }
                }
                v.lastFpsMs = now != 0 ? now : 1;
                v.lastFrames = frames;
            }
        }
        // 解析度
        s.tiles = m_VrSession.tileW > 0;
        s.eyeW = s.tiles ? m_VrSession.tileW : m_VrSession.packedWidth / 2;
        s.eyeH = s.tiles ? m_VrSession.tileH : m_VrSession.packedHeight;
        if (v.host.renderW > 0) {
            s.renderW = v.host.renderW;
            s.renderH = v.host.renderH;
            s.renderMeasured = v.host.renderMeasured;
        }
        else if (s.tiles) {
            s.renderW = m_VrSession.tileRenderW;  // 協商時主機要遊戲用的尺寸
            s.renderH = m_VrSession.tileRenderH;
        }
        else if (v.rscalePct > 0) {
            s.renderW = s.eyeW * v.rscalePct / 100;  // §VR-RSCALE-AUTO 的比例＝每眼算圖尺寸／串流尺寸
            s.renderH = s.eyeH * v.rscalePct / 100;
        }
        // 注視點、顯示卡
        xrstatus::mergeFovea(s, v.host, m_VrLaunch.fovea > 100,
                             m_VrSession.tileW > 0 || m_VrSession.fovea > 100 || m_VrSession.foveaInsetU0 > 0);
        s.gpuMode = static_cast<xrstatus::DualMode>(qBound(0, m_VrLaunch.dualGpuMode, 2));
        xrstatus::mergeGpu(s, v.host, m_VrSession.dualEye, m_VrLaunch.offeredDual(), v.stoppedReason, v.unavailReason);
        // 連線
        s.recvMbps = d.valid ? static_cast<int>(d.recvMbps + 0.5) : (v.haveSample ? v.cur.recvMbps : -1);
        const int targetKbps = v.host.targetKbps > 0 ? v.host.targetKbps : v.hzTargetKbps;
        s.targetMbps = targetKbps > 0 ? (targetKbps + 500) / 1000 : -1;
        s.dropped10s = static_cast<int>((std::min<uint32_t>)(d.dropped10s, 99999u));
        s.decoderStalls = xrstatus::live().decoderStalls();
        QString hostAddress;
        {
            QReadLocker computerLock(&m_Computer->lock);
            hostAddress = m_Computer->activeAddress.address();
        }
        if (LiVrLinkOnDedicated() == 1) {
            s.link = xrstatus::Link::Hotspot;
            s.hotspotBand = v.hotspotBand;
        }
        else if (TailscalePath::isTailscaleAddress(hostAddress)) {
            const int path = TailscalePath::pathState();
            s.link = path == 1 ? xrstatus::Link::TailscaleDirect : path == 2 ? xrstatus::Link::TailscaleRelay : xrstatus::Link::Unknown;
        }
        else if (m_ViaVpn) {
            s.link = xrstatus::Link::Vpn;
        }
        else {
            if (v.lastLinkMs == 0 || now - v.lastLinkMs >= 5000) {
                v.lastLinkMs = now != 0 ? now : 1;
                v.localLink = probeLocalLink(hostAddress);
            }
            s.link = v.localLink;
        }

        // §VR-HUD T56：判斷「現在不順是誰的問題」
        uint32_t repaired10s = 0;
        {
            VR_REPAIR_STATS rs = {};
            if (LiGetVrRepairStats(&rs)) {
                const uint32_t delta = v.haveRepairTotal && rs.repaired >= v.lastRepairTotal ? rs.repaired - v.lastRepairTotal : 0u;
                v.lastRepairTotal = rs.repaired;
                v.haveRepairTotal = true;
                v.repairs[v.repairAt].ms = now;
                v.repairs[v.repairAt].n = delta;
                v.repairAt = (v.repairAt + 1) % (sizeof(v.repairs) / sizeof(v.repairs[0]));
            }
            for (const auto& e : v.repairs) {
                if (e.ms != 0 && now >= e.ms && now - e.ms <= 10000u) {
                    repaired10s += e.n;
                }
            }
        }
        xrstatus::CauseSignals cs;
        const bool haveCauseSignals = x.valid || !m_XrPcvr;
        cs.valid = gameShown && haveCauseSignals && s.streamHz > 0 && !s.stale;
        const bool serverLoading =
            v.haveServerState && v.serverState != VIPLE_VR_STATE_HMD_ACTIVE && v.serverState != VIPLE_VR_STATE_STUB_ECHO;
        const bool hostHint = v.hostHintUntilMs != 0 && static_cast<int32_t>(now - v.hostHintUntilMs) < 0;
        cs.hostSuppressed = !gameShown || serverLoading || hostHint;
        // 主機主要送重複幀（暫停、靜態畫面）：不可以當成主機跟不上
        cs.hostStatic = d.valid && d.hostRepeatRatio >= 0.5;
        cs.streamHz = s.streamHz;
        cs.panelHz = v.rate.panelHz();
        cs.shownFps = s.shownFps;
        cs.receivedFps = d.valid && d.receivedFps >= 0.0 ? static_cast<int>(std::lround(d.receivedFps)) : -1;
        cs.hostSuppliedFps = -1;
        if (x.valid && x.slotsValid) {
            cs.hostMissedSlots = x.hostSlots15s;
            cs.networkSlots = x.networkSlots15s;
            cs.headsetSlots = x.headsetSlots15s;
        }
        cs.hostMs = d.valid && d.hostLatencyMs >= 0.0 ? static_cast<int>(std::lround(d.hostLatencyMs)) : -1;
        cs.dropped10s = s.dropped10s;
        cs.repaired10s = static_cast<int>((std::min)(repaired10s, 99999u));
        {
            uint32_t rtt = 0, variance = 0;
            cs.rttMs = LiGetEstimatedRttInfo(&rtt, &variance) && rtt > 0 ? static_cast<int>(rtt) : -1;
        }
        cs.decodeMs = x.valid ? x.decodeMs : -1;
        cs.renderMs = x.valid ? x.renderMs : -1;
        cs.synthPaused = s.synthPaused;
        cs.headsetLate = false;
        const xrstatus::Cause newCause = v.cause.update(now, cs);
        s.cause = newCause;
        if (newCause != v.lastLoggedCause) {
            SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                        "[VIPLE-VR-HUD] cause=%s fps=%d/%d rx=%d host15s=%d net15s=%d headset15s=%d | hostMs=%d "
                        "dropped10s=%d repaired10s=%d rtt=%d decodeMs=%d renderMs=%d busy=%d static=%d",
                        xrstatus::causeName(newCause), s.shownFps, s.streamHz, cs.receivedFps, cs.hostMissedSlots, cs.networkSlots,
                        cs.headsetSlots, cs.hostMs, cs.dropped10s, cs.repaired10s, cs.rttMs, cs.decodeMs, cs.renderMs,
                        cs.hostSuppressed ? 1 : 0, cs.hostStatic ? 1 : 0);
            v.lastLoggedCause = newCause;
        }
        changed = v.changes.update(s);
        v.cur = s;
        v.haveSample = true;
        v.drawn = false;
    }

    const bool visible = v.vis.tick(dtMs, gameShown, blocked, changed, v.cur.cause != xrstatus::Cause::Normal);
    const bool wantVisible = v.vis.wantVisible();

    // 顯示／隱藏狀態或原因改變時立刻印一行，方便從 log 查「為什麼沒出現」
    {
        xrstatus::BlockReason blockReason = xrstatus::BlockReason::NoSwapchain;
#ifdef HAVE_OPENXR
        if (m_XrContext != nullptr) {
            blockReason = m_XrContext->statusPanelBlockReason();
        }
#endif
        const xrstatus::HideReason hideReason = v.vis.hideReason();
        if (!v.visLogged || visible != v.lastVisShown || static_cast<int>(hideReason) != v.lastVisReason ||
            static_cast<int>(blockReason) != v.lastBlockReason) {
            v.visLogged = true;
            v.lastVisShown = visible;
            v.lastVisReason = static_cast<int>(hideReason);
            v.lastBlockReason = static_cast<int>(blockReason);
            const char* reasonStr = visible ? "visible"
                                            : (hideReason == xrstatus::HideReason::Blocked ? xrstatus::blockReasonName(blockReason)
                                                                                           : xrstatus::hideReasonName(hideReason));
            const char* manualStr = v.vis.manual() == 1 ? "pinned" : (v.vis.manual() == 0 ? "hidden" : "none");
            SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                        "[VIPLE-VR-HUD] panel %s (reason=%s, mode=%s, manual=%s, perfOverlay=%d)",
                        visible ? "shown" : "hidden", reasonStr, xrstatus::modeName(v.vis.mode()), manualStr,
                        v.prefPerfOverlay ? 1 : 0);
        }
    }

    const auto log = [&v](const char* prefix) {
        const bool panel = xrstatus::g_PanelActive.load(std::memory_order_relaxed);
        SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION, "[VIPLE-VR-HUD] %s%s | panel=%s mode=%s", prefix, xrstatus::logFields(v.cur).c_str(),
                    !panel ? "none" : v.vis.visible() ? "shown" : "hidden", xrstatus::modeName(v.vis.mode()));
    };
    if (changed != 0) {
        static const char* const kRows[xrstatus::kRowCount] = {"video", "resolution", "foveation", "graphics cards", "connection"};
        std::string what;
        for (int r = 0; r < xrstatus::kRowCount; r++) {
            if (changed & (1u << r)) {
                what += (what.empty() ? "" : ", ") + std::string(kRows[r]);
            }
        }
        log(("changed (" + what + "): ").c_str());
        v.lastLogMs = now;
    }
    else if (now - v.lastLogMs >= 10000) {
        log("");
        v.lastLogMs = now;
    }

#ifdef HAVE_OPENXR
    if (m_XrContext == nullptr) {
        return;
    }
    if (v.ctx != m_XrContext) {
        v.ctx = m_XrContext;
        v.sentVisible = false;
        v.drawn = false;
    }
    // 想要顯示（含暫時 blocked 期間）就先畫好並交給 XrContext，解除阻擋的同一格即可出現。
    // --xr-dump-frame（dev）的場次一直畫，.shot 的合成圖才有最新的內容。
    // 沒有 QGuiApplication 就不畫（畫字會讓 Qt 直接 abort，同 XrContext::showToast）
    QImage img;
    if ((wantVisible || visible || !m_Preferences->xrDumpFramePath.isEmpty()) && (!v.drawn || v.drawnMarks != v.vis.marks()) &&
        qobject_cast<QGuiApplication*>(QCoreApplication::instance()) != nullptr) {
        v.drawn = true;
        v.drawnMarks = v.vis.marks();
        img = xrstatus::renderPanel(v.cur, v.drawnMarks);
    }
    if (!img.isNull() || wantVisible != v.sentVisible) {
        m_XrContext->setStatusPanel(img, wantVisible);
        v.sentVisible = wantVisible;
    }
#else
    Q_UNUSED(visible);
#endif
}

#ifdef HAVE_OPENXR
// §VR-KBD-REMEMBER（2026-12-19）：VR 串流的鍵盤這一場被拖過 → 存起來，下一場（含重建）打開時擺回去；拖到不合理的地方
// （背後、丟到遠處）→ 刪掉存檔、回預設。開發用的無人場次（§VR-DEV-NOLEARN 的遮罩、--xr-test-keyboard 的自測拖動、
// --vr-test-input 的合成按鍵）不寫：那些位置不是使用者調的。main thread。
// 寫成檔內的自由函式、不加 Session 成員：session.h 被大量引用，頭盔建置會整個重編
static void xrSaveKeyboardPlacement(XrContext* xr, bool devSession)
{
    if (xr == nullptr) {
        return;
    }
    xrkbplace::Offset off;
    const XrContext::KbPlaceChange change = xr->takeVrKeyboardPlacement(&off);
    if (change == XrContext::KbPlaceChange::None) {
        return;
    }
    if (devSession) {
        SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION, "[VIPLE-VR-KBD] dev session: keyboard position not saved");
        return;
    }
    QSettings settings;
    if (change == XrContext::KbPlaceChange::Save) {
        const std::string v = xrkbplace::format(off);
        settings.setValue(QLatin1String(xrkbplace::kPrefKey), QString::fromStdString(v));
        SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION, "[VIPLE-VR-KBD] keyboard position saved (right %.2f, up %.2f, forward %.2f m)",
                    static_cast<double>(off.right), static_cast<double>(off.up), static_cast<double>(off.fwd));
    }
    else {
        settings.remove(QLatin1String(xrkbplace::kPrefKey));
        SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION, "[VIPLE-VR-KBD] keyboard position cleared (last moved out of range)");
    }
}
#endif

void Session::destroyXrContext()
{
    // M4a R2（dev）：--vr-test-haptic 的注入計時器要在 XrContext 拆除前移除
    if (m_VrTestHapticTimer != 0) {
        SDL_RemoveTimer(m_VrTestHapticTimer);
        m_VrTestHapticTimer = 0;
    }
    // §VR M3a X5：取消尚未觸發的重建計時，並讓已排隊的 SDL_CODE_XR_REBUILD 失效
    if (m_XrRebuildTimer != 0) {
        SDL_RemoveTimer(m_XrRebuildTimer);
        m_XrRebuildTimer = 0;
    }
    m_XrRebuildGeneration++;
#ifdef HAVE_OPENXR
    xrhotkeys::g_Active.store(false, std::memory_order_relaxed);  // §XR-HOTKEYS：不在 XR 桌面就不攔組合鍵
    xrstatus::g_PanelActive.store(false, std::memory_order_relaxed);  // §VR-HUD
    if (m_XrContext != nullptr) {
        // M4a R1：tracking 送出執行緒的樣本來源會呼叫 m_XrContext->sampleHmd，拆之前先停
        m_VrTracking.stop();
        m_XrContext->shutdown();
        // §VR-KBD-REMEMBER：frame thread 已停（或放生），取這一場最後拖到的位置（只有 PCVR 的鍵盤能拖）
        if (m_XrPcvr) {
            xrSaveKeyboardPlacement(m_XrContext, m_VrLaunch.devMask != 0 || !m_Preferences->xrTestKeyboard.isEmpty() ||
                                                     m_Preferences->vrTestInput);
        }
        xrexit::OwnerInput ownerIn;
        ownerIn.ownsContext = true;
        ownerIn.bringUpSucceeded = true;
        ownerIn.shutdownDone = true;
        ownerIn.threadDetached = m_XrContext->frameThreadDetached();
        const xrexit::OwnerPlan ownerPlan = xrexit::planOwner(ownerIn);
        if (ownerPlan.deleteContext) {
            delete m_XrContext;
        }
        else if (ownerPlan.keepLeaked) {
            // §REVIEW-1207／§XR-OWNER：frame thread 或影像 render thread 卡在 runtime 裡被放生，回來時還會碰這個
            // 物件——不刪（只在 runtime 卡死時發生）；之後 bringUp() 會拒絕新場次，不讓下一場再撞上同一個卡住的 runtime。
            SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION, "[VIPLE-XR-WATCHDOG] keeping the XR context alive: a thread was detached");
        }
    }
#endif
    m_XrContext = nullptr;
}

// M4a R1：PCVR 走真 XR。在 initialize()（/launch 之前、串流尺寸決定之前）bring-up，量每眼 FOV／eyeToHead／
// period 填 /launch 參數。失敗回 false（呼叫端退回平面，不變式 5）。
bool Session::setupXrPcvr()
{
#ifdef HAVE_OPENXR
    if (!m_Preferences->xrRuntimeJsonPath.isEmpty()) {
        // §REVIEW-1119：同 setupXrDesktop，log 不印完整路徑。
        const QString xrJson = m_Preferences->xrRuntimeJsonPath;
        const int slash = qMax(xrJson.lastIndexOf(QLatin1Char('/')), xrJson.lastIndexOf(QLatin1Char('\\')));
        qputenv("XR_RUNTIME_JSON", QFile::encodeName(xrJson));
        SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION, "[VIPLE-XR] dev override: XR_RUNTIME_JSON=%s (in-process)",
                    qUtf8Printable(slash >= 0 ? xrJson.mid(slash + 1) : xrJson));
    }
    m_XrPcvr = true;
    m_XrRebuildAttempt = 0;
    QString err;
    if (!createXrContext(false, &err)) {
        m_XrPcvr = false;
        SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION,
                    "[VIPLE-VR-SESSION] PCVR: XR runtime unavailable (%s) - streaming flat (invariant 5)", qUtf8Printable(err));
        vrFallBackToFlat(tr("Could not start VR on this headset (%1). Make sure SteamVR is running, then try again.").arg(err));
        return false;
    }
    XrContext::ViewInfo vi;
    if (!m_XrContext->waitViews(&vi, 3000)) {
        SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION,
                    "[VIPLE-VR-SESSION] PCVR: XR views not available within 3 s - streaming flat (invariant 5)");
        destroyXrContext();
        m_XrPcvr = false;
        vrFallBackToFlat(tr("The headset's VR runtime did not respond in time. Make sure SteamVR is running, then try again."));
        return false;
    }
    // FOV：tan 的絕對值×10000（左、右、上、下；與 M1a 預設一致，server 端一律取絕對值）
    for (int e = 0; e < 2; e++) {
        const XrFovf& f = vi.fov[e];
        const float t[4] = {std::tan(-f.angleLeft), std::tan(f.angleRight), std::tan(f.angleUp), std::tan(-f.angleDown)};
        for (int i = 0; i < 4; i++) {
            m_VrLaunch.fovTan[e * 4 + i] = (int)std::lround(std::clamp(std::fabs(t[i]), 0.01f, 10.0f) * 10000.0f);
        }
        const XrPosef& p = vi.eyeToHead[e];
        m_VrLaunch.eyeToHead[e * 7 + 0] = (int)std::lround(p.position.x * 100000.0f);  // m → mm×100
        m_VrLaunch.eyeToHead[e * 7 + 1] = (int)std::lround(p.position.y * 100000.0f);
        m_VrLaunch.eyeToHead[e * 7 + 2] = (int)std::lround(p.position.z * 100000.0f);
        m_VrLaunch.eyeToHead[e * 7 + 3] = (int)std::lround(p.orientation.x * 10000.0f);
        m_VrLaunch.eyeToHead[e * 7 + 4] = (int)std::lround(p.orientation.y * 10000.0f);
        m_VrLaunch.eyeToHead[e * 7 + 5] = (int)std::lround(p.orientation.z * 10000.0f);
        m_VrLaunch.eyeToHead[e * 7 + 6] = (int)std::lround(p.orientation.w * 10000.0f);
    }
    const float dx = vi.eyeToHead[1].position.x - vi.eyeToHead[0].position.x;
    const float dy = vi.eyeToHead[1].position.y - vi.eyeToHead[0].position.y;
    const float dz = vi.eyeToHead[1].position.z - vi.eyeToHead[0].position.z;
    m_VrLaunch.ipd = (int)std::lround(std::sqrt(dx * dx + dy * dy + dz * dz) * 100000.0f);
    // Hz：夾在協定範圍（Monado null compositor 等測試 runtime 可能低於 60）
    int hz = (int)std::lround(vi.refreshHz);
    const int measuredHz = hz;
    hz = std::clamp(hz, (int)VIPLE_VR_HZ_MIN, (int)VIPLE_VR_HZ_MAX);
    m_VrLaunch.refreshHz = hz;
    m_VrLaunch.periodNs = (measuredHz == hz && vi.periodNs > 0) ? (qint64)vi.periodNs : 1000000000LL / hz;
    // §VR-HALF-RATE（2026-10-08）：遊戲與串流跑顯示更新率的一半（頭盔照樣全速顯示，沒有新畫面的那一格重送上一張，
    // 轉動由頭盔的重投影補）。算圖、編碼、傳輸、解碼的負擔都減半；補幀（合成中間那一格）建立在這個模式上。
    s_VrTrackingHz = hz;  // 追蹤樣本照顯示更新率送（半速串流時不跟著減半）
    if (m_Preferences->vrHalfRate && hz / 2 >= (int)VIPLE_VR_HZ_MIN) {
        m_VrLaunch.refreshHz = hz / 2;
        m_VrLaunch.periodNs *= 2;
        // vrDispHz：host 的姿態預測要知道頭盔實際的顯示更新率（vrHz 這時是串流的）。沒減半時維持 0＝不帶：
        // m_VrLaunch 每次 decideVrRequest() 都重新建構，不會留著上一次的值
        m_VrLaunch.displayHz = hz;
        m_XrContext->setPcvrStreamDiv(2);  // 串流一幀佔兩個顯示格
        SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION, "[VIPLE-VR-SESSION] half-rate: display %d Hz, stream %d Hz", hz, hz / 2);
    }
    else {
        // §VR-RATE-AUTO：每一場從全速開始（上一場可能停在自動半速）
        m_XrContext->setPcvrStreamDiv(1);
        // §VR-RATE-HZ：這一場的更新率交給「降面板更新率」的判斷器（XrContext 只在自動的場次用；量到的值被夾過時不用）
        m_XrContext->resetPcvrRate(measuredHz == hz ? static_cast<float>(hz) : 0.0f);
        if (m_Preferences->vrRateAuto && !m_Preferences->vrHalfRate) {
            SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                        "[VIPLE-VR-RATE] automatic frame rate on: %d Hz; moves on the mode table when the host allows it (a lower panel refresh rate first, "
                        "then half rate at %d fps with frame synthesis; the order for this session is in [VIPLE-VR-MODE]), "
                        "plain full/half rate otherwise",
                        hz, hz / 2);
        }
        if (m_Preferences->vrHalfRate && m_Preferences->vrSynth &&
            !xrrate::SynthGate::manualOn(true, true, hz, (int)VIPLE_VR_HZ_MIN)) {
            // §VR-SYNTH-AUTO：選了「半速並補幀」，但半速不成立（顯示更新率的一半低於協定下限）——串流照全速跑、每張只顯示
            // 一格，補出來的那一格永遠不會被顯示。補幀關掉（影像的配置、緩衝回到全速的樣子），也不向 host 要向量
            m_XrContext->setPcvrSynthEnabled(false);
            m_VrLaunch.srvFruc = false;
            SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                        "[VIPLE-VR-SYNTH] half rate is not possible at %d Hz (half would be %d Hz, minimum %d): streaming at full rate, frame synthesis off",
                        hz, hz / 2, (int)VIPLE_VR_HZ_MIN);
        }
    }
    if (!vi.timeConversion) {
        m_VrLaunch.caps &= ~VIPLE_VR_CLIENT_CAP_TRACK_THREAD;  // frameloop 模式
    }
    if (m_XrContext != nullptr && m_XrContext->eyeGazeSupported()) {
        m_VrLaunch.caps |= VIPLE_VR_CLIENT_CAP_GAZE | VIPLE_VR_CLIENT_CAP_GAZE_FOVEA;
    }
#ifdef Q_OS_ANDROID
    else if (m_XrContext != nullptr) {
        // §VR-FOVEA-TILES（Quest）：Quest 3 沒有眼動追蹤。仍然宣告「懂注視點」，host 會開注視點分塊，
        // 但我們在追蹤執行緒改送固定正前方（下面），效果就是固定在畫面中心，而不是整個關掉。
        m_VrLaunch.caps |= VIPLE_VR_CLIENT_CAP_GAZE | VIPLE_VR_CLIENT_CAP_GAZE_FOVEA;
    }
#endif
    m_VrLaunch.caps |= VIPLE_VR_CLIENT_CAP_FOVEA_INSET;  // §VR-FOVEA-INSET：懂分段注視點曲線
    // §VR-FOVEA-TILES：懂「每眼兩塊影像」。要兩個圖層＋直接讀 YUV 平面那一趟才畫得出來：dev 選項把那兩條路關掉時
    // 不宣告，host 就照舊用注視點曲線。2.0.128 起開著補幀也可以（swapchain 兩倍高，下半是合成的那一張、同樣的排法）
    if (m_XrPcvr && !m_Preferences->vrFovSingleLayer && !m_Preferences->vrUnwarpRgb) {
        m_VrLaunch.caps |= VIPLE_VR_CLIENT_CAP_FOVEA_TILES;
    }
    // §VR-DUAL-TILES：一卡一眼（dual=1）時也畫得出分塊：兩眼各畫一半就拼回分塊的版面（xrvideo.cpp）
    if (VrDualEye::offerDualTiles(m_VrLaunch.caps)) {
        m_VrLaunch.caps |= VIPLE_VR_CLIENT_CAP_DUAL_TILES;
    }
    // §VR-DUAL-MV：一卡一眼的場次也會用主機的協力向量補幀（要不要向量照舊看 vrSrvFruc／vrMvHalf）
    if (VrDualEye::offerDualMv(m_XrPcvr)) {
        m_VrLaunch.caps |= VIPLE_VR_CLIENT_CAP_DUAL_MV;
    }
    // §VR-PLAYAREA：真實遊玩區與坐姿零點交給 server 的 chaperone（拿不到就不帶，server 用預設值）
    float areaW = 0.0f, areaD = 0.0f;
    if (m_XrContext->playAreaBounds(&areaW, &areaD)) {
        m_VrLaunch.playAreaWidthMm = (int)std::lround(areaW * 1000.0f);
        m_VrLaunch.playAreaDepthMm = (int)std::lround(areaD * 1000.0f);
    }
    float seatPos[3] = {};
    float seatYaw = 0.0f;
    if (m_XrContext->seatedPose(seatPos, &seatYaw)) {
        m_VrLaunch.hasSeated = true;
        for (int i = 0; i < 3; i++) {
            m_VrLaunch.seatedPosMm[i] = (int)std::lround(seatPos[i] * 1000.0f);
        }
        m_VrLaunch.seatedYawMdeg = (int)std::lround(seatYaw * 57295.7795f);
    }
    SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                "[VIPLE-VR-SESSION] PCVR XR measured: space=%s tracking=%s hz=%.2f%s period=%lld ns recommended=%ux%u "
                "ipd=%.2f mm fov L[%.1f %.1f %.1f %.1f] R[%.1f %.1f %.1f %.1f] deg%s -> launch eye=%dx%d hz=%d",
                qUtf8Printable(vi.trackingSpace), vi.timeConversion ? "thread" : "frameloop",
                (double)vi.refreshHz, measuredHz != hz ? " (clamped)" : "", (long long)m_VrLaunch.periodNs,
                vi.recommendedWidth, vi.recommendedHeight, m_VrLaunch.ipd / 100.0,
                vi.fov[0].angleLeft * 57.29578, vi.fov[0].angleRight * 57.29578, vi.fov[0].angleUp * 57.29578,
                vi.fov[0].angleDown * 57.29578, vi.fov[1].angleLeft * 57.29578, vi.fov[1].angleRight * 57.29578,
                vi.fov[1].angleUp * 57.29578, vi.fov[1].angleDown * 57.29578,
                m_Preferences->vrOverscanDeg > 0.0 ? qUtf8Printable(QString(" (incl. dev overscan %1 deg per side)").arg(m_Preferences->vrOverscanDeg)) : "",
                m_VrLaunch.eyeWidth, m_VrLaunch.eyeHeight, m_VrLaunch.refreshHz);
    return true;
#else
    return false;
#endif
}

bool Session::startConnectionAsync()
{
    // §STREAM-ID：這一次發起一個新編號。/launch 與 /resume 都走這裡；vrForce 重試與 relay 備援沿用同一筆。
    m_VipleStreamId = makeVipleStreamId();
    m_VipleStreamStarted = false;
    s_VrHapticSeenCb[0].store(0);  // §REVIEW-1111：新的一場，host 的 eventId 重新起算
    s_VrHapticSeenCb[1].store(0);
    // The UI should have ensured the old game was already quit
    // if we decide to stream a different game.
    {
        int currentGameId = 0;
        {
            QReadLocker computerLock(&m_Computer->lock);  // §REVIEW-1215 R057
            currentGameId = m_Computer->currentGameId;
        }
        Q_ASSERT(currentGameId == 0 || currentGameId == m_App.id);
    }

    setupXrDesktop();  // §VR M3a X1：/launch、relay 之前
    applyXrDesktopAutoFps();  // §H.4-AUTO：XR 桌面自動更新率＝runtime 實際值（/launch 之前）

    bool enableGameOptimizations;
    // §REVIEW-1215 R057：isNvidiaServerSoftware 與 displayModes 一起在讀鎖內複製。
    bool hostIsNvidia = false;
    QVector<NvDisplayMode> hostModesCopy;  // §REVIEW-1111（第二輪）：鎖內複製再走訪
    {
        QReadLocker computerLock(&m_Computer->lock);
        hostIsNvidia = m_Computer->isNvidiaServerSoftware;
        if (hostIsNvidia) {
            hostModesCopy = m_Computer->displayModes;
        }
    }
    if (hostIsNvidia) {
        // GFE will set all settings to 720p60 if it doesn't recognize
        // the chosen resolution. Avoid that by disabling SOPS when it
        // is not streaming a supported resolution.
        enableGameOptimizations = false;
        for (const NvDisplayMode &mode : std::as_const(hostModesCopy)) {
            if (mode.width == m_StreamConfig.width &&
                    mode.height == m_StreamConfig.height) {
                SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                            "Found host supported resolution: %dx%d",
                            mode.width, mode.height);
                enableGameOptimizations = m_Preferences->gameOptimizations;
                break;
            }
        }
    }
    else {
        // Always send SOPS to Sunshine because we may repurpose the
        // option to control whether the display mode is adjusted
        enableGameOptimizations = m_Preferences->gameOptimizations;
    }

    QString rtspSessionUrl;
    bool useRelayForStream = false;
    RelayTcpTunnel *rtspTunnel = nullptr;
    // 這一場成功開場時宣告、之後隧道實際使用的中繼 peer UUID；新的 /launch、/resume 嘗試
    // （含換路備援與重試）會重新產生並在該次請求重新宣告。
    RelayTunnelPeers::Ids declaredRelayPeers;
    auto makeRelayPeerIds = [](const QString &serverUuid) -> RelayTunnelPeers::Ids {
        auto randomHex = []() -> std::string {
            const quint64 v = QRandomGenerator::system()->generate64();
            return QString::number(v, 16).rightJustified(16, QLatin1Char('0')).toStdString();
        };
        return RelayTunnelPeers::make(serverUuid.toStdString(), randomHex(), randomHex());
    };
    // m_UdpTunnel (session member) — survives past startConnectionAsync
    // so the proxy sockets stay up for the whole streaming session.

    // Helper: launch via relay HTTP proxy. Sets rtspSessionUrl + useRelayForStream on success.
    // Returns true on success, false on failure (caller decides how to handle error).
    auto tryRelayLaunch = [&]() -> bool {
        // §REVIEW-1215 R057：uuid／currentGameId 都會被輪詢執行緒在寫鎖裡換掉，進入這個階段先讀鎖內複製。
        QString relayUuid;
        int relayCurrentGameId = 0;
        bool relayMpQuic = false;
        {
            QReadLocker computerLock(&m_Computer->lock);
            relayUuid = m_Computer->uuid;
            relayCurrentGameId = m_Computer->currentGameId;
            relayMpQuic = m_Computer->isMpQuicCapable;
        }
        if (m_Preferences->relayUrl.isEmpty() || relayUuid.isEmpty()) {
            return false;
        }

        // §VR：relay 只能平面串流（rc 以前 VR 視訊強制 RTP/UDP，server 對 relay 路徑回 VR_TRANSPORT_UNSUPPORTED）。
        // §REVIEW-1204 U017#1：以前這裡清掉 vrFlags 改播平面，但串流尺寸已經是 VR 的左右並排、XR 也建好了——host 送平面
        // 畫面、XR 等不到姿態，無頭的頭盔什麼都看不到也不報錯。兩個呼叫點（relay 分支、直連例外後的備援）都已經先擋掉
        // m_VrRequested，這裡只是防線：以後有新的呼叫點漏擋時拒絕走 relay，不要再改播平面
        if (m_VrRequested) {
            SDL_LogError(SDL_LOG_CATEGORY_APPLICATION,
                         "[VIPLE-VR-SESSION] relay launch refused for a VR session (the relay can only stream flat)");
            return false;
        }

        int riKeyId;
        memcpy(&riKeyId, m_StreamConfig.remoteInputAesIv, sizeof(riKeyId));
        riKeyId = qFromBigEndian(riKeyId);

        // §RESUME-STALE（LD-020）：relay 這條的動詞同樣照快取的 currentGameId 選；只能走 relay 時 /serverinfo 是
        // 12 秒才問一次（computermanager.cpp 的 kRelayProxyIntervalMs），快取比直連更容易過期。host 已經沒有 app 在跑時
        // /resume 回 503「No running app to resume」，下面認到就改送 /launch 一次（重試時快取仍是舊值，用旗標指定動詞）。
        bool relayResumeRetriedAsLaunch = false;
        bool relayTlsVerified = false;  // §T59：這次 /launch、/resume 的 relay 連線是不是驗證過的 wss
    retryRelayAsLaunch:
        const bool relayResumeSent = relayCurrentGameId != 0 && !relayResumeRetriedAsLaunch;
        // §Q-DUP（中繼）：每條路同時送要 MPQUIC 且 host 支援、非 VR
        const bool relayQuicDupAsked = m_Preferences->enableMpQuic && relayMpQuic &&
            m_Preferences->mpQuicScheduler == 3 && !m_VrRequested;
        // §Q-PUNCH（中繼）：會走 MPQUIC、非 VR 就提（中繼場次不走平面多連線，不要求 dup 排程）
        const bool relayQuicPunchAsked = m_Preferences->enableMpQuic && relayMpQuic && !m_VrRequested;
        // §VIEW-PHASE（中繼）：桌面場次提（host 回元素才算數；未驗證的中繼回應下面不採信）
        const bool relayViewPhaseAsked = !m_VrRequested;
        // §CLIENT-CURSOR（中繼）：設定開、非 VR、非 Steam Frame、非 XR 桌面才提；
        // host 回 <VipleStreamClientCursor>1 且中繼已驗證才算數（未驗證回應不採信，比照 viewPhase）
        const bool relayClientCursorAsked = m_Preferences->clientCursor && !m_VrRequested &&
            !SfEnv::isSteamFrame() && m_Preferences->displayTarget != StreamingPreferences::DT_XR_DESKTOP;
        QString verb = relayResumeSent ? "resume" : "launch";
        QString launchPath = QString("/%1?appid=%2&mode=%3x%4x%5&additionalStates=1&sops=%6"
            "&rikey=%7&rikeyid=%8&localAudioPlayMode=%9&surroundAudioInfo=%10"
            "&remoteControllersBitmap=%11&gcmap=%11&gcpersist=0&uniqueid=0123456789ABCDEF")
            .arg(verb)
            .arg(m_App.id)
            .arg(m_StreamConfig.width).arg(m_StreamConfig.height).arg(m_StreamConfig.fps)
            .arg(enableGameOptimizations ? 1 : 0)
            .arg(QByteArray(m_StreamConfig.remoteInputAesKey, sizeof(m_StreamConfig.remoteInputAesKey)).toHex())
            .arg(riKeyId)
            .arg(m_Preferences->playAudioOnHost ? 1 : 0)
            .arg(SURROUNDAUDIOINFO_FROM_AUDIO_CONFIGURATION(m_StreamConfig.audioConfiguration))
            .arg(m_InputHandler->getAttachedGamepadMask())
            + "&corever=1"  // Required for encrypted RTSP (rtspenc://)
            + (m_Takeover ? "&takeover=1" : "")
            + interpolationLaunchQuery()  // §FLAT-FRUC-SRV：以前中繼沒帶，從外面連回家的場次一直沒有主機協力
            + "&vipleStreamId=" + m_VipleStreamId  // §STREAM-ID：字元集不含保留字，不必再編碼
            // §Q-DUP：使用者選了每條路同時送、這場會走 MPQUIC、非 VR 才提（中繼場次不走平面多連線）
            + (relayQuicDupAsked ? QStringLiteral("&quicDup=1&quicDupInput=1") : QString())  // §Q-DUP-INPUT：帶了代表看得懂 <VipleStreamQuicDupInput>
            + (relayQuicPunchAsked ? QStringLiteral("&quicPunch=1") : QString())  // §Q-PUNCH
            + (relayViewPhaseAsked ? QStringLiteral("&viewPhase=1") + viewPhaseLockedQuery() : QString())  // §VIEW-PHASE
            + (relayClientCursorAsked ? QStringLiteral("&clientCursor=1") : QString());  // §CLIENT-CURSOR

        // Pre-cancel any app the previous session left running. The
        // normal quitApp() path goes through direct HTTPS which the
        // relay-mode client can't reach, so after a forced exit
        // (user pressed disconnect while the tunnel was congested)
        // Sunshine still has proc::proc.running() > 0 and /launch
        // responds 400 "An app is already running on this host" —
        // which Moonlight surfaces as "Failed to launch via relay
        // proxy". Calling /cancel first is a no-op on a clean host
        // (200 OK) and a cleanup on a dirty one.
        // §T59：主機等遊戲結束可能超過 10 秒（relay 代理端等 30 秒），client 這裡等 35 秒才收得到結果。
        // §REVIEW-1215 H4：接回（resume）時不可先送 /cancel——主機會把正在跑的遊戲關掉，接著 /resume 回 503，
        // 這次連線失敗、沒存檔的進度也沒了。pre-cancel 只是為了 /launch 遇到「已有 app 在跑」。
        // §RESUME-STALE：由 /resume 改送的 /launch 也不送——host 剛回報沒有 app 在跑，這時再 /cancel 只可能關掉
        // 別台裝置在這中間開起來的 app。
        if (verb == QLatin1String("launch") && !relayResumeRetriedAsLaunch) {
            QString cancelResp = RelayLookup::httpProxy(
                m_Preferences->relayUrl, m_Preferences->relayPsk,
                relayUuid, "/cancel", 35000);
            SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                        "[VIPLE-NAT] Pre-launch /cancel sent (resp_len=%d)",
                        cancelResp.length());
        } else {
            SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                        "[VIPLE-NAT] Pre-launch /cancel skipped (%s)",
                        relayResumeRetriedAsLaunch ? "host just reported no running app" : "resume");
        }

        // 新的 /launch 或 /resume 嘗試重新產生一組隧道 peer UUID 並在這次簽章開場裡宣告；
        // 成功後下面建隧道就用這同一組，重連訊息也沿用。
        const RelayTunnelPeers::Ids relayPeers = makeRelayPeerIds(relayUuid);
        const QString declaredLaunchPath = QString::fromStdString(
            RelayTunnelPeers::appendDeclaration(launchPath.toStdString(), relayPeers));
        if (relayPeers.valid()) {
            SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                        "[VIPLE-RELAY-BIND] declaring relay tunnel peers tcp=%s udp=%s for /%s",
                        RelayTunnelPeers::logId(relayPeers.tcp).c_str(),
                        RelayTunnelPeers::logId(relayPeers.udp).c_str(),
                        qPrintable(verb));
        }
        relayTlsVerified = false;
        QString launchResp = RelayLookup::httpProxy(
            m_Preferences->relayUrl, m_Preferences->relayPsk,
            relayUuid, declaredLaunchPath, 45000, &relayTlsVerified); // /launch needs 30s+ (encoder probe)

        // §REVIEW-1215 R057：不修——「gamesession=0 的失敗回應被當成功」未查證；改成嚴格 XML 解析後，已發佈的
        // server 經 relay 的回應沒有實際對過，解析一失敗就會把成功的 launch／resume 判成失敗，維持原本的寬鬆判斷。
        // /launch responds with <gamesession>... ; /resume responds with
        // <sessionUrl0>... <resume>1</resume>. Accept either.
        const bool okResponse = !launchResp.isEmpty() &&
            (launchResp.contains("gamesession") ||
             launchResp.contains("sessionUrl0"));
        SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                    "[VIPLE-NAT] Relay launch response: empty=%d len=%d accept=%d",
                    launchResp.isEmpty(), launchResp.length(),
                    okResponse ? 1 : 0);

        if (okResponse) {
            m_FreshLaunch = !relayResumeSent;
            declaredRelayPeers = relayPeers;
            applyInterpolationReply(launchResp);
#ifdef VIPLE_MPQUIC
            // §QUIC-PIN（T59）：經中繼的 /launch、/resume 回應也有 <VipleStreamQuicCertSha256>（已簽章的配對裝置）。
            // 直連那條在下面讀；中繼這條只有 relay 通道已驗證（wss 經 RelayTls）才採信，
            // 沒有驗證的明文 relay 可以被改回應，忽略指紋（維持舊主機沒給指紋的行為）。沒有這個元素也不記。
            memset(m_StreamConfig.quicPeerCertSha256, 0, sizeof(m_StreamConfig.quicPeerCertSha256));
            const QByteArray relayPin = NvHTTP::getXmlString(launchResp, "VipleStreamQuicCertSha256").trimmed().toLatin1();
            if (!relayPin.isEmpty()) {
                const QUIC_PIN_CHANNEL channel = quicPinChannel(1, relayTlsVerified ? 1 : 0);
                if (quicPinChannelTrusted(channel)) {
                    if (relayPin.size() < static_cast<qsizetype>(sizeof(m_StreamConfig.quicPeerCertSha256))) {
                        memcpy(m_StreamConfig.quicPeerCertSha256, relayPin.constData(), static_cast<size_t>(relayPin.size()));
                    }
                    else {
                        m_StreamConfig.quicPeerCertSha256[0] = '!';
                    }
                    SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                                "[VIPLE-QUIC-PIN] using the fingerprint from the relay response (verified relay channel)");
                }
                else {
                    SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION,
                                "[VIPLE-QUIC-PIN] ignoring the fingerprint from an unverified relay response - the QUIC connection stays unverified");
                }
            }
#endif
#ifdef VIPLE_MPQUIC
            // §Q-DUP（中繼）：回 <VipleStreamQuicDup>1 才啟用；明文未驗證的中繼
            // 回應不可採信（比照指紋），直接照舊備援切換並記一行。
            m_StreamConfig.quicDup = 0;
            m_StreamConfig.quicDupInput = 0;  // §Q-DUP-INPUT：每次嘗試先清回 0（比照 quicDup）
            m_StreamConfig.quicPunch = 0;  // §Q-PUNCH：每次嘗試先清回 0（比照 quicDupInput）
            if (relayQuicDupAsked && relayTlsVerified &&
                NvHTTP::getXmlString(launchResp, "VipleStreamQuicDup") == QLatin1String("1")) {
                m_StreamConfig.quicDup = 1;
                // §Q-DUP-INPUT：host 另回 <VipleStreamQuicDupInput>1 才算（舊 host 沒有＝輸入單路）
                if (NvHTTP::getXmlString(launchResp, "VipleStreamQuicDupInput") == QLatin1String("1")) {
                    m_StreamConfig.quicDupInput = 1;
                }
            }
            // §Q-PUNCH（中繼）：同 dup，未驗證的中繼回應不採信；不要求 quicDup 成立
            if (relayQuicPunchAsked && relayTlsVerified &&
                NvHTTP::getXmlString(launchResp, "VipleStreamQuicPunch") == QLatin1String("1")) {
                m_StreamConfig.quicPunch = 1;
            }
            SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                        "[VIPLE-MPQUIC] §Q-DUP: %s (asked=%d, scheduler=%d, relayVerified=%d, dupInput=%d)",
                        m_StreamConfig.quicDup ? "on" : "off",
                        relayQuicDupAsked ? 1 : 0, m_Preferences->mpQuicScheduler,
                        relayTlsVerified ? 1 : 0, m_StreamConfig.quicDupInput);
            SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                        "[VIPLE-MPQUIC] §Q-PUNCH: %s (asked=%d, relayVerified=%d)",
                        m_StreamConfig.quicPunch ? "on" : "off",
                        relayQuicPunchAsked ? 1 : 0, relayTlsVerified ? 1 : 0);
#endif
            // §VIEW-PHASE（中繼）：回 <VipleStreamViewPhase>1 才啟用；未驗證的中繼回應不可採信（比照 dup）
            m_StreamConfig.viewPhase = 0;
            if (relayViewPhaseAsked && relayTlsVerified &&
                NvHTTP::getXmlString(launchResp, "VipleStreamViewPhase") == QLatin1String("1")) {
                m_StreamConfig.viewPhase = 1;
            }
            SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                        "[VIPLE-VIEW-PHASE] %s (asked=%d, relayVerified=%d)",
                        m_StreamConfig.viewPhase ? "on" : "off",
                        relayViewPhaseAsked ? 1 : 0, relayTlsVerified ? 1 : 0);
            // §CLIENT-CURSOR（中繼）：回 <VipleStreamClientCursor>1 才啟用；未驗證的中繼回應不可採信
            m_StreamConfig.clientCursor = 0;
            if (relayClientCursorAsked && relayTlsVerified &&
                NvHTTP::getXmlString(launchResp, "VipleStreamClientCursor") == QLatin1String("1")) {
                m_StreamConfig.clientCursor = 1;
            }
            SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                        "[VIPLE-CLIENT-CURSOR] %s (asked=%d, relayVerified=%d)",
                        m_StreamConfig.clientCursor ? "on" : "off",
                        relayClientCursorAsked ? 1 : 0, relayTlsVerified ? 1 : 0);
            rtspSessionUrl = NvHTTP::getXmlString(launchResp, "sessionUrl0");
            useRelayForStream = true;
            SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                        "[VIPLE-NAT] Relay launch succeeded! RTSP URL: %s",
                        qPrintable(rtspSessionUrl));
            return true;
        }

        // §RESUME-STALE（LD-020）：host 的拒絕是 HTTP 200 的本文、狀態寫在 root 的 status_code，上面的寬鬆判斷只會把它
        // 當成一般失敗。只在已經判定失敗、而且這次送的是 /resume 時才解析狀態（成功的判斷不動，見上面的
        // §REVIEW-1215 R057）。relay 沒回應（空字串）時 verifyResponseStatus 丟的是 -1，不會被認成這一種。
        if (relayResumeSent) {
            int relayStatusCode = 200;
            QByteArray relayStatusMessage;
            try {
                NvHTTP::verifyResponseStatus(launchResp);
            } catch (const GfeHttpResponseException& e) {
                relayStatusCode = e.getStatusCode();
                relayStatusMessage = QByteArray(e.getStatusMessage());
            }
            if (LaunchErrorPolicy::classify(relayStatusCode, relayStatusMessage.constData()) ==
                    LaunchErrorPolicy::Kind::NoRunningAppToResume) {
                SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION,
                            "[VIPLE-RESUME] host has no running app (status %d, via relay) but the cached state said app %d "
                            "was running - retrying as /launch",
                            relayStatusCode, relayCurrentGameId);
                relayResumeRetriedAsLaunch = true;
                goto retryRelayAsLaunch;
            }
        }

        SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION,
                    "[VIPLE-NAT] Relay launch failed. Response: %s",
                    qPrintable(launchResp.left(200)));
        return false;
    };

    // VipleStream: If the computer is only reachable via relay proxy (direct HTTPS
    // to its STUN/public IP is unreachable), skip the direct /launch attempt and
    // go straight to the relay HTTP proxy. The direct attempt would otherwise
    // hang for ~90s (Qt's default network timeout) before the catch-fallback ran.
    //
    // `forceRelayStream` is a testing knob that always takes the relay path even
    // when direct is reachable — used to exercise the UDP tunnel when a VPN like
    // Cloudflare WARP would otherwise make the direct /launch succeed.
    // §REVIEW-1204 U017#1：onlineViaRelay 由輪詢執行緒在寫鎖裡更新，這裡在讀鎖裡讀一次，判斷與 log 都用這一份；
    // 主機名稱（QString，同樣會被整份換掉）給下面的錯誤訊息用，一起複製
    bool hostOnlineViaRelay = false;
    QString hostNameCopy;
    {
        QReadLocker computerLock(&m_Computer->lock);
        hostOnlineViaRelay = m_Computer->onlineViaRelay;
        hostNameCopy = m_Computer->name;
    }
    const bool wantRelayPath = hostOnlineViaRelay ||
                               m_Preferences->forceRelayStream;
    // §FRUC-3X-HOSTFPS：記下這一場 /launch 要的幀率，之後降級、停補才知道要不要請主機改。
    // §FRUC-SESSION：主機答應了沒有，直連與中繼都在 applyInterpolationReply() 記，那裡會再記一次談定的幀率
    FlatMv::beginHostRatio(m_OriginalFps, m_StreamConfig.fps, FlatMv::planned());
    FlatMv::setExpected(false, -1);
    if (wantRelayPath) {
        SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                    "[VIPLE-NAT] Taking relay path (onlineViaRelay=%d forceRelayStream=%d)",
                    hostOnlineViaRelay ? 1 : 0,
                    m_Preferences->forceRelayStream ? 1 : 0);
        // §REVIEW-1204 U017#1：decideVrRequest() 在 initialize() 時已經把只能走 relay 的主機擋在 VR 之外；這裡補的是
        // initialize() 之後、這裡之前輪詢才改判成只剩 relay 的窗口。這時串流尺寸已經是 VR 的左右並排、XR 也建好了，
        // relay 只能平面串流，有沒有桌面都不能改播平面（同直連例外那一條的 §REVIEW-1111），以啟動錯誤結束。
        // XR 由 exec() 的失敗路徑在主執行緒拆掉並歸還（這條連線執行緒一結束就跑），這裡不碰
        if (m_VrRequested) {
            SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION,
                        "[VIPLE-VR-SESSION] host became reachable only via relay after the VR session was set up - "
                        "VR needs a direct connection, failing the launch");
            emit displayLaunchError(tr("%1 is only reachable through the relay. VR streaming needs a direct connection.")
                                        .arg(hostNameCopy));
            return false;
        }
        if (!tryRelayLaunch()) {
            emit displayLaunchError(tr("Failed to launch via relay proxy"));
            return false;
        }
    } else {
        // §RESUME-STALE（LD-020）：動詞照快取的 currentGameId 選，快取可能比 host 舊（例如串流結束送完 /cancel、
        // 下一次輪詢還沒更新之前又點同一個 app）。這時送出的是 /resume，host 已經沒有 app 在跑，回 503
        // 「No running app to resume」。使用者要的是串流這個 app，所以改用 /launch 再送一次
        // （只一次；重試時快取仍是舊值，用旗標指定動詞）。
        bool resumeSent = false;
        bool resumeRetriedAsLaunch = false;
    retryVrLaunch:
        try {
            // §REVIEW-1215 R057：這個階段會經過多次網路呼叫，先一次讀鎖內複製下面會用到的 host 快照欄位。
            int launchCurrentGameId = 0;
            int launchVrCaps = 0;
            bool launchIsNvidia = false;
            bool launchMpQuic = false;
            QString launchGpuModel;
            QString launchServerUuid;
            {
                QReadLocker computerLock(&m_Computer->lock);
                launchCurrentGameId = m_Computer->currentGameId;
                launchVrCaps = m_Computer->vipleStreamVr;
                launchIsNvidia = m_Computer->isNvidiaServerSoftware;
                launchMpQuic = m_Computer->isMpQuicCapable;
                launchGpuModel = m_Computer->gpuModel;
                launchServerUuid = m_Computer->uuid;
            }
            NvHTTP http(m_Computer);
            QString launchResponse;
            // §FLAT-ML（2026-11-18）：平面場次、host 支援、這台裝置有網卡和 host 同網段時要求多連線。
            // 2026-11-20 審查：原本另外要求「host 位址是私有 IPv4（10/8、172.16/12、192.168/16）」，那是拿位址類別當遠近的代理，
            // 已拿掉。現在的條件都是結構上的事實或使用者的選擇，補包實際用不用由 common-c 量到的往返時間決定：
            //   - 位址是 IPv4：多連線的線上格式（LINK_HELLO 的 VIPLE_VR_LINK_DESC）只放得下 IPv4；
            //   - 這一場連的那個 host 位址和這台裝置的某張網卡同網段（activeOnLink）：hub 的連線要 host 看到的來源位址等於
            //     client 宣告的位址才會確認，中間有 NAT（另一層路由器、公網位址）時永遠不會確認，只會白白關掉 QUIC 與
            //     推測式丟幀回報。只看「同網段」這個從網卡表讀得到的事實，不看位址屬於哪一類；
            //   - 單一路徑而且這一場會走 MP-QUIC 時不要求（使用者選的傳輸）；
            //   - 經 VPN 的場次不要求（保留，理由見下面）。
            bool flatMlAsked = false;
            bool flatMlOne = false;  // §FLAT-ML-ONE：多連線時影像只走主線，其他待命
            m_StreamConfig.flatMultilink = 0;
            if (!m_VrRequested && (launchVrCaps & VIPLE_VR_SERVER_CAP_FLAT_ML)) {
                // §REVIEW-1119：activeAddress 的字串同樣會被輪詢執行緒整份換掉。先複製再解析。
                QString activeAddrCopy;
                {
                    QReadLocker computerLock(&m_Computer->lock);
                    activeAddrCopy = m_Computer->activeAddress.address();
                }
                bool isV4 = false;
                QHostAddress(activeAddrCopy).toIPv4Address(&isV4);
                flatMlAsked = isV4;
                // 第二條路：兩張以上的網卡和 host 的某個位址同網段（桌機的有線＋Wi-Fi），或者是有串流轉接器熱點的頭盔
                // （熱點在場次開始後才出現）。只有一條路時，會走 MP-QUIC 的場次維持原本的傳輸
                if (flatMlAsked) {
                    QVector<QHostAddress> hostAddrs;
                    QVector<NvNetworkInterface> advertisedIfaces;
                    {
                        // §REVIEW-1119：QVector 與 NvAddress 的字串會被輪詢執行緒整份換掉，鎖外走訪會用到已釋放的緩衝。
                        QReadLocker computerLock(&m_Computer->lock);
                        hostAddrs.append(QHostAddress(activeAddrCopy));
                        advertisedIfaces = m_Computer->serverAdvertisedInterfaces;
                    }
                    for (const auto& iface : std::as_const(advertisedIfaces)) {
                        const QHostAddress ha(iface.address);
                        if (!ha.isNull() && ha.protocol() == QAbstractSocket::IPv4Protocol) {
                            hostAddrs.append(ha);
                        }
                    }
                    int paired = 0;
                    bool activeOnLink = false;  // hostAddrs[0]（這一場連的位址）和某張網卡同網段
                    // §FLAT-REPAIR-TS：這一場連的是 Tailscale 位址、這台也有 Tailscale 位址（介面是 /32，下面的網段比對不會成立）
                    const bool hostOnTailnet = flatml::isTailscaleV4(hostAddrs.first().toIPv4Address());
                    bool clientOnTailnet = false;
                    const auto netIfs = QNetworkInterface::allInterfaces();
                    for (const QNetworkInterface& nif : netIfs) {
                        if (!(nif.flags() & QNetworkInterface::IsUp) || !(nif.flags() & QNetworkInterface::IsRunning) ||
                                (nif.flags() & QNetworkInterface::IsLoopBack)) {
                            continue;
                        }
                        bool hit = false;
                        const auto entries = nif.addressEntries();
                        for (const QNetworkAddressEntry& e : entries) {
                            if (e.ip().protocol() == QAbstractSocket::IPv4Protocol && flatml::isTailscaleV4(e.ip().toIPv4Address())) {
                                clientOnTailnet = true;
                            }
                            if (e.ip().protocol() != QAbstractSocket::IPv4Protocol || e.prefixLength() <= 0 || e.prefixLength() >= 32) {
                                continue;
                            }
                            activeOnLink = activeOnLink || hostAddrs.first().isInSubnet(e.ip(), e.prefixLength());
                            for (const QHostAddress& ha : std::as_const(hostAddrs)) {
                                if (ha.isInSubnet(e.ip(), e.prefixLength())) {
                                    hit = true;
                                    break;
                                }
                            }
                        }
                        paired += hit ? 1 : 0;
                    }
                    std::string hsSsid, hsKey;
                    const bool frameHotspot = readVrHotspotCreds(&hsSsid, &hsKey);
                    // §REVIEW-1119：std::fill 寫完沒人再讀，最佳化可以整段刪掉，熱點金鑰留在 SSO 或堆積。
                    wipeStdString(hsSsid);
                    wipeStdString(hsKey);
                    // §FLAT-REPAIR（2026-11-20）：只有一條路、而且這一場本來就不會走 MP-QUIC 時也要求——多連線的 hub 在只有
                    // 一條連線時照樣運作，丟包補傳（VIPLE_VR_LINK_F_REPAIR_FLAT）掛在它上面，單一 Wi-Fi 正是最需要補傳的情況。
                    // 會走 MP-QUIC 的場次維持原樣（多連線會把 QUIC 關掉，那是使用者選的傳輸）。host 不支援補傳時（2.0.249 以前）
                    // 這一場只是改由 hub 的單一連線送，影像內容與封包格式相同。
                    // 2026-11-20 審查：和沒有 hub 的場次有一處不同——common-c 在多連線的場次不做推測式丟幀回報，補包沒在用時
                    // （舊 host、往返時間超過門檻）RFI／IDR 最多晚一個幀週期。那要在 common-c 的 VideoStream.c 修（只在真的有
                    // 東西可等時才關掉推測式回報），這裡能做的只有不在連線建不起來的情況要求 hub（下面的 !activeOnLink）。
                    const bool singlePath = paired < 2 && !frameHotspot;
                    // §QUIC-DEFAULT：MP-QUIC 預設開之後，只有一張可用網卡的裝置沒有第二條路可以切換，而單一路徑的 QUIC 不補包，
                    // 所以這時當成沒有要 QUIC，照舊走有補包的單一連線（host 不給 hub 時仍然走 QUIC）。
                    // 兩張以上（Wi-Fi＋Tailscale、有線＋Wi-Fi…）才走 QUIC，斷線時能換路
                    const int netPaths = countUsableNetPaths();
                    const bool quicWanted = m_Preferences->enableMpQuic && launchMpQuic && netPaths >= 2;
                    if (m_Preferences->enableMpQuic && launchMpQuic) {
                        SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION, "[VIPLE-MPQUIC] %d usable network path(s) on this device%s", netPaths,
                                    quicWanted ? "" : " - prefer the single connection that resends lost packets");
                    }
                    // 判斷本身在 flatmlpolicy.h（有單元測試）；各分支的理由：
                    //  - NotOnLink：這一場連的位址不在任何一張網卡的網段裡：中間隔著路由器，有 NAT 時 hub 的連線永遠不會確認
                    //    （host 退回原本的單一路徑送），要求了只會少掉 QUIC 與推測式丟幀回報。分不出有沒有 NAT，一律不要求（原本
                    //    靠「私有位址」擋掉公網位址，雙層 NAT 的私有位址擋不住）。不用 paired 判斷：host 廣告的區網位址可能
                    //    剛好和人在外面時的網段撞號（192.168.1.x 之類）
                    //  - Vpn：經 Tailscale 以外的 VPN 連回來（VPN 的介面剛好和 host 同網段，例如自架 WireGuard 的 10.x）不要求：
                    //    hub 經那些 VPN 的行為沒有驗過。頭盔有熱點憑證時上面的網卡檢查擋不住這種情況。
                    //    m_ViaVpn 在使用者自訂封包大小時不會被設定，所以這裡自己問一次（會做一次 TCP 連線，host 在線上時很快）
                    //  - Tailnet（§FLAT-REPAIR-TS，2026-12-06）：經 Tailscale 也要求，理由見 flatmlpolicy.h
                    flatml::Inputs policyIn;
                    policyIn.activeOnLink = activeOnLink;
                    policyIn.tailnet = hostOnTailnet && clientOnTailnet;
                    policyIn.singlePath = singlePath;
                    policyIn.quicWanted = quicWanted;
                    const flatml::Decision policy = flatml::decide(policyIn, [this]() {
                        return m_ViaVpn || m_Computer->getActiveAddressReachability() == NvComputer::RI_VPN;
                    });
                    flatMlAsked = flatml::requested(policy);
                    // 頭盔的家用 Wi-Fi 與熱點共用一顆無線電，要兩條同送才互補，不套用這個選項
                    flatMlOne = flatMlAsked && m_Preferences->mpQuicScheduler != 3 && !frameHotspot && !SfEnv::isSteamFrame();
                    switch (policy) {
                    case flatml::Decision::NotOnLink:
                        SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                                    "[VIPLE-VR-LINK] flat (2D) session: the host address in use is not on a subnet of any of this "
                                    "device's network interfaces - multi-link not requested");
                        break;
                    case flatml::Decision::QuicSinglePath:
                        SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                                    "[VIPLE-VR-LINK] flat (2D) session: only %d network interface(s) can reach the host and MP-QUIC is in use - multi-link not requested",
                                    paired);
                        break;
                    case flatml::Decision::TailnetQuic:
                        SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                                    "[VIPLE-FLAT-REPAIR] flat (2D) session: the host is reached through Tailscale and MP-QUIC is in use - "
                                    "multi-link not requested");
                        break;
                    case flatml::Decision::Vpn:
                        SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                                    "[VIPLE-VR-LINK] flat (2D) session: the host is reached through a VPN - multi-link not requested");
                        break;
                    case flatml::Decision::Tailnet:
                        SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                                    "[VIPLE-FLAT-REPAIR] flat (2D) session: the host is reached through Tailscale - multi-link "
                                    "requested with a single link so lost packets can be resent (used only if the host offers it "
                                    "and the measured round trip is short enough)");
                        break;
                    case flatml::Decision::RepairSingle:
                        SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                                    "[VIPLE-FLAT-REPAIR] flat (2D) session: %d network interface(s) on a subnet of the host - multi-link "
                                    "requested with a single link so lost packets can be resent (used only if the host offers it "
                                    "and the measured round trip is short enough)",
                                    paired);
                        break;
                    case flatml::Decision::MultiLink:
                        break;
                    }
                }
            }
            // [VIPLE-STARTUP]：/launch（或 /resume）送出與回來的時刻；VR 的回應要等 host 的編排器，這一段就是 host 那邊花的
            resumeSent = launchCurrentGameId != 0 && !resumeRetriedAsLaunch;  // §RESUME-STALE
            const char* const launchVerb = resumeSent ? "resume" : "launch";
            const long long launchT0Ms = startupNowMs();
            SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION, "[VIPLE-STARTUP] t=%lld %s request", launchT0Ms, launchVerb);
            StartupSummary::current().mark(StartupSummary::LaunchRequest, launchT0Ms);  // §STARTUP-SUM
            // 直連 HTTPS 的 /launch、/resume 也要宣告同一場會用的隧道 peer UUID；舊 host 會忽略這個未知參數。
            // 每次新的開場嘗試重新產生；真的成功時才記成這一場隧道要用的那一組。
            const RelayTunnelPeers::Ids directPeers = makeRelayPeerIds(launchServerUuid);
            // §Q-DUP：只在使用者選了每條路同時送、這場會走 MPQUIC、非 VR、非平面多連線時提；
            // 平面多連線的判斷（flatMlAsked）完全照舊，回應晚一點才讀。
            const bool quicDupAsked = m_Preferences->enableMpQuic && launchMpQuic &&
                m_Preferences->mpQuicScheduler == 3 && !m_VrRequested && !flatMlAsked;
            // §Q-PUNCH：會走 MPQUIC、非 VR、非平面多連線就提（不要求選「每條路同時送」，
            // 備援模式的第二條路也要能打洞）；host 回 <VipleStreamQuicPunch>1 才生效
            const bool quicPunchAsked = m_Preferences->enableMpQuic && launchMpQuic &&
                !m_VrRequested && !flatMlAsked;
            // §VIEW-PHASE：桌面場次提（不要求 MPQUIC）；host 回 <VipleStreamViewPhase>1 才算數
            const bool viewPhaseAsked = !m_VrRequested;
            // §CLIENT-CURSOR：設定開、非 VR、非 Steam Frame、非 XR 桌面才提（不要求 MPQUIC）；
            // host 回 <VipleStreamClientCursor>1 才算數。瀏覽器閘道不是這支 Qt client 的路徑，不提。
            const bool clientCursorAsked = m_Preferences->clientCursor && !m_VrRequested &&
                !SfEnv::isSteamFrame() && m_Preferences->displayTarget != StreamingPreferences::DT_XR_DESKTOP;
            QString directExtraQuery =
                (m_VrRequested ? m_VrLaunch.toQuery() : (flatMlAsked ? (flatMlOne ? QStringLiteral("&flatMl=1&flatMlOne=1") : QStringLiteral("&flatMl=1")) : QString()))
                    + interpolationLaunchQuery()  // §FLAT-FRUC-SRV
                    + QStringLiteral("&vipleStreamId=") + m_VipleStreamId  // §STREAM-ID
                    + (quicDupAsked ? QStringLiteral("&quicDup=1&quicDupInput=1") : QString())  // §Q-DUP-INPUT
                    + (quicPunchAsked ? QStringLiteral("&quicPunch=1") : QString())  // §Q-PUNCH
                    + (viewPhaseAsked ? QStringLiteral("&viewPhase=1") + viewPhaseLockedQuery() : QString())  // §VIEW-PHASE
                    + (clientCursorAsked ? QStringLiteral("&clientCursor=1") : QString());  // §CLIENT-CURSOR
            {
                const std::string declared = RelayTunnelPeers::declarationValue(directPeers);
                if (!declared.empty()) {
                    directExtraQuery += QStringLiteral("&viplerelay_tunnels=") + QString::fromStdString(declared);
                    SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                                "[VIPLE-RELAY-BIND] declaring relay tunnel peers tcp=%s udp=%s for direct /%s",
                                RelayTunnelPeers::logId(directPeers.tcp).c_str(),
                                RelayTunnelPeers::logId(directPeers.udp).c_str(),
                                launchVerb);
                }
            }
            http.startApp(launchVerb,
                          launchIsNvidia,
                          m_App.id, &m_StreamConfig,
                          enableGameOptimizations,
                          m_Preferences->playAudioOnHost,
                          m_InputHandler->getAttachedGamepadMask(),
                          !m_Preferences->multiController,
                          rtspSessionUrl,
                          m_Takeover,
                          directExtraQuery,
                          &launchResponse);
            m_FreshLaunch = !resumeSent;
            declaredRelayPeers = directPeers;
            applyInterpolationReply(launchResponse);
            // §FLAT-ML：送了 flatMl=1 而且 server 回了 <VipleStreamFlatMl>1 才啟用（舊 server 不會回，維持現狀）
            if (flatMlAsked && NvHTTP::getXmlString(launchResponse, "VipleStreamFlatMl") == QLatin1String("1")) {
                m_StreamConfig.flatMultilink = 1;
                SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                            "[VIPLE-VR-LINK] flat (2D) session: the server accepted multi-link - %s (MP-QUIC stays off for this session)",
                            flatMlOne ? "asked for one network at a time, the others stand by"
                                      : "video and audio go over every usable network interface");
            }
            // §Q-DUP：提了 quicDup=1 而且 server 回 <VipleStreamQuicDup>1 才啟用；
            // 沒元素（舊 host）就維持 0＝現在的備援切換。每個嘗試都先清回 0。
            {
                bool quicDupAccepted = quicDupAsked &&
                    NvHTTP::getXmlString(launchResponse, "VipleStreamQuicDup") == QLatin1String("1");
                // §Q-DUP-INPUT：另一個元素才算成立（不把值改成 2：舊 client 只認精確的 "1"，
                // 改成 2 會連影音 dup 一起失去）；沒元素（舊 host）輸入維持 ENet 單路
                bool quicDupInputAccepted = quicDupAccepted &&
                    NvHTTP::getXmlString(launchResponse, "VipleStreamQuicDupInput") == QLatin1String("1");
                // §Q-PUNCH：另一個元素才算成立（不要求 quicDup；沒元素＝舊 host，只試固定位址）
                bool quicPunchAccepted = quicPunchAsked &&
                    NvHTTP::getXmlString(launchResponse, "VipleStreamQuicPunch") == QLatin1String("1");
#ifdef VIPLE_MPQUIC
                m_StreamConfig.quicDup = quicDupAccepted ? 1 : 0;
                m_StreamConfig.quicDupInput = quicDupInputAccepted ? 1 : 0;
                m_StreamConfig.quicPunch = quicPunchAccepted ? 1 : 0;  // §Q-PUNCH：每個嘗試都先清回 0（上面三個一樣）
#endif
                SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                            "[VIPLE-MPQUIC] §Q-DUP: %s (asked=%d, scheduler=%d, hostReply=%s, dupInput=%d)",
                            quicDupAccepted ? "on" : "off",
                            quicDupAsked ? 1 : 0, m_Preferences->mpQuicScheduler,
                            quicDupAccepted ? "accepted" : "none",
                            quicDupInputAccepted ? 1 : 0);
                SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                            "[VIPLE-MPQUIC] §Q-PUNCH: %s (asked=%d, hostReply=%s)",
                            quicPunchAccepted ? "on" : "off",
                            quicPunchAsked ? 1 : 0,
                            quicPunchAccepted ? "accepted" : "none");
            }
            // §VIEW-PHASE：提了 viewPhase=1 而且 server 回 <VipleStreamViewPhase>1 才啟用；
            // 沒元素（舊 host）維持 0＝不回報、行為不變。每個嘗試都先清回 0。
            {
                const bool viewPhaseAccepted = viewPhaseAsked &&
                    NvHTTP::getXmlString(launchResponse, "VipleStreamViewPhase") == QLatin1String("1");
                m_StreamConfig.viewPhase = viewPhaseAccepted ? 1 : 0;
                SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                            "[VIPLE-VIEW-PHASE] %s (asked=%d, hostReply=%s)",
                            viewPhaseAccepted ? "on" : "off",
                            viewPhaseAsked ? 1 : 0,
                            viewPhaseAccepted ? "accepted" : "none");
            }
            // §CLIENT-CURSOR：提了 clientCursor=1 而且 server 回 <VipleStreamClientCursor>1 才啟用；
            // 沒元素（舊 host）維持 0＝不收0x5516、行為不變。每個嘗試都先清回 0。
            {
                const bool clientCursorAccepted = clientCursorAsked &&
                    NvHTTP::getXmlString(launchResponse, "VipleStreamClientCursor") == QLatin1String("1");
                m_StreamConfig.clientCursor = clientCursorAccepted ? 1 : 0;
                SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                            "[VIPLE-CLIENT-CURSOR] %s (asked=%d, hostReply=%s)",
                            clientCursorAccepted ? "on" : "off",
                            clientCursorAsked ? 1 : 0,
                            clientCursorAccepted ? "accepted" : "none");
            }
#ifdef VIPLE_MPQUIC
            // §REVIEW-1213 H4：host（2.1.14 起）在已配對的 /launch、/resume 回應帶 QUIC 憑證的 SHA-256 指紋，交給
            // common-c 在 QUIC 握手時比對。沒有這個元素（舊 host）就留空字串＝不驗證、照舊連；有就一定要對上。
            // 長度不對時不可截斷成 64 字元（可能剛好變成合法格式），改填一個不合法的值，common-c 一律當成對不上。
            {
                memset(m_StreamConfig.quicPeerCertSha256, 0, sizeof(m_StreamConfig.quicPeerCertSha256));
                const QByteArray pin = NvHTTP::getXmlString(launchResponse, "VipleStreamQuicCertSha256").trimmed().toLatin1();
                if (!pin.isEmpty()) {
                    if (pin.size() < static_cast<qsizetype>(sizeof(m_StreamConfig.quicPeerCertSha256))) {
                        memcpy(m_StreamConfig.quicPeerCertSha256, pin.constData(), static_cast<size_t>(pin.size()));
                    }
                    else {
                        m_StreamConfig.quicPeerCertSha256[0] = '!';
                    }
                }
            }
#endif
            {
                const long long nowMs = startupNowMs();
                SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION, "[VIPLE-STARTUP] t=%lld %s reply took=%lld ms",
                            nowMs, launchVerb, nowMs - launchT0Ms);
                StartupSummary::current().mark(StartupSummary::LaunchReply, nowMs);  // §STARTUP-SUM
            }

            // §VR：不變式 1——client 送了 vr=1 **而且** server 回了
            // <VipleStreamVRSession> 才啟用；不看 IS_SUNSHINE／isVipleStreamPeer
            if (m_VrRequested) {
                m_VrSession = VrSessionInfo::parse(NvHTTP::getXmlString(launchResponse, "VipleStreamVRSession"));
                // §VR-DUAL-OFFER：host 回的 codec 跟鎖定的不同。我們以 vrDualCodecs 提過 HEVC、host 選了它（一卡一眼）→ 在
                // LiStartConnection 之前換成 HEVC，RTSP 與解碼器才會照 HEVC 建（host 在 PCVR 場次本來就照協商的格式編碼）。
                // 解碼器屬性換成探測 HEVC 時記下的那一份（RFI 等能力位元依格式而不同）；色彩空間與範圍有環境變數覆寫時不動
                if (m_VrSession.valid) {
                    const QByteArray replyCodec = m_VrSession.codec.toLatin1();
                    const VrCodecOffer::ReplyAction act = VrCodecOffer::actionForReply(m_VrLaunch.codecs, m_VrLaunch.dualCodecs,
                                                                                       std::string_view(replyCodec.constData(), (size_t)replyCodec.size()),
                                                                                       m_VrDualHevcFormat);
                    if (act == VrCodecOffer::ReplyAction::Switch) {
                        SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                                    "[VIPLE-VR-DUAL] host chose %s (dual=%d) instead of the locked format 0x%x - switching to HEVC format 0x%x%s",
                                    replyCodec.constData(), m_VrSession.dualEye ? 1 : 0, (unsigned)m_StreamConfig.supportedVideoFormats,
                                    (unsigned)m_VrDualHevcFormat, m_VrDualHevcPropsValid ? "" : " (no probed HEVC decoder properties, keeping the AV1 ones)");
                        m_StreamConfig.supportedVideoFormats = m_VrDualHevcFormat;
                        if (m_VrDualHevcPropsValid) {
                            m_VideoCallbacks.capabilities = m_VrDualHevcProps.capabilities;
                            m_VideoCallbacks.submitDecodeUnit = (m_VideoCallbacks.capabilities & CAPABILITY_PULL_RENDERER) ? nullptr : drSubmitDecodeUnit;
                            int overrideValue = 0;
                            if (!Utils::getEnvironmentVariableOverride("COLOR_SPACE_OVERRIDE", &overrideValue)) {
                                m_StreamConfig.colorSpace = m_VrDualHevcProps.colorSpace;
                            }
                            if (!Utils::getEnvironmentVariableOverride("COLOR_RANGE_OVERRIDE", &overrideValue)) {
                                m_StreamConfig.colorRange = m_VrDualHevcProps.colorRange;
                            }
                        }
                    }
                    else if (act == VrCodecOffer::ReplyAction::Mismatch) {
                        SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION,
                                    "[VIPLE-VR-SESSION] host chose codec %s, which this client did not offer (vrCodecs=0x%x vrDualCodecs=0x%x) - the picture may not decode",
                                    replyCodec.constData(), m_VrLaunch.codecs, m_VrLaunch.dualCodecs);
                    }
                }
                // §VR-DUAL-EYE／§VR-DUAL-AV1：我們提了對應格式的兩路解碼（HEVC 或 AV1）、host 也回 dual=1 才成立；
                // 解碼器建立時讀這個旗標（FFmpegVideoDecoder::initialize）
                const bool dualAsked = m_VrLaunch.offeredDualForCodec(m_VrSession.codec);
                VrDualEye::setActive(m_VrSession.valid && m_VrSession.dualEye && dualAsked);
                // §VR-LOSS-HOLD-SHOW：intra 恢復的刷新波長度，解碼器用它判斷丟張後哪一個波才洗得乾淨
                VrLossHold::setWaveFrames(m_VrSession.valid && m_VrSession.recoveryIntra ? m_VrSession.irFrames : 0);
                if (m_VrSession.valid && m_VrSession.dualEye) {
                    SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION, "[VIPLE-VR-DUAL] negotiated: two pictures per frame (codec=%s asked=%d%s)%s",
                                qPrintable(m_VrSession.codec),
                                dualAsked ? 1 : 0,
                                (m_VrSession.codec != QLatin1String("av1") && m_VrLaunch.dualCodecs != 0) ? " via vrDualCodecs" : "",
                                dualAsked ? "" : " - not asked for, the stream cannot be decoded");
#ifdef HAVE_OPENXR
                    // §VR-DUAL-INTRO：一卡一眼場次的過場畫面（遊戲啟動那段原本是全黑）。文字語系看介面語系：中文＝中文詠唱＋英文小字
                    if (dualAsked && m_XrContext != nullptr) {
                        m_XrContext->startDualIntro(launchGpuModel, m_VrLaunch.eyeWidth, m_VrLaunch.eyeHeight, m_VrLaunch.refreshHz,
                                                    m_Preferences->uiLocaleName().startsWith(QStringLiteral("zh")));
                    }
#endif
                }
                if (m_VrSession.valid) {
                    m_StreamConfig.vrFlags = VIPLE_VR_SF_ENABLED |
                                             (m_VrSession.recoveryIntra ? VIPLE_VR_SF_RECOVERY_INTRA : 0) |
                                             // §VR-AV1-LOSS：server 回了 lossHold=1（只在 recovery=intra 時有意義）
                                             (m_VrSession.recoveryIntra && m_VrSession.lossHold ? VIPLE_VR_SF_LOSS_HOLD : 0) |
                                             // §VR-AV1-RFI：server 回了 holdRfi=1（只跟 lossHold 一起出現）
                                             (m_VrSession.recoveryIntra && m_VrSession.lossHold && m_VrSession.holdRfi ? VIPLE_VR_SF_HOLD_RFI : 0) |
                                             // §VR-MULTILINK：server 回了 multilink=1 才啟用（selftest 是 dev 選項）
                                             (m_VrSession.multilink ? VIPLE_VR_SF_MULTILINK : 0) |
                                             (m_VrSession.multilink && m_Preferences->vrLinkSelftest ? VIPLE_VR_SF_MULTILINK_SELFTEST : 0) |
                                             // §VR-REPAIR-RTT：client 這一邊只是 offer，用不用由 host 的 vr_multilink_repair_rtt 決定
                                             (m_VrSession.multilink && m_Preferences->effectiveRepairRtt() ? VIPLE_VR_SF_REPAIR_RTT : 0);
                    m_StreamConfig.vrRepairHoldMs = m_Preferences->effectiveRepairHoldMs();
                    m_StreamConfig.vrRepairAbSec = m_Preferences->cliRepairAbSec;
                    m_StreamConfig.vrRepairIdle = m_Preferences->cliRepairIdle;
                    m_StreamConfig.vrRepairNoAhead = m_Preferences->cliRepairNoAhead ? 1 : 0;
                    SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                                "[VIPLE-VR-SESSION] negotiated: %s",
                                qPrintable(m_VrSession.describe()));
                    if (m_VrSession.multilink) {
                        static const char* const k_IdleNames[] = {"auto", "fixed", "frame", "learned", "size"};  // VRRR_IDLE_* 的順序
                        const int idle = m_StreamConfig.vrRepairIdle;
                        const QString hold = m_StreamConfig.vrRepairHoldMs > 0 ? QString("%1 ms").arg(m_StreamConfig.vrRepairHoldMs)
                                                                               : QStringLiteral("auto");
                        SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                                    "[VIPLE-VR-SESSION] repair options: rtt=%s hold=%s ab=%d s idle=%s ahead=%s",
                                    (m_StreamConfig.vrFlags & VIPLE_VR_SF_REPAIR_RTT) ? "offer" : "off", qPrintable(hold),
                                    m_StreamConfig.vrRepairAbSec,
                                    (idle >= 0 && idle < (int)SDL_arraysize(k_IdleNames)) ? k_IdleNames[idle] : "?",
                                    m_StreamConfig.vrRepairNoAhead ? "off" : "on");
                    }
#ifdef HAVE_OPENXR
                    if (m_XrPcvr && m_XrContext != nullptr) {
                        m_XrContext->setPcvrFoveation(m_VrSession.fovea);  // §VR-FOVEA：server 確認了才還原
                        m_XrContext->setPcvrFoveaInset(m_VrSession.foveaInsetU0);  // §VR-FOVEA-INSET
                        m_XrContext->setPcvrGazeFovea(m_VrSession.gazeFovea || m_VrSession.gazeUplink);  // 只決定要不要取樣視線
                        // §VR-FRUC-SRV-COMPAT（2026-12-03）：auto 模式只有 host 同意送協力向量時才「只用 server 向量」。
                        // host 沒同意（v2.0.338、沒有向量的 host、host 關掉、沒有多連線）就照舊允許本地補幀，
                        // 不然半速串流會變成完全沒有補幀。明確選 server 模式（--vr-synth-mode server）時不放寬。
                        // §VR-SYNTH-DUAL／§VR-DUAL-MV：一卡一眼的場次，沒有 §VR-DUAL-MV 的 host 不送向量——auto 模式就是頭盔自己估；
                        // server 模式整場不補，原因會印出來
                        if (m_Preferences->vrSynthMode == 0) {
                            m_XrContext->setPcvrServerMvAgreed(m_VrSession.srvFruc);
                            if (m_VrLaunch.srvFruc) {
                                SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                                            "[VIPLE-VR-FRUC-SRV] host %s server-assisted vectors%s",
                                            m_VrSession.srvFruc ? "agreed to send" : "does not send",
                                            m_VrSession.srvFruc ? "" : " - local interpolation stays available");
                            }
                            if (m_VrLaunch.mvHalf) {
                                // §VR-MV-HALF：自動的場次。host 同意＝回了 vrSrvFruc=1 與 vrMvHalf=1（只在半速時送）
                                const bool agreed = xrrate::SynthGate::hostHalfVectorsAgreed(true, m_VrSession.srvFruc, m_VrSession.mvHalf);
                                SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                                            "[VIPLE-VR-FRUC-SRV] half-rate-only vectors: host %s (reply vrSrvFruc=%d vrMvHalf=%d)",
                                            agreed ? "agreed - it sends them only while the stream is at half rate"
                                                   : "does not send them - the headset estimates motion while the stream is at half rate",
                                            m_VrSession.srvFruc ? 1 : 0, m_VrSession.mvHalf ? 1 : 0);
                            }
                        }
                        m_XrContext->setPcvrHostVectorsMissing(VrDualEye::active() && m_Preferences->vrSynthMode == 1 && !m_VrSession.srvFruc);
                        // §VR-FOVEA-TILES：每眼兩塊影像（tileW＝0＝沒有分塊）
                        m_XrContext->setPcvrFoveaTiles(m_VrSession.tileW, m_VrSession.tileH, m_VrSession.tileRenderW, m_VrSession.tileRenderH);
                    }
#endif
                    if (m_VrSession.tileW > 0) {
                        // §VR-FOVEA-TILES：編碼畫面是 (2·每塊寬)×(2·每塊高)，不是「兩眼並排」的尺寸。之後建解碼器、RTSP 都照它
                        // （host 也會把 RTSP 裡的尺寸改成這個）
                        SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                                    "[VIPLE-VR-FOVEA] tiles: %dx%d per tile, stream %dx%d (was %dx%d), gaze tile = native crop of the %dx%d render",
                                    m_VrSession.tileW, m_VrSession.tileH, m_VrSession.packedWidth, m_VrSession.packedHeight,
                                    m_StreamConfig.width, m_StreamConfig.height, m_VrSession.tileRenderW, m_VrSession.tileRenderH);
                        m_StreamConfig.width = m_VrSession.packedWidth;
                        m_StreamConfig.height = m_VrSession.packedHeight;
                    }
                    if (m_VrSession.packedWidth != m_StreamConfig.width ||
                            m_VrSession.packedHeight != m_StreamConfig.height ||
                            m_VrSession.refreshHz != m_StreamConfig.fps) {
                        SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION,
                                    "[VIPLE-VR-SESSION] server packed %dx%d@%d differs from stream %dx%d@%d",
                                    m_VrSession.packedWidth, m_VrSession.packedHeight, m_VrSession.refreshHz,
                                    m_StreamConfig.width, m_StreamConfig.height, m_StreamConfig.fps);
                    }
                }
                else {
                    SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION,
                                "[VIPLE-VR-SESSION] server did not confirm a VR session — streaming flat");
                    m_StreamConfig.vrFlags = 0;
                    if (m_XrPcvr) {
                        destroyXrContext();  // M4a R1：沒有 VR session 就沒有 render pose，XR 無從投影
                        m_XrPcvr = false;
                    }
                    // §VR-LAUNCHER：無頭時不能以平面串流（看不到）
                    if (pcvrCannotFallBackToFlat()) {
                        emit displayLaunchError(tr("%1 did not start a VR session. Make sure PCVR is enabled on the host, then try again.")
                                                    .arg(hostNameCopy));
                        return false;
                    }
                }
            }
        } catch (const QtNetworkReplyException&) {
            // §VR-LAUNCHER：PCVR 不改走 relay（relay 只能平面串流）。
            // §REVIEW-1111：原本只有無頭時才擋。有桌面的機器會繼續走 relay，但這時串流尺寸已經是 VR 的左右並排、
            // XR session 也建好了——relay 那邊不帶 VR 參數，結果是 host 送平面畫面、解析度卻是 VR 打包尺寸，
            // client 又把它交給等不到姿態資料的 XR 後端。要求的是 VR 就直接回報連線失敗。
            if (m_VrRequested) {
                emit displayLaunchError(tr("Connection to host failed"));
                return false;
            }
            // Direct launch failed — try via relay proxy as fallback.
            SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                        "[VIPLE-NAT] Direct launch failed, trying relay proxy...");
            if (!tryRelayLaunch()) {
                emit displayLaunchError(tr("Connection to host failed"));
                return false;
            }
        } catch (const GfeHttpResponseException& e) {
            // 2026-10-30：host 上 Steam 自己的串流（vrlink）的 SteamVR 還開著時 /launch 回 503 VRLINK_ACTIVE。
            // 實務上那就是同一個使用者剛從 Steam 內建串流切回來（使用者回報切回來開遊戲 503）→ 自動帶 vrForce=1 重試一次，
            // 讓 host 重啟 SteamVR 改用我們的 driver
            if (m_VrRequested && !m_VrLaunch.force && e.toQString().contains(QStringLiteral(VIPLE_VR_ERR_VRLINK_ACTIVE))) {
                SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION, "[VIPLE-VR-SESSION] host busy with Steam's own VR streaming; retrying /launch with vrForce=1");
                m_VrLaunch.force = true;
                goto retryVrLaunch;
            }
            // §RESUME-STALE（LD-020）：送的是 /resume、host 說沒有 app 在跑＝快取的 currentGameId 過期，改送 /launch
            if (resumeSent && !resumeRetriedAsLaunch &&
                    LaunchErrorPolicy::classify(e.getStatusCode(), e.getStatusMessage()) ==
                        LaunchErrorPolicy::Kind::NoRunningAppToResume) {
                SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION,
                            "[VIPLE-RESUME] host has no running app (status %d) but the cached state said app %d was running - "
                            "retrying as /launch",
                            e.getStatusCode(), m_App.id);
                resumeRetriedAsLaunch = true;
                goto retryVrLaunch;
            }
            // §VR-NEEDS-VR-MSG（2026-12-13）：純 VR 遊戲用平面方式開，host 回 400 VR_NEEDS_VR_CLIENT。
            // 原本只顯示錯誤碼原文，使用者 10 分鐘內重試 4 次；改成說明要從頭盔用 VR 開、清單可能過期。
            if (LaunchErrorPolicy::classify(e.getStatusCode(), e.getStatusMessage()) ==
                    LaunchErrorPolicy::Kind::NeedsVrClient) {
                SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION,
                            "[VIPLE-VR-LIST] host refused a flat launch of a VR-only app (status %d VR_NEEDS_VR_CLIENT, vrRequested=%d)",
                            e.getStatusCode(), m_VrRequested ? 1 : 0);
                emit displayLaunchError(tr("\"%1\" is a VR game and can't be streamed to a flat screen.\n\n"
                                           "Start it in VR from a headset (Steam Frame or Meta Quest) with VipleStream. "
                                           "If you are on a headset, open the host's app list again (it may be out of date) "
                                           "and choose Play in VR.")
                                            .arg(m_App.name));
                return false;
            }
            emit displayLaunchError(tr("Host returned error: %1").arg(e.toQString()));
            return false;
        }
    }

    // VipleStream: If using relay, set up RTSP TCP tunnel + UDP tunnel
    QByteArray hostnameStr;
    if (useRelayForStream) {
        // §REVIEW-1215 R057：relay 隧道的目標 uuid 先讀鎖內複製，隧道建立期間輪詢可能換掉它。
        QString relayHostUuid;
        {
            QReadLocker computerLock(&m_Computer->lock);
            relayHostUuid = m_Computer->uuid;
        }
        // §REVIEW-1213 RELAY-PORTS：RTSP 與三個 UDP 埠原本寫死 48010／47998／47999／48000。host 改過基底埠時，RTSP 隧道被
        // host 拒絕（tcp_tunnel_open 只接受 host 自己的 RTSP 埠），UDP 也對不到。改用 host 在 /launch、/resume 回的
        // sessionUrl0 宣告的 RTSP 埠（rtspSessionUrl 到下面建好 RTSP 隧道才換成本機位址，這裡還是 host 回的原值）。
        const RelayStreamPlan::Ports relayPorts =
            RelayStreamPlan::portsFromSessionUrl(rtspSessionUrl.toStdString());
        if (relayPorts.fromHost) {
            SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                        "[VIPLE-NAT] relay ports from the host's sessionUrl0: rtsp=%u video=%u control=%u audio=%u",
                        relayPorts.rtsp, relayPorts.video, relayPorts.control, relayPorts.audio);
        }
        else {
            SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION,
                        "[VIPLE-NAT] host sessionUrl0 has no usable port (\"%s\") - assuming the default ports (rtsp=%u)",
                        qPrintable(rtspSessionUrl.left(80)), relayPorts.rtsp);
        }
        // Bring up the UDP tunnel FIRST so its OS-assigned ephemeral
        // loopback ports are known before the RTSP tunnel starts —
        // the RTSP TCP tunnel needs that mapping to rewrite the
        // `server_port=` entries in Sunshine's SETUP responses so
        // moonlight-common-c targets our proxies (127.0.0.1:<eph>)
        // instead of the literal Sunshine ports (which Windows
        // Hyper-V / winnat often has reserved out from under us).
        QVector<uint16_t> tunneledPorts{relayPorts.video, relayPorts.control, relayPorts.audio};
        m_UdpTunnel = new RelayUdpTunnel(m_Preferences->relayUrl,
                                         m_Preferences->relayPsk,
                                         relayHostUuid,
                                         tunneledPorts,
                                         QString::fromStdString(declaredRelayPeers.udp));
        QVector<QPair<uint16_t, uint16_t>> portMap;
        if (m_UdpTunnel->startAndWaitReady(7000)) {
            portMap = m_UdpTunnel->portMap();
            hostnameStr = QByteArrayLiteral("127.0.0.1");
            SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                        "[VIPLE-NAT] UDP tunnel ready — video/audio routed via relay (host=127.0.0.1)");
            // §RELAY-WS-RATE：client 到中繼走 WebSocket（TLS over TCP，常經過 Cloudflare Tunnel）時撐得住多少要看那條線：
            // 從低碼率起跑、讓 host 照實測往上調（理由見 relaystreamplan.h）。走 UDP 時交給一般的自適應碼率。
            // §RES-BITRATE：記成成員，後面 4:4:4 回退重算時才不會把它蓋掉
            m_RelayOverWebSocket = !m_UdpTunnel->usesUdpCarrier();
            if (m_RelayOverWebSocket) {
                refreshSessionBitrate("WS tunnel");
                SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                            "[VIPLE-NAT] WebSocket carrier to the relay - starting at %d kbps, the host adjusts it up to %d kbps "
                            "(an older host stays at the start value)",
                            m_StreamConfig.bitrate, m_StreamConfig.tunnelMaxBitrateKbps);
            }
            else {
                SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                            "[VIPLE-NAT] UDP carrier to the relay - no tunnel bitrate cap (bitrate %d kbps)",
                            m_StreamConfig.bitrate);
            }
            // Tell moonlight-common-c to target our ephemeral loopback
            // ports instead of the parsed Sunshine ports. The RTSP
            // traffic is end-to-end encrypted (corever=1), so rewriting
            // `server_port=` inside the TCP tunnel doesn't work — this
            // override runs AFTER common-c decrypts and parses.
            uint16_t vPort = 0, aPort = 0, cPort = 0;
            for (const auto &p : portMap) {
                if (p.first == relayPorts.video) vPort = p.second;
                else if (p.first == relayPorts.control) cPort = p.second;
                else if (p.first == relayPorts.audio) aPort = p.second;
            }
            LiOverrideUdpPorts(vPort, aPort, cPort);
            SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                        "[VIPLE-NAT] UDP port overrides: video=%u audio=%u control=%u",
                        vPort, aPort, cPort);
        } else {
            SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION,
                        "[VIPLE-NAT] UDP tunnel unavailable, falling back to direct UDP");
            delete m_UdpTunnel;
            m_UdpTunnel = nullptr;
            // §REVIEW-1119：stunAddress 是 QString，輪詢執行緒會在寫鎖裡換掉。先複製再拿去當位址。
            QString stunFallback;
            {
                QReadLocker computerLock(&m_Computer->lock);
                stunFallback = m_Computer->stunAddress.address();
            }
            if (!stunFallback.isEmpty()) {
                hostnameStr = stunFallback.toUtf8();
            } else {
                hostnameStr = QByteArrayLiteral("127.0.0.1");
            }
        }

        // Now start the RTSP TCP tunnel, with a rewriter wired up so
        // every chunk coming back from Sunshine has the server UDP
        // port strings substituted to our ephemeral local ones.
        uint16_t rtspPort = relayPorts.rtsp;  // §REVIEW-1213 RELAY-PORTS
        rtspTunnel = new RelayTcpTunnel(m_Preferences->relayUrl, m_Preferences->relayPsk,
                                         relayHostUuid, rtspPort,
                                         QString::fromStdString(declaredRelayPeers.tcp));
        if (!portMap.isEmpty()) {
            auto mapCopy = portMap;
            rtspTunnel->setRelayToLocalRewriter([mapCopy](const QByteArray &in) -> QByteArray {
                QByteArray out = in;
                for (const auto &p : mapCopy) {
                    if (p.first == p.second) continue;
                    QByteArray needle = "server_port=" + QByteArray::number(p.first);
                    QByteArray repl   = "server_port=" + QByteArray::number(p.second);
                    int idx = 0;
                    while ((idx = out.indexOf(needle, idx)) >= 0) {
                        // Only replace if the char right after the
                        // digits isn't another digit (avoid matching
                        // 47998 inside 479980).
                        int after = idx + needle.size();
                        char c = (after < out.size()) ? out[after] : 0;
                        if (c >= '0' && c <= '9') {
                            idx = after;
                            continue;
                        }
                        out.replace(idx, needle.size(), repl);
                        idx += repl.size();
                    }
                }
                return out;
            });
        }
        uint16_t localRtspPort = rtspTunnel->startAndGetPort();
        rtspSessionUrl = QString("rtspenc://127.0.0.1:%1").arg(localRtspPort);

        SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                    "[VIPLE-NAT] RTSP tunneled via localhost:%d, UDP to %s",
                    localRtspPort, hostnameStr.data());
    } else {
        QReadLocker computerLock(&m_Computer->lock);  // §REVIEW-1215 R057
        hostnameStr = m_Computer->activeAddress.address().toUtf8();
    }
    // §REVIEW-1215 R057：這些字串／能力欄位會跟著輪詢被整份替換，SERVER_INFORMATION 要用到的先讀鎖內一次複製。
    QByteArray siAppVersion;
    QByteArray siGfeVersion;
    int hostCodecModeSupport = 0;
    {
        QReadLocker computerLock(&m_Computer->lock);
        siAppVersion = m_Computer->appVersion.toUtf8();
        hostCodecModeSupport = m_Computer->serverCodecModeSupport;
        if (!m_Computer->gfeVersion.isEmpty()) {
            siGfeVersion = m_Computer->gfeVersion.toUtf8();
        }
    }

    SERVER_INFORMATION hostInfo;
    // §REVIEW-1119：沒有 GfeVersion 或 sessionUrl0 時那兩個指標原本是堆疊上的垃圾。
    // LiStartConnection 會對 rtspSessionUrl 做 strrchr；不是 NULL 就會解到野指標。
    LiInitializeServerInformation(&hostInfo);
    hostInfo.address = hostnameStr.data();
    hostInfo.serverInfoAppVersion = siAppVersion.data();
    hostInfo.serverCodecModeSupport = hostCodecModeSupport;

    // Older GFE versions didn't have this field
    if (!siGfeVersion.isEmpty()) {
        hostInfo.serverInfoGfeVersion = siGfeVersion.data();
    }

    // Older GFE and Sunshine versions didn't have this field
    QByteArray rtspSessionUrlStr;
    if (!rtspSessionUrl.isEmpty()) {
        rtspSessionUrlStr = rtspSessionUrl.toUtf8();
        hostInfo.rtspSessionUrl = rtspSessionUrlStr.data();
    }

    if (m_Preferences->packetSize != 0) {
        // Override default packet size and remote streaming detection
        // NB: Using STREAM_CFG_AUTO will cap our packet size at 1024 for remote hosts.
        m_StreamConfig.streamingRemotely = STREAM_CFG_LOCAL;
        m_StreamConfig.packetSize = m_Preferences->packetSize;
        SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION,
                    "Using custom packet size: %d bytes",
                    m_Preferences->packetSize);
        // §RELAY-UDP-V2：經中繼隧道時，太大的自訂值會讓每一片影像都塞不進隧道封包（理由見 relaystreamplan.h）。
        // 看 m_UdpTunnel 而不只看 useRelayForStream：隧道建不起來時影像改走直連，不受這個限制。
        const int relayPacketSize = RelayStreamPlan::tunnelPacketSize(useRelayForStream && m_UdpTunnel != nullptr,
                                                                      m_StreamConfig.packetSize);
        if (relayPacketSize != m_StreamConfig.packetSize) {
            SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION,
                        "[VIPLE-PKTSIZE] custom video packet size %d is too large for the relay tunnel, using %d",
                        m_StreamConfig.packetSize, relayPacketSize);
            m_StreamConfig.packetSize = relayPacketSize;
        }
    }
    else {
        // Use 1392 byte video packets by default
        m_StreamConfig.packetSize = 1392;

        // getActiveAddressReachability() does network I/O, so we only attempt to check
        // reachability if we've already contacted the PC successfully.
        int reachMtu = 0;          // §PERF-1113 A22：出口介面的 MTU（0＝不知道）
        QHostAddress reachPeer;    // 實際連上的對端位址
        switch (m_Computer->getActiveAddressReachability(&reachMtu, &reachPeer)) {
        case NvComputer::RI_LAN:
            // This address is on-link, so treat it as a local address
            // even if it's not in RFC 1918 space or it's an IPv6 address.
            m_StreamConfig.streamingRemotely = STREAM_CFG_LOCAL;
            break;
        case NvComputer::RI_VPN:
            // It looks like our route to this PC is over a VPN, so cap at 1024 bytes.
            // Treat it as remote even if the target address is in RFC 1918 address space.
            m_StreamConfig.streamingRemotely = STREAM_CFG_REMOTE;
            m_ViaVpn = true;  // §FRAME-HOTSPOT-PAUSE
            m_StreamConfig.packetSize = 1024;
            // §PERF-1113 A22：1024 是「不知道這條 VPN 的 MTU」時的保守值。Tailscale 兩端的 MTU 固定 1280，影像封包可以用
            // 1184（common-c 對遠端 IPv6 用的就是這個值：IPv4 封包 1228 B、IPv6 1248 B；開影像加密時 common-c 會從
            // packetSize 扣掉加密前綴，封包大小不變），同碼率下每秒少約一成的封包。下面的條件缺一個就維持 1024：
            //   - 對端是 Tailscale 位址（100.64.0.0/10 或 fd7a:115c:a1e0::/48）
            //   - 出口介面回報的 MTU ≥ 1280（0＝不知道；使用者把 Tailscale 的 MTU 調小時也會擋在這裡）
            //   - 影像不經 relay 的通道、也不走 QUIC（MP-QUIC 的 datagram 上限另外算，這裡不動）
            {
                bool peerIsV4 = false;
                const quint32 peerV4 = reachPeer.toIPv4Address(&peerIsV4);
                const bool tailscalePeer = peerIsV4 ? ((peerV4 & 0xFFC00000u) == 0x64400000u)
                                                    : reachPeer.isInSubnet(QHostAddress(QStringLiteral("fd7a:115c:a1e0::")), 48);
                bool videoOverQuic = false;
#ifdef VIPLE_MPQUIC
                // 和下面「Wire MP-QUIC preferences」的條件相同
                bool hostMpQuicForMtu = false;
                {
                    QReadLocker computerLock(&m_Computer->lock);  // §REVIEW-1215 R057
                    hostMpQuicForMtu = m_Computer->isMpQuicCapable;
                }
                videoOverQuic = m_Preferences->enableMpQuic && hostMpQuicForMtu && !m_VrRequested;
#endif
                const char* reason;
                if (!tailscalePeer) {
                    reason = "VPN with unknown MTU";
                }
                else if (reachMtu == 0) {
                    reason = "Tailscale peer, interface MTU unknown";
                }
                else if (reachMtu < 1280) {
                    reason = "Tailscale peer, interface MTU below 1280";
                }
                else if (useRelayForStream) {
                    reason = "Tailscale peer, video through the relay tunnel";
                }
                else if (videoOverQuic) {
                    reason = "Tailscale peer, video over QUIC";
                }
                else {
                    m_StreamConfig.packetSize = 1184;
                    reason = "Tailscale peer, interface MTU at least 1280";
                }
                SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                            "[VIPLE-PKTSIZE] video packet size %d over VPN (%s; peer %s, interface MTU %d)",
                            m_StreamConfig.packetSize, reason, qPrintable(reachPeer.toString()), reachMtu);
            }
            // §P4-TUNNEL 2026-08-27 — 目標是同網段私網位址、卻被判定要走
            // VPN/通道，代表「看起來的 LAN 串流」其實整條繞出去再繞回來。
            // 這個坑非常安靜：使用者以為在區網直連，實測卻是延遲 25-36ms
            // （真 LAN 應 1-4ms）、MTU 1280 → packetSize 砍半 → 每幀切更多
            // shard、叢發丟包更容易吃掉整幀，嚴重時上行佇列積壓造成
            // bufferbloat（實測控制通道 RTT 衝到 4194ms 而丟包僅 0.12%）。
            // 更糟的是下面 hole punch 那行會印「direct private address」，
            // 反而讓人以為是直連。這裡明講，省下重複的除錯輪迴。
            {
                QString activeAddrText;
                {
                    QReadLocker computerLock(&m_Computer->lock);  // §REVIEW-1215 R057
                    activeAddrText = m_Computer->activeAddress.address();
                }
                QHostAddress tgt(activeAddrText);
                if (tgt.isInSubnet(QHostAddress("10.0.0.0"), 8) ||
                    tgt.isInSubnet(QHostAddress("172.16.0.0"), 12) ||
                    tgt.isInSubnet(QHostAddress("192.168.0.0"), 16)) {
                    SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION,
                                // §P4-TUNNEL-MTU：帶上介面 MTU，收件端才分得出「真的走通道」
                                //（WARP 1280）跟 2.1.14 修掉的 PPPoE 誤判（≥1400）。
                                "[VIPLE-NAT] §P4-TUNNEL 目標 %s 是私網位址，"
                                "但路由判定要走 VPN/通道（介面 MTU %d，packetSize %d）。"
                                "區網串流繞經通道會同時放大延遲、抖動與丟包 —— "
                                "若兩端在同一區網，請在 VPN 用戶端（如 Cloudflare "
                                "WARP / Tailscale）把該網段排除（split tunnel），"
                                "或串流時暫停 VPN。",
                                qPrintable(activeAddrText), reachMtu,
                                m_StreamConfig.packetSize);
                }
            }
            break;
        default:
            // If we don't have reachability info, let moonlight-common-c decide.
            m_StreamConfig.streamingRemotely = STREAM_CFG_AUTO;
            break;
        }
    }

    // If the user has chosen YUV444 without adjusting the bitrate but the host doesn't
    // support YUV444 streaming, use the default non-444 bitrate for the stream instead.
    // This should provide equivalent image quality for YUV420 as the stream would have
    // had if the host supported YUV444 (though obviously with 4:2:0 subsampling).
    // If the user has adjusted the bitrate from default, we'll assume they really wanted
    // that value and not second guess them.
    // §RES-BITRATE：「使用者有沒有調過」改由開場判定的 m_BitrateFollowsDefault 決定（原本用值相等，寬高被 host 壓過
    // 就永遠對不上）。這裡只把 4:4:4 拿掉再推導一次；fps 用畫面 fps（m_OriginalFps），補幀看 m_BitrateFruc（4:4:4 全幀那一支維持 false）。
    // 一定要經過 refreshSessionBitrate：WS 隧道的起跑值與上限在這之前就設了，直接重算會把它蓋掉。
    if (m_BitrateYuv444 && !(m_StreamConfig.supportedVideoFormats & VIDEO_FORMAT_MASK_YUV444)) {
        m_BitrateYuv444 = false;
        refreshSessionBitrate("no 4:4:4 this session");
    }

    // VipleStream: If no STUN endpoint cached, try relay lookup.
    // §REVIEW-1119：stun* 與 uuid 是 QString，輪詢執行緒在寫鎖裡換掉。lookup 最多 5 秒，不能持鎖。
    // 已存的位址不在這裡清掉（輪詢與設定還在用）。不能當打洞目標的只拿掉這次的複本。
    QString stunIp;
    QString stunNat;
    uint16_t stunPunch = 0;
    uint16_t stunHttpPort = 0;
    QString computerUuid;
    {
        QReadLocker computerLock(&m_Computer->lock);
        stunIp = m_Computer->stunAddress.address();
        stunHttpPort = m_Computer->stunAddress.port();
        stunNat = m_Computer->stunNatType;
        stunPunch = m_Computer->stunPunchPort;
        computerUuid = m_Computer->uuid;
    }
    // §REVIEW-1215 R057：上一場打洞留下的全局 LocalControlPort 不能帶到這一場；先無條件歸零，
    // 只有本場真的呼叫 LiHolePunch() 才會再被設定。lookup 失敗／沒有 STUN 端點時也保持 0。
    LocalControlPort = 0;
    // 連線目標若是私網（RFC1918）、loopback（relay tunnel）或 CGNAT 100.64/10（Tailscale），NAT 打洞沒有意義——對 server 的
    // WAN IP 打洞必定 3 秒逾時（-4 no ACK）。目標不是 IP（hostname）時 QHostAddress 解析失敗、判斷都為 false，照舊打洞。
    // §PUNCH-LOOKUP（2026-12-28）：不打洞就也不去問 relay 對方的公網位址。原本先問再丟掉，設了 relay、host 沒回報公網位址的人
    // 每次在區網開場都多等這一次查詢（relay 連不上時最多 5 秒）。不在區網時要用的位址由輪詢自己去問
    const QHostAddress connectTarget(QString::fromUtf8(hostnameStr));
    const bool punchUseless = connectTarget.isLoopback() || connectTarget.isPrivateUse() ||
                              connectTarget.isInSubnet(QHostAddress("100.64.0.0"), 10);
    if (stunIp.isEmpty() && !punchUseless) {
        QString relayUrl = m_Preferences->relayUrl;
        QString relayPsk = m_Preferences->relayPsk;
        if (!relayUrl.isEmpty() && !computerUuid.isEmpty()) {
            SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                        "[VIPLE-NAT] No cached STUN endpoint, querying relay: %s",
                        qPrintable(relayUrl));

            auto result = RelayLookup::lookup(relayUrl, relayPsk, computerUuid, 5000);
            // §REVIEW-1119：不是公網單播 IPv4 就不寫進去，也不拿去打洞。原文不印，避免換行灌進 log。
            if (result.success && publicUnicastStunIpv4(result.stunIp)) {
                uint16_t httpPort;
                {
                    QReadLocker computerLock(&m_Computer->lock);
                    httpPort = m_Computer->activeAddress.port();
                }
                if (httpPort == 0) {
                    httpPort = 47989;
                }
                {
                    QWriteLocker computerLock(&m_Computer->lock);
                    if (m_Computer->stunAddress.address().isEmpty()) {
                        m_Computer->stunAddress = NvAddress(result.stunIp, httpPort);
                        m_Computer->stunNatType = result.natType;
                        m_Computer->stunPunchPort = result.stunPort;  // §REVIEW-1104：打洞用 relay 回報的實際埠
                    }
                    stunIp = m_Computer->stunAddress.address();
                    stunHttpPort = m_Computer->stunAddress.port();
                    stunNat = m_Computer->stunNatType;
                    stunPunch = m_Computer->stunPunchPort;
                }
                // §REVIEW-1119：lookup 的幾秒內輪詢可能已經寫進別的位址。複本再驗一次才拿去打洞，也不把原文印進 log。
                if (!publicUnicastStunIpv4(stunIp)) {
                    stunIp.clear();
                    LocalControlPort = 0;
                }
                else {
                    SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                                "[VIPLE-NAT] Relay provided endpoint: %s:%d",
                                qPrintable(stunIp), (int)stunHttpPort);
                }
            }
            else if (result.success) {
                SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION,
                            "[VIPLE-NAT] Ignoring relay STUN endpoint that is not a public IPv4 address");
            }
        }
    }
    else if (!stunIp.isEmpty() && !publicUnicastStunIpv4(stunIp)) {
        stunIp.clear();
        LocalControlPort = 0;
    }

    // VipleStream: Attempt hole punch if we have a STUN endpoint for the server.
    // This is best-effort — failure is not fatal (ENet will try connecting anyway).
    if (!stunIp.isEmpty()) {
        if (punchUseless) {
            SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                        "[VIPLE-NAT] Skipping hole punch: direct private address %s",
                        hostnameStr.constData());
            // 上一場若打過洞，HolePunch.c 的 LocalControlPort 會殘留舊 port；
            // 不歸零的話 ENet client socket 會綁死上一場的 port 而非 wildcard，
            // 該 port 被占用時 LAN 連線直接失敗。
            LocalControlPort = 0;
        }
        else {
            QByteArray serverUuid = computerUuid.toUtf8().left(16);
            QByteArray clientUuid = QByteArray(16, 0);  // placeholder
            serverUuid.resize(16, 0);

            // stunAddress stores the HTTP port (for API fallback). The hole-punch
            // intercept on Sunshine lives on the ENet control port = HTTP port + 10
            // (see Sunshine/src/stream.h CONTROL_PORT = 10). Previously this sent
            // SYNs to the HTTP port where they were silently dropped.
            // §REVIEW-1104（使用者決策 B）：有 STUN 回報的實際埠就打它（NAT 換埠時 +10 會打錯）；舊版 server 沒給才退回 +10
            // §REVIEW-1119：HTTP 埠大於 65525 時 +10 會繞回小埠。那種就不打。
            const int portSum = stunPunch != 0 ? (int)stunPunch : (int)stunHttpPort + 10;
            if (portSum <= 0 || portSum > 65535) {
                SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION,
                            "[VIPLE-NAT] Skipping hole punch: control port %d is outside 1..65535",
                            portSum);
                LocalControlPort = 0;
            }
            else {
            const uint16_t controlPort = static_cast<uint16_t>(portSum);

            SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                        "[VIPLE-NAT] Attempting hole punch to %s:%d (NAT: %s)",
                        qPrintable(stunIp),
                        controlPort,
                        qPrintable(stunNat));

            int punchResult = LiHolePunch(
                qPrintable(stunIp),
                controlPort,
                (const uint8_t *)serverUuid.constData(),
                (const uint8_t *)clientUuid.constData(),
                3000);

            if (punchResult == 0) {
                SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION, "[VIPLE-NAT] Hole punch succeeded!");
            } else {
                SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION,
                            "[VIPLE-NAT] Hole punch failed (%d), proceeding with direct connection", punchResult);
            }

            // VipleStream diag: dump the local port LiHolePunch used — ENet control
            // socket should bind to the same value so the NAT pinhole carries over.
            // (LocalControlPort is declared in HolePunch.h, defined in HolePunch.c)
            SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                        "[VIPLE-NAT] LocalControlPort = %u (ENet client will bind to this)",
                        LocalControlPort);
            }
        }
    }

#ifdef VIPLE_MPQUIC
    // §REVIEW-1215 R057：這個區塊有兩個使用點，先讀鎖內複製 isMpQuicCapable。
    bool hostMpQuic = false;
    {
        QReadLocker computerLock(&m_Computer->lock);
        hostMpQuic = m_Computer->isMpQuicCapable;
    }
    // VipleStream 2.0 §VR-LAUNCHER：PCVR 的影像強制走 RTP，VR 的實測也都在沒有 MP-QUIC 下做的——這個 session
    // 不開 QUIC，偏好設定不動（GUI 另開的 VR 子行程不帶 --no-quic，免得 session 開始時 save() 把桌面模式的
    // MP-QUIC 設定也關掉）
    if (m_VrRequested && m_Preferences->enableMpQuic && hostMpQuic) {
        SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION, "[VIPLE-VR-SESSION] PCVR: MP-QUIC off for this session (preference unchanged)");
    }
    // §VR-MULTILINK：多連線要知道 server 的每個位址，才能替 client 的每張網卡找到同子網路的那一個。
    // 沿用 MP-QUIC 的 alt peer 清單欄位（QUIC 本身在 VR session 維持關閉）。
    if ((m_VrRequested && (m_StreamConfig.vrFlags & VIPLE_VR_SF_MULTILINK)) || m_StreamConfig.flatMultilink) {
        QString activeAddr;
        QVector<NvNetworkInterface> advertisedIfaces;
        NvAddress localAddress;
        NvAddress manualAddress;
        {
            // §REVIEW-1119：同上面平面多連線，鎖外走訪 serverAdvertisedInterfaces 會用到已釋放的緩衝。
            QReadLocker computerLock(&m_Computer->lock);
            activeAddr = m_Computer->activeAddress.address();
            advertisedIfaces = m_Computer->serverAdvertisedInterfaces;
            localAddress = m_Computer->localAddress;
            manualAddress = m_Computer->manualAddress;
        }
        m_StreamConfig.quicAltPeerCount = 0;
        auto addPeer = [&](const QString& ip) {
            if (ip.isEmpty() || !usableQuicAltPeer(ip) || ip == activeAddr ||
                    m_StreamConfig.quicAltPeerCount >= QUIC_MAX_ALT_PEERS) {
                return;
            }
            for (int i = 0; i < m_StreamConfig.quicAltPeerCount; i++) {
                if (ip == QString::fromUtf8(m_StreamConfig.quicAltPeers[i])) {
                    return;
                }
            }
            const QByteArray utf8 = ip.toUtf8();
            if (utf8.size() >= QUIC_ALT_PEER_LEN) {
                return;
            }
            memcpy(m_StreamConfig.quicAltPeers[m_StreamConfig.quicAltPeerCount], utf8.constData(), utf8.size() + 1);
            m_StreamConfig.quicAltPeerCount++;
        };
        for (const auto& iface : std::as_const(advertisedIfaces)) {
            addPeer(iface.address);
        }
        if (!localAddress.isNull()) {
            addPeer(localAddress.address());
        }
        if (!manualAddress.isNull()) {
            addPeer(manualAddress.address());
        }
        SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                    "[VIPLE-VR-LINK] multi-link negotiated: %d other server address(es) known (advertised=%d)%s",
                    m_StreamConfig.quicAltPeerCount, (int)advertisedIfaces.size(),
                    (m_StreamConfig.vrFlags & VIPLE_VR_SF_MULTILINK_SELFTEST) ? " [selftest]" : "");
    }
    // Wire MP-QUIC preferences into stream config for moonlight-common-c
    if (m_Preferences->enableMpQuic && hostMpQuic && !m_VrRequested && !m_StreamConfig.flatMultilink) {
        m_StreamConfig.useQuicTransport = 1;
        m_StreamConfig.quicPort = 48010;
        m_StreamConfig.quicScheduler = m_Preferences->mpQuicScheduler;
        m_StreamConfig.quicCongestion = 1; // BBR default, optimal for streaming

        // §MP-ADV: 收集 server 的所有已知 IP 作為 alt peer。
        // 優先使用伺服器透過 /serverinfo 廣告的介面（最權威來源），
        // 再 fallback 到客戶端自己探測到的位址（向後相容舊版伺服器）。
        {
            QString activeAddr;
            QVector<NvNetworkInterface> advertisedIfaces;
            NvAddress localAddress;
            NvAddress remoteAddress;
            NvAddress manualAddress;
            int vrCaps = 0;
            {
                // §REVIEW-1119：MP-QUIC 的 alt peer 來源同樣在輪詢執行緒的寫鎖裡被換掉。
                QReadLocker computerLock(&m_Computer->lock);
                activeAddr = m_Computer->activeAddress.address();
                advertisedIfaces = m_Computer->serverAdvertisedInterfaces;
                localAddress = m_Computer->localAddress;
                remoteAddress = m_Computer->remoteAddress;
                manualAddress = m_Computer->manualAddress;
                vrCaps = m_Computer->vipleStreamVr;
            }
            m_StreamConfig.quicAltPeerCount = 0;

            auto tryAdd = [&](const QString& ip) {
                if (ip.isEmpty() || !usableQuicAltPeer(ip)) return;
                if (ip == activeAddr) return;  // 跳過當前使用的位址
                // 去重：檢查是否已加入
                for (int i = 0; i < m_StreamConfig.quicAltPeerCount; i++) {
                    if (ip == QString::fromUtf8(m_StreamConfig.quicAltPeers[i])) return;
                }
                if (m_StreamConfig.quicAltPeerCount >= QUIC_MAX_ALT_PEERS) return;
                QByteArray utf8 = ip.toUtf8();
                if (utf8.size() >= QUIC_ALT_PEER_LEN) return;
                memcpy(m_StreamConfig.quicAltPeers[m_StreamConfig.quicAltPeerCount],
                       utf8.constData(), utf8.size() + 1);
                m_StreamConfig.quicAltPeerCount++;
            };

            auto tryAddAddr = [&](const NvAddress& addr) {
                if (addr.isNull()) return;
                tryAdd(addr.address());
            };

            // 第一優先：伺服器廣告的介面（/serverinfo 的 NetworkInterface）
            for (const auto& iface : std::as_const(advertisedIfaces)) {
                tryAdd(iface.address);
            }
            // §HOTSPOT-FLAT：頭盔熱點上已經連著的裝置（App 啟動時先開的熱點，host 的無線網卡多半已經連上）。
            // /serverinfo 的快取可能還是它連上之前的，這裡直接補。不是 host 的裝置只會多一次沒有回應的探測
            if (vrCaps & VIPLE_VR_SERVER_CAP_HOTSPOT_FLAT) {
                for (const std::string& ip : FrameHotspot::peerAddresses()) {
                    tryAdd(QString::fromStdString(ip));
                }
            }

            // 第二優先：客戶端探測到的位址（向後相容無 §MP-ADV 的舊版伺服器）
            tryAddAddr(localAddress);
            tryAddAddr(remoteAddress);
            tryAddAddr(manualAddress);

            SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                        "[VIPLE-MPQUIC] Enabled (scheduler=%d, quicDup=%d, quicPunch=%d, port=%d, cc=BBR, altPeers=%d, serverAdvertised=%d)",
                        m_StreamConfig.quicScheduler, m_StreamConfig.quicDup, m_StreamConfig.quicPunch, m_StreamConfig.quicPort,
                        m_StreamConfig.quicAltPeerCount,
                        advertisedIfaces.size());
            for (int i = 0; i < m_StreamConfig.quicAltPeerCount; i++) {
                SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                            "[VIPLE-MPQUIC]   altPeer[%d]: %s",
                            i, m_StreamConfig.quicAltPeers[i]);
            }
        }

        // §5f: 0-RTT ticket store path. One file holds tickets for all
        // SNIs (picoquic keys them internally); auto-loaded at
        // quicConnect and auto-saved at disconnect.
        {
            QString base = QStandardPaths::writableLocation(QStandardPaths::AppLocalDataLocation);
            if (base.isEmpty()) {
                base = QStandardPaths::writableLocation(QStandardPaths::CacheLocation);
            }
            if (!base.isEmpty() && QDir().mkpath(base)) {
                QString ticketFile = base + "/quic-tickets.bin";
                quicSetTicketStorePath(ticketFile.toUtf8().constData());
            } else {
                quicSetTicketStorePath(nullptr);
                SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION,
                            "[VIPLE-MPQUIC] No writable data dir; 0-RTT disabled");
            }
        }
    }
#endif

    // §VIPLE-VR-LAT10：收包報告的時間換成 tracking 用的 steady_clock（host 拿同一組時鐘偏移算單向延遲）。
    // 一定要在連線開始前設：中途改值會讓 host 的 ABR 看到單向延遲跳一大段
    LiSetVrFeedbackClockOffsetUs((int64_t)std::chrono::duration_cast<std::chrono::microseconds>(
                                     std::chrono::steady_clock::now().time_since_epoch()).count() -
                                 (int64_t)LiGetMicroseconds());
    // §VR-GAME-MV（M-MV2）：這一場會用到遊戲內 MV 才向 host 提出（補幀開著＋PCVR＋--vr-game-mv 沒關）。
    // 一定要在 LiStartConnection 之前設：common-c 在 LINK_HELLO 依 sink 是否為 NULL 決定提不提出 F_GAME_MV，
    // 沒提出這一場就不會有任何 T_MV 資料報（零成本）。ring 先清掉，免得上一個場次的幀號剛好撞上
    // §VR-SYNTH-AUTO：(1) 開場選半速並補幀、半速卻不成立（XR 場次的 displayHz 只有真的減半才有值）→ 不補幀，也就不提；
    // (2) 設定是「自動」的 XR 場次：降到半速時才用得到，而這個管道只能在開場協商。host 在 /launch 的回覆裡確認了
    //     「向量只在半速時送」（§VR-MV-HALF：vrSrvFruc=1 與 vrMvHalf=1）才提；沒確認（舊 host、host 不送）就不提，
    //     和以前一樣零成本，半速的那一段用頭盔自己估的位移
    const bool synthWholeSession = m_Preferences->vrHalfRate && m_Preferences->vrSynth && (!m_XrPcvr || m_VrLaunch.displayHz != 0);
    const bool synthAutoArmed = m_XrPcvr &&
                                xrrate::SynthGate::hostHalfVectorsAgreed(m_VrLaunch.mvHalf, m_VrSession.srvFruc, m_VrSession.mvHalf);
    const bool wantGameMv = (m_XrPcvr || m_Preferences->vrEmulate) && (synthWholeSession || synthAutoArmed) &&
                            (m_Preferences->vrGameMv != 0 || m_VrLaunch.srvFruc || synthAutoArmed);
    {
        vrgamemv::Ring::instance().reset();
        vrgamemv::Ring::instance().setEmulateVerify(!m_XrPcvr && m_Preferences->vrEmulate && wantGameMv);
        if (wantGameMv) {
            LiSetVrGameMvSink(&vrgamemv::sinkEntry, nullptr);
        }
        else {
            LiSetVrGameMvSink(nullptr, nullptr);
        }
        SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION, "[VIPLE-VR-GAMEMV] host motion vectors: %s (srvFrucAsked=%d halfOnlyAsked=%d)",
                    !wantGameMv ? "not requested"
                                : (synthWholeSession ? "requested (PCVR half-rate + synth)"
                                                     : "requested (automatic frame rate: the host sends them only while the stream is at half rate)"),
                    m_VrLaunch.srvFruc ? 1 : 0, m_VrLaunch.mvHalf ? 1 : 0);
    }
    // §LAT-2D：host 宣告 <VipleStreamInput> bit 0 才送累計位移滑鼠（舊 host、上游 Sunshine 照舊可靠傳送）；--input-test-unreliable 的 A/B 量測時不用
    int hostInputCaps = 0;
    {
        QReadLocker computerLock(&m_Computer->lock);  // §REVIEW-1215 R057
        hostInputCaps = m_Computer->vipleStreamInput;
    }
    LiSetRelativeMouseCumulative((hostInputCaps & 1) != 0 && !m_Preferences->inputTestUnreliable);
    SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION, "[VIPLE-INPUT] relative mouse: %s",
                ((hostInputCaps & 1) != 0 && !m_Preferences->inputTestUnreliable) ? "cumulative (unreliable, no ACK wait)" : "reliable (legacy)");
    // §RES-BITRATE：最後送出的值（前面每個改寫點各印一行 [VIPLE-RES] bitrate a -> b）
    SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                "[VIPLE-RES] final: stream %dx%d, host fps %d (display fps %d), bitrate %d kbps (%s%s)",
                m_StreamConfig.width, m_StreamConfig.height, m_StreamConfig.fps, m_OriginalFps, m_StreamConfig.bitrate,
                m_BitrateVrKbps > 0 ? "VR" :
                (m_BitrateFollowsDefault ? "default" : (m_Preferences->bitrateFromCli ? "--bitrate" : "user setting")),
                m_StreamConfig.tunnelMaxBitrateKbps > 0 ?
                    qPrintable(QString(", relay start, limit %1").arg(m_StreamConfig.tunnelMaxBitrateKbps)) : "");
    // §CLIENT-CURSOR：協商結果在連線開始前餵給 input handler（handler 在 Session::start
    // 就建好了，那時還沒 /launch、clientCursor 還是 0；這裡是連線執行緒，主迴圈尚未開始，
    // 之後 0x5516 都只經 SDL 事件在主執行緒處理）
    if (m_InputHandler != nullptr) {
        m_InputHandler->setClientCursorEnabled(m_StreamConfig.clientCursor != 0);
    }
    int err = LiStartConnection(&hostInfo, &m_StreamConfig, &k_ConnCallbacks,
                                &m_VideoCallbacks, &m_AudioCallbacks,
                                NULL, 0, NULL, 0);
    // [VIPLE-STARTUP]：最後一個連線階段結束的時刻（各階段的起點在 clStageStarting 印）
    {
        const long long liMs = startupNowMs();
        SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION, "[VIPLE-STARTUP] t=%lld LiStartConnection returned %d", liMs, err);
        StartupSummary::current().mark(StartupSummary::ConnReturned, liMs);  // §STARTUP-SUM
    }
    if (wantGameMv) {
        // §VR-GAME-MV：連線層協商（LINK_READY 的 hubCaps）在 LiStartConnection 內完成
        SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION, "[VIPLE-VR-GAMEMV] host agreed to send game motion vectors: %s",
                    LiVrGameMvNegotiated() ? "yes" : "no");
    }

    // VipleStream: Clean up RTSP tunnel after handshake completes (or fails).
    // The tunnel is only needed for the RTSP handshake — streaming uses UDP.
    if (rtspTunnel) {
        rtspTunnel->stop();
        rtspTunnel->wait(5000);
        delete rtspTunnel;
        rtspTunnel = nullptr;
        SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION, "[VIPLE-NAT] RTSP tunnel cleaned up");
    }

    if (err != 0) {
        // We already displayed an error dialog in the stage failure
        // listener.
        return false;
    }

    // §REVIEW-1215 R057：連線建立後這一階段要用的位址／埠／憑證／能力／uuid 在讀鎖內一次複製，後面全用複本。
    QString hostActiveAddress;
    uint16_t hostActiveHttpsPort = 0;
    QSslCertificate hostServerCert;
    int hostVrCaps = 0;
    QString hostUuid;
    {
        QReadLocker computerLock(&m_Computer->lock);
        hostActiveAddress = m_Computer->activeAddress.address();
        hostActiveHttpsPort = m_Computer->activeHttpsPort;
        hostServerCert = m_Computer->serverCert;
        hostVrCaps = m_Computer->vipleStreamVr;
        hostUuid = m_Computer->uuid;
    }

    // §TS-PATH：host 走 Tailscale（100.64.0.0/10）時在背景監看路徑；掉到中繼就由輕到重嘗試恢復直連（直連時什麼都不做）
    TailscalePath::start(hostActiveAddress);

    // VipleStream §N — 啟動 in-stream file transfer client。對應 server tray
    // Send/Receive 行為，每 2s 對 host /transfer/poll 拿命令、透過 OSD overlay
    // 顯示進度。FileTransferClient 內部會 spawn 自己的 QThread + Qt event loop
    // —— 因為 Session::exec() 跑 SDL main loop，主執行緒的 Qt event loop 在
    // streaming 期間整段被 starve，QTimer / QNAM 不會運作。
    if (hostActiveHttpsPort != 0) {
        m_FileTransferClient = new FileTransferClient(
            hostActiveAddress,
            hostActiveHttpsPort,
            IdentityManager::get()->getSslConfig(),
            hostServerCert,
            nullptr);  // parent nullptr — 自己跑 thread，不掛 Session 的 child tree
        // §REVIEW-1215 R057：不修——串流中這個 queued 連線不會被處理，狀態文字不顯示（原行為）。改成串流中顯示
        // 需要一併做收掉的時機、不蓋掉滑鼠模擬的常駐提示，是新的可見行為，沒有實測，留待另外做。
        connect(m_FileTransferClient, &FileTransferClient::statusChanged,
                this, [this](const QString &status) {
                    m_OverlayManager.updateOverlayText(Overlay::OverlayStatusUpdate,
                                                       status.toUtf8().constData());
                    m_OverlayManager.setOverlayState(Overlay::OverlayStatusUpdate, true);
                });
        // §XFER-PICK：host 要 client 選檔時，worker 從自己的執行緒呼叫這個 hook；轉成 SDL 事件讓主迴圈處理
        // （主執行緒跑 SDL 迴圈，Qt 的事件迴圈在串流中不一定會跑）
        m_FileTransferClient->setPickerUiHook([](FileTransferClient::PickerUiEvent e) {
            SDL_Event ev = {};
            ev.type = SDL_USEREVENT;
            ev.user.code = SDL_CODE_XFER_PICKER;
            ev.user.data1 = reinterpret_cast<void*>(static_cast<uintptr_t>(e == FileTransferClient::PickerUiEvent::Open ? 1 : 0));
            SDL_PushEvent(&ev);
        });
        // §XFER-IMPACT：傳輸實際開始／結束時直接更新主執行緒的追蹤器（worker 執行緒呼叫，不排 SDL 事件）
        m_XferImpactEnabled.store(true, std::memory_order_release);
        m_FileTransferClient->setTransferStateHook([this](bool active) {
            noteFileTransferActivity(active);
        });
        // §PERF-1113：頭盔 VR 串流時每 10 秒才問一次（原本 2 秒）。功能保留，只是 host 送檔最多晚 10 秒才開始；
        // 每次輪詢都是一次 HTTPS 往返，戴著的時候不值得每 2 秒把 Wi-Fi 叫醒一次
        if (m_XrPcvr) {
            m_FileTransferClient->setPollIntervalMs(10000);
        }
        m_FileTransferClient->start();
        SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                    "[VIPLE-XFER] FileTransferClient started for %s:%u (worker thread)",
                    hostActiveAddress.toUtf8().constData(),
                    hostActiveHttpsPort);
    }

    // §SC-HID: 連線建立後啟動 passthrough 讀取執行緒（vendor 介面已在 Session::start() prepare 好；
    // 暖機查詢由讀取執行緒代跑，這裡不會碰任何 hidapi 呼叫）
    m_ScHid.start();
    // §FRAME-HOTSPOT-PAUSE：經 VPN 連到 host 的場次，Steam Frame 自己的串流轉接器熱點沒有人用，卻要和外面的 Wi-Fi 分同一顆
    // 無線電（每約 30 秒搶走幾秒）。熱點開著、上面又沒有任何裝置時先暫停它，串流結束還原；使用者自己關掉的不碰。
    // 放在擋掃描之前：熱點停下來之後 wlanap 就不會被列進去。其他平台與不是經 VPN 的場次什麼都不做
    {
        bool viaVpn = m_ViaVpn;
        const QHostAddress hostAddr(hostActiveAddress);
        if (!viaVpn && !hostAddr.isNull()) {
            // §REVIEW-1215 R057：不修——自訂封包大小時刻意不查路徑，只補判 Tailscale 位址是已知限制（其他 VPN 下
            // 熱點不會暫停）；改判斷條件會動到熱點啟閉的時機，沒有實測。
            // 自訂封包大小時上面不查路徑：對端是 Tailscale 位址也算（100.64.0.0/10、fd7a:115c:a1e0::/48）
            viaVpn = hostAddr.isInSubnet(QHostAddress(QStringLiteral("100.64.0.0")), 10) ||
                     hostAddr.isInSubnet(QHostAddress(QStringLiteral("fd7a:115c:a1e0::")), 48);
        }
        m_FrameHotspot.pauseIfUnused(viaVpn);
        // §FRAME-HOTSPOT-AUTO：host 在區網裡、熱點關著：自動開起來。等不到這台 host 就關掉；連著玩下一個遊戲時留著，
        // App 結束（或當掉）、換到另一台 host 等不到時才關
        // §HOTSPOT-FLAT（2026-11-18）：平面場次也開——host 收得了熱點資訊、而且這一場有 MP-QUIC（第二條路徑由它用）
        m_HotspotFlat = !viaVpn && !(m_StreamConfig.vrFlags & VIPLE_VR_SF_ENABLED) &&
                        (m_StreamConfig.useQuicTransport || m_StreamConfig.flatMultilink) &&
                        (hostVrCaps & VIPLE_VR_SERVER_CAP_HOTSPOT_FLAT);
        if (!viaVpn && ((m_StreamConfig.vrFlags & VIPLE_VR_SF_ENABLED) || m_HotspotFlat)) {
            std::string ssid, key;
            // §HOTSPOT-ADAPT 第 3 步：server 會回報熱點加入狀態時，FrameHotspot 才會依回報提早關、送 HOTSPOT_STATE
            m_FrameHotspot.setServerReports((hostVrCaps & VIPLE_VR_SERVER_CAP_HOTSPOT_STATUS) != 0);
            if (readVrHotspotCreds(&ssid, &key)) {
                m_FrameHotspot.openForLan(ssid, key, hostUuid.toStdString());
            }
            // §REVIEW-1119：非 Linux 的 openForLan 不會清這兩串。Linux 上它會先 scrub 再 clear，這裡 size 已是 0，不會再寫。
            wipeStdString(ssid);
            wipeStdString(key);
        }
    }
    // §WIFI-SCANBLOCK：Steam Frame 上串流期間擋住 Wi-Fi 背景掃描（和 Steam 內建串流同一個做法）；其他平台什麼都不做
    m_WifiScanBlock.start();

    // §VR：tracking 上行（M1a 為合成 pose）。LiStartConnection 已依 vrFlags 生效
    // §LAT-2D（dev，--input-test）：每 4 ms 送一次 +1／-1 像素的相對滑鼠移動（左右交替，游標不會跑掉），
    // host 的 [VIPLE-INPUT10] 依到達間隔看輸入有沒有被卡住（例：可靠傳輸等 ACK、影像方向塞車時 ACK 晚到）
    LiSetRelativeMouseUnreliable(m_Preferences->inputTestUnreliable);  // §LAT-2D（dev）
    if (m_Preferences->inputTest) {
        m_InputTestStop = false;
        m_InputTestThread = std::thread([this]() {
            SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION, "[VIPLE-INPUT-TEST] sending a +/-1 px mouse move every 4 ms");
            short dir = 1;
            auto next = std::chrono::steady_clock::now();
            while (!m_InputTestStop.load()) {
                LiSendMouseMoveEvent(dir, 0);
                dir = -dir;
                next += std::chrono::milliseconds(4);
                std::this_thread::sleep_until(next);
            }
        });
    }

    if (m_HotspotFlat) {
        checkAndSendVrHotspotInfo();  // §HOTSPOT-FLAT
        sendVrHotspotStateIfAny(m_FrameHotspot);  // §HOTSPOT-ADAPT：這一場不開熱點（CLOSED）或只問（QUERY）
    }
    if (m_StreamConfig.vrFlags & VIPLE_VR_SF_ENABLED) {
        checkAndSendVrHotspotInfo();
        sendVrHotspotStateIfAny(m_FrameHotspot);  // §HOTSPOT-ADAPT
        // §VR-MIC：頭盔麥克風 → host 的 Steam Streaming Microphone
        if ((hostVrCaps & VIPLE_VR_SERVER_CAP_MIC) && m_Preferences->vrMic) {
            m_Mic = MicCapture::start([](const uint8_t* payload, int len) {
                uint8_t tlv[2 + VIPLE_VR_MAX_CTRL_PAYLOAD];
                if (len <= 0 || len > VIPLE_VR_MAX_CTRL_PAYLOAD) {
                    return;
                }
                tlv[0] = VIPLE_VR_C2S_MIC;
                tlv[1] = static_cast<uint8_t>(len);
                memcpy(tlv + 2, payload, static_cast<size_t>(len));
                LiSendVrMessage(tlv, len + 2, false);
            });
        }
        else {
            SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION, "[VIPLE-VR-MIC] not sending the microphone (%s)",
                        !(hostVrCaps & VIPLE_VR_SERVER_CAP_MIC) ? "host has no Steam Streaming Microphone or is too old"
                                                               : "turned off in settings");
        }
        VrSyntheticMotion motion = (VrSyntheticMotion)m_Preferences->vrSyntheticMotion;
#ifdef HAVE_OPENXR
        if (m_XrPcvr && m_XrContext != nullptr) {
            // M4a R1：HMD 樣本來自 XR runtime（destroyXrContext 會先 stop 這條執行緒）
            XrContext* xr = m_XrContext;
            // dev（--vr-synthetic-hmd）：頭的姿態換成合成運動，其餘（取樣時機、predictNs、控制器）照舊來自 XR runtime。
            // 無人配戴的場次頭盔是靜止的，host 端「對不到算圖姿態」這類只有頭在動才出現的現象驗不到
            const bool syntheticHmd = m_Preferences->vrSyntheticHmd;
            const bool syntheticHands = m_Preferences->vrSyntheticHands;  // dev：控制器換成在眼前揮動的合成姿態
            const bool syntheticToss = m_Preferences->vrSyntheticToss;    // dev：左手換成每 2 秒一次的拋球動作
            const auto synthStart = std::chrono::steady_clock::now();
            // dev（--vr-synthetic-hmd）：頭的合成軌跡，起點就是 synthStart。下面的來源照它算送給 host 的樣本，XrContext 量
            // 姿態誤差／落後時也拿同一條當基準（頭盔真的姿態放著不動，拿來比只會量到一兩公尺的誤差、估不出落後）
            VrSyntheticHeadTrack synthHead;
            synthHead.motion = motion;
            synthHead.startNs = (uint64_t)std::chrono::duration_cast<std::chrono::nanoseconds>(synthStart.time_since_epoch()).count();
            if (syntheticHmd) {
                SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION,
                            "[VIPLE-VR-POSE] dev: --vr-synthetic-hmd - the head pose sent to the host is synthetic (%s), not the tracked one. "
                            "The picture will swing in the headset; do not wear it.",
                            vrSyntheticMotionName(motion));
                if (xr->setPcvrSyntheticPoseRef(synthHead)) {
                    SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION,
                                "[VIPLE-VR-POSEERR] dev: pose error and lag are measured against the synthetic head pose (--vr-synthetic-hmd)");
                }
                else {
                    // frameloop 模式：這一格的顯示時刻只有估計值（約兩個週期），對不準合成軌跡上的時刻，量出來的落後會差好幾毫秒
                    SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION,
                                "[VIPLE-VR-POSEERR] dev: --vr-synthetic-hmd without an XrTime conversion (frameloop tracking) - the display time "
                                "cannot be placed on the synthetic motion exactly, so pose error and lag are still measured against the tracked head pose");
                }
            }
            const double syntheticMenuAt = m_Preferences->vrSyntheticMenuAtSec;  // dev：第幾秒按一下左手 MENU
            // dev（--vr-puppet，2026-12-08 起真頭盔也可用）：頭的朝向與兩支控制器的姿態、按鍵照文字檔（vrsynthetic.h 的格式），
            // 每 50 ms 重讀一次。無人場次要把遊戲帶過開場畫面、進到遊玩畫面量幀率時用：頭盔擺著不動、沒有手把輸入，
            // 遊戲會停在第一個要按鍵的畫面。送給 host 的頭部姿態是檔案裡的，不是頭盔實際的——戴著看畫面會跟頭對不上，不要戴。
            const std::string puppetPath = m_Preferences->vrPuppetFile.toStdString();
            if (!puppetPath.empty()) {
                SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION,
                            "[VIPLE-VR-INPUT] dev: --vr-puppet on a real headset - the head pose, both controllers and their buttons sent to the "
                            "host follow %s, not the tracked ones. Do not wear the headset.",
                            puppetPath.c_str());
            }
            const bool syntheticGaze = m_Preferences->vrSyntheticGaze;  // dev（§VR-FOVEA-TILES）
            if (syntheticGaze) {
                SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                            "[VIPLE-VR-GAZE] dev: --vr-synthetic-gaze - the gaze sent to the host is synthetic (saccades every 0.7 s, pursuit, blinks), not the tracked one");
            }
#ifdef Q_OS_ANDROID
            // §VIPLE-QUEST-P3：頭盔拿下時維持最後一筆有效 HMD 姿態（只在這條追蹤執行緒存取）
            struct QuestPoseHold {
                bool valid = false;
                VIPLE_VR_POSE pose = {};
                uint32_t predictNs = 20000000;
            };
            auto questHold = std::make_shared<QuestPoseHold>();
#endif
            m_VrTracking.setSource([xr, syntheticHmd, syntheticHands, syntheticToss, syntheticGaze, syntheticMenuAt, synthHead, synthStart, puppetPath
#ifdef Q_OS_ANDROID
                                    , questHold
#endif
                                    ](VIPLE_VR_TRACKING* s) {
                uint32_t predict = 0;
                VIPLE_VR_POSE& hmd = s->pose[VIPLE_VR_POSE_HMD];
                const bool sampled = xr->sampleHmd(hmd.pos, hmd.rot, hmd.linVel, hmd.angVel, &predict);
                if (sampled) {
                    s->predictNs = predict;
#ifdef Q_OS_ANDROID
                    // 有效樣本：記起來，戴回時就是從這裡自然恢復
                    questHold->valid = true;
                    questHold->pose = hmd;
                    questHold->predictNs = predict;
                    // 明確沒戴（XR_EXT_user_presence＝0）就不宣稱 PRESENCE，讓 host 進入待機／暫停
                    s->flags = VIPLE_VR_TRK_HMD;
                    if (xr->questUserPresent() != 0) {
                        s->flags |= VIPLE_VR_TRK_PRESENCE;
                    }
#else
                    s->flags = VIPLE_VR_TRK_HMD | VIPLE_VR_TRK_PRESENCE;
#endif
                }
                else {
#ifdef Q_OS_ANDROID
                    // 姿態無效或全零（頭盔拿下）：不把 0,0,0 當成有效姿態送出去（host 的鏡頭會跳到地板或原點）。
                    // 維持最後一筆有效姿態、一筆都還沒有就不送。
                    // PRESENCE 只在 runtime 明確說有人戴（user presence＝1，例如鏡頭被遮住短暫失去追蹤）時保留；
                    // 不知道（-1）或沒戴（0）都清掉，讓 host 知道沒有人在看。
                    if (!questHold->valid) {
                        return false;
                    }
                    hmd = questHold->pose;
                    s->predictNs = questHold->predictNs;
                    predict = questHold->predictNs;  // §REVIEW-1215 R057：後面合成 HMD/手/toss/puppet 的時間戳也要用同一個預測
                    s->flags = VIPLE_VR_TRK_HMD;
                    if (xr->questUserPresent() == 1) {
                        s->flags |= VIPLE_VR_TRK_PRESENCE;
                    }
#else
                    return false;
#endif
                }
                // M4a R2：左右控制器（pose、按鍵、pressCtr、flags active／focused）
                xr->sampleControllers(s);
                if (xr->pcvrGazeFovea()) {  // §VR-GAZE-FOVEA：協商成功才取樣（沒開時省掉每秒 ~576 次 xrLocateSpace）
#ifdef Q_OS_ANDROID
                    const bool trackedGaze = xr->sampleEyeGaze(s);
                    if (!trackedGaze && !syntheticGaze) {
                        // Quest 3 沒有眼動追蹤：送固定正前方（信心 255），host 的注視點就固定在畫面中心。
                        // 只影響 Android；Frame 沒有眼動資料時維持原本的不送。
                        s->gaze.yawF16 = 0;
                        s->gaze.pitchF16 = 0;
                        s->gaze.confidence = 255;
                        s->gaze.sampleAgeMs = 0;
                        s->gaze.flags = 0;
                        s->flags |= VIPLE_VR_TRK_GAZE;
                    }
#else
                    xr->sampleEyeGaze(s);
#endif
                    if (syntheticGaze) {
                        // dev（--vr-synthetic-gaze）：視線換成合成的掃視／追視（沒人戴時真的視線無效）
                        vrSyntheticGaze(std::chrono::duration<double>(std::chrono::steady_clock::now() - synthStart).count(), s);
                    }
                }
                if (syntheticHmd) {
                    // 樣本的語意是「sampleTimeNs＋predictNs 那一刻的姿態」：真的樣本是 runtime 預測到那一刻的，host 也把它當成
                    // 那一刻的姿態再往後外插。合成的照同一刻算，位置、方向、速度都是。2026-10-10 之前送的是「現在」的姿態，
                    // host 以為它已經是 predictNs 之後的，少外插了這麼多：算繪姿態在合成軌跡上固定落後一個 predictNs
                    // （頭盔上約 26 ms），拿合成軌跡當基準量落後、讓 host 的 §VR-PREDICT 去補，收斂的值就和實際配戴不同
                    synthHead.poseAt(s->sampleTimeNs + predict, &hmd);
                }
                // 合成的手和合成的頭一樣，照「sampleTimeNs＋predictNs 那一刻」算（2026-11-14：原本用「現在」——取樣之後才讀時鐘，
                // 這條執行緒被擠到的那幾拍，合成的姿態就和它標的時刻差了那麼多；量拍子軌跡的平滑度時這會算成是我們的抖動）
                const double synthT = (double)(int64_t)(s->sampleTimeNs + predict - synthHead.startNs) * 1e-9;
                if (syntheticHands) {
                    vrSyntheticHands(synthT, s);
                }
                if (syntheticToss) {
                    vrSyntheticToss(synthT, s);
                }
                vrSyntheticMenu(std::chrono::duration<double>(std::chrono::steady_clock::now() - synthStart).count(), syntheticMenuAt, s);
                if (!puppetPath.empty()) {
                    // 最後套用：頭與兩支控制器整組換成檔案裡的（控制器標成有在追蹤）
                    vrSyntheticPuppet(synthT, puppetPath.c_str(), s);
                }
                return true;
            }, !puppetPath.empty() ? "xr+puppet" : syntheticHmd ? "xr+synthetic-hmd" : (m_XrContext->trackingThreadMode() ? "xr-thread" : "xr-frameloop"));
        }
#endif
        m_VrTracking.setSyntheticHands(m_Preferences->vrSyntheticHands);
        m_VrTracking.setSyntheticToss(m_Preferences->vrSyntheticToss);
        m_VrTracking.setSyntheticMenuAt(m_Preferences->vrSyntheticMenuAtSec);
        m_VrTracking.setSyntheticPadTest(m_Preferences->vrSyntheticPadTestSec);
        m_VrTracking.setPuppetPath(m_Preferences->vrPuppetFile.toStdString());
        if (!m_Preferences->vrPuppetFile.isEmpty()) {
            SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION,
                        "[VIPLE-VR-INPUT] dev: --vr-puppet - poses and buttons follow %s (with --vr-emulate, or on a real headset in PCVR)",
                        qUtf8Printable(m_Preferences->vrPuppetFile));
        }
        if (m_Preferences->vrSyntheticPadTestSec > 0.0) {
            SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION,
                        "[VIPLE-VR-PADMODE] dev: --vr-synthetic-pad-test - the Xbox controller mode button sequence starts %.1f s after tracking "
                        "starts (only with --vr-emulate)",
                        m_Preferences->vrSyntheticPadTestSec);
        }
        if (m_Preferences->vrSyntheticMenuAtSec > 0.0) {
            // host 只在左手控制器 active 時才看按鍵：--vr-emulate 一定是；真的 XR 連線上沒被追蹤、又沒有合成的手，這一下會被丟掉
            SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION,
                        "[VIPLE-VR-INPUT] dev: --vr-synthetic-menu-at - the left MENU button is pressed %.1f s after tracking starts "
                        "(toggles the host's SteamVR dashboard)%s",
                        m_Preferences->vrSyntheticMenuAtSec,
                        m_Preferences->vrSyntheticHands ? "" :
                        "; on a real XR runtime the host ignores it unless the left controller is tracked - add --vr-synthetic-hands");
        }
        m_VrTracking.start(s_VrTrackingHz > 0 ? s_VrTrackingHz : m_StreamConfig.fps, motion);
        if (m_Preferences->vrEmulate && !m_Preferences->vrTestHz.isEmpty()) {
            // §VR-RATE-HZ（dev）：--vr-test-hz 的時間表（格式在 commandlineparser.cpp 驗過：<Hz>@<秒>，逗號分隔）
            // §REVIEW-1215 R057：和 vrTestHzStop／回呼共用同一把鎖；重填 plan 時遞增 generation，舊場次晚到的回呼會直接退出。
            int planSize = 0;
            int startHz = 0;
            bool configured = false;
            {
                std::lock_guard<std::mutex> lock(s_VrTestHzMutex);
                if (s_VrTestHz.timer == 0) {
                    s_VrTestHz = VrTestHzState();
                    const QStringList items = m_Preferences->vrTestHz.split(QLatin1Char(','), Qt::SkipEmptyParts);
                    for (const QString& item : items) {
                        const QStringList kv = item.split(QLatin1Char('@'));
                        if (kv.size() == 2) {
                            s_VrTestHz.plan.emplace_back(kv[1].toDouble(), kv[0].toInt());
                        }
                    }
                    std::sort(s_VrTestHz.plan.begin(), s_VrTestHz.plan.end());
                    s_VrTestHz.startHz = m_StreamConfig.fps;
                    s_VrTestHz.startTicks = SDL_GetTicks();
                    s_VrTestHzStopped.store(false, std::memory_order_release);
                    const uint32_t generation = ++s_VrTestHzGeneration;
                    s_VrTestHz.timer = SDL_AddTimer(100, vrTestHzTimer,
                                                    reinterpret_cast<void*>(static_cast<uintptr_t>(generation)));
                    planSize = static_cast<int>(s_VrTestHz.plan.size());
                    startHz = s_VrTestHz.startHz;
                    configured = true;
                }
            }
            if (configured) {
                SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION,
                            "[VIPLE-VR-HZ] dev: --vr-test-hz - %d refresh-rate change request(s) will be sent to the host (stream starts at %d Hz): %s",
                            planSize, startHz, qUtf8Printable(m_Preferences->vrTestHz));
            }
        }
#ifdef HAVE_OPENXR
        if (m_XrPcvr && m_Preferences->vrTestHaptic && m_VrTestHapticTimer == 0) {
            // M4a R2（dev）：每 3 s 本地注入一則 HAPTIC（左右交替），走與 server 訊息相同的
            // clVrMessage → SDL_USEREVENT → handleVrMessage 路徑。destroyXrContext 前移除
            SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION,
                        "[VIPLE-VR-HAPTIC] dev --vr-test-haptic: injecting a local HAPTIC every 3 s");
            m_VrTestHapticTimer = SDL_AddTimer(3000, [](Uint32 interval, void* param) -> Uint32 {
                auto* self = static_cast<Session*>(param);
                const uint32_t n = ++self->m_VrTestHapticSeq;
                uint8_t tlv[2 + sizeof(VIPLE_VR_TLV_HAPTIC)] = {};
                tlv[0] = VIPLE_VR_S2C_HAPTIC;
                tlv[1] = (uint8_t)sizeof(VIPLE_VR_TLV_HAPTIC);
                VIPLE_VR_TLV_HAPTIC h;
                memset(&h, 0, sizeof(h));
                h.device = (n & 1) ? VIPLE_VR_POSE_LEFT : VIPLE_VR_POSE_RIGHT;
                h.durationUs = 120000;
                h.frequencyHz = 160.0f;
                h.amplitude = 0.6f;
                h.eventId = n;
                h.timestampNs = (uint64_t)std::chrono::duration_cast<std::chrono::nanoseconds>(
                    std::chrono::steady_clock::now().time_since_epoch()).count();
                memcpy(tlv + 2, &h, sizeof(h));
                self->clVrMessage(tlv, (int)sizeof(tlv));
                return interval;
            }, this);
        }
#endif
    }

    // [VIPLE-SESSION] 一行結構化 session 標記：每秒遙測行不帶 host/codec，
    // 事後跨 session log 分析靠這行把遙測歸戶到正確的 host/session。
    SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                "[VIPLE-SESSION] host=%s app=%d fps=%d bitrate=%d codecs=0x%x",
                hostActiveAddress.toUtf8().constData(),
                m_App.id,
                m_StreamConfig.fps,
                m_StreamConfig.bitrate,
                (unsigned int)m_StreamConfig.supportedVideoFormats);
#ifdef Q_OS_LINUX
    // §SF-ENV（M2a）：session 開場補一行執行環境摘要。summaryLine() 尾端已現取 SDL 實際採用的
    // video driver 與 SDL_APP_ID（sdl-driver=／sdl-app-id=；R3 驗收：Flatpak 的 SDL3＋sdl2-compat
    // 下 env 可能沒生效，要看 SDL 自己的值），這裡不再另外印。非 Linux 不編譯（summaryLine 也是空字串）。
    {
        const QString sfEnv = SfEnv::summaryLine();
        if (!sfEnv.isEmpty()) {
            SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                        "[VIPLE-SF-ENV] session: %s",
                        sfEnv.toUtf8().constData());
        }
    }
#endif

    // [VIPLE-STARTUP]：連線執行緒這一側做完（LiStartConnection 之後的雜項也算在內）；之後回主執行緒建視窗與解碼器
    SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION, "[VIPLE-STARTUP] t=%lld connectionStarted", startupNowMs());
    // §STREAM-ID：LiStartConnection 成功才到這裡。心跳在主執行緒的 SDL 迴圈，第一筆是 60 秒。
    {
        m_VipleStreamStartTicks = SDL_GetTicks();
        m_VipleStreamNextAliveTicks = m_VipleStreamStartTicks + 60000;
        const QByteArray streamIdLog = vipleStreamIdForLog(m_VipleStreamId);
        SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                    "[VIPLE-STREAM-ID] start id=%s role=client",
                    streamIdLog.constData());
        m_VipleStreamStarted = true;
    }
    emit connectionStarted();
    return true;
}

void Session::flushWindowEvents()
{
    // Pump events to ensure all pending OS events are posted
    SDL_PumpEvents();

    // Insert a barrier to discard any additional window events.
    // We don't use SDL_FlushEvent() here because it could cause
    // important events to be lost.
    m_FlushingWindowEventsRef++;

    // This event will cause us to set m_FlushingWindowEvents back to false.
    SDL_Event flushEvent = {};
    flushEvent.type = SDL_USEREVENT;
    flushEvent.user.code = SDL_CODE_FLUSH_WINDOW_EVENT_BARRIER;
    // §REVIEW-1103：推不進去（佇列滿或被 filter 擋）時 ref 永遠不會歸零，之後所有視窗事件都被丟掉
    if (SDL_PushEvent(&flushEvent) <= 0) {
        m_FlushingWindowEventsRef--;
    }
}

void Session::setShouldExit(bool quitHostApp)
{
    // If the caller has explicitly asked us to quit the host app,
    // override whatever the preferences say and do it. If the
    // caller doesn't override to force quit, let the preferences
    // dictate what we do.
    if (quitHostApp) {
        m_Preferences->quitAppAfter = true;
    }

    // 使用者主動要求退出——之後才到的 connectionTerminated 不再彈錯誤框
    m_UserInitiatedQuit.store(true);

    m_ShouldExit = true;
}

bool Session::cancelStart()
{
    if (m_Started) {
        return false;
    }
    m_StartCancelled = true;
    SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION, "[VIPLE-RELEASE-GATE] left before the stream started; not starting");
    return true;
}

void Session::start()
{
    // Wait for any old session to finish cleanup
    // §RELEASE-GATE（2026-12-20）：上一場的清理（含送 /cancel，逾時 30 秒）做完才放這個 semaphore，所以同一個行程裡
    // 晚到的 /cancel 不會關到新場次。原本在主執行緒上直接等，主機回得慢時介面整個凍住、看不出在等；改成過一會兒再試，
    // 「正在啟動…」那一頁與轉圈照常畫。不另設上限：清理的每一步都有自己的逾時，semaphore 沒放之前也不能開始。
    // 事件照常處理之後，使用者等的時候可以按 Esc 離開那一頁：頁面會呼叫 cancelStart()，這裡就不可以再開場次。
    if (m_StartCancelled) {
        return;
    }
    if (!s_ActiveSessionSemaphore.tryAcquire()) {
        if (m_PreviousSessionWaitMs < 0) {
            m_PreviousSessionWaitMs = startupNowMs();
            SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                        "[VIPLE-RELEASE-GATE] waiting for the previous session to finish cleaning up (it may still be sending /cancel)");
        }
        // 多半幾十毫秒就等完；開關一次介面的手把導覽比那還久，等超過半秒才通知
        else if (!m_PreviousSessionWaitNotified && startupNowMs() - m_PreviousSessionWaitMs >= 500) {
            m_PreviousSessionWaitNotified = true;
            emit previousSessionWait(true);
        }
        QTimer::singleShot(20, this, &Session::start);
        return;
    }
    if (m_PreviousSessionWaitMs >= 0) {
        SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION, "[VIPLE-RELEASE-GATE] waited %lld ms for the previous session",
                    startupNowMs() - m_PreviousSessionWaitMs);
        m_PreviousSessionWaitMs = -1;
        // 沒發過 true 也發：等的途中別頁蓋上來時，串流頁的 onDeactivating 會把手把導覽打開
        m_PreviousSessionWaitNotified = false;
        emit previousSessionWait(false);
    }

    m_Started = true;

    // [VIPLE-STARTUP]：initialize 結束到這裡之間是介面那一側（啟動警告的提示等）與等上一場清理
    SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION, "[VIPLE-STARTUP] t=%lld start", startupNowMs());

    // We're now active
    s_ActiveSession = this;

    // §SC-HID / §SC-THREAD-OWNER：先在主執行緒開好 Steam Controller 的 vendor 介面（不碰連線、
    // 不送 feature），下面 SdlInputHandler 建構時才知道要不要把 SC 家族加進 SDL 忽略清單——
    // SDL 3.4.x 內建的 Steam hidapi 驅動會自己開同一組介面送 feature report，與 passthrough
    // 搶一次性暫存器。開不到（沒插、Linux 沒 hidraw 權限）就不加，SC 照舊當一般 SDL 手把。
    // validateLaunch() 已 HidProbe::refresh() 過：卡死的 SC 在 prepare() 內就被拒絕。
    m_ScHid.prepare();
    m_ScHid.hidDevicesChanged();   // §SC-HOTPLUG：記下 HID 變動計數的基準

    // Initialize the gamepad code with our preferences
    // NB: m_InputHandler must be initialize before starting the connection.
    m_InputHandler = new SdlInputHandler(*m_Preferences, m_StreamConfig.width, m_StreamConfig.height);

    decideViewPhaseLocked();

    // Kick off the async connection thread then return to the caller to pump the event loop
    auto thread = new AsyncConnectionStartThread(this);
    QObject::connect(thread, &QThread::finished, this, &Session::exec);
    QObject::connect(thread, &QThread::finished, thread, &QThread::deleteLater);
    thread->start();
}

void Session::interrupt()
{
    // interrupt() 只由使用者／UI 主動中止時呼叫——視同使用者退出
    m_UserInitiatedQuit.store(true);

    // Stop any connection in progress
    LiInterruptConnection();

    // Inject a quit event to our SDL event loop
    SDL_Event event;
    event.type = SDL_QUIT;
    event.quit.timestamp = SDL_GetTicks();
    SDL_PushEvent(&event);
}

// §SC-HOTPLUG（2026-10-24）：passthrough 原本只在 Session::start() 列舉一次，串流開始後才
// 連上的 Steam Controller（藍牙 SC 從休眠醒來最常見）整場都不會被接手；中途斷線的 SC
// 也接不回來。主迴圈每秒看一次：
//   - passthrough 在跑、讀取執行緒回報裝置不在了 → stop()，SDL 忽略清單拿掉 SC 家族
//   - passthrough 沒在跑、SDL 偵測到 HID 裝置變動 → 重新 prepare()；開到就把已走 SDL
//     路徑的 Valve 手把收掉、加回忽略清單，再 start()
// 全部在主執行緒，與 Session::start() 的 prepare() 同一條執行緒；hidapi 的同步呼叫仍只在
// SC-HID 讀取執行緒上（prepare 只做列舉與開 handle）。
void Session::pollScHidHotplug()
{
    const Uint32 now = SDL_GetTicks();
    if (m_ScHidHotplugTick != 0 && now - m_ScHidHotplugTick < 1000) {
        return;
    }
    m_ScHidHotplugTick = now ? now : 1;
    if (m_InputHandler == nullptr) {
        return;
    }

    if (m_ScHid.isPrepared()) {
        if (m_ScHid.devicesGone()) {
            // §INPUT-STALL（A.3-2）：這裡是主執行緒，不可用會等讀取執行緒最多 1 秒的 stop()。
            // stopNonBlocking() 不等：讀取執行緒設了 devicesGone 之後通常幾毫秒內就退出，這一次就收掉；
            // 還沒退出就回 false，下一次輪詢（約 1 秒後）再來，等滿上限照 stop() 的規則遺棄。
            // 收掉之前 isPrepared() 仍為 true，下面的重新 prepare() 不會跑，SDL 忽略清單也維持不變。
            if (!m_ScHid.stopNonBlocking()) {
                return;
            }
            m_InputHandler->setScHidPassthroughPrepared(false);
            SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                        "[SC-HID] hotplug: Steam Controller gone - passthrough stopped, waiting for it to come back");
        }
        else {
            // 在跑時也更新基準，免得之後一次把累積的變動當成新裝置
            m_ScHid.hidDevicesChanged();
        }
        return;
    }

#ifdef Q_OS_WIN32
    // §REVIEW-1104：不在 SDL 主迴圈同步等待 HidProbe::refresh()，改由工作執行緒探測完再於後續輪詢 prepare
    static std::atomic<bool> s_HotplugProbeRunning {false};
    static std::atomic<bool> s_HotplugProbeReady {false};
    if (s_HotplugProbeRunning.load()) {
        return;
    }
    if (!s_HotplugProbeReady.exchange(false)) {
        if (!m_ScHid.hidDevicesChanged()) {
            return;
        }
        s_HotplugProbeRunning.store(true);
        struct ProbeTask {
            static int SDLCALL run(void*) {
                HidProbe::refresh();
                s_HotplugProbeReady.store(true);
                s_HotplugProbeRunning.store(false);
                return 0;
            }
        };
        SDL_Thread* probeThread = SDL_CreateThread(&ProbeTask::run, "ScHidHotplugProbe", nullptr);
        if (probeThread != nullptr) {
            SDL_DetachThread(probeThread);
        }
        else {
            s_HotplugProbeRunning.store(false);
        }
        return;
    }
#else
    if (!m_ScHid.hidDevicesChanged()) {
        return;
    }
#endif
    if (!m_ScHid.prepare(true /* quiet */)) {
        return;
    }
    SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                "[SC-HID] hotplug: Steam Controller appeared mid-session - taking it over");
    m_InputHandler->setScHidPassthroughPrepared(true);
    m_ScHid.start();
}

bool Session::hardwareDecoderNomemGiveUp(IVideoDecoder* decoder)
{
#ifndef HAVE_FFMPEG
    Q_UNUSED(decoder);
    return false;
#else
    // 連續兩次：這個實例一張都沒交出，而且是連續失敗重置、這一輪出現過 ENOMEM。只算硬體解碼器。
    static constexpr int kHwDecoderNomemGiveUpStarts = 2;

    auto* ffmpeg = dynamic_cast<FFmpegVideoDecoder*>(decoder);
    if (ffmpeg == nullptr) {
        return false;
    }
    const FFmpegVideoDecoder::NomemFacts facts = ffmpeg->nomemFacts();
    if (facts.decodedAnyFrame) {
        // 第一張成功時解碼執行緒已經歸零。這裡再寫一次，蓋掉和這次重置交錯的窗口。
        m_HwDecNomemFailedStarts.store(0, std::memory_order_release);
        return false;
    }
    if (!facts.hardware || !facts.sawEnomem || !facts.consistentFailureReset) {
        return false;
    }
    const int starts = m_HwDecNomemFailedStarts.fetch_add(1, std::memory_order_acq_rel) + 1;
    return starts >= kHwDecoderNomemGiveUpStarts;
#endif
}

void Session::exec()
{
    // If the connection failed, clean up and abort the connection.
    if (!m_AsyncConnectionSuccess) {
        delete m_InputHandler;
        m_InputHandler = nullptr;
        destroyXrContext();  // §VR M3a X1
        releaseXrOwner();
        SDL_QuitSubSystem(SDL_INIT_VIDEO);
        QThreadPool::globalInstance()->start(new DeferredSessionCleanupTask(this));
        return;
    }

    // [VIPLE-STARTUP]：連線執行緒結束、回到主執行緒的時刻（之後建視窗，SHOWN 才建解碼器）
    {
        const long long execMs = startupNowMs();
        SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION, "[VIPLE-STARTUP] t=%lld exec begin", execMs);
        StartupSummary::current().mark(StartupSummary::ExecBegin, execMs);  // §STARTUP-SUM
    }

    // Pump the Qt event loop one last time before we create our SDL window
    // This is sometimes necessary for the QML code to process any signals
    // we've emitted from the async connection thread.
    QCoreApplication::processEvents(QEventLoop::ExcludeUserInputEvents);
    QCoreApplication::sendPostedEvents();

    int x, y, width, height;
    getWindowDimensions(x, y, width, height);

#ifdef STEAM_LINK
    // We need a little delay before creating the window or we will trigger some kind
    // of graphics driver bug on Steam Link that causes a jagged overlay to appear in
    // the top right corner randomly.
    SDL_Delay(500);
#endif

    // Request at least 8 bits per color for GL
    SDL_GL_SetAttribute(SDL_GL_RED_SIZE, 8);
    SDL_GL_SetAttribute(SDL_GL_GREEN_SIZE, 8);
    SDL_GL_SetAttribute(SDL_GL_BLUE_SIZE, 8);

    // Disable depth and stencil buffers
    SDL_GL_SetAttribute(SDL_GL_DEPTH_SIZE, 0);
    SDL_GL_SetAttribute(SDL_GL_STENCIL_SIZE, 0);

    // We always want a resizable window with High DPI enabled
    Uint32 defaultWindowFlags = SDL_WINDOW_ALLOW_HIGHDPI | SDL_WINDOW_RESIZABLE;

    // If we're starting in windowed mode and the Moonlight GUI is maximized or
    // minimized, match that with the streaming window.
    if (!m_IsFullScreen && m_QtWindow != nullptr) {
#if QT_VERSION >= QT_VERSION_CHECK(5, 10, 0)
        // Qt 5.10+ can propagate multiple states together
        if (m_QtWindow->windowStates() & Qt::WindowMaximized) {
            defaultWindowFlags |= SDL_WINDOW_MAXIMIZED;
        }
        if (m_QtWindow->windowStates() & Qt::WindowMinimized) {
            defaultWindowFlags |= SDL_WINDOW_MINIMIZED;
        }
#else
        // Qt 5.9 only supports a single state at a time
        if (m_QtWindow->windowState() == Qt::WindowMaximized) {
            defaultWindowFlags |= SDL_WINDOW_MAXIMIZED;
        }
        else if (m_QtWindow->windowState() == Qt::WindowMinimized) {
            defaultWindowFlags |= SDL_WINDOW_MINIMIZED;
        }
#endif
    }

    // We use only the computer name on macOS to match Apple conventions where the
    // app name is featured in the menu bar and the document name is in the title bar.
    // §REVIEW-1215 R057：name 會被輪詢執行緒整份換掉，先讀鎖內複製。
    QString computerName;
    {
        QReadLocker computerLock(&m_Computer->lock);
        computerName = m_Computer->name;
    }
#ifdef Q_OS_DARWIN
    std::string windowName = computerName.toStdString();
#else
    std::string windowName = (computerName + " - Moonlight").toStdString();
#endif

    m_Window = SDL_CreateWindow(windowName.c_str(),
                                x,
                                y,
                                width,
                                height,
                                defaultWindowFlags | StreamUtils::getPlatformWindowFlags());
    if (!m_Window) {
        SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION,
                    "SDL_CreateWindow() failed with platform flags: %s",
                    SDL_GetError());

        m_Window = SDL_CreateWindow(windowName.c_str(),
                                    x,
                                    y,
                                    width,
                                    height,
                                    defaultWindowFlags);
        if (!m_Window) {
            SDL_LogError(SDL_LOG_CATEGORY_APPLICATION,
                         "SDL_CreateWindow() failed: %s",
                         SDL_GetError());

            // §REVIEW-1215 R057：/launch 已經讓 host 啟動 app，這裡失敗也要通知使用者並要求清理時送 /cancel。
            // §REVIEW-1223 R8：接回（/resume）的不送——host 收到 /cancel 會把原本在跑的遊戲關掉。
            emit displayLaunchError(tr("Failed to create the streaming window: %1").arg(QString::fromUtf8(SDL_GetError())));
            delete m_InputHandler;
            m_InputHandler = nullptr;
            destroyXrContext();  // §VR M3a X1
            releaseXrOwner();
            SDL_QuitSubSystem(SDL_INIT_VIDEO);
            QThreadPool::globalInstance()->start(new DeferredSessionCleanupTask(this, m_FreshLaunch.load()));
            return;
        }
    }

    m_InputHandler->setWindow(m_Window);

    QSvgRenderer svgIconRenderer(QString(":/res/moonlight.svg"));
    QImage svgImage(ICON_SIZE, ICON_SIZE, QImage::Format_RGBA8888);
    svgImage.fill(0);

    QPainter svgPainter(&svgImage);
    svgIconRenderer.render(&svgPainter);
    SDL_Surface* iconSurface = SDL_CreateRGBSurfaceWithFormatFrom((void*)svgImage.constBits(),
                                                                  svgImage.width(),
                                                                  svgImage.height(),
                                                                  32,
                                                                  4 * svgImage.width(),
                                                                  SDL_PIXELFORMAT_RGBA32);
#ifndef Q_OS_DARWIN
    // Other platforms seem to preserve our Qt icon when creating a new window.
    if (iconSurface != nullptr) {
        // This must be called before entering full-screen mode on Windows
        // or our icon will not persist when toggling to windowed mode
        SDL_SetWindowIcon(m_Window, iconSurface);
    }
#endif

    // §STALL-MODESET：每次連線重新開始（上一次的節流紀錄、待套用的模式都不留）
    s_PendingModeApply = false;
    s_ModeSetGate.reset();
    s_ModeApplyUnavailableLogged = false;
    s_ModeSnapshotMismatchLogged = false;
    s_LastInputEventMs = SDL_GetTicks();
    s_PendingModeSinceMs = s_LastInputEventMs;

    // Update the window display mode based on our current monitor
    // for if/when we enter full-screen mode.
    updateOptimalWindowDisplayMode();
    // §STALL-MODESET：開場還沒進主迴圈、使用者還沒在操作，這一步可以同步做完（之後都只排隊）
    tickPendingWindowDisplayMode(m_Window, true);
    // 同時先請背景列舉一次顯示模式，串流中接到視窗事件時主執行緒就只讀快取
    requestDisplayModeProbe(m_Window, SDL_GetWindowDisplayIndex(m_Window));

    // Enter full screen if requested
    if (m_IsFullScreen) {
        SDL_SetWindowFullscreen(m_Window, m_FullScreenFlag);
    }

    bool needsFirstEnterCapture = false;
    bool needsPostDecoderCreationCapture = false;

    // HACK: For Wayland, we wait until we get the first SDL_WINDOWEVENT_ENTER
    // event where it seems to work consistently on GNOME. For other platforms,
    // especially where SDL may call SDL_RecreateWindow(), we must only capture
    // after the decoder is created.
    if (strcmp(SDL_GetCurrentVideoDriver(), "wayland") == 0) {
        // Native Wayland: Capture on SDL_WINDOWEVENT_ENTER
        needsFirstEnterCapture = true;
    }
    else {
        // X11/XWayland: Capture after decoder creation
        needsPostDecoderCreationCapture = true;
    }

    // Stop text input. SDL enables it by default
    // when we initialize the video subsystem, but this
    // causes an IME popup when certain keys are held down
    // on macOS.
    SDL_StopTextInput();

    // Disable the screen saver if requested
    if (m_Preferences->keepAwake) {
        SDL_DisableScreenSaver();
    }

    // Hide Qt's fake mouse cursor on EGLFS systems
    if (QGuiApplication::platformName() == "eglfs") {
        QGuiApplication::setOverrideCursor(QCursor(Qt::BlankCursor));
    }

    // Set timer resolution to 1 ms on Windows for greater
    // sleep precision and more accurate callback timing.
    SDL_SetHint(SDL_HINT_TIMER_RESOLUTION, "1");

    int currentDisplayIndex = SDL_GetWindowDisplayIndex(m_Window);
    [[maybe_unused]] uint32_t abandonedBefore = 0;  // §WIN-RESCUE

    // Now that we're about to stream, any SDL_QUIT event is expected
    // unless it comes from the connection termination callback where
    // (m_UnexpectedTermination is set back to true).
    m_UnexpectedTermination = false;
    // §REVIEW-1111：連線在上面建視窗的那段時間就已經在跑，斷線回呼可能比這一行早到——它設的 true 會被這一行清掉，
    // 收尾就改送 /cancel 把 host 上的遊戲關掉，而不是留著給使用者接回去。回呼先設 m_UnexpectedSeen 再設旗標，
    // 這裡清完再看一次：不論兩邊怎麼交錯，回呼來過最後就是 true。
    if (m_UnexpectedSeen.load()) {
        m_UnexpectedTermination = true;
    }

    // Start rich presence to indicate we're in game
    RichPresenceManager presence(*m_Preferences, m_App.name);

    // Toggle the stats overlay if requested by the user
    m_OverlayManager.setOverlayState(Overlay::OverlayDebug, m_Preferences->showPerformanceOverlay);

    // Switch to async logging mode when we enter the SDL loop
    StreamUtils::enterAsyncLoggingMode();

    // 零音訊紀錄：開串 60 秒後 m_AudioSampleCount 仍為 0 只寫一行 log。
    // server 在主機沒出聲時本來就不送音訊封包，所以「沒收到」多半只是
    // 靜音，不再拿它跳警告（§AUD-MON 之前的作法，誤報太多）。
    // 主執行緒 Qt event loop 在串流期間被 starve，QTimer 不會動，所以掛在
    // SDL loop 上（WaitEventTimeout 保證至少每秒迭代一次）。
    const Uint32 audioSilenceCheckTime = SDL_GetTicks() + 60000;
    bool audioSilenceChecked = false;
    // §AUD-MON：server 比對播放裝置的音量計與擷取結果，真的擷取不到才回報
    // （LiGetServerAudioStatus）。這裡只在狀態變化時顯示提示；舊 server 不回報
    // 就永遠不顯示。overlay 到時自動收掉（OverlayStatusUpdate 是共用 slot，
    // 收掉前比對文字仍是自己寫的那份，避免誤關別人的通知）。
    static const char* k_AudioStalledOverlayMsg =
        "⚠ 主機正在播放聲音，但伺服器擷取不到（已自動重試）";
    static const char* k_AudioInitFailedOverlayMsg =
        "⚠ 主機的音訊擷取無法啟動，這次串流沒有聲音";
    static const char* k_AudioRecoveredOverlayMsg =
        "音訊擷取已恢復";
    const char* audioOverlayMsg = nullptr;
    Uint32 audioOverlayHideTime = 0;
    uint32_t audioStatusSeq = 0;
    // §TIPS：轉場頁那一條還沒讀完就接通時，在角落再留幾秒。文字要活到收掉為止（共用計時收掉時比對的是這個指標的內容）
    const QByteArray unreadTip = m_XrContext == nullptr ? transitiontips::takeUnreadDesktopTip().toUtf8() : QByteArray();
    bool unreadTipPending = !unreadTip.isEmpty();
    QByteArray frucNotice;  // §FRUC-SESSION：補幀沒在用的提示。和上面那個一樣要活到浮層收掉

    // Hijack this thread to be the SDL main thread. We have to do this
    // because we want to suspend all Qt processing until the stream is over.
    SDL_Event event;
    // §INPUT-STALL：主迴圈 watchdog（見檔頭註解）
    s_LoopBeat.store(0);
    s_LoopPhase.store(-1);
#ifdef Q_OS_WIN32
    {
        SDL_SysWMinfo wmInfo;
        SDL_VERSION(&wmInfo.version);
        s_StallWatchdogHwnd = (m_Window != nullptr && SDL_GetWindowWMInfo(m_Window, &wmInfo)) ? wmInfo.info.win.window : nullptr;
    }
#endif
#ifdef Q_OS_WIN32
    s_StallMainThreadId = GetCurrentThreadId();
#endif
    // 只在 Windows 開 watchdog 執行緒（理由見檔頭 §INPUT-STALL 註解）；其他平台 stallWatchdog 維持 nullptr，
    // 結尾的收尾本來就會檢查
    SDL_Thread* stallWatchdog = nullptr;
#ifdef Q_OS_WIN32
    s_LastDisplayChange.store(0, std::memory_order_relaxed);
    SDL_AddEventWatch(stallDisplayEventWatch, nullptr);
    s_StallWatchdogRun.store(true);
    stallWatchdog = SDL_CreateThread(inputStallWatchdogProc, "InputStallWD", nullptr);
#endif

    // §VR-LOWBATT：XR（頭盔）時才看電量
    BatteryMonitor battery(m_Preferences->vrFakeBatteryPct, m_Preferences->vrLowBatteryAtPct);
    // §REVIEW-1215 R057：計時器初值用現在的 ticks，不用 0；SDL_TICKS_PASSED 在 ticks 過半圈後會把 0 當成很遠的未來。
    Uint32 batteryPollTime = SDL_GetTicks(), batteryLogTime = 0;
    static Uint32 lastHotspotPollTime = 0;
    // §XR-LOOP-WAIT：只有 XR 主迴圈在沒有平台事件等待的 SDL video driver（offscreen／dummy）上改用自己的條件變數；
    // 其他 driver 照舊 SDL_WaitEventTimeout，桌面視窗的鍵鼠與平台事件路徑完全不變。
    const bool useOwnLoopWait = m_XrContext != nullptr && xrloopwait::useOwnWait(SDL_GetCurrentVideoDriver());
    if (useOwnLoopWait) {
        SDL_AddEventWatch(loopEventWatchWake, nullptr);
        SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                    "[VIPLE-XR] main loop waits on its own condition variable (SDL video driver %s, cap %d ms)",
                    SDL_GetCurrentVideoDriver(), kMainLoopWaitCapMs);
    }
    int batteryIconPct = -1;
    const void* batteryIconCtx = nullptr;  // 上一次送圖示的 XrContext
    // §VR-NETSEL：Steam Frame 的網路狀態自動選擇（解構時交還家用 Wi-Fi）
    std::unique_ptr<VrNetMode> netMode;
    // §VR-DUALGPU：client 選了「啟用」（On）卻走單卡（dual=0）時，本機端可判斷的情況與 10 秒舊版主機後備提示
    Uint32 dualUnavailableFallbackTime = 0;
    bool dualUnavailableFallbackPending = false;
    if (m_VrRequested && m_VrSession.valid && m_VrLaunch.dualGpuMode == 1 && !m_VrSession.dualEye) {
        if (!m_VrLaunch.offeredDual()) {
            m_VrDualUnavailableNoticed = true;
            SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                        "[VIPLE-VR-DUAL] Dual-GPU VR is on, but this session did not offer two HEVC or AV1 streams (decoder or codec setting)");
#ifdef HAVE_OPENXR
            if (m_XrContext != nullptr) {
                m_XrContext->showToast(
                    tr("Dual-GPU VR acceleration is on, but this session uses one GPU: %1")
                        .arg(xrstatus::dualUnavailableReason(VIPLE_VR_DUAL_UNAVAIL_CLIENT_DECODER, xrstatus::DualMode::On).toast),
                    5000);
            }
#endif
        }
        else if (!m_VrDualUnavailableNoticed) {
            dualUnavailableFallbackPending = true;
            dualUnavailableFallbackTime = SDL_GetTicks() + 10000;
        }
    }

    for (;;) {
        s_LoopBeat.fetch_add(1);
        s_LoopPhase.store(-3);
        pollScHidHotplug();
        // §STALL-MODESET：待套用的顯示模式（換模式會阻塞主執行緒，只在鍵鼠安靜時做）
        tickPendingWindowDisplayMode(m_Window, false);
#ifdef HAVE_OPENXR
#if defined(Q_OS_LINUX) && !defined(Q_OS_ANDROID)
        // §VR-NETBENCH：網路測試的子行程不碰網路狀態（由 GUI 的測試流程切換、送心跳）
        if (m_XrContext != nullptr && (m_StreamConfig.vrFlags & VIPLE_VR_SF_ENABLED) && !NetBench::config().active()) {
            if (!netMode) {
                netMode = std::make_unique<VrNetMode>(m_Preferences->vrNetMode, m_Preferences->vrNetRetest, m_StreamConfig.fps);
                netMode->toast = [this](const QString& text) {
                    if (m_XrContext != nullptr) {
                        m_XrContext->showToast(text, 6000);
                    }
                };
                // §VR-NETSEL-HOLD：切網路前請 host 別因那幾秒的掉包降碼（ENet 與每條連線各送一份）
                netMode->netSwitch = [](int phase, int holdMs) {
                    VIPLE_VR_TLV_NET_SWITCH ns{};
                    ns.phase = static_cast<uint8_t>(phase);
                    ns.holdMs = static_cast<uint16_t>(std::clamp(holdMs, 0, 65535));
                    uint8_t tlv[2 + sizeof(ns)];
                    tlv[0] = VIPLE_VR_C2S_NET_SWITCH;
                    tlv[1] = sizeof(ns);
                    memcpy(tlv + 2, &ns, sizeof(ns));
                    LiSendVrMessage(tlv, sizeof(tlv), true);
                };
            }
            netMode->tick(SDL_GetTicks(), m_XrContext->pcvrNewFrames());
            if (m_Preferences->vrNetRetest && netMode->retestConsumed()) {
                m_Preferences->vrNetRetest = false;  // 重測只做一次
                m_Preferences->save();
            }
        }
#endif
        if (NetBench::config().active()) {
            netBenchTick();
        }
        if (m_XrContext != nullptr && SDL_TICKS_PASSED(SDL_GetTicks(), batteryPollTime)) {
            batteryPollTime = SDL_GetTicks() + 10000;
            if (const auto br = battery.read()) {
                const bool entered = battery.update(*br);
                if (batteryLogTime == 0 || SDL_TICKS_PASSED(SDL_GetTicks(), batteryLogTime)) {
                    batteryLogTime = SDL_GetTicks() + 60000;
                    SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION, "[VIPLE-BATT] %d%% %s current=%d mA voltage=%d mV%s",
                                br->capacity, br->charging ? "charging" : "discharging", br->currentMa, br->voltageMv,
                                battery.low() ? " LOW" : "");
                }
                const int want = battery.low() ? br->capacity : -1;
                // §REVIEW-1111：XR session 重建後是新的 XrContext（圖示預設不顯示），百分比沒變也要再送一次
                // §REVIEW-1215 R057：不修——重建後的 XrContext 剛好配置在同一個位址時，圖示要等下一次百分比變化才再送；
                // 機率低、只影響低電量圖示，改成世代編號要動 XrContext 的介面。
                if (want != batteryIconPct || batteryIconCtx != m_XrContext) {
                    batteryIconPct = want;
                    batteryIconCtx = m_XrContext;
                    m_XrContext->setBatteryIcon(want);
                }
                if (entered) {
                    SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION, "[VIPLE-BATT] low battery: %d%% - showing the icon and beeping",
                                br->capacity);
                    m_BeepRequest.store(true);
                }
            }
        }
#endif
        if ((m_StreamConfig.vrFlags & VIPLE_VR_SF_ENABLED) || m_HotspotFlat) {
            const Uint32 hotspotNow = SDL_GetTicks();
            const Uint32 hotspotInterval = m_FrameHotspot.waitingForHost() ? 1000 : 5000;
            // §HOTSPOT-ADAPT 第 3 步：還在等 host 時每秒一輪（host 的否定回報一秒內生效），其餘照舊每 5 秒
            // §REVIEW-1215 R057：0 只當「還沒輪詢過」的 sentinel；拿 0 當上次時間在 ticks 過半圈後會失效。
            if (lastHotspotPollTime == 0 || SDL_TICKS_PASSED(hotspotNow, lastHotspotPollTime + hotspotInterval)) {
                lastHotspotPollTime = hotspotNow ? hotspotNow : 1;
                // §HOTSPOT-REOPEN-ASYNC（第三輪審查 C35／C41／D13）：背景的「再開一次」做完了就在這裡（主迴圈）套用，
                // 接著的 checkAndSendVrHotspotInfo 把熱點資訊送出去。還在做的期間不送熱點資訊（advertiseToHost 為否）、
                // 也不跑 tick 與 host 回報的判斷（HOTSPOT_STATUS 留在 common-c 裡，seq 不變，做完的下一輪照樣讀得到）
                m_FrameHotspot.finishReopen();
                checkAndSendVrHotspotInfo();
                if (!m_FrameHotspot.reopenRunning()) {
                    // §HOTSPOT-VERIFY：有多連線時以「這一場有沒有連線走熱點」為準（熱點上有別台 host 的網卡不算）
                    // §HOTSPOT-ADAPT：沒有多連線的場次多給一個線索——這台 host 自己回報的位址出現在熱點上就是它
                    const bool hotspotHaveLinks = LiGetVrLinkCount() > 0;
                    std::vector<std::string> hotspotHostAddrs;
                    if (!hotspotHaveLinks && m_FrameHotspot.wantsHostAddrs()) {
                        QReadLocker computerLock(&m_Computer->lock);
                        for (const auto& iface : std::as_const(m_Computer->serverAdvertisedInterfaces)) {
                            hotspotHostAddrs.push_back(iface.address.toStdString());
                        }
                        hotspotHostAddrs.push_back(m_Computer->activeAddress.address().toStdString());
                    }
                    const int hotspotLink = hotspotHaveLinks ? LiVrLinkOnDedicated() : -1;
                    m_FrameHotspot.tick(hotspotLink, hotspotHostAddrs);  // §FRAME-HOTSPOT-AUTO
                    // §HOTSPOT-ADAPT 第 3 步：host 的回報（排在 tick 之後：這一輪剛確認的連線優先於 host 的說法）
                    VIPLE_VR_TLV_HOTSPOT_STATUS hsStatus;
                    uint32_t hsSeq = 0;
                    if (LiGetVrHotspotStatus(&hsStatus, &hsSeq) >= 0) {
                        m_FrameHotspot.onHostStatus(hsStatus.state, hsStatus.flags, hsStatus.attempts, hsStatus.restarts,
                                                    hsStatus.elapsedDs, hsStatus.wlanReason, hsSeq);
                    }
                    // 第三輪審查 D12：QUERY 的逾時排在這一輪的回報之後判斷（剛到的 READY 優先）
                    m_FrameHotspot.expireQuery();
                    // §FRAME-HOTSPOT-LAN-IDLE：同樣排在回報之後（剛到的 JOINED 優先於寬限到期的暫停）
                    m_FrameHotspot.pauseIfIdle(hotspotLink, hotspotHostAddrs);
                    if (m_FrameHotspot.takeReopen()) {
                        // 問過 host、它現在有閒著的無線介面：這時才開熱點（背景）；開好了下一輪才送熱點資訊
                        std::string ssid, key;
                        const bool haveCreds = readVrHotspotCreds(&ssid, &key);
                        QString hotspotUuid;
                        {
                            QReadLocker computerLock(&m_Computer->lock);  // §REVIEW-1215 R057
                            hotspotUuid = m_Computer->uuid;
                        }
                        const bool started = haveCreds && m_FrameHotspot.startReopen(ssid, key, hotspotUuid.toStdString());
                        wipeStdString(ssid);
                        wipeStdString(key);
                        if (!started) {
                            checkAndSendVrHotspotInfo();  // 沒有開始（不是 Frame、讀不到設定等）：照舊送熱點資訊
                        }
                    }
                }
                sendVrHotspotStateIfAny(m_FrameHotspot);
                if (m_HotspotFlat) {
                    // §HOTSPOT-FLAT：host 的無線網卡這時才連上熱點：把它的位址交給 MP-QUIC（已經有就不動）
                    for (const std::string& ip : FrameHotspot::peerAddresses()) {
                        LiAddQuicAltPeer(ip.c_str());
                    }
                }
            }
        }
        if (!audioSilenceChecked && SDL_TICKS_PASSED(SDL_GetTicks(), audioSilenceCheckTime)) {
            audioSilenceChecked = true;
            if (m_AudioSampleCount == 0) {
                SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                            "[VIPLE-AUD] No audio traffic in the first 60 seconds "
                            "(host silent, or capture broken — server status %d)",
                            LiGetServerAudioStatus(nullptr));
            }
        }
        if (dualUnavailableFallbackPending) {
            if (m_VrDualUnavailableNoticed || s_VrStatus.host.gpuState != VIPLE_VR_GPU_UNKNOWN) {
                dualUnavailableFallbackPending = false;  // §VR-HUD：STATS 說得出現況的主機不算「沒有說明」，面板看得到原因
            }
            else if (SDL_TICKS_PASSED(SDL_GetTicks(), dualUnavailableFallbackTime)) {
                dualUnavailableFallbackPending = false;
                m_VrDualUnavailableNoticed = true;
                SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                            "[VIPLE-VR-DUAL] Dual-GPU VR is on and host chose dual=0 without NOTICE 7 (host may be too old)");
#ifdef HAVE_OPENXR
                if (m_XrContext != nullptr) {
                    m_XrContext->showToast(
                        tr("Dual-GPU VR acceleration is on, but the host did not give a reason (host may be too old)"),
                        5000);
                }
#endif
            }
        }
        // §STREAM-ID：Qt event loop 在這段被 starve，QTimer 不會動，所以跟音訊檢查一樣掛在 SDL 迴圈。
        // 迴圈卡住時只補一筆，不把錯過的心跳一次補齊。
        if (m_VipleStreamStarted && SDL_TICKS_PASSED(SDL_GetTicks(), m_VipleStreamNextAliveTicks)) {
            const Uint32 nowTicks = SDL_GetTicks();
            const Uint32 sec = (nowTicks - m_VipleStreamStartTicks) / 1000;
            const QByteArray streamIdLog = vipleStreamIdForLog(m_VipleStreamId);
            SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                        "[VIPLE-STREAM-ID] alive id=%s t=%u",
                        streamIdLog.constData(),
                        static_cast<unsigned int>(sec));
            do {
                m_VipleStreamNextAliveTicks += 60000;
            } while (SDL_TICKS_PASSED(nowTicks, m_VipleStreamNextAliveTicks));
        }
        {
            uint32_t seq;
            int audioStatus = LiGetServerAudioStatus(&seq);
            if (seq != audioStatusSeq) {
                audioStatusSeq = seq;
                const char* msg = nullptr;
                Uint32 showMs = 0;
                switch (audioStatus) {
                case LI_AUDIO_STATUS_STALLED:
                    msg = k_AudioStalledOverlayMsg;
                    showMs = 15000;
                    break;
                case LI_AUDIO_STATUS_INIT_FAILED:
                    msg = k_AudioInitFailedOverlayMsg;
                    showMs = 15000;
                    break;
                case LI_AUDIO_STATUS_RECOVERED:
                    msg = k_AudioRecoveredOverlayMsg;
                    showMs = 5000;
                    break;
                default:
                    break;
                }
                SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                            "[VIPLE-AUD-MON] server audio status %d", audioStatus);
                // gate 同 clConnectionStatusUpdate：尊重 connectionWarnings
                // 偏好、不蓋掉 mouse emulation 的常駐提示。
                if (msg != nullptr && m_Preferences->connectionWarnings && m_MouseEmulationRefCount == 0) {
                    m_OverlayManager.updateOverlayText(Overlay::OverlayStatusUpdate, msg);
                    m_OverlayManager.setOverlayState(Overlay::OverlayStatusUpdate, true);
                    audioOverlayMsg = msg;
                    audioOverlayHideTime = SDL_GetTicks() + showMs;
                }
            }
        }
        // §FRUC-SESSION：補幀沒有在用時提示 10 秒。不受「連線警告」開關影響（這是回應使用者自己開的補幀，不是連線狀態）；
        // 只避開 mouse emulation 的常駐提示。
        // §REVIEW-1215 R057：先看能不能顯示再取走原因；反過來的話，正在用同一個浮層、或解碼器（浮層由它畫）還沒起來時
        // 原因會被吃掉，之後永遠不提示
        if (m_MouseEmulationRefCount == 0 && m_VideoDecoder != nullptr) {
            const QByteArray notice = takeInterpolationNotice();
            if (!notice.isEmpty()) {
                frucNotice = notice;
                m_OverlayManager.updateOverlayText(Overlay::OverlayStatusUpdate, frucNotice.constData());
                m_OverlayManager.setOverlayState(Overlay::OverlayStatusUpdate, true);
                audioOverlayMsg = frucNotice.constData();  // 共用計時收掉的邏輯（比對文字才關）
                audioOverlayHideTime = SDL_GetTicks() + 10000;
            }
        }
        // §TIPS：等解碼器（浮層由它畫）起來才顯示；別的通知正在用這一格就讓給它
        if (unreadTipPending && m_VideoDecoder != nullptr) {
            unreadTipPending = false;
            if (m_MouseEmulationRefCount == 0 && audioOverlayHideTime == 0 &&
                !m_OverlayManager.isOverlayEnabled(Overlay::OverlayStatusUpdate)) {
                m_OverlayManager.updateOverlayText(Overlay::OverlayStatusUpdate, unreadTip.constData());
                m_OverlayManager.setOverlayState(Overlay::OverlayStatusUpdate, true);
                audioOverlayMsg = unreadTip.constData();
                audioOverlayHideTime = SDL_GetTicks() + static_cast<Uint32>(transitiontips::LoadingGate::kMinReadMs);
                SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION, "[VIPLE-TIP] transition was short - keeping the tip on the stream");
            }
        }
        if (audioOverlayHideTime != 0 &&
            SDL_TICKS_PASSED(SDL_GetTicks(), audioOverlayHideTime)) {
            audioOverlayHideTime = 0;
            // §REVIEW-1127 qt_stream #3：比對文字與收掉在 slot 鎖裡一起做
            if (audioOverlayMsg != nullptr) {
                m_OverlayManager.hideOverlayIfText(Overlay::OverlayStatusUpdate, audioOverlayMsg);
            }
            audioOverlayMsg = nullptr;
        }
        // §XR-HOTKEYS：XR 桌面的說明面板（輸入工具判斷、自動收起）。沒有事件時主迴圈最多 1 秒醒一次，夠用
        xrHelpTick();
        vrStatusTick();  // §VR-HUD：VR 場次的「串流狀態」面板（同上，最多 1 秒一次就夠）
        // §VR-HOST-ACTION：頭盔 VR 介面為了主機上的 Steam 對話框開的 XR 桌面（--vr-host-action）。
        // waiting＝提示使用者：開頭顯示 6 秒、之後每 30 秒再提醒 4 秒（提示跟著頭，一直掛著會擋到要點的對話框）；
        // ready＝在 stderr 印記號通知 VR 介面、結束這一場，由介面對同一款遊戲重開 VR
        if (VrHostHold::childMode() && m_Preferences->displayTarget == StreamingPreferences::DT_XR_DESKTOP) {
            const int hs = hostHoldChildPoll(m_Computer);
            const int waiting = static_cast<int>(VrHostHold::State::Waiting);
            if (hs >= 0 && hs != s_HostHoldLastState) {
                SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION, "[VIPLE-VR-HOLD] desktop: host hold is %s",
                            VrHostHold::stateName(static_cast<VrHostHold::State>(hs)));
                s_HostHoldLastState = hs;
                if (hs == waiting) {
                    s_HostHoldNextToastMs = SDL_GetTicks();  // 一進入 waiting 馬上顯示
                }
            }
            if (s_HostHoldLastState == waiting && s_HostHoldNextToastMs != 0 &&
                    SDL_TICKS_PASSED(SDL_GetTicks(), s_HostHoldNextToastMs)) {
                const bool first = s_HostHoldToastCount++ == 0;
#ifdef HAVE_OPENXR
                if (m_XrContext != nullptr) {
                    m_XrContext->showToast(tr("When you have answered Steam's dialog, VR comes back automatically. "
                                              "To cancel, end this stream."),
                                           first ? 6000 : 4000);
                }
#else
                Q_UNUSED(first);
#endif
                s_HostHoldNextToastMs = SDL_GetTicks() + 30000;
            }
            if (hs == static_cast<int>(VrHostHold::State::Ready) && !s_HostHoldReadySent) {
                s_HostHoldReadySent = true;
                SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                            "[VIPLE-VR-HOLD] desktop: the game is ready on the host - ending the desktop stream to go back to VR");
                fprintf(stderr, "%s\n", VrHostHold::kChildReadyMarker);
                fflush(stderr);
                SDL_Event quit = {};
                quit.type = SDL_QUIT;
                SDL_PushEvent(&quit);
            }
        }
        // §INPUT-STALL：從這裡起才是「在 SDL 事件泵裡」；迴圈開頭到這一行是 -3（loop-top）
        s_LoopPhase.store(-1);
#if SDL_VERSION_ATLEAST(2, 0, 18) && !defined(STEAM_LINK)
        // SDL 2.0.18 has a proper wait event implementation that uses platform
        // support to block on events rather than polling on Windows, macOS, X11,
        // and Wayland. It will fall back to 1 ms polling if a joystick is
        // connected, so we don't use it for STEAM_LINK to ensure we only poll
        // every 10 ms.
        //
        // NB: This behavior was introduced in SDL 2.0.16, but had a few critical
        // issues that could cause indefinite timeouts, delayed joystick detection,
        // and other problems.
        //
        // §INPUT-STALL-WAKE（12-03）：Windows 串流時等待上限 1000 → 16 ms（kMainLoopWaitCapMs，定義在檔頭）。
        // §LOGFIX-1215 LD-040：理由依 12-15 查到的事實改寫。當初的說法是「匿名 log 的停頓都停在這裡、上限正好約
        // 1 秒＝輸入已經進來、SDL 的等待卻沒被叫醒」。逐筆對照後不是這樣：那 237 筆裡 96% 發生在游標沒被擷取
        // （放開擷取或絕對座標模式）的時候，使用者把滑鼠移到視窗外，系統有輸入（GetLastInputInfo）但沒有任何
        // 事件會送來；主執行緒只是照常閒置等待，1 秒上限是節拍在逾時才前進造成的，是看門狗誤報。改成 16 ms 之後
        // 節拍每 16 ms 前進一次，那類誤報剛好報不出來（現在看門狗的判定已明確寫成「等待相位要超過上限＋50 ms」，
        // 不再靠這個數字）。
        // 16 ms 仍然保留，理由是 SDL 3.4 在 Windows 的等待確實有兩條可能漏叫的路徑（推測，log 裡沒有一筆能證明）：
        //   1. WIN_WaitEventTimeout 用不帶 MWMO_INPUTAVAILABLE 的 MsgWaitForMultipleObjects，而 WIN_PumpEvents 遇到
        //      連續的新訊息會提前跳出；留在訊息佇列裡、已被 PeekMessage 看過的訊息不再喚醒等待。
        //   2. 相對模式的滑鼠事件由 SDL 的 raw input 執行緒推進佇列；主執行緒在「查過佇列是空的」到「設好喚醒
        //      對象」之間被推進來的事件不會發喚醒訊息。
        // 兩者都只影響一連串輸入的最後一筆，有這個上限最多晚 16 ms。代價是串流中閒置時每秒約 60 次喚醒；迴圈開頭的
        // 定期工作都用自己的 SDL_TICKS_PASSED 計時（SC 熱插拔 1 秒、熱點 1／5 秒、心跳 60 秒等），週期不受影響。
        // 有沒有真的漏叫看 [VIPLE-INPUT-WAKE]（下面的量測）。其他平台維持 1 秒（頭盔省電）。
        // §STALL-MODESET（12-12）：2.0.417 的殘餘停頓不是這裡的等待，而是顯示模式套用
        // （ChangeDisplaySettingsExW 與它同步引發的列舉，見本檔 updateOptimalWindowDisplayMode 上方的說明）。
        constexpr int kMainLoopWaitMs = kMainLoopWaitCapMs;
        const Uint32 waitStartMs = SDL_GetTicks();
        int gotEvent;
        if (useOwnLoopWait && SDL_NumJoysticks() == 0) {
            // §XR-LOOP-WAIT：等 SDL 事件（XR 輸入、斷線、暫停／恢復、結束）或等待上限，跟 SDL_WaitEventTimeout 一樣，
            // 只是不必每 1 ms 醒一次。接著 SDL 手把時不走這裡：手把要靠 SDL 自己輪詢才讀得到，睡著就沒有輸入。
            gotEvent = waitEventOwn(static_cast<uint32_t>(kMainLoopWaitMs), &event);
        }
        else {
            gotEvent = SDL_WaitEventTimeout(&event, kMainLoopWaitMs);
        }
        {
            // §INPUT-STALL-WAKE：記下這次醒來的狀態，給 watchdog 的 recovered 行用（便宜：一次 peek、幾個 atomic）
            const Uint32 wakeMs = SDL_GetTicks();
            SDL_Event queued[32];
            const int nQueued = SDL_PeepEvents(queued, 32, SDL_PEEKEVENT, SDL_KEYDOWN, SDL_MOUSEWHEEL);
            const bool gotInput = gotEvent && event.type >= SDL_KEYDOWN && event.type <= SDL_MOUSEWHEEL;
            Uint32 oldest = gotInput ? event.common.timestamp : wakeMs;
            for (int i = 0; i < nQueued; i++) {
                if (SDL_TICKS_PASSED(oldest, queued[i].common.timestamp)) {
                    oldest = queued[i].common.timestamp;
                }
            }
            s_WakeKind.store(gotEvent ? 1 : 2);
            s_WakeWaitMs.store(wakeMs - waitStartMs);
            s_WakeQueuedInput.store((nQueued > 0 ? nQueued : 0) + (gotInput ? 1 : 0));
            s_WakeOldestQueuedMs.store(SDL_TICKS_PASSED(wakeMs, oldest) ? wakeMs - oldest : 0);
            s_WakeRelMouse.store(SDL_GetRelativeMouseMode() ? 1 : 0);
#ifdef Q_OS_WIN32
            // §LOGFIX-1215 LD-040 late wake 的量測點：只在「等待逾時回來」的這一刻做，有事件回來時什麼都不做。
            //   - SDL 佇列：直接用上面已經做的那次 peek 的結果（nQueued），不多花任何呼叫。逾時回來時 SDL 不會再泵
            //     訊息，佇列裡的鍵鼠事件一定是等待期間由別的執行緒推進來、卻沒叫醒等待的。
            //   - Win32 訊息佇列：一次 GetQueueStatus(QS_INPUT)，高位字是「現在佇列裡有的種類」。它會把訊息標成
            //     「已看過」，但逾時後下一步就是回迴圈開頭、進 SDL_WaitEventTimeout 先泵訊息才等待，不會因此漏掉。
            // 逾時代表主迴圈這一圈本來就閒著（Windows 每 16 ms 一次），多一次不進核心排程的查詢不影響輸入路徑。
            // 只有計數（atomic），由 watchdog 執行緒每 60 秒有變化才印一行 [VIPLE-INPUT-WAKE]。
            // 等待返回到這裡之間有幾微秒空窗：SDL 佇列那一類要已經排了 2 ms 以上才算（lateWakeKinds）；Win32 佇列
            // 那一類量不到年齡，個位數的 winQueue 可能只是這個空窗，要對照 samples 看比例。
            // （sdl2-compat 的 SDL_WaitEventTimeout／SDL_PeepEvents 只是轉呼叫 SDL3 再換算事件格式，沒有自己的佇列。）
            if (!gotEvent) {
                s_LateWakeSamples.fetch_add(1);
                const bool winQueueHasInput = (HIWORD(GetQueueStatus(QS_INPUT)) & QS_INPUT) != 0;
                const uint32_t queuedMs = SDL_TICKS_PASSED(wakeMs, oldest) ? wakeMs - oldest : 0;
                const unsigned late = InputStallPolicy::lateWakeKinds(true, nQueued, queuedMs, winQueueHasInput);
                if (late & InputStallPolicy::kLateSdlQueue) {
                    s_LateWakeSdl.fetch_add(1);
                    if (queuedMs > s_LateWakeMaxQueuedMs.load()) {
                        s_LateWakeMaxQueuedMs.store(queuedMs);
                    }
                }
                if (late & InputStallPolicy::kLateWinQueue) {
                    s_LateWakeWin.fetch_add(1);
                }
            }
#endif
        }
        if (!gotEvent) {
            presence.runCallbacks();
            continue;
        }
#else
        // We explicitly use SDL_PollEvent() and SDL_Delay() because
        // SDL_WaitEvent() has an internal SDL_Delay(10) inside which
        // blocks this thread too long for high polling rate mice and high
        // refresh rate displays.
        if (!SDL_PollEvent(&event)) {
#ifndef STEAM_LINK
            SDL_Delay(1);
#else
            // Waking every 1 ms to process input is too much for the low performance
            // ARM core in the Steam Link, so we will wait 10 ms instead.
            SDL_Delay(10);
#endif
            presence.runCallbacks();
            continue;
        }
#endif
        s_LoopBeat.fetch_add(1);
        s_LoopPhase.store(event.type == SDL_USEREVENT ? (0x10000 | (event.user.code & 0xFFFF)) : (int32_t)event.type);
        // §STALL-MODESET：記下鍵鼠活動時刻，換顯示模式要等它安靜下來
        if (event.type >= SDL_KEYDOWN && event.type <= SDL_MOUSEWHEEL) {
            s_LastInputEventMs = SDL_GetTicks();
        }
        xrHelpNoteEvent(event);  // §XR-HOTKEYS：目前在用哪一種輸入工具
        switch (event.type) {
        case SDL_QUIT:
            SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                        "Quit event received");
            // SDL_QUIT 絕大多數來自使用者（quit combo／關窗）；連線終止
            // callback 自己推的 SDL_QUIT 也會到這裡，但那時對話框早已
            // 送出、callback 不會再觸發，設旗標無副作用。
            m_UserInitiatedQuit.store(true);
            goto DispatchDeferredCleanup;

        case SDL_USEREVENT:
            switch (event.user.code) {
            case SDL_CODE_FRAME_READY:
                if (m_VideoDecoder != nullptr) {
                    m_VideoDecoder->renderFrameOnMainThread();
                }
                break;
            case SDL_CODE_FLUSH_WINDOW_EVENT_BARRIER:
                m_FlushingWindowEventsRef--;
                break;
            case SDL_CODE_GAMECONTROLLER_RUMBLE:
                m_InputHandler->rumble((uint16_t)(uintptr_t)event.user.data1,
                                       (uint16_t)((uintptr_t)event.user.data2 >> 16),
                                       (uint16_t)((uintptr_t)event.user.data2 & 0xFFFF));
                break;
            case SDL_CODE_GAMECONTROLLER_RUMBLE_TRIGGERS:
                m_InputHandler->rumbleTriggers((uint16_t)(uintptr_t)event.user.data1,
                                               (uint16_t)((uintptr_t)event.user.data2 >> 16),
                                               (uint16_t)((uintptr_t)event.user.data2 & 0xFFFF));
                break;
            case SDL_CODE_GAMECONTROLLER_SET_MOTION_EVENT_STATE:
                m_InputHandler->setMotionEventState((uint16_t)(uintptr_t)event.user.data1,
                                                    (uint8_t)((uintptr_t)event.user.data2 >> 16),
                                                    (uint16_t)((uintptr_t)event.user.data2 & 0xFFFF));
                break;
            case SDL_CODE_GAMECONTROLLER_SET_CONTROLLER_LED:
                m_InputHandler->setControllerLED((uint16_t)(uintptr_t)event.user.data1,
                                                 (uint8_t)((uintptr_t)event.user.data2 >> 16),
                                                 (uint8_t)((uintptr_t)event.user.data2 >> 8),
                                                 (uint8_t)((uintptr_t)event.user.data2));
                break;
            case SDL_CODE_GAMECONTROLLER_SET_ADAPTIVE_TRIGGERS:
                m_InputHandler->setAdaptiveTriggers((uint16_t)(uintptr_t)event.user.data1,
                                                    (DualSenseOutputReport *)event.user.data2);
                break;
            case SDL_CODE_XR_RECENTER:
                xrRecenter();
                break;
            case xrhotkeys::kSdlCodeHotkey:
                // §XR-HOTKEYS：各輸入端偵測到的組合鍵（data1＝Action、data2＝Kind）
                xrHotkeyAction(static_cast<int>(reinterpret_cast<intptr_t>(event.user.data1)),
                               static_cast<int>(reinterpret_cast<intptr_t>(event.user.data2)));
                break;
            case xrhotkeys::kSdlCodePrefix:
                xrHotkeyPrefix(event.user.data1 != nullptr, static_cast<int>(reinterpret_cast<intptr_t>(event.user.data2)));
                break;
            case SDL_CODE_XR_POINTER: {
                const uint32_t packed = (uint32_t)(uintptr_t)event.user.data1;
                m_InputHandler->handleXrPointer((uint16_t)(packed >> 16), (uint16_t)(packed & 0xFFFF));
                break;
            }
            case SDL_CODE_XR_BUTTON:
                m_InputHandler->handleXrButton((int)(uintptr_t)event.user.data1, (uintptr_t)event.user.data2 != 0);
                break;
            case SDL_CODE_XR_KEY: {
                const uint32_t packed = (uint32_t)(uintptr_t)event.user.data1;
                m_InputHandler->handleXrKey((int)(packed & 0xFFFFu), (uintptr_t)event.user.data2 != 0,
                                            (uint8_t)((packed >> 16) & 0xFFu),
                                            (uint8_t)((packed >> 24) & 0xFFu));
                break;
            }
            case SDL_CODE_XR_SCROLL:
                m_InputHandler->handleXrScroll((int)(intptr_t)event.user.data1);
                break;
            case SDL_CODE_XR_ENDED:
                handleXrEnded((int)(intptr_t)event.user.data1);
                break;
            case SDL_CODE_XR_STATUS:
                vrStatusToggle("controller");  // §VR-HUD
                break;
            case SDL_CODE_XR_WHEEL: {
                // §VR-WHEEL：快捷鍵切換 → 記進設定（下一場沿用）並在頭盔裡提示
                const bool on = event.user.data1 != nullptr;
                m_Preferences->vrWheel = on;
                m_Preferences->save();
#ifdef HAVE_OPENXR
                if (m_XrContext != nullptr) {
                    // 提示框一次放得下約兩行：手把模式沒開時改提醒「要在 Xbox 手把模式才有作用」
                    const QString text = !on ? tr("Steering wheel: off (left stick steers)")
                                             : (m_VrPadModeOn ? tr("Steering wheel: on - turn both controllers like a wheel")
                                                              : tr("Steering wheel: on (works in Xbox controller mode)"));
                    m_XrContext->showToast(text, 3000);
                }
#endif
                break;
            }
#ifdef HAVE_OPENXR
            case SDL_CODE_XR_PAD: {
                // §XR-PADMODE：兩支控制器合成的 Xbox 手把狀態
                XrPadState* s = static_cast<XrPadState*>(event.user.data1);
                if (s != nullptr) {
                    m_InputHandler->handleXrGamepad(s->buttons, s->lt, s->rt, s->lx, s->ly, s->rx, s->ry);
                    SDL_free(s);
                }
                break;
            }
            case SDL_CODE_XR_PADMODE: {
                const bool on = event.user.data1 != nullptr;
                m_VrPadModeOn = on;
                if (m_XrContext != nullptr) {
                    m_XrContext->showToast(on ? tr("Xbox controller mode: on (hold both menu buttons to switch back)")
                                              : tr("Xbox controller mode: off (laser pointer)"),
                                           3000);
                }
                break;
            }
#endif
            case SDL_CODE_XR_REBUILD:
                handleXrRebuild((uint32_t)(uintptr_t)event.user.data1);
                break;
            case SDL_CODE_CONNECTION_STATUS:
                // §REVIEW-1127 qt_stream #3：收影像的執行緒推來的連線狀態，在這裡畫 overlay
                handleConnectionStatusOverlay((int)(intptr_t)event.user.data1);
                break;
            case SDL_CODE_XFER_PICKER:
                handleXferPickerUi(event.user.data1 != nullptr);  // §XFER-PICK
                break;
            case SDL_CODE_VR_MESSAGE:
                s_VrMsgQueued.fetch_sub(1, std::memory_order_relaxed);
                handleVrMessage((const uint8_t*)event.user.data2, (int)(uintptr_t)event.user.data1);
                SDL_free(event.user.data2);
                break;
            case SDL_CODE_CLIENT_CURSOR: {
                // §CLIENT-CURSOR：payload 是 clClientCursor 的副本，主執行緒用完就釋放
                s_ClientCursorQueued.fetch_sub(1, std::memory_order_relaxed);
                ClientCursorEventPayload* payload = static_cast<ClientCursorEventPayload*>(event.user.data2);
                if (payload != nullptr) {
                    handleClientCursorEvent(payload->isState, payload->state, payload->chunk);
                    SDL_free(payload);
                }
                break;
            }
            default:
                SDL_assert(false);
            }
            break;

        case SDL_WINDOWEVENT:
            // Early handling of some events
            switch (event.window.event) {
            case SDL_WINDOWEVENT_FOCUS_LOST:
                if (m_Preferences->muteOnFocusLoss) {
                    m_AudioMuted = true;
                }
                m_InputHandler->notifyFocusLost();
                break;
            case SDL_WINDOWEVENT_FOCUS_GAINED:
                if (m_Preferences->muteOnFocusLoss) {
                    m_AudioMuted = false;
                }
                m_InputHandler->notifyFocusGained();
                break;
            case SDL_WINDOWEVENT_LEAVE:
                m_InputHandler->notifyMouseLeave();
                break;
            }

            presence.runCallbacks();

            // §STALL-MODESET：顯示器或視窗尺寸變了 → 請背景更新顯示模式快取（合併成一次，
            // 主執行緒不列舉）。真正要換模式時由主迴圈在鍵鼠安靜時做。
            if (event.window.event == SDL_WINDOWEVENT_DISPLAY_CHANGED ||
                event.window.event == SDL_WINDOWEVENT_SIZE_CHANGED) {
                requestDisplayModeProbe(m_Window, SDL_GetWindowDisplayIndex(m_Window));
            }

            // Capture the mouse on SDL_WINDOWEVENT_ENTER if needed
            if (needsFirstEnterCapture && event.window.event == SDL_WINDOWEVENT_ENTER) {
                m_InputHandler->setCaptureActive(true);
                needsFirstEnterCapture = false;
            }

            // We want to recreate the decoder for resizes (full-screen toggles) and the initial shown event.
            // We use SDL_WINDOWEVENT_SIZE_CHANGED rather than SDL_WINDOWEVENT_RESIZED because the latter doesn't
            // seem to fire when switching from windowed to full-screen on X11.
#ifdef Q_OS_WIN32
            if (event.window.event == SDL_WINDOWEVENT_SIZE_CHANGED) {
                RenderWindow::fit(m_Window);  // §WIN-RESCUE：蓋過一層出口時跟著改大小
            }
#endif
            if (event.window.event != SDL_WINDOWEVENT_SIZE_CHANGED &&
                (event.window.event != SDL_WINDOWEVENT_SHOWN || m_VideoDecoder != nullptr)) {
                // Check that the window display hasn't changed. If it has, we want
                // to recreate the decoder to allow it to adapt to the new display.
                // This will allow Pacer to pull the new display refresh rate.
#if SDL_VERSION_ATLEAST(2, 0, 18)
                // On SDL 2.0.18+, there's an event for this specific situation
                if (event.window.event != SDL_WINDOWEVENT_DISPLAY_CHANGED) {
                    break;
                }
#else
                // Prior to SDL 2.0.18, we must check the display index for each window event
                if (SDL_GetWindowDisplayIndex(m_Window) == currentDisplayIndex) {
                    break;
                }
#endif
            }
#ifdef Q_OS_WIN32
            // We can get a resize event after being minimized. Recreating the renderer at that time can cause
            // us to start drawing on the screen even while our window is minimized. Minimizing on Windows also
            // moves the window to -32000, -32000 which can cause a false window display index change. Avoid
            // that whole mess by never recreating the decoder if we're minimized.
            else if (SDL_GetWindowFlags(m_Window) & SDL_WINDOW_MINIMIZED) {
                break;
            }
#endif

            if (m_FlushingWindowEventsRef > 0) {
                // Ignore window events for renderer reset if flushing
                SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                            "Dropping window event during flush: %d (%d %d)",
                            event.window.event,
                            event.window.data1,
                            event.window.data2);
                break;
            }

            // Allow the renderer to handle the state change without being recreated
            if (m_VideoDecoder) {
                bool forceRecreation = false;

                WINDOW_STATE_CHANGE_INFO windowChangeInfo = {};
                windowChangeInfo.window = m_Window;

                if (event.window.event == SDL_WINDOWEVENT_SIZE_CHANGED) {
                    windowChangeInfo.stateChangeFlags |= WINDOW_STATE_CHANGE_SIZE;

                    windowChangeInfo.width = event.window.data1;
                    windowChangeInfo.height = event.window.data2;
                }

                int newDisplayIndex = SDL_GetWindowDisplayIndex(m_Window);
                if (newDisplayIndex != currentDisplayIndex) {
                    windowChangeInfo.stateChangeFlags |= WINDOW_STATE_CHANGE_DISPLAY;

                    windowChangeInfo.displayIndex = newDisplayIndex;

                    // If the refresh rates have changed, we will need to go through the full
                    // decoder recreation path to ensure Pacer is switched to the new display
                    // and that we apply any V-Sync disablement rules that may be needed for
                    // this display.
                    SDL_DisplayMode oldMode, newMode;
                    if (SDL_GetCurrentDisplayMode(currentDisplayIndex, &oldMode) < 0 ||
                            SDL_GetCurrentDisplayMode(newDisplayIndex, &newMode) < 0 ||
                            oldMode.refresh_rate != newMode.refresh_rate) {
                        SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                                    "Forcing renderer recreation due to refresh rate change between displays");
                        forceRecreation = true;
                    }
                }

                if (!forceRecreation && m_VideoDecoder->notifyWindowChanged(&windowChangeInfo)) {
                    // Update the window display mode based on our current monitor
                    // NB: Avoid a useless modeset by only doing this if it changed.
                    if (newDisplayIndex != currentDisplayIndex) {
                        currentDisplayIndex = newDisplayIndex;
                        // §STALL-MODESET：先請背景重探這台監視器的模式（主執行緒不列舉），
                        // 要換的模式由 updateOptimalWindowDisplayMode() 排隊、主迴圈安靜時才套用
                        requestDisplayModeProbe(m_Window, newDisplayIndex);
                        updateOptimalWindowDisplayMode();
                    }

                    break;
                }
            }

            SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                        "Recreating renderer for window event: %d (%d %d)",
                        event.window.event,
                        event.window.data1,
                        event.window.data2);

            // Fall through
        case SDL_RENDER_DEVICE_RESET:
            // §DEC-PROBE-STORE：不是視窗事件＝解碼器或 renderer 自己要求重建，存下來的「解得了」不再可信
            if (event.type != SDL_WINDOWEVENT) {
                dropStoredProbes("the decoder asked to be recreated");
            }

            // §DEC-NOMEM：硬體解碼器連續兩次開不起來就不再重建，沿用啟動錯誤的顯示路徑結束這一場。
            if (m_VideoDecoder != nullptr && hardwareDecoderNomemGiveUp(m_VideoDecoder)) {
                SDL_LogError(SDL_LOG_CATEGORY_APPLICATION,
                             "[VIPLE-DEC-NOMEM] giving up after %d failed decoder starts - ending the session",
                             m_HwDecNomemFailedStarts.load(std::memory_order_acquire));
                emit displayLaunchError(tr("The hardware video decoder could not allocate memory. Restart this device and try again."));
                goto DispatchDeferredCleanup;
            }

            if (event.type != SDL_WINDOWEVENT) {
                SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION,
                            "Recreating renderer by internal request: %d",
                            event.type);
            }

            // [VIPLE-STARTUP]：開始建（或重建）解碼器的時刻；開場的第一次就是視窗 SHOWN 之後這一次
            SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION, "[VIPLE-STARTUP] t=%lld decoder (re)create begin", startupNowMs());

            SDL_LockMutex(m_DecoderLock);

#if defined(Q_OS_WIN32) && defined(HAVE_FFMPEG)
            // §WIN-RESCUE：有執行緒卡死而留下來時，它的 renderer 還占著視窗。重建若也卡在驅動裡，寧可結束程式
            abandonedBefore = FFmpegVideoDecoder::abandonedDecoderCount();
            if (event.type != SDL_WINDOWEVENT && m_VideoDecoder != nullptr) {
                RenderWindow::armExitGuard(30);
            }
#endif

            // Destroy the old decoder
            delete m_VideoDecoder;

#if defined(Q_OS_WIN32) && defined(HAVE_FFMPEG)
            if (FFmpegVideoDecoder::abandonedDecoderCount() != abandonedBefore) {
                RenderWindow::cover(m_Window);
            }
#endif

            // Insert a barrier to discard any additional window events
            // that could cause the renderer to be and recreated again.
            // We don't use SDL_FlushEvent() here because it could cause
            // important events to be lost.
            flushWindowEvents();

            // Update the window display mode based on our current monitor
            // NB: Avoid a useless modeset by only doing this if it changed.
            if (currentDisplayIndex != SDL_GetWindowDisplayIndex(m_Window)) {
                currentDisplayIndex = SDL_GetWindowDisplayIndex(m_Window);
                // §STALL-MODESET：同上面的視窗事件路徑（背景重探 + 排隊套用）
                requestDisplayModeProbe(m_Window, currentDisplayIndex);
                updateOptimalWindowDisplayMode();
            }

            // Now that the old decoder is dead, flush any events it may
            // have queued to reset itself (if this reset was the result
            // of device loss or an internal error).
            SDL_PumpEvents();
            SDL_FlushEvent(SDL_RENDER_DEVICE_RESET);

            {
                // If the stream exceeds the display refresh rate (plus some slack),
                // forcefully disable V-sync to allow the stream to render faster
                // than the display.
                int displayHz = StreamUtils::getDisplayRefreshRate(m_Window);
                bool enableVsync = m_Preferences->enableVsync;
                // §P1-PACE 2026-08-27 — 幀節拍與 V-Sync 是正交的兩件事：
                // 節拍決定「幀何時送出」（Pacer 用 D3DKMTWaitForVerticalBlank
                // 等真實 vblank，見 dxvsyncsource.cpp，跟 swapchain present
                // 模式無關），V-Sync 決定「Present 要不要擋住等交換」。
                // 上游把兩者綁死（enableVsync && framePacing），結果使用者
                // 為了低延遲關掉 V-Sync，就連帶關掉唯一能吸收到達抖動的
                // 機制 —— log 實證：「Frame pacing disabled: target 60 Hz
                // with 60 FPS stream」，明明是 1:1 最適合節拍的情境。
                // 代價是 LAN 1080p60 有 25-75% 的 5 秒視窗 p99 幀間隔
                // > 33ms（60Hz 掉兩幀）；把樣本限縮到「server 全速交付」
                // 的 1238 個視窗仍有 42.8% 會頓，所以不是 server 少送。
                // 解耦後：節拍照 vblank 發幀（順），Present 仍走 tearing
                // 立即模式（不多等一次交換），兩邊的好處都拿到。
                bool enableFramePacing = m_Preferences->framePacing;
                // §FRUC-SESSION：補幀停下來之後主機送的不再是開場談的幀率。中途重建時照目前的建，
                // 節拍、統計與補幀的間隔才不會用錯。VR 的幀率由另一套決定，不看這個
                const int hostFps = (LiGetVrFlags() & VIPLE_VR_SF_ENABLED) ? 0 : FlatMv::hostFps();
                const int streamFps = hostFps > 0 ? hostFps : m_StreamConfig.fps;
                const int videoFps = hostFps > 0 ? hostFps : m_ActiveVideoFrameRate;
                if (displayHz + 5 < streamFps) {
                    SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION,
                                "Disabling V-sync because refresh rate limit exceeded");
                    enableVsync = false;
                    // 串流本來就快過螢幕時，節拍只會把它壓回螢幕速率，
                    // 與「讓它跑得比螢幕快」的初衷相反 —— 維持原行為關掉。
                    enableFramePacing = false;
                }

                // §P1-PACE 診斷：Pacer 自己只會印「Frame pacing (disabled):
                // target N Hz」，看不出「為什麼」關掉（是使用者沒開？還是
                // 被 V-Sync 閘擋掉？還是撞到刷新率上限？）。事後從 log 判斷
                // 節拍狀態時這三個輸入缺一不可，補一行把決策攤開。
                SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                            "[VIPLE-PACE] pref=%d vsync=%d displayHz=%d streamFps=%d -> %s",
                            m_Preferences->framePacing ? 1 : 0,
                            enableVsync ? 1 : 0,
                            displayHz, streamFps,
                            enableFramePacing ? "ENABLED" : "disabled");

                // Choose a new decoder (hopefully the same one, but possibly
                // not if a GPU was removed or something).
                if (!chooseDecoder(m_Preferences->videoDecoderSelection,
                                   m_Window, m_ActiveVideoFormat, m_ActiveVideoWidth,
                                   m_ActiveVideoHeight, videoFps,
                                   enableVsync,
                                   enableFramePacing,
                                   false,
                                   s_ActiveSession->m_VideoDecoder,
                                   s_ActiveSession->m_XrContext,
                                   m_StreamConfig.viewPhase != 0)) {
#if defined(Q_OS_WIN32) && defined(HAVE_FFMPEG)
                    RenderWindow::disarmExitGuard();
#endif
                    SDL_UnlockMutex(m_DecoderLock);
                    SDL_LogError(SDL_LOG_CATEGORY_APPLICATION,
                                 "Failed to recreate decoder after reset");
                    dropStoredProbes("the decoder could not be created");  // §DEC-PROBE-STORE
#ifdef HAVE_FFMPEG
                    // 重建也失敗，而且這個行程的硬體解碼器出現過 ENOMEM
                    // （XR 不再退回軟體解碼時多半是這裡）。沿用既有那句，譯文不用重翻。
                    if (FFmpegVideoDecoder::hardwareDecoderNomemSeen()) {
                        SDL_LogError(SDL_LOG_CATEGORY_APPLICATION,
                                     "[VIPLE-DEC-NOMEM] decoder could not be created - ending the session");
                        emit displayLaunchError(tr("The hardware video decoder could not allocate memory. Restart this device and try again."));
                    }
                    else
#endif
                    {
                        emit displayLaunchError(tr("Unable to initialize video decoder. Please check your streaming settings and try again."));
                    }
                    goto DispatchDeferredCleanup;
                }

                // As of SDL 2.0.12, SDL_RecreateWindow() doesn't carry over mouse capture
                // or mouse hiding state to the new window. By capturing after the decoder
                // is set up, this ensures the window re-creation is already done.
                if (needsPostDecoderCreationCapture) {
                    m_InputHandler->setCaptureActive(true);
                    needsPostDecoderCreationCapture = false;
                }
            }

#if defined(Q_OS_WIN32) && defined(HAVE_FFMPEG)
            RenderWindow::disarmExitGuard();
#endif

            // Request an IDR frame to complete the reset
            LiRequestIdrFrame();

            // Set HDR mode. We may miss the callback if we're in the middle
            // of recreating our decoder at the time the HDR transition happens.
            m_VideoDecoder->setHdrMode(LiGetCurrentHostDisplayHdrMode());

            // After a window resize, we need to reset the pointer lock region
            m_InputHandler->updatePointerRegionLock();

            SDL_UnlockMutex(m_DecoderLock);
            // [VIPLE-STARTUP]：解碼器建好、要了 IDR（真正送出是 common-c 的「IDR frame request sent」，那一行沒有毫秒）。
            // 放掉 m_DecoderLock 之後才印
            {
                const long long readyMs = startupNowMs();
                SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION, "[VIPLE-STARTUP] t=%lld IDR requested (decoder ready)", readyMs);
                StartupSummary::current().mark(StartupSummary::DecoderReady, readyMs);  // §STARTUP-SUM：只記第一次
            }
            break;

        case SDL_KEYUP:
        case SDL_KEYDOWN:
            presence.runCallbacks();
            m_InputHandler->handleKeyEvent(&event.key);
#ifdef Q_OS_WIN32
            // Workaround: Windows IME can swallow Right Shift key events before they
            // reach SDL, because IME uses Right Shift as an input method toggle.
            // We use GetAsyncKeyState() to detect Right Shift state changes that SDL missed.
            {
                static bool s_RShiftWasDown = false;
                // §RSHIFT-DUP-FIX（2026-09-21）：SDL 正常送到的 RShift 事件也會走到這裡，
                // 上面 handleKeyEvent 已送一次，接著 GetAsyncKeyState 又看到按下 → 再合成
                // 一次 → host 收到 DOWN,DOWN,UP,UP（10:19 場 log 每次 RShift 都成雙）。
                // host 端中文輸入法把 RShift 當中英切換，按兩次等於沒切。本事件就是
                // RShift 時只同步狀態、不合成。
                if (event.key.keysym.scancode == SDL_SCANCODE_RSHIFT) {
                    s_RShiftWasDown = (event.type == SDL_KEYDOWN);
                    break;
                }
                bool rShiftIsDown = (GetAsyncKeyState(VK_RSHIFT) & 0x8000) != 0;
                if (rShiftIsDown && !s_RShiftWasDown) {
                    // Right Shift pressed but SDL didn't report it — synthesize the event
                    SDL_KeyboardEvent synth = {};
                    synth.type = SDL_KEYDOWN;
                    synth.state = SDL_PRESSED;
                    synth.keysym.scancode = SDL_SCANCODE_RSHIFT;
                    synth.keysym.sym = SDLK_RSHIFT;
                    synth.keysym.mod = SDL_GetModState();
                    m_InputHandler->handleKeyEvent(&synth);
                } else if (!rShiftIsDown && s_RShiftWasDown) {
                    // Right Shift released but SDL didn't report it — synthesize the event
                    SDL_KeyboardEvent synth = {};
                    synth.type = SDL_KEYUP;
                    synth.state = SDL_RELEASED;
                    synth.keysym.scancode = SDL_SCANCODE_RSHIFT;
                    synth.keysym.sym = SDLK_RSHIFT;
                    synth.keysym.mod = SDL_GetModState();
                    m_InputHandler->handleKeyEvent(&synth);
                }
                s_RShiftWasDown = rShiftIsDown;
            }
#endif
            break;
        case SDL_MOUSEBUTTONDOWN:
        case SDL_MOUSEBUTTONUP:
            presence.runCallbacks();
            if (xrOwnsMouse()) {
                break;  // §VR M3a X4：XR FOCUSED 期間滑鼠由射線負責，平面／gamescope 的滑鼠事件忽略
            }
            m_InputHandler->handleMouseButtonEvent(&event.button);
            break;
        case SDL_MOUSEMOTION:
            if (xrOwnsMouse()) {
                break;
            }
            m_InputHandler->handleMouseMotionEvent(&event.motion);
            break;
        case SDL_MOUSEWHEEL:
            if (xrOwnsMouse()) {
                break;
            }
            m_InputHandler->handleMouseWheelEvent(&event.wheel);
            break;
        case SDL_CONTROLLERAXISMOTION:
            m_InputHandler->handleControllerAxisEvent(&event.caxis);
            break;
        case SDL_CONTROLLERBUTTONDOWN:
        case SDL_CONTROLLERBUTTONUP:
            presence.runCallbacks();
            m_InputHandler->handleControllerButtonEvent(&event.cbutton);
            break;
#if SDL_VERSION_ATLEAST(2, 0, 14)
        case SDL_CONTROLLERSENSORUPDATE:
            m_InputHandler->handleControllerSensorEvent(&event.csensor);
            break;
        case SDL_CONTROLLERTOUCHPADDOWN:
        case SDL_CONTROLLERTOUCHPADUP:
        case SDL_CONTROLLERTOUCHPADMOTION:
            m_InputHandler->handleControllerTouchpadEvent(&event.ctouchpad);
            break;
#endif
#if SDL_VERSION_ATLEAST(2, 24, 0)
        case SDL_JOYBATTERYUPDATED:
            m_InputHandler->handleJoystickBatteryEvent(&event.jbattery);
            break;
#endif
        case SDL_CONTROLLERDEVICEADDED:
        case SDL_CONTROLLERDEVICEREMOVED:
            m_InputHandler->handleControllerDeviceEvent(&event.cdevice);
            break;
        case SDL_JOYDEVICEADDED:
            m_InputHandler->handleJoystickArrivalEvent(&event.jdevice);
            break;
        case SDL_FINGERDOWN:
        case SDL_FINGERMOTION:
        case SDL_FINGERUP:
            m_InputHandler->handleTouchFingerEvent(&event.tfinger);
            break;
        case SDL_DISPLAYEVENT:
            switch (event.display.event) {
            case SDL_DISPLAYEVENT_CONNECTED:
            case SDL_DISPLAYEVENT_DISCONNECTED:
                m_InputHandler->updatePointerRegionLock();
                break;
            }
            break;
        }
    }

DispatchDeferredCleanup:
    // §REVIEW-1223 U1（上游 moonlight-qt 460da951）：不修——上游在這裡就先 LiInterruptConnection()，免得收尾途中又冒出終止回呼。
    // 使用者主動退出後才到的終止錯誤這裡已經有 m_UserInitiatedQuit 處理（見 clConnectionTerminated），回呼執行緒由
    // LiStopConnection() 等完才返回；提早中斷會讓控制串流的收送迴圈先停，下面放開按鍵與 Steam Controller 收尾的封包就送不完
    // §VR：主迴圈已結束，佇列裡還沒處理的 VR_S2C 副本（clVrMessage 以 SDL_malloc 複製）
    // 不會再被 handleVrMessage 釋放。連線執行緒還沒停，最多排 16 批就停，避免對方一直灌就走不到 LiStopConnection。
    // LiStopConnection 之後還會再排一次（那次不設上限）。
    freeQueuedUserPayloads(true);

    // §INPUT-STALL：收 watchdog
    s_StallWatchdogRun.store(false);
    s_LoopPhase.store(-2);
    if (stallWatchdog != nullptr) {
        SDL_WaitThread(stallWatchdog, nullptr);
        stallWatchdog = nullptr;
    }
#ifdef Q_OS_WIN32
    SDL_DelEventWatch(stallDisplayEventWatch, nullptr);
#endif
    if (useOwnLoopWait) {
        SDL_DelEventWatch(loopEventWatchWake, nullptr);
    }
    // Switch back to synchronous logging mode
    StreamUtils::exitAsyncLoggingMode();

    // Uncapture the mouse and hide the window immediately,
    // so we can return to the Qt GUI ASAP.
    m_InputHandler->setCaptureActive(false);
    SDL_EnableScreenSaver();
    SDL_SetHint(SDL_HINT_TIMER_RESOLUTION, "0");
    if (QGuiApplication::platformName() == "eglfs") {
        QGuiApplication::restoreOverrideCursor();
    }

    // Raise any keys and emulated mouse buttons that are still down
    m_InputHandler->raiseAllKeys();
    m_InputHandler->releaseAllEmulatedMouseButtons();

    // Destroy the input handler now. This must be destroyed
    // before allowwing the UI to continue execution or it could
    // interfere with SDLGamepadKeyNavigation.
    delete m_InputHandler;
    m_InputHandler = nullptr;

    // Destroy the decoder, since this must be done on the main thread
    // NB: This must happen before LiStopConnection() for pull-based
    // decoders.
    SDL_LockMutex(m_DecoderLock);
    delete m_VideoDecoder;
    m_VideoDecoder = nullptr;
    SDL_UnlockMutex(m_DecoderLock);

    // Propagate state changes from the SDL window back to the Qt window
    //
    // NB: We're making a conscious decision not to propagate the maximized
    // or normal state of the window here. The thinking is that users may
    // routinely maximize the streaming window simply to view the stream
    // in a larger window, but they don't necessarily want the UI in such
    // a large window.
    if (!m_IsFullScreen && m_QtWindow != nullptr && m_Window != nullptr) {
#if QT_VERSION >= QT_VERSION_CHECK(5, 10, 0)
        if (SDL_GetWindowFlags(m_Window) & SDL_WINDOW_MINIMIZED) {
            m_QtWindow->setWindowStates(m_QtWindow->windowStates() | Qt::WindowMinimized);
        }
        else if (m_QtWindow->windowStates() & Qt::WindowMinimized) {
            m_QtWindow->setWindowStates(m_QtWindow->windowStates() & ~Qt::WindowMinimized);
        }
#else
        if (SDL_GetWindowFlags(m_Window) & SDL_WINDOW_MINIMIZED) {
            m_QtWindow->setWindowState(Qt::WindowMinimized);
        }
        else if (m_QtWindow->windowState() & Qt::WindowMinimized) {
            m_QtWindow->setWindowState(Qt::WindowNoState);
        }
#endif
    }

    // §XFER-PICK：Windows 的選檔視窗以串流視窗為父視窗，視窗拆掉之前先關掉它（最多等 2 秒）
    if (m_FileTransferClient) {
        m_FileTransferClient->abortPickerBlocking();
    }
    m_XferPickReleasedCapture = false;

    // §VR M3a X1：XrContext 在 decoder 之後、視窗之前拆（設計 §2.4 ④；X2 起 XrRenderer 屬於
    // decoder，先刪 decoder 才能停 XR frame thread）
    destroyXrContext();
    releaseXrOwner();

    // This must be called after the decoder is deleted, because
    // the renderer may want to interact with the window
    SDL_DestroyWindow(m_Window);

    if (iconSurface != nullptr) {
        SDL_FreeSurface(iconSurface);
    }

    SDL_QuitSubSystem(SDL_INIT_VIDEO);

    // Cleanup can take a while, so dispatch it to a worker thread.
    // When it is complete, it will release our s_ActiveSessionSemaphore
    // reference.
    QThreadPool::globalInstance()->start(new DeferredSessionCleanupTask(this));
}


// §HOTSPOT-ADAPT 第 3 步（2026-11-20）：頭盔的熱點關了、這一場不開（CLOSED），或熱點沒開只問 host 能不能連（QUERY）。
// FrameHotspot 只在 server 有 VIPLE_VR_SERVER_CAP_HOTSPOT_STATUS 時才會交出要送的東西（舊 server 不認得這一則）
static void sendVrHotspotStateIfAny(FrameHotspot& hotspot)
{
    const int state = hotspot.takeStateToSend();
    if (state < 0) {
        return;
    }
    uint8_t tlv[2 + sizeof(VIPLE_VR_TLV_HOTSPOT_STATE)];
    tlv[0] = VIPLE_VR_C2S_HOTSPOT_STATE;
    tlv[1] = static_cast<uint8_t>(sizeof(VIPLE_VR_TLV_HOTSPOT_STATE));
    tlv[2] = 1;
    tlv[3] = static_cast<uint8_t>(state);
    if (LiSendVrMessage(tlv, sizeof(tlv), true) == 0) {
        SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION, "[VIPLE-VR-HOTSPOT] sent hotspot state=%s to the host",
                    state == VIPLE_VR_HOTSPOT_STATE_QUERY ? "query" : "closed");
    }
    else {
        hotspot.stateSendFailed(state);  // 下一輪再送
    }
}

// §REVIEW-1215 R057：hotspot.json 先用不阻塞、不跟符號連結的方式開啟並確認是一般檔再讀；
// 原本先 QFile::open() 才檢查 size，POSIX 上遇到 FIFO 會卡住主迴圈／連線執行緒。
static bool readHotspotJsonFile(const QString& path, QByteArray* out)
{
    out->clear();
#ifdef Q_OS_UNIX
    int flags = O_RDONLY | O_CLOEXEC | O_NONBLOCK;
#ifdef O_NOFOLLOW
    flags |= O_NOFOLLOW;
#endif
    const QByteArray encodedPath = QFile::encodeName(path);
    const int fd = ::open(encodedPath.constData(), flags);
    if (fd < 0) {
        return false;
    }
    struct stat st {};
    if (::fstat(fd, &st) != 0 || !S_ISREG(st.st_mode) ||
            st.st_size <= 0 || st.st_size > 4096) {
        ::close(fd);
        return false;
    }
    const int want = static_cast<int>(st.st_size);
    QByteArray raw(want, '\0');
    int got = 0;
    while (got < want) {
        const ssize_t n = ::read(fd, raw.data() + got, static_cast<size_t>(want - got));
        if (n < 0) {
            if (errno == EINTR) {
                continue;
            }
            break;
        }
        if (n == 0) {
            break;
        }
        got += static_cast<int>(n);
    }
    ::close(fd);
    if (got != want) {
        wipeQByteArray(raw);
        return false;
    }
    *out = raw;
    return true;
#else
    QFile file(path);
    if (!file.open(QIODevice::ReadOnly)) {
        return false;
    }
    // §REVIEW-1119：這個檔正常只有幾百 bytes。readAll 遇到被換成大檔會一次配出整份。
    if (file.size() <= 0 || file.size() > 4096) {
        return false;
    }
    QByteArray raw = file.read(4097);
    if (raw.isEmpty() || raw.size() > 4096) {
        wipeQByteArray(raw);
        return false;
    }
    *out = raw;
    return true;
#endif
}

// §FRAME-HOTSPOT-AUTO：hotspot.json 裡的 SSID 與金鑰（呼叫端用完要清掉；這裡不印任何內容）
bool Session::readVrHotspotCreds(std::string* ssid, std::string* key)
{
    QString dataHome = qEnvironmentVariable("XDG_DATA_HOME");
    if (dataHome.isEmpty()) {
        dataHome = QStandardPaths::writableLocation(QStandardPaths::GenericDataLocation);
    }
    if (dataHome.isEmpty()) {
        return false;
    }
    const QString hotspotPath = QDir(dataHome).filePath(QStringLiteral("viplestream/hotspot.json"));
    QByteArray raw;
    if (!readHotspotJsonFile(hotspotPath, &raw)) {
        return false;
    }
    const QJsonObject obj = QJsonDocument::fromJson(raw).object();
    wipeQByteArray(raw);
    // 自動開只認 6 GHz 的那一種。§HOTSPOT-5G-FALLBACK：我們自己把熱點開成 5 GHz（scs）之後，這個檔的 band 會停在 5GHz，
    // SSID 與金鑰沒有變，照樣能用
    const QString band = obj.value(QStringLiteral("band")).toString();
    if (!band.contains(QStringLiteral("6G"), Qt::CaseInsensitive) &&
            !(band.contains(QStringLiteral("5G"), Qt::CaseInsensitive) && FrameHotspot::usedFiveGHz())) {
        return false;
    }
    *ssid = obj.value(QStringLiteral("ssid")).toString().toStdString();
    *key = obj.value(QStringLiteral("key")).toString().toStdString();
    if (ssid->empty() || key->empty()) {
        // 只寫進其中一欄就失敗時，另一欄的明文不能留在呼叫端的 string 裡
        wipeStdString(*ssid);
        wipeStdString(*key);
        return false;
    }
    return true;
}

void Session::checkAndSendVrHotspotInfo()
{
    // §REVIEW-1118：QByteArray 解構不會把熱點金鑰清成 0，含提前 return 都要抹掉
    struct ZQa {
        QByteArray b;
        ~ZQa()
        {
            if (b.size() > 0) {
                // constData() 不會再配置；data() 在解構裡 detach 可能丟例外
#if defined(_WIN32)
                SecureZeroMemory(const_cast<char*>(b.constData()), static_cast<size_t>(b.size()));
#elif defined(__linux__) && !defined(__ANDROID__)
                explicit_bzero(const_cast<char*>(b.constData()), static_cast<size_t>(b.size()));
#else
                volatile char* wipe = const_cast<volatile char*>(b.constData());
                for (int wi = 0; wi < b.size(); ++wi) {
                    wipe[wi] = 0;
                }
#endif
            }
        }
    };

    // §VR-HOTSPOT-AUTO：VR session，或 §HOTSPOT-FLAT 成立的平面場次
    if (!(m_StreamConfig.vrFlags & VIPLE_VR_SF_ENABLED) && !m_HotspotFlat) {
        return;
    }
    // §HOTSPOT-ADAPT（2026-11-20）：熱點確定沒開（這台 host 最近連不上所以這一場不開、開不起來、等不到已經關掉）就不送，
    // 否則 host 整場對不存在的熱點重試、還會重啟網卡。已經送出去的那一則由 HOTSPOT_STATE CLOSED 收回（sendVrHotspotStateIfAny；舊 server 收不回來）
    if (!m_FrameHotspot.advertiseToHost()) {
        return;
    }

    // 取得 Flatpak 內路徑 $XDG_DATA_HOME/viplestream/hotspot.json
    QString dataHome = qEnvironmentVariable("XDG_DATA_HOME");
    if (dataHome.isEmpty()) {
        dataHome = QStandardPaths::writableLocation(QStandardPaths::GenericDataLocation);
    }
    if (dataHome.isEmpty()) {
        return;
    }

    QString hotspotPath = QDir(dataHome).filePath(QStringLiteral("viplestream/hotspot.json"));
    ZQa rawJson;
    // §REVIEW-1215 R057：同 readVrHotspotCreds，先確認是一般檔再讀；FIFO／symlink 不阻塞、不跟隨。
    if (!readHotspotJsonFile(hotspotPath, &rawJson.b) || rawJson.b.isEmpty()) {
        return;
    }

    QJsonParseError parseErr;
    // §REVIEW-1215 R057：不修——QJsonDocument／QJsonObject／QString 內部的 SSID 與金鑰副本沒有可靠的清除方式
    // （隱式共享、配置器不保證覆寫）；能清的原始緩衝與 TLV 已經清掉。
    QJsonDocument doc = QJsonDocument::fromJson(rawJson.b, &parseErr);
    if (doc.isNull() || !doc.isObject()) {
        return;
    }

    QJsonObject obj = doc.object();
    QString ssid = obj.value(QStringLiteral("ssid")).toString();
    QString key = obj.value(QStringLiteral("key")).toString();
    QString bandStr = obj.value(QStringLiteral("band")).toString();
    int channel = obj.value(QStringLiteral("channel")).toInt(0);
    int authType = obj.value(QStringLiteral("auth_type")).toInt(VIPLE_VR_HOTSPOT_AUTH_WPA2_PSK);

    ZQa ssidBytes;
    ssidBytes.b = ssid.toUtf8();
    ZQa keyBytes;
    keyBytes.b = key.toUtf8();

    if (ssidBytes.b.isEmpty() || ssidBytes.b.size() > 32 || keyBytes.b.isEmpty() || keyBytes.b.size() > 64) {
        return;
    }

    VIPLE_VR_TLV_HOTSPOT_INFO info {};
    int hostVrCaps = 0;
    {
        QReadLocker computerLock(&m_Computer->lock);  // §REVIEW-1215 R057
        hostVrCaps = m_Computer->vipleStreamVr;
    }
    // §HOTSPOT-ADAPT 第 3 步：version 2＝這個 client 認得 S2C HOTSPOT_STATUS（格式不變）。只對宣告了能力的 server 送 2
    info.version = (hostVrCaps & VIPLE_VR_SERVER_CAP_HOTSPOT_STATUS) ? VIPLE_VR_HOTSPOT_VERSION_2 : VIPLE_VR_HOTSPOT_VERSION_1;
    info.authType = static_cast<uint8_t>(authType);
    if (bandStr.contains(QStringLiteral("6G"), Qt::CaseInsensitive)) {
        info.band = VIPLE_VR_HOTSPOT_BAND_6GHZ;
    } else if (bandStr.contains(QStringLiteral("5G"), Qt::CaseInsensitive)) {
        info.band = VIPLE_VR_HOTSPOT_BAND_5GHZ;
    } else if (bandStr.contains(QStringLiteral("2"), Qt::CaseInsensitive)) {
        info.band = VIPLE_VR_HOTSPOT_BAND_2GHZ;
    } else {
        info.band = VIPLE_VR_HOTSPOT_BAND_6GHZ;
    }
    // §HOTSPOT-5G-FALLBACK：熱點是這個 client 開的（或剛切成 5 GHz 的）時以它為準（hotspot.json 晚幾秒才更新）；hotspot.json 的 band
    // 只看 create 的模式，家用 Wi-Fi 在 6 GHz 時熱點其實開在 5 GHz，也在這裡照實際頻率更正
    int apBand = 0, apAuth = 0;
    const bool apKnown = m_FrameHotspot.infoOverride(info.band, channel, &apBand, &channel, &apAuth);
    if (apKnown) {
        info.band = static_cast<uint8_t>(apBand);
        info.authType = static_cast<uint8_t>(apAuth);
    }
    s_VrStatus.hotspotBand = bandStr.isEmpty() && !apKnown ? 0 : info.band;  // §VR-HUD：沒寫頻段時上面是用猜的，面板不猜
    info.channel = static_cast<uint8_t>(channel);
    info.ssidLen = static_cast<uint8_t>(ssidBytes.b.size());
    info.keyLen = static_cast<uint8_t>(keyBytes.b.size());
    std::memcpy(info.ssid, ssidBytes.b.constData(), info.ssidLen);
    std::memcpy(info.key, keyBytes.b.constData(), info.keyLen);

    uint8_t tlv[2 + sizeof(VIPLE_VR_TLV_HOTSPOT_INFO)];
    tlv[0] = VIPLE_VR_C2S_HOTSPOT_INFO;
    tlv[1] = static_cast<uint8_t>(sizeof(info));
    std::memcpy(tlv + 2, &info, sizeof(info));

    // §REVIEW-1118：比對用的快取只留摘要，熱點金鑰不要在 Session 裡留到解構
    ZQa currentPayload;
    currentPayload.b = QByteArray(reinterpret_cast<const char*>(tlv), sizeof(tlv));
    const QByteArray payloadDigest = QCryptographicHash::hash(currentPayload.b, QCryptographicHash::Sha256);
    if (payloadDigest == m_LastVrHotspotPayload) {
        // 內容未變更，不重複發送；立即抹除暫存記憶體
#if defined(_WIN32)
        SecureZeroMemory(&info, sizeof(info));
        SecureZeroMemory(tlv, sizeof(tlv));
#elif defined(__linux__) && !defined(__ANDROID__)
        explicit_bzero(&info, sizeof(info));
        explicit_bzero(tlv, sizeof(tlv));
#else
        volatile unsigned char* wipeInfo = reinterpret_cast<volatile unsigned char*>(&info);
        for (size_t wi = 0; wi < sizeof(info); ++wi) {
            wipeInfo[wi] = 0;
        }
        volatile unsigned char* wipeTlv = reinterpret_cast<volatile unsigned char*>(tlv);
        for (size_t wi = 0; wi < sizeof(tlv); ++wi) {
            wipeTlv[wi] = 0;
        }
#endif
        return;
    }

    // 發送 reliable TLV
    const int sentBand = info.band;
    if (LiSendVrMessage(tlv, sizeof(tlv), true) == 0) {
        m_LastVrHotspotPayload = payloadDigest;
        // 安全鐵律：log 只能印 SSID 的前 3 個字元＋***、金鑰長度
        QString prefix = ssid.left(3);
        SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                    "[VIPLE-VR-HOTSPOT] sent hotspot info ssid=%s*** keylen=%d band=%dGHz channel=%d",
                    prefix.toUtf8().constData(),
                    static_cast<int>(keyBytes.b.size()), sentBand, channel);
    }

    // 抹除記憶體中的機密金鑰
#if defined(_WIN32)
    SecureZeroMemory(&info, sizeof(info));
    SecureZeroMemory(tlv, sizeof(tlv));
#elif defined(__linux__) && !defined(__ANDROID__)
    explicit_bzero(&info, sizeof(info));
    explicit_bzero(tlv, sizeof(tlv));
#else
    volatile unsigned char* wipeInfo = reinterpret_cast<volatile unsigned char*>(&info);
    for (size_t wi = 0; wi < sizeof(info); ++wi) {
        wipeInfo[wi] = 0;
    }
    volatile unsigned char* wipeTlv = reinterpret_cast<volatile unsigned char*>(tlv);
    for (size_t wi = 0; wi < sizeof(tlv); ++wi) {
        wipeTlv[wi] = 0;
    }
#endif
}
