#include "gpu_profile.h"

#include <dirent.h>
#include <dlfcn.h>
#include <sys/stat.h>
#include <sys/sysmacros.h>
#include <unistd.h>

#include <algorithm>
#include <atomic>
#include <charconv>
#include <chrono>
#include <cstdio>
#include <string>

namespace stain::profile {
namespace {
using Clock = std::chrono::steady_clock;

std::optional<uint64_t> number(std::string_view text, std::string_view suffix = {}) {
    while (!text.empty() && (text.front() == ' ' || text.front() == '\t')) text.remove_prefix(1);
    uint64_t value;
    auto end = text.data() + text.size();
    auto [tail, error] = std::from_chars(text.data(), end, value);
    if (error != std::errc{} || std::string_view(tail, end) != suffix) return {};
    return value;
}

bool graphics(std::string_view name) {
    return name == "gfx" || name == "render" || name == "3d" || name == "3D" || name == "gpu";
}
}

void detail::GraphicsUsage::include(uint64_t device, std::string_view text) {
    constexpr std::string_view engines = "drm-engine-", capacities = "drm-engine-capacity-";
    std::optional<uint64_t> client, busy, capacity = 1;
    std::string_view engine, group;
    while (!text.empty()) {
        auto line = text.substr(0, text.find('\n'));
        text.remove_prefix(std::min(line.size() + 1, text.size()));
        auto colon = line.find(':');
        if (colon == line.npos) continue;
        auto key = line.substr(0, colon), value = line.substr(colon + 1);
        if (key == "drm-client-id") client = number(value);
        else if (key.starts_with(capacities) && graphics(key.substr(capacities.size()))) {
            group = key.substr(capacities.size());
            capacity = number(value);
        } else if (key.starts_with(engines) && graphics(key.substr(engines.size()))) {
            if (!engine.empty()) return; // Avoid combining overlapping engine classes.
            engine = key.substr(engines.size());
            busy = number(value, " ns");
        }
    }
    if (client && busy && capacity && *capacity && (group.empty() || group == engine))
        clients.try_emplace({device, *client}, *busy, *capacity);
}

std::optional<double> detail::GraphicsUsage::since(const GraphicsUsage& prior, uint64_t elapsed_ns) {
    if (!elapsed_ns || clients.empty() || clients.size() != prior.clients.size()) return {};
    const auto device = clients.begin()->first.first;
    double ns = 0;
    for (auto& [id, engine] : clients) {
        auto it = prior.clients.find(id);
        if (it == prior.clients.end() || engine.capacity != it->second.capacity ||
            id.first != device) return {};
        // DRM counters can temporarily regress. Retain their high-water mark.
        auto before = it->second.ns;
        engine.ns = std::max(engine.ns, before);
        ns += double(engine.ns - before) / engine.capacity;
    }
    return std::min(100., ns * 100 / elapsed_ns);
}

namespace {
std::string read(const std::string& path) {
    FILE* f = fopen(path.c_str(), "re");
    if (!f) return {};
    char data[8192];
    size_t n = fread(data, 1, sizeof data, f);
    fclose(f);
    return std::string(data, n);
}

detail::GraphicsUsage engines(bool single_card) {
    detail::GraphicsUsage usage;
    auto dir = opendir("/proc/self/fdinfo");
    if (!dir) return usage;
    while (auto entry = readdir(dir)) {
        auto fd = number(entry->d_name);
        struct stat st{};
        if (!fd || fstat(*fd, &st) || !S_ISCHR(st.st_mode) || major(st.st_rdev) != 226) continue;
        usage.has_drm = true;
        // The primary and render nodes can both refer to the same card.
        usage.include(single_card ? 0 : st.st_rdev, read(std::string("/proc/self/fdinfo/") + entry->d_name));
    }
    closedir(dir);
    return usage;
}

// Device-wide counters include other clients. Decline ambiguous adapters.
std::string only_card() {
    auto dir = opendir("/sys/class/drm");
    if (!dir) return {};
    std::string card;
    while (auto entry = readdir(dir)) {
        std::string_view name(entry->d_name);
        if (!name.starts_with("card") || !number(name.substr(4))) continue;
        if (!card.empty()) {
            card.clear();
            break;
        }
        card = std::string("/sys/class/drm/") + entry->d_name + "/device/";
    }
    closedir(dir);
    return card;
}

struct Monitor {
    detail::GraphicsUsage previous;
    Clock::time_point last;
    std::string card;
    bool sysfs{}, client_stats{};
    // NVML's stable read-only C ABI. No build-time NVIDIA dependency.
    struct Utilization { unsigned gpu, memory; };
    void* library{};
    void* device{};
    int (*shutdown)(){};
    int (*rates)(void*, Utilization*){};

    Monitor() {
        card = only_card();
        previous = engines(!card.empty());
        last = Clock::now();
        client_stats = !previous.clients.empty();
        if (client_stats || !previous.has_drm || card.empty()) return;
        sysfs = access((card + "gpu_busy_percent").c_str(), R_OK) == 0;
        if (sysfs || read(card + "vendor") != "0x10de\n") return;
        library = dlopen("libnvidia-ml.so.1", RTLD_NOW | RTLD_LOCAL);
        if (!library) return;
        auto init = reinterpret_cast<int(*)()>(dlsym(library, "nvmlInit_v2"));
        auto count = reinterpret_cast<int(*)(unsigned*)>(dlsym(library, "nvmlDeviceGetCount_v2"));
        auto get = reinterpret_cast<int(*)(unsigned, void**)>(dlsym(library, "nvmlDeviceGetHandleByIndex_v2"));
        auto stop = reinterpret_cast<int(*)()>(dlsym(library, "nvmlShutdown"));
        rates = reinterpret_cast<decltype(rates)>(dlsym(library, "nvmlDeviceGetUtilizationRates"));
        if (!init || !stop || !count || !get || !rates || init()) return;
        shutdown = stop;
        unsigned n = 0;
        void* selected{};
        if (!count(&n) && n == 1 && !get(0, &selected)) device = selected;
    }
    ~Monitor() {
        if (shutdown) shutdown();
        if (library) dlclose(library);
    }

    std::optional<GpuSample> sample() {
        if (client_stats) {
            auto current = engines(!only_card().empty());
            auto now = Clock::now();
            auto delta = std::chrono::duration_cast<std::chrono::nanoseconds>(now - last);
            auto pct = current.since(previous, delta.count());
            previous = std::move(current);
            last = now;
            if (pct) return GpuSample{*pct, "drm_client"};
        } else if ((device || sysfs) && card == only_card()) {
            if (device) {
                Utilization u{};
                if (!rates(device, &u) && u.gpu <= 100) return GpuSample{double(u.gpu), "nvml_device"};
            } else if (auto pct = number(read(card + "gpu_busy_percent"), "\n"); pct && *pct <= 100)
                return GpuSample{double(*pct), "sysfs_device"};
        }
        return {};
    }
};

std::atomic<Monitor*> active{};
}

void gpu_start() {
    static Monitor monitor;
    active.store(&monitor, std::memory_order_release);
}

std::optional<GpuSample> gpu_sample() {
    auto monitor = active.load(std::memory_order_acquire);
    return monitor ? monitor->sample() : std::nullopt;
}
}
