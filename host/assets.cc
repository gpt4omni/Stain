#include "assets.h"
#include "profile.h"
#include "runtime.h"
#include "texture.h"

#include <libdeflate.h>
#include <zip.h>

#include <algorithm>
#include <bit>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <deque>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <string_view>
#include <unordered_map>
#include <utility>
#include <vector>

#include <fcntl.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>

namespace {
namespace profile = stain::profile;
using profile::Stage;
constexpr std::string_view prefix = "assets/";
enum class Access { Metadata, Guest, Original, ZipOnly };

// Drop one-use input pages from read-only file mappings. Existing views
// stay valid. Leave partial pages to their neighbors.
void release_pages(const uint8_t* data, size_t length) {
    const long page = sysconf(_SC_PAGESIZE);
    if (page <= 0) return;
    const auto offset = reinterpret_cast<uintptr_t>(data) % page;
    const size_t first = offset ? page - offset : 0;
    if (first >= length) return;
    length -= first;
    length -= length % page;
    if (length) madvise(const_cast<uint8_t*>(data + first), length, MADV_DONTNEED);
}

struct Mapping {
    int fd = -1;
    const uint8_t* data = nullptr;
    size_t size = 0;

    bool load(const char* path, size_t limit) {
        fd = open(path, O_RDONLY | O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK);
        struct stat st{};
        if (fd < 0 || fstat(fd, &st) || !S_ISREG(st.st_mode) ||
            st.st_size <= 0 || size_t(st.st_size) > limit) return false;
        void* p = mmap(nullptr, st.st_size, PROT_READ, MAP_PRIVATE, fd, 0);
        if (p == MAP_FAILED) return false;
        data = static_cast<const uint8_t*>(p);
        size = st.st_size;
        return true;
    }

    void close_file() {
        if (fd >= 0) close(fd);
        fd = -1;
    }

    ~Mapping() {
        if (data) munmap(const_cast<uint8_t*>(data), size);
        close_file();
    }
};

struct Entry {
    std::string_view name;
    Entry* next = nullptr;
    // Only payload metadata survives indexing. The depot bounds individual
    // sizes and APK offsets to 512 MiB. Keep the cumulative cache offset wide.
    struct {
        uint32_t data, size, compressed, crc, method;
    } zip;
    std::atomic<bool> ready{};
    bool convertible;
    bool primary_bc1 = false;
    const uint8_t* data = nullptr;
    size_t cache_offset;
    std::unique_ptr<uint8_t[]> owned;
    std::unique_ptr<uint8_t[]> alternate;
    std::once_flag alternate_once;
    std::mutex load_mutex;

    Entry(std::string_view key, const depot_Entry& z, size_t offset, bool eligible)
        : name(key), zip{uint32_t(z.data), uint32_t(z.size), uint32_t(z.compressed), z.crc, z.method},
          convertible(eligible), cache_offset(offset) {}

    std::unique_ptr<uint8_t[]> convert(const uint8_t* raw) const {
        profile::Scope scope(Stage::Convert);
        auto bc1 = stain::etc1_to_bc1({raw, zip.size});
        if (bc1) profile::add(Stage::Convert, zip.size);
        return bc1;
    }

    std::unique_ptr<uint8_t[]> decode(const uint8_t* source, bool zip_only) const {
        // Both the uncached fallback and the benchmark control require
        // exactly the declared output length and the APK's CRC.
        std::unique_ptr<uint8_t[]> buf(new (std::nothrow) uint8_t[zip.size]);
        if (!buf) return {};
        if (zip.method == 0) {
            std::memcpy(buf.get(), source, zip.size);
        } else {
            profile::Scope scope(Stage::Inflate);
            auto decoder = libdeflate_alloc_decompressor();
            if (!decoder) return {};
            size_t consumed = 0;
            auto status = libdeflate_deflate_decompress_ex(
                decoder, source, zip.compressed, buf.get(), zip.size, &consumed, nullptr);
            libdeflate_free_decompressor(decoder);
            // Repeated opens reuse the result. A device change can fault
            // the input pages back in. Leave the benchmark control alone.
            if (!zip_only) release_pages(source, zip.compressed);
            if (status != LIBDEFLATE_SUCCESS || consumed != zip.compressed) return {};
            profile::add(Stage::Deflate, consumed);
            profile::add(Stage::Inflate, zip.size);
        }
        if (libdeflate_crc32(0, buf.get(), zip.size) != zip.crc) return {};
        return buf;
    }

    void load(const Mapping& apk, const Mapping& cache, bool zip_only, bool fallback) {
        auto source = apk.data + zip.data;
        if (!zip_only) {
            if (zip.method == 0) {
                // The package was authenticated at installation. A stored
                // entry needs neither a second copy nor an eager page walk.
                data = source;
                profile::add(Stage::Mapped, zip.size);
                return;
            }
            if (cache.data && cache_offset + zip.size <= cache.size) {
                auto p = cache.data + cache_offset;
                if (libdeflate_crc32(0, p, zip.size) == zip.crc) {
                    data = p;
                    profile::add(Stage::Mapped, zip.size);
                    return;
                }
                release_pages(p, zip.size);
            }
        }

        auto buf = decode(source, zip_only);
        if (!buf) return;
        // On a cache miss no raw view has escaped yet. Keep just the
        // converted image until a reader actually needs the original.
        if (fallback && convertible) {
            profile::Scope scope(Stage::Convert);
            if (stain::etc1_to_bc1_in_place({buf.get(), zip.size})) {
                profile::add(Stage::Convert, zip.size);
                primary_bc1 = true;
            } else {
                convertible = false;
            }
        }
        owned = std::move(buf);
        data = owned.get();
    }

    const uint8_t* bytes(const Mapping& apk, bool fallback) {
        if (!convertible || fallback == primary_bc1) return data;
        // The device can change while existing readers still hold views.
        // Never replace either published representation.
        std::call_once(alternate_once, [&] {
            if (primary_bc1) {
                alternate = decode(apk.data + zip.data, false);
            } else {
                alternate = convert(data);
                if (alternate && !owned) release_pages(data, zip.size);
            }
        });
        if (alternate) return alternate.get();
        return primary_bc1 ? nullptr : data;
    }
};

} // namespace

struct AAssetManager {
    Mapping apk, cache;
    // The records contain nonmovable locks. Keep them at stable addresses
    // in archive order and index only the asset names.
    std::deque<Entry> entries;
    std::vector<Entry*> slots;
    std::mutex directory_mutex;
    std::unordered_map<std::string, std::string> directories;

    // Follow the chain to the exact key or its empty link. Only init
    // writes these links, before the manager is published to readers.
    Entry*& slot(std::string_view name) {
        auto hash = std::hash<std::string_view>{}(name);
        auto** link = &slots[hash & (slots.size() - 1)];
        while (*link && (*link)->name != name) link = &(*link)->next;
        return *link;
    }

    bool init(const char* path) {
        profile::Scope scope(Stage::AssetIndex);
        if (!apk.load(path, 512u << 20)) return false;
        auto start = stain_directory(apk.data, apk.size);
        auto end = stain_directory_end(apk.data, apk.size);
        if (!start || end <= start || end + 22 > apk.size) return false;
        auto count = apk.data[end + 10] + (apk.data[end + 11] << 8);
        size_t offset = 0;
        for (auto pos = start; pos < end;) {
            if (!count--) return false;
            auto z = stain_entry(apk.data, apk.size, pos);
            if (z.next <= pos || z.next > end || z.data + z.compressed > start) return false;
            pos = z.next;
            std::string_view name(reinterpret_cast<const char*>(apk.data + z.name), z.name_len);
            if (!name.starts_with(prefix) || name.ends_with('/')) continue;
            name.remove_prefix(prefix.size());
            const bool texture = name.starts_with("android/textures/") &&
                                 (name.ends_with(".ktx") || name.ends_with(".tex"));
            if (name.find('\0') != name.npos) return false;
            entries.emplace_back(name, z, offset, texture);
            if (z.method == 8) offset += z.size;
        }
        if (count || entries.empty()) return false;
        // The EOCD count includes non-assets. Allocate once for actual files.
        slots.resize(std::bit_ceil(2 * entries.size()));
        for (auto& entry : entries) {
            auto& bucket = slot(entry.name);
            if (bucket) return false;
            bucket = &entry;
        }
        if (offset) {
            std::string filename(path);
            filename.resize(filename.rfind('/') + 1);
            cache.load((filename + "deflated.bin").c_str(), offset);
            // Only the APK needs an open descriptor for future guest readers.
            // The optional cache mapping keeps its bytes after close().
            cache.close_file();
        }
        // Validation looked at every local header, including non-assets.
        // Only the central directory holds the names we keep.
        release_pages(apk.data, start);
        profile::add(Stage::AssetIndex, entries.size());
        return true;
    }

    std::string_view directory(const char* requested) {
        std::string path(requested);
        if (!path.empty() && path.back() != '/') path += '/';
        std::lock_guard lock(directory_mutex);
        auto it = directories.find(path);
        if (it != directories.end()) return it->second;

        std::vector<std::string_view> files;
        size_t size = 0;
        for (const auto& entry : entries) {
            auto name = entry.name;
            if (!name.starts_with(path)) continue;
            name.remove_prefix(path.size());
            if (name.find('/') != name.npos) continue;
            files.push_back(name);
            size += name.size() + 1;
        }
        // The ZIP names lack C terminators. Pack each enumerated directory
        // once, without retaining misses or allocating per filename. The
        // map never erases a listing and rehash preserves references.
        if (files.empty()) return {};
        std::sort(files.begin(), files.end());
        std::string listing;
        listing.reserve(size);
        for (auto file : files) {
            listing += file;
            listing += '\0';
        }
        return directories.emplace(std::move(path), std::move(listing)).first->second;
    }

    struct View {
        const Entry* entry;
        const uint8_t* data;
    };

    View view(std::string_view name, Access access = Access::Guest) {
        auto* found = slot(name);
        if (!found) {
            profile::add(Stage::AssetMiss);
            return {};
        }
        auto& entry = *found;
        const bool fallback = access == Access::Guest && stain_etc1_fallback;
        // Only the first payload readers need the per-entry lock. Publish
        // the complete result, including a failed decode, to later readers.
        if (!entry.ready.load(std::memory_order_acquire)) {
            // stat and access need only the validated directory record.
            // Leave CRC checks and any permanent decode buffer for a reader.
            // Only immutable metadata may be used while a load is in flight.
            if (access == Access::Metadata) {
                profile::add(Stage::AssetHit);
                return {&entry, nullptr};
            }
            std::lock_guard lock(entry.load_mutex);
            if (!entry.ready.load(std::memory_order_relaxed)) {
                entry.load(apk, cache, access == Access::ZipOnly, fallback);
                entry.ready.store(true, std::memory_order_release);
            }
        }
        auto data = entry.data;
        if (data && access != Access::Metadata) data = entry.bytes(apk, fallback);
        profile::add(data ? Stage::AssetHit : Stage::AssetMiss);
        return data ? View{&entry, data} : View{};
    }

    // Reopening /proc/self/fd keeps the original inode, even across an
    // update, and unlike dup gives each reader an independent seek position.
    int open_apk() const {
        char path[64];
        std::snprintf(path, sizeof(path), "/proc/self/fd/%d", apk.fd);
        return open(path, O_RDONLY | O_CLOEXEC);
    }
};

struct AAsset {
    const Entry* entry;
    const uint8_t* data;
    off_t pos;
};

struct AAssetDir {
    std::string_view files;
    size_t pos = 0;
};

namespace {
std::unique_ptr<AAssetManager> manager;

AAssetManager* AAssetManager_fromJava(void*, void*) { return manager.get(); }

AAsset* AAssetManager_open(AAssetManager* mgr, const char* name, int mode) {
    if (!mgr || !name || mode < 0 || mode > 3) return nullptr;
    auto [entry, data] = mgr->view(name);
    return entry ? new (std::nothrow) AAsset{entry, data, 0} : nullptr;
}

AAssetDir* AAssetManager_openDir(AAssetManager* mgr, const char* path) {
    if (!mgr || !path) return nullptr;
    return new (std::nothrow) AAssetDir{mgr->directory(path)};
}

const char* AAssetDir_getNextFileName(AAssetDir* dir) {
    if (!dir || dir->pos >= dir->files.size()) return nullptr;
    auto file = dir->files.data() + dir->pos;
    dir->pos += std::strlen(file) + 1;
    return file;
}

void AAssetDir_rewind(AAssetDir* dir) { if (dir) dir->pos = 0; }
void AAssetDir_close(AAssetDir* dir) { delete dir; }
void AAsset_close(AAsset* asset) { delete asset; }

const void* AAsset_getBuffer(AAsset* asset) { return asset ? asset->data : nullptr; }
int AAsset_isAllocated(AAsset* asset) {
    return asset && (asset->entry->owned || asset->data != asset->entry->data);
}
off_t AAsset_getLength(AAsset* asset) { return asset ? off_t(asset->entry->zip.size) : 0; }
off_t AAsset_getRemainingLength(AAsset* asset) {
    return asset ? AAsset_getLength(asset) - asset->pos : 0;
}

int AAsset_read(AAsset* asset, void* buf, size_t count) {
    if (!asset || (!buf && count)) return -1;
    count = std::min(count, size_t(AAsset_getRemainingLength(asset)));
    if (count) std::memcpy(buf, asset->data + asset->pos, count);
    asset->pos += count;
    return int(count);
}

off_t AAsset_seek(AAsset* asset, off_t offset, int whence) {
    if (!asset) return -1;
    auto length = AAsset_getLength(asset);
    off_t base;
    switch (whence) {
        case SEEK_SET: base = 0; break;
        case SEEK_CUR: base = asset->pos; break;
        case SEEK_END: base = length; break;
        default: return -1;
    }
    if (offset < -base || offset > length - base) return -1;
    asset->pos = base + offset;
    return asset->pos;
}

int AAsset_openFileDescriptor(AAsset* asset, off_t* start, off_t* length) {
    if (!asset || asset->entry->zip.method != 0 || asset->data != asset->entry->data ||
        !start || !length) return -1;
    int fd = manager->open_apk();
    if (fd < 0) return -1;
    *start = asset->entry->zip.data;
    *length = AAsset_getLength(asset);
    return fd;
}

// Enumerate independently, checking file count, names, sizes, contents and EOF.
// libzip handles only verification, outside both timed sections.
bool verify(const std::vector<std::string_view>& names) {
    int fd = manager->open_apk();
    if (fd < 0) return false;
    std::unique_ptr<zip_t, decltype(&zip_discard)> zip(zip_fdopen(fd, 0, nullptr), zip_discard);
    if (!zip) {
        close(fd);
        return false;
    }

    uint8_t buf[65536];
    size_t index = 0;
    auto count = zip_get_num_entries(zip.get(), 0);
    for (zip_int64_t i = 0; i < count; ++i) {
        zip_stat_t st;
        if (zip_stat_index(zip.get(), i, ZIP_FL_ENC_RAW, &st) != 0) return false;
        std::string_view name(st.name);
        if (!name.starts_with(prefix) || name.ends_with('/')) continue;
        name.remove_prefix(prefix.size());
        if (index == names.size() || name != names[index++]) return false;
        auto [entry, data] = manager->view(name, Access::Original);
        if (!entry || entry->zip.size != st.size) return false;
        std::unique_ptr<zip_file_t, decltype(&zip_fclose)> file(
            zip_fopen_index(zip.get(), i, 0), zip_fclose);
        if (!file) return false;
        size_t pos = 0;
        while (pos < st.size) {
            auto n = zip_fread(file.get(), buf, std::min(sizeof(buf), st.size - pos));
            if (n <= 0 || std::memcmp(data + pos, buf, n)) return false;
            pos += n;
        }
        if (zip_fread(file.get(), buf, 1) != 0) return false;
    }
    return index == names.size();
}
} // namespace

bool stain_assets_init(const char* path) {
    if (manager || !path || path[0] != '/') return false;
    auto mgr = std::make_unique<AAssetManager>();
    if (!mgr->init(path)) return false;
    manager = std::move(mgr);
    return true;
}

bool stain_asset_view(const char* name, const void** data, size_t* bytes) {
    if (!manager || !name || !bytes) return false;
    auto [entry, payload] = manager->view(name, data ? Access::Guest : Access::Metadata);
    if (!entry) return false;
    if (data) *data = payload;
    *bytes = entry->zip.size;
    return true;
}

int stain_assets_benchmark(bool zip_only) {
    if (!manager) return 1;
    auto access = zip_only ? Access::ZipOnly : Access::Original;
    // The index retains archive order.
    std::vector<std::string_view> names;
    names.reserve(manager->entries.size());
    for (const auto& entry : manager->entries) names.push_back(entry.name);
    auto pass = [access, &names] {
        for (auto name : names) {
            if (!manager->view(name, access).entry) return false;
        }
        return true;
    };
    using Clock = std::chrono::steady_clock;
    auto start = Clock::now();
    if (!pass()) return 1;
    auto first = Clock::now();
    // Consume the payload in both paths, including the page faults a view
    // alone can defer. Use the same streaming workload and entry order.
    uint32_t crc = 0;
    for (auto name : names) {
        auto [entry, data] = manager->view(name, access);
        crc = libdeflate_crc32(crc, data, entry->zip.size);
    }
    auto consumed = Clock::now();
    for (int i = 0; i < 64; ++i) if (!pass()) return 1;
    auto end = Clock::now();
    size_t bytes = 0, mapped = 0;
    for (const auto& entry : manager->entries) {
        bytes += entry.zip.size;
        if (!entry.owned) mapped += entry.zip.size;
    }
    bool ok = verify(names);
    using Micros = std::chrono::duration<double, std::micro>;
    std::printf("{\"assets\":%zu,\"bytes\":%zu,\"mapped_bytes\":%zu,"
                "\"stream_us\":%.3f,\"crc32\":%u,\"first_us\":%.3f,\"repeat64_us\":%.3f,\"verified\":%s}\n",
                names.size(), bytes, mapped, Micros(consumed - start).count(), crc, Micros(first - start).count(),
                Micros(end - consumed).count(), ok ? "true" : "false");
    return ok ? 0 : 1;
}

void* stain_assets(const char* symbol) {
    if (!symbol || std::strncmp(symbol, "AAsset", 6)) return nullptr;
#define RESOLVE(fn) if (!std::strcmp(symbol, #fn)) return reinterpret_cast<void*>(&fn)
    RESOLVE(AAssetManager_fromJava);
    RESOLVE(AAssetManager_open);
    RESOLVE(AAssetManager_openDir);
    RESOLVE(AAssetDir_getNextFileName);
    RESOLVE(AAssetDir_rewind);
    RESOLVE(AAssetDir_close);
    RESOLVE(AAsset_close);
    RESOLVE(AAsset_read);
    RESOLVE(AAsset_getBuffer);
    RESOLVE(AAsset_isAllocated);
    // Android x86-64 uses 64-bit offsets in both versions of these calls.
    static_assert(sizeof(off_t) == 8);
#define RESOLVE_OFF(fn) RESOLVE(fn); if (!std::strcmp(symbol, #fn "64")) return reinterpret_cast<void*>(&fn)
    RESOLVE_OFF(AAsset_getLength);
    RESOLVE_OFF(AAsset_getRemainingLength);
    RESOLVE_OFF(AAsset_seek);
    RESOLVE_OFF(AAsset_openFileDescriptor);
#undef RESOLVE_OFF
#undef RESOLVE
    return nullptr;
}
