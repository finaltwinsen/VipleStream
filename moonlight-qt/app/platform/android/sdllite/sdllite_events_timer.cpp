#include <SDL.h>

#include <algorithm>
#include <atomic>
#include <cerrno>
#include <chrono>
#include <condition_variable>
#include <ctime>
#include <deque>
#include <mutex>
#include <thread>
#include <vector>

namespace {

using SteadyClock = std::chrono::steady_clock;

std::mutex g_TicksMutex;
bool g_TicksStarted = false;
SteadyClock::time_point g_TicksStart;

void ensureTicksStarted() {
    std::lock_guard<std::mutex> lock(g_TicksMutex);
    if (!g_TicksStarted) {
        g_TicksStart = SteadyClock::now();
        g_TicksStarted = true;
    }
}

// ── 事件佇列與過濾／監聽 ────────────────────────────────────────────────────

struct EventWatch {
    SDL_EventFilter fn = nullptr;
    void* userdata = nullptr;
};

constexpr size_t kMaxEventQueueSize = 65535;
std::mutex g_EventMutex;
std::condition_variable g_EventCv;
std::deque<SDL_Event> g_EventQueue;
SDL_EventFilter g_EventFilter = nullptr;
void* g_EventFilterUserdata = nullptr;
std::vector<EventWatch> g_EventWatches;
std::atomic<Uint32> g_NextUserEvent{SDL_USEREVENT};
std::vector<Uint32> g_DisabledEvents;

bool isEventDisabledLocked(Uint32 type) {
    return std::find(g_DisabledEvents.begin(), g_DisabledEvents.end(), type) != g_DisabledEvents.end();
}

int peepEventsInternal(SDL_Event* events, int numevents, SDL_eventaction action, Uint32 minType, Uint32 maxType) {
    if (numevents < 0) {
        return SDL_InvalidParamError("numevents");
    }

    std::lock_guard<std::mutex> lock(g_EventMutex);
    if (action == SDL_ADDEVENT) {
        if (!events && numevents > 0) {
            return SDL_InvalidParamError("events");
        }
        int added = 0;
        for (int i = 0; i < numevents; ++i) {
            if (g_EventQueue.size() >= kMaxEventQueueSize) {
                break;
            }
            SDL_Event ev = events[i];
            if (ev.common.timestamp == 0) {
                ev.common.timestamp = SDL_GetTicks();
            }
            g_EventQueue.push_back(ev);
            ++added;
        }
        if (added > 0) {
            g_EventCv.notify_all();
        }
        return added;
    }

    // §REVIEW-1215 R054：不修——events == NULL 時照 SDL 的契約數完全部符合的事件、不受 numevents 限制
    // （SDL_QuitRequested 就是 SDL_PeepEvents(NULL, 0, SDL_PEEKEVENT, …) > 0）；改成 numevents <= 0 一律回 0 會讓它永遠是 false
    int count = 0;
    for (auto it = g_EventQueue.begin(); it != g_EventQueue.end();) {
        if (it->type >= minType && it->type <= maxType) {
            if (events && count < numevents) {
                events[count] = *it;
            }
            ++count;
            if (action == SDL_GETEVENT) {
                it = g_EventQueue.erase(it);
                if (events && count >= numevents) {
                    break;
                }
                continue;
            }
            if (events && count >= numevents) {
                break;
            }
        }
        ++it;
    }
    return count;
}

// ── 背景計時器（SDL_AddTimer / SDL_RemoveTimer） ────────────────────────────

struct TimerEntry {
    SDL_TimerID id = 0;
    Uint32 intervalMs = 0;
    SDL_TimerCallback callback = nullptr;
    void* param = nullptr;
    SteadyClock::time_point nextFire;
    bool cancelled = false;
};

std::mutex g_TimerMutex;
std::condition_variable g_TimerCv;
std::vector<TimerEntry> g_Timers;
SDL_TimerID g_NextTimerId = 1;
bool g_TimerThreadRunning = false;
bool g_TimerStop = false;
std::thread g_TimerThread;

void timerThreadLoop() {
    std::unique_lock<std::mutex> lock(g_TimerMutex);
    while (!g_TimerStop) {
        // 移除已取消的項目
        g_Timers.erase(std::remove_if(g_Timers.begin(), g_Timers.end(),
                                      [](const TimerEntry& t) { return t.cancelled; }),
                       g_Timers.end());

        if (g_Timers.empty()) {
            g_TimerCv.wait(lock, []() { return g_TimerStop || !g_Timers.empty(); });
            continue;
        }

        // 找出最早到期的計時器
        auto earliestIt = std::min_element(g_Timers.begin(), g_Timers.end(),
                                           [](const TimerEntry& a, const TimerEntry& b) {
                                               return a.nextFire < b.nextFire;
                                           });
        const auto now = SteadyClock::now();
        if (earliestIt->nextFire > now) {
            // §REVIEW-1215 R054：wait_until 期間鎖會放開，SDL_AddTimer／resetEventsAndTimers 可能使
            // g_Timers 重新配置或 clear，不能把 vector 元素的參考交給 wait_until。
            const auto fireAt = earliestIt->nextFire;
            g_TimerCv.wait_until(lock, fireAt);
            continue;
        }

        const SDL_TimerID id = earliestIt->id;
        const Uint32 intervalMs = earliestIt->intervalMs;
        const SDL_TimerCallback cb = earliestIt->callback;
        void* param = earliestIt->param;
        const auto scheduledAt = earliestIt->nextFire;

        // 執行回呼時不可持有 g_TimerMutex，避免回呼內呼叫 SDL_RemoveTimer 死結
        lock.unlock();
        const Uint32 nextInterval = cb ? cb(intervalMs, param) : 0;
        lock.lock();

        auto it = std::find_if(g_Timers.begin(), g_Timers.end(),
                               [id](const TimerEntry& t) { return t.id == id; });
        if (it != g_Timers.end()) {
            if (it->cancelled || nextInterval == 0) {
                g_Timers.erase(it);
            } else {
                it->intervalMs = nextInterval;
                const auto afterNow = SteadyClock::now();
                auto next = scheduledAt + std::chrono::milliseconds(nextInterval);
                if (next < afterNow) {
                    next = afterNow + std::chrono::milliseconds(nextInterval);
                }
                it->nextFire = next;
            }
        }
    }
}

void ensureTimerThreadLocked() {
    if (!g_TimerThreadRunning) {
        g_TimerStop = false;
        g_TimerThread = std::thread(timerThreadLoop);
        g_TimerThreadRunning = true;
    }
}

} // namespace

namespace sdllite {

void resetTicksBase() {
    ensureTicksStarted();
}

void resetEventsAndTimers() {
    {
        std::lock_guard<std::mutex> lock(g_TimerMutex);
        if (g_TimerThreadRunning) {
            g_TimerStop = true;
            g_Timers.clear();
            g_TimerCv.notify_all();
        }
    }
    if (g_TimerThread.joinable()) {
        g_TimerThread.join();
    }
    {
        std::lock_guard<std::mutex> lock(g_TimerMutex);
        g_TimerThreadRunning = false;
    }
    {
        std::lock_guard<std::mutex> lock(g_EventMutex);
        g_EventQueue.clear();
        g_EventWatches.clear();
        g_DisabledEvents.clear();
        g_EventFilter = nullptr;
        g_EventFilterUserdata = nullptr;
    }
}

} // namespace sdllite

extern "C" {

// ── 時間與延遲 ──────────────────────────────────────────────────────────────

Uint64 SDLCALL SDL_GetTicks64(void) {
    ensureTicksStarted();
    const auto elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(SteadyClock::now() - g_TicksStart).count();
    return elapsed > 0 ? static_cast<Uint64>(elapsed) : 0ULL;
}

Uint32 SDLCALL SDL_GetTicks(void) {
    return static_cast<Uint32>(SDL_GetTicks64());
}

Uint64 SDLCALL SDL_GetPerformanceCounter(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return static_cast<Uint64>(ts.tv_sec) * 1000000000ULL + static_cast<Uint64>(ts.tv_nsec);
}

Uint64 SDLCALL SDL_GetPerformanceFrequency(void) {
    return 1000000000ULL;
}

void SDLCALL SDL_Delay(Uint32 ms) {
    struct timespec req;
    struct timespec rem;
    req.tv_sec = static_cast<time_t>(ms / 1000u);
    req.tv_nsec = static_cast<long>(ms % 1000u) * 1000000L;
    while (nanosleep(&req, &rem) == -1 && errno == EINTR) {
        req = rem;
    }
}

SDL_TimerID SDLCALL SDL_AddTimer(Uint32 interval, SDL_TimerCallback callback, void* param) {
    if (!callback) {
        SDL_InvalidParamError("callback");
        return 0;
    }
    std::lock_guard<std::mutex> lock(g_TimerMutex);
    ensureTimerThreadLocked();
    SDL_TimerID id = g_NextTimerId++;
    if (g_NextTimerId <= 0) {
        g_NextTimerId = 1;
    }
    TimerEntry entry;
    entry.id = id;
    entry.intervalMs = interval;
    entry.callback = callback;
    entry.param = param;
    entry.nextFire = SteadyClock::now() + std::chrono::milliseconds(interval);
    g_Timers.push_back(entry);
    g_TimerCv.notify_all();
    return id;
}

SDL_bool SDLCALL SDL_RemoveTimer(SDL_TimerID id) {
    if (id <= 0) {
        return SDL_FALSE;
    }
    std::lock_guard<std::mutex> lock(g_TimerMutex);
    for (auto& t : g_Timers) {
        if (t.id == id && !t.cancelled) {
            t.cancelled = true;
            g_TimerCv.notify_all();
            return SDL_TRUE;
        }
    }
    return SDL_FALSE;
}

// ── 事件佇列 ────────────────────────────────────────────────────────────────

void SDLCALL SDL_PumpEvents(void) {
    // Quest 版無 SDL 視窗後端，事件由內部或 OpenXR 執行緒以 SDL_PushEvent 注入
}

int SDLCALL SDL_PeepEvents(SDL_Event* events, int numevents, SDL_eventaction action, Uint32 minType, Uint32 maxType) {
    return peepEventsInternal(events, numevents, action, minType, maxType);
}

SDL_bool SDLCALL SDL_HasEvent(Uint32 type) {
    return SDL_HasEvents(type, type);
}

SDL_bool SDLCALL SDL_HasEvents(Uint32 minType, Uint32 maxType) {
    std::lock_guard<std::mutex> lock(g_EventMutex);
    for (const auto& ev : g_EventQueue) {
        if (ev.type >= minType && ev.type <= maxType) {
            return SDL_TRUE;
        }
    }
    return SDL_FALSE;
}

void SDLCALL SDL_FlushEvent(Uint32 type) {
    SDL_FlushEvents(type, type);
}

void SDLCALL SDL_FlushEvents(Uint32 minType, Uint32 maxType) {
    std::lock_guard<std::mutex> lock(g_EventMutex);
    g_EventQueue.erase(std::remove_if(g_EventQueue.begin(), g_EventQueue.end(),
                                      [minType, maxType](const SDL_Event& ev) {
                                          return ev.type >= minType && ev.type <= maxType;
                                      }),
                       g_EventQueue.end());
}

int SDLCALL SDL_PollEvent(SDL_Event* event) {
    return SDL_WaitEventTimeout(event, 0);
}

int SDLCALL SDL_WaitEvent(SDL_Event* event) {
    return SDL_WaitEventTimeout(event, -1);
}

int SDLCALL SDL_WaitEventTimeout(SDL_Event* event, int timeout) {
    std::unique_lock<std::mutex> lock(g_EventMutex);
    if (g_EventQueue.empty()) {
        if (timeout == 0) {
            return 0;
        }
        if (timeout < 0) {
            g_EventCv.wait(lock, []() { return !g_EventQueue.empty(); });
        } else {
            const auto deadline = SteadyClock::now() + std::chrono::milliseconds(timeout);
            if (!g_EventCv.wait_until(lock, deadline, []() { return !g_EventQueue.empty(); })) {
                return 0;
            }
        }
    }
    if (g_EventQueue.empty()) {
        return 0;
    }
    if (event) {
        *event = g_EventQueue.front();
        g_EventQueue.pop_front();
    }
    return 1;
}

int SDLCALL SDL_PushEvent(SDL_Event* event) {
    if (!event) {
        return SDL_InvalidParamError("event");
    }

    SDL_Event ev = *event;
    if (ev.common.timestamp == 0) {
        ev.common.timestamp = SDL_GetTicks();
    }

    SDL_EventFilter filter = nullptr;
    void* filterData = nullptr;
    std::vector<EventWatch> watches;
    {
        std::lock_guard<std::mutex> lock(g_EventMutex);
        if (isEventDisabledLocked(ev.type)) {
            return 0;
        }
        filter = g_EventFilter;
        filterData = g_EventFilterUserdata;
        watches = g_EventWatches;
    }

    if (filter && filter(filterData, &ev) == 0) {
        return 0;
    }
    for (const auto& w : watches) {
        if (w.fn) {
            w.fn(w.userdata, &ev);
        }
    }

    std::lock_guard<std::mutex> lock(g_EventMutex);
    if (g_EventQueue.size() >= kMaxEventQueueSize) {
        return SDL_SetError("Event queue is full");
    }
    g_EventQueue.push_back(ev);
    g_EventCv.notify_all();
    return 1;
}

void SDLCALL SDL_SetEventFilter(SDL_EventFilter filter, void* userdata) {
    std::lock_guard<std::mutex> lock(g_EventMutex);
    g_EventFilter = filter;
    g_EventFilterUserdata = userdata;
}

SDL_bool SDLCALL SDL_GetEventFilter(SDL_EventFilter* filter, void** userdata) {
    std::lock_guard<std::mutex> lock(g_EventMutex);
    if (!g_EventFilter) {
        return SDL_FALSE;
    }
    if (filter) {
        *filter = g_EventFilter;
    }
    if (userdata) {
        *userdata = g_EventFilterUserdata;
    }
    return SDL_TRUE;
}

void SDLCALL SDL_AddEventWatch(SDL_EventFilter filter, void* userdata) {
    if (!filter) {
        return;
    }
    std::lock_guard<std::mutex> lock(g_EventMutex);
    g_EventWatches.push_back({filter, userdata});
}

void SDLCALL SDL_DelEventWatch(SDL_EventFilter filter, void* userdata) {
    std::lock_guard<std::mutex> lock(g_EventMutex);
    g_EventWatches.erase(std::remove_if(g_EventWatches.begin(), g_EventWatches.end(),
                                        [filter, userdata](const EventWatch& w) {
                                            return w.fn == filter && w.userdata == userdata;
                                        }),
                         g_EventWatches.end());
}

void SDLCALL SDL_FilterEvents(SDL_EventFilter filter, void* userdata) {
    if (!filter) {
        return;
    }
    std::lock_guard<std::mutex> lock(g_EventMutex);
    for (auto it = g_EventQueue.begin(); it != g_EventQueue.end();) {
        if (filter(userdata, &(*it)) == 0) {
            it = g_EventQueue.erase(it);
        } else {
            ++it;
        }
    }
}

Uint8 SDLCALL SDL_EventState(Uint32 type, int state) {
    std::lock_guard<std::mutex> lock(g_EventMutex);
    const bool wasDisabled = isEventDisabledLocked(type);
    if (state == SDL_DISABLE) {
        if (!wasDisabled) {
            g_DisabledEvents.push_back(type);
        }
        g_EventQueue.erase(std::remove_if(g_EventQueue.begin(), g_EventQueue.end(),
                                          [type](const SDL_Event& ev) { return ev.type == type; }),
                           g_EventQueue.end());
    } else if (state == SDL_ENABLE) {
        g_DisabledEvents.erase(std::remove(g_DisabledEvents.begin(), g_DisabledEvents.end(), type),
                               g_DisabledEvents.end());
    }
    return wasDisabled ? SDL_DISABLE : SDL_ENABLE;
}

Uint32 SDLCALL SDL_RegisterEvents(int numevents) {
    if (numevents <= 0) {
        return static_cast<Uint32>(-1);
    }
    Uint32 current = g_NextUserEvent.load(std::memory_order_relaxed);
    for (;;) {
        if (current > SDL_LASTEVENT || static_cast<Uint32>(numevents) > SDL_LASTEVENT - current) {
            return static_cast<Uint32>(-1);
        }
        if (g_NextUserEvent.compare_exchange_weak(current, current + static_cast<Uint32>(numevents))) {
            return current;
        }
    }
}

} // extern "C"
