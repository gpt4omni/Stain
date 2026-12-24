#pragma once

#include <ifaddrs.h>
#include <net/if.h>
#include <net/if_arp.h>
#include <net/route.h>
#include <netinet/in.h>
#include <netpacket/packet.h>
#include <sstream>
#include <string>

namespace stain {
enum class Transport { Unknown, Wifi, Ethernet };

struct Link {
    std::string device;
    Transport transport{Transport::Unknown};
    bool operator==(const Link&) const = default;
};

// A local route and address establish link status only. They don't establish
// Internet reachability, validation, metering or other Android capabilities.
Link default_link();

inline bool usable_address(const ifaddrs* entry, int family) {
    const auto flags = entry->ifa_flags;
    if (!entry->ifa_addr || entry->ifa_addr->sa_family != family ||
        !(flags & IFF_UP) || !(flags & IFF_RUNNING) || (flags & IFF_LOOPBACK)) return false;
    if (family == AF_INET) {
        auto address = reinterpret_cast<const sockaddr_in*>(entry->ifa_addr);
        auto ip = ntohl(address->sin_addr.s_addr);
        return ip && (ip >> 24) != 127 && (ip >> 16) != 0xa9fe && (ip >> 28) < 14;
    }
    auto& ip = reinterpret_cast<const sockaddr_in6*>(entry->ifa_addr)->sin6_addr;
    return !IN6_IS_ADDR_UNSPECIFIED(&ip) && !IN6_IS_ADDR_LOOPBACK(&ip) &&
           !IN6_IS_ADDR_LINKLOCAL(&ip) && !IN6_IS_ADDR_MULTICAST(&ip);
}

// Linux exposes separate IPv4 and IPv6 routing tables with different metric
// formats. Pick the lowest-metric usable IPv4 default, then try IPv6 alone.
// This is a default-link approximation, not destination-specific policy routing.
inline Link select_link(const ifaddrs* entries, std::istream& ipv4, std::istream& ipv6,
                        bool (*wireless)(const char*)) {
    Link link;
    for (int family : {AF_INET, AF_INET6}) {
        unsigned best = 0;
        std::string row;
        while (std::getline(family == AF_INET ? ipv4 : ipv6, row)) {
            std::istringstream fields(row);
            std::string name, destination, skip;
            unsigned metric, flags;
            if (family == AF_INET) {
                std::string mask;
                if (!(fields >> name >> destination >> skip >> std::hex >> flags
                             >> skip >> skip >> std::dec >> metric >> mask) ||
                    destination != "00000000" || mask != "00000000") continue;
            } else {
                std::string prefix, source_prefix;
                if (!(fields >> destination >> prefix >> skip >> source_prefix >> skip
                             >> std::hex >> metric >> skip >> skip >> flags >> name) ||
                    destination != "00000000000000000000000000000000" ||
                    prefix != "00" || source_prefix != "00") continue;
            }
            if (!(flags & RTF_UP) || (flags & (RTF_REJECT | RTF_HOST)) ||
                (!link.device.empty() && metric >= best)) continue;
            for (auto p = entries; p; p = p->ifa_next) {
                if (p->ifa_name && name == p->ifa_name && usable_address(p, family)) {
                    best = metric;
                    link.device = name;
                    break;
                }
            }
        }
        if (!link.device.empty()) break;
    }
    if (link.device.empty()) return link;
    if (wireless(link.device.c_str())) {
        link.transport = Transport::Wifi;
    } else {
        for (auto p = entries; p; p = p->ifa_next) {
            if (!p->ifa_name || link.device != p->ifa_name || !p->ifa_addr ||
                p->ifa_addr->sa_family != AF_PACKET) continue;
            auto packet = reinterpret_cast<const sockaddr_ll*>(p->ifa_addr);
            if (packet->sll_hatype == ARPHRD_ETHER) link.transport = Transport::Ethernet;
            break;
        }
    }
    return link;
}
} // namespace stain
