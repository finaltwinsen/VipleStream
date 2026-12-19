// VipleStream 2.0 §VR-RATE-HZ-SETTING（2026-12-05）：用 SteamVR 的「這個程式偏好的更新率」設定換頭盔面板的更新率。
//
// Steam Frame 的 OpenXR runtime 只列舉目前的更新率，xrRequestDisplayRefreshRateFB 要求別的值會被拒絕；但 SteamVR 的
// 每個程式各有一筆 `steam.app.<id>` → `preferredRefreshRate` 設定（頭盔的 SteamVR 設定頁「更新率」改的就是它），
// 這一筆在程式執行中被改掉時，合成器幾秒內就把面板換過去、場次維持 FOCUSED（12-05 實測：144 → 90 約 9 秒內，來回都行）。
//
// 怎麼改：SteamVR 自己附的命令列工具 vrcmd（runtime 目錄的 bin/<arch>/vrcmd）經 vrserver 的 IPC 讀寫設定：
//     vrcmd --settings-float     steam.app.<id>.preferredRefreshRate          → 印 "steam.app.<id>.preferredRefreshRate=144.000000"
//     vrcmd --set-settings-float steam.app.<id>.preferredRefreshRate 90
// 這一筆不存在時前者什麼都不印（結束碼仍是 0）。Flatpak 沙箱內就能執行（啟動器已經為 OpenXR 開了 runtime 目錄、/tmp 與
// shm，vrcmd 用的是同一組 IPC），不需要 flatpak-spawn 或額外的權限；一次約 40 ms，在自己的執行緒跑，不佔 frame thread。
// 例外（12-05 頭盔實測）：寫完馬上讀回確認的那一次 vrcmd 要連合成器，而合成器正在重設面板，會被卡到面板換完
// （144 → 90 約 5 秒、之後幾次 2～3 秒）才回來。所以逾時給得很寬（kCmdTimeoutMs），結束時的還原拆成兩步
// （restoreWrite 只寫、restoreConfirm 等 XR session 結束之後才讀回確認），不讓結束多卡幾秒。
// 不直接寫 steamvr.vrsettings：檔案在沙箱裡是唯讀的，而且執行中的 vrserver 不會重讀它。
// 也不在行程內另開 OpenVR（IVRSettings）：這個行程已經透過 OpenXR 載入 vrclient，再以 OpenVR 初始化一次是兩個
// 應用程式身分共用一條 IPC，風險比起一個 30 ms 的子行程不值得。
//
// 這個程式的 id：Steam 啟動時放在環境變數 SteamGameId（64 位元：低 24 位元 appid、接著 8 位元種類、高 32 位元是
// 非 Steam 捷徑的 id）。SteamVR 自己也是用它把行程對到 `steam.app.<id>`。不是從 Steam 啟動（沒有這個變數）→ 這條途徑不可用。
// 這裡讀環境變數是讀平台給的事實，不是功能設定。
//
// 這一筆是使用者頭盔上會留下來的設定，所以：
//   • 第一次改之前先讀原值，連同 pid 寫進資料目錄的 `panelhz-restore`（0600）；
//   • 場次正常結束（XrContext::shutdown）先寫回原值，XR session 結束後讀回確認，對了才刪掉那個檔；
//   • 行程被強制結束或當掉：檔案留著，下一次啟動（XrContext 建立 OpenXR instance 之前）看到就改回去
//     （寫檔的行程還活著而且不是自己 → 那是另一個還在跑的實例，不動）。
//   原本沒有這一筆（使用者沒設過）時讀不到原值：還原成開場量到的面板更新率（多出一筆和原本行為相同的設定；vrcmd 沒有刪除）。
//
// 上半部（PanelSettingText）是純文字處理，不依賴 POSIX，離線測試直接用；下半部只在非 Windows 編譯
// （streaming/xr/ 整個目錄本來就只在 unix＋OpenXR 時編譯）。
#pragma once

#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>

namespace xrrate {

    struct PanelSettingText {
        // SteamGameId／SteamAppId → "steam.app.<id>"（空字串＝認不出來）
        static std::string appKeyFromEnv(const char* steamGameId, const char* steamAppId)
        {
            unsigned long long id = 0;
            if (parseU64(steamGameId, &id) && id != 0) {
                const unsigned type = static_cast<unsigned>((id >> 24) & 0xffu);
                const unsigned long long app = id & 0xffffffull;
                const unsigned long long mod = id >> 32;
                if (type == 2u && mod != 0) {
                    return "steam.app." + std::to_string(mod);  // 非 Steam 捷徑
                }
                if (type == 0u && app != 0) {
                    return "steam.app." + std::to_string(app);  // Steam 的程式
                }
                return std::string();
            }
            if (parseU64(steamAppId, &id) && id != 0 && id <= 0xffffffull) {
                return "steam.app." + std::to_string(id);
            }
            return std::string();
        }

        // vrcmd --settings-float 的輸出裡找 "<name>=<數字>"
        static bool parseFloatReply(const std::string& out, const std::string& name, double* value)
        {
            const std::string needle = name + "=";
            size_t at = 0;
            while ((at = out.find(needle, at)) != std::string::npos) {
                if (at == 0 || out[at - 1] == '\n' || out[at - 1] == '\r') {
                    const char* p = out.c_str() + at + needle.size();
                    char* end = nullptr;
                    const double v = std::strtod(p, &end);
                    if (end != p && std::isfinite(v)) {
                        *value = v;
                        return true;
                    }
                }
                at += needle.size();
            }
            return false;
        }

        // openvrpaths.vrpath（JSON）的 "runtime" 陣列第一個路徑。只認這個檔的固定寫法，不用 JSON 函式庫
        static std::string runtimeDirFromVrpath(const std::string& json)
        {
            size_t at = json.find("\"runtime\"");
            if (at == std::string::npos) {
                return std::string();
            }
            at = json.find('[', at);
            const size_t close = at == std::string::npos ? at : json.find(']', at);
            if (at == std::string::npos || close == std::string::npos) {
                return std::string();
            }
            const size_t q1 = json.find('"', at);
            if (q1 == std::string::npos || q1 > close) {
                return std::string();
            }
            std::string dir;
            for (size_t i = q1 + 1; i < close; ++i) {
                if (json[i] == '\\' && i + 1 < close) {
                    dir += json[++i];
                }
                else if (json[i] == '"') {
                    return (!dir.empty() && dir[0] == '/') ? dir : std::string();
                }
                else {
                    dir += json[i];
                }
            }
            return std::string();
        }

        static bool validKey(const std::string& key)
        {
            if (key.compare(0, 10, "steam.app.") != 0 || key.size() <= 10 || key.size() > 40) {
                return false;
            }
            for (size_t i = 10; i < key.size(); ++i) {
                if (key[i] < '0' || key[i] > '9') {
                    return false;
                }
            }
            return true;
        }

        // 還原用的標記：三行（pid、設定的 key、原值 Hz）
        static std::string encodeMarker(long pid, const std::string& key, double originalHz)
        {
            char buf[160];
            std::snprintf(buf, sizeof(buf), "%ld\n%s\n%.3f\n", pid, key.c_str(), originalHz);
            return buf;
        }

        static bool decodeMarker(const std::string& text, long* pid, std::string* key, double* originalHz)
        {
            const size_t n1 = text.find('\n');
            const size_t n2 = n1 == std::string::npos ? n1 : text.find('\n', n1 + 1);
            if (n2 == std::string::npos) {
                return false;
            }
            char* end = nullptr;
            const std::string l1 = text.substr(0, n1);
            const long p = std::strtol(l1.c_str(), &end, 10);
            if (end == l1.c_str() || p <= 0) {
                return false;
            }
            const std::string k = text.substr(n1 + 1, n2 - n1 - 1);
            const std::string l3 = text.substr(n2 + 1);
            const double hz = std::strtod(l3.c_str(), &end);
            // 原值只接受面板可能有的範圍：檔案壞掉時不要把奇怪的數字寫進使用者的設定
            if (end == l3.c_str() || !validKey(k) || !(hz >= 45.0 && hz <= 240.0)) {
                return false;
            }
            *pid = p;
            *key = k;
            *originalHz = hz;
            return true;
        }

        static bool sameHz(double a, double b) { return std::fabs(a - b) <= 0.5; }

    private:
        static bool parseU64(const char* s, unsigned long long* out)
        {
            if (s == nullptr || *s < '0' || *s > '9') {
                return false;
            }
            char* end = nullptr;
            const unsigned long long v = std::strtoull(s, &end, 10);
            if (end == s || *end != '\0') {
                return false;
            }
            *out = v;
            return true;
        }
    };

}  // namespace xrrate

#if !defined(_WIN32)

#include <atomic>
#include <cerrno>
#include <chrono>
#include <condition_variable>
#include <fcntl.h>
#include <mutex>
#include <poll.h>
#include <signal.h>
#include <spawn.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <thread>
#include <unistd.h>
#include <vector>

extern char** environ;

namespace xrrate {

    class PanelSetting {
    public:
        static constexpr const char* kSetting = "preferredRefreshRate";
        static constexpr int kCmdTimeoutMs = 12000;   // 寫完讀回的那一次會被面板重設卡住幾秒（見檔頭）
        static constexpr int kConfirmTimeoutMs = 3000; // 結束時的讀回確認：等不到就留著標記，下一次啟動補做

        struct Result {
            uint32_t ticket = 0;
            bool ok = false;
            float hz = 0.0f;       // 要求的值
            double readBack = 0.0; // 寫完讀回來的值（0＝讀不到）
            int tookMs = 0;
        };

        PanelSetting() = default;
        PanelSetting(const PanelSetting&) = delete;
        PanelSetting& operator=(const PanelSetting&) = delete;
        ~PanelSetting() { stopWorker(); }

        // 找 vrcmd 與這個程式的設定 key。只查檔案與環境變數，不執行任何東西（frame thread 可以呼叫）。
        // fallbackOriginalHz＝讀不到原值時拿來還原的值（開場量到的面板更新率）
        bool probe(float fallbackOriginalHz, std::string* why)
        {
            std::lock_guard<std::mutex> lk(m_Mutex);
            m_Fallback = fallbackOriginalHz;
            m_Closed = false;  // 新的一場
            if (m_Probed) {
                *why = m_Why;
                return m_Available;
            }
            m_Probed = true;
            m_Key = PanelSettingText::appKeyFromEnv(getenv("SteamGameId"), getenv("SteamAppId"));
            m_Vrcmd = findVrcmd(&m_LibDir);
            if (m_Key.empty()) {
                m_Why = "not started from Steam (no SteamGameId), so SteamVR has no per-app setting for this process";
            }
            else if (m_Vrcmd.empty()) {
                m_Why = "SteamVR's vrcmd tool was not found under the runtime directory";
            }
            else if (markerPath().empty()) {
                m_Why = "no data directory for the restore marker";
            }
            else {
                m_Available = true;
                m_Why = "SteamVR per-app setting " + m_Key + "." + kSetting + " via " + m_Vrcmd;
            }
            *why = m_Why;
            return m_Available;
        }

        bool available() const
        {
            std::lock_guard<std::mutex> lk(m_Mutex);
            return m_Available;
        }

        // 非同步：把設定改成 hz。還沒做的上一筆會被這一筆取代。結果用 takeResult() 拿
        void request(float hz, uint32_t ticket)
        {
            std::lock_guard<std::mutex> lk(m_Mutex);
            if (!m_Available || m_Closed) {
                return;  // 結束中（restoreWrite 之後）不再改設定
            }
            m_WantHz = hz;
            m_WantTicket = ticket;
            m_HaveWant = true;
            if (!m_Worker.joinable()) {
                m_Stop = false;
                m_Worker = std::thread([this] { workerMain(); });
            }
            m_Cv.notify_all();
        }

        bool takeResult(Result* out)
        {
            if (!m_HaveResult.load(std::memory_order_acquire)) {
                return false;
            }
            std::lock_guard<std::mutex> lk(m_Mutex);
            if (!m_HaveResult.load(std::memory_order_relaxed)) {
                return false;
            }
            *out = m_Result;
            m_HaveResult.store(false, std::memory_order_release);
            return true;
        }

        // 這一場改過設定、現在不是原值
        bool dirty() const { return m_Dirty.load(std::memory_order_acquire); }
        double originalHz() const
        {
            std::lock_guard<std::mutex> lk(m_Mutex);
            return m_Original;
        }

        // 場次結束，第一步（shutdown 一開始）：停掉自己的執行緒、不再收新的要求，把設定寫回原值。只寫不讀回（約 40 ms）。
        // 回傳一行給 log 的說明（空＝沒有東西要還原）
        std::string restoreWrite()
        {
            {
                std::lock_guard<std::mutex> lk(m_Mutex);
                m_Closed = true;  // frame thread 可能還在跑：之後的 request() 不收
            }
            stopWorker();
            std::string key, vrcmd, lib;
            double original = 0.0;
            {
                std::lock_guard<std::mutex> lk(m_Mutex);
                if (!m_Available || !m_Touched) {
                    return std::string();
                }
                key = m_Key;
                vrcmd = m_Vrcmd;
                lib = m_LibDir;
                original = m_Original;
            }
            char num[32];
            std::snprintf(num, sizeof(num), "%.3f", original);
            std::string out;
            const auto t0 = std::chrono::steady_clock::now();
            const int rc = runVrcmd(vrcmd, lib, {"--set-settings-float", key + "." + kSetting, num}, &out, kCmdTimeoutMs);
            const int ms = static_cast<int>(std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - t0).count());
            {
                std::lock_guard<std::mutex> lk(m_Mutex);
                m_RestoreWritten = true;
            }
            char buf[256];
            std::snprintf(buf, sizeof(buf), "%s.%s written back to %.1f Hz (vrcmd rc=%d, %d ms); confirmed after the XR session has ended",
                          key.c_str(), kSetting, original, rc, ms);
            return buf;
        }

        // 場次結束，第二步（XR session 結束之後；合成器不再為這個程式重設面板，讀回不會被卡住）：讀回確認，對了才刪標記；
        // 不對就再寫一次。等不到（kConfirmTimeoutMs）或還是不對 → 標記留著，下一次啟動補做
        std::string restoreConfirm()
        {
            std::string key, vrcmd, lib;
            double original = 0.0;
            {
                std::lock_guard<std::mutex> lk(m_Mutex);
                if (!m_Available || !m_Touched || !m_RestoreWritten) {
                    return std::string();
                }
                m_RestoreWritten = false;
                key = m_Key;
                vrcmd = m_Vrcmd;
                lib = m_LibDir;
                original = m_Original;
            }
            double now = 0.0;
            bool ok = readSetting(vrcmd, lib, key, &now, kConfirmTimeoutMs) && PanelSettingText::sameHz(now, original);
            if (!ok) {
                ok = setAndVerify(vrcmd, lib, key, original, &now, kConfirmTimeoutMs);
            }
            if (ok) {
                unlink(markerPath().c_str());
                m_Dirty.store(false, std::memory_order_release);
                std::lock_guard<std::mutex> lk(m_Mutex);
                m_Touched = false;
            }
            char buf[256];
            std::snprintf(buf, sizeof(buf), "%s.%s restored to %.1f Hz: %s (reads back %.1f)%s", key.c_str(), kSetting, original,
                          ok ? "ok" : "NOT CONFIRMED", now, ok ? "" : " - the restore marker is kept, the next start sets it again");
            return buf;
        }

        // 啟動時：上一次沒有還原就結束（被強制結束、當掉）留下的標記 → 改回去。回傳一行給 log 的說明（空＝沒有標記）
        static std::string recoverStale()
        {
            const std::string path = markerPath();
            if (path.empty()) {
                return std::string();
            }
            std::string text;
            if (!readFile(path, &text)) {
                return std::string();
            }
            long pid = 0;
            std::string key;
            double original = 0.0;
            if (!PanelSettingText::decodeMarker(text, &pid, &key, &original)) {
                unlink(path.c_str());
                return "restore marker was unreadable and has been removed";
            }
            if (pid != static_cast<long>(getpid()) && (kill(static_cast<pid_t>(pid), 0) == 0 || errno == EPERM)) {
                return "restore marker belongs to a running instance (pid " + std::to_string(pid) + "); left alone";
            }
            std::string lib;
            const std::string vrcmd = findVrcmd(&lib);
            if (vrcmd.empty()) {
                return "restore marker found but SteamVR's vrcmd tool is missing; kept for the next start";
            }
            double now = 0.0;
            const bool ok = setAndVerify(vrcmd, lib, key, original, &now);
            if (ok) {
                unlink(path.c_str());
            }
            char buf[256];
            std::snprintf(buf, sizeof(buf), "the previous run ended without restoring %s.%s; set back to %.1f Hz: %s (reads back %.1f)",
                          key.c_str(), kSetting, original, ok ? "ok" : "FAILED - marker kept, will try again on the next start", now);
            return buf;
        }

        static std::string markerPath()
        {
            const char* base = getenv("XDG_DATA_HOME");
            std::string dir;
            if (base != nullptr && base[0] == '/') {
                dir = base;
            }
            else {
                const char* home = getenv("HOME");
                if (home == nullptr || home[0] != '/') {
                    return std::string();
                }
                dir = std::string(home) + "/.local/share";
            }
            mkdir(dir.c_str(), 0700);
            dir += "/viplestream";
            mkdir(dir.c_str(), 0700);
            return dir + "/panelhz-restore";
        }

    private:
        static const char* archDir()
        {
#if defined(__aarch64__)
            return "linuxarm64";
#else
            return "linux64";
#endif
        }

        static bool readFile(const std::string& path, std::string* out)
        {
            FILE* f = fopen(path.c_str(), "rb");
            if (f == nullptr) {
                return false;
            }
            char buf[4096];
            size_t n;
            out->clear();
            while ((n = fread(buf, 1, sizeof(buf), f)) > 0 && out->size() < 65536) {
                out->append(buf, n);
            }
            // §REVIEW-1215 R074：讀到一半出錯（I/O 錯誤）當成沒讀到，不把半份內容交出去——recoverStale 會把解不出來的
            // 還原標記刪掉，暫時性的讀取錯誤不該讓還原永遠不做。超過 65536 被截斷的照舊（標記不到 200 位元組，那是壞檔）
            const bool readError = ferror(f) != 0;
            fclose(f);
            if (readError) {
                out->clear();
                return false;
            }
            return true;
        }

        // openvrpaths.vrpath 在使用者的 ~/.config/openvr（Flatpak 把 XDG_CONFIG_HOME 改到沙箱裡，所以先看 $HOME/.config）
        static std::string findVrcmd(std::string* libDir)
        {
            std::vector<std::string> candidates;
            const char* home = getenv("HOME");
            if (home != nullptr && home[0] == '/') {
                candidates.push_back(std::string(home) + "/.config/openvr/openvrpaths.vrpath");
            }
            const char* xdg = getenv("XDG_CONFIG_HOME");
            if (xdg != nullptr && xdg[0] == '/') {
                candidates.push_back(std::string(xdg) + "/openvr/openvrpaths.vrpath");
            }
            for (const std::string& c : candidates) {
                std::string json;
                if (!readFile(c, &json)) {
                    continue;
                }
                const std::string rt = PanelSettingText::runtimeDirFromVrpath(json);
                if (rt.empty()) {
                    continue;
                }
                const std::string dir = rt + "/bin/" + archDir();
                const std::string exe = dir + "/vrcmd";
                if (access(exe.c_str(), X_OK) == 0) {
                    *libDir = dir;
                    return exe;
                }
            }
            return std::string();
        }

        // 執行 vrcmd，收 stdout。回傳結束碼（−1＝起不來或逾時）
        static int runVrcmd(const std::string& vrcmd, const std::string& libDir, const std::vector<std::string>& args, std::string* out,
                            int timeoutMs)
        {
            out->clear();
            int fds[2];
            if (pipe(fds) != 0) {
                return -1;
            }
            fcntl(fds[0], F_SETFD, FD_CLOEXEC);
            std::vector<std::string> envStore;
            for (char** e = environ; e != nullptr && *e != nullptr; ++e) {
                if (strncmp(*e, "LD_LIBRARY_PATH=", 16) != 0 && strncmp(*e, "LD_PRELOAD=", 11) != 0) {
                    envStore.emplace_back(*e);
                }
            }
            envStore.push_back("LD_LIBRARY_PATH=" + libDir);
            std::vector<char*> envp;
            for (std::string& s : envStore) {
                envp.push_back(&s[0]);
            }
            envp.push_back(nullptr);
            std::vector<std::string> argStore;
            argStore.push_back(vrcmd);
            argStore.insert(argStore.end(), args.begin(), args.end());
            std::vector<char*> argv;
            for (std::string& s : argStore) {
                argv.push_back(&s[0]);
            }
            argv.push_back(nullptr);

            posix_spawn_file_actions_t fa;
            posix_spawn_file_actions_init(&fa);
            posix_spawn_file_actions_adddup2(&fa, fds[1], STDOUT_FILENO);
            posix_spawn_file_actions_addopen(&fa, STDERR_FILENO, "/dev/null", O_WRONLY, 0);
            posix_spawn_file_actions_addopen(&fa, STDIN_FILENO, "/dev/null", O_RDONLY, 0);
            posix_spawn_file_actions_addclose(&fa, fds[1]);
            pid_t pid = 0;
            const int rc = posix_spawn(&pid, vrcmd.c_str(), &fa, nullptr, argv.data(), envp.data());
            posix_spawn_file_actions_destroy(&fa);
            close(fds[1]);
            if (rc != 0) {
                close(fds[0]);
                return -1;
            }
            const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeoutMs);
            bool timedOut = false;
            for (;;) {
                const auto left = std::chrono::duration_cast<std::chrono::milliseconds>(deadline - std::chrono::steady_clock::now()).count();
                if (left <= 0) {
                    timedOut = true;
                    break;
                }
                struct pollfd pfd = {fds[0], POLLIN, 0};
                const int pr = poll(&pfd, 1, static_cast<int>(left));
                if (pr < 0 && errno == EINTR) {
                    continue;
                }
                if (pr <= 0) {
                    timedOut = pr == 0;
                    break;
                }
                char buf[1024];
                const ssize_t n = read(fds[0], buf, sizeof(buf));
                if (n <= 0) {
                    break;  // EOF：子行程關了 stdout
                }
                if (out->size() < 16384) {
                    out->append(buf, static_cast<size_t>(n));
                }
            }
            close(fds[0]);
            if (timedOut) {
                kill(pid, SIGKILL);
            }
            int status = 0;
            // stdout 關了之後行程應該馬上結束；仍然設期限，別讓呼叫端卡住
            for (int i = 0; i < 200; ++i) {
                const pid_t w = waitpid(pid, &status, WNOHANG);
                if (w == pid) {
                    return (!timedOut && WIFEXITED(status)) ? WEXITSTATUS(status) : -1;
                }
                if (w < 0 && errno != EINTR) {
                    return -1;
                }
                if (i == 100) {
                    kill(pid, SIGKILL);
                }
                usleep(10000);
            }
            return -1;
        }

        static bool readSetting(const std::string& vrcmd, const std::string& lib, const std::string& key, double* value,
                                int timeoutMs = kCmdTimeoutMs)
        {
            const std::string name = key + "." + kSetting;
            std::string out;
            if (runVrcmd(vrcmd, lib, {"--settings-float", name}, &out, timeoutMs) != 0) {
                return false;
            }
            return PanelSettingText::parseFloatReply(out, name, value);
        }

        static bool setAndVerify(const std::string& vrcmd, const std::string& lib, const std::string& key, double hz, double* readBack,
                                 int timeoutMs = kCmdTimeoutMs)
        {
            *readBack = 0.0;
            if (!PanelSettingText::validKey(key) || !(hz >= 45.0 && hz <= 240.0)) {
                return false;
            }
            char num[32];
            std::snprintf(num, sizeof(num), "%.3f", hz);
            std::string out;
            if (runVrcmd(vrcmd, lib, {"--set-settings-float", key + "." + kSetting, num}, &out, timeoutMs) != 0) {
                return false;
            }
            return readSetting(vrcmd, lib, key, readBack, timeoutMs) && PanelSettingText::sameHz(*readBack, hz);
        }

        static bool writeMarker(const std::string& key, double original)
        {
            const std::string path = markerPath();
            if (path.empty()) {
                return false;
            }
            const std::string tmp = path + ".tmp";
            // §REVIEW-1215 R074：不修——暫存檔沒有用 O_NOFOLLOW／O_EXCL，資料目錄若是別的使用者寫得進去的就有符號連結
            // 覆寫的風險。這個目錄在使用者自己的 XDG_DATA_HOME（頭盔上是 Flatpak 沙箱的資料目錄）底下，要有別的本機使用者
            // 寫得進這個目錄才構成威脅（O_NOFOLLOW 防的就是這個）。加 O_EXCL 會讓上次當掉留下的 .tmp 擋住之後每一次
            // 寫標記（之後就不換面板更新率）；兩個旗標都是改檔案開啟的行為，要在頭盔的沙箱裡實跑才驗得了
            const int fd = open(tmp.c_str(), O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0600);
            if (fd < 0) {
                return false;
            }
            const std::string text = PanelSettingText::encodeMarker(static_cast<long>(getpid()), key, original);
            const bool ok = write(fd, text.data(), text.size()) == static_cast<ssize_t>(text.size()) && fsync(fd) == 0;
            close(fd);
            if (!ok || rename(tmp.c_str(), path.c_str()) != 0) {
                unlink(tmp.c_str());
                return false;
            }
            return true;
        }

        void workerMain()
        {
            for (;;) {
                float hz = 0.0f;
                uint32_t ticket = 0;
                std::string key, vrcmd, lib;
                bool touched = false;
                double original = 0.0, fallback = 0.0;
                {
                    std::unique_lock<std::mutex> lk(m_Mutex);
                    m_Cv.wait(lk, [this] { return m_Stop || m_HaveWant; });
                    if (m_Stop) {
                        return;
                    }
                    hz = m_WantHz;
                    ticket = m_WantTicket;
                    m_HaveWant = false;
                    key = m_Key;
                    vrcmd = m_Vrcmd;
                    lib = m_LibDir;
                    touched = m_Touched;
                    original = m_Original;
                    fallback = m_Fallback;
                }
                const auto t0 = std::chrono::steady_clock::now();
                Result r;
                r.ticket = ticket;
                r.hz = hz;
                bool ok = true;
                if (!touched) {
                    // 第一次：先記下原值（讀不到＝沒有這一筆，用開場量到的面板更新率），標記寫好了才動設定
                    double cur = 0.0;
                    if (!readSetting(vrcmd, lib, key, &cur) || !(cur >= 45.0 && cur <= 240.0)) {
                        cur = fallback;
                    }
                    original = cur;
                    ok = original >= 45.0 && writeMarker(key, original);
                    if (ok) {
                        std::lock_guard<std::mutex> lk(m_Mutex);
                        m_Original = original;
                        m_Touched = true;
                    }
                }
                if (ok) {
                    m_Dirty.store(true, std::memory_order_release);  // 寫到一半失敗也算：結束時照樣還原
                    ok = setAndVerify(vrcmd, lib, key, static_cast<double>(hz), &r.readBack);
                    if (ok && PanelSettingText::sameHz(static_cast<double>(hz), original)) {
                        // 回到原值了：標記不必留（下一次離開原值之前會再寫）
                        unlink(markerPath().c_str());
                        m_Dirty.store(false, std::memory_order_release);
                        std::lock_guard<std::mutex> lk(m_Mutex);
                        m_Touched = false;
                    }
                }
                r.ok = ok;
                r.tookMs = static_cast<int>(std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - t0).count());
                {
                    std::lock_guard<std::mutex> lk(m_Mutex);
                    m_Result = r;
                    m_HaveResult.store(true, std::memory_order_release);
                }
            }
        }

        void stopWorker()
        {
            {
                std::lock_guard<std::mutex> lk(m_Mutex);
                m_Stop = true;
                m_HaveWant = false;
            }
            m_Cv.notify_all();
            if (m_Worker.joinable()) {
                m_Worker.join();
            }
        }

        mutable std::mutex m_Mutex;
        std::condition_variable m_Cv;
        std::thread m_Worker;
        bool m_Stop = false;
        bool m_Probed = false;
        bool m_Available = false;
        bool m_HaveWant = false;
        bool m_Closed = false;     // restoreWrite 之後到下一次 probe 之前
        bool m_RestoreWritten = false;
        bool m_Touched = false;    // 原值已記下、標記已寫（設定可能不是原值）
        float m_WantHz = 0.0f;
        uint32_t m_WantTicket = 0;
        float m_Fallback = 0.0f;
        double m_Original = 0.0;
        std::string m_Key, m_Vrcmd, m_LibDir, m_Why;
        Result m_Result;
        std::atomic<bool> m_HaveResult {false};
        std::atomic<bool> m_Dirty {false};
    };

}  // namespace xrrate

#else  // _WIN32

namespace xrrate {

    // §VR-RATE-HZ-SETTING（2026-12-19）：Windows 的 --openxr 建置（開發用的 SteamVR null driver 路徑）沒有這條途徑——
    // 它是在頭盔的 Linux 上執行 SteamVR 的 vrcmd 改每個程式的面板更新率。xrcontext 無條件持有這個成員，
    // 所以這裡給同介面的空殼：probe() 一律回「不可用」，其餘都不做事，呼叫端照「沒有這條途徑」處理。
    class PanelSetting {
    public:
        struct Result {
            uint32_t ticket = 0;
            bool ok = false;
            float hz = 0.0f;
            double readBack = 0.0;
            int tookMs = 0;
        };

        bool probe(float, std::string* why)
        {
            if (why) {
                *why = "not available on Windows (the panel setting path runs SteamVR's vrcmd on the headset)";
            }
            return false;
        }
        bool available() const { return false; }
        void request(float, uint32_t) {}
        bool takeResult(Result*) { return false; }
        bool dirty() const { return false; }
        double originalHz() const { return 0.0; }
        std::string restoreWrite() { return {}; }
        std::string restoreConfirm() { return {}; }
        static std::string recoverStale() { return {}; }
    };

}  // namespace xrrate

#endif  // !_WIN32
