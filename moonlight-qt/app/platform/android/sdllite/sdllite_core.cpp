#include <SDL.h>

#include <android/log.h>
#include <atomic>
#include <cctype>
#include <cmath>
#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <string>
#include <unistd.h>
#include <unordered_map>
#include <utility>
#include <vector>

// 由 sdllite_events_timer.cpp 提供的內部重置函式
namespace sdllite {
void resetTicksBase();
void resetEventsAndTimers();
} // namespace sdllite

namespace {

constexpr const char* kLogTag = "VipleStream";
constexpr int kNumLogCategories = 24;

// 各執行緒獨立的 SDL 錯誤字串緩衝區
thread_local char t_ErrorBuf[1024] = {0};

// 子系統參照計數
std::mutex g_InitMutex;
uint32_t g_SubsysRefs[32] = {0};
bool g_MainReady = false;

int subsystemBitIndex(uint32_t flag) {
    for (int i = 0; i < 32; ++i) {
        if ((flag & (1u << i)) != 0) {
            return i;
        }
    }
    return -1;
}

// 記憶體配置器函式指標（§REVIEW-1215 R054：atomic 讀寫，避免與 SDL_SetMemoryFunctions 資料競爭）
std::mutex g_MemMutex;
std::atomic<SDL_malloc_func> g_MallocFn{std::malloc};
std::atomic<SDL_calloc_func> g_CallocFn{std::calloc};
std::atomic<SDL_realloc_func> g_ReallocFn{std::realloc};
std::atomic<SDL_free_func> g_FreeFn{std::free};

// Hints 管理（含優先權與回呼）
struct HintEntry {
    std::string value;
    SDL_HintPriority priority = SDL_HINT_DEFAULT;
    bool hasValue = false;  // §REVIEW-1215 R054：區分「未設定／已 Reset」與「設定為空字串」
    struct Callback {
        SDL_HintCallback fn = nullptr;
        void* userdata = nullptr;
    };
    std::vector<Callback> callbacks;
};

std::mutex g_HintMutex;
std::unordered_map<std::string, HintEntry> g_Hints;
// §REVIEW-1215 R054：回傳緩衝區是 thread_local，同一執行緒連續呼叫會覆寫前一指標；本 repo 內呼叫端
// （input.cpp、mappingmanager.cpp、sfenv.cpp）都立即複製，維持現狀（跨呼叫保存指標不在此層保證）。
thread_local std::string t_HintReturnBuf;

// 日誌系統狀態
void SDLCALL defaultLogOutput(void* /*userdata*/, int /*category*/, SDL_LogPriority priority, const char* message) {
    int androidPrio = ANDROID_LOG_INFO;
    switch (priority) {
    case SDL_LOG_PRIORITY_VERBOSE:  androidPrio = ANDROID_LOG_VERBOSE; break;
    case SDL_LOG_PRIORITY_DEBUG:    androidPrio = ANDROID_LOG_DEBUG; break;
    case SDL_LOG_PRIORITY_INFO:     androidPrio = ANDROID_LOG_INFO; break;
    case SDL_LOG_PRIORITY_WARN:     androidPrio = ANDROID_LOG_WARN; break;
    case SDL_LOG_PRIORITY_ERROR:    androidPrio = ANDROID_LOG_ERROR; break;
    case SDL_LOG_PRIORITY_CRITICAL: androidPrio = ANDROID_LOG_FATAL; break;
    default:                        androidPrio = ANDROID_LOG_INFO; break;
    }
    __android_log_print(androidPrio, kLogTag, "%s", message ? message : "");
}

std::mutex g_LogMutex;
SDL_LogOutputFunction g_LogOutputFn = defaultLogOutput;
void* g_LogOutputUserdata = nullptr;
SDL_LogPriority g_LogPriorities[kNumLogCategories];
bool g_LogPrioritiesInit = false;

void ensureLogPrioritiesLocked() {
    if (g_LogPrioritiesInit) {
        return;
    }
    for (int i = 0; i < kNumLogCategories; ++i) {
        g_LogPriorities[i] = SDL_LOG_PRIORITY_ERROR;
    }
    g_LogPriorities[SDL_LOG_CATEGORY_APPLICATION] = SDL_LOG_PRIORITY_INFO;
    g_LogPriorities[SDL_LOG_CATEGORY_ASSERT] = SDL_LOG_PRIORITY_WARN;
    g_LogPriorities[SDL_LOG_CATEGORY_TEST] = SDL_LOG_PRIORITY_VERBOSE;
    g_LogPrioritiesInit = true;
}

SDL_LogPriority getLogPriorityUnlocked(int category) {
    ensureLogPrioritiesLocked();
    if (category >= 0 && category < kNumLogCategories) {
        return g_LogPriorities[category];
    }
    return SDL_LOG_PRIORITY_INFO;
}

// 預設斷言處理
SDL_AssertState SDLCALL defaultAssertionHandler(const SDL_AssertData* data, void* /*userdata*/) {
    if (data != nullptr) {
        __android_log_print(ANDROID_LOG_ERROR, kLogTag,
                            "SDL assertion failed at %s (%s:%d): %s",
                            data->function ? data->function : "?",
                            data->filename ? data->filename : "?",
                            data->linenum,
                            data->condition ? data->condition : "?");
    }
    return SDL_ASSERTION_IGNORE;
}

std::mutex g_AssertMutex;
SDL_AssertionHandler g_AssertionHandler = defaultAssertionHandler;
void* g_AssertionUserdata = nullptr;

// 整數轉字串輔助函式
char* formatSigned64(Sint64 value, char* str, int radix) {
    if (!str || radix < 2 || radix > 36) {
        return str;
    }
    static const char digits[] = "0123456789abcdefghijklmnopqrstuvwxyz";
    char buf[72];
    int pos = 0;
    bool neg = (value < 0 && radix == 10);
    Uint64 uval = neg ? static_cast<Uint64>(-(value + 1)) + 1ULL : static_cast<Uint64>(value);
    do {
        buf[pos++] = digits[uval % static_cast<Uint64>(radix)];
        uval /= static_cast<Uint64>(radix);
    } while (uval > 0);
    int out = 0;
    if (neg) {
        str[out++] = '-';
    }
    while (pos > 0) {
        str[out++] = buf[--pos];
    }
    str[out] = '\0';
    return str;
}

char* formatUnsigned64(Uint64 value, char* str, int radix) {
    if (!str || radix < 2 || radix > 36) {
        return str;
    }
    static const char digits[] = "0123456789abcdefghijklmnopqrstuvwxyz";
    char buf[72];
    int pos = 0;
    do {
        buf[pos++] = digits[value % static_cast<Uint64>(radix)];
        value /= static_cast<Uint64>(radix);
    } while (value > 0);
    int out = 0;
    while (pos > 0) {
        str[out++] = buf[--pos];
    }
    str[out] = '\0';
    return str;
}

} // namespace

extern "C" {

// ── 初始化與版本 ────────────────────────────────────────────────────────────

void SDLCALL SDL_SetMainReady(void) {
    std::lock_guard<std::mutex> lock(g_InitMutex);
    g_MainReady = true;
}

int SDLCALL SDL_Init(Uint32 flags) {
    return SDL_InitSubSystem(flags);
}

int SDLCALL SDL_InitSubSystem(Uint32 flags) {
    std::lock_guard<std::mutex> lock(g_InitMutex);
    (void)g_MainReady;

    // 支援音訊（AAudio）、計時器、事件與無頭虛擬視窗（給 Session::exec 事件迴圈用）
    const Uint32 supported = flags & (SDL_INIT_AUDIO | SDL_INIT_TIMER | SDL_INIT_EVENTS | SDL_INIT_VIDEO);
    for (int i = 0; i < 32; ++i) {
        if (supported & (1u << i)) {
            g_SubsysRefs[i]++;
        }
    }
    return 0;
}

void SDLCALL SDL_QuitSubSystem(Uint32 flags) {
    std::lock_guard<std::mutex> lock(g_InitMutex);
    for (int i = 0; i < 32; ++i) {
        if ((flags & (1u << i)) != 0 && g_SubsysRefs[i] > 0) {
            g_SubsysRefs[i]--;
        }
    }
}

Uint32 SDLCALL SDL_WasInit(Uint32 flags) {
    std::lock_guard<std::mutex> lock(g_InitMutex);
    Uint32 active = 0;
    for (int i = 0; i < 32; ++i) {
        if (g_SubsysRefs[i] > 0) {
            active |= (1u << i);
        }
    }
    if (flags == 0) {
        return active;
    }
    return active & flags;
}

void SDLCALL SDL_Quit(void) {
    SDL_AudioQuit();
    sdllite::resetEventsAndTimers();
    SDL_LogResetPriorities();
    SDL_ClearHints();

    std::lock_guard<std::mutex> lock(g_InitMutex);
    for (int i = 0; i < 32; ++i) {
        g_SubsysRefs[i] = 0;
    }
    (void)subsystemBitIndex(0);
}

void SDLCALL SDL_GetVersion(SDL_version* ver) {
    if (ver) {
        ver->major = SDL_MAJOR_VERSION;
        ver->minor = SDL_MINOR_VERSION;
        ver->patch = SDL_PATCHLEVEL;
    }
}

const char* SDLCALL SDL_GetRevision(void) {
    return "sdl-lite-quest";
}

int SDLCALL SDL_GetRevisionNumber(void) {
    return 0;
}

// ── 錯誤處理 ────────────────────────────────────────────────────────────────

int SDLCALL SDL_SetError(const char* fmt, ...) {
    if (!fmt) {
        t_ErrorBuf[0] = '\0';
        return -1;
    }
    va_list ap;
    va_start(ap, fmt);
    std::vsnprintf(t_ErrorBuf, sizeof(t_ErrorBuf), fmt, ap);
    va_end(ap);
    t_ErrorBuf[sizeof(t_ErrorBuf) - 1] = '\0';
    return -1;
}

const char* SDLCALL SDL_GetError(void) {
    return t_ErrorBuf;
}

char* SDLCALL SDL_GetErrorMsg(char* errstr, int maxlen) {
    if (errstr && maxlen > 0) {
        std::snprintf(errstr, static_cast<size_t>(maxlen), "%s", t_ErrorBuf);
    }
    return errstr;
}

void SDLCALL SDL_ClearError(void) {
    t_ErrorBuf[0] = '\0';
}

int SDLCALL SDL_Error(SDL_errorcode code) {
    switch (code) {
    case SDL_ENOMEM:      return SDL_SetError("Out of memory");
    case SDL_EFREAD:      return SDL_SetError("Error reading from datastream");
    case SDL_EFWRITE:     return SDL_SetError("Error writing to datastream");
    case SDL_EFSEEK:      return SDL_SetError("Error seeking in datastream");
    case SDL_UNSUPPORTED: return SDL_SetError("That operation is not supported");
    default:              return SDL_SetError("Unknown SDL error");
    }
}

// ── 日誌系統 ────────────────────────────────────────────────────────────────

void SDLCALL SDL_LogSetAllPriority(SDL_LogPriority priority) {
    std::lock_guard<std::mutex> lock(g_LogMutex);
    ensureLogPrioritiesLocked();
    for (int i = 0; i < kNumLogCategories; ++i) {
        g_LogPriorities[i] = priority;
    }
}

void SDLCALL SDL_LogSetPriority(int category, SDL_LogPriority priority) {
    if (category < 0 || category >= kNumLogCategories) {
        return;
    }
    std::lock_guard<std::mutex> lock(g_LogMutex);
    ensureLogPrioritiesLocked();
    g_LogPriorities[category] = priority;
}

SDL_LogPriority SDLCALL SDL_LogGetPriority(int category) {
    std::lock_guard<std::mutex> lock(g_LogMutex);
    return getLogPriorityUnlocked(category);
}

void SDLCALL SDL_LogResetPriorities(void) {
    std::lock_guard<std::mutex> lock(g_LogMutex);
    g_LogPrioritiesInit = false;
    ensureLogPrioritiesLocked();
}

void SDLCALL SDL_LogGetOutputFunction(SDL_LogOutputFunction* callback, void** userdata) {
    std::lock_guard<std::mutex> lock(g_LogMutex);
    if (callback) {
        *callback = g_LogOutputFn;
    }
    if (userdata) {
        *userdata = g_LogOutputUserdata;
    }
}

void SDLCALL SDL_LogSetOutputFunction(SDL_LogOutputFunction callback, void* userdata) {
    std::lock_guard<std::mutex> lock(g_LogMutex);
    g_LogOutputFn = callback ? callback : defaultLogOutput;
    g_LogOutputUserdata = callback ? userdata : nullptr;
}

void SDLCALL SDL_LogMessageV(int category, SDL_LogPriority priority, const char* fmt, va_list ap) {
    if (!fmt) {
        return;
    }

    SDL_LogOutputFunction fn = nullptr;
    void* userdata = nullptr;
    {
        std::lock_guard<std::mutex> lock(g_LogMutex);
        if (priority < getLogPriorityUnlocked(category)) {
            return;
        }
        fn = g_LogOutputFn;
        userdata = g_LogOutputUserdata;
    }

    char stackBuf[1024];
    va_list apCopy;
    va_copy(apCopy, ap);
    int needed = std::vsnprintf(stackBuf, sizeof(stackBuf), fmt, ap);
    if (needed >= 0 && static_cast<size_t>(needed) < sizeof(stackBuf)) {
        va_end(apCopy);
        if (fn) {
            fn(userdata, category, priority, stackBuf);
        }
        return;
    }

    std::vector<char> dynBuf(static_cast<size_t>(needed > 0 ? needed + 1 : 4096));
    std::vsnprintf(dynBuf.data(), dynBuf.size(), fmt, apCopy);
    va_end(apCopy);
    if (fn) {
        fn(userdata, category, priority, dynBuf.data());
    }
}

void SDLCALL SDL_LogMessage(int category, SDL_LogPriority priority, const char* fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    SDL_LogMessageV(category, priority, fmt, ap);
    va_end(ap);
}

void SDLCALL SDL_Log(const char* fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    SDL_LogMessageV(SDL_LOG_CATEGORY_APPLICATION, SDL_LOG_PRIORITY_INFO, fmt, ap);
    va_end(ap);
}

void SDLCALL SDL_LogVerbose(int category, const char* fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    SDL_LogMessageV(category, SDL_LOG_PRIORITY_VERBOSE, fmt, ap);
    va_end(ap);
}

void SDLCALL SDL_LogDebug(int category, const char* fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    SDL_LogMessageV(category, SDL_LOG_PRIORITY_DEBUG, fmt, ap);
    va_end(ap);
}

void SDLCALL SDL_LogInfo(int category, const char* fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    SDL_LogMessageV(category, SDL_LOG_PRIORITY_INFO, fmt, ap);
    va_end(ap);
}

void SDLCALL SDL_LogWarn(int category, const char* fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    SDL_LogMessageV(category, SDL_LOG_PRIORITY_WARN, fmt, ap);
    va_end(ap);
}

void SDLCALL SDL_LogError(int category, const char* fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    SDL_LogMessageV(category, SDL_LOG_PRIORITY_ERROR, fmt, ap);
    va_end(ap);
}

void SDLCALL SDL_LogCritical(int category, const char* fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    SDL_LogMessageV(category, SDL_LOG_PRIORITY_CRITICAL, fmt, ap);
    va_end(ap);
}

// ── Hints ───────────────────────────────────────────────────────────────────

SDL_bool SDLCALL SDL_SetHintWithPriority(const char* name, const char* value, SDL_HintPriority priority) {
    if (!name) {
        return SDL_FALSE;
    }

    std::vector<HintEntry::Callback> toNotify;
    std::string oldVal;
    bool hadOld = false;
    std::string newVal = value ? value : "";

    {
        std::lock_guard<std::mutex> lock(g_HintMutex);
        auto& entry = g_Hints[name];
        const char* env = std::getenv(name);
        if (env != nullptr && priority < SDL_HINT_OVERRIDE) {
            return SDL_FALSE;
        }
        if (entry.hasValue || entry.priority != SDL_HINT_DEFAULT) {
            if (priority < entry.priority) {
                return SDL_FALSE;
            }
            oldVal = entry.value;
            hadOld = true;
        }
        entry.value = newVal;
        entry.priority = priority;
        entry.hasValue = true;
        toNotify = entry.callbacks;
    }

    for (const auto& cb : toNotify) {
        if (cb.fn) {
            cb.fn(cb.userdata, name, hadOld ? oldVal.c_str() : nullptr, value);
        }
    }
    return SDL_TRUE;
}

SDL_bool SDLCALL SDL_SetHint(const char* name, const char* value) {
    return SDL_SetHintWithPriority(name, value, SDL_HINT_NORMAL);
}

const char* SDLCALL SDL_GetHint(const char* name) {
    if (!name) {
        return nullptr;
    }
    std::lock_guard<std::mutex> lock(g_HintMutex);
    auto it = g_Hints.find(name);
    if (it != g_Hints.end() && it->second.hasValue && it->second.priority == SDL_HINT_OVERRIDE) {
        t_HintReturnBuf = it->second.value;
        return t_HintReturnBuf.c_str();
    }
    const char* env = std::getenv(name);
    if (env != nullptr) {
        return env;
    }
    if (it != g_Hints.end() && it->second.hasValue) {
        t_HintReturnBuf = it->second.value;
        return t_HintReturnBuf.c_str();
    }
    return nullptr;
}

SDL_bool SDLCALL SDL_GetHintBoolean(const char* name, SDL_bool default_value) {
    const char* val = SDL_GetHint(name);
    if (!val || !*val) {
        return default_value;
    }
    if (*val == '0' || SDL_strcasecmp(val, "false") == 0) {
        return SDL_FALSE;
    }
    return SDL_TRUE;
}

SDL_bool SDLCALL SDL_ResetHint(const char* name) {
    if (!name) {
        return SDL_FALSE;
    }
    std::vector<HintEntry::Callback> toNotify;
    std::string oldVal;
    bool hadValue = false;
    bool existed = false;
    {
        std::lock_guard<std::mutex> lock(g_HintMutex);
        auto it = g_Hints.find(name);
        if (it == g_Hints.end()) {
            return SDL_FALSE;
        }
        existed = true;
        hadValue = it->second.hasValue;
        if (hadValue) {
            oldVal = it->second.value;
        }
        // §REVIEW-1215 R054：只清值與優先權，保留 callback 註冊，並依 SDL 契約通知 old -> NULL
        toNotify = it->second.callbacks;
        it->second.value.clear();
        it->second.priority = SDL_HINT_DEFAULT;
        it->second.hasValue = false;
    }
    for (const auto& cb : toNotify) {
        if (cb.fn) {
            cb.fn(cb.userdata, name, hadValue ? oldVal.c_str() : nullptr, nullptr);
        }
    }
    return existed ? SDL_TRUE : SDL_FALSE;
}

void SDLCALL SDL_ResetHints(void) {
    struct Notification {
        std::string name;
        std::string oldVal;
        bool hadValue = false;
        std::vector<HintEntry::Callback> callbacks;
    };
    std::vector<Notification> notifications;
    {
        std::lock_guard<std::mutex> lock(g_HintMutex);
        for (auto& kv : g_Hints) {
            if (kv.second.hasValue) {
                Notification note;
                note.name = kv.first;
                note.oldVal = kv.second.value;
                note.hadValue = true;
                note.callbacks = kv.second.callbacks;
                notifications.push_back(std::move(note));
            }
            kv.second.value.clear();
            kv.second.priority = SDL_HINT_DEFAULT;
            kv.second.hasValue = false;
        }
    }
    for (const auto& note : notifications) {
        for (const auto& cb : note.callbacks) {
            if (cb.fn) {
                cb.fn(cb.userdata, note.name.c_str(), note.hadValue ? note.oldVal.c_str() : nullptr, nullptr);
            }
        }
    }
}

void SDLCALL SDL_ClearHints(void) {
    std::lock_guard<std::mutex> lock(g_HintMutex);
    g_Hints.clear();
}

void SDLCALL SDL_AddHintCallback(const char* name, SDL_HintCallback callback, void* userdata) {
    if (!name || !callback) {
        return;
    }
    std::string currentVal;
    bool hasCurrent = false;
    {
        std::lock_guard<std::mutex> lock(g_HintMutex);
        auto it = g_Hints.find(name);
        const char* env = std::getenv(name);
        if (it != g_Hints.end() && it->second.hasValue && it->second.priority == SDL_HINT_OVERRIDE) {
            currentVal = it->second.value;
            hasCurrent = true;
        }
        else if (env != nullptr) {
            currentVal = env;
            hasCurrent = true;
        }
        else if (it != g_Hints.end() && it->second.hasValue) {
            currentVal = it->second.value;
            hasCurrent = true;
        }
        g_Hints[name].callbacks.push_back({callback, userdata});
    }
    // §REVIEW-1215 R054：SDL 初始註冊回呼是 oldValue == NULL、newValue == 目前值
    callback(userdata, name, nullptr, hasCurrent ? currentVal.c_str() : nullptr);
}

void SDLCALL SDL_DelHintCallback(const char* name, SDL_HintCallback callback, void* userdata) {
    if (!name || !callback) {
        return;
    }
    std::lock_guard<std::mutex> lock(g_HintMutex);
    auto it = g_Hints.find(name);
    if (it == g_Hints.end()) {
        return;
    }
    auto& cbs = it->second.callbacks;
    for (size_t i = 0; i < cbs.size();) {
        if (cbs[i].fn == callback && cbs[i].userdata == userdata) {
            cbs.erase(cbs.begin() + static_cast<ptrdiff_t>(i));
        } else {
            ++i;
        }
    }
}

// ── 記憶體與字串／數學工具 ──────────────────────────────────────────────────

void* SDLCALL SDL_malloc(size_t size) {
    return g_MallocFn.load(std::memory_order_acquire)(size ? size : 1);
}

void* SDLCALL SDL_calloc(size_t nmemb, size_t size) {
    return g_CallocFn.load(std::memory_order_acquire)(nmemb ? nmemb : 1, size ? size : 1);
}

void* SDLCALL SDL_realloc(void* mem, size_t size) {
    return g_ReallocFn.load(std::memory_order_acquire)(mem, size ? size : 1);
}

void SDLCALL SDL_free(void* mem) {
    if (mem) {
        g_FreeFn.load(std::memory_order_acquire)(mem);
    }
}

void SDLCALL SDL_GetOriginalMemoryFunctions(SDL_malloc_func* malloc_func, SDL_calloc_func* calloc_func,
                                            SDL_realloc_func* realloc_func, SDL_free_func* free_func) {
    if (malloc_func)  *malloc_func = std::malloc;
    if (calloc_func)  *calloc_func = std::calloc;
    if (realloc_func) *realloc_func = std::realloc;
    if (free_func)    *free_func = std::free;
}

void SDLCALL SDL_GetMemoryFunctions(SDL_malloc_func* malloc_func, SDL_calloc_func* calloc_func,
                                    SDL_realloc_func* realloc_func, SDL_free_func* free_func) {
    std::lock_guard<std::mutex> lock(g_MemMutex);
    if (malloc_func)  *malloc_func = g_MallocFn.load(std::memory_order_acquire);
    if (calloc_func)  *calloc_func = g_CallocFn.load(std::memory_order_acquire);
    if (realloc_func) *realloc_func = g_ReallocFn.load(std::memory_order_acquire);
    if (free_func)    *free_func = g_FreeFn.load(std::memory_order_acquire);
}

int SDLCALL SDL_SetMemoryFunctions(SDL_malloc_func malloc_func, SDL_calloc_func calloc_func,
                                   SDL_realloc_func realloc_func, SDL_free_func free_func) {
    if (!malloc_func || !calloc_func || !realloc_func || !free_func) {
        return SDL_InvalidParamError("memory function");
    }
    std::lock_guard<std::mutex> lock(g_MemMutex);
    g_MallocFn.store(malloc_func, std::memory_order_release);
    g_CallocFn.store(calloc_func, std::memory_order_release);
    g_ReallocFn.store(realloc_func, std::memory_order_release);
    g_FreeFn.store(free_func, std::memory_order_release);
    return 0;
}

int SDLCALL SDL_GetNumAllocations(void) {
    return 0;
}

char* SDLCALL SDL_getenv(const char* name) {
    return name ? std::getenv(name) : nullptr;
}

int SDLCALL SDL_setenv(const char* name, const char* value, int overwrite) {
    if (!name || !value) {
        return -1;
    }
    return setenv(name, value, overwrite);
}

int SDLCALL SDL_GetCPUCount(void) {
    long n = sysconf(_SC_NPROCESSORS_ONLN);
    return n > 0 ? static_cast<int>(n) : 1;
}

void* SDLCALL SDL_memset(void* dst, int c, size_t len) {
    return std::memset(dst, c, len);
}

void* SDLCALL SDL_memcpy(void* dst, const void* src, size_t len) {
    return std::memcpy(dst, src, len);
}

void* SDLCALL SDL_memmove(void* dst, const void* src, size_t len) {
    return std::memmove(dst, src, len);
}

int SDLCALL SDL_memcmp(const void* s1, const void* s2, size_t len) {
    return std::memcmp(s1, s2, len);
}

size_t SDLCALL SDL_strlen(const char* str) {
    return str ? std::strlen(str) : 0;
}

size_t SDLCALL SDL_strlcpy(char* dst, const char* src, size_t maxlen) {
    const size_t srclen = src ? std::strlen(src) : 0;
    if (dst && maxlen > 0) {
        const size_t copyLen = srclen < maxlen - 1 ? srclen : maxlen - 1;
        if (copyLen > 0) {
            std::memcpy(dst, src, copyLen);
        }
        dst[copyLen] = '\0';
    }
    return srclen;
}

size_t SDLCALL SDL_utf8strlcpy(char* dst, const char* src, size_t dst_bytes) {
    return SDL_strlcpy(dst, src, dst_bytes);
}

size_t SDLCALL SDL_strlcat(char* dst, const char* src, size_t maxlen) {
    const size_t dstlen = dst ? std::strlen(dst) : 0;
    if (dstlen >= maxlen) {
        return dstlen + (src ? std::strlen(src) : 0);
    }
    return dstlen + SDL_strlcpy(dst + dstlen, src, maxlen - dstlen);
}

char* SDLCALL SDL_strdup(const char* str) {
    if (!str) {
        return nullptr;
    }
    const size_t len = std::strlen(str) + 1;
    char* copy = static_cast<char*>(SDL_malloc(len));
    if (copy) {
        std::memcpy(copy, str, len);
    }
    return copy;
}

char* SDLCALL SDL_strchr(const char* str, int c) {
    return str ? const_cast<char*>(std::strchr(str, c)) : nullptr;
}

char* SDLCALL SDL_strrchr(const char* str, int c) {
    return str ? const_cast<char*>(std::strrchr(str, c)) : nullptr;
}

char* SDLCALL SDL_strstr(const char* haystack, const char* needle) {
    return (haystack && needle) ? const_cast<char*>(std::strstr(haystack, needle)) : nullptr;
}

char* SDLCALL SDL_strtokr(char* s1, const char* s2, char** saveptr) {
    return strtok_r(s1, s2, saveptr);
}

int SDLCALL SDL_strcmp(const char* str1, const char* str2) {
    return std::strcmp(str1 ? str1 : "", str2 ? str2 : "");
}

int SDLCALL SDL_strncmp(const char* str1, const char* str2, size_t maxlen) {
    return std::strncmp(str1 ? str1 : "", str2 ? str2 : "", maxlen);
}

int SDLCALL SDL_strcasecmp(const char* str1, const char* str2) {
    return strcasecmp(str1 ? str1 : "", str2 ? str2 : "");
}

int SDLCALL SDL_strncasecmp(const char* str1, const char* str2, size_t len) {
    return strncasecmp(str1 ? str1 : "", str2 ? str2 : "", len);
}

int SDLCALL SDL_atoi(const char* str) {
    return str ? std::atoi(str) : 0;
}

double SDLCALL SDL_atof(const char* str) {
    return str ? std::atof(str) : 0.0;
}

long SDLCALL SDL_strtol(const char* str, char** endp, int base) {
    return std::strtol(str, endp, base);
}

unsigned long SDLCALL SDL_strtoul(const char* str, char** endp, int base) {
    return std::strtoul(str, endp, base);
}

Sint64 SDLCALL SDL_strtoll(const char* str, char** endp, int base) {
    return std::strtoll(str, endp, base);
}

Uint64 SDLCALL SDL_strtoull(const char* str, char** endp, int base) {
    return std::strtoull(str, endp, base);
}

double SDLCALL SDL_strtod(const char* str, char** endp) {
    return std::strtod(str, endp);
}

char* SDLCALL SDL_itoa(int value, char* str, int radix) {
    return formatSigned64(value, str, radix);
}

char* SDLCALL SDL_uitoa(unsigned int value, char* str, int radix) {
    return formatUnsigned64(value, str, radix);
}

char* SDLCALL SDL_ltoa(long value, char* str, int radix) {
    return formatSigned64(value, str, radix);
}

char* SDLCALL SDL_ultoa(unsigned long value, char* str, int radix) {
    return formatUnsigned64(value, str, radix);
}

char* SDLCALL SDL_lltoa(Sint64 value, char* str, int radix) {
    return formatSigned64(value, str, radix);
}

char* SDLCALL SDL_ulltoa(Uint64 value, char* str, int radix) {
    return formatUnsigned64(value, str, radix);
}

int SDLCALL SDL_snprintf(char* text, size_t maxlen, const char* fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    int rc = SDL_vsnprintf(text, maxlen, fmt, ap);
    va_end(ap);
    return rc;
}

int SDLCALL SDL_vsnprintf(char* text, size_t maxlen, const char* fmt, va_list ap) {
    return std::vsnprintf(text, maxlen, fmt, ap);
}

int SDLCALL SDL_sscanf(const char* text, const char* fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    int rc = SDL_vsscanf(text, fmt, ap);
    va_end(ap);
    return rc;
}

int SDLCALL SDL_vsscanf(const char* text, const char* fmt, va_list ap) {
    return std::vsscanf(text, fmt, ap);
}

int SDLCALL SDL_vasprintf(char** strp, const char* fmt, va_list ap) {
    if (!strp || !fmt) {
        return -1;
    }
    va_list apCopy;
    va_copy(apCopy, ap);
    int len = std::vsnprintf(nullptr, 0, fmt, apCopy);
    va_end(apCopy);
    if (len < 0) {
        *strp = nullptr;
        return -1;
    }
    char* buf = static_cast<char*>(SDL_malloc(static_cast<size_t>(len) + 1));
    if (!buf) {
        *strp = nullptr;
        return -1;
    }
    std::vsnprintf(buf, static_cast<size_t>(len) + 1, fmt, ap);
    *strp = buf;
    return len;
}

int SDLCALL SDL_asprintf(char** strp, const char* fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    int rc = SDL_vasprintf(strp, fmt, ap);
    va_end(ap);
    return rc;
}

int SDLCALL SDL_abs(int x) { return std::abs(x); }
double SDLCALL SDL_ceil(double x) { return std::ceil(x); }
float SDLCALL SDL_ceilf(float x) { return std::ceilf(x); }
double SDLCALL SDL_floor(double x) { return std::floor(x); }
float SDLCALL SDL_floorf(float x) { return std::floorf(x); }
double SDLCALL SDL_round(double x) { return std::round(x); }
float SDLCALL SDL_roundf(float x) { return std::roundf(x); }
double SDLCALL SDL_fabs(double x) { return std::fabs(x); }
float SDLCALL SDL_fabsf(float x) { return std::fabsf(x); }
double SDLCALL SDL_sqrt(double x) { return std::sqrt(x); }
float SDLCALL SDL_sqrtf(float x) { return std::sqrtf(x); }
double SDLCALL SDL_pow(double x, double y) { return std::pow(x, y); }
float SDLCALL SDL_powf(float x, float y) { return std::powf(x, y); }
double SDLCALL SDL_sin(double x) { return std::sin(x); }
float SDLCALL SDL_sinf(float x) { return std::sinf(x); }
double SDLCALL SDL_cos(double x) { return std::cos(x); }
float SDLCALL SDL_cosf(float x) { return std::cosf(x); }
double SDLCALL SDL_atan2(double y, double x) { return std::atan2(y, x); }
float SDLCALL SDL_atan2f(float y, float x) { return std::atan2f(y, x); }

// ── 斷言 ────────────────────────────────────────────────────────────────────

SDL_AssertState SDLCALL SDL_ReportAssertion(SDL_AssertData* data, const char* func, const char* file, int line) {
    if (!data) {
        return SDL_ASSERTION_IGNORE;
    }
    data->function = func;
    data->filename = file;
    data->linenum = line;
    data->trigger_count++;
    if (data->always_ignore) {
        return SDL_ASSERTION_IGNORE;
    }

    SDL_AssertionHandler handler = nullptr;
    void* userdata = nullptr;
    {
        std::lock_guard<std::mutex> lock(g_AssertMutex);
        handler = g_AssertionHandler;
        userdata = g_AssertionUserdata;
    }
    return handler ? handler(data, userdata) : SDL_ASSERTION_IGNORE;
}

void SDLCALL SDL_SetAssertionHandler(SDL_AssertionHandler handler, void* userdata) {
    std::lock_guard<std::mutex> lock(g_AssertMutex);
    g_AssertionHandler = handler ? handler : defaultAssertionHandler;
    g_AssertionUserdata = handler ? userdata : nullptr;
}

SDL_AssertionHandler SDLCALL SDL_GetDefaultAssertionHandler(void) {
    return defaultAssertionHandler;
}

SDL_AssertionHandler SDLCALL SDL_GetAssertionHandler(void** puserdata) {
    std::lock_guard<std::mutex> lock(g_AssertMutex);
    if (puserdata) {
        *puserdata = g_AssertionUserdata;
    }
    return g_AssertionHandler;
}

} // extern "C"
