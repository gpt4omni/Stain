#include "assets.h"
#include "join.h"
#include "platform.h"

#include <barrier>
#include <cassert>
#include <cerrno>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fcntl.h>
#include <fstream>
#include <iterator>
#include <string>
#include <string_view>
#include <sys/stat.h>
#include <thread>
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
        assert(source);
        auto index = zip_file_add(zip, name, source, 0);
        assert(index >= 0 && zip_set_file_compression(zip, index, ZIP_CM_STORE, 0) == 0);
    }
    // Many similar names exercise collisions, including misses of the same
    // length. Give each a unique payload so aliases can't hide in the test.
    auto indexed = [](unsigned i) { return "indexed/file-" + std::to_string(i) + ".bin"; };
    uint8_t labels[128];
    for (unsigned i = 0; i < std::size(labels); ++i) {
        labels[i] = uint8_t(i);
        auto source = zip_source_buffer(zip, &labels[i], 1, 0);
        assert(source);
        auto index = zip_file_add(zip, ("assets/" + indexed(i)).c_str(), source, 0);
        assert(index >= 0 && zip_set_file_compression(zip, index, ZIP_CM_STORE, 0) == 0);
    }
    // A page-spanning KTX1 image exposes accidental changes inside a mapped
    // or heap-backed view even when its header is on an untouched page.
    constexpr uint32_t edge = 256, image_bytes = edge * edge / 2;
    uint32_t texture[17 + image_bytes / 4] = {
        0x58544bab, 0xbb313120, 0x0a1a0a0d, 0x04030201, 0, 1, 0,
        0x8d64, 0x1907, edge, edge, 0, 0, 1, 1, 0, image_bytes};
    for (size_t i = 17; i < std::size(texture); i += 2) texture[i] = 0xffffff;
    auto add_texture = [&](const char* path, int method) {
        auto source = zip_source_buffer(zip, texture, sizeof(texture), 0);
        assert(source);
        auto index = zip_file_add(zip, path, source, 0);
        assert(index >= 0 && zip_set_file_compression(zip, index, method, 0) == 0);
    };
    add_texture("assets/android/textures/sky/test.tex", ZIP_CM_STORE);
    add_texture("assets/android/textures/cache/test.tex", ZIP_CM_DEFLATE);
    add_texture("assets/android/textures/water/test.ktx", ZIP_CM_DEFLATE);
    add_texture("assets/android/textures/raw/test.ktx", ZIP_CM_DEFLATE);
    auto unsupported = zip_source_buffer(zip, "fixture", 7, 0);
    assert(unsupported);
    auto index = zip_file_add(zip, "assets/android/textures/unsupported.tex", unsupported, 0);
    assert(index >= 0 && zip_set_file_compression(zip, index, ZIP_CM_DEFLATE, 0) == 0);
    add_texture("assets/android/textures/test.bin", ZIP_CM_STORE);
    add_texture("assets/content/test.ktx", ZIP_CM_STORE);
    add_texture("assets/content/damaged.ktx", ZIP_CM_DEFLATE);
    assert(zip_close(zip) == 0);
    // Give the last deflated asset a bad central-directory CRC. A metadata
    // probe must leave the payload untouched, and a real read must reject it.
    {
        std::fstream archive(apk, std::ios::in | std::ios::out | std::ios::binary);
        std::string bytes(std::istreambuf_iterator<char>{archive}, {});
        // Mutate both copies of a name so the ZIP headers still match.
        // A duplicate key must reject the whole archive before publication.
        auto duplicate = bytes;
        const auto from = "assets/" + indexed(10), to = "assets/" + indexed(11);
        auto local = duplicate.find(from), central = duplicate.rfind(from);
        assert(local < central && central != duplicate.npos);
        duplicate.replace(local, from.size(), to);
        duplicate.replace(central, from.size(), to);
        const auto invalid = root / "duplicate.apk";
        assert(std::ofstream(invalid, std::ios::binary).write(duplicate.data(), duplicate.size()));
        assert(!stain_assets_init(invalid.c_str()));

        auto last = bytes.rfind("PK\x01\x02");
        assert(last != bytes.npos && std::string_view(bytes).substr(last + 46).starts_with(
            "assets/content/damaged.ktx"));
        archive.seekp(last + 16);
        assert(archive.put(bytes[last + 16] ^ 1));
    }
    // The cache contains only the first deflated file. All others must inflate.
    std::ofstream(root / "deflated.bin").write(reinterpret_cast<const char*>(texture), sizeof(texture));
    assert(stain_assets_init(apk.c_str()));
    for (unsigned i = 0; i < std::size(labels); ++i) {
        auto key = indexed(i);
        size_t size = 0;
        const void* value = nullptr;
        assert(stain_asset_view(key.c_str(), &value, &size));
        assert(size == 1 && *static_cast<const uint8_t*>(value) == labels[i]);
        key.back() = 'x';
        assert(!stain_asset_view(key.c_str(), &value, &size));
    }
    assert(setenv("STAIN_PACKAGE", root.c_str(), 1) == 0);
    auto original = fs::current_path();
    fs::current_path(files);
    assert(setenv("STAIN_FPS_TARGET", "144", 1) == 0);
    // A trailing separator belongs to the directory, not a child of files.
    stain_configure((root / ".//files//").c_str());

    // Earlier readers retain the raw bytes when the renderer selects a GPU.
    constexpr auto sky = "android/textures/sky/test.tex";
    auto manager = lookup<AAssetManager*(void*, void*)>("AAssetManager_fromJava")(nullptr, nullptr);
    auto open_asset = lookup<AAsset*(AAssetManager*, const char*, int)>("AAssetManager_open");
    auto close_asset = lookup<void(AAsset*)>("AAsset_close");
    auto buffer = lookup<const void*(AAsset*)>("AAsset_getBuffer");
    auto allocated = lookup<int(AAsset*)>("AAsset_isAllocated");
    // Listing a directory must leave even damaged entries unread. The
    // cursor is private to each handle and returns only direct children.
    auto open_dir = lookup<AAssetDir*(AAssetManager*, const char*)>("AAssetManager_openDir");
    auto next = lookup<const char*(AAssetDir*)>("AAssetDir_getNextFileName");
    auto rewind_dir = lookup<void(AAssetDir*)>("AAssetDir_rewind");
    auto close_dir = lookup<void(AAssetDir*)>("AAssetDir_close");
    auto first = open_dir(manager, "content"), second = open_dir(manager, "content/");
    assert(first && second);
    auto first_name = next(first);
    assert(first_name && !std::strcmp(first_name, "damaged.ktx"));
    assert(next(second) == first_name); // Both cursors borrow one immutable listing.
    auto last_name = next(first);
    assert(last_name && !std::strcmp(last_name, "test.ktx") && !next(first));
    rewind_dir(first);
    assert(next(first) == first_name);
    close_dir(first);
    last_name = next(second);
    assert(last_name && !std::strcmp(last_name, "test.ktx") && !next(second));
    close_dir(second);
    auto missing = open_dir(manager, "content/missing");
    assert(missing && !next(missing));
    close_dir(missing);

    constexpr auto raw_first = "android/textures/raw/test.ktx";
    constexpr auto water_path = "android/textures/water/test.ktx";
    auto original_heap = open_asset(manager, raw_first, 3);
    assert(original_heap && allocated(original_heap));
    auto cached = open_asset(manager, "android/textures/cache/test.tex", 3);
    auto raw = open_asset(manager, sky, 3);
    assert(cached && !allocated(cached));
    assert(raw && !allocated(raw) && static_cast<const uint8_t*>(buffer(raw))[28] == 0x64);
    stain_assets_set_etc1_fallback(true);
    size_t n = 0;
    assert(stain_asset_view(sky, nullptr, &n) && n == sizeof(texture));
    auto converted = open_asset(manager, sky, 3);
    const void* data = nullptr;
    assert(stain_asset_view(sky, &data, &n) && n == sizeof(texture));
    assert(converted && buffer(converted) == data && buffer(raw) != data);
    assert(static_cast<const uint8_t*>(data)[28] == 0xf0);
    assert(stain_asset_view("android/textures/cache/test.tex", &data, &n));
    assert(n == sizeof(texture) && !std::memcmp(data, buffer(converted), n));
    assert(stain_asset_view(raw_first, &data, &n));
    assert(n == sizeof(texture) && !std::memcmp(data, buffer(converted), n));
    assert(!std::memcmp(buffer(original_heap), texture, sizeof(texture)));
    auto unconverted = open_asset(manager, "android/textures/unsupported.tex", 3);
    assert(unconverted && allocated(unconverted));
    assert(!std::memcmp(buffer(unconverted), "fixture", 7));
    off_t offset, length;
    assert(lookup<int(AAsset*, off_t*, off_t*)>("AAsset_openFileDescriptor")(
        converted, &offset, &length) == -1);
    // Concurrent opens of a deflated texture share one stable conversion.
    auto read_water = [&] {
        const void* views[4]{};
        std::thread readers[4];
        std::barrier start(std::size(readers));
        for (unsigned i = 0; i < std::size(readers); ++i) {
            readers[i] = std::thread([&, i] {
                size_t size = 0;
                start.arrive_and_wait();
                assert(stain_asset_view(water_path, &views[i], &size));
                assert(size == sizeof(texture));
            });
        }
        for (auto& reader : readers) reader.join();
        for (auto p : views) assert(p == views[0]);
        return views[0];
    };
    auto water = read_water();
    assert(!std::memcmp(water, buffer(converted), sizeof(texture)));
    // Eligibility depends on the complete asset path, even for valid ETC1.
    for (auto path : {"android/textures/test.bin", "content/test.ktx"}) {
        assert(stain_asset_view(path, &data, &n) && n == sizeof(texture));
        assert(static_cast<const uint8_t*>(data)[28] == 0x64);
    }
    stain_assets_set_etc1_fallback(false);
    assert(stain_asset_view(sky, &data, &n) && data == buffer(raw));
    assert(stain_asset_view("android/textures/unsupported.tex", &data, &n));
    assert(data == buffer(unconverted) && n == 7);
    close_asset(unconverted);
    // Restoring raw access lazily must preserve both published buffers.
    auto restored = read_water();
    assert(!std::memcmp(restored, texture, sizeof(texture)));
    assert(!std::memcmp(water, buffer(converted), sizeof(texture)));
    stain_assets_set_etc1_fallback(true);
    assert(stain_asset_view(water_path, &data, &n) && data == water);
    stain_assets_set_etc1_fallback(false);
    uint32_t bytes[std::size(texture)]{};
    auto read_asset = lookup<int(AAsset*, void*, size_t)>("AAsset_read");
    assert(read_asset(converted, bytes, sizeof bytes) == sizeof bytes);
    assert(bytes[7] == 0x83f0 && static_cast<const uint8_t*>(buffer(raw))[28] == 0x64);
    auto heap = open_asset(manager, water_path, 3);
    assert(heap && allocated(heap) && buffer(heap) == restored);
    for (auto asset : {raw, cached, heap, original_heap}) {
        assert(!std::memcmp(buffer(asset), texture, sizeof(texture)));
        close_asset(asset);
    }
    close_asset(converted);

    auto open_file = lookup<int(const char*, int, ...)>("open");
    auto stream = lookup<FILE*(const char*, const char*)>("fopen");
    auto check = lookup<int(const char*, int)>("access");
    using Stat = int(const char*, struct stat*);
    auto info = lookup<Stat>("stat"), link_info = lookup<Stat>("lstat");
    struct stat tex{};
    constexpr auto damaged = "assets/content/damaged.ktx";
    assert(info(damaged, &tex) == 0 && tex.st_size == sizeof(texture));
    assert(check(damaged, R_OK) == 0);
    assert(open_file(damaged, O_RDONLY) == -1);
    assert(!open_asset(manager, "content/damaged.ktx", 3));
    assert(info(damaged, &tex) == -1); // Remember a known decode failure.
    stain_assets_set_etc1_fallback(true);
    const char* sky_path = "assets/android/textures/sky/test.tex";
    assert(check(sky_path, R_OK) == 0 && info(sky_path, &tex) == 0);
    assert(tex.st_size == sizeof(texture) && link_info(sky_path, &tex) == 0);
    stain_assets_set_etc1_fallback(false);
    // Metadata-only descriptors cannot read. A relative asset is a regular
    // file even though its internal descriptor is reopened through procfs.
    auto checked_open = lookup<int(const char*, int)>("__open_2");
    int handle = checked_open(sky_path, O_PATH | O_NOFOLLOW);
    assert(handle >= 0 && fstat(handle, &tex) == 0 && S_ISREG(tex.st_mode));
    assert(tex.st_size == sizeof(texture) && (fcntl(handle, F_GETFL) & O_PATH));
    char ignored;
    assert(read(handle, &ignored, 1) == -1 && errno == EBADF && close(handle) == 0);
    handle = open_file(sky_path, O_RDONLY | O_NONBLOCK | O_CLOEXEC);
    assert(handle >= 0 && (fcntl(handle, F_GETFL) & O_NONBLOCK));
    assert(fcntl(handle, F_GETFD) == FD_CLOEXEC && close(handle) == 0);
    assert(check(sky_path, R_OK | 8) == -1 && errno == EINVAL);

    // Ordinary host names and both Android aliases select the same file.
    std::ofstream("local.txt") << "local";
    struct stat local{}, mapped{};
    assert(stat("local.txt", &local) == 0);
    for (auto path : {"local.txt", "/data/data/com.roblox.client/files/local.txt",
                      "/data/user/0/com.roblox.client/files/local.txt"}) {
        assert(info(path, &mapped) == 0 && mapped.st_ino == local.st_ino && mapped.st_dev == local.st_dev);
    }
    // ClientAppSettings is a regular file in the player working directory.
    // The frame rate preference must leave the saved JSON unchanged.
    const fs::path client_file = "ClientSettings/ClientAppSettings.json";
    constexpr std::string_view json = R"({"FFlagDebugSkyGray":"False"})";
    fs::create_directory(client_file.parent_path());
    std::ofstream(client_file) << json;
    assert(stat(client_file.c_str(), &local) == 0);
    for (const auto& path : {client_file, files / client_file,
                             "/data/data/com.roblox.client/files" / client_file,
                             "/data/user/0/com.roblox.client/files" / client_file}) {
        int fd = open_file(path.c_str(), O_RDONLY);
        assert(fd >= 0 && fstat(fd, &mapped) == 0 && close(fd) == 0);
        assert(mapped.st_dev == local.st_dev && mapped.st_ino == local.st_ino);
        auto fp = stream(path.c_str(), "rb");
        char text[json.size() + 1];
        assert(fp && fread(text, 1, sizeof text, fp) == json.size() && fclose(fp) == 0);
        assert(std::string_view(text, json.size()) == json);
    }

    fs::create_directories(root / "external");
    int external = open_file("/sdcard/local.txt", O_CREAT | O_EXCL | O_WRONLY, 0600);
    assert(external >= 0 && close(external) == 0);
    assert(fs::is_regular_file(root / "external/local.txt"));
    assert(check("/sdcard/local.txt", R_OK) == 0);
    // Only the exact translated preference name gets the in-memory override.
    assert(info("/data/user/0/com.roblox.client/files/appData/GlobalBasicSettings_13.xml", &mapped) == 0);
    assert(mapped.st_size > 0 && !fs::exists(files / "appData/GlobalBasicSettings_13.xml"));
    assert(info("/data/user/0/com.roblox.client/files/other/GlobalBasicSettings_13.xml", &mapped) == -1);

    // Atomic saves through every supported spelling update the same snapshot.
    const fs::path relative = "appData/GlobalBasicSettings_13.xml";
    fs::create_directory(files / "appData");
    auto rename_file = lookup<int(const char*, const char*)>("rename");
    auto settings = [](const char* cap, unsigned volume) {
        return std::string("<Properties><int name=\"FramerateCap\">") + cap +
               "</int><int name=\"Volume\">" + std::to_string(volume) + "</int></Properties>";
    };
    unsigned volume = 0;
    for (auto path : {files / relative, "/data/data/com.roblox.client/files" / relative,
                      "/data/user/0/com.roblox.client/files" / relative, relative, "." / relative,
                      fs::path(".//./appData//GlobalBasicSettings_13.xml"),
                      files / "appData/./GlobalBasicSettings_13.xml",
                      fs::path("/data/data/com.roblox.client/files//appData/GlobalBasicSettings_13.xml")}) {
        auto pending = path.string() + ".RBX01234567";
        auto xml = settings("144", ++volume);
        int fd = open_file(pending.c_str(), O_WRONLY | O_CREAT | O_EXCL, 0600);
        assert(fd >= 0 && write(fd, xml.data(), xml.size()) == ssize_t(xml.size()) && close(fd) == 0);
        assert(rename_file(pending.c_str(), path.c_str()) == 0);
        std::string saved;
        std::getline(std::ifstream(files / relative), saved);
        assert(saved == settings("-1", volume));
        assert(info(path.c_str(), &mapped) == 0 && mapped.st_size == off_t(xml.size()));
        fd = open_file(path.c_str(), O_RDONLY);
        char bytes[256];
        assert(fd >= 0 && read(fd, bytes, sizeof bytes) == ssize_t(xml.size()) && close(fd) == 0);
        assert(std::string_view(bytes, xml.size()) == xml);
    }

    // A parent component can refer to another directory through a symlink.
    fs::create_directories(root / "alternate/appData");
    fs::create_directory(root / "alternate/nested");
    fs::create_directory_symlink(root / "alternate/nested", "via-link");
    std::ofstream(root / "alternate" / relative) << "other";
    assert(info("via-link/../appData//GlobalBasicSettings_13.xml", &mapped) == 0);
    assert(mapped.st_size == 5);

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
    expect_asset(content / "../android/../ExtraContent/c.bin");
    expect_asset(content.string() + "/..//android/b.bin");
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
    expect_missing(content / "../android/b.bin/.");
    expect_missing(content / "../android/b.bin/");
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
    assert(info(relative.c_str(), &st) == -1);
    assert(info("./exe/cacert.pem", &st) == 0 && st.st_size == 5);
    assert(info("exe/cacert.pem", &st) == 0 && st.st_size == 5);

    // When the saved cap already matches, Android aliases still need
    // translation from the temporary file through the atomic rename.
    std::ofstream(files / relative) << settings("144", volume);
    stain_configure(files.c_str());
    rename_file = lookup<int(const char*, const char*)>("rename");
    for (auto path : {"/data/data/com.roblox.client/files" / relative,
                      "/data/user/0/com.roblox.client/files" / relative}) {
        const auto pending = path.string() + ".RBX01234567";
        const auto xml = settings("144", ++volume);
        int fd = open_file(pending.c_str(), O_WRONLY | O_CREAT | O_EXCL, 0600);
        assert(fd >= 0 && write(fd, xml.data(), xml.size()) == ssize_t(xml.size()) && close(fd) == 0);
        assert(rename_file(pending.c_str(), path.c_str()) == 0);
        std::string saved;
        std::getline(std::ifstream(files / relative), saved);
        assert(saved == xml);
    }
    fs::current_path(original);
    fs::remove_all(root);
}
