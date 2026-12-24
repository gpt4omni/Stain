#include "connectivity.h"

#include <chrono>
#include <fstream>
#include <memory>
#include <mutex>
#include <unistd.h>

namespace {
bool wireless(const char* device) {
    auto base = std::string("/sys/class/net/") + device;
    return access((base + "/wireless").c_str(), F_OK) == 0 ||
           access((base + "/phy80211").c_str(), F_OK) == 0;
}

stain::Link read_link() {
    ifaddrs* entries = nullptr;
    if (getifaddrs(&entries) != 0) return {};
    std::unique_ptr<ifaddrs, decltype(&freeifaddrs)> guard(entries, freeifaddrs);
    std::ifstream ipv4("/proc/net/route"), ipv6("/proc/net/ipv6_route");
    return stain::select_link(entries, ipv4, ipv6, wireless);
}
} // namespace

stain::Link stain::default_link() {
    // A burst of related JNI queries can share the same local snapshot.
    using Clock = std::chrono::steady_clock;
    static std::mutex mutex;
    static Clock::time_point next;
    static Link link;
    std::lock_guard lock(mutex);
    auto now = Clock::now();
    if (now >= next) {
        link = read_link();
        next = now + std::chrono::milliseconds(500);
    }
    return link;
}
