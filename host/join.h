#pragma once
#include <atomic>
#include <cstdint>

// One snapshot keeps the phase, attempt and four observations consistent.
struct alignas(8) StainFrameState {
    enum class Phase : uint16_t { Startup, Menu, Joining, Game, Failed, Left };
    Phase phase{};
    uint16_t flags{};
    unsigned attempt{};
    bool operator==(const StainFrameState&) const = default;
};
static_assert(std::atomic<StainFrameState>::is_always_lock_free);

namespace stain::join {
enum Flag : uint16_t { Network = 1, Unsupported = 2, Resolver = 4, Failed = 8 };
inline std::atomic<StainFrameState> state{};
inline bool enabled{}; // Configured before starting any client threads.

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
