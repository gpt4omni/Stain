#pragma once

#include <filesystem>
#include <memory>
#include <mutex>
#include <string>
#include <string_view>

namespace stain::framerate {
// Configured before the client starts. Only the engine sees the launch
// target. Readers keep their snapshot through subsequent atomic saves.
class Preferences {
    std::string file, requested, original;
    mutable std::mutex mutex;
    std::shared_ptr<const std::string> xml;
public:
    void configure(const std::filesystem::path& files, unsigned fps);
    bool active() const { return !requested.empty(); }
    std::shared_ptr<const std::string> view(const std::filesystem::path& path) const;
    std::shared_ptr<const std::string> view_native(std::string_view path) const;
    int commit(const char* from, const char* to);
};
} // namespace stain::framerate
