#include "profile.h"
#include <json-c/json.h>

#include <cassert>
#include <cmath>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <memory>
#include <sched.h>
#include <string>
#include <sys/stat.h>
#include <thread>

namespace fs = std::filesystem;
using namespace stain::profile;

namespace {
using Json = std::unique_ptr<json_object, decltype(&json_object_put)>;

Json row(std::ifstream& file) {
    std::string line;
    assert(std::getline(file, line));
    Json value(json_tokener_parse(line.c_str()), json_object_put);
    assert(value && json_object_is_type(value.get(), json_type_object));
    return value;
}

json_object* field(json_object* object, const char* key) {
    json_object* value{};
    assert(json_object_object_get_ex(object, key, &value));
    return value;
}

double number(json_object* object, const char* key) {
    auto value = field(object, key);
    assert(json_object_is_type(value, json_type_int) || json_object_is_type(value, json_type_double));
    return json_object_get_double(value);
}

void check_budget(json_object* report, uint64_t excess, uint64_t spare, uint64_t beyond_twice) {
    assert(number(report, "frame_excess_us") == excess);
    assert(number(report, "frame_spare_us") == spare);
    assert(number(report, "frame_excess_twice_us") == beyond_twice);
}

void check_tail(json_object* report, uint64_t tail_us, uint64_t over_100ms) {
    auto tail = field(report, "frame_tail_1pct_us");
    auto over = field(report, "frames_over_100ms");
    assert(json_object_is_type(tail, json_type_int) && json_object_get_uint64(tail) == tail_us);
    assert(json_object_is_type(over, json_type_int) && json_object_get_uint64(over) == over_100ms);
}

void check_interval(json_object* report, uint64_t presents, uint64_t total) {
    auto wall = number(report, "interval_ms");
    assert(wall > 0 && number(report, "elapsed_ms") >= wall);
    assert(number(report, "schema") == 1 && number(report, "build_code") == 42);
    assert(number(report, "fps_target") == 480 && number(report, "requested_scale_pct") == 75);
    assert(number(report, "presents") == presents && number(report, "total_frames") == total);
    assert(std::abs(number(report, "fps") - presents * 1000. / wall) <= .000001);
    assert(number(report, "user_ms") >= 0 && number(report, "system_ms") >= 0);
    if (field(report, "machine_busy_ms")) assert(number(report, "machine_busy_ms") >= 0);
    assert(number(report, "ui_user_ms") >= 0 && number(report, "ui_system_ms") >= 0);
    assert(number(report, "voluntary_cs") >= 0 && number(report, "involuntary_cs") >= 0);
    if (field(report, "rss_mib")) {
        auto rss = number(report, "rss_mib");
        assert(rss > 0 && number(report, "peak_rss_mib") >= rss);
    }
    // No renderer was started in this process.
    assert(!field(report, "gpu_busy_pct") && !field(report, "gpu_busy_source"));
    assert(json_object_object_length(field(report, "stages")) == int(Stage::Count));
}
} // namespace

int main() {
    char tmp[] = "/tmp/stain-profile-XXXXXX";
    assert(mkdtemp(tmp));
    fs::path dir(tmp), path = dir / "trace.jsonl";
    unsetenv("STAIN_TRACE_FILE");
    start("42");
    assert(!enabled() && !cut(true));
    { Scope disabled(Stage::Tick); }
    add(Stage::AssetHit);
    record(Stage::Load, 99);

    // Existing files and symlinks are never followed or replaced.
    std::ofstream(path) << "original";
    setenv("STAIN_TRACE_FILE", path.c_str(), 1);
    start("42");
    assert(!enabled() && fs::file_size(path) == 8);
    fs::remove(path);
    fs::create_symlink(dir / "elsewhere", path);
    start("42");
    assert(!enabled() && fs::is_symlink(path) && !fs::exists(dir / "elsewhere"));
    fs::remove(path);
    setenv("STAIN_FPS_TARGET", "480", 1);
    setenv("STAIN_RENDER_SCALE", "75", 1);
    start("42");
    // The request belongs to this launch, even before any renderer starts.
    unsetenv("STAIN_FPS_TARGET");
    unsetenv("STAIN_RENDER_SCALE");
    struct stat st{};
    assert(enabled() && stat(path.c_str(), &st) == 0 && (st.st_mode & 0777) == 0600);
    assert(cut(true));
    publish({});
    std::ifstream file(path);
    auto first = row(file);
    check_interval(first.get(), 0, 0);
    assert(!field(first.get(), "present_policy") && !field(first.get(), "present_priority"));
    assert(!field(first.get(), "display_backend"));
    assert(!field(first.get(), "applied_scale_pct"));
    assert(!number(first.get(), "logical_width") && !number(first.get(), "output_height"));
    assert(!field(first.get(), "first_present_ms") && !field(first.get(), "join_duration_ms"));
    assert(!field(first.get(), "p50_ms") && !field(first.get(), "p95_ms") &&
           !field(first.get(), "p99_ms") && !field(first.get(), "max_ms"));
    assert(!field(first.get(), "present_age_ms") && !field(first.get(), "max_frame_end_ms"));
    assert(!number(first.get(), "frames_over_target") && !number(first.get(), "frames_over_60hz"));
    check_budget(first.get(), 0, 0, 0);
    check_tail(first.get(), 0, 0);
    auto stages = field(first.get(), "stages");
    for (auto name : {"tick", "asset_hit", "load"}) {
        assert(!number(field(stages, name), "count"));
        assert(!number(field(stages, name), "units"));
    }

    std::thread workers[4];
    for (unsigned i = 0; i < 4; ++i) {
        workers[i] = std::thread([i] {
            for (unsigned n = 0; n < 100; ++n) {
                record(Stage::Present, i + 1);
                add(Stage::Mapped, 16);
            }
        });
    }
    for (auto& worker : workers) worker.join();
    record(Stage::FenceWait, 57);
    { Scope tick(Stage::Tick); }
    for (int i = 0; i < 128; ++i) {
        Scope worker_poll(poll_stage(0, true));
    }
    { Scope main_poll(poll_stage(0, false)); }
    { Scope blocking_poll(poll_stage(-1, true)); }
    { Scope finite_poll(poll_stage(5, true)); }
    for (int us = 100000; us > 0; us -= 1000) interval(us);
    buffer_mismatch();
    assert(cut(true));
    // An interval collected during publication belongs to the next batch.
    interval(1234);
    // Worker records after the cut must stay with the next frame batch.
    std::thread([] {
        record(Stage::Join, 73);
        add(Stage::AssetMiss, 7);
        for (unsigned i = 0; i < 65; ++i) {
            Scope poll(poll_stage(0));
        }
    }).join();
    Snapshot snapshot{101, 0.25, 1920, 1080, "game", true, "loaded", 73};
    snapshot.logical_width = 1280;
    snapshot.logical_height = 720;
    snapshot.output_width = 2560;
    snapshot.output_height = 1440;
    snapshot.applied_scale_pct = 75;
    set_display(Backend::Wayland);
    publish(snapshot);
    auto game = row(file);
    assert(std::string(json_object_get_string(field(game.get(), "display_backend"))) == "wayland");
    check_interval(game.get(), 101, 101);
    if (sched_getscheduler(0) == SCHED_OTHER) {
        assert(json_object_is_type(field(game.get(), "present_policy"), json_type_string));
        assert(std::string(json_object_get_string(field(game.get(), "present_policy"))) == "other");
        assert(number(game.get(), "present_priority") == 0);
    }
    assert(number(game.get(), "first_present_ms") == .25 && number(game.get(), "join_duration_ms") == 73);
    assert(number(game.get(), "render_width") == 1920 && number(game.get(), "render_height") == 1080);
    assert(number(game.get(), "logical_width") == 1280 && number(game.get(), "logical_height") == 720);
    assert(number(game.get(), "output_width") == 2560 && number(game.get(), "output_height") == 1440);
    assert(number(game.get(), "applied_scale_pct") == 75);
    assert(json_object_get_boolean(field(game.get(), "game_loaded")));
    assert(number(game.get(), "frame_count") == 100 && number(game.get(), "buffer_mismatches") == 1);
    assert(number(game.get(), "p50_ms") == 50 && number(game.get(), "p95_ms") == 95);
    assert(number(game.get(), "p99_ms") == 99 && number(game.get(), "max_ms") == 100);
    assert(number(game.get(), "frames_over_target") == 98 && number(game.get(), "frames_over_60hz") == 84);
    check_budget(game.get(), 4842866, 1166, 4640064);
    check_tail(game.get(), 100000, 0); // Exactly 100 ms is not over the threshold.
    stages = field(game.get(), "stages");
    assert(number(field(stages, "fence_wait"), "ns") == 57);
    auto present = field(stages, "present");
    assert(number(present, "count") == 400 && number(present, "ns") == 1000 && number(present, "max_ns") == 4);
    assert(number(field(stages, "mapped"), "units") == 6400);
    assert(number(field(stages, "tick"), "count") == 1);
    assert(!number(field(stages, "join"), "count"));
    assert(!number(field(stages, "asset_miss"), "units"));
    auto poll = field(stages, "poll");
    assert(number(poll, "count") == 131 && number(poll, "timed_count") == 5);

    ++snapshot.total_frames;
    assert(cut(true));
    set_display(Backend::X11);
    snapshot.output_width = snapshot.render_width;
    snapshot.output_height = snapshot.render_height;
    snapshot.applied_scale_pct = 100;
    publish(snapshot);
    auto next = row(file);
    assert(std::string(json_object_get_string(field(next.get(), "display_backend"))) == "x11");
    check_interval(next.get(), 1, 102);
    assert(number(next.get(), "applied_scale_pct") == 100 && number(next.get(), "output_width") == 1920);
    assert(number(next.get(), "frame_count") == 1 && number(next.get(), "p50_ms") == 1.234);
    assert(number(next.get(), "buffer_mismatches") == 0);
    check_budget(next.get(), 0, 849, 0);
    check_tail(next.get(), 1234, 0);
    stages = field(next.get(), "stages");
    assert(!number(field(stages, "present"), "count") && !number(field(stages, "mapped"), "units"));
    assert(number(field(stages, "join"), "count") == 1 && number(field(stages, "join"), "ns") == 73);
    assert(number(field(stages, "asset_miss"), "units") == 7);
    poll = field(stages, "poll");
    assert(number(poll, "count") == 65 && number(poll, "timed_count") == 2);
    assert(!number(field(stages, "fence_wait"), "count"));

    for (unsigned i = 0; i < 8999; ++i) interval(4200);
    snapshot.last_present = std::chrono::steady_clock::now();
    interval(1000000, snapshot.last_present);
    snapshot.total_frames += 9000;
    assert(cut(true));
    publish(snapshot);
    auto overflow = row(file);
    check_interval(overflow.get(), 9000, 9102);
    assert(number(overflow.get(), "frame_count") == 8192);
    assert(number(overflow.get(), "frame_overflow") == 808);
    assert(number(overflow.get(), "max_ms") == 1000);
    assert(std::abs(number(overflow.get(), "max_frame_end_ms") +
                    number(overflow.get(), "present_age_ms") - number(overflow.get(), "elapsed_ms")) < .000002);
    assert(number(overflow.get(), "frames_over_target") == 9000);
    check_budget(overflow.get(), 20048800, 0, 1301800);
    assert(number(overflow.get(), "frames_over_60hz") == 1);
    // The 1 s overflow contributes to threshold counts and max, but the
    // tail is the longest 82 of the 8,192 retained frame intervals.
    check_tail(overflow.get(), 82 * 4200, 1);

    for (auto us : {2083, 2084, 16667, 16668}) interval(us);
    snapshot.total_frames += 4;
    assert(cut(true));
    publish(snapshot);
    auto edges = row(file);
    assert(number(edges.get(), "frames_over_target") == 3 && number(edges.get(), "frames_over_60hz") == 1);
    check_budget(edges.get(), 29170, 0, 25003);
    check_tail(edges.get(), 16668, 0);
    assert(!field(edges.get(), "max_frame_end_ms"));

    // At 101 samples, p99 is included in the tail. Exercise a 64-bit sum
    // and a strict 100 ms boundary in the same unsorted batch.
    interval(100001);
    for (unsigned i = 0; i < 98; ++i) interval(1000);
    interval(UINT32_MAX);
    interval(100000);
    snapshot.total_frames += 101;
    assert(cut(true));
    publish(snapshot);
    auto tail = row(file);
    assert(number(tail.get(), "p50_ms") == 1 && number(tail.get(), "p95_ms") == 1);
    assert(number(tail.get(), "p99_ms") == 100.001);
    check_tail(tail.get(), uint64_t{UINT32_MAX} + 100001, 2);

    auto first_end = std::chrono::steady_clock::now();
    interval(300, first_end);
    snapshot.last_present = std::chrono::steady_clock::now();
    interval(300, snapshot.last_present);
    snapshot.total_frames += 2;
    assert(cut(true));
    publish(snapshot);
    auto tied = row(file);
    assert(number(tied.get(), "max_frame_end_ms") <= number(tied.get(), "elapsed_ms"));
    assert(cut(true));
    publish(snapshot);
    auto empty = row(file);
    assert(!field(empty.get(), "present_policy") && !field(empty.get(), "present_priority"));
    assert(!field(empty.get(), "max_frame_end_ms") && number(empty.get(), "present_age_ms") >= 0);
    check_budget(empty.get(), 0, 0, 0);
    check_tail(empty.get(), 0, 0);
    if (field(first.get(), "peak_rss_mib"))
        assert(number(empty.get(), "peak_rss_mib") >= number(first.get(), "peak_rss_mib"));

    // A row with every counter populated can exceed the initial JSON
    // buffer. Preserve full-width unsigned values through the last stage.
    for (int i = 0; i < int(Stage::Count); ++i) {
        record(Stage(i), UINT64_MAX);
        add(Stage(i), UINT64_MAX);
    }
    assert(cut(true));
    publish(snapshot);
    auto large = row(file);
    auto last = field(field(large.get(), "stages"), "shutdown");
    for (auto key : {"ns", "max_ns", "units"})
        assert(json_object_get_uint64(field(last, key)) == UINT64_MAX);
    assert(file.peek() == EOF);
    fs::remove(path);
    assert(fs::remove(dir));
}
