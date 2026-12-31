#include "preferences.h"

#include <cerrno>
#include <charconv>
#include <cstdio>
#include <fcntl.h>
#include <string_view>
#include <sys/stat.h>
#include <unistd.h>
#include <utility>

namespace stain::framerate {
namespace {
using namespace std::literals;
constexpr int max_settings_size = 256 * 1024;
constexpr auto tag = R"(<int name="FramerateCap">)"sv;
constexpr auto fresh = R"(<roblox version="4"><Item class="UserGameSettings"><Properties><int name="FramerateCap">-1</int></Properties></Item></roblox>)"sv;

template <class Operation>
auto retry(Operation op) {
    auto result = op();
    while (result < 0 && errno == EINTR) result = op();
    return result;
}

struct File {
    int fd;
    File(const char* path, int mode) : fd(retry([&] {
        return open(path, mode | O_CLOEXEC | O_NONBLOCK | O_NOFOLLOW);
    })) {}
    ~File() { if (fd >= 0) close(fd); }

    bool read(std::string& text) const {
        struct stat st{};
        if (retry([&] { return fstat(fd, &st); }) || !S_ISREG(st.st_mode) ||
            st.st_uid != geteuid() || st.st_nlink != 1 ||
            st.st_size <= 0 || st.st_size > max_settings_size) return false;
        text.resize(st.st_size);
        for (size_t pos = 0; pos < text.size();) {
            auto count = retry([&] { return pread(fd, text.data() + pos, text.size() - pos, pos); });
            if (count <= 0) return false;
            pos += count;
        }
        return true;
    }

    // Replace either the integer alone or, when its width changes, the
    // whole suffix from that integer to the end of the file.
    bool replace(size_t pos, std::string_view before, std::string_view after) const {
        const bool shrink = after.size() < before.size();
        while (!after.empty()) {
            auto count = retry([&] { return pwrite(fd, after.data(), after.size(), pos); });
            if (count < 0) return false;
            if (count == 0) { errno = EIO; return false; }
            after.remove_prefix(count);
            pos += count;
        }
        return !shrink || !retry([&] { return ftruncate(fd, pos); });
    }
};

// Accept only the player's known integer field. Leave unknown formats alone.
std::string_view cap(std::string_view text) {
    const auto pos = text.find(tag);
    if (pos == text.npos || text.find(tag, pos + tag.size()) != text.npos) return {};
    text.remove_prefix(pos + tag.size());
    int number;
    const auto result = std::from_chars(text.data(), text.data() + text.size(), number);
    if (result.ec != std::errc{} || number < -1 || !text.substr(result.ptr - text.data()).starts_with("</int>"))
        return {};
    return text.substr(0, result.ptr - text.data());
}
} // namespace

void Preferences::configure(const std::filesystem::path& files, unsigned fps) {
    requested.clear();
    xml.reset();
    if (!fps) return;
    file = files / "appData/GlobalBasicSettings_13.xml";
    std::string text;
    File settings(file.c_str(), O_RDONLY);
    if (settings.fd < 0 && errno == ENOENT) text = fresh;
    else if (!settings.read(text)) text.clear();
    const auto current = cap(text);
    if (current.empty()) {
        std::fputs("stain: cannot read frame rate preference, using the game's setting.\n", stderr);
        return;
    }
    auto target = std::to_string(fps);
    if (current == target) return;
    // A wider cap must not make the player's next save too large for commit().
    if (text.size() - current.size() + target.size() > max_settings_size) return;
    requested = std::move(target);
    original = current;
    text.replace(current.data() - text.data(), current.size(), requested);
    xml = std::make_shared<const std::string>(std::move(text));
}

std::shared_ptr<const std::string> Preferences::view(const std::filesystem::path& path) const {
    return view_native(path.native());
}

std::shared_ptr<const std::string> Preferences::view_native(std::string_view path) const {
    if (!active() || path != file) return {};
    std::lock_guard guard(mutex);
    return xml;
}

int Preferences::commit(const char* from, const char* to) {
    const std::string_view src(from);
    if (!active() || (to != file && src != file)) return std::rename(from, to);

    std::lock_guard guard(mutex);
    // Only the player's sibling .RBX save carries our injected value. If
    // another rename moves or replaces the settings, readers need the disk
    // file instead of the old snapshot. A replacement owns its own cap.
    const auto suffix = src.starts_with(file) ? src.substr(file.size()) : std::string_view{};
    if (!suffix.starts_with(".RBX") || suffix.find('/') != suffix.npos) {
        if (std::rename(from, to)) return -1;
        if (src != to) {
            xml.reset();
            if (src != file) original.clear();
        }
        return 0;
    }
    File pending(from, O_RDWR);
    if (pending.fd < 0) return -1;
    auto next = std::make_shared<std::string>();
    if (!pending.read(*next)) { errno = EIO; return -1; }
    const auto value = cap(*next);
    if (!original.empty() && value == requested) {
        const size_t pos = value.data() - next->data();
        std::string_view live = value, saved = original;
        std::string tail;
        if (live.size() != saved.size()) {
            live = std::string_view(*next).substr(pos);
            tail = original;
            tail += live.substr(value.size());
            saved = tail;
        }
        if (!pending.replace(pos, live, saved) || std::rename(from, to)) {
            // Keep a retry from mistaking the restored cap for a menu change.
            const int error = errno;
            pending.replace(pos, saved, live);
            errno = error;
            return -1;
        }
    } else if (std::rename(from, to)) return -1;
    // Once the player changes the cap in-game, subsequent choices stick,
    // including a deliberate return to the launch target.
    if (!value.empty() && value != requested) original.clear();
    xml = std::move(next);
    return 0;
}
} // namespace stain::framerate
