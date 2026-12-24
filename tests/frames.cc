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
bool ready, in_game;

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

bool stain_app_ready() { return ready; }
bool stain_in_game() { return in_game; }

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
    ready = true;
    present();
    stain_checkpoint(true);
    assert(read_report(frames) == startup);
    present();
    present();
    stain_checkpoint(true);
    check(frames, "menu", 5, 2);
    assert(!fs::exists(game));

    // Leave the game before the next UI checkpoint. Both windows must survive.
    in_game = true;
    present();
    present();
    present();
    in_game = false;
    present();
    present();
    stain_checkpoint(true);
    check(frames, "menu", 10, 1);
    if (mode == "meter") {
        auto previous = check(game, "game", 8, 2);
        in_game = true;
        present();
        stain_checkpoint(true);
        assert(read_report(game) == previous);
        present();
        stain_checkpoint(true);
        assert(check(game, "game", 12, 1) == read_report(frames));
        for (int i = 0; i < 1100; ++i) present();
        stain_checkpoint(true);
        assert(check(game, "game", 1112, 1024) == read_report(frames));
        fs::remove(game);
    } else {
        assert(!fs::exists(game));
    }
    fs::remove(frames);
    assert(fs::remove(tmp)); // No temporary files left behind.
}
