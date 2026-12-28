#pragma once

#include <cstdint>
#include <map>
#include <optional>
#include <string_view>

namespace stain::profile {
struct GpuSample {
    double busy_pct;
    const char* source;
};

// Prepare after the renderer opens its device, only in a profiled run.
void gpu_start();
// Called by the reporter outside the frame lock. No device access before start.
std::optional<GpuSample> gpu_sample();

namespace detail {
// A DRM file can have several descriptors. Count each client only once.
struct GraphicsUsage {
    struct Engine { uint64_t ns, capacity; };
    std::map<std::pair<uint64_t, uint64_t>, Engine> clients;
    bool has_drm{};
    void include(uint64_t device, std::string_view fdinfo);
    std::optional<double> since(const GraphicsUsage& prior, uint64_t elapsed_ns);
};
}
}
