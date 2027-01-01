#include "runtime.h"

#include <cassert>
#include <initializer_list>

// Exercise calls back into the shared Blood runtime while its event loop
// is active. Each pass delivers a frame, an early input wake, then a frame.
namespace {
struct {
    int pumps, rate_changes, ticks, polls, checkpoints, announcements, reports;
    int clock_reads, ready_reads, frame_reads;
} calls;
}

extern "C" {
bool stain_loop_pump() noexcept { return ++calls.pumps <= 3; }
float stain_loop_refresh() noexcept { return 120; }
void stain_loop_set_refresh(float hz) noexcept {
    assert(hz == 120);
    ++calls.rate_changes;
}
bool stain_loop_wait() noexcept { return calls.pumps == 2; }
void stain_loop_poll() noexcept { ++calls.polls; }
void stain_loop_tick() noexcept {
    auto layout = stain_surface_layout(637, 496, 1100, 716, 75);
    assert(!stain_last_trap_code() && layout.width == 825 && layout.height == 537);
    ++calls.ticks;
}
void stain_loop_checkpoint(bool finish) noexcept {
    const uint32_t intervals[] = {3000, 0, 5000};
    auto summary = stain_meter_summary(intervals, 3, 120);
    assert(!stain_last_trap_code() && summary.frames == 2 && summary.elapsed_us == 8000);
    assert(finish == (calls.checkpoints == 2));
    ++calls.checkpoints;
}
uint64_t stain_loop_now_ns() noexcept { ++calls.clock_reads; return 1000 + 100 * calls.pumps; }
bool stain_loop_ready() noexcept { ++calls.ready_reads; return true; }
void stain_loop_announce(uint64_t elapsed) noexcept {
    assert(elapsed == 600);
    ++calls.announcements;
}
uint64_t stain_loop_frames() noexcept { ++calls.frame_reads; return calls.ticks; }
void stain_loop_report(bool ready, uint64_t frames) noexcept {
    assert(ready && frames == 2);
    ++calls.reports;
}
}

int main() {
    for (bool smoke : {false, true}) {
        calls = {};
        int status = stain_runtime_run(60, smoke, 500);
        assert(!stain_last_trap_code() && status == 0);
        assert(calls.rate_changes == 1 && calls.ticks == 2 && calls.polls == 1);
        assert(calls.checkpoints == 3 && calls.announcements == smoke && calls.reports == smoke);
        assert(calls.clock_reads == (smoke ? 5 : 0));
        assert(calls.ready_reads == (smoke ? 2 : 0) && calls.frame_reads == smoke);
    }
}
