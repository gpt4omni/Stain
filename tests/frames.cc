#include "java.h"
#include "platform.h"

#include <cassert>
#include <chrono>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <string>
#include <sys/stat.h>

namespace fs = std::filesystem;
namespace {
using Phase = StainFrameState::Phase;
StainFrameState state;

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

StainFrameState stain_frame_state() { return state; }

int main(int argc, char** argv) {
    std::string mode = argc > 1 ? argv[1] : "meter";
    if (mode == "disabled") {
        stain_record(nullptr);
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
    stain_record(frames.c_str(), mode == "meter");
    present();
    stain_checkpoint(true);
    assert(stain_frames() == 1 && !fs::exists(frames));
    present();
    stain_checkpoint(true);
    auto startup = check(frames, "startup", 2, 1);
    state.phase = Phase::Menu;
    present();
    stain_checkpoint(true);
    assert(read_report(frames) == startup);
    present();
    present();
    stain_checkpoint(true);
    check(frames, "menu", 5, 2);
    assert(!fs::exists(game));

    state = {Phase::Joining, 1};
    for (int i = 0; i < 580; ++i) present();
    stain_checkpoint(true);
    check(frames, "joining", 585, 579);
    assert(!fs::exists(game));
    state.phase = Phase::Failed;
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
    state = {Phase::Joining, 2};
    present();
    present();
    state.phase = Phase::Game;
    present();
    present();
    present();
    state.phase = Phase::Left;
    present();
    present();
    stain_checkpoint(true);
    auto left = check(frames, "menu", 594, 1);
    assert(left.find("\"join_status\":\"left\"") != std::string::npos);
    if (mode == "meter") {
        auto previous = check(game, "game", 592, 2);
        state = {Phase::Game, 3};
        present();
        stain_checkpoint(true);
        assert(read_report(game) == previous);
        present();
        stain_checkpoint(true);
        assert(check(game, "game", 596, 1) == read_report(frames));
        // A fast rejoin can complete without any intervening menu presents.
        state = {Phase::Game, 4};
        present();
        present();
        stain_checkpoint(true);
        check(game, "game", 598, 1);
        for (int i = 0; i < 1100; ++i) present();
        stain_checkpoint(true);
        assert(check(game, "game", 1698, 1024) == read_report(frames));
        fs::remove(game);
    } else {
        assert(!fs::exists(game));
    }
    fs::remove(frames);
    assert(fs::remove(tmp)); // No temporary files left behind.
}
