#include "session_data.h"

#include <json-c/json.h>
#include <algorithm>
#include <array>
#include <charconv>
#include <ctime>
#include <limits>
#include <memory>

namespace stain::session {
namespace {
using Object = std::unique_ptr<json_object, decltype(&json_object_put)>;
using std::string_view;

Object parse(string_view text) {
    Object root(nullptr, json_object_put);
    if (text.empty() || text.size() > 128 * 1024 || text.find('\0') != text.npos) return root;
    std::unique_ptr<json_tokener, decltype(&json_tokener_free)> parser(json_tokener_new_ex(8), json_tokener_free);
    json_tokener_set_flags(parser.get(), JSON_TOKENER_STRICT | JSON_TOKENER_VALIDATE_UTF8);
    root.reset(json_tokener_parse_ex(parser.get(), text.data(), int(text.size())));
    if (!json_object_is_type(root.get(), json_type_object)) root.reset();
    return root;
}

std::string field(json_object* obj, const char* name, size_t limit) {
    auto v = json_object_object_get(obj, name);
    if (!json_object_is_type(v, json_type_string)) return {};
    size_t length = json_object_get_string_len(v);
    if (length > limit) return {};
    std::string value(json_object_get_string(v), length);
    if (std::any_of(value.begin(), value.end(), [](unsigned char c) { return c < 32 || c == 127; })) return {};
    return value;
}

int64_t number(json_object* obj, const char* name, int64_t fallback) {
    auto v = json_object_object_get(obj, name);
    if (!json_object_is_type(v, json_type_int) || json_object_get_uint64(v) > INT64_MAX) return fallback;
    return json_object_get_int64(v);
}

bool flag(json_object* obj, const char* name, bool fallback) {
    auto v = json_object_object_get(obj, name);
    return json_object_is_type(v, json_type_boolean) ? json_object_get_boolean(v) : fallback;
}

std::optional<User> identity(json_object* obj) {
    if (!obj) return {};
    User user;
    user.id = number(obj, "userId", 0);
    user.username = field(obj, "username", 256);
    if (user.id <= 0 || user.username.empty()) return {};
    user.display_name = field(obj, "displayName", 1024);
    auto membership = number(obj, "membershipType", 0);
    if (membership >= 0 && membership <= std::numeric_limits<jint>::max()) user.membership = membership;
    user.under13 = flag(obj, "isUnder13", true);
    user.subscribed = flag(obj, "hasRobloxSubscription", false);
    return user;
}

constexpr size_t max_cookie = 16 * 1024;
bool valid(string_view value, int64_t expires) {
    return !value.empty() && value.size() <= max_cookie && (expires == 0 || expires > std::time(nullptr)) &&
           std::all_of(value.begin(), value.end(), [](unsigned char c) {
               return c > 32 && c < 127 && c != ';' && c != ',' && c != '"' && c != '\\';
           });
}
} // namespace

std::optional<User> parse_user(string_view json) {
    return identity(parse(json).get());
}

// NativeSettings returns Netscape records separated by "; ". Only the
// domain-wide sign-in cookie belongs in this store. Never persist unrelated
// tracking cookies or turn a host/path-specific cookie into a global one.
std::optional<Cookie> parse_cookie(string_view jar) {
    std::optional<Cookie> found;
    while (!jar.empty()) {
        auto end = jar.find("; ");
        auto row = jar.substr(0, end);
        jar = end == jar.npos ? string_view{} : jar.substr(end + 2);
        if (row.starts_with("#HttpOnly_")) row.remove_prefix(10);
        std::array<string_view, 6> columns;
        for (auto& col : columns) {
            auto pos = row.find('\t');
            if (pos == row.npos) return {};
            col = row.substr(0, pos);
            row.remove_prefix(pos + 1);
        }
        if (columns[5] != cookie_name || columns[0] != domain || columns[1] != "TRUE" ||
            columns[2] != "/" || (columns[3] != "TRUE" && columns[3] != "FALSE")) continue;
        int64_t expires{};
        auto expiry = columns[4];
        auto last = expiry.data() + expiry.size();
        auto parsed = std::from_chars(expiry.data(), last, expires);
        if (found || parsed.ec != std::errc{} || parsed.ptr != last || !valid(row, expires)) return {};
        found = Cookie{std::string(row), expires};
    }
    return found;
}

// One item makes a keyring update atomic across the two halves of sign-in.
std::string encode(const Record& record) {
    const auto& u = record.user;
    Object obj(json_object_new_object(), json_object_put);
    auto add = [&](const char* key, json_object* v) { json_object_object_add(obj.get(), key, v); };
    add("version", json_object_new_int(1));
    add("userId", json_object_new_int64(u.id));
    add("username", json_object_new_string(u.username.c_str()));
    add("displayName", json_object_new_string(u.display_name.c_str()));
    add("membershipType", json_object_new_int(u.membership));
    add("isUnder13", json_object_new_boolean(u.under13));
    add("hasRobloxSubscription", json_object_new_boolean(u.subscribed));
    add("session", json_object_new_string(record.cookie.value.c_str()));
    add("expires", json_object_new_int64(record.cookie.expires));
    return json_object_to_json_string_ext(obj.get(), JSON_C_TO_STRING_PLAIN);
}

std::optional<Record> decode(string_view json) {
    auto obj = parse(json);
    if (!obj || number(obj.get(), "version", 0) != 1) return {};
    auto u = identity(obj.get());
    auto value = field(obj.get(), "session", max_cookie);
    auto expires = number(obj.get(), "expires", -1);
    if (!u || !valid(value, expires)) return {};
    return Record{std::move(*u), {std::move(value), expires}};
}
} // namespace stain::session
