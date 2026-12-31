#pragma once

#include "extent.h" // Select the host EGL ABI before Wayland defines WL_EGL_PLATFORM.
#include <SDL3/SDL.h>
#include <wayland-client.h>
#include <wayland-egl-core.h>

#include <atomic>
#include <charconv>
#include <cstdint>
#include <cstdio>
#include <mutex>
#include <string_view>

namespace stain {
// SDL leaves its viewport destination pending until the next surface commit.
// Vulkan WSI requires Wayland attach, damage and commit inside QueuePresent.
// Never split that transaction, block the SDL pump, or commit on behalf of EGL.
struct VulkanResize {
    std::mutex driver;
    std::atomic<uint64_t> revision{};
    uint64_t presented = 0;
    uint64_t first_visible = 1;
    Uint64 deadline = 0, limit = 0;
    uint64_t burst = 0;
    bool egl = false, overlap = false;

    void resized(Uint64 now) {
        auto current = ++revision;
        // Repeated expose/configure events can continue indefinitely while
        // the client is idle. Recheck after 100 ms even without a quiet gap.
        if (!deadline) {
            burst = current;
            limit = now + 100;
        }
        deadline = now + 50;
    }
    void hidden() {
        // SDL detaches the buffer on hide. A later show needs a fresh frame.
        deadline = 0;
        first_visible = ++revision;
    }
    void using_egl() {
        std::lock_guard lock(driver);
        egl = true;
    }
    template<class Present> int present(Present call) {
        if (!revision.load()) return call();
        std::lock_guard lock(driver);
        auto start = revision.load();
        int result = call();
        presented = (result == 0 || result == 1000001003) ? start : 0;
        overlap = start != revision.load();
        return result;
    }
    template<class Commit> void poll(Uint64 now, Commit commit, SDL_WindowFlags flags = 0) {
        if (!deadline || (now < deadline && now < limit)) return;
        limit = now + 100;
        if (flags & SDL_WINDOW_HIDDEN) return hidden();
        // Minimize keeps the last buffer, even when restore sends no resize.
        if (flags & SDL_WINDOW_MINIMIZED) {
            deadline = now + 50;
            return;
        }
        std::unique_lock lock(driver, std::try_to_lock);
        // A present straddling a configure may already have committed it.
        // Give the next frame one grace period after the driver returns.
        if (!lock || overlap) {
            if (lock) overlap = false;
            deadline = now + 50;
            return;
        }
        auto current = revision.load();
        const bool stale = !egl && presented >= first_visible && presented != current;
        // A recent successful present kept the surface moving. Leave
        // the final 50 ms quiet-period check armed for the last size.
        if (stale && now < deadline && presented >= burst) {
            burst = current;
            return;
        }
        deadline = 0;
        if (stale) commit();
    }
    void open() {
        std::lock_guard lock(driver);
        revision = first_visible = 1;
        deadline = presented = 0;
        egl = overlap = false;
    }
};

// SDL maps the entire Wayland buffer to the logical window on both axes.
// Use a separate EGL wrapper for fixed or reduced buffers so SDL's own
// configure handling can't resize our drawable back to native size.
// Scissor and damage rectangles already use the resulting buffer coordinates.
struct Viewport {
    Viewport() = default;
    Viewport(const Viewport&) = delete;
    Viewport& operator=(const Viewport&) = delete;

    int percent = 100;
    VulkanResize pending;
    wl_surface* destination() const { return surface; }
    Extent base(Extent output) const { return fixed.width ? fixed : output; }

    void open(SDL_PropertiesID native, Extent resolution) {
        default_window = SDL_GetPointerProperty(native, SDL_PROP_WINDOW_WAYLAND_EGL_WINDOW_POINTER, nullptr);
        if (SDL_GetPointerProperty(native, SDL_PROP_WINDOW_WAYLAND_VIEWPORT_POINTER, nullptr))
            surface = static_cast<wl_surface*>(
                SDL_GetPointerProperty(native, SDL_PROP_WINDOW_WAYLAND_SURFACE_POINTER, nullptr));
        if (surface) pending.open();
        if (resolution.width && !surface) {
            std::fprintf(stderr, "Stain: fixed resolution requires a Wayland viewport, using native resolution.\n");
            return;
        }
        fixed = resolution;
        const char* env = SDL_getenv("STAIN_RENDER_SCALE");
        if (!env || !*env) return;
        std::string_view value(env);
        if (value.size() != 2) return; // Match canonical reduced percentages accepted by the launcher.
        auto end = value.data() + value.size();
        int requested;
        auto parsed = std::from_chars(value.data(), end, requested);
        if (parsed.ec != std::errc{} || parsed.ptr != end || requested < 25 || requested >= 100) return;
        if (surface)
            percent = requested;
        else
            std::fprintf(stderr, "Stain: render scaling requires a Wayland viewport, using native resolution.\n");
    }

    // A failure resets both overrides. Recompute the layout at native resolution.
    bool create(int width, int height) {
        if (!fixed.width && percent == 100) return true;
        scaled = wl_egl_window_create(surface, width, height);
        if (scaled) return true;
        std::fprintf(stderr, "Stain: could not create scaled EGL window, using native resolution.\n");
        fixed = {};
        percent = 100;
        return false;
    }

    uintptr_t drawable() const { return reinterpret_cast<uintptr_t>(scaled ? scaled : default_window); }

    void resize(int width, int height) {
        if (scaled) wl_egl_window_resize(scaled, width, height, 0, 0);
    }

    // The SDL thread releases the wrapper after EGL teardown and before SDL
    // destroys the underlying wl_surface.
    void close() {
        pending.deadline = 0;
        pending.revision = 0;
        if (scaled) wl_egl_window_destroy(scaled);
        scaled = nullptr;
        surface = nullptr;
        default_window = nullptr;
        fixed = {};
        percent = 100;
    }

private:
    Extent fixed{};
    void* default_window = nullptr;
    wl_surface* surface = nullptr;
    wl_egl_window* scaled = nullptr;
};
}
