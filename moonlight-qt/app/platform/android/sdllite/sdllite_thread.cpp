#include <SDL.h>

#include <atomic>
#include <cerrno>
#include <cstring>
#include <ctime>
#include <mutex>
#include <pthread.h>
#include <string>
#include <sys/resource.h>
#include <unordered_map>

struct SDL_mutex {
    pthread_mutex_t handle;
};

struct SDL_cond {
    pthread_cond_t handle;
};

struct SDL_semaphore {
    pthread_mutex_t mutex;
    pthread_cond_t cond;
    Uint32 count;
};

struct SDL_Thread {
    pthread_t handle;
    SDL_ThreadFunction fn;
    void* data;
    std::string name;
    int status;
    // §REVIEW-1215 R054：detached／finished 以 stateMutex 保護，確保 detach 與執行緒結束恰好一方 delete
    std::mutex stateMutex;
    bool detached = false;
    bool finished = false;
};

namespace {

void* threadEntry(void* arg) {
    auto* thread = static_cast<SDL_Thread*>(arg);
    if (!thread->name.empty()) {
        // pthread_setname_np 在 Android 上限 16 位元組（含 '\0'）
        char shortName[16];
        std::strncpy(shortName, thread->name.c_str(), sizeof(shortName) - 1);
        shortName[sizeof(shortName) - 1] = '\0';
        pthread_setname_np(pthread_self(), shortName);
    }
    const int rc = thread->fn ? thread->fn(thread->data) : 0;
    bool deleteThread = false;
    {
        std::lock_guard<std::mutex> lock(thread->stateMutex);
        thread->status = rc;
        thread->finished = true;
        deleteThread = thread->detached;
    }
    if (deleteThread) {
        delete thread;
    }
    return nullptr;
}

void computeMonotonicDeadline(Uint32 ms, struct timespec* out) {
    clock_gettime(CLOCK_MONOTONIC, out);
    out->tv_sec += static_cast<time_t>(ms / 1000u);
    out->tv_nsec += static_cast<long>(ms % 1000u) * 1000000L;
    if (out->tv_nsec >= 1000000000L) {
        out->tv_sec += 1;
        out->tv_nsec -= 1000000000L;
    }
}

// ── TLS 狀態與 destructor（§REVIEW-1215 R054）────────────────────────────────
struct TlsEntry {
    void* value = nullptr;
    SDL_TLSDestructorCallback destructor = nullptr;
};

struct TlsThreadState {
    std::unordered_map<SDL_TLSID, TlsEntry> entries;
};

pthread_key_t g_TlsStateKey;
pthread_once_t g_TlsStateKeyOnce = PTHREAD_ONCE_INIT;
bool g_TlsStateKeyReady = false;
std::atomic<SDL_TLSID> g_NextTlsId{1};

void runTlsCleanup(TlsThreadState& state) {
    // 依 pthread key 慣例重複執行直到沒有 destructor 再塞新值（最多 32 輪）
    for (int iteration = 0; iteration < 32; ++iteration) {
        if (state.entries.empty()) {
            return;
        }
        std::unordered_map<SDL_TLSID, TlsEntry> pending;
        pending.swap(state.entries);
        bool called = false;
        for (auto& kv : pending) {
            if (kv.second.value != nullptr && kv.second.destructor != nullptr) {
                SDL_TLSDestructorCallback dtor = kv.second.destructor;
                void* value = kv.second.value;
                dtor(value);
                called = true;
            }
        }
        if (!called) {
            return;
        }
    }
}

void tlsStateDestructor(void* ptr) {
    auto* state = static_cast<TlsThreadState*>(ptr);
    pthread_setspecific(g_TlsStateKey, nullptr);
    runTlsCleanup(*state);
    delete state;
}

void initTlsStateKey() {
    if (pthread_key_create(&g_TlsStateKey, tlsStateDestructor) == 0) {
        g_TlsStateKeyReady = true;
    }
}

TlsThreadState* getTlsState(bool create) {
    pthread_once(&g_TlsStateKeyOnce, initTlsStateKey);
    if (!g_TlsStateKeyReady) {
        return nullptr;
    }
    auto* state = static_cast<TlsThreadState*>(pthread_getspecific(g_TlsStateKey));
    if (!state && create) {
        state = new TlsThreadState();
        if (pthread_setspecific(g_TlsStateKey, state) != 0) {
            delete state;
            return nullptr;
        }
    }
    return state;
}

} // namespace

extern "C" {

// ── Mutex ───────────────────────────────────────────────────────────────────

SDL_mutex* SDLCALL SDL_CreateMutex(void) {
    auto* mutex = new SDL_mutex();
    pthread_mutexattr_t attr;
    pthread_mutexattr_init(&attr);
    // SDL mutex 規範要求支援同一執行緒重入鎖定
    pthread_mutexattr_settype(&attr, PTHREAD_MUTEX_RECURSIVE);
    const int rc = pthread_mutex_init(&mutex->handle, &attr);
    pthread_mutexattr_destroy(&attr);
    if (rc != 0) {
        delete mutex;
        SDL_SetError("pthread_mutex_init failed: %d", rc);
        return nullptr;
    }
    return mutex;
}

int SDLCALL SDL_LockMutex(SDL_mutex* mutex) {
    if (!mutex) {
        return SDL_InvalidParamError("mutex");
    }
    const int rc = pthread_mutex_lock(&mutex->handle);
    if (rc != 0) {
        return SDL_SetError("pthread_mutex_lock failed: %d", rc);
    }
    return 0;
}

int SDLCALL SDL_TryLockMutex(SDL_mutex* mutex) {
    if (!mutex) {
        return SDL_InvalidParamError("mutex");
    }
    const int rc = pthread_mutex_trylock(&mutex->handle);
    if (rc == 0) {
        return 0;
    }
    if (rc == EBUSY) {
        return SDL_MUTEX_TIMEDOUT;
    }
    return SDL_SetError("pthread_mutex_trylock failed: %d", rc);
}

int SDLCALL SDL_UnlockMutex(SDL_mutex* mutex) {
    if (!mutex) {
        return SDL_InvalidParamError("mutex");
    }
    const int rc = pthread_mutex_unlock(&mutex->handle);
    if (rc != 0) {
        return SDL_SetError("pthread_mutex_unlock failed: %d", rc);
    }
    return 0;
}

void SDLCALL SDL_DestroyMutex(SDL_mutex* mutex) {
    if (mutex) {
        pthread_mutex_destroy(&mutex->handle);
        delete mutex;
    }
}

// ── Condition Variable ──────────────────────────────────────────────────────

SDL_cond* SDLCALL SDL_CreateCond(void) {
    auto* cond = new SDL_cond();
    pthread_condattr_t attr;
    pthread_condattr_init(&attr);
    pthread_condattr_setclock(&attr, CLOCK_MONOTONIC);
    const int rc = pthread_cond_init(&cond->handle, &attr);
    pthread_condattr_destroy(&attr);
    if (rc != 0) {
        delete cond;
        SDL_SetError("pthread_cond_init failed: %d", rc);
        return nullptr;
    }
    return cond;
}

void SDLCALL SDL_DestroyCond(SDL_cond* cond) {
    if (cond) {
        pthread_cond_destroy(&cond->handle);
        delete cond;
    }
}

int SDLCALL SDL_CondSignal(SDL_cond* cond) {
    if (!cond) {
        return SDL_InvalidParamError("cond");
    }
    const int rc = pthread_cond_signal(&cond->handle);
    return rc == 0 ? 0 : SDL_SetError("pthread_cond_signal failed: %d", rc);
}

int SDLCALL SDL_CondBroadcast(SDL_cond* cond) {
    if (!cond) {
        return SDL_InvalidParamError("cond");
    }
    const int rc = pthread_cond_broadcast(&cond->handle);
    return rc == 0 ? 0 : SDL_SetError("pthread_cond_broadcast failed: %d", rc);
}

int SDLCALL SDL_CondWait(SDL_cond* cond, SDL_mutex* mutex) {
    if (!cond || !mutex) {
        return SDL_InvalidParamError("cond/mutex");
    }
    const int rc = pthread_cond_wait(&cond->handle, &mutex->handle);
    return rc == 0 ? 0 : SDL_SetError("pthread_cond_wait failed: %d", rc);
}

int SDLCALL SDL_CondWaitTimeout(SDL_cond* cond, SDL_mutex* mutex, Uint32 ms) {
    if (!cond || !mutex) {
        return SDL_InvalidParamError("cond/mutex");
    }
    if (ms == SDL_MUTEX_MAXWAIT) {
        return SDL_CondWait(cond, mutex);
    }
    struct timespec ts;
    computeMonotonicDeadline(ms, &ts);
    const int rc = pthread_cond_timedwait(&cond->handle, &mutex->handle, &ts);
    if (rc == 0) {
        return 0;
    }
    if (rc == ETIMEDOUT) {
        return SDL_MUTEX_TIMEDOUT;
    }
    return SDL_SetError("pthread_cond_timedwait failed: %d", rc);
}

// ── Semaphore ───────────────────────────────────────────────────────────────

SDL_sem* SDLCALL SDL_CreateSemaphore(Uint32 initial_value) {
    auto* sem = new SDL_semaphore();
    sem->count = initial_value;
    if (pthread_mutex_init(&sem->mutex, nullptr) != 0) {
        delete sem;
        SDL_SetError("pthread_mutex_init failed");
        return nullptr;
    }
    pthread_condattr_t attr;
    pthread_condattr_init(&attr);
    pthread_condattr_setclock(&attr, CLOCK_MONOTONIC);
    const int rc = pthread_cond_init(&sem->cond, &attr);
    pthread_condattr_destroy(&attr);
    if (rc != 0) {
        pthread_mutex_destroy(&sem->mutex);
        delete sem;
        SDL_SetError("pthread_cond_init failed: %d", rc);
        return nullptr;
    }
    return sem;
}

void SDLCALL SDL_DestroySemaphore(SDL_sem* sem) {
    if (sem) {
        pthread_cond_destroy(&sem->cond);
        pthread_mutex_destroy(&sem->mutex);
        delete sem;
    }
}

int SDLCALL SDL_SemWait(SDL_sem* sem) {
    return SDL_SemWaitTimeout(sem, SDL_MUTEX_MAXWAIT);
}

int SDLCALL SDL_SemTryWait(SDL_sem* sem) {
    if (!sem) {
        return SDL_InvalidParamError("sem");
    }
    pthread_mutex_lock(&sem->mutex);
    int retval = SDL_MUTEX_TIMEDOUT;
    if (sem->count > 0) {
        sem->count--;
        retval = 0;
    }
    pthread_mutex_unlock(&sem->mutex);
    return retval;
}

int SDLCALL SDL_SemWaitTimeout(SDL_sem* sem, Uint32 timeout) {
    if (!sem) {
        return SDL_InvalidParamError("sem");
    }
    pthread_mutex_lock(&sem->mutex);
    int retval = 0;
    if (timeout == 0) {
        if (sem->count > 0) {
            sem->count--;
        } else {
            retval = SDL_MUTEX_TIMEDOUT;
        }
        pthread_mutex_unlock(&sem->mutex);
        return retval;
    }

    if (timeout == SDL_MUTEX_MAXWAIT) {
        while (sem->count == 0) {
            const int rc = pthread_cond_wait(&sem->cond, &sem->mutex);
            if (rc != 0) {
                pthread_mutex_unlock(&sem->mutex);
                return SDL_SetError("pthread_cond_wait failed: %d", rc);
            }
        }
        sem->count--;
        pthread_mutex_unlock(&sem->mutex);
        return 0;
    }

    struct timespec ts;
    computeMonotonicDeadline(timeout, &ts);
    while (sem->count == 0) {
        const int rc = pthread_cond_timedwait(&sem->cond, &sem->mutex, &ts);
        if (rc == ETIMEDOUT) {
            pthread_mutex_unlock(&sem->mutex);
            return SDL_MUTEX_TIMEDOUT;
        }
        if (rc != 0 && rc != EINTR) {
            pthread_mutex_unlock(&sem->mutex);
            return SDL_SetError("pthread_cond_timedwait failed: %d", rc);
        }
    }
    sem->count--;
    pthread_mutex_unlock(&sem->mutex);
    return 0;
}

int SDLCALL SDL_SemPost(SDL_sem* sem) {
    if (!sem) {
        return SDL_InvalidParamError("sem");
    }
    pthread_mutex_lock(&sem->mutex);
    sem->count++;
    pthread_cond_signal(&sem->cond);
    pthread_mutex_unlock(&sem->mutex);
    return 0;
}

Uint32 SDLCALL SDL_SemValue(SDL_sem* sem) {
    if (!sem) {
        return 0;
    }
    pthread_mutex_lock(&sem->mutex);
    const Uint32 val = sem->count;
    pthread_mutex_unlock(&sem->mutex);
    return val;
}

// ── Thread ──────────────────────────────────────────────────────────────────

SDL_Thread* SDLCALL SDL_CreateThreadWithStackSize(SDL_ThreadFunction fn, const char* name,
                                                  const size_t stacksize, void* data) {
    if (!fn) {
        SDL_InvalidParamError("fn");
        return nullptr;
    }
    auto* thread = new SDL_Thread();
    thread->fn = fn;
    thread->data = data;
    thread->name = name ? name : "";
    thread->status = 0;
    thread->detached = false;
    thread->finished = false;

    pthread_attr_t attr;
    pthread_attr_init(&attr);
    if (stacksize > 0) {
        pthread_attr_setstacksize(&attr, stacksize);
    }
    const int rc = pthread_create(&thread->handle, &attr, threadEntry, thread);
    pthread_attr_destroy(&attr);
    if (rc != 0) {
        delete thread;
        SDL_SetError("pthread_create failed: %d", rc);
        return nullptr;
    }
    return thread;
}

SDL_Thread* SDLCALL SDL_CreateThread(SDL_ThreadFunction fn, const char* name, void* data) {
    return SDL_CreateThreadWithStackSize(fn, name, 0, data);
}

const char* SDLCALL SDL_GetThreadName(SDL_Thread* thread) {
    return (thread && !thread->name.empty()) ? thread->name.c_str() : nullptr;
}

SDL_threadID SDLCALL SDL_ThreadID(void) {
    return static_cast<SDL_threadID>(pthread_self());
}

SDL_threadID SDLCALL SDL_GetThreadID(SDL_Thread* thread) {
    return thread ? static_cast<SDL_threadID>(thread->handle) : SDL_ThreadID();
}

int SDLCALL SDL_SetThreadPriority(SDL_ThreadPriority priority) {
    int niceVal = 0;
    switch (priority) {
    case SDL_THREAD_PRIORITY_LOW:           niceVal = 10; break;
    case SDL_THREAD_PRIORITY_NORMAL:        niceVal = 0;  break;
    case SDL_THREAD_PRIORITY_HIGH:          niceVal = -10; break;
    case SDL_THREAD_PRIORITY_TIME_CRITICAL: niceVal = -19; break;
    }
    if (setpriority(PRIO_PROCESS, 0, niceVal) != 0) {
        return SDL_SetError("setpriority failed: %d", errno);
    }
    return 0;
}

void SDLCALL SDL_WaitThread(SDL_Thread* thread, int* status) {
    if (!thread) {
        return;
    }
    pthread_join(thread->handle, nullptr);
    if (status) {
        *status = thread->status;
    }
    delete thread;
}

void SDLCALL SDL_DetachThread(SDL_Thread* thread) {
    if (!thread) {
        return;
    }
    // §REVIEW-1215 R054：先記錄 handle 並在鎖內協調所有權；執行緒已結束（finished）由這裡 delete，
    // 否則交執行緒自己的 threadEntry 在回呼結束後 delete，避免資料競爭與洩漏。
    const pthread_t h = thread->handle;
    bool deleteNow = false;
    {
        std::lock_guard<std::mutex> lock(thread->stateMutex);
        thread->detached = true;
        deleteNow = thread->finished;
    }
    pthread_detach(h);
    if (deleteNow) {
        delete thread;
    }
}

SDL_TLSID SDLCALL SDL_TLSCreate(void) {
    SDL_TLSID id = g_NextTlsId.fetch_add(1, std::memory_order_relaxed);
    if (id == 0) {
        id = g_NextTlsId.fetch_add(1, std::memory_order_relaxed);
    }
    return id;
}

void* SDLCALL SDL_TLSGet(SDL_TLSID id) {
    if (id == 0) {
        return nullptr;
    }
    TlsThreadState* state = getTlsState(false);
    if (!state) {
        return nullptr;
    }
    auto it = state->entries.find(id);
    if (it == state->entries.end() || it->second.value == nullptr) {
        return nullptr;
    }
    return it->second.value;
}

int SDLCALL SDL_TLSSet(SDL_TLSID id, const void* value, SDL_TLSDestructorCallback destructor) {
    if (id == 0) {
        return SDL_InvalidParamError("id");
    }
    TlsThreadState* state = getTlsState(true);
    if (!state) {
        return SDL_SetError("Unable to allocate TLS state");
    }
    if (value == nullptr) {
        state->entries.erase(id);
        return 0;
    }
    TlsEntry entry;
    entry.value = const_cast<void*>(value);
    entry.destructor = destructor;
    state->entries[id] = entry;
    return 0;
}

void SDLCALL SDL_TLSCleanup(void) {
    if (TlsThreadState* state = getTlsState(false)) {
        runTlsCleanup(*state);
    }
}

// ── Atomic ──────────────────────────────────────────────────────────────────

SDL_bool SDLCALL SDL_AtomicTryLock(SDL_SpinLock* lock) {
    if (!lock) {
        return SDL_FALSE;
    }
    return __atomic_exchange_n(lock, 1, __ATOMIC_ACQUIRE) == 0 ? SDL_TRUE : SDL_FALSE;
}

void SDLCALL SDL_AtomicLock(SDL_SpinLock* lock) {
    if (!lock) {
        return;
    }
    while (SDL_AtomicTryLock(lock) == SDL_FALSE) {
        SDL_CPUPauseInstruction();
    }
}

void SDLCALL SDL_AtomicUnlock(SDL_SpinLock* lock) {
    if (lock) {
        __atomic_store_n(lock, 0, __ATOMIC_RELEASE);
    }
}

void SDLCALL SDL_MemoryBarrierReleaseFunction(void) {
    __atomic_thread_fence(__ATOMIC_RELEASE);
}

void SDLCALL SDL_MemoryBarrierAcquireFunction(void) {
    __atomic_thread_fence(__ATOMIC_ACQUIRE);
}

SDL_bool SDLCALL SDL_AtomicCAS(SDL_atomic_t* a, int oldval, int newval) {
    int expected = oldval;
    return __atomic_compare_exchange_n(&a->value, &expected, newval, false, __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST)
               ? SDL_TRUE
               : SDL_FALSE;
}

int SDLCALL SDL_AtomicSet(SDL_atomic_t* a, int v) {
    return __atomic_exchange_n(&a->value, v, __ATOMIC_SEQ_CST);
}

int SDLCALL SDL_AtomicGet(SDL_atomic_t* a) {
    return __atomic_load_n(&a->value, __ATOMIC_SEQ_CST);
}

int SDLCALL SDL_AtomicAdd(SDL_atomic_t* a, int v) {
    return __atomic_fetch_add(&a->value, v, __ATOMIC_SEQ_CST);
}

SDL_bool SDLCALL SDL_AtomicCASPtr(void** a, void* oldval, void* newval) {
    void* expected = oldval;
    return __atomic_compare_exchange_n(a, &expected, newval, false, __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST)
               ? SDL_TRUE
               : SDL_FALSE;
}

void* SDLCALL SDL_AtomicSetPtr(void** a, void* v) {
    return __atomic_exchange_n(a, v, __ATOMIC_SEQ_CST);
}

void* SDLCALL SDL_AtomicGetPtr(void** a) {
    return __atomic_load_n(a, __ATOMIC_SEQ_CST);
}

} // extern "C"
