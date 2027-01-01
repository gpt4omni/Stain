#include "looper.h"

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <ctime>
#include <limits>
#include <poll.h>
#include <semaphore>
#include <sys/eventfd.h>
#include <thread>
#include <unistd.h>

using namespace std::chrono_literals;

#define CHECK(expr) do { if (!(expr)) { \
    std::fprintf(stderr, "%s:%d failed %s\n", __FILE__, __LINE__, #expr); \
    std::abort(); \
} } while (false)

namespace {
int poll_once(int timeout_ms) {
    return ALooper_pollOnce(timeout_ms, nullptr, nullptr, nullptr);
}

void check_wake(ALooper* looper) {
    ALooper_acquire(looper);
    std::thread worker([looper] {
        CHECK(!ALooper_forThread());
        auto* other = ALooper_prepare(0);
        CHECK(other && other != looper);
        int fd = eventfd(0, EFD_CLOEXEC);
        CHECK(fd >= 0);
        CHECK(ALooper_addFd(other, fd, 4, ALOOPER_EVENT_INPUT, nullptr, nullptr) == -1);
        close(fd);
        std::this_thread::sleep_for(15ms);
        ALooper_wake(looper);
        ALooper_release(looper);
    });
    CHECK(poll_once(-1) == ALOOPER_POLL_WAKE);
    worker.join();

    ALooper_wake(looper);
    ALooper_wake(looper);
    CHECK(poll_once(0) == ALOOPER_POLL_WAKE);
    auto start = std::chrono::steady_clock::now();
    CHECK(poll_once(10) == ALOOPER_POLL_TIMEOUT);
    CHECK(std::chrono::steady_clock::now() - start >= 9ms);

    ALooper* retained;
    int retained_fd;
    std::thread owner([&] {
        // Run after the looper's thread-exit cleanup, while the main thread
        // still owns a separate reference to the same looper.
        struct Probe {
            ~Probe() {
                CHECK(!ALooper_forThread() && stain_looper_fd() == -1);
                CHECK(!ALooper_prepare(0));
            }
        };
        thread_local Probe probe;
        retained = ALooper_prepare(0);
        retained_fd = stain_looper_fd();
        CHECK(retained);
        ALooper_acquire(retained);
    });
    owner.join();
    ALooper_wake(retained);
    pollfd ready{retained_fd, POLLIN, 0};
    CHECK(poll(&ready, 1, 0) == 1 && (ready.revents & POLLIN));
    ALooper_release(retained);
}

void check_first_ready(bool wake) {
    auto* l = ALooper_prepare(ALOOPER_PREPARE_ALLOW_NON_CALLBACKS);
    CHECK(l);
    int fd = -1, events = -1;
    void* data = l;
    CHECK(ALooper_pollOnce(0, &fd, &events, &data) == ALOOPER_POLL_TIMEOUT);
    CHECK(!fd && !events && !data);

    // An idle looper must observe its first wake or registration from
    // another thread as soon as the borrowed descriptor is readable.
    int source = eventfd(1, EFD_NONBLOCK | EFD_CLOEXEC);
    CHECK(source >= 0);
    ALooper_acquire(l);
    std::thread worker([&] {
        if (wake) ALooper_wake(l);
        else CHECK(ALooper_addFd(l, source, 0, ALOOPER_EVENT_INPUT, nullptr, &source) == 1);
        ALooper_release(l);
    });
    pollfd ready{stain_looper_fd(), POLLIN, 0};
    CHECK(poll(&ready, 1, 500) == 1 && (ready.revents & POLLIN));
    if (wake) {
        CHECK(poll_once(0) == ALOOPER_POLL_WAKE);
    } else {
        CHECK(ALooper_pollOnce(0, &fd, &events, &data) == 0);
        CHECK(fd == source && events == ALOOPER_EVENT_INPUT && data == &source);
        CHECK(ALooper_removeFd(l, source) == 1);
    }
    worker.join();
    CHECK(poll_once(0) == ALOOPER_POLL_TIMEOUT);
    close(source);
}

void check_ids(ALooper* l) {
    int pipe_fds[2];
    CHECK(pipe(pipe_fds) == 0);
    int reader = pipe_fds[0], writer = pipe_fds[1];
    CHECK(ALooper_addFd(l, reader, -1, ALOOPER_EVENT_INPUT, nullptr, nullptr) == -1);
    CHECK(ALooper_addFd(l, reader, 2, ALOOPER_EVENT_INPUT, nullptr, nullptr) == 1);
    CHECK(ALooper_addFd(l, reader, 3, ALOOPER_EVENT_INPUT, nullptr, &reader) == 1);
    CHECK(ALooper_addFd(l, writer, 4, ALOOPER_EVENT_OUTPUT, nullptr, &writer) == 1);
    CHECK(write(writer, "x", 1) == 1);
    int fd, events;
    void* data;
    bool read_ready = false, write_ready = false;
    for (int i = 0; i < 2; ++i) {
        int id = ALooper_pollOnce(0, &fd, &events, &data);
        if (id == 3) {
            CHECK(fd == reader && data == &reader && (events & ALOOPER_EVENT_INPUT));
            read_ready = true;
        } else {
            CHECK(id == 4 && fd == writer && data == &writer && (events & ALOOPER_EVENT_OUTPUT));
            write_ready = true;
        }
    }
    CHECK(read_ready && write_ready);
    CHECK(ALooper_removeFd(l, writer) == 1);
    CHECK(ALooper_removeFd(l, writer) == 0);
    close(writer);
    CHECK(ALooper_pollOnce(100, &fd, &events, &data) == 3 && (events & ALOOPER_EVENT_HANGUP));
    CHECK(ALooper_removeFd(l, reader) == 1);
    close(reader);
    CHECK(ALooper_pollOnce(0, &fd, &events, &data) == ALOOPER_POLL_TIMEOUT);
    CHECK(!fd && !events && !data);
}

void check_activity_worker() {
    auto probe = reinterpret_cast<decltype(&ALooper_pollOnce)>(stain_looper("ALooper_pollOnce"));
    auto* l = ALooper_prepare(ALOOPER_PREPARE_ALLOW_NON_CALLBACKS);
    int command = eventfd(0, EFD_CLOEXEC | EFD_NONBLOCK);
    CHECK(probe && l && command >= 0);
    CHECK(ALooper_addFd(l, command, 1, ALOOPER_EVENT_INPUT, nullptr, &command) == 1);
    int events = -1;
    void* data = l;
    auto idle = [&](int count = 96) {
        for (int i = 0; i < count; ++i) {
            events = -1;
            data = l;
            CHECK(probe(0, nullptr, &events, &data) == ALOOPER_POLL_TIMEOUT);
            CHECK(!events && !data);
        }
    };
    // Cross all pacing thresholds without assuming scheduler timing. A
    // command and wake in the same batch must still deliver the command.
    idle(148);
    CHECK(eventfd_write(command, 1) == 0);
    ALooper_wake(l);
    CHECK(probe(0, nullptr, &events, &data) == 1);
    CHECK(events == ALOOPER_EVENT_INPUT && data == &command);
    eventfd_t value;
    CHECK(eventfd_read(command, &value) == 0 && value == 1);
    idle(148);
    ALooper_wake(l);
    CHECK(probe(0, nullptr, &events, &data) == ALOOPER_POLL_WAKE);
    CHECK(!events && !data);
    idle();
    CHECK(ALooper_addFd(l, command, 2, ALOOPER_EVENT_INPUT, nullptr, l) == 1);
    CHECK(eventfd_write(command, 1) == 0);
    CHECK(probe(0, nullptr, &events, &data) == 2);
    CHECK(events == ALOOPER_EVENT_INPUT && data == l);
    CHECK(eventfd_read(command, &value) == 0 && value == 1);
    CHECK(ALooper_addFd(l, command, 1, ALOOPER_EVENT_INPUT, nullptr, &command) == 1);
    idle();
    CHECK(ALooper_removeFd(l, command) == 1);
    CHECK(probe(0, nullptr, &events, &data) == ALOOPER_POLL_TIMEOUT);
    close(command);
}

void check_callbacks(ALooper* l) {
    int calls = 0;
    int counter = eventfd(1, EFD_CLOEXEC | EFD_NONBLOCK);
    auto replace = [](int fd, int mask, void* user) {
        CHECK(mask == ALOOPER_EVENT_INPUT);
        ++*static_cast<int*>(user);
        auto once = [](int, int, void* ptr) {
            ++*static_cast<int*>(ptr);
            return 0;
        };
        CHECK(ALooper_addFd(ALooper_forThread(), fd, 0, mask, once, user) == 1);
        return 0;
    };
    CHECK(ALooper_addFd(l, counter, ALOOPER_POLL_CALLBACK, ALOOPER_EVENT_INPUT, replace, &calls) == 1);
    CHECK(poll_once(0) == ALOOPER_POLL_CALLBACK && calls == 1);
    CHECK(ALooper_pollAll(0, nullptr, nullptr, nullptr) == ALOOPER_POLL_TIMEOUT && calls == 2);
    CHECK(ALooper_removeFd(l, counter) == 0);
    close(counter);
}

void check_poll_all_wake(ALooper* l) {
    int calls = 0;
    auto once = [](int, int, void* data) {
        ++*static_cast<int*>(data);
        return 0;
    };
    int counter = eventfd(1, EFD_NONBLOCK | EFD_CLOEXEC);
    CHECK(counter >= 0 && ALooper_addFd(l, counter, 0, ALOOPER_EVENT_INPUT, once, &calls) == 1);
    ALooper_wake(l);
    // pollAll may keep waiting after a callback, but never past a wake in
    // the same snapshot. An unlimited wait would otherwise block forever.
    CHECK(ALooper_pollAll(100, nullptr, nullptr, nullptr) == ALOOPER_POLL_WAKE);
    CHECK(calls == 1 && poll_once(0) == ALOOPER_POLL_TIMEOUT);

    CHECK(ALooper_addFd(l, counter, 0, ALOOPER_EVENT_INPUT, once, &calls) == 1);
    ALooper_wake(l);
    CHECK(poll_once(0) == ALOOPER_POLL_CALLBACK);
    CHECK(calls == 2 && poll_once(0) == ALOOPER_POLL_TIMEOUT);
    close(counter);

    AChoreographer_postFrameCallback64(AChoreographer_getInstance(),
        [](int64_t, void* data) { ++*static_cast<int*>(data); }, &calls);
    pollfd timer{stain_looper_frame_fd(), POLLIN, 0};
    CHECK(poll(&timer, 1, 500) == 1);
    ALooper_wake(l);
    CHECK(ALooper_pollAll(100, nullptr, nullptr, nullptr) == ALOOPER_POLL_WAKE);
    CHECK(calls == 3 && poll_once(0) == ALOOPER_POLL_TIMEOUT);
}

void check_nested_poll(ALooper* l) {
    int calls = 0;
    auto drain = [](int fd, int mask, void* data) {
        eventfd_t value;
        CHECK(mask == ALOOPER_EVENT_INPUT && eventfd_read(fd, &value) == 0 && value == 1);
        // The second descriptor stays registered after this nested poll.
        // Its original readiness must not be replayed in the outer poll.
        if (++*static_cast<int*>(data) == 1) CHECK(poll_once(0) == ALOOPER_POLL_CALLBACK);
        return 1;
    };
    int counters[] = {eventfd(1, EFD_CLOEXEC | EFD_NONBLOCK),
                      eventfd(1, EFD_CLOEXEC | EFD_NONBLOCK)};
    for (int fd : counters)
        CHECK(fd >= 0 && ALooper_addFd(l, fd, 0, ALOOPER_EVENT_INPUT, drain, &calls) == 1);
    CHECK(poll_once(0) == ALOOPER_POLL_CALLBACK && calls == 2);
    calls = 0;
    for (int fd : counters) CHECK(eventfd_write(fd, 1) == 0);
    stain_looper_dispatch_on_close();
    CHECK(calls == 2 && poll_once(0) == ALOOPER_POLL_TIMEOUT);
    for (int fd : counters) {
        CHECK(ALooper_removeFd(l, fd) == 1);
        close(fd);
    }
}

void check_queued_replacement(ALooper* l) {
    int counters[] = {eventfd(1, EFD_CLOEXEC | EFD_NONBLOCK),
                      eventfd(1, EFD_CLOEXEC | EFD_NONBLOCK)};
    for (int fd : counters)
        CHECK(fd >= 0 && ALooper_addFd(l, fd, 7, ALOOPER_EVENT_INPUT, nullptr, nullptr) == 1);
    int first;
    CHECK(ALooper_pollOnce(0, &first, nullptr, nullptr) == 7);
    int second = first == counters[0] ? counters[1] : counters[0];
    // Replace the still-queued identifier with a callback on the same fd.
    CHECK(ALooper_removeFd(l, first) == 1);
    auto once = [](int, int, void* data) {
        ++*static_cast<int*>(data);
        return 0;
    };
    int calls = 0;
    CHECK(ALooper_addFd(l, second, 0, ALOOPER_EVENT_INPUT, once, &calls) == 1);
    CHECK(poll_once(0) == ALOOPER_POLL_CALLBACK && calls == 1);
    CHECK(poll_once(0) == ALOOPER_POLL_TIMEOUT);
    for (int fd : counters) close(fd);
}


void check_close_callbacks(ALooper* l) {
    ALooper_wake(l);
    stain_looper_dispatch_on_close();
    CHECK(poll_once(0) == ALOOPER_POLL_WAKE);

    int calls = 0, frames = 0;
    auto keep_ready = [](int, int, void* data) {
        ++*static_cast<int*>(data);
        return 1;
    };
    int counter = eventfd(1, EFD_CLOEXEC | EFD_NONBLOCK);
    CHECK(counter >= 0 && ALooper_addFd(l, counter, 0, ALOOPER_EVENT_INPUT, keep_ready, &calls) == 1);
    AChoreographer_postFrameCallback64(AChoreographer_getInstance(),
        [](int64_t, void* data) { ++*static_cast<int*>(data); }, &frames);
    pollfd timer{stain_looper_frame_fd(), POLLIN, 0};
    CHECK(poll(&timer, 1, 500) == 1 && (timer.revents & POLLIN));
    stain_looper_dispatch_on_close();
    CHECK(calls == 1 && frames == 0);
    CHECK(ALooper_removeFd(l, counter) == 1);
    close(counter);
    CHECK(poll_once(0) == ALOOPER_POLL_CALLBACK && frames == 1);
}

void check_input_crosses_tick(ALooper* looper) {
    int counter = eventfd(1, EFD_CLOEXEC | EFD_NONBLOCK);
    CHECK(counter >= 0);
    int calls = 0;
    auto input = [](int fd, int, void* data) {
        eventfd_t value;
        CHECK(eventfd_read(fd, &value) == 0);
        AChoreographer_postFrameCallback64(AChoreographer_getInstance(),
            [](int64_t, void* ptr) { ++*static_cast<int*>(ptr); }, data);
        // Keep this handler active across the deadline, without assuming
        // anything about the starting phase of the display clock.
        pollfd timer{stain_looper_fd(), POLLIN, 0};
        CHECK(poll(&timer, 1, 500) == 1 && (timer.revents & POLLIN));
        CHECK(!*static_cast<int*>(data));
        return 0;
    };
    CHECK(ALooper_addFd(looper, counter, 0, ALOOPER_EVENT_INPUT, input, &calls) == 1);
    CHECK(poll_once(0) == ALOOPER_POLL_CALLBACK && calls == 1);
    CHECK(poll_once(0) == ALOOPER_POLL_TIMEOUT);
    close(counter);
}

void check_batch() {
    auto* c = AChoreographer_getInstance();
    struct Item {
        int index;
        int* next;
    };
    int next = 0;
    Item batch[12];
    int cancelled = 0;
    auto refresh = [](int64_t, void* ptr) { ++*static_cast<int*>(ptr); };
    for (int i = 0; i < 12; ++i) {
        if (i == 6) AChoreographer_registerRefreshRateCallback(c, refresh, &cancelled);
        batch[i] = {i, &next};
        AChoreographer_postFrameCallback64(c, [](int64_t, void* ptr) {
            const auto& item = *static_cast<Item*>(ptr);
            CHECK(item.index == (*item.next)++);
        }, &batch[i]);
    }
    // Removing a notification from the middle must preserve frame order.
    AChoreographer_unregisterRefreshRateCallback(c, refresh, &cancelled);
    while (next < 12) CHECK(poll_once(500) == ALOOPER_POLL_CALLBACK);
    CHECK(poll_once(0) == ALOOPER_POLL_TIMEOUT && !cancelled);
}

void check_frames(int64_t expected) {
    auto* c = AChoreographer_getInstance();
    CHECK(c && c == AChoreographer_getInstance());
    int64_t period = 0, cancelled = 0, frame_time = 0, delayed = 0, interval = 0;
    auto refresh = [](int64_t p, void* ptr) { *static_cast<int64_t*>(ptr) = p; };
    AChoreographer_registerRefreshRateCallback(c, refresh, &cancelled);
    AChoreographer_registerRefreshRateCallback(c, refresh, &period);
    AChoreographer_unregisterRefreshRateCallback(c, refresh, &cancelled);

    timespec start;
    CHECK(clock_gettime(CLOCK_MONOTONIC, &start) == 0);
    AChoreographer_postFrameCallbackDelayed64(c, refresh, &delayed, 40);
    AChoreographer_postVsyncCallback(c, [](const AChoreographerFrameCallbackData* d, void* ptr) {
        CHECK(AChoreographerFrameCallbackData_getFrameTimelinesLength(d) == 1);
        CHECK(AChoreographerFrameCallbackData_getPreferredFrameTimelineIndex(d) == 0);
        int64_t t = AChoreographerFrameCallbackData_getFrameTimeNanos(d);
        auto present = AChoreographerFrameCallbackData_getFrameTimelineExpectedPresentationTimeNanos(d, 0);
        CHECK(AChoreographerFrameCallbackData_getFrameTimelineDeadlineNanos(d, 0) == present);
        *static_cast<int64_t*>(ptr) = present - t;
    }, &interval);
    AChoreographer_postFrameCallback64(c, refresh, &frame_time);

    for (int i = 0; i < 5 && (!delayed || !period || !frame_time || !interval); ++i)
        CHECK(poll_once(500) == ALOOPER_POLL_CALLBACK);
    CHECK(period == expected && interval == expected && !cancelled && frame_time > 0);
    CHECK(frame_time % expected == 0 && delayed % expected == 0);
    CHECK(delayed >= start.tv_sec * 1'000'000'000 + start.tv_nsec + 40'000'000);
    AChoreographer_unregisterRefreshRateCallback(c, refresh, &period);
    CHECK(poll_once(25) == ALOOPER_POLL_TIMEOUT);

    // Earlier requests may share the armed display tick. Cross a tick
    // boundary too, then check that every callback kept its own deadline.
    int64_t times[32]{};
    CHECK(clock_gettime(CLOCK_MONOTONIC, &start) == 0);
    for (int i = 31; i >= 0; --i)
        AChoreographer_postFrameCallbackDelayed64(c, refresh, &times[i], i);
    while (std::ranges::find(times, 0) != std::end(times))
        CHECK(poll_once(500) == ALOOPER_POLL_CALLBACK);
    for (int i = 0; i < 32; ++i) {
        CHECK(times[i] >= start.tv_sec * 1'000'000'000 + start.tv_nsec + i * 1'000'000);
        CHECK(times[i] % expected == 0);
    }
    CHECK(poll_once(0) == ALOOPER_POLL_TIMEOUT);

    int64_t next_frame[2]{};
    std::thread worker([&] {
        std::this_thread::sleep_for(5ms);
        AChoreographer_postFrameCallback(c, [](long t, void* ptr) {
            auto* times = static_cast<int64_t*>(ptr);
            times[0] = t;
            AChoreographer_postFrameCallback64(AChoreographer_getInstance(), [](int64_t t, void* p) {
                *static_cast<int64_t*>(p) = t;
            }, times + 1);
        }, next_frame);
    });
    CHECK(poll_once(500) == ALOOPER_POLL_CALLBACK);
    worker.join();
    CHECK(next_frame[0] > frame_time && !next_frame[1]);
    CHECK(poll_once(500) == ALOOPER_POLL_CALLBACK);
    CHECK(next_frame[1] >= next_frame[0] + period);
}

void check_refresh_cancellation() {
    auto* c = AChoreographer_getInstance();
    int order = 0;
    auto refresh = [](int64_t, void* p) { CHECK(++*static_cast<int*>(p) == 2); };
    AChoreographer_registerRefreshRateCallback(c, refresh, &order);
    AChoreographer_postFrameCallback64(c, [](int64_t, void* p) {
        CHECK(++*static_cast<int*>(p) == 1);
    }, &order);
    // A replacement cannot claim its predecessor's slot ahead of that frame.
    AChoreographer_unregisterRefreshRateCallback(c, refresh, &order);
    AChoreographer_registerRefreshRateCallback(c, refresh, &order);
    while (order < 2) CHECK(poll_once(500) == ALOOPER_POLL_CALLBACK);
    AChoreographer_unregisterRefreshRateCallback(c, refresh, &order);

    struct Change {
        AChoreographer_refreshRateCallback callback;
        int calls;
    } change{[](int64_t, void* p) { ++static_cast<Change*>(p)->calls; }, 0};
    // Replacing a listener during dispatch also requires a separate delivery.
    AChoreographer_postFrameCallback64(c, [](int64_t, void* p) {
        auto cb = static_cast<Change*>(p)->callback;
        auto* clock = AChoreographer_getInstance();
        AChoreographer_unregisterRefreshRateCallback(clock, cb, p);
        AChoreographer_registerRefreshRateCallback(clock, cb, p);
    }, &change);
    AChoreographer_registerRefreshRateCallback(c, change.callback, &change);
    CHECK(poll_once(500) == ALOOPER_POLL_CALLBACK && !change.calls);
    CHECK(poll_once(500) == ALOOPER_POLL_CALLBACK && change.calls == 1);
    AChoreographer_unregisterRefreshRateCallback(c, change.callback, &change);

    // Removing the earliest notification must leave a later frame armed.
    int frames = 0;
    AChoreographer_registerRefreshRateCallback(c, refresh, &order);
    AChoreographer_postFrameCallbackDelayed64(c, [](int64_t, void* p) {
        ++*static_cast<int*>(p);
    }, &frames, 30);
    AChoreographer_unregisterRefreshRateCallback(c, refresh, &order);
    CHECK(poll_once(500) == ALOOPER_POLL_CALLBACK && frames == 1);

    // Canceling the last pending request must disarm its timer.
    AChoreographer_registerRefreshRateCallback(c, refresh, &order);
    AChoreographer_unregisterRefreshRateCallback(c, refresh, &order);
    CHECK(poll_once(25) == ALOOPER_POLL_TIMEOUT);
}

void check_mode_change() {
    auto* c = AChoreographer_getInstance();
    auto save = [](int64_t t, void* ptr) { *static_cast<int64_t*>(ptr) = t; };
    int64_t period = 0, delayed = 0;
    AChoreographer_registerRefreshRateCallback(c, save, &period);
    pollfd timer{stain_looper_fd(), POLLIN, 0};
    pollfd frame{stain_looper_frame_fd(), POLLIN, 0};
    CHECK(frame.fd >= 0 && frame.fd != timer.fd);
    CHECK(poll(&timer, 1, 500) == 1 && (timer.revents & POLLIN));
    CHECK(poll(&frame, 1, 0) == 1 && (frame.revents & POLLIN));
    CHECK(!period && poll_once(0) == ALOOPER_POLL_CALLBACK && period == 16'666'667);
    CHECK(poll(&timer, 1, 0) == 0 && poll(&frame, 1, 0) == 0);
    timespec start;
    CHECK(clock_gettime(CLOCK_MONOTONIC, &start) == 0);
    AChoreographer_postFrameCallbackDelayed64(c, save, &delayed, 30);
    stain_looper_set_refresh_rate(100.0f);
    CHECK(stain_refresh_rate() == 100.0f);
    CHECK(frame.fd == stain_looper_frame_fd());
    CHECK(poll_once(500) == ALOOPER_POLL_CALLBACK && period == 10'000'000);
    if (!delayed) CHECK(poll_once(500) == ALOOPER_POLL_CALLBACK);
    CHECK(delayed >= start.tv_sec * 1'000'000'000 + start.tv_nsec + 30'000'000);
    CHECK(delayed % period == 0);
    stain_looper_set_refresh_rate(100.0f);
    CHECK(poll_once(25) == ALOOPER_POLL_TIMEOUT);
    AChoreographer_unregisterRefreshRateCallback(c, save, &period);
}

void check_mode_change_during_callback() {
    stain_looper_set_refresh_rate(100.0f);
    struct State {
        std::binary_semaphore entered{0}, changed{0};
        int64_t periods[2]{};
        int calls = 0;
        static void refresh(int64_t period, void* data) {
            auto& s = *static_cast<State*>(data);
            CHECK(s.calls < 2);
            s.periods[s.calls++] = period;
            if (s.calls == 1) {
                s.entered.release();
                CHECK(s.changed.try_acquire_for(2s));
            } else {
                AChoreographer_unregisterRefreshRateCallback(AChoreographer_getInstance(), refresh, data);
            }
        }
    } state;
    std::thread worker([&] {
        CHECK(ALooper_prepare(0));
        AChoreographer_registerRefreshRateCallback(AChoreographer_getInstance(), State::refresh, &state);
        CHECK(poll_once(500) == ALOOPER_POLL_CALLBACK);
        CHECK(poll_once(500) == ALOOPER_POLL_CALLBACK);
        CHECK(poll_once(0) == ALOOPER_POLL_TIMEOUT);
    });
    CHECK(state.entered.try_acquire_for(2s));
    // Updating the mode on the UI thread must not wait for a worker's
    // listener. The listener may itself be waiting for the UI thread.
    stain_looper_set_refresh_rate(60.0f);
    state.changed.release();
    worker.join();
    CHECK(state.calls == 2 && state.periods[0] == 10'000'000 && state.periods[1] == 16'666'667);
}
}  // namespace

int main() {
    alarm(10);
    CHECK(stain_looper("ALooper_prepare") == reinterpret_cast<void*>(&ALooper_prepare));
    CHECK(stain_looper("AChoreographer_postFrameCallback64"));
    CHECK(!stain_looper("ALooper_unknown"));
    CHECK(!ALooper_forThread() && !AChoreographer_getInstance() && stain_looper_fd() == -1);
    CHECK(stain_looper_frame_fd() == -1);
    CHECK(poll_once(0) == ALOOPER_POLL_ERROR);
    stain_looper_dispatch_on_close();
    CHECK(!ALooper_forThread());
    auto* l = ALooper_prepare(ALOOPER_PREPARE_ALLOW_NON_CALLBACKS);
    CHECK(l && ALooper_prepare(0) == l && ALooper_forThread() == l);
    CHECK(stain_looper_frame_fd() == -1);
    check_wake(l);
    std::thread(check_first_ready, false).join();
    std::thread(check_first_ready, true).join();
    check_ids(l);
    std::thread(check_activity_worker).join();
    check_callbacks(l);
    check_poll_all_wake(l);
    check_nested_poll(l);
    check_queued_replacement(l);
    check_close_callbacks(l);
    CHECK(stain_refresh_rate() == 60.0f);
    check_frames(16'666'667);
    check_refresh_cancellation();
    check_mode_change();
    check_frames(10'000'000);
    std::thread new_owner([] {
        CHECK(ALooper_prepare(0));
        CHECK(poll_once(0) == ALOOPER_POLL_TIMEOUT);
        int frames = 0;
        AChoreographer_postFrameCallback64(AChoreographer_getInstance(),
            [](int64_t, void* ptr) { ++*static_cast<int*>(ptr); }, &frames);
        pollfd ready{stain_looper_fd(), POLLIN, 0};
        CHECK(poll(&ready, 1, 500) == 1);
        CHECK(poll_once(0) == ALOOPER_POLL_CALLBACK && frames == 1);
        check_frames(10'000'000);
    });
    new_owner.join();
    check_mode_change_during_callback();
    for (float hz : {60.0f, 100.0f, 144.0f, 240.0f}) {
        stain_looper_set_refresh_rate(hz);
        check_input_crosses_tick(l);
        check_batch();
    }
    check_frames(4'166'667);
    for (float invalid : {0.0f, -1.0f, std::numeric_limits<float>::infinity(),
                          std::numeric_limits<float>::quiet_NaN()}) {
        stain_looper_set_refresh_rate(59.94f);
        CHECK(stain_refresh_rate() == 59.94f);
        stain_looper_set_refresh_rate(invalid);
        CHECK(stain_refresh_rate() == 60.0f);
    }
    check_frames(16'666'667);
}
