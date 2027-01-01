#include "java.h"
#include "display.h"
#include "platform.h"

#include <atomic>
#include <barrier>
#include <cassert>
#include <chrono>
#include <cmath>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <future>
#include <string>
#include <sys/stat.h>
#include <thread>

namespace fs = std::filesystem;
namespace {
using Phase = StainFrameState::Phase;
auto& state = stain::join::state;
float refresh_hz;
int render_width = 1280, output_width = 1920;
std::atomic<unsigned> display_reads{};
unsigned revision;
bool change_during_read;
bool load_during_read;

void transition(StainFrameState next) {
    auto previous = state.load();
    while (!stain::join::transition(previous, next)) {}
}

double number(const std::string& report, const std::string& field) {
    const auto key = "\"" + field + "\":";
    auto pos = report.find(key);
    assert(pos != std::string::npos);
    return std::stod(report.substr(pos + key.size()));
}

std::string read_report(const fs::path& path) {
    struct stat info{};
    assert(stat(path.c_str(), &info) == 0 && (info.st_mode & 0777) == 0600);
    std::ifstream file(path);
    std::string json;
    assert(std::getline(file, json));
    return json;
}

std::string check(const fs::path& path, const std::string& phase, int total, int intervals,
                  bool current = true) {
    auto json = read_report(path);
    assert(json.find(stain::join::enabled ? "\"build_code\":9223372036854775807,"
                                         : "\"build_code\":null,") != std::string::npos);
    assert(json.find("\"phase\":\"" + phase + "\"") != std::string::npos);
    assert(json.find(phase == "game" ? "\"game_loaded\":true" : "\"game_loaded\":false") != std::string::npos);
    if (path.filename() == "game.json") {
        assert(json.find("sample_current") == std::string::npos);
        assert(number(json, "run_game_max_ms") >= number(json, "max_ms"));
        assert(number(json, "run_game_max_end_ms") >= number(json, "run_game_max_ms"));
    } else {
        assert(json.find("run_game_") == std::string::npos);
        assert(json.find(current ? "\"sample_current\":true" : "\"sample_current\":false") != std::string::npos);
    }
    if (path.filename() == "game.json" || !stain::join::enabled) {
        assert(json.find("buffer_presents") == std::string::npos);
        assert(json.find("resources_unsupported") == std::string::npos);
        assert(json.find("window_unsupported") == std::string::npos);
        assert(json.find("asset_lookup_normalized") == std::string::npos);
        assert(json.find("join_duration_ms") == std::string::npos);
        assert(json.find("join_outcome") == std::string::npos);
        assert(json.find("join_saved") == std::string::npos);
    }
    assert(json.find("\"total_frames\":" + std::to_string(total) + ",") != std::string::npos);
    assert(json.find("\"frames\":" + std::to_string(intervals) + ",") != std::string::npos);
    assert(json.find("\"fps\":") != std::string::npos && json.find("\"p99_ms\":") != std::string::npos);
    auto elapsed = number(json, "elapsed_ms");
    assert(elapsed > 0);
    auto fps = number(json, "fps");
    assert(std::abs(fps - intervals * 1000.0 / elapsed) <= 0.00000051);
    auto low = number(json, "low_1pct_fps");
    assert(low > 0 && low <= fps);
    if (intervals == 1) assert(low == fps && elapsed == number(json, "max_ms"));
    return json;
}

void present() {
    // Guarantee distinct timestamps without relying on scheduler latency.
    using namespace std::chrono;
    auto start = steady_clock::now();
    while (steady_clock::now() - start < microseconds(2)) {}
    if (stain_meter_present) stain_meter_present(revision, render_width, 720, StainPresenter::Vulkan);
    else stain_present();
}

void check_concurrent_presents() {
    const auto before = stain_frames();
    auto submit = [] {
        for (int i = 0; i < 1024; ++i) stain_present();
    };
    std::thread worker(submit);
    submit();
    worker.join();
    assert(stain_frames() == before + 2048);
}

constexpr int concurrent_swaps = 1024;
void check_concurrent_meter(const fs::path& frames, const fs::path& game) {
    // Checkpoint while both APIs are presenting. Even a partial batch must
    // describe a single point in time in the live and archived reports.
    const auto prior = stain_frames();
    revision += 2;
    present();
    present();
    std::barrier round(3);
    constexpr int batches = 4;
    auto submit = [&](StainPresenter api) {
        const unsigned width = render_width - (api == StainPresenter::EGL);
        for (int i = 0; i < batches; ++i) {
            round.arrive_and_wait();
            for (int j = 0; j < concurrent_swaps / batches; ++j)
                stain_meter_present(revision, width, 720, api);
            round.arrive_and_wait();
        }
    };
    std::thread vulkan(submit, StainPresenter::Vulkan), egl(submit, StainPresenter::EGL);
    for (int i = 0; i < batches; ++i) {
        round.arrive_and_wait();
        stain_checkpoint(true);
        round.arrive_and_wait();
        auto live = read_report(frames);
        auto archived = read_report(game);
        assert(number(live, "total_frames") == number(archived, "total_frames"));
        assert(number(live, "elapsed_ms") == number(archived, "elapsed_ms"));
        assert(number(live, "buffer_presents") == number(live, "total_frames") - prior);
    }
    vulkan.join();
    egl.join();
    stain_checkpoint(true);
    assert(stain_frames() == prior + 2 + 2 * concurrent_swaps);
    auto live = check(frames, "game", stain_frames(), 1024);
    assert(number(live, "buffer_presents") == 2 + 2 * concurrent_swaps);
    assert(number(live, "buffer_mismatches") == concurrent_swaps);
    assert(number(live, "buffer_unknown") == 0);
}

void check_buffers(const fs::path& frames) {
    transition({Phase::Left, 0, state.load().attempt});
    render_width = output_width = 1114;
    refresh_hz = 100;
    revision += 2;
    present();
    present();
    stain_checkpoint(true);
    auto menu = check(frames, "menu", stain_frames(), 1);
    assert(number(menu, "buffer_presents") == 2 && number(menu, "buffer_mismatches") == 0);
    assert(number(menu, "buffer_width") == 1114 && number(menu, "buffer_height") == 720);

    // Two resizes with no new frames. Even a previously stale timing
    // window must update the target while retaining the measured size.
    for (int width : {637, 1119}) {
        revision += 2;
        render_width = width;
        stain_checkpoint(true);
        auto stopped = check(frames, "menu", stain_frames(), 1, false);
        assert(number(stopped, "render_width") == 1114);
        assert(number(stopped, "target_width") == width && number(stopped, "target_height") == 720);
        assert(number(stopped, "buffer_presents") == 0);
        assert(stopped.find("\"buffer_width\":null,\"buffer_height\":null") != std::string::npos);
    }
    stain_meter_present(revision - 2, 1114, 720, StainPresenter::Vulkan); // Previous revision.
    stain_meter_present(revision, 637, 496, StainPresenter::EGL);
    stain_checkpoint(true);
    auto old = read_report(frames);
    assert(number(old, "buffer_presents") == 1 && number(old, "buffer_mismatches") == 1);
    assert(number(old, "buffer_width") == 637 && number(old, "buffer_height") == 496);
    stain_meter_present(revision, 0, 0, StainPresenter::EGL);
    stain_checkpoint(true);
    auto unknown = read_report(frames);
    assert(number(unknown, "buffer_presents") == 2 && number(unknown, "buffer_unknown") == 1);
    assert(unknown.find("\"buffer_width\":null,\"buffer_height\":null") != std::string::npos);
    present();
    stain_checkpoint(true);
    auto settled = read_report(frames);
    assert(number(settled, "buffer_width") == 1119 && number(settled, "buffer_height") == 720);
    assert(number(settled, "buffer_presents") == 3 && number(settled, "buffer_unknown") == 1);
    assert(number(settled, "buffer_mismatches") == 1);
}

// Exercise every combination of zero, one or two presents while joining
// and after a load. Only two presents can replace an earlier measurement.
void check_reconnects(const fs::path& frames, const fs::path& game) {
    unsigned attempt = state.load().attempt;
    // A rejected attempt can begin and end between checkpoints, without
    // ever producing a joining interval or receiving a load callback.
    auto saved = read_report(game);
    int prior = stain_frames();
    transition({Phase::Joining, 0, ++attempt});
    present();
    transition({Phase::Failed, 0, attempt});
    // Exercise the complete observation buffer with the longest possible duration.
    stain::join::timing.duration_ms = UINT64_MAX;

    // A paused join callback must not hold up the UI checkpoint or make a
    // renderer wait behind it. A missed publication retries next tick.
    const auto before = read_report(frames);
    std::promise<void> acquired, resume;
    auto busy = acquired.get_future(), ready = resume.get_future();
    std::thread callback([&] {
        std::lock_guard lock(stain::join::timing_mutex);
        acquired.set_value();
        assert(ready.wait_for(std::chrono::seconds(2)) == std::future_status::ready);
    });
    busy.wait();
    stain_checkpoint(false);
    resume.set_value();
    callback.join();
    assert(read_report(frames) == before);
    stain_checkpoint(false); // Next UI tick, inside the usual one-second window.
    assert(read_report(frames).find("\"join_duration_ms\":18446744073709551615,\"join_outcome\":\"failed\"") !=
           std::string::npos);
    assert(check(frames, "game", prior, 1, false).find("\"join_status\":\"failed\"") != std::string::npos);
    assert(read_report(game) == saved);

    // A stop can precede the error callback, both before the next present.
    transition({Phase::Joining, 0, ++attempt});
    stain_checkpoint(false);
    auto pending = check(frames, "game", prior, 1, false);
    assert(pending.find("\"join_status\":\"joining\"") != std::string::npos);
    assert(pending.find("\"join_duration_ms\":null") != std::string::npos);
    transition({Phase::Left, 0, attempt});
    stain_checkpoint(false);
    assert(check(frames, "game", prior, 1, false).find("\"join_status\":\"left\"") != std::string::npos);
    stain_checkpoint(true); // End of the event loop.
    transition({Phase::Failed, 0, attempt});
    stain_checkpoint(true); // Late shutdown callbacks must be visible.
    auto stopped = check(frames, "game", prior, 1, false);
    assert(stopped.find("\"join_outcome\":\"left\"") != std::string::npos);
    assert(stopped.find("\"join_status\":\"failed\"") != std::string::npos);

    for (int joining = 0; joining <= 2; ++joining) {
        for (int loaded = 0; loaded <= 2; ++loaded) {
            auto archived = read_report(game);
            int total = number(archived, "total_frames");
            std::string phase = "game";
            transition({Phase::Joining, 0, ++attempt});
            for (int i = 0; i < joining; ++i) present();
            if (joining == 2) {
                phase = "joining";
                total = stain_frames();
            }
            transition({Phase::Game, 0, attempt});
            for (int i = 0; i < loaded; ++i) present();
            if (loaded == 2) {
                phase = "game";
                total = stain_frames();
            }
            // The phase can remain Game across attempts with no presents.
            stain_checkpoint(false);
            auto latest = check(frames, phase, total, 1, loaded == 2);
            auto duration = number(latest, "join_duration_ms");
            assert(latest.find("\"join_status\":\"loaded\"") != std::string::npos);
            assert(latest.find("\"join_outcome\":\"loaded\"") != std::string::npos);
            const char* sampled = loaded == 2 ? "\"join_saved\":true" : "\"join_saved\":false";
            assert(latest.find(sampled) != std::string::npos);
            if (loaded == 2) archived = check(game, "game", total, 1);
            else assert(read_report(game) == archived);

            // No additional presentation between a leave and a late error.
            transition({Phase::Left, 0, attempt});
            stain_checkpoint(true);
            assert(check(frames, phase, total, 1, false).find("\"join_status\":\"left\"") != std::string::npos);
            transition({Phase::Failed, 0, attempt});
            stain_checkpoint(true);
            auto ended = check(frames, phase, total, 1, false);
            assert(ended.find("\"join_status\":\"failed\"") != std::string::npos);
            assert(ended.find("\"join_outcome\":\"loaded\"") != std::string::npos);
            assert(number(ended, "join_duration_ms") == duration);
            assert(ended.find(sampled) != std::string::npos);
            present();
            present();
            stain_checkpoint(true);
            assert(check(frames, "menu", stain_frames(), 1).find(sampled) != std::string::npos);
            assert(read_report(game) == archived);

            // Seed a measured game for the next rapid reconnect.
            transition({Phase::Joining, 0, ++attempt});
            transition({Phase::Game, 0, attempt});
            present();
            present();
            stain_checkpoint(true);
            check(frames, "game", stain_frames(), 1);
        }
    }
}
} // namespace

unsigned stain_display_revision() {
    ++display_reads;
    return revision;
}
float stain_display_refresh_rate() {
    ++display_reads;
    return refresh_hz;
}
void stain_display_pixels(int* w, int* h) {
    ++display_reads;
    *w = render_width;
    *h = 720;
}
void stain_display_output_pixels(int* w, int* h) {
    ++display_reads;
    if (change_during_read) revision += 2;
    if (load_during_read) {
        load_during_read = false;
        transition({Phase::Game, 0, state.load().attempt});
    }
    *w = output_width;
    *h = 1080;
}
void stain_display_logical_size(int* w, int* h) {
    ++display_reads;
    *w = 1280;
    *h = 720;
}
int stain_render_percent() { return 100; }

int main(int argc, char** argv) {
    std::string mode = argc > 1 ? argv[1] : "meter";
    if (mode == "disabled") {
        stain_record(nullptr);
        assert(!stain_meter_present);
        assert(!stain::join::enabled);
        stain_present();
        stain_present();
        stain_checkpoint(true);
        assert(stain_frames() == 2);
        check_concurrent_presents();
        assert(!display_reads);
        return 0;
    }
    char tmp[] = "/tmp/stain-frames-XXXXXX";
    assert(mkdtemp(tmp));
    auto frames = fs::path(tmp) / "frames.json";
    auto game = fs::path(tmp) / "game.json";
    auto trace = fs::path(tmp) / "trace.jsonl";
    setenv("STAIN_TRACE_FILE", trace.c_str(), 1);
    unsetenv("STAIN_FPS_TARGET");
    setenv("STAIN_RENDER_SCALE", "075", 1); // The launcher rejects noncanonical options.
    using Clock = std::chrono::steady_clock;
    using Millis = std::chrono::duration<double, std::milli>;
    if (mode == "meter") setenv("STAIN_VERSION_CODE", "9223372036854775807", 1);
    else unsetenv("STAIN_VERSION_CODE");
    const auto before_record = Clock::now();
    stain_record(frames.c_str(), mode == "meter");
    assert(bool(stain_meter_present) == (mode == "meter"));
    const auto after_record = Clock::now();
    setenv("STAIN_VERSION_CODE", "42", 1); // Both reports retain the configured code.
    std::this_thread::sleep_for(std::chrono::milliseconds(2));
    const auto before_present = Clock::now();
    present();
    const auto after_present = Clock::now();
    // The meter already received the opening revision with the native
    // extent. Smoke needs to read both revisions around the rate and sizes.
    assert(display_reads <= (mode == "meter" ? 4u : 5u));
    stain_checkpoint(true);
    assert(stain_frames() == 1 && !fs::exists(frames));
    present();
    stain_checkpoint(true);
    auto startup = check(frames, "startup", 2, 1);
    // Bound the observed time with the clocks either side of each call.
    // Permit rounding to the printed microsecond, regardless of scheduling.
    assert(startup.find("\"refresh_hz\":null") != std::string::npos);
    assert(startup.find("\"budget_us\":null") != std::string::npos);
    assert(startup.find("\"within_budget_pct\":null") != std::string::npos);
    const auto first = number(startup, "first_present_ms");
    assert(first >= Millis(before_present - after_record).count() - 0.001);
    assert(first <= Millis(after_present - before_record).count() + 0.001);
    transition({Phase::Menu});
    present();
    stain_checkpoint(true);
    check(frames, "startup", 2, 1, false);
    present();
    present();
    stain_checkpoint(true);
    check(frames, "menu", 5, 2);
    assert(!fs::exists(game));

    transition({Phase::Joining, 0, 1});
    present();
    stain::join::note(stain::join::Network);
    for (int i = 1; i < 580; ++i) present();
    stain_checkpoint(true);
    auto joining = check(frames, "joining", 585, 579);
    if (mode == "meter") {
        assert(joining.find("\"network_query\":true") != std::string::npos);
        assert(joining.find("\"network_unsupported\":false") != std::string::npos);
        assert(joining.find("\"resolver_called\":false") != std::string::npos);
        assert(joining.find("\"resources_unsupported\":null") != std::string::npos);
        assert(joining.find("\"window_unsupported\":null") != std::string::npos);
        assert(joining.find("\"asset_lookup_normalized\":null") != std::string::npos);
        assert(joining.find("\"join_duration_ms\":null") != std::string::npos);
        assert(joining.find("\"join_outcome\":null") != std::string::npos);
    } else {
        assert(!stain::join::enabled && joining.find("network_query") == std::string::npos);
    }
    assert(!fs::exists(game));
    stain::join::note(stain::join::Resolver);
    stain::join::note(stain::join::Resources);
    stain::join::note(stain::join::Window);
    stain::join::note(stain::join::AssetNormalized);
    stain_checkpoint(true); // An observation alone updates the current report.
    if (mode == "meter")
        assert(check(frames, "joining", 585, 579).find("\"resolver_called\":true") != std::string::npos);
    transition({Phase::Failed, state.load().flags, 1});
    stain_checkpoint(true);
    auto ended = check(frames, "joining", 585, 579, false);
    assert(ended.find("\"join_status\":\"failed\"") != std::string::npos);
    if (mode == "meter") {
        assert(ended.find("\"resources_unsupported\":true") != std::string::npos);
        assert(ended.find("\"window_unsupported\":true") != std::string::npos);
        assert(ended.find("\"asset_lookup_normalized\":true") != std::string::npos);
        assert(ended.find("\"join_outcome\":\"failed\"") != std::string::npos);
        assert(number(ended, "join_duration_ms") == stain::join::snapshot().duration_ms.value());
    }
    present();
    present();
    stain_checkpoint(true);
    auto failed = check(frames, "menu", 587, 1);
    assert(failed.find("\"join_status\":\"failed\"") != std::string::npos);
    assert(!fs::exists(game));

    // Leave the game before the next UI checkpoint. Both windows must survive.
    transition({Phase::Joining, 0, 2});
    present();
    present();
    transition({Phase::Game, 0, 2});
    refresh_hz = 59.94f;
    present();
    present();
    present();
    transition({Phase::Left, 0, 2});
    refresh_hz = 120;
    present();
    present();
    stain_checkpoint(true);
    auto left = check(frames, "menu", 594, 1);
    assert(left.find("\"join_status\":\"left\"") != std::string::npos);
    if (mode == "meter") {
        assert(left.find("\"network_query\":false") != std::string::npos);
        assert(left.find("\"resolver_failed\":false") != std::string::npos);
        assert(left.find("\"resources_unsupported\":null") != std::string::npos);
        assert(left.find("\"window_unsupported\":null") != std::string::npos);
        assert(left.find("\"asset_lookup_normalized\":null") != std::string::npos);
        auto previous = check(game, "game", 592, 2);
        assert(number(previous, "refresh_hz") == 59.94);
        assert(number(previous, "budget_us") == 16683);
        assert(number(previous, "render_width") == 1280 && number(previous, "render_height") == 720);
        assert(number(previous, "output_width") == 1920 && number(previous, "output_height") == 1080);
        assert(previous.find("resolver_called") == std::string::npos);
        transition({Phase::Joining, 0, 3});
        transition({Phase::Game, 0, 3});
        present();
        stain_checkpoint(true);
        assert(read_report(game) == previous);
        present();
        stain_checkpoint(true);
        check(game, "game", 596, 1);
        check(frames, "game", 596, 1);
        // A fast rejoin can complete without any intervening menu presents.
        transition({Phase::Joining, 0, 4});
        transition({Phase::Game, 0, 4});
        present();
        present();
        stain_checkpoint(true);
        check(game, "game", 598, 1);
        for (int i = 0; i < 1100; ++i) present();
        stain_checkpoint(true);
        auto full = check(game, "game", 1698, 1024);
        assert(number(full, "first_present_ms") == first);
        assert(number(full, "budget_us") == 8333);
        auto live = check(frames, "game", 1698, 1024);
        for (auto name : {"fps", "p50_ms", "p99_ms", "max_ms", "elapsed_ms", "low_1pct_fps"})
            assert(number(full, name) == number(live, name));
        refresh_hz = 60;
        stain_checkpoint(true);
        auto previous_sample = check(frames, "game", 1698, 1024, false);
        assert(number(previous_sample, "budget_us") == 8333);
        present();
        stain_checkpoint(true);
        assert(read_report(game) == full);
        check(frames, "game", 1698, 1024, false);
        present();
        stain_checkpoint(true);
        auto changed = check(game, "game", 1700, 1);
        assert(number(changed, "budget_us") == 16667);
        assert(number(changed, "within_budget_pct") ==
               (number(changed, "elapsed_ms") <= 16.667 ? 100 : 0));
        render_width = 1200;
        present();
        present();
        stain_checkpoint(true);
        assert(number(check(game, "game", 1702, 1), "render_width") == 1200);
        output_width = 1800;
        present();
        present();
        stain_checkpoint(true);
        assert(number(check(game, "game", 1704, 1), "output_width") == 1800);
        // Observing a round trip between presentations invalidates the old
        // sample even when the next present uses the original display.
        auto prior = read_report(game);
        refresh_hz = 144;
        stain_checkpoint(true);
        check(frames, "game", 1704, 1, false);
        refresh_hz = 60;
        present();
        stain_checkpoint(true);
        check(frames, "game", 1704, 1, false);
        assert(read_report(game) == prior);
        // A resize after only one present must invalidate that baseline too.
        output_width = 1920;
        stain_checkpoint(true);
        output_width = 1800;
        present();
        stain_checkpoint(true);
        assert(read_report(game) == prior);
        present();
        stain_checkpoint(true);
        check(frames, "game", 1707, 1);
        // An SDL batch publishes output size, render size and refresh in
        // separate steps. Two presents mid-update must not form a sample.
        prior = read_report(game);
        ++revision;
        output_width = 1920;
        present();
        present();
        render_width = 1280;
        refresh_hz = 144;
        ++revision;
        stain_checkpoint(true);
        check(frames, "game", 1707, 1, false);
        assert(read_report(game) == prior);
        // A whole change inside the second read must not close an interval.
        present();
        change_during_read = true;
        present();
        change_during_read = false;
        present();
        stain_checkpoint(true);
        assert(read_report(game) == prior);
        present();
        stain_checkpoint(true);
        auto settled = check(frames, "game", 1713, 1);
        assert(number(settled, "refresh_hz") == 144 && number(settled, "output_width") == 1920);
        // A pause can roll out of the short sample before the next checkpoint.
        const double prior_gaps = number(read_report(game), "run_game_over_100ms");
        const auto before_pause = read_report(game);
        std::this_thread::sleep_for(std::chrono::seconds(1));
        stain_checkpoint(true);
        check(frames, "game", stain_frames(), 1, false);
        assert(read_report(game) == before_pause);
        present();
        for (int i = 0; i < 1025; ++i) present();
        stain_checkpoint(true);
        auto after_pause = check(game, "game", stain_frames(), 1024);
        check(frames, "game", stain_frames(), 1024);
        assert(number(after_pause, "run_game_max_ms") >= 1000);
        assert(number(after_pause, "run_game_over_100ms") >= prior_gaps + 1);
        // A display change starts a fresh sample, keeping the run totals.
        revision += 2;
        present();
        present();
        stain_checkpoint(true);
        assert(number(check(game, "game", stain_frames(), 1), "run_game_over_100ms") >= prior_gaps + 1);
        check_reconnects(frames, game);
        // Simulate an unsuccessful archive replacement. A retry without
        // another present must refresh both the archive and the live flag.
        auto saved = game.parent_path() / "previous-game.json";
        fs::rename(game, saved);
        assert(fs::create_directory(game));
        present();
        stain_checkpoint(true);
        assert(read_report(frames).find("\"join_saved\":false") != std::string::npos);
        assert(fs::remove(game));
        fs::rename(saved, game);
        stain_checkpoint(true);
        assert(read_report(frames).find("\"join_saved\":true") != std::string::npos);
        assert(number(read_report(game), "total_frames") == stain_frames());
        assert(number(read_report(game), "run_game_over_100ms") >= prior_gaps + 1);
        check_concurrent_meter(frames, game);
        check_buffers(frames);
        // A join can finish while the UI reads the display. Its outcome
        // must accompany the completed profile span at this checkpoint.
        transition({Phase::Joining, 0, state.load().attempt + 1});
        present();
        present();
        load_during_read = true;
        stain_checkpoint(true);
        auto loaded = check(frames, "joining", stain_frames(), 1, false);
        assert(loaded.find("\"join_status\":\"loaded\"") != std::string::npos);
        // A row may cover several transitions. Reporting still accounts for
        // every successful present and mismatched buffer exactly once.
        std::ifstream stream(trace);
        std::string line, last;
        uint64_t total = 0, mismatches = 0, egl = 0;
        while (std::getline(stream, line)) {
            last = line;
            total += number(line, "presents");
            assert(number(line, "presents") == number(line, "vulkan_presents") + number(line, "egl_presents"));
            egl += number(line, "egl_presents");
            mismatches += number(line, "buffer_mismatches");
            assert(number(line, "total_frames") == total);
            assert(number(line, "fps_target") == 0 && number(line, "requested_scale_pct") == 100);
            if (number(line, "render_width")) {
                assert(number(line, "logical_width") == 1280 && number(line, "logical_height") == 720);
                assert(number(line, "output_width") > 0 && number(line, "output_height") == 1080);
                assert(number(line, "applied_scale_pct") == 100);
            } else {
                assert(!number(line, "logical_width") && !number(line, "output_height"));
                assert(line.find("\"applied_scale_pct\":null") != std::string::npos);
            }
            assert(number(line, "first_present_ms") <= number(line, "elapsed_ms"));
        }
        assert(total == stain_frames() && mismatches == 1 + concurrent_swaps && egl == 2 + concurrent_swaps);
        assert(last.find("\"join_status\":\"loaded\"") != std::string::npos);
        assert(last.find("\"join\":{\"count\":1,") != std::string::npos);
        fs::remove(trace);
        fs::remove(game);
    } else {
        assert(!fs::exists(game) && !fs::exists(trace));
    }
    assert(number(read_report(frames), "first_present_ms") == first);
    if (mode == "smoke") {
        for (auto code : {"1", "", "0", "01", "+1", "-1", " 42", "42x", "9223372036854775808"}) {
            setenv("STAIN_VERSION_CODE", code, 1);
            stain_record(frames.c_str(), false);
            present();
            present();
            stain_checkpoint(true);
            auto expected = std::string(code) == "1" ? "\"build_code\":1," : "\"build_code\":null,";
            assert(read_report(frames).find(expected) != std::string::npos);
        }
        check_concurrent_presents();
    }
    fs::remove(frames);
    assert(fs::remove(tmp)); // No temporary files left behind.
}
