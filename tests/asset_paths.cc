#include "assets.h"
#include "join.h"
#include "platform.h"

#include <cassert>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fcntl.h>
#include <fstream>
#include <string_view>
#include <sys/stat.h>
#include <unistd.h>
#include <zip.h>

// Only the platform file adapters and the real APK reader are under test.
void* stain_audio(const char*) { return nullptr; }
void* stain_bionic(const char*) { return nullptr; }
void* stain_graphics(const char*) { return nullptr; }
void* stain_looper(const char*) { return nullptr; }
void stain_display_pixels(int*, int*) {}
int stain_render_percent() { return 100; }
void stain_provide(const char*, const char*, void*) {}
void stain_audio_exports(void (*)(const char*, const char*, void*)) {}

namespace fs = std::filesystem;
template<class Fn>
Fn* lookup(const char* name) {
    auto fn = stain_resolve(nullptr, name);
    assert(fn);
    return reinterpret_cast<Fn*>(fn);
}

int main() {
    auto scratch = (fs::temp_directory_path() / "stain assets XXXXXX").string();
    assert(mkdtemp(scratch.data()));
    const fs::path root = scratch, files = root / "files";
    fs::create_directories(files / "exe");
    const auto apk = root / "base.apk";
    auto zip = zip_open(apk.c_str(), ZIP_CREATE | ZIP_EXCL, nullptr);
    assert(zip);
    for (auto name : {"assets/ssl/cacert.pem", "assets/content/nested/file.txt",
                      "assets/android/b.bin", "assets/ExtraContent/c.bin"}) {
        auto source = zip_source_buffer(zip, "fixture", 7, 0);
        assert(source && zip_file_add(zip, name, source, 0) >= 0);
    }
    assert(zip_close(zip) == 0);
    assert(stain_assets_init(apk.c_str()));
    assert(setenv("STAIN_PACKAGE", root.c_str(), 1) == 0);
    auto original = fs::current_path();
    fs::current_path(files);
    stain_configure(files.c_str());

    auto open_file = lookup<int(const char*, int, ...)>("open");
    auto stream = lookup<FILE*(const char*, const char*)>("fopen");
    auto check = lookup<int(const char*, int)>("access");
    using Stat = int(const char*, struct stat*);
    auto info = lookup<Stat>("stat"), link_info = lookup<Stat>("lstat");
    auto expect_asset = [&](const fs::path& path) {
        const auto p = path.c_str();
        assert(check(p, R_OK) == 0 && check(p, W_OK) == -1);
        struct stat st{};
        for (auto query : {info, link_info}) {
            assert(query(p, &st) == 0);
            assert(st.st_mode == (S_IFREG | 0444) && st.st_size == 7);
        }
        char bytes[8]{};
        int fd = open_file(p, O_RDONLY);
        assert(fd >= 0 && read(fd, bytes, sizeof(bytes)) == 7);
        assert(std::string_view(bytes, 7) == "fixture");
        assert(write(fd, "x", 1) == -1);
        close(fd);
        auto file = stream(p, "rb");
        assert(file && fread(bytes, 1, sizeof(bytes), file) == 7);
        assert(std::string_view(bytes, 7) == "fixture");
        fclose(file);
        assert(open_file(p, O_RDWR) == -1 && !stream(p, "r+"));
    };
    using Phase = StainFrameState::Phase;
    auto& state = stain::join::state;
    state.store({Phase::Joining, 0, 1});
    expect_asset("assets/./android/b.bin");
    assert(!state.load().flags);
    stain::join::enabled = true;
    expect_asset("./exe/cacert.pem");
    expect_asset("exe/cacert.pem");
    expect_asset(files / "exe/cacert.pem");
    expect_asset(files / "exe/ssl/cacert.pem");
    expect_asset(root / "resources/content/nested/file.txt");
    expect_asset("/android_asset/content/nested/file.txt");
    expect_asset("assets/content/nested/file.txt");

    const auto content = root / "resources/content";
    assert(!state.load().flags); // Special aliases and literal hits are not fallbacks.
    expect_asset(content / "./nested/file.txt");
    assert(state.load().flags == stain::join::AssetNormalized);
    state.store({Phase::Left, 0, 1});
    expect_asset(content.string() + "//nested/file.txt");
    assert(!state.load().flags);
    state.store({Phase::Joining, 0, 2});
    assert(!stain::join::note(stain::join::AssetNormalized, 1));
    expect_asset(content / "../android/b.bin");
    expect_asset(content / "../ExtraContent/c.bin");
    expect_asset("assets/./content/nested/../../android/b.bin");
    expect_asset("/android_asset//content/../ExtraContent/c.bin");
    assert(state.load().flags == stain::join::AssetNormalized);
    state.store({Phase::Joining, 0, 3});
    auto expect_missing = [&](const fs::path& path) {
        struct stat st{};
        const auto p = path.c_str();
        assert(check(p, F_OK) == -1 && open_file(p, O_RDONLY) == -1);
        assert(!stream(p, "rb") && info(p, &st) == -1 && link_info(p, &st) == -1);
    };
    expect_missing(content / "../../resources/android/b.bin");
    expect_missing("assets/../assets/android/b.bin");
    expect_missing("/android_asset//../android/b.bin");
    expect_missing(root / "resources-other/content/../android/b.bin");
    expect_missing(root / "elsewhere/assets/content/../android/b.bin");
    expect_missing("assets-extra/./android/b.bin");
    expect_missing("/android_asset_extra/./android/b.bin");
    expect_missing("assets/android/b.bin//");
    expect_missing("assets/android/b.bin/.");
    expect_missing("assets/android/./missing.bin");
    assert(!state.load().flags);

    assert(check("exe/cacert.pem.bak", F_OK) == -1);
    assert(check("nested/exe/cacert.pem", F_OK) == -1);
    fs::create_directories(root / "other/exe");
    std::ofstream(root / "other/exe/cacert.pem") << "local";
    fs::create_symlink(root / "other/exe/cacert.pem", "other-link");
    struct stat st{};
    assert(info((root / "other/exe/cacert.pem").c_str(), &st) == 0 && st.st_size == 5);
    assert(link_info("other-link", &st) == 0 && S_ISLNK(st.st_mode));
    assert(info("other-link", &st) == 0 && S_ISREG(st.st_mode));
    fs::current_path(root / "other");
    assert(info("./exe/cacert.pem", &st) == 0 && st.st_size == 5);
    assert(info("exe/cacert.pem", &st) == 0 && st.st_size == 5);
    fs::current_path(original);
    fs::remove_all(root);
}
