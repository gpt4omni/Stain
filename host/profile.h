#pragma once

#include <atomic>
#include <chrono>
#include <cstdint>
#include <optional>

namespace stain::profile {
// Only fixed stage names and aggregate numbers go into a profile. Scopes may
// overlap or nest. Their wall times include waits and are not additive CPU time.
enum class Stage {
    Startup, Load, Configure, Tick, Message, Input, MouseLock, Session, Java, Join,
    Pump, Poll, Wait, FrameCallback, FrameDelay, DisplayWake, PostedWake, LooperWake, WaitOverrun, WorkerWait,
    Present, AcquireImage, Submit, FenceWait, SwapchainCreate, DisplayResize,
    QueueIdle, DeviceIdle, SemaphoreWait, GraphicsPipelines, Resolve,
    AssetIndex, AssetHit, AssetMiss, Mapped, Deflate, Inflate, Convert, Shutdown,
    Count
};

namespace detail {
inline std::atomic<bool> active{};
alignas(64) inline std::atomic<uint64_t> untimed_polls{};
void add(Stage, uint64_t units) noexcept;
void record(Stage, uint64_t elapsed_ns) noexcept;
}

// Configured before client threads start. Disabled scopes never read a clock.
inline bool enabled() noexcept { return detail::active.load(std::memory_order_relaxed); }

// Accumulate stage-specific units (bytes, events, etc.) independently of spans.
inline void add(Stage stage, uint64_t units = 1) noexcept {
    if (stage != Stage::Count && enabled()) detail::add(stage, units);
}

// Attribute one completed span to the reporting interval in which it ended.
inline void record(Stage stage, uint64_t elapsed_ns) noexcept {
    if (stage != Stage::Count && enabled()) detail::record(stage, elapsed_ns);
}

// Use as the argument to Scope. A worker can poll millions of times per
// second. Count every call, but time one in 64 nonblocking worker polls.
// Poll ns and max_ns cover timed_count calls only, without extrapolation.
inline Stage poll_stage(int timeout_ms, bool worker = true) noexcept {
    if (!enabled()) [[likely]] return Stage::Count;
    thread_local unsigned sequence;
    if (!worker || timeout_ms || (sequence++ & 63) == 0) return Stage::Poll;
    detail::untimed_polls.fetch_add(1, std::memory_order_relaxed);
    return Stage::Count;
}

class Scope {
    using Clock = std::chrono::steady_clock;
    Stage stage;
    Clock::time_point start;
public:
    explicit Scope(Stage id) noexcept : stage(Stage::Count) {
        if (id != Stage::Count && enabled()) [[unlikely]] {
            stage = id;
            start = Clock::now();
        }
    }
    Scope(const Scope&) = delete;
    Scope& operator=(const Scope&) = delete;
    // Keep disabled scopes in registers even across calls that can unwind.
    [[gnu::always_inline]] ~Scope() {
        if (stage != Stage::Count) [[unlikely]]
            record(stage, std::chrono::duration_cast<std::chrono::nanoseconds>(Clock::now() - start).count());
    }
};

// Called only by the meter. These strings are fixed phase labels, never text
// from a client. The build code is a validated positive integer or "null".
struct Snapshot {
    uint64_t total_frames{};
    double first_present_ms{};
    int render_width{}, render_height{};
    const char* phase = "startup";
    bool game_loaded{};
    const char* join_status = "unknown";
    std::optional<uint64_t> join_duration_ms;
    uint64_t vulkan_presents{}, egl_presents{};
    std::chrono::steady_clock::time_point last_present{};
    int output_width{}, output_height{};
    int logical_width{}, logical_height{};
    int applied_scale_pct{};
};

void start(const char* build_code);
// The UI thread selects the native window backend and publishes the report.
enum class Backend { Unknown, Wayland, X11 };
void set_display(Backend);
// The latest successful VkSwapchainCreateInfoKHR request. A zero minimum
// means no request has been observed yet. Present mode zero is valid.
struct SwapchainRequest {
    uint32_t min_images, present_mode;
};
void set_swapchain(SwapchainRequest) noexcept;
// The frame meter serializes these three operations under its sampling lock.
// Samples are rounded microseconds. Percentiles and frame_tail_1pct_us use
// the retained frame_count. Maxima and threshold counts include overflow.
void interval(uint32_t us, std::chrono::steady_clock::time_point completion = {}) noexcept;
void buffer_mismatch() noexcept;
// Only the UI thread that called start() can cut a batch.
// An overdue periodic cut can return false on contention. No counters
// advance in that case and deadline() remains due for the next UI tick.
bool cut(bool finish) noexcept;
// Only the UI thread publishes, outside the sampling lock. Profile rows
// include CPU and involuntary switch deltas for the process and main thread.
// The latter are null without two valid main-thread measurements. CPU times
// exclude the waiting time included in stage spans. The main thread samples
// its policy here. The presenter samples its own at the first measured gap.
std::chrono::steady_clock::time_point deadline() noexcept;
void publish(const Snapshot&);
} // namespace stain::profile
