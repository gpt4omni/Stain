#pragma once
#include "profile.h"
#include <atomic>
#include <chrono>
#include <cstdint>
#include <mutex>
#include <optional>

// Keep phase and per-attempt observations in one lock-free word.
struct alignas(8) StainFrameState {
    enum class Phase : uint16_t { Startup, Menu, Joining, Game, Failed, Left };
    Phase phase{};
    uint16_t flags{};
    unsigned attempt{};
    bool operator==(const StainFrameState&) const = default;
};
static_assert(std::atomic<StainFrameState>::is_always_lock_free);

namespace stain::join {
enum Flag : uint16_t {
    Network = 1, Unsupported = 2, Resolver = 4, Failed = 8, Resources = 16, Window = 32,
    AssetNormalized = 64
};
inline std::atomic<StainFrameState> state{};
inline bool enabled{}; // Configured before starting any client threads.

struct Snapshot {
    StainFrameState status;
    std::optional<uint64_t> duration_ms;
    StainFrameState::Phase outcome{};
};

struct Timing {
    using Clock = std::chrono::steady_clock;
    Clock::time_point start{};
    std::optional<uint64_t> duration_ms;
    StainFrameState::Phase outcome{};

    // Freeze at the first outcome. A later leave after gameplay or an error
    // following a stop must not add session time to a completed join.
    void update(StainFrameState::Phase from, StainFrameState::Phase to, Clock::time_point now) {
        using Phase = StainFrameState::Phase;
        if (to == Phase::Joining) {
            start = now;
            duration_ms.reset();
            outcome = Phase::Startup;
        } else if (from == Phase::Joining) {
            duration_ms = std::chrono::duration_cast<std::chrono::milliseconds>(now - start).count();
            outcome = to;
            profile::record(profile::Stage::Join, std::chrono::duration_cast<std::chrono::nanoseconds>(now - start).count());
        }
    }
};

// Only meter-mode callbacks and the report reader share this lock. Frame
// presentation and observation flags continue to use the atomic word alone.
inline std::mutex timing_mutex;
inline Timing timing;

inline bool transition(StainFrameState& expected, StainFrameState next) {
    if (!enabled) return state.compare_exchange_weak(expected, next);
    std::lock_guard guard(timing_mutex);
    if (!state.compare_exchange_weak(expected, next)) return false;
    timing.update(expected.phase, next.phase, Timing::Clock::now());
    return true;
}

inline Snapshot snapshot_locked() {
    auto current = state.load();
    if (!enabled || !current.attempt) return {current, std::nullopt};
    return {current, timing.duration_ms, timing.outcome};
}

inline Snapshot snapshot() {
    std::lock_guard guard(timing_mutex);
    return snapshot_locked();
}

// The meter holds its sampling lock. Capture a completed join and its
// profile span in the same reporting interval, even on a worker callback.
struct Checkpoint {
    Snapshot snapshot;
    bool profile_ready{};
};
inline std::optional<Checkpoint> checkpoint(bool finish) {
    // A periodic checkpoint already holds the sampling lock. Never make
    // a presenter wait on a preempted join callback through that lock.
    std::unique_lock guard(timing_mutex, std::defer_lock);
    if (finish) guard.lock();
    else if (!guard.try_lock()) return {};
    return Checkpoint{snapshot_locked(), profile::cut(finish)};
}

// Bind a possible failure to the attempt in which the call began. Never
// attach a delayed result to another join, or change a finished snapshot.
inline unsigned note(Flag flag, unsigned attempt = 0) {
    if (!enabled) return 0;
    auto s = state.load();
    if (!attempt) attempt = s.attempt;
    while (s.phase == StainFrameState::Phase::Joining && s.attempt == attempt) {
        if (s.flags & flag) return attempt;
        auto updated = s;
        updated.flags |= flag;
        if (state.compare_exchange_weak(s, updated)) return attempt;
    }
    return 0;
}
} // namespace stain::join
