#define _GNU_SOURCE
#include "Limelight-internal.h"
#if defined(__linux__)
#include <time.h>   // §PERF-1113：clock_gettime／CLOCK_MONOTONIC（PltWaitForConditionVariableTimed）
#endif
#if defined(__vita__)
#include <pthread.h>
#include <psp2/kernel/processmgr.h>
#endif

// The maximum amount of time before observing an interrupt
// in PltSleepMsInterruptible().
#define INTERRUPT_PERIOD_MS 50

struct thread_context {
    ThreadEntry entry;
    void* context;
    const char* name;
};

static int activeThreads = 0;
static int activeMutexes = 0;
static int activeEvents = 0;
static int activeCondVars = 0;

#if defined(LC_WINDOWS)

#pragma pack(push, 8)
typedef struct tagTHREADNAME_INFO
{
    DWORD dwType; // Must be 0x1000.
    LPCSTR szName; // Pointer to name (in user addr space).
    DWORD dwThreadID; // Thread ID (-1=caller thread).
    DWORD dwFlags; // Reserved for future use, must be zero.
} THREADNAME_INFO;
#pragma pack(pop)

typedef HRESULT (WINAPI *SetThreadDescription_t)(HANDLE, PCWSTR);

void setThreadNameWin32(const char* name) {
    SetThreadDescription_t setThreadDescriptionFunc;

    // This function is only supported on Windows 10 RS1 and later
    setThreadDescriptionFunc = (SetThreadDescription_t)GetProcAddress(GetModuleHandleA("kernel32.dll"), "SetThreadDescription");
    if (setThreadDescriptionFunc != NULL) {
        WCHAR nameW[16];
        size_t chars;

        mbstowcs_s(&chars, nameW, ARRAYSIZE(nameW), name, _TRUNCATE);
        setThreadDescriptionFunc(GetCurrentThread(), nameW);
    }

#ifdef _MSC_VER
    // This method works on legacy OSes and older tools not updated to use SetThreadDescription yet,
    // but it's only safe on MSVC with SEH
    if (IsDebuggerPresent()) {
        THREADNAME_INFO info;
        info.dwType = 0x1000;
        info.szName = name;
        info.dwThreadID = (DWORD)-1;
        info.dwFlags = 0;
        __try {
            RaiseException(0x406D1388, 0, sizeof(info) / sizeof(ULONG_PTR), (ULONG_PTR*)&info);
        }
        __except (EXCEPTION_EXECUTE_HANDLER) {
            // Nothing
        }
    }
#endif
}

DWORD WINAPI ThreadProc(LPVOID lpParameter) {
    struct thread_context* ctx = (struct thread_context*)lpParameter;
#elif defined(__WIIU__)
int ThreadProc(int argc, const char** argv) {
    struct thread_context* ctx = (struct thread_context*)argv;
#else
void* ThreadProc(void* context) {
    struct thread_context* ctx = (struct thread_context*)context;
#endif

#if defined(LC_WINDOWS)
    setThreadNameWin32(ctx->name);
#elif defined(__linux__) || defined(__FreeBSD__)
    pthread_setname_np(pthread_self(), ctx->name);
#elif defined(LC_DARWIN)
    pthread_setname_np(ctx->name);
#endif

    ctx->entry(ctx->context);

    free(ctx);

#if defined(LC_WINDOWS) || defined(__vita__) || defined(__WIIU__) || defined(__3DS__)
    return 0;
#else
    return NULL;
#endif
}

void PltSleepMs(int ms) {
#if defined(LC_WINDOWS)
    SleepEx(ms, FALSE);
#elif defined(__3DS__)
    s64 nsecs = ms * 1000000;
    svcSleepThread(nsecs);
#else
    useconds_t usecs = ms * 1000;
    usleep(usecs);
#endif
}

void PltSleepMsInterruptible(PLT_THREAD* thread, int ms) {
    while (ms > 0 && !PltIsThreadInterrupted(thread)) {
        int msToSleep = ms < INTERRUPT_PERIOD_MS ? ms : INTERRUPT_PERIOD_MS;
        PltSleepMs(msToSleep);
        ms -= msToSleep;
    }
}

int PltCreateMutex(PLT_MUTEX* mutex) {
#if defined(LC_WINDOWS)
    InitializeSRWLock(mutex);
#elif defined(__WIIU__)
    OSFastMutex_Init(mutex, "");
#elif defined(__3DS__)
    LightLock_Init(mutex);
#else
    int err = pthread_mutex_init(mutex, NULL);
    if (err != 0) {
        return err;
    }
#endif
    activeMutexes++;
    return 0;
}

void PltDeleteMutex(PLT_MUTEX* mutex) {
    LC_ASSERT(activeMutexes > 0);
    activeMutexes--;
#if defined(LC_WINDOWS)
    // No-op to destroy a SRWLOCK
#elif defined(__WIIU__) || defined(__3DS__)

#else
    pthread_mutex_destroy(mutex);
#endif
}

// §CTRL-LOCK-ONCE：行程期間只建一次、不刪的鎖（結束串流的瞬間別的執行緒可能還要上鎖）。
// 和 PltCreateMutex 相同，只是不算進 activeMutexes：debug 建置（LC_DEBUG）的 cleanupPlatform 會斷言它是 0，
// 算進去的話每一場結束都會在那裡中止。
int PltCreatePersistentMutex(PLT_MUTEX* mutex) {
    int err = PltCreateMutex(mutex);
    if (err == 0) {
        activeMutexes--;
    }
    return err;
}

void PltLockMutex(PLT_MUTEX* mutex) {
#if defined(LC_WINDOWS)
    AcquireSRWLockExclusive(mutex);
#elif defined(__WIIU__)
    OSFastMutex_Lock(mutex);
#elif defined(__3DS__)
    LightLock_Lock(mutex);
#else
    pthread_mutex_lock(mutex);
#endif
}

void PltUnlockMutex(PLT_MUTEX* mutex) {
#if defined(LC_WINDOWS)
    ReleaseSRWLockExclusive(mutex);
#elif defined(__WIIU__)
    OSFastMutex_Unlock(mutex);
#elif defined(__3DS__)
    LightLock_Unlock(mutex);
#else
    pthread_mutex_unlock(mutex);
#endif
}

void PltJoinThread(PLT_THREAD* thread) {
    LC_ASSERT(activeThreads > 0);
    activeThreads--;

#if defined(LC_WINDOWS)
    WaitForSingleObjectEx(thread->handle, INFINITE, FALSE);
    CloseHandle(thread->handle);
#elif defined(__WIIU__)
    OSJoinThread(&thread->thread, NULL);
#elif defined(__3DS__)
    threadJoin(thread->thread, U64_MAX);
    threadFree(thread->thread);
#else
    pthread_join(thread->thread, NULL);
#endif
}

void PltDetachThread(PLT_THREAD* thread) {
    LC_ASSERT(activeThreads > 0);
    activeThreads--;

#if defined(LC_WINDOWS)
    // According MSDN:
    // "Closing a thread handle does not terminate the associated thread or remove the thread object."
    CloseHandle(thread->handle);
#elif defined(__WIIU__)
    OSDetachThread(&thread->thread);
#elif defined(__3DS__)
    threadDetach(thread->thread);
#else
    pthread_detach(thread->thread);
#endif
}

bool PltIsThreadInterrupted(PLT_THREAD* thread) {
    return thread->cancelled;
}

void PltInterruptThread(PLT_THREAD* thread) {
    thread->cancelled = true;
}

#ifdef __WIIU__
static void thread_deallocator(OSThread *thread, void *stack) {
    free(stack);
}
#endif

int PltCreateThread(const char* name, ThreadEntry entry, void* context, PLT_THREAD* thread) {
    struct thread_context* ctx;

    ctx = (struct thread_context*)malloc(sizeof(*ctx));
    if (ctx == NULL) {
        return -1;
    }

    ctx->entry = entry;
    ctx->context = context;
    ctx->name = name;

    thread->cancelled = false;

#if defined(LC_WINDOWS)
    {
        thread->handle = CreateThread(NULL, 0, ThreadProc, ctx, 0, NULL);
        if (thread->handle == NULL) {
            free(ctx);
            return -1;
        }
    }
#elif defined(__WIIU__)
    memset(&thread->thread, 0, sizeof(thread->thread));

    // Allocate stack
    const int stack_size = 4 * 1024 * 1024;
    uint8_t* stack = (uint8_t*)memalign(16, stack_size);
    if (stack == NULL) {
        free(ctx);
        return -1;
    }

    // Create thread
    if (!OSCreateThread(&thread->thread,
                        ThreadProc,
                        0, (char*)ctx,
                        stack + stack_size, stack_size,
                        0x10, OS_THREAD_ATTRIB_AFFINITY_ANY))
    {
        free(ctx);
        free(stack);
        return -1;
    }

    OSSetThreadName(&thread->thread, name);
    OSSetThreadDeallocator(&thread->thread, thread_deallocator);
    OSResumeThread(&thread->thread);
#elif defined(__3DS__)
    {
        size_t stack_size = 0x40000;
        s32 priority = 0x30;
        svcGetThreadPriority(&priority, CUR_THREAD_HANDLE);
        thread->thread = threadCreate(ThreadProc,
                                    ctx,
                                    stack_size,
                                    priority,
                                    -1,
                                    false);
        if (thread->thread == NULL) {
            free(ctx);
            return -1;
        }
    }
#else
    {
        pthread_attr_t attr;

        pthread_attr_init(&attr);

#ifdef __vita__
        pthread_attr_setstacksize(&attr, 0x100000);
#endif

        ctx->name = name;

        int err = pthread_create(&thread->thread, &attr, ThreadProc, ctx);
        pthread_attr_destroy(&attr);
        if (err != 0) {
            free(ctx);
            return err;
        }
        
    }
#endif

    activeThreads++;

    return 0;
}

int PltCreateEvent(PLT_EVENT* event) {
#if defined(LC_WINDOWS)
    *event = CreateEventEx(NULL, NULL, CREATE_EVENT_MANUAL_RESET, EVENT_ALL_ACCESS);
    if (!*event) {
        return -1;
    }
#else
    // §REVIEW-1215 R079：pthread 的初始化失敗回的是正的錯誤碼，< 0 擋不住，改成 != 0
    if (PltCreateMutex(&event->mutex) != 0) {
        return -1;
    }
    if (PltCreateConditionVariable(&event->cond, &event->mutex) != 0) {
        PltDeleteMutex(&event->mutex);
        return -1;
    }
    event->signalled = false;
#endif
    activeEvents++;
    return 0;
}

void PltCloseEvent(PLT_EVENT* event) {
    LC_ASSERT(activeEvents > 0);
    activeEvents--;
#if defined(LC_WINDOWS)
    CloseHandle(*event);
#else
    PltDeleteConditionVariable(&event->cond);
    PltDeleteMutex(&event->mutex);
#endif
}

void PltSetEvent(PLT_EVENT* event) {
#if defined(LC_WINDOWS)
    SetEvent(*event);
#else
    PltLockMutex(&event->mutex);
    event->signalled = true;
    PltUnlockMutex(&event->mutex);
    PltSignalConditionVariable(&event->cond);
#endif
}

void PltClearEvent(PLT_EVENT* event) {
#if defined(LC_WINDOWS)
    ResetEvent(*event);
#else
    // §REVIEW-1103：signalled 由 PltSetEvent／PltWaitForEvent 在 mutex 內讀寫，這裡也要拿鎖（避免 data race UB）
    PltLockMutex(&event->mutex);
    event->signalled = false;
    PltUnlockMutex(&event->mutex);
#endif
}

void PltWaitForEvent(PLT_EVENT* event) {
#if defined(LC_WINDOWS)
    WaitForSingleObjectEx(*event, INFINITE, FALSE);
#else
    PltLockMutex(&event->mutex);
    while (!event->signalled) {
        PltWaitForConditionVariable(&event->cond, &event->mutex);
    }
    PltUnlockMutex(&event->mutex);
#endif
}

int PltCreateConditionVariable(PLT_COND* cond, PLT_MUTEX* mutex) {
#if defined(LC_WINDOWS)
    InitializeConditionVariable(cond);
#elif defined(__WIIU__)
    OSFastCond_Init(cond, "");
#elif defined(__3DS__)
    CondVar_Init(cond);
#elif defined(__linux__)
    {
        // §PERF-1113：Linux（含 Android）的條件變數改用 CLOCK_MONOTONIC 計時，給 PltWaitForConditionVariableTimed
        // 用——預設的 CLOCK_REALTIME 在系統時間被往回調時會讓帶逾時的等待卡很久。不帶逾時的等待不受影響。
        // （glibc／bionic 的 pthread_condattr_init 不會失敗；不做「失敗就用預設時鐘」的退路，那樣期限會對不上時鐘）
        // §REVIEW-1215 R079：回傳值原本都沒看、固定回 0。任何一步失敗就回錯誤碼（不算進 activeCondVars），
        // 呼叫端才不會拿沒初始化、或時鐘對不上的條件變數去等。
        pthread_condattr_t attr;
        int err = pthread_condattr_init(&attr);
        if (err != 0) {
            return err;
        }
        err = pthread_condattr_setclock(&attr, CLOCK_MONOTONIC);
        if (err == 0) {
            err = pthread_cond_init(cond, &attr);
        }
        pthread_condattr_destroy(&attr);
        if (err != 0) {
            return err;
        }
    }
#else
    {
        // §REVIEW-1215 R079：同上，初始化失敗要回報
        int err = pthread_cond_init(cond, NULL);
        if (err != 0) {
            return err;
        }
    }
#endif
    activeCondVars++;
    return 0;
}

void PltDeleteConditionVariable(PLT_COND* cond) {
    LC_ASSERT(activeCondVars > 0);
    activeCondVars--;
#if defined(LC_WINDOWS)
    // No-op to delete a CONDITION_VARIABLE
#elif defined(__WIIU__)
    // No-op to delete an OSFastCondition
#elif defined(__3DS__)
    // No-op to delete CondVar
#else
    pthread_cond_destroy(cond);
#endif
}

// §CTRL-LOCK-ONCE：配 PltCreatePersistentMutex 的條件變數，同樣不算進 activeCondVars
int PltCreatePersistentConditionVariable(PLT_COND* cond, PLT_MUTEX* mutex) {
    int err = PltCreateConditionVariable(cond, mutex);
    if (err == 0) {
        activeCondVars--;
    }
    return err;
}

void PltSignalConditionVariable(PLT_COND* cond) {
#if defined(LC_WINDOWS)
    WakeConditionVariable(cond);
#elif defined(__WIIU__)
    OSFastCond_Signal(cond);
#elif defined(__3DS__)
    CondVar_Signal(cond);
#else
    pthread_cond_signal(cond);
#endif
}

void PltWaitForConditionVariable(PLT_COND* cond, PLT_MUTEX* mutex) {
#if defined(LC_WINDOWS)
    SleepConditionVariableSRW(cond, mutex, INFINITE, 0);
#elif defined(__WIIU__)
    OSFastCond_Wait(cond, mutex);
#elif defined(__3DS__)
    CondVar_Wait(cond, mutex);
#else
    pthread_cond_wait(cond, mutex);
#endif
}

// §PERF-1113：帶逾時的條件變數等待（給 VrSend 執行緒用，取代固定 2 ms 的輪詢）。
// 被喚醒回傳 true、逾時回傳 false；和一般條件變數一樣可能假喚醒，呼叫端要自己重新檢查條件。
// 沒有對應 API 的平台退回「放鎖、短睡、拿鎖」，行為等同原本的輪詢。
bool PltWaitForConditionVariableTimed(PLT_COND* cond, PLT_MUTEX* mutex, int timeoutMs) {
    if (timeoutMs < 0) {
        timeoutMs = 0;
    }
#if defined(LC_WINDOWS)
    return SleepConditionVariableSRW(cond, mutex, (DWORD)timeoutMs, 0) != 0;
#elif defined(__linux__)
    {
        // 條件變數在 PltCreateConditionVariable 設成 CLOCK_MONOTONIC，這裡要用同一個時鐘算期限
        struct timespec ts;
        if (clock_gettime(CLOCK_MONOTONIC, &ts) != 0) {
            PltUnlockMutex(mutex);
            PltSleepMs(timeoutMs < 2 ? timeoutMs : 2);
            PltLockMutex(mutex);
            return false;
        }
        ts.tv_sec += timeoutMs / 1000;
        ts.tv_nsec += (long)(timeoutMs % 1000) * 1000000L;
        if (ts.tv_nsec >= 1000000000L) {
            ts.tv_sec += 1;
            ts.tv_nsec -= 1000000000L;
        }
        return pthread_cond_timedwait(cond, mutex, &ts) == 0;
    }
#elif defined(LC_DARWIN)
    {
        // Darwin 沒有 pthread_condattr_setclock；用相對時間的版本，不受系統時間調整影響
        struct timespec rel;
        rel.tv_sec = timeoutMs / 1000;
        rel.tv_nsec = (long)(timeoutMs % 1000) * 1000000L;
        return pthread_cond_timedwait_relative_np(cond, mutex, &rel) == 0;
    }
#else
    PltUnlockMutex(mutex);
    PltSleepMs(timeoutMs < 2 ? timeoutMs : 2);
    PltLockMutex(mutex);
    return false;
#endif
}

//// Begin timing functions

// These functions return a number of microseconds or milliseconds since an opaque start time.

static bool ticks_started = false;

#if defined(LC_WINDOWS)

static LARGE_INTEGER start_ticks;
static LARGE_INTEGER ticks_per_second;

void PltTicksInit(void) {
    if (ticks_started) {
        return;
    }
    // §REVIEW-1215 R079：先把起點填好才設旗標（各平台的 PltTicksInit 都一樣）。原本先設旗標，另一條執行緒
    // 可能在起點還沒寫入時就拿去算。兩條執行緒同時第一次呼叫仍可能各填一次起點（差幾微秒）；要完全排除得用
    // 一次性初始化，而 initializePlatform 在任何執行緒起來之前就會呼叫這裡，實際上只有 app 提早呼叫
    // LiGetMillis 才碰得到，不值得為它引進各平台的 once 機制。
    QueryPerformanceFrequency(&ticks_per_second);
    QueryPerformanceCounter(&start_ticks);
    ticks_started = true;
}

uint64_t PltGetMicroseconds(void) {
    if (!ticks_started) {
        PltTicksInit();
    }
    LARGE_INTEGER now;
    QueryPerformanceCounter(&now);
    if (ticks_per_second.QuadPart <= 0) {
        return 0;
    }
    uint64_t delta = (uint64_t)(now.QuadPart > start_ticks.QuadPart ? (now.QuadPart - start_ticks.QuadPart) : 0);
    uint64_t freq = (uint64_t)ticks_per_second.QuadPart;
    return (delta / freq) * 1000000ULL + ((delta % freq) * 1000000ULL) / freq;
}

#elif defined(LC_DARWIN)

static uint64_t start_ns;

void PltTicksInit(void) {
    if (ticks_started) {
        return;
    }
    start_ns = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
    ticks_started = true;  // §REVIEW-1215 R079：起點填好才設旗標
}

uint64_t PltGetMicroseconds(void) {
    if (!ticks_started) {
        PltTicksInit();
    }
    const uint64_t now_ns = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
    return (now_ns - start_ns) / 1000;
}

#elif defined(__vita__)

static uint64_t start;

void PltTicksInit(void) {
    if (ticks_started) {
        return;
    }
    start = sceKernelGetProcessTimeWide();
    ticks_started = true;  // §REVIEW-1215 R079：起點填好才設旗標
}

uint64_t PltGetMicroseconds(void) {
    if (!ticks_started) {
        PltTicksInit();
    }
    uint64_t now = sceKernelGetProcessTimeWide();
    return (uint64_t)(now - start);
}

#elif defined(__3DS__)

static uint64_t start;

void PltTicksInit(void) {
    if (ticks_started) {
        return;
    }
    start = svcGetSystemTick();
    ticks_started = true;  // §REVIEW-1215 R079：起點填好才設旗標
}

uint64_t PltGetMicroseconds(void) {
    if (!ticks_started) {
        PltTicksInit();
    }
    uint64_t elapsed = svcGetSystemTick() - start;
    return elapsed * 1000 / CPU_TICKS_PER_MSEC;
}

#else

/* Use CLOCK_MONOTONIC_RAW, if available, which is not subject to adjustment by NTP */
#ifdef HAVE_CLOCK_GETTIME
static struct timespec start_ts;
# ifdef CLOCK_MONOTONIC_RAW
#  define PLT_MONOTONIC_CLOCK CLOCK_MONOTONIC_RAW
# else
#  define PLT_MONOTONIC_CLOCK CLOCK_MONOTONIC
# endif
#endif

static bool has_monotonic_time = false;
static struct timeval start_tv;

void PltTicksInit(void) {
    if (ticks_started) {
        return;
    }
#ifdef HAVE_CLOCK_GETTIME
    if (clock_gettime(PLT_MONOTONIC_CLOCK, &start_ts) == 0) {
        has_monotonic_time = true;
    } else
#endif
    {
        gettimeofday(&start_tv, NULL);
    }
    ticks_started = true;  // §REVIEW-1215 R079：起點填好才設旗標
}

uint64_t PltGetMicroseconds(void) {
    if (!ticks_started) {
        PltTicksInit();
    }

    if (has_monotonic_time) {
#ifdef HAVE_CLOCK_GETTIME
        struct timespec now;
        clock_gettime(PLT_MONOTONIC_CLOCK, &now);
        return (uint64_t)(((int64_t)(now.tv_sec - start_ts.tv_sec) * 1000000) + ((now.tv_nsec - start_ts.tv_nsec) / 1000));
#else
        LC_ASSERT(false);
        return 0;
#endif
    } else {
        struct timeval now;
        gettimeofday(&now, NULL);
        return (uint64_t)(((int64_t)(now.tv_sec - start_tv.tv_sec) * 1000000) + (now.tv_usec - start_tv.tv_usec));
    }
}

#endif

uint64_t PltGetMillis(void) {
    return PltGetMicroseconds() / 1000;
}

//// End timing functions

bool PltSafeStrcpy(char* dest, size_t dest_size, const char* src) {
    LC_ASSERT(dest_size > 0);

#ifdef LC_DEBUG
    // In debug builds, do the same little trick that MSVC
    // does to ensure the entire buffer is writable.
    memset(dest, 0xFE, dest_size);
#endif

#ifdef _MSC_VER
    // strncpy_s() with _TRUNCATE does what we need for MSVC.
    // We use this rather than strcpy_s() because we don't want
    // the invalid parameter handler invoked upon failure.
    if (strncpy_s(dest, dest_size, src, _TRUNCATE) != 0) {
        LC_ASSERT(false);
        dest[0] = 0;
        return false;
    }
#else
    // Check length of the source and destination strings before
    // the strcpy() call. Set destination to an empty string if
    // the source string doesn't fit in the destination.
    if (strlen(src) >= dest_size) {
        LC_ASSERT(false);
        dest[0] = 0;
        return false;
    }

    strcpy(dest, src);
#endif

    return true;
}

int initializePlatform(void) {
    int err;

    PltTicksInit();

    err = initializePlatformSockets();
    if (err != 0) {
        return err;
    }

    err = enet_initialize();
    if (err != 0) {
        return err;
    }

    enterLowLatencyMode();

    return 0;
}

void cleanupPlatform(void) {
    exitLowLatencyMode();

    cleanupPlatformSockets();

    enet_deinitialize();

    LC_ASSERT(activeThreads == 0);
    LC_ASSERT(activeMutexes == 0);
    LC_ASSERT(activeEvents == 0);
    LC_ASSERT(activeCondVars == 0);
}
