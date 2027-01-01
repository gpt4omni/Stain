#include "looper.h"
#include "profile.h"

#include <algorithm>
#include <atomic>
#include <cerrno>
#include <chrono>
#include <climits>
#include <cstring>
#include <memory>
#include <mutex>
#include <poll.h>
#include <span>
#include <unordered_map>
#include <utility>
#include <vector>

#include <sys/epoll.h>
#include <sys/eventfd.h>
#include <sys/timerfd.h>
#include <unistd.h>

namespace {
namespace profile = stain::profile;
constexpr uint64_t wake_key = 0, frame_key = 1;
// File descriptors are nonnegative. Mark non-callback events in the sign
// bit so we can defer looking them up until we return their identifiers.
constexpr uint32_t id_flag = uint32_t{1} << 31;
constexpr int64_t second = 1'000'000'000;
std::mutex clocks_mutex;
std::vector<std::weak_ptr<AChoreographer>> clocks;
int64_t display_period = (second + 30) / 60;

int event_fd(uint64_t key) {
    return static_cast<int>(key & INT_MAX);
}

int64_t now_ns() {
    timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return t.tv_sec * second + t.tv_nsec;
}

bool watch(int epoll, int fd, uint64_t key) {
    epoll_event event{EPOLLIN, {.u64 = key}};
    return fd >= 0 && epoll_ctl(epoll, EPOLL_CTL_ADD, fd, &event) == 0;
}

bool consume(int fd) {
    uint64_t value;
    ssize_t n;
    do {
        n = read(fd, &value, sizeof(value));
    } while (n < 0 && errno == EINTR);
    return n == sizeof(value);
}

int android_events(uint32_t events) {
    int result = 0;
    if (events & EPOLLIN) result |= ALOOPER_EVENT_INPUT;
    if (events & EPOLLOUT) result |= ALOOPER_EVENT_OUTPUT;
    if (events & EPOLLERR) result |= ALOOPER_EVENT_ERROR;
    if (events & EPOLLHUP) result |= ALOOPER_EVENT_HANGUP;
    return result;
}
}  // namespace

struct AChoreographerFrameCallbackData {
    int64_t timestamp;
    int64_t period;
};

struct AChoreographer {
    struct Frame {
        int64_t earliest;
        union Payload {
            void* data;
            uint64_t notification;  // Only when both callbacks are null.
        } payload;
        AChoreographer_frameCallback64 frame;
        AChoreographer_vsyncCallback vsync;
    };
    struct Listener {
        AChoreographer_refreshRateCallback callback;
        void* data;
        uint64_t pending;
        int64_t posted = 0;
    };

    int timer = -1;
    std::mutex mutex;
    int64_t period = 0;
    int64_t next_tick = 0;
    std::vector<Frame> frames;
    std::vector<Listener> listeners;
    uint64_t next_notification = 0;
    // Only unregistration needs to wait for a running listener. Take this
    // lock before mutex and allow a callback to unregister itself.
    std::recursive_mutex delivery_mutex;

    ~AChoreographer() {
        if (timer >= 0) close(timer);
    }

    // Keep requests in monotonic time so a mode change can reschedule the
    // next tick without rounding a delayed request to the old display rate.
    void arm() {
        next_tick = frames.empty() ? 0 : (frames.front().earliest / period + 1) * period;
        itimerspec spec{};
        spec.it_value = {next_tick / second, next_tick % second};
        timerfd_settime(timer, TFD_TIMER_ABSTIME, &spec, nullptr);
    }

    void enqueue(Frame request) {
        const auto earliest = request.earliest;
        auto it = frames.empty() || earliest >= frames.back().earliest
                      ? frames.end()
                      : std::ranges::upper_bound(frames, earliest, {}, &Frame::earliest);
        // The pending timer already covers an earlier request in the same
        // display interval. An empty queue always needs a fresh one-shot.
        const bool rearm = it == frames.begin() &&
                           (frames.empty() || earliest < next_tick - period);
        frames.insert(it, request);
        if (rearm) arm();
    }

    void post(AChoreographer_frameCallback64 frame, AChoreographer_vsyncCallback vsync,
              Frame::Payload payload, int64_t delay_ms = 0) {
        const auto earliest = now_ns() + std::clamp<int64_t>(delay_ms, 0, UINT32_MAX) * 1'000'000;
        std::lock_guard lock(mutex);
        enqueue({earliest, payload, frame, vsync});
    }

    // A canceled notification can already be in a dispatch snapshot. Give
    // each request a token so it cannot deliver a replacement listener.
    void notify(Listener& listener) {
        if (listener.pending) return;
        if (++next_notification == 0) ++next_notification;
        listener.pending = next_notification;
        listener.posted = now_ns();
        enqueue({listener.posted, {.notification = listener.pending}, nullptr, nullptr});
    }

    void cancel(const Listener& listener) {
        // Search only requests sharing the notification's timestamp. A token
        // already in a dispatch snapshot need not scan unrelated future frames.
        auto candidates = std::ranges::equal_range(frames, listener.posted, {}, &Frame::earliest);
        auto it = std::ranges::find_if(candidates, [&](const Frame& f) {
            return !f.frame && !f.vsync && f.payload.notification == listener.pending;
        });
        if (it == candidates.end()) return;
        const bool first = it == frames.begin();
        frames.erase(it);
        if (first && (frames.empty() || frames.front().earliest >= next_tick)) arm();
    }

    void set_period(int64_t next) {
        std::lock_guard lock(mutex);
        if (period == next) return;
        period = next;
        if (!frames.empty()) arm();
        for (auto& listener : listeners) notify(listener);
    }

    bool dispatch(bool ready) {
        std::unique_lock lock(mutex);
        if (!ready && (frames.empty() || now_ns() < next_tick)) return false;
        if (!consume(timer)) return false;
        const auto start = now_ns();
        // Measure against the originally requested tick, including any lost
        // periods. Android receives the latest tick as usual.
        const auto delay = start - next_tick;
        const AChoreographerFrameCallbackData info{start / period * period, period};
        auto end = std::lower_bound(frames.begin(), frames.end(), info.timestamp,
                                    [](const Frame& f, int64_t t) { return f.earliest < t; });
        // Keep common batches on the stack. Dispatch can reenter the looper
        // or post more frames, so the snapshot must belong to this call.
        Frame local[4];
        auto count = static_cast<size_t>(end - frames.begin());
        std::unique_ptr<Frame[]> overflow;
        if (count > std::size(local)) overflow = std::make_unique_for_overwrite<Frame[]>(count);
        std::span due(overflow ? overflow.get() : local, count);
        std::copy(frames.begin(), end, due.begin());
        frames.erase(frames.begin(), end);
        if (!frames.empty()) arm();
        lock.unlock();
        profile::record(profile::Stage::FrameDelay, delay);

        bool called = false;
        for (const auto& f : due) {
            if (f.frame) {
                profile::Scope callback(profile::Stage::FrameCallback);
                f.frame(info.timestamp, f.payload.data);
            } else if (f.vsync) {
                profile::Scope callback(profile::Stage::FrameCallback);
                f.vsync(&info, f.payload.data);
            } else {
                std::lock_guard guard(delivery_mutex);
                std::unique_lock snapshot(mutex);
                auto it = std::ranges::find(listeners, f.payload.notification, &Listener::pending);
                if (it == listeners.end()) continue;
                it->pending = 0;
                const auto listener = *it;
                const auto current_period = period;
                snapshot.unlock();
                listener.callback(current_period, listener.data);
            }
            called = true;
        }
        return called;
    }
};

void stain_looper_set_refresh_rate(float hz) {
    if (!(hz >= 1.0f && hz <= second)) hz = 60.0f;
    if (hz == stain_refresh_rate()) return;
    const auto period = static_cast<int64_t>(double(second) / hz + 0.5);
    std::vector<std::shared_ptr<AChoreographer>> active;
    {
        std::lock_guard lock(clocks_mutex);
        stain::display_hz.store(hz, std::memory_order_relaxed);
        display_period = period;
        for (auto& clock : clocks)
            if (auto c = clock.lock()) active.push_back(std::move(c));
    }
    for (auto& c : active) c->set_period(period);
}

struct ALooper {
    using Batch = epoll_event[32];
    struct Registration {
        uint64_t key;
        int ident;
        ALooper_callbackFunc callback;
        void* data;
        uint64_t delivered = 0;
    };
    struct Pending {
        uint64_t key;
        uint64_t batch;
        uint32_t events;
    };
    std::atomic<unsigned> refs{1};
    int epoll = epoll_create1(EPOLL_CLOEXEC);
    int wake = eventfd(0, EFD_NONBLOCK | EFD_CLOEXEC);
    const bool ui = gettid() == getpid();
    bool allow_ids = false;
    // A looper with no external sources cannot receive events until the
    // first add or wake. Never clear the flag, even if that attempt fails.
    std::atomic<bool> external_events{};
    std::mutex mutex;
    std::unordered_map<int, Registration> registrations;
    uint32_t generation = 0;
    uint64_t batch = 0;  // Owner thread only.
    // Allocate only when IDs arrive. Reuse the storage across batches.
    std::vector<Pending> pending;
    size_t pending_head = 0;
    std::shared_ptr<AChoreographer> choreographer;
    // Owner thread only. Start at the first empty probe, then measure gaps
    // from each completed idle wait once the burst threshold is reached.
    unsigned empty_probes = 0;
    int64_t probe_start = 0;

    ~ALooper() {
        if (wake >= 0) close(wake);
        if (epoll >= 0) close(epoll);
    }

    bool has_activity_source() {
        // An intervening native poll can leave IDs queued even if their
        // descriptors have since been drained.
        if (!pending.empty()) return false;
        std::unique_lock lock(mutex, std::try_to_lock);
        if (!lock || registrations.size() != 1) return false;
        // GameActivity registers its command pipe as non-callback ID 1.
        const auto& source = registrations.begin()->second;
        return source.ident == 1 && !source.callback && source.data;
    }

    // A new generation prevents stale readiness or a retiring callback from
    // acting on another registration when an fd is replaced or recycled.
    bool lookup(uint64_t key, uint64_t batch_id, Registration& out) {
        std::lock_guard lock(mutex);
        auto it = registrations.find(event_fd(key));
        if (it == registrations.end() || it->second.key != key) return false;
        // A callback may poll recursively and consume a later event in our
        // snapshot. Do not replay it after the nested poll returns.
        if (it->second.delivered > batch_id) return false;
        it->second.delivered = batch_id;
        out = it->second;
        return true;
    }

    int remove(int fd, uint64_t key = 0) {
        std::lock_guard lock(mutex);
        auto it = registrations.find(fd);
        if (it == registrations.end() || (key && it->second.key != key)) return 0;
        registrations.erase(it);
        if (epoll_ctl(epoll, EPOLL_CTL_DEL, fd, nullptr) < 0 && errno != EBADF && errno != ENOENT)
            return -1;
        return 1;
    }

    bool dispatch_fd(const epoll_event& event, uint64_t batch_id, bool queue_ids) {
        uint64_t key = event.data.u64;
        if (key & id_flag) {
            if (queue_ids) pending.push_back({key, batch_id, event.events});
            return false;
        }
        Registration r;
        if (!lookup(key, batch_id, r)) return false;
        int number = event_fd(key);
        if (!r.callback(number, android_events(event.events), r.data)) remove(number, key);
        return true;
    }
};

namespace {
// Most calls only read the current pointer. Install a thread-exit cleanup
// only on threads that actually prepare a looper.
thread_local ALooper* current;
thread_local bool retired;
struct Owner {
    ~Owner() {
        retired = true;
        ALooper_release(std::exchange(current, nullptr));
    }
};
}

ALooper* ALooper_forThread() {
    return current;
}

int stain_looper_fd() {
    return current ? current->epoll : -1;
}

int stain_looper_frame_fd() {
    return current && current->choreographer ? current->choreographer->timer : -1;
}

ALooper* ALooper_prepare(int opts) {
    if (!current) {
        // A later thread-local destructor cannot reinstall our exit cleanup.
        if (retired) return nullptr;
        auto l = std::make_unique<ALooper>();
        if (!watch(l->epoll, l->wake, wake_key)) return nullptr;
        l->allow_ids = opts & ALOOPER_PREPARE_ALLOW_NON_CALLBACKS;
        thread_local Owner owner;
        current = l.release();
    }
    return current;
}

void ALooper_acquire(ALooper* l) {
    if (l) l->refs.fetch_add(1, std::memory_order_relaxed);
}

void ALooper_release(ALooper* l) {
    if (l && l->refs.fetch_sub(1, std::memory_order_acq_rel) == 1) delete l;
}

void ALooper_wake(ALooper* l) {
    if (!l) return;
    l->external_events.store(true, std::memory_order_release);
    while (eventfd_write(l->wake, 1) < 0 && errno == EINTR) {}
}

int ALooper_addFd(ALooper* l, int fd, int ident, int events, ALooper_callbackFunc callback, void* data) {
    if (!l || fd < 0 || (!callback && (!l->allow_ids || ident < 0))) return -1;
    l->external_events.store(true, std::memory_order_release);
    std::lock_guard lock(l->mutex);
    if (++l->generation == 0) ++l->generation;
    uint64_t key = uint64_t(l->generation) << 32 | uint32_t(fd);
    if (!callback) key |= id_flag;
    epoll_event event{0, {.u64 = key}};
    if (events & ALOOPER_EVENT_INPUT) event.events |= EPOLLIN;
    if (events & ALOOPER_EVENT_OUTPUT) event.events |= EPOLLOUT;
    int op = l->registrations.contains(fd) ? EPOLL_CTL_MOD : EPOLL_CTL_ADD;
    if (epoll_ctl(l->epoll, op, fd, &event) < 0) {
        if (op != EPOLL_CTL_MOD || errno != ENOENT ||
            epoll_ctl(l->epoll, EPOLL_CTL_ADD, fd, &event) < 0) return -1;
    }
    l->registrations[fd] = {key, ident, callback, data};
    return 1;
}

int ALooper_removeFd(ALooper* l, int fd) {
    return l ? l->remove(fd) : -1;
}

void stain_looper_dispatch_on_close() {
    auto* l = current;
    if (!l) return;
    // Take a single snapshot. A callback may leave its fd readable or
    // enqueue more work, neither of which should prolong shutdown.
    // Make room for every existing source, including wake and frame. The
    // normal 32-event limit could otherwise crowd out a final save on pause.
    ALooper::Batch local;
    size_t capacity;
    {
        std::lock_guard lock(l->mutex);
        capacity = std::max(std::size(local), l->registrations.size() + 2);
    }
    std::unique_ptr<epoll_event[]> overflow;
    if (capacity > std::size(local)) overflow = std::make_unique_for_overwrite<epoll_event[]>(capacity);
    auto* ready = overflow ? overflow.get() : local;
    int count = epoll_wait(l->epoll, ready, capacity, 0);
    const auto batch = ++l->batch;
    for (int i = 0; i < count; ++i) {
        uint64_t key = ready[i].data.u64;
        if (key != wake_key && key != frame_key) l->dispatch_fd(ready[i], batch, false);
    }
}

static int poll_once(int timeout_ms, int* fd, int* events, void** data, bool poll_all) {
    if (fd) *fd = 0;
    if (events) *events = 0;
    if (data) *data = nullptr;
    auto* l = current;
    if (!l) return ALOOPER_POLL_ERROR;
    profile::Scope poll(profile::poll_stage(timeout_ms, !l->ui));
    // The host probes its looper on every tick. Timed and blocking calls
    // still need epoll so the first cross-thread wake can interrupt them.
    if (!timeout_ms && !l->choreographer && !l->external_events.load(std::memory_order_acquire))
        return ALOOPER_POLL_TIMEOUT;

    // Return one non-callback identifier at a time. Revalidate queued events
    // because callbacks may have removed an fd during this same poll.
    auto take_id = [&](const ALooper::Pending& event) -> int {
        ALooper::Registration r;
        if (!l->lookup(event.key, event.batch, r)) return ALOOPER_POLL_WAKE;
        if (fd) *fd = event_fd(event.key);
        if (events) *events = android_events(event.events);
        if (data) *data = r.data;
        return r.ident;
    };
    auto take_pending = [&]() -> int {
        while (!l->pending.empty()) {
            const auto event = l->pending[l->pending_head++];
            if (l->pending_head == l->pending.size()) {
                l->pending.clear();
                l->pending_head = 0;
            }
            if (int ident = take_id(event); ident >= 0) return ident;
        }
        return -1;
    };
    if (int ident = take_pending(); ident >= 0) return ident;

    ALooper::Batch ready;
    int count = epoll_wait(l->epoll, ready, std::size(ready), timeout_ms);
    if (count < 0) return errno == EINTR ? ALOOPER_POLL_WAKE : ALOOPER_POLL_ERROR;
    if (!count) return ALOOPER_POLL_TIMEOUT;
    profile::add(profile::Stage::Poll, count);
    bool callbacks = false, frame = false, woke = false;
    const auto batch = ++l->batch;
    // With a lone identifier no callback can intervene. Return it directly
    // without allocating a pending queue on the command worker.
    if (count == 1 && (ready[0].data.u64 & id_flag))
        return take_id({ready[0].data.u64, batch, ready[0].events});
    for (int i = 0; i < count; ++i) {
        uint64_t key = ready[i].data.u64;
        if (key == wake_key) {
            woke = consume(l->wake);
        } else if (key == frame_key) {
            frame = true;
        } else if (l->dispatch_fd(ready[i], batch, true)) {
            callbacks = true;
        }
    }
    // An input callback may span a deadline after epoll took its snapshot.
    // Deliver that tick before the host goes back to sleep.
    if ((frame || callbacks) && l->choreographer && l->choreographer->dispatch(frame))
        callbacks = true;
    if (int ident = take_pending(); ident >= 0) return ident;
    // pollOnce reports the callbacks. pollAll would immediately reenter
    // the wait and lose a simultaneous wake, possibly sleeping forever.
    if (poll_all && woke) return ALOOPER_POLL_WAKE;
    return callbacks ? ALOOPER_POLL_CALLBACK : ALOOPER_POLL_WAKE;
}

int ALooper_pollOnce(int timeout_ms, int* fd, int* events, void** data) {
    return poll_once(timeout_ms, fd, events, data, false);
}

int ALooper_pollAll(int timeout_ms, int* fd, int* events, void** data) {
    using namespace std::chrono;
    const auto deadline = timeout_ms > 0 ? steady_clock::now() + milliseconds(timeout_ms)
                                         : steady_clock::time_point{};
    for (;;) {
        int result = poll_once(timeout_ms, fd, events, data, true);
        if (result != ALOOPER_POLL_CALLBACK) return result;
        if (timeout_ms > 0) {
            auto left = ceil<milliseconds>(deadline - steady_clock::now());
            if (left.count() <= 0) return ALOOPER_POLL_TIMEOUT;
            timeout_ms = static_cast<int>(left.count());
        }
    }
}

// The GameActivity command worker repeatedly probes its single source even
// when idle. Only pace that guest call pattern, leaving the host's pollOnce,
// pollAll, timed requests and ordinary nonblocking probes unchanged.
static int activity_poll_once(int timeout_ms, int* fd, int* events, void** data) {
    auto* l = current;
    if (!l || l->ui || !l->allow_ids) return ALooper_pollOnce(timeout_ms, fd, events, data);
    if (timeout_ms || fd || !events || !data || l->choreographer) {
        l->empty_probes = 0;
        return ALooper_pollOnce(timeout_ms, fd, events, data);
    }

    // Require 64 empty probes within 100 us. After 16 quiet waits, allow
    // 1 ms waits while the caller still fits the burst's per-probe budget.
    constexpr unsigned burst = 64, idle = burst + 16;
    constexpr int64_t burst_ns = 100'000;
    bool timed_out = false;
    if (l->empty_probes >= burst) {
        const auto gap = now_ns() - l->probe_start;
        if (gap <= burst_ns && l->has_activity_source()) {
            if (gap > burst_ns / burst) l->empty_probes = burst;
            // Commands and explicit wakes interrupt both intervals. Only
            // pollOnce consumes readiness.
            profile::Scope wait(profile::Stage::WorkerWait);
            pollfd source{l->epoll, POLLIN, 0};
            const timespec pause{0, l->empty_probes == idle ? 1'000'000L : 250'000L};
            const int rc = ppoll(&source, 1, &pause, nullptr);
            timed_out = rc == 0;
            if (!timed_out) l->empty_probes = burst;
            else if (l->empty_probes < idle) ++l->empty_probes;
            if (rc > 0) profile::add(profile::Stage::WorkerWait);
        } else {
            l->empty_probes = 0;
        }
    }
    int result;
    if (timed_out) {
        // ppoll already checked the entire epoll set. Later arrivals stay
        // ready for the next probe. Keep the poll count and clear outputs
        // just as pollOnce would, without a second syscall.
        profile::Scope poll(profile::poll_stage(0));
        *events = 0;
        *data = nullptr;
        result = ALOOPER_POLL_TIMEOUT;
    } else {
        result = ALooper_pollOnce(0, nullptr, events, data);
    }
    if (result == ALOOPER_POLL_TIMEOUT) {
        if (!l->empty_probes || l->empty_probes >= burst) l->probe_start = now_ns();
        if (l->empty_probes < burst) ++l->empty_probes;
    } else {
        l->empty_probes = 0;
    }
    return result;
}

AChoreographer* AChoreographer_getInstance() {
    if (!current) return nullptr;
    auto& c = current->choreographer;
    if (!c) {
        int fd = timerfd_create(CLOCK_MONOTONIC, TFD_NONBLOCK | TFD_CLOEXEC);
        if (!watch(current->epoll, fd, frame_key)) {
            if (fd >= 0) close(fd);
            return nullptr;
        }
        c = std::make_shared<AChoreographer>();
        c->timer = fd;
        std::lock_guard lock(clocks_mutex);
        c->period = display_period;
        std::erase_if(clocks, [](const auto& clock) { return clock.expired(); });
        clocks.push_back(c);
    }
    return c.get();
}

void AChoreographer_postFrameCallback(AChoreographer* c, AChoreographer_frameCallback cb, void* data) {
    if (c && cb) c->post(cb, nullptr, {.data = data});
}

void AChoreographer_postFrameCallbackDelayed(AChoreographer* c, AChoreographer_frameCallback cb,
                                             void* data, long delay_ms) {
    if (c && cb) c->post(cb, nullptr, {.data = data}, delay_ms);
}

void AChoreographer_postFrameCallback64(AChoreographer* c, AChoreographer_frameCallback64 cb, void* data) {
    if (c && cb) c->post(cb, nullptr, {.data = data});
}

void AChoreographer_postFrameCallbackDelayed64(AChoreographer* c, AChoreographer_frameCallback64 cb,
                                               void* data, uint32_t delay_ms) {
    if (c && cb) c->post(cb, nullptr, {.data = data}, delay_ms);
}

void AChoreographer_postVsyncCallback(AChoreographer* c, AChoreographer_vsyncCallback cb, void* data) {
    if (c && cb) c->post(nullptr, cb, {.data = data});
}

void AChoreographer_registerRefreshRateCallback(AChoreographer* c, AChoreographer_refreshRateCallback cb,
                                                void* data) {
    if (!c || !cb) return;
    std::lock_guard lock(c->mutex);
    for (auto& l : c->listeners)
        if (l.callback == cb && l.data == data) return;
    c->listeners.push_back({cb, data, 0});
    c->notify(c->listeners.back());
}

void AChoreographer_unregisterRefreshRateCallback(AChoreographer* c, AChoreographer_refreshRateCallback cb,
                                                  void* data) {
    if (!c) return;
    std::lock_guard guard(c->delivery_mutex);
    std::lock_guard lock(c->mutex);
    auto it = std::find_if(c->listeners.begin(), c->listeners.end(),
                           [&](const auto& l) { return l.callback == cb && l.data == data; });
    if (it == c->listeners.end()) return;
    if (it->pending) c->cancel(*it);
    c->listeners.erase(it);
}

using FrameData = AChoreographerFrameCallbackData;

int64_t AChoreographerFrameCallbackData_getFrameTimeNanos(const FrameData* f) { return f->timestamp; }
size_t AChoreographerFrameCallbackData_getFrameTimelinesLength(const FrameData*) { return 1; }
size_t AChoreographerFrameCallbackData_getPreferredFrameTimelineIndex(const FrameData*) { return 0; }
int64_t AChoreographerFrameCallbackData_getFrameTimelineVsyncId(const FrameData* f, size_t) {
    return f->timestamp / f->period;
}
int64_t AChoreographerFrameCallbackData_getFrameTimelineExpectedPresentationTimeNanos(const FrameData* f, size_t) {
    return f->timestamp + f->period;
}
int64_t AChoreographerFrameCallbackData_getFrameTimelineDeadlineNanos(const FrameData* f, size_t) {
    return f->timestamp + f->period;
}

void* stain_looper(const char* name) {
    if (!name || name[0] != 'A') return nullptr;
#define RESOLVE(fn) if (!std::strcmp(name, #fn)) return reinterpret_cast<void*>(&fn)
    RESOLVE(ALooper_prepare);
    RESOLVE(ALooper_forThread);
    RESOLVE(ALooper_acquire);
    RESOLVE(ALooper_release);
    RESOLVE(ALooper_wake);
    RESOLVE(ALooper_addFd);
    RESOLVE(ALooper_removeFd);
    if (!std::strcmp(name, "ALooper_pollOnce")) return reinterpret_cast<void*>(&activity_poll_once);
    RESOLVE(ALooper_pollAll);
    RESOLVE(AChoreographer_getInstance);
    RESOLVE(AChoreographer_postFrameCallback);
    RESOLVE(AChoreographer_postFrameCallbackDelayed);
    RESOLVE(AChoreographer_postFrameCallback64);
    RESOLVE(AChoreographer_postFrameCallbackDelayed64);
    RESOLVE(AChoreographer_postVsyncCallback);
    RESOLVE(AChoreographer_registerRefreshRateCallback);
    RESOLVE(AChoreographer_unregisterRefreshRateCallback);
    RESOLVE(AChoreographerFrameCallbackData_getFrameTimeNanos);
    RESOLVE(AChoreographerFrameCallbackData_getFrameTimelinesLength);
    RESOLVE(AChoreographerFrameCallbackData_getPreferredFrameTimelineIndex);
    RESOLVE(AChoreographerFrameCallbackData_getFrameTimelineVsyncId);
    RESOLVE(AChoreographerFrameCallbackData_getFrameTimelineExpectedPresentationTimeNanos);
    RESOLVE(AChoreographerFrameCallbackData_getFrameTimelineDeadlineNanos);
#undef RESOLVE
    return nullptr;
}
