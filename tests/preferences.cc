#include "framerate.h"
#include "preferences.h"

#include <cassert>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <string>
#include <unistd.h>

using namespace stain::framerate;
namespace fs = std::filesystem;

static std::string settings(std::string fps, std::string volume = "7") {
    return "<Properties><int name=\"FramerateCap\">" + fps +
           "</int><int name=\"Volume\">" + volume + "</int></Properties>";
}

static std::string read(const fs::path& file) {
    std::ifstream input(file);
    return {std::istreambuf_iterator<char>(input), {}};
}

int main() {
    for (auto s : {"", "0", "060", " 90", "30.0", "-1", "29", "4001", "3000000000000", "999 "})
        assert(parse(s) == 0);
    assert(parse("30") == 30 && parse("2000") == 2000 && parse("144") == 144);
    assert(parse("4000") == 4000);
    char scratch[] = "/tmp/stain-prefs-XXXXXX";
    assert(mkdtemp(scratch));
    fs::path root(scratch);
    const auto file = root / "appData/GlobalBasicSettings_13.xml";
    const auto pending = file.string() + ".RBX01234567";
    fs::create_directories(file.parent_path());
    Preferences prefs;
    auto visible = [&] {
        auto snapshot = prefs.view(file);
        assert(snapshot);
        return *snapshot;
    };
    prefs.configure(root, 0);
    assert(!prefs.active());
    prefs.configure(root, 2000);
    assert(visible().find(">2000</int>") != std::string::npos);
    assert(!fs::exists(file));
    assert(!prefs.view(root / "other.xml"));
    std::ofstream(pending) << settings("2000", "3");
    assert(!prefs.commit(pending.c_str(), file.c_str()));
    assert(read(file) == settings("-1", "3"));
    assert(visible() == settings("2000", "3"));
    std::ofstream(file) << settings("120");
    prefs.configure(root, 120);
    assert(!prefs.active());
    prefs.configure(root, 60);
    assert(visible() == settings("60"));
    assert(read(file) == settings("120"));
    auto first = prefs.view(file);
    // A failed rename cannot publish new settings or end the override.
    fs::rename(file, root / "original");
    fs::create_directory(file);
    std::ofstream(pending) << settings("144", "1");
    assert(prefs.commit(pending.c_str(), file.c_str()) == -1);
    assert(prefs.view(file) == first);
    std::ofstream(pending) << settings("60", "2");
    assert(prefs.commit(pending.c_str(), file.c_str()) == -1);
    assert(prefs.view(file) == first && read(pending) == settings("60", "2"));
    fs::remove(file);
    fs::rename(root / "original", file);
    assert(!prefs.commit(pending.c_str(), file.c_str()));
    assert(visible() == settings("60", "2") && read(file) == settings("120", "2"));
    for (auto fps : {"60", "144"}) {
        std::ofstream(pending) << settings(fps, "10");
        assert(!prefs.commit(pending.c_str(), file.c_str()));
        auto expected = settings(std::string_view(fps) == "60" ? "120" : "144", "10");
        assert(read(file) == expected && visible() == settings(fps, "10"));
        // Reload and save once more without changing the volume.
        std::ofstream(pending) << visible();
        assert(!prefs.commit(pending.c_str(), file.c_str()));
        assert(read(file) == expected && *first == settings("60"));
    }
    fs::create_symlink(file, pending);
    assert(prefs.commit(pending.c_str(), file.c_str()) == -1);
    fs::remove(pending);
    fs::create_hard_link(file, pending);
    assert(prefs.commit(pending.c_str(), file.c_str()) == -1);
    fs::remove(pending);
    assert(read(file) == settings("144", "10") && visible() == read(file));
    // The player chose 144, then deliberately selected 60.
    std::ofstream(pending) << settings("60", "8");
    assert(!prefs.commit(pending.c_str(), file.c_str()));
    assert(read(file) == settings("60", "8") && visible() == read(file));

    // A change to the camera must survive a launch override and a restart.
    auto camera = [](std::string fps, std::string sensitivity) {
        return "<Properties><int name=\"FramerateCap\">" + fps +
               "</int><float name=\"MouseSensitivity\">" + sensitivity +
               "</float><token name=\"CameraMode\">0</token></Properties>";
    };
    std::ofstream(file) << camera("60", "0.35");
    prefs.configure(root, 90);
    assert(visible() == camera("90", "0.35"));
    std::ofstream(pending) << camera("90", "0.85");
    assert(!prefs.commit(pending.c_str(), file.c_str()));
    assert(visible() == camera("90", "0.85") && read(file) == camera("60", "0.85"));
    prefs.configure(root, 0);
    assert(!prefs.view(file) && read(file) == camera("60", "0.85"));

    // Moving the old file aside hides the snapshot. A retry of a failed save
    // must still restore the original limit and keep the edited sensitivity.
    prefs.configure(root, 4000);
    assert(!prefs.commit(file.c_str(), file.c_str()) && visible() == camera("4000", "0.85"));
    assert(!prefs.commit(file.c_str(), (root / "backup").c_str()) && !prefs.view(file));
    fs::create_directory(file);
    std::ofstream(pending) << camera("4000", "1.00");
    assert(prefs.commit(pending.c_str(), file.c_str()) == -1 && !prefs.view(file));
    assert(read(pending) == camera("4000", "1.00"));
    fs::remove(file);
    assert(!prefs.commit(pending.c_str(), file.c_str()));
    assert(visible() == camera("4000", "1.00") && read(file) == camera("60", "1.00"));

    // A nested file is not the player's sibling save. The new file and its
    // chosen limit take precedence over the old snapshot on later saves.
    prefs.configure(root, 144);
    auto prior = prefs.view(file);
    assert(prior);
    fs::create_directory(pending);
    const auto nested = fs::path(pending) / "child";
    assert(prefs.commit(nested.c_str(), file.c_str()) == -1 && prefs.view(file) == prior);
    std::ofstream(nested) << camera("144", "1.25");
    assert(!prefs.commit(nested.c_str(), file.c_str()));
    assert(read(file) == camera("144", "1.25") && !prefs.view(file));
    assert(*prior == camera("144", "1.00"));
    fs::remove(pending);
    std::ofstream(pending) << camera("144", "1.50");
    assert(!prefs.commit(pending.c_str(), file.c_str()));
    assert(read(file) == camera("144", "1.50"));

    // At the file size limit, a wider launch cap would block unrelated saves.
    auto full = settings("60");
    full.resize(256 * 1024, ' ');
    std::ofstream(file) << full;
    prefs.configure(root, 30);
    assert(prefs.active() && visible().size() == full.size());
    std::ofstream(pending) << visible();
    assert(!prefs.commit(pending.c_str(), file.c_str()) && read(file) == full);
    prefs.configure(root, 4000);
    assert(!prefs.active() && read(file) == full);
    full = settings("60", "5");
    full.resize(256 * 1024, ' ');
    std::ofstream(pending) << full;
    assert(!prefs.commit(pending.c_str(), file.c_str()));
    assert(read(file) == full);

    for (auto invalid : {settings("240") + settings("120"), settings("1a"), std::string(256*1024,' ') + settings("30")}) {
        std::ofstream(file) << invalid;
        prefs.configure(root, 2000);
        assert(!prefs.active() && read(file) == invalid);
    }
    fs::remove_all(root);
}
