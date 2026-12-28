#pragma once

#include "session.h"
#include <optional>

namespace stain::session {
struct Cookie {
    std::string value;
    int64_t expires{};
    bool operator==(const Cookie&) const = default;
};
struct Record {
    User user;
    Cookie cookie;
    bool operator==(const Record&) const = default;
};

inline constexpr char domain[] = ".roblox.com";
inline constexpr char cookie_name[] = ".ROBLOSECURITY";

std::optional<User> parse_user(std::string_view json);
std::optional<Cookie> parse_cookie(std::string_view jar);
std::string encode(const Record&);
std::optional<Record> decode(std::string_view json);
} // namespace stain::session
