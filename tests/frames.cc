#include "java.h"
#include "platform.h"

#include <cassert>
#include <chrono>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <string>
#include <sys/stat.h>
#include <thread>

namespace fs = std::filesystem;
namespace {
using Phase = StainFrameState::Phase;
auto& state = stain::join::state;

double first_present_ms(const std::string& report) {
    const std::string key = "\"first_present_ms\":";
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

std::string check(const fs::path& path, const std::string& phase, int total, int intervals) {
    auto json = read_report(path);
    assert(json.find("\"phase\":\"" + phase + "\"") != std::string::npos);
    assert(json.find(phase == "game" ? "\"game_loaded\":true" : "\"game_loaded\":false") != std::string::npos);
    assert(json.find("\"total_frames\":" + std::to_string(total) + ",") != std::string::npos);
    assert(json.find("\"frames\":" + std::to_string(intervals) + ",") != std::string::npos);
    assert(json.find("\"fps\":") != std::string::npos && json.find("\"p99_ms\":") != std::string::npos);
    return json;
}

void present() {
    // Guarantee distinct timestamps without relying on scheduler latency.
    using namespace std::chrono;
    auto start = steady_clock::now();
    while (steady_clock::now() - start < microseconds(2)) {}
    stain_present();
}
} // namespace

int main(int argc, char** argv) {
    std::string mode = argc > 1 ? argv[1] : "meter";
    if (mode == "disabled") {
        stain_record(nullptr);
        assert(!stain::join::enabled);
        stain_present();
        stain_present();
        stain_checkpoint(true);
        assert(stain_frames() == 2);
        return 0;
    }
    char tmp[] = "/tmp/stain-frames-XXXXXX";
    assert(mkdtemp(tmp));
    auto frames = fs::path(tmp) / "frames.json";
    auto game = fs::path(tmp) / "game.json";
    using Clock = std::chrono::steady_clock;
    using Millis = std::chrono::duration<double, std::milli>;
    const auto before_record = Clock::now();
    stain_record(frames.c_str(), mode == "meter");
    const auto after_record = Clock::now();
    std::this_thread::sleep_for(std::chrono::milliseconds(2));
    const auto before_present = Clock::now();
    present();
    const auto after_present = Clock::now();
    stain_checkpoint(true);
    assert(stain_frames() == 1 && !fs::exists(frames));
    present();
    stain_checkpoint(true);
    auto startup = check(frames, "startup", 2, 1);
    // Bound the observed time with the clocks either side of each call.
    // Permit rounding to the printed microsecond, regardless of scheduling.
    const auto first = first_present_ms(startup);
    assert(first >= Millis(before_present - after_record).count() - 0.001);
    assert(first <= Millis(after_present - before_record).count() + 0.001);
    state.store({Phase::Menu});
    present();
    stain_checkpoint(true);
    assert(read_report(frames) == startup);
    present();
    present();
    stain_checkpoint(true);
    check(frames, "menu", 5, 2);
    assert(!fs::exists(game));

    state.store({Phase::Joining, 0, 1});
    present();
    stain::join::note(stain::join::Network);
    for (int i = 1; i < 580; ++i) present();
    stain_checkpoint(true);
    auto joining = check(frames, "joining", 585, 579);
    if (mode == "meter") {
        assert(joining.find("\"network_query\":true") != std::string::npos);
        assert(joining.find("\"network_unsupported\":false") != std::string::npos);
        assert(joining.find("\"resolver_called\":false") != std::string::npos);
    } else {
        assert(!stain::join::enabled && joining.find("network_query") == std::string::npos);
    }
    assert(!fs::exists(game));
    stain::join::note(stain::join::Resolver);
    stain_checkpoint(true); // An observation alone updates the current report.
    if (mode == "meter")
        assert(check(frames, "joining", 585, 579).find("\"resolver_called\":true") != std::string::npos);
    state.store({Phase::Failed, state.load().flags, 1});
    stain_checkpoint(true);
    auto ended = check(frames, "joining", 585, 579);
    assert(ended.find("\"join_status\":\"failed\"") != std::string::npos);
    present();
    present();
    stain_checkpoint(true);
    auto failed = check(frames, "menu", 587, 1);
    assert(failed.find("\"join_status\":\"failed\"") != std::string::npos);
    assert(!fs::exists(game));

    // Leave the game before the next UI checkpoint. Both windows must survive.
    state.store({Phase::Joining, 0, 2});
    present();
    present();
    state.store({Phase::Game, 0, 2});
    present();
    present();
    present();
    state.store({Phase::Left, 0, 2});
    present();
    present();
    stain_checkpoint(true);
    auto left = check(frames, "menu", 594, 1);
    assert(left.find("\"join_status\":\"left\"") != std::string::npos);
    if (mode == "meter") {
        assert(left.find("\"network_query\":false") != std::string::npos);
        assert(left.find("\"resolver_failed\":false") != std::string::npos);
        auto previous = check(game, "game", 592, 2);
        assert(previous.find("resolver_called") == std::string::npos);
        state.store({Phase::Game, 0, 3});
        present();
        stain_checkpoint(true);
        assert(read_report(game) == previous);
        present();
        stain_checkpoint(true);
        check(game, "game", 596, 1);
        check(frames, "game", 596, 1);
        // A fast rejoin can complete without any intervening menu presents.
        state.store({Phase::Game, 0, 4});
        present();
        present();
        stain_checkpoint(true);
        check(game, "game", 598, 1);
        for (int i = 0; i < 1100; ++i) present();
        stain_checkpoint(true);
        assert(first_present_ms(check(game, "game", 1698, 1024)) == first);
        check(frames, "game", 1698, 1024);
        fs::remove(game);
    } else {
        assert(!fs::exists(game));
    }
    assert(first_present_ms(read_report(frames)) == first);
    fs::remove(frames);
    assert(fs::remove(tmp)); // No temporary files left behind.
}
