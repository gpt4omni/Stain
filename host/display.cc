#include "display.h"
#include "assets.h"
#include "background.h"
#include "extent.h"
#include "framerate.h"
#include "gpu_profile.h"
#include "join.h"
#include "platform.h"
#include "profile.h"
#include "runtime.h"
#include "viewport.h"

#include <EGL/egl.h>
#include <EGL/eglext.h>
#include <SDL3/SDL.h>
#include <SDL3/SDL_vulkan.h>
#include <dlfcn.h>
#include <poll.h>
#include <sys/eventfd.h>
#include <unistd.h>

#include <algorithm>
#include <atomic>
#include <cerrno>
#include <cmath>
#include <cstddef>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <mutex>
#include <optional>
#include <string_view>
#include <vector>

namespace {
namespace profile = stain::profile;

// SDL supplies opaque Vulkan handles even with only the Vulkan loader installed.
// These are the 64-bit ABI structures needed for the surface translation.
struct InstanceInfo {
    uint32_t type;
    const void* next;
    uint32_t flags;
    const void* application;
    uint32_t layer_count;
    const char* const* layers;
    uint32_t extension_count;
    const char* const* extensions;
};
struct Extension { char name[256]; uint32_t version; };
// VkPhysicalDeviceFeatures consists of 55 VkBool32 values in Vulkan 1.0.
struct DeviceFeatures {
    uint32_t before_compression[20];
    uint32_t etc2, astc, bc;
    uint32_t remaining[32];
};
static_assert(sizeof(DeviceFeatures) == 220);
struct AndroidSurface {
    uint32_t type;
    const void* next;
    uint32_t flags;
    void* window;
};
struct SwapchainCreatePrefix {
    uint32_t type;
    const void* next;
    uint32_t flags;
    VkSurfaceKHR surface;
    uint32_t min_images, format, color_space;
    stain::Extent image_extent;
    uint32_t layers, usage, sharing_mode, family_count;
    const uint32_t* families;
    uint32_t transform, alpha, present_mode;
};
static_assert(offsetof(SwapchainCreatePrefix, min_images) == 32 &&
              offsetof(SwapchainCreatePrefix, image_extent) == 44 &&
              offsetof(SwapchainCreatePrefix, present_mode) == 88);
struct AcquireInfoPrefix {
    uint32_t type;
    const void* next;
    uint64_t swapchain;
};
static_assert(offsetof(AcquireInfoPrefix, swapchain) == 16);
struct PresentInfo {
    uint32_t type;
    const void* next;
    uint32_t wait_count;
    const uint64_t* waits;
    uint32_t count;
    const uint64_t* swaps;
    const uint32_t* indices;
    int* results;
};
struct Capabilities2 {
    uint32_t type;
    void* next;
    stain::SurfaceCapabilities caps;
};
static_assert(sizeof(InstanceInfo) == 64 && sizeof(Extension) == 260 &&
              sizeof(AndroidSurface) == 32 && sizeof(PresentInfo) == 64 && sizeof(Capabilities2) == 72);
using Proc = void (*)();
extern "C" {
int vkEnumerateInstanceExtensionProperties(const char*, uint32_t*, Extension*);
int vkCreateInstance(const InstanceInfo*, const VkAllocationCallbacks*, VkInstance*);
void vkGetPhysicalDeviceFeatures(VkPhysicalDevice, DeviceFeatures*);
int vkCreateDevice(VkPhysicalDevice, const void*, const VkAllocationCallbacks*, void**);
Proc vkGetInstanceProcAddr(VkInstance, const char*);
Proc vkGetDeviceProcAddr(void*, const char*);
int vkAcquireNextImageKHR(void*, uint64_t, uint64_t, uint64_t, uint64_t, uint32_t*);
int vkAcquireNextImage2KHR(void*, const void*, uint32_t*);
int vkQueueSubmit(void*, uint32_t, const void*, uint64_t);
[[gnu::weak]] int vkQueueSubmit2(void*, uint32_t, const void*, uint64_t);
// VkFence is a 64-bit handle and VkBool32 is a 32-bit unsigned value.
int vkWaitForFences(void*, uint32_t, const uint64_t*, uint32_t, uint64_t);
int vkQueueWaitIdle(void*);
int vkDeviceWaitIdle(void*);
[[gnu::weak]] int vkWaitSemaphores(void*, const void*, uint64_t);
int vkCreateGraphicsPipelines(void*, uint64_t, uint32_t, const void*, const VkAllocationCallbacks*, uint64_t*);
int vkQueuePresentKHR(void*, const void*);
int vkCreateSwapchainKHR(void*, const void*, const VkAllocationCallbacks*, uint64_t*);
int vkGetPhysicalDeviceSurfaceCapabilitiesKHR(VkPhysicalDevice, VkSurfaceKHR, stain::SurfaceCapabilities*);
int vkGetPhysicalDeviceSurfaceCapabilities2KHR(VkPhysicalDevice, const void*, Capabilities2*);
}

enum class Visibility : uint8_t { Visible, Minimized, Hidden };
enum class ResizeHint : uint8_t { Idle, Pending, Sent };

// Publish resize hints together with the chain and the deferred image notices.
// Never hold this lock across a driver call, event callback or frame sampling.
std::mutex measured_chain;

// Home often presents just once a second between interactions. Read the
// frame counter sparsely while rendering. Once quiet, recheck on every
// wake so the first new frame restores the active deadline immediately.
struct MenuIdle {
    Uint64 check_at{}, frames{};

    void reset() { check_at = 0; }
    bool quiet(Uint64 now) {
        if (now < check_at) return false;
        const auto current = stain_frames();
        if (check_at && current && current == frames) return true;
        frames = current;
        check_at = now + 200'000'000;
        return false;
    }
};

struct Display {
    SDL_Window* window = nullptr;
    bool ready = false;
    bool focused = false;
    bool lost_focus = false;
    std::optional<SDL_KeyboardID> fullscreen_key, fullscreen_enter;
    std::optional<bool> fullscreen_request;
    Uint64 fullscreen_deadline = 0;
    Visibility visibility = Visibility::Visible;
    bool mouse_inside = false;
    bool cursor_hidden = false;
    stain::Viewport viewport;
    std::atomic<int> render_percent{100};
    stain::Extent logical{};
    StainWindowSize input{0, 0, 1.f, 1.f};
    // The render thread must not observe half of a resize.
    std::atomic<stain::Extent> pixels{};
    std::atomic<stain::Extent> output{};
    uint64_t swapchain{};
    std::atomic<bool> acquire_notified{}, acquire_pending{};
    std::atomic<ResizeHint> resize_hint{ResizeHint::Idle};
    std::vector<uint32_t> pending_images;
    stain::Extent swap_pixels{}, retry_pixels{}, retry_origin{};
    std::atomic<float> refresh_rate{};
    stain::framerate::Background background;
    std::atomic<Uint64> zoom_until{};
    std::atomic<unsigned> zoom_attempt{};
    stain::framerate::ZoomSchedule zoom;
    std::atomic<int> format{1}; // WINDOW_FORMAT_RGBA_8888
    const char* wsi = nullptr;
    const char* create_wsi = nullptr;
    EGLenum platform{};
    stain::EglWindow egl_window;
    void* connection = nullptr;
    int connection_fd = -1;
    int posted = -1;
    uintptr_t drawable{};

    // The SDL pump writes these while the renderer reads the window.
    alignas(stain::display_cache_alignment) Uint64 tick_start = 0;
    Uint64 next_size_check = 0, resume_by = 0;
    MenuIdle menu;
    stain::framerate::GameCadence cadence;
    bool waiting = false;
    pollfd sources[3]{};
} screen;
void (*on_event)(const SDL_Event&);

// Borrow only the socket number. SDL retains all protocol and queue ownership.
int display_fd() {
    if (!screen.connection) return -1;
    const bool wayland = screen.platform == EGL_PLATFORM_WAYLAND_KHR;
    void* lib = dlopen(wayland ? "libwayland-client.so.0" : "libX11.so.6", RTLD_LAZY | RTLD_NOLOAD);
    if (!lib) return -1;
    auto get_fd = reinterpret_cast<int (*)(void*)>(
        dlsym(lib, wayland ? "wl_display_get_fd" : "XConnectionNumber"));
    int fd = get_fd ? get_fd(screen.connection) : -1;
    dlclose(lib);
    return fd;
}

bool posted_event(void*, SDL_Event*) {
    if (!SDL_IsMainThread()) eventfd_write(screen.posted, 1);
    return true;
}

bool hyprland_session() {
    const char* current = SDL_getenv("XDG_CURRENT_DESKTOP");
    if (!current || !*current) return SDL_getenv("HYPRLAND_INSTANCE_SIGNATURE") != nullptr;
    constexpr std::string_view hyprland = "Hyprland";
    std::string_view desktops(current);
    while (!desktops.empty()) {
        auto name = desktops.substr(0, desktops.find(':'));
        if (name.size() == hyprland.size() && !SDL_strncasecmp(name.data(), hyprland.data(), name.size())) return true;
        if (name.size() == desktops.size()) break;
        desktops.remove_prefix(name.size() + 1);
    }
    return false;
}

// The input adapter controls relative mouse capture. Here we only manage
// cursor visibility, restoring the cursor if this window hid it.
void update_cursor() {
    // A pointer-only Wayland seat never grants keyboard focus. Require
    // actual pointer focus on our window before hiding its system cursor.
    const bool pointer_only = screen.platform == EGL_PLATFORM_WAYLAND_KHR &&
                              !SDL_HasKeyboard() && SDL_GetMouseFocus() == screen.window;
    bool hide = screen.ready && screen.visibility == Visibility::Visible &&
                screen.mouse_inside && (screen.focused || pointer_only);
    if (hide && !screen.cursor_hidden && SDL_CursorVisible()) {
        screen.cursor_hidden = SDL_HideCursor();
    } else if (!hide && screen.cursor_hidden && SDL_ShowCursor()) {
        screen.cursor_hidden = false;
    }
}

void update_background() {
    screen.background.set(screen.ready && (screen.lost_focus || screen.visibility != Visibility::Visible));
}

void cursor_event(Uint32 type) {
    const bool was_visible = screen.visibility == Visibility::Visible;
    const bool was_focused = screen.focused;
    switch (type) {
        case SDL_EVENT_WINDOW_FOCUS_GAINED:
            // A queued gain can outlive an unmap. Recheck SDL on restore.
            if (!was_visible) return;
            screen.focused = true;
            break;
        case SDL_EVENT_WINDOW_FOCUS_LOST: screen.focused = false; break;
        case SDL_EVENT_WINDOW_MOUSE_ENTER: screen.mouse_inside = true; break;
        case SDL_EVENT_WINDOW_MOUSE_LEAVE: screen.mouse_inside = false; break;
        case SDL_EVENT_KEYBOARD_ADDED:
        case SDL_EVENT_KEYBOARD_REMOVED:
            break; // Re-evaluate whether this is a pointer-only seat.
        case SDL_EVENT_WINDOW_HIDDEN:
        case SDL_EVENT_WINDOW_MINIMIZED:
            if (screen.visibility != Visibility::Hidden)
                screen.visibility = type == SDL_EVENT_WINDOW_HIDDEN ? Visibility::Hidden : Visibility::Minimized;
            if (screen.focused) screen.lost_focus = true;
            screen.focused = screen.mouse_inside = false;
            break;
        case SDL_EVENT_WINDOW_MAXIMIZED:
        case SDL_EVENT_WINDOW_RESTORED:
            // Like the activity, wait for SHOWN after an unmap. A hidden
            // window can change size and focus before it becomes visible.
            if (screen.visibility == Visibility::Hidden) return;
            [[fallthrough]];
        case SDL_EVENT_WINDOW_SHOWN:
            screen.visibility = Visibility::Visible;
            screen.focused = SDL_GetKeyboardFocus() == screen.window;
            screen.mouse_inside = SDL_GetMouseFocus() == screen.window;
            break;
        default: return;
    }
    if (!screen.focused) screen.zoom_until = 0;
    // A newly mapped Wayland window may not have keyboard focus yet.
    // Require a loss or an unmap before limiting the renderer.
    if (screen.focused) screen.lost_focus = false;
    else if (type == SDL_EVENT_WINDOW_FOCUS_LOST) screen.lost_focus = true;
    update_background();
    // Early wakes normally poll without running the activity. Use one
    // short tick on return so a key following the gain can join this batch
    // before we check the camera and service guest messages.
    if (screen.waiting && screen.ready && !screen.resume_by && screen.visibility == Visibility::Visible &&
        (!was_visible || (!was_focused && screen.focused)))
        screen.resume_by = SDL_GetTicksNS() + 125'000;
    update_cursor();
}

// The SDL thread is the only writer. An odd revision marks a batch of
// display changes in progress, so the meter never needs to wait for SDL.
std::atomic<unsigned> revision{};
void begin_change() {
    if (!(revision.load() & 1)) ++revision;
}
void publish_change() {
    if (revision.load() & 1) ++revision;
}

void update_refresh_rate() {
    auto display = SDL_GetDisplayForWindow(screen.window);
    auto mode = display ? SDL_GetCurrentDisplayMode(display) : nullptr;
    const float hz = mode && std::isfinite(mode->refresh_rate) && mode->refresh_rate > 0
                     ? mode->refresh_rate : 0;
    if (hz != screen.refresh_rate.load()) {
        begin_change();
        screen.refresh_rate = hz;
    }
}

// Configure events can arrive in batches, and a monitor change may update
// pixel density without changing the logical window size. Read SDL's final
// drawable size instead of replaying potentially stale event dimensions.
// The initial call (no window ID) creates the drawable without sending events.
bool sync_pixels(SDL_WindowID id) {
    screen.next_size_check = SDL_GetTicks() + 100;
    int x, y, w, h;
    if (!SDL_GetWindowSize(screen.window, &x, &y) || x <= 0 || y <= 0 ||
        !SDL_GetWindowSizeInPixels(screen.window, &w, &h) || w <= 0 || h <= 0) return false;
    stain::Extent logical{uint32_t(x), uint32_t(y)};
    stain::Extent output{uint32_t(w), uint32_t(h)};
    if (logical == screen.logical && output == screen.output.load()) return true;
    profile::Scope resize(profile::Stage::DisplayResize);
    // A fixed base survives window and monitor changes. Use SDL coordinates
    // for the pointer ratios even when the two aspect ratios differ.
    const auto base = screen.viewport.base(output);
    auto layout = stain_surface_layout(x, y, base.width, base.height, screen.viewport.percent);
    if (layout.width <= 0 || layout.height <= 0) return false;
    if (!id && !screen.viewport.create(layout.width, layout.height)) {
        layout = stain_surface_layout(x, y, w, h, 100);
        if (layout.width <= 0 || layout.height <= 0) return false;
    }
    // Publish only the effective percentage after EGL fallback is settled.
    if (!id) {
        auto m = stain_surface_metrics(layout.width, layout.height, screen.viewport.percent);
        if (!m.dp_per_pixel) return false;
        screen.input.dp_per_pixel = m.dp_per_pixel;
        screen.render_percent = screen.viewport.percent;
    }
    // Rounded targets can stay unchanged after a one-unit resize. Pointer
    // ratios still need updating before any events reach the activity.
    const bool logical_change = logical != screen.logical;
    if (id && logical_change && screen.viewport.destination())
        screen.viewport.pending.resized(SDL_GetTicks());
    screen.logical = logical;
    if (screen.output.load() != output) {
        begin_change();
        screen.output = output;
    }
    screen.input = {layout.width, layout.height, layout.scale_x, layout.scale_y,
                    screen.input.dp_per_pixel};
    stain::Extent pixels{uint32_t(layout.width), uint32_t(layout.height)};
    auto previous = screen.pixels.load();
    if (pixels == previous) {
        // Recheck a captured pointer after a logical shrink at a fixed
        // render extent. Other clients already have the right dimensions.
        if (!logical_change || !SDL_GetWindowRelativeMouseMode(screen.window)) return true;
    } else {
        if (id) screen.viewport.resize(layout.width, layout.height);
        // Several resizes can precede the next present. Remember the active
        // chain's original extent only if it matched a render target.
        std::lock_guard lock(measured_chain);
        auto active = screen.swap_pixels;
        if (active == previous) screen.retry_origin = previous;
        else if (active != screen.retry_origin) screen.retry_origin = {};
        screen.retry_pixels = previous;
        // A tiled window can return to the same floating size while retaining
        // its original swapchain. Each actual transition needs a fresh hint.
        screen.resize_hint = active == pixels ? ResizeHint::Idle : ResizeHint::Pending;
        screen.acquire_notified = false;
        screen.pixels = pixels;
    }
    if (id && on_event) {
        SDL_Event resized{};
        resized.type = SDL_EVENT_WINDOW_PIXEL_SIZE_CHANGED;
        resized.window.timestamp = SDL_GetTicksNS();
        resized.window.windowID = id;
        resized.window.data1 = layout.width;
        resized.window.data2 = layout.height;
        on_event(resized);
    }
    return true;
}

// The activity owns the only window, which outlives guest references.
void retain_window(void*) {}
void* from_surface(void*, void* surface) {
    return surface && screen.window ? &screen : nullptr;
}
int width(void* w) { return w == &screen ? int(screen.pixels.load().width) : -EINVAL; }
int height(void* w) { return w == &screen ? int(screen.pixels.load().height) : -EINVAL; }
int format(void* w) { return w == &screen ? screen.format.load() : -EINVAL; }
int geometry(void* w, int x, int y, int fmt) {
    if (w != &screen || x < 0 || y < 0 || (!x != !y)) return -EINVAL;
    auto size = screen.pixels.load();
    if (x && (x != int(size.width) || y != int(size.height))) return -ENOTSUP;
    screen.format = fmt ? fmt : 1;
    return 0;
}

constexpr auto android_wsi = "VK_KHR_android_surface";
int extensions(const char* layer, uint32_t* count, Extension* items) {
    int status = vkEnumerateInstanceExtensionProperties(layer, count, items);
    if (status >= 0 && !layer && items && screen.wsi) {
        for (uint32_t i = 0; i < *count; ++i) {
            if (!std::strcmp(items[i].name, screen.wsi))
                items[i] = {"VK_KHR_android_surface", 6};
        }
    }
    return status;
}

int create_instance(const InstanceInfo* requested, const VkAllocationCallbacks* alloc,
                    VkInstance* instance) {
    InstanceInfo info = *requested;
    std::vector<const char*> names(info.extension_count);
    for (uint32_t i = 0; i < info.extension_count; ++i) {
        auto name = info.extensions[i];
        if (!std::strcmp(name, android_wsi)) {
            if (!screen.wsi) return -7; // VK_ERROR_EXTENSION_NOT_PRESENT
            name = screen.wsi;
        }
        names[i] = name;
    }
    info.extensions = names.data();
    return vkCreateInstance(&info, alloc, instance);
}

int create_device(VkPhysicalDevice gpu, const void* info, const VkAllocationCallbacks* alloc, void** device) {
    int result = vkCreateDevice(gpu, info, alloc, device);
    if (result == 0) {
        // Query the adapter the client actually selected on multi-GPU hosts.
        DeviceFeatures features{};
        vkGetPhysicalDeviceFeatures(gpu, &features);
        stain_assets_set_etc1_fallback(!features.etc2 && features.bc);
    }
    return result;
}

int create_surface(VkInstance instance, const AndroidSurface* info,
                   const VkAllocationCallbacks* alloc, VkSurfaceKHR* out) {
    if (!info || info->window != &screen || !screen.window || !screen.wsi)
        return -1000000000; // VK_ERROR_SURFACE_LOST_KHR
    if (!SDL_Vulkan_CreateSurface(screen.window, instance, alloc, out)) {
        std::fprintf(stderr, "Stain: Vulkan surface: %s\n", SDL_GetError());
        return -3; // VK_ERROR_INITIALIZATION_FAILED
    }
    return 0;
}

int capabilities(VkPhysicalDevice device, VkSurfaceKHR surface, stain::SurfaceCapabilities* caps) {
    int result = vkGetPhysicalDeviceSurfaceCapabilitiesKHR(device, surface, caps);
    if (result == 0) stain::resolve_extent(*caps, screen.pixels.load());
    return result;
}

int capabilities2(VkPhysicalDevice device, const void* info, Capabilities2* caps) {
    int result = vkGetPhysicalDeviceSurfaceCapabilities2KHR(device, info, caps);
    if (result == 0) stain::resolve_extent(caps->caps, screen.pixels.load());
    return result;
}

// Time only the host call, including any driver waits. This is wall time on
// the calling thread, not a GPU timestamp or a measurement of scanout.
template<profile::Stage stage, class Call, class... Args>
auto driver_call(Call call, Args... args) {
    profile::Scope scope(stage);
    return call(args...);
}

int create_swapchain(void* device, const void* info, const VkAllocationCallbacks* alloc, uint64_t* out) {
    int result = driver_call<profile::Stage::SwapchainCreate>(vkCreateSwapchainKHR, device, info, alloc, out);
    if (result == 0) {
        auto bytes = static_cast<const std::byte*>(info);
        if (profile::enabled()) {
            profile::SwapchainRequest request;
            std::memcpy(&request.min_images, bytes + offsetof(SwapchainCreatePrefix, min_images),
                        sizeof request.min_images);
            std::memcpy(&request.present_mode, bytes + offsetof(SwapchainCreatePrefix, present_mode),
                        sizeof request.present_mode);
            profile::set_swapchain(request);
            profile::gpu_start();
        }
        // The render thread may have built this request before a configure.
        // Only the image extent in the successful request describes its buffers.
        stain::Extent requested;
        std::memcpy(&requested, bytes + offsetof(SwapchainCreatePrefix, image_extent), sizeof requested);
        std::lock_guard lock(measured_chain);
        auto replaced = screen.swap_pixels;
        screen.swap_pixels = requested;
        screen.swapchain = *out;
        screen.pending_images.clear();
        screen.acquire_pending = false;
        // A driver can report SUBOPTIMAL on every acquire or present.
        // Never re-arm a consumed resize just because the client chose a
        // different fallback extent. A new target re-arms it in sync_pixels.
        if (replaced != requested && screen.resize_hint != ResizeHint::Sent)
            screen.acquire_notified = false;
        // A replacement queued before the resize may arrive after its hint.
        // Share one retry between the last target and the original extent.
        // An unrelated replacement also consumes the retry.
        if (screen.resize_hint == ResizeHint::Sent) {
            bool retry = screen.retry_pixels.width &&
                         (requested == screen.retry_pixels || requested == screen.retry_origin);
            screen.retry_pixels = screen.retry_origin = {};
            if (!retry) return result;
        } else if (replaced != requested) screen.retry_origin = {};
        auto pixels = screen.pixels.load();
        screen.resize_hint = pixels.width && pixels != requested
                           ? ResizeHint::Pending : ResizeHint::Idle;
    }
    return result;
}

constexpr int suboptimal = 1000001003; // VK_SUBOPTIMAL_KHR

// SUBOPTIMAL still hands the caller an image and signals its sync objects.
// The Android client can abandon that image if asked to rebuild here. Defer
// the hint until the driver has consumed this exact image and its waits.
void remember_image(uint64_t chain, uint32_t image, bool degraded) {
    std::lock_guard lock(measured_chain);
    if (!chain || chain != screen.swapchain || screen.acquire_notified) return;
    auto& pending = screen.pending_images;
    auto it = std::find(pending.begin(), pending.end(), image);
    if (degraded) {
        if (it == pending.end()) pending.push_back(image);
    } else if (it != pending.end()) {
        // A previously released image can be reacquired without a present.
        pending.erase(it);
    }
    screen.acquire_pending = !pending.empty();
}

// Claim the notice before entering WSI. A different thread can reacquire the
// same image while the present is returning. Do not hold a lock in the driver.
[[gnu::cold]] uint32_t take_notice(const PresentInfo* p) {
    if (!p || !p->swaps || !p->indices) return UINT32_MAX;
    std::lock_guard lock(measured_chain);
    auto& pending = screen.pending_images;
    for (uint32_t i = 0; i < p->count; ++i) {
        if (p->swaps[i] != screen.swapchain) continue;
        auto it = std::find(pending.begin(), pending.end(), p->indices[i]);
        if (it == pending.end()) continue;
        pending.erase(it);
        screen.acquire_pending = !pending.empty();
        return i;
    }
    return UINT32_MAX;
}

// Under measured_chain, a single rebuild request covers all degraded images
// already acquired from the active chain.
void mark_acquire_notified() {
    screen.acquire_notified = true;
    screen.pending_images.clear();
    screen.acquire_pending = false;
}

[[gnu::cold]] int finish_notice(const PresentInfo& p, uint32_t i, int result) {
    if (result == -1 || result == -2) {
        // Out-of-memory leaves the image and synchronization untouched.
        remember_image(p.swaps[i], p.indices[i], true);
        return result;
    }
    if ((result && result != suboptimal) ||
        (p.results && p.results[i] && p.results[i] != suboptimal)) return result;
    std::lock_guard lock(measured_chain);
    if (p.swaps[i] != screen.swapchain) return result;
    if (screen.acquire_notified) {
        // Suppress a repeated successful presentation advisory only when
        // it unambiguously belongs to our one active chain.
        if (result == suboptimal && p.count == 1) {
            if (p.results) p.results[i] = 0;
            return 0;
        }
        return result;
    }
    mark_acquire_notified();
    if (p.results) p.results[i] = suboptimal;
    return suboptimal;
}

[[gnu::noinline]] void measure_present(const PresentInfo* p) {
    auto version = revision.load();
    stain::Extent size{};
    if (p && p->count == 1 && p->swaps &&
        (!p->results || !*p->results || *p->results == suboptimal)) {
        std::lock_guard guard(measured_chain);
        if (*p->swaps && *p->swaps == screen.swapchain)
            size = screen.swap_pixels;
    }
    stain_meter_present(version, size.width, size.height, StainPresenter::Vulkan);
}

// Pace real, successful window presents only. The driver, viewport lock
// and frame meter are finished before any sleep. Leave slower frames alone.
[[gnu::noinline]] void pace_zoom(Uint64 until) {
    auto now = SDL_GetTicksNS();
    const auto game = stain::join::state.load(std::memory_order_relaxed);
    if (now >= until || game.phase != StainFrameState::Phase::Game || game.attempt != screen.zoom_attempt) {
        screen.zoom_until.compare_exchange_strong(until, 0);
        return;
    }
    screen.zoom.pace(until, now, [](Uint64 wait) {
        SDL_DelayNS(wait);
        return SDL_GetTicksNS();
    });
}

int present(void* queue, const void* info) {
    auto p = static_cast<const PresentInfo*>(info);
    auto notice = screen.acquire_pending ? take_notice(p) : UINT32_MAX;
    int result = screen.viewport.pending.present([&] {
        return driver_call<profile::Stage::Present>(vkQueuePresentKHR, queue, info);
    });
    // Share one notice between acquire and present. A batch may describe
    // another swapchain, so never coalesce its aggregate driver result.
    if (result == suboptimal && p && p->count == 1 && p->swaps && *p->swaps)
        notice = 0;
    if (notice != UINT32_MAX) result = finish_notice(*p, notice, result);
    if (result != 0 && result != suboptimal) return result;
    if (stain_meter_present) measure_present(p);
    else stain_present();
    if (auto until = screen.zoom_until.load(std::memory_order_acquire)) pace_zoom(until);
    screen.background.presented();
    // Wayland permits a successful present of the previous-size buffer.
    // Notify the client once, after the driver consumed the image and waits.
    if (screen.resize_hint == ResizeHint::Pending && p && p->swaps) {
        std::lock_guard lock(measured_chain);
        if (screen.resize_hint != ResizeHint::Pending) return result;
        auto active = screen.swapchain;
        for (uint32_t i = 0; i < p->count; ++i) {
            if (!active || active != p->swaps[i]) continue;
            if (p->results && p->results[i] && p->results[i] != suboptimal) continue;
            screen.resize_hint = ResizeHint::Sent;
            // This also covers driver advisories arriving after the hint.
            mark_acquire_notified();
            if (p->results && !p->results[i]) p->results[i] = suboptimal;
            return suboptimal;
        }
    }
    return result;
}

int acquired(int result, uint64_t chain, const uint32_t* index) {
    if (!index || !chain) return result;
    if (result == suboptimal) {
        if (!screen.acquire_notified) remember_image(chain, *index, true);
        return 0;
    }
    if (!result && screen.acquire_pending) remember_image(chain, *index, false);
    return result;
}

int acquire_image(void* device, uint64_t chain, uint64_t timeout, uint64_t semaphore,
                  uint64_t fence, uint32_t* index) {
    int result = driver_call<profile::Stage::AcquireImage>(vkAcquireNextImageKHR, device, chain,
                                                          timeout, semaphore, fence, index);
    return acquired(result, chain, index);
}

int acquire_image2(void* device, const void* info, uint32_t* index) {
    int result = driver_call<profile::Stage::AcquireImage>(vkAcquireNextImage2KHR, device, info, index);
    if (!info || (result != 0 && result != suboptimal)) return result;
    uint64_t chain;
    auto bytes = static_cast<const std::byte*>(info);
    std::memcpy(&chain, bytes + offsetof(AcquireInfoPrefix, swapchain), sizeof chain);
    return acquired(result, chain, index);
}

template<auto submit>
int queue_submit(void* queue, uint32_t count, const void* info, uint64_t fence) {
    profile::Scope scope(profile::Stage::Submit);
    return submit(queue, count, info, fence);
}

int wait_for_fences(void* device, uint32_t count, const uint64_t* fences, uint32_t all, uint64_t timeout) {
    // A zero timeout only polls. Keep those calls out of the wait totals.
    if (!timeout) return vkWaitForFences(device, count, fences, all, timeout);
    return driver_call<profile::Stage::FenceWait>(vkWaitForFences, device, count, fences, all, timeout);
}

int queue_idle(void* queue) {
    return driver_call<profile::Stage::QueueIdle>(vkQueueWaitIdle, queue);
}

int device_idle(void* device) {
    return driver_call<profile::Stage::DeviceIdle>(vkDeviceWaitIdle, device);
}

int wait_semaphores(void* device, const void* info, uint64_t timeout) {
    if (!timeout) return vkWaitSemaphores(device, info, timeout);
    return driver_call<profile::Stage::SemaphoreWait>(vkWaitSemaphores, device, info, timeout);
}

int graphics_pipelines(void* device, uint64_t cache, uint32_t count, const void* infos,
                       const VkAllocationCallbacks* alloc, uint64_t* pipelines) {
    return driver_call<profile::Stage::GraphicsPipelines>(
        vkCreateGraphicsPipelines, device, cache, count, infos, alloc, pipelines);
}

Proc instance_proc(VkInstance, const char*);
Proc device_proc(void*, const char*);

#define SYMBOL(api, fn) if (name == #api) return reinterpret_cast<Proc>(&fn)
Proc device_bridge(std::string_view name) {
    SYMBOL(vkCreateSwapchainKHR, create_swapchain);
    SYMBOL(vkQueuePresentKHR, present);
    SYMBOL(vkAcquireNextImageKHR, acquire_image);
    SYMBOL(vkAcquireNextImage2KHR, acquire_image2);
    // Resolve submissions and waits to the driver's own functions on ordinary launches.
    if (profile::enabled()) {
        SYMBOL(vkWaitForFences, wait_for_fences);
        SYMBOL(vkQueueWaitIdle, queue_idle);
        SYMBOL(vkDeviceWaitIdle, device_idle);
        SYMBOL(vkCreateGraphicsPipelines, graphics_pipelines);
        // Only intercept the core entry point when the loader exports it.
        // Extension spellings keep their native dispatch and availability.
        if (vkWaitSemaphores) SYMBOL(vkWaitSemaphores, wait_semaphores);
        SYMBOL(vkQueueSubmit, queue_submit<vkQueueSubmit>);
        if (vkQueueSubmit2) SYMBOL(vkQueueSubmit2, queue_submit<vkQueueSubmit2>);
    }
    return nullptr;
}

Proc vulkan(std::string_view name) {
    SYMBOL(vkEnumerateInstanceExtensionProperties, extensions);
    SYMBOL(vkCreateInstance, create_instance);
    SYMBOL(vkCreateDevice, create_device);
    SYMBOL(vkCreateAndroidSurfaceKHR, create_surface);
    SYMBOL(vkGetPhysicalDeviceSurfaceCapabilitiesKHR, capabilities);
    SYMBOL(vkGetPhysicalDeviceSurfaceCapabilities2KHR, capabilities2);
    SYMBOL(vkGetInstanceProcAddr, instance_proc);
    SYMBOL(vkGetDeviceProcAddr, device_proc);
    return device_bridge(name);
}

Proc instance_proc(VkInstance instance, const char* symbol) {
    if (!std::strcmp(symbol, "vkCreateAndroidSurfaceKHR")) {
        if (!instance || !screen.create_wsi || !vkGetInstanceProcAddr(instance, screen.create_wsi))
            return nullptr;
        return vulkan(symbol);
    }
    auto native = vkGetInstanceProcAddr(instance, symbol);
    if (native) {
        if (auto bridge = vulkan(symbol)) return bridge;
    }
    return native;
}

Proc device_proc(void* device, const char* symbol) {
    auto native = vkGetDeviceProcAddr(device, symbol);
    if (native) {
        if (auto bridge = device_bridge(symbol)) return bridge;
    }
    return native;
}

EGLDisplay get_display(void*) {
    if (!screen.connection) return EGL_NO_DISPLAY;
    return eglGetPlatformDisplay(screen.platform, screen.connection, nullptr);
}

template<typename Attr>
EGLDisplay get_platform(EGLenum platform, void*, const Attr*) {
    return platform == EGL_PLATFORM_ANDROID_KHR ? get_display(nullptr) : EGL_NO_DISPLAY;
}

EGLSurface track_window_surface(EGLSurface surface) {
    if (surface) {
        screen.egl_window.created(surface);
        stain_assets_set_etc1_fallback(false);
        if (profile::enabled()) profile::gpu_start();
    }
    return surface;
}

EGLBoolean bind_window(EGLDisplay display, EGLSurface draw, EGLSurface read, EGLContext context) {
    auto ok = eglMakeCurrent(display, draw, read, context);
    // EGL starts with one refresh per swap. Use the current monitor at
    // first window bind only. EGL clamps the interval to its allowed minimum.
    // Rebinding a context must preserve the game's own interval changes.
    if (ok && context && screen.egl_window.first_bind(draw) &&
        stain::framerate::skip_egl_wait(stain::framerate::target(), screen.refresh_rate.load()) &&
        !eglSwapInterval(display, 0))
        (void)eglGetError();
    return ok;
}

EGLSurface create_platform_window(EGLDisplay d, EGLConfig config, void* window, const EGLAttrib* attrs) {
    if (window != &screen || !screen.drawable) return EGL_NO_SURFACE;
    // Unlike eglCreateWindowSurface, the platform API takes a pointer to the XID.
    void* native = screen.platform == EGL_PLATFORM_X11_KHR
        ? &screen.drawable : reinterpret_cast<void*>(screen.drawable);
    return track_window_surface(screen.viewport.pending.create_egl([&] {
        return eglCreatePlatformWindowSurface(d, config, native, attrs);
    }));
}

EGLSurface create_window(EGLDisplay d, EGLConfig config, void* window, const EGLint* attrs) {
    if (window != &screen || !screen.drawable) return EGL_NO_SURFACE;
    return track_window_surface(screen.viewport.pending.create_egl([&] {
        return eglCreateWindowSurface(d, config, screen.drawable, attrs);
    }));
}

EGLBoolean destroy_surface(EGLDisplay d, EGLSurface surface) {
    auto success = eglDestroySurface(d, surface);
    if (success) screen.egl_window.destroyed(surface);
    return success;
}

EGLBoolean terminate_display(EGLDisplay d) {
    // Our single EGL display can be reinitialized. Mesa may reuse an
    // implicitly destroyed window handle for an unrelated pbuffer.
    auto success = eglTerminate(d);
    if (success) screen.egl_window.clear();
    return success;
}

EGLBoolean query_surface(EGLDisplay d, EGLSurface surface, EGLint attribute, EGLint* value) {
    auto success = eglQuerySurface(d, surface, attribute, value);
    if (screen.platform != EGL_PLATFORM_WAYLAND_KHR) return success;
    return screen.egl_window.resolve(success, surface, attribute, value, screen.pixels.load());
}

[[gnu::noinline]] void measure_swap() {
    auto version = revision.load();
    int w = 0, h = 0;
    // The guest's eglQuerySurface may already return the requested size
    // before this buffer catches up. An X11 drawable is a numeric XID.
    if (screen.platform == EGL_PLATFORM_WAYLAND_KHR && screen.drawable)
        wl_egl_window_get_attached_size(reinterpret_cast<wl_egl_window*>(screen.drawable), &w, &h);
    stain_meter_present(version, w > 0 ? w : 0, h > 0 ? h : 0, StainPresenter::EGL);
}

void swapped(EGLSurface surface) {
    // An offscreen pbuffer can swap successfully without presenting a frame.
    if (!screen.egl_window.current(surface)) return;
    if (stain_meter_present) measure_swap();
    else stain_present();
    if (auto until = screen.zoom_until.load(std::memory_order_acquire)) pace_zoom(until);
    screen.background.presented();
}

EGLBoolean swap(EGLDisplay d, EGLSurface surface) {
    auto success = driver_call<profile::Stage::Present>(eglSwapBuffers, d, surface);
    if (success) swapped(surface);
    return success;
}

template<bool khr>
EGLBoolean swap_damage(EGLDisplay d, EGLSurface s, const EGLint* rects, EGLint n) {
    static auto native = reinterpret_cast<PFNEGLSWAPBUFFERSWITHDAMAGEKHRPROC>(
        eglGetProcAddress(khr ? "eglSwapBuffersWithDamageKHR" : "eglSwapBuffersWithDamageEXT"));
    if (!native) return swap(d, s);
    auto success = driver_call<profile::Stage::Present>(native, d, s, rects, n);
    if (success) swapped(s);
    return success;
}

// Only unwrapped EGL 1.0–1.5 imports may use the loader's own exports.
// Extension discovery still belongs to the driver, even for direct imports.
bool egl_core_import(std::string_view name) {
    static constexpr std::string_view core[]{
        "eglBindAPI", "eglBindTexImage", "eglChooseConfig", "eglClientWaitSync",
        "eglCopyBuffers", "eglCreateContext", "eglCreateImage", "eglCreatePbufferFromClientBuffer",
        "eglCreatePbufferSurface", "eglCreatePixmapSurface", "eglCreatePlatformPixmapSurface",
        "eglCreateSync", "eglDestroyContext", "eglDestroyImage", "eglDestroySync",
        "eglGetConfigAttrib", "eglGetConfigs", "eglGetCurrentContext", "eglGetCurrentDisplay",
        "eglGetCurrentSurface", "eglGetError", "eglGetSyncAttrib", "eglInitialize", "eglMakeCurrent",
        "eglQueryAPI", "eglQueryContext", "eglQueryString", "eglReleaseTexImage", "eglReleaseThread",
        "eglSurfaceAttrib", "eglSwapInterval", "eglWaitClient", "eglWaitGL", "eglWaitNative", "eglWaitSync",
    };
    return std::ranges::find(core, name) != std::end(core);
}

Proc egl_proc(const char* symbol);

Proc egl_lookup(const char* symbol, bool importing) {
    std::string_view name(symbol);
    SYMBOL(eglGetDisplay, get_display);
    SYMBOL(eglGetPlatformDisplay, get_platform<EGLAttrib>);
    SYMBOL(eglGetPlatformDisplayEXT, get_platform<EGLint>);
    SYMBOL(eglCreateWindowSurface, create_window);
    SYMBOL(eglCreatePlatformWindowSurface, create_platform_window);
    SYMBOL(eglCreatePlatformWindowSurfaceEXT, create_window);
    SYMBOL(eglDestroySurface, destroy_surface);
    SYMBOL(eglTerminate, terminate_display);
    SYMBOL(eglQuerySurface, query_surface);
    if (stain::framerate::target()) {
        SYMBOL(eglMakeCurrent, bind_window);
    }
    SYMBOL(eglGetProcAddress, egl_proc);
    SYMBOL(eglSwapBuffers, swap);
    // Calling GLVND's eglGetProcAddress here would load EGL vendors even
    // when a Vulkan client only links EGL and never calls it.
    if (importing && egl_core_import(name)) {
        static void* lib = dlopen("libEGL.so.1", RTLD_NOW | RTLD_LOCAL);
        if (lib) {
            if (auto addr = dlsym(lib, symbol)) return reinterpret_cast<Proc>(addr);
        }
    }
    auto native = eglGetProcAddress(symbol);
    if (native) {
        SYMBOL(eglSwapBuffersWithDamageKHR, swap_damage<true>);
        SYMBOL(eglSwapBuffersWithDamageEXT, swap_damage<false>);
    }
    return native;
}

Proc egl_proc(const char* symbol) {
    return egl_lookup(symbol, false);
}

Proc android(std::string_view name) {
    SYMBOL(ANativeWindow_fromSurface, from_surface);
    SYMBOL(ANativeWindow_acquire, retain_window);
    SYMBOL(ANativeWindow_release, retain_window);
    SYMBOL(ANativeWindow_getWidth, width);
    SYMBOL(ANativeWindow_getHeight, height);
    SYMBOL(ANativeWindow_getFormat, format);
    SYMBOL(ANativeWindow_setBuffersGeometry, geometry);
    return nullptr;
}
#undef SYMBOL
} // namespace

void* stain_graphics(const char* symbol) {
    if (!symbol) return nullptr;
    std::string_view name(symbol);
    if (name.starts_with("ANativeWindow_")) return reinterpret_cast<void*>(android(name));
    if (name.starts_with("vk")) {
        if (auto bridge = vulkan(name)) return reinterpret_cast<void*>(bridge);
        static void* lib = dlopen("libvulkan.so.1", RTLD_NOW | RTLD_LOCAL);
        return lib ? dlsym(lib, symbol) : nullptr;
    }
    if (name.starts_with("egl")) return reinterpret_cast<void*>(egl_lookup(symbol, true));
    // GLVND may produce callable stubs for arbitrary gl-prefixed names
    // (even libc's glob). Only expose actual exports as loader symbols.
    if (name.starts_with("gl") && name.size() > 2 && name[2] >= 'A' && name[2] <= 'Z') {
        static void* lib = dlopen("libGLESv2.so.2", RTLD_NOW | RTLD_LOCAL);
        return lib ? dlsym(lib, symbol) : nullptr;
    }
    return nullptr;
}

void* stain_display(int* width, int* height) {
    if (!screen.window) {
        const char* id = std::getenv("FLATPAK_ID");
        SDL_SetAppMetadata("Stain", nullptr, id && *id ? id : "stain");
        const char* requested = SDL_getenv("STAIN_RESOLUTION");
        const std::string_view resolution = requested ? requested : "";
        const auto fixed = stain::fixed_resolution(resolution);
#if defined(__aarch64__)
        // Stretch sets its own buffer size. Keep the SDL window at logical
        // density if the viewport or EGL wrapper is unavailable.
        const bool logical = resolution != "native";
#else
        const bool logical = resolution == "logical";
#endif
        // A legacy Wayland override can force 1:1 physical pixels even for a
        // low-density window. Respect desktop scaling for logical windows.
        if (logical)
            SDL_SetHintWithPriority(SDL_HINT_VIDEO_WAYLAND_SCALE_TO_DISPLAY, "0", SDL_HINT_OVERRIDE);
        // SDL's libdecor path restores a cached size on the first floating
        // configure. Hyprland can send the final workspace size in that event.
        if (hyprland_session() && !SDL_GetHintBoolean(SDL_HINT_VIDEO_WAYLAND_PREFER_LIBDECOR, false))
            SDL_SetHintWithPriority(SDL_HINT_VIDEO_WAYLAND_ALLOW_LIBDECOR, "0", SDL_HINT_DEFAULT);
        if (!SDL_InitSubSystem(SDL_INIT_VIDEO)) {
            std::fprintf(stderr, "Stain: SDL video: %s\n", SDL_GetError());
            return nullptr;
        }
        auto props = SDL_CreateProperties();
        SDL_SetStringProperty(props, SDL_PROP_WINDOW_CREATE_TITLE_STRING, "Stain");
        SDL_SetNumberProperty(props, SDL_PROP_WINDOW_CREATE_WIDTH_NUMBER, width && *width > 0 ? *width : 1280);
        SDL_SetNumberProperty(props, SDL_PROP_WINDOW_CREATE_HEIGHT_NUMBER, height && *height > 0 ? *height : 720);
        SDL_SetBooleanProperty(props, SDL_PROP_WINDOW_CREATE_RESIZABLE_BOOLEAN, true);
        SDL_SetBooleanProperty(props, SDL_PROP_WINDOW_CREATE_HIGH_PIXEL_DENSITY_BOOLEAN, !logical);
        SDL_SetBooleanProperty(props, SDL_PROP_WINDOW_CREATE_WAYLAND_CREATE_EGL_WINDOW_BOOLEAN, true);
        SDL_SetBooleanProperty(props, SDL_PROP_WINDOW_CREATE_VULKAN_BOOLEAN, true);
        screen.window = SDL_CreateWindowWithProperties(props);
        if (!screen.window) {
            SDL_SetBooleanProperty(props, SDL_PROP_WINDOW_CREATE_VULKAN_BOOLEAN, false);
            screen.window = SDL_CreateWindowWithProperties(props);
        }
        SDL_DestroyProperties(props);
        if (!screen.window) {
            std::fprintf(stderr, "Stain: SDL window: %s\n", SDL_GetError());
            SDL_QuitSubSystem(SDL_INIT_VIDEO);
            return nullptr;
        }
        auto native = SDL_GetWindowProperties(screen.window);
        screen.viewport.open(native, fixed);
        if (!sync_pixels(0)) {
            std::fprintf(stderr, "Stain: SDL window size: %s\n", SDL_GetError());
            stain_display_close();
            return nullptr;
        }
        cursor_event(SDL_EVENT_WINDOW_SHOWN);
        update_refresh_rate();
        publish_change();
        if (SDL_GetWindowFlags(screen.window) & SDL_WINDOW_VULKAN) {
            Uint32 count;
            auto list = SDL_Vulkan_GetInstanceExtensions(&count);
            for (Uint32 i = 0; list && i < count; ++i) {
                std::string_view extension(list[i]);
                if (extension == "VK_KHR_wayland_surface") screen.create_wsi = "vkCreateWaylandSurfaceKHR";
                else if (extension == "VK_KHR_xcb_surface") screen.create_wsi = "vkCreateXcbSurfaceKHR";
                else if (extension == "VK_KHR_xlib_surface") screen.create_wsi = "vkCreateXlibSurfaceKHR";
                else continue;
                screen.wsi = list[i];
                break;
            }
        }
        if (auto wl = SDL_GetPointerProperty(native, SDL_PROP_WINDOW_WAYLAND_DISPLAY_POINTER, nullptr)) {
            screen.platform = EGL_PLATFORM_WAYLAND_KHR;
            screen.connection = wl;
            screen.drawable = screen.viewport.drawable();
        } else {
            screen.platform = EGL_PLATFORM_X11_KHR;
            screen.connection = SDL_GetPointerProperty(native, SDL_PROP_WINDOW_X11_DISPLAY_POINTER, nullptr);
            screen.drawable = SDL_GetNumberProperty(native, SDL_PROP_WINDOW_X11_WINDOW_NUMBER, 0);
        }
        if (profile::enabled())
            profile::set_display(!screen.connection ? profile::Backend::Unknown :
                                 screen.platform == EGL_PLATFORM_WAYLAND_KHR ? profile::Backend::Wayland :
                                 profile::Backend::X11);
        screen.connection_fd = display_fd();
        screen.posted = eventfd(0, EFD_NONBLOCK | EFD_CLOEXEC);
        if (screen.posted >= 0) SDL_AddEventWatch(posted_event, nullptr);
    }
    stain_display_pixels(width, height);
    return &screen;
}

void stain_display_pixels(int* width, int* height) {
    auto size = screen.pixels.load();
    if (width) *width = int(size.width);
    if (height) *height = int(size.height);
}

void stain_display_output_pixels(int* width, int* height) {
    auto size = screen.output.load();
    if (width) *width = int(size.width);
    if (height) *height = int(size.height);
}

void stain_display_logical_size(int* width, int* height) {
    if (width) *width = int(screen.logical.width);
    if (height) *height = int(screen.logical.height);
}

int stain_render_percent() { return screen.render_percent.load(); }

StainWindowSize stain_window_size() { return screen.input; }

bool stain_display_focused() {
    return screen.window && SDL_GetKeyboardFocus() == screen.window;
}

std::uint64_t stain_display_tick_start() { return screen.tick_start; }

float stain_display_refresh_rate() { return screen.refresh_rate.load(); }
std::vector<float> stain_display_refresh_rates() {
    if (!screen.window) return {};
    auto display = SDL_GetDisplayForWindow(screen.window);
    if (!display) return {};
    std::vector<float> rates;
    // A compositor may expose only the desktop mode. Keep the active rate
    // even if SDL omitted it from the fullscreen list.
    if (auto hz = stain_display_refresh_rate(); hz > 0) rates.push_back(hz);
    if (auto modes = SDL_GetFullscreenDisplayModes(display, nullptr)) {
        for (auto m = modes; *m; ++m) {
            auto hz = (*m)->refresh_rate;
            if (hz <= 0 || !std::isfinite(hz)) continue;
            // Many resolutions share one rate. Retain only distinct values.
            auto pos = std::lower_bound(rates.begin(), rates.end(), hz);
            if (pos == rates.end() || *pos != hz) rates.insert(pos, hz);
        }
        SDL_free(modes);
    }
    return rates;
}

unsigned stain_display_revision() { return revision.load(); }

void stain_display_client_ready(bool ready) {
    if (!screen.window) return;
    screen.ready = ready;
    screen.cadence.reset();
    screen.menu.reset();
    if (!ready) {
        screen.zoom_until = 0;
        screen.resume_by = 0;
    }
    update_background();
    update_cursor();
}

void stain_zoom_transition() {
    const auto game = stain::join::state.load(std::memory_order_relaxed);
    if (game.phase != StainFrameState::Phase::Game) return;
    screen.zoom_attempt = game.attempt;
    screen.zoom_until = stain::framerate::zoom_deadline(stain::framerate::target(), SDL_GetTicksNS());
}

void stain_on_event(void (*handler)(const SDL_Event&)) { on_event = handler; }

bool stain_pump() {
    profile::Scope pump(profile::Stage::Pump);
    if (!screen.window) return false;
    // Include activity work in the tick budget. Early wakes share that budget.
    const bool tick = screen.ready && !screen.waiting;
    if (tick) screen.tick_start = SDL_GetTicksNS();
    // Snapshot this pump before dispatch. A drag or focus change can flush
    // mouse motion from SDL's queue. Keep all events in order and leave
    // anything posted by callbacks for the next pump.
    // SDL owns queued text until the next pump. Dispatch synchronously
    // without reentering SDL_PumpEvents, SDL_PollEvent or SDL_WaitEvent.
    SDL_PumpEvents();
    auto receive = [](SDL_Event* events, int count) {
        return SDL_PeepEvents(events, count, SDL_GETEVENT, SDL_EVENT_FIRST, SDL_EVENT_LAST);
    };
    SDL_Event local[16];
    const int count = receive(local, std::size(local));
    // Most ticks have no SDL events. Keep draining SDL every time, but
    // reuse this tick's fresh clock for the 100 ms size fallback. Early
    // wakes share an older tick_start and need their own time check.
    auto& pending = screen.viewport.pending;
    if (!count) {
        const auto now = tick && !pending.deadline ? SDL_NS_TO_MS(screen.tick_start) : SDL_GetTicks();
        if (now < screen.next_size_check && !pending.due(now)) return true;
    }
    // SDL made progress. Keep its socket eligible for the next input burst.
    if (count > 0) screen.sources[0].revents &= ~POLLIN;
    const auto main_id = SDL_GetWindowID(screen.window);
    bool checked_size = false;
    bool checked_pointer = false;
    SDL_Event release;
    bool have_release = false;
    // Route both normal and deferred key edges here, after repeat detection.
    auto shortcut = [&](const SDL_KeyboardEvent& key) {
        bool enter = key.scancode == SDL_SCANCODE_RETURN;
        if (key.windowID != main_id || (!enter && key.scancode != SDL_SCANCODE_F11)) return false;
        auto& held = enter ? screen.fullscreen_enter : screen.fullscreen_key;
        // The pressed key owns its release even if Alt was released first.
        if (held == key.which) {
            if (key.type == SDL_EVENT_KEY_UP) held.reset();
            return true;
        }
        const auto mods = key.mod & (SDL_KMOD_CTRL | SDL_KMOD_ALT | SDL_KMOD_GUI | SDL_KMOD_SHIFT | SDL_KMOD_MODE);
        if (held || key.type == SDL_EVENT_KEY_UP || key.repeat ||
            mods != (enter ? SDL_KMOD_LALT : 0)) return !enter;
        held = key.which;
        // A second request before Wayland acknowledges the first can
        // make SDL wait on the compositor. Never block or auto-retry.
        bool fullscreen = SDL_GetWindowFlags(screen.window) & SDL_WINDOW_FULLSCREEN;
        auto now = SDL_GetTicks();
        if (screen.fullscreen_request && *screen.fullscreen_request != fullscreen &&
            now < screen.fullscreen_deadline) return true;
        screen.fullscreen_request.reset();
        if (SDL_SetWindowFullscreen(screen.window, !fullscreen)) {
            screen.fullscreen_request = !fullscreen;
            screen.fullscreen_deadline = now + 2000;
            checked_size = sync_pixels(main_id);
        } else
            std::fprintf(stderr, "Stain: SDL fullscreen: %s\n", SDL_GetError());
        return true;
    };
    auto deliver = [&](const SDL_Event& event) {
        if ((event.type == SDL_EVENT_KEY_DOWN || event.type == SDL_EVENT_KEY_UP) &&
            shortcut(event.key)) return;
        if ((event.type == SDL_EVENT_WINDOW_ENTER_FULLSCREEN && screen.fullscreen_request == true) ||
            (event.type == SDL_EVENT_WINDOW_LEAVE_FULLSCREEN && screen.fullscreen_request == false))
            screen.fullscreen_request.reset();
        if (event.type == SDL_EVENT_WINDOW_FOCUS_LOST || event.type == SDL_EVENT_WINDOW_HIDDEN ||
            event.type == SDL_EVENT_WINDOW_MINIMIZED) {
            screen.fullscreen_key.reset();
            screen.fullscreen_enter.reset();
        } else if (event.type == SDL_EVENT_KEYBOARD_REMOVED) {
            if (screen.fullscreen_key == event.kdevice.which) screen.fullscreen_key.reset();
            if (screen.fullscreen_enter == event.kdevice.which) screen.fullscreen_enter.reset();
        }
        if (on_event) on_event(event);
    };
    auto dispatch = [&](SDL_Event& event) {
        // Some keyboards report repeat as an adjacent up/down at the
        // same instant. Keep the repeat for text editing, but avoid ending
        // a gameplay hold. Never defer a release past this poll batch.
        if (have_release) {
            have_release = false;
            const auto& up = release.key;
            if (event.type == SDL_EVENT_KEY_DOWN && up.timestamp == event.key.timestamp &&
                up.which == event.key.which && up.windowID == event.key.windowID &&
                up.scancode == event.key.scancode && up.raw == event.key.raw) {
                event.key.repeat = true;
            } else deliver(release);
        }
        // Popups have their own size, focus and lifetime.
        bool window = event.type >= SDL_EVENT_WINDOW_FIRST && event.type <= SDL_EVENT_WINDOW_LAST;
        bool mouse = event.type >= SDL_EVENT_MOUSE_MOTION && event.type <= SDL_EVENT_MOUSE_WHEEL;
        bool touch = event.type >= SDL_EVENT_FINGER_DOWN && event.type <= SDL_EVENT_FINGER_CANCELED;
        if (window || mouse || touch) {
            // Mouse events share windowID's offset, finger events do not.
            auto id = touch ? event.tfinger.windowID : event.window.windowID;
            if (id && id != main_id) return true;
            // SDL can defer an interactive Wayland configure until the next
            // frame callback and send only EXPOSED. A monitor scale change
            // can also alter the destination without changing SDL dimensions.
            bool refresh = event.type == SDL_EVENT_WINDOW_EXPOSED ||
                           event.type == SDL_EVENT_WINDOW_DISPLAY_SCALE_CHANGED;
            if (refresh && screen.viewport.destination())
                screen.viewport.pending.resized(SDL_GetTicks());
            // A window callback can dispatch a newer configure while SDL
            // drains the batch. Refresh before the next window callback or
            // pointer burst, but reuse one size for consecutive pointers.
            if (window || !checked_pointer || !checked_size)
                checked_size = sync_pixels(main_id);
            checked_pointer = !window;
        }
        if (event.type == SDL_EVENT_QUIT || event.type == SDL_EVENT_WINDOW_CLOSE_REQUESTED) {
            stain_display_client_ready(false);
            publish_change();
            return false;
        }
        if (event.type == SDL_EVENT_WINDOW_HIDDEN && screen.viewport.destination())
            screen.viewport.pending.hidden();
        cursor_event(event.type);
        if (event.type == SDL_EVENT_WINDOW_DISPLAY_CHANGED ||
            event.type == SDL_EVENT_DISPLAY_ADDED || event.type == SDL_EVENT_DISPLAY_REMOVED ||
            event.type == SDL_EVENT_DISPLAY_CURRENT_MODE_CHANGED ||
            event.type == SDL_EVENT_DISPLAY_DESKTOP_MODE_CHANGED) {
            update_refresh_rate();
        }
        if (event.type == SDL_EVENT_KEY_UP && event.key.timestamp &&
            event.key.scancode != SDL_SCANCODE_UNKNOWN &&
            (screen.ready || event.key.scancode == SDL_SCANCODE_F11)) {
            release = event;
            have_release = true;
        } else if (event.type != SDL_EVENT_WINDOW_PIXEL_SIZE_CHANGED) deliver(event);
        return true;
    };
    std::unique_ptr<SDL_Event[]> overflow;
    int extra = 0;
    if (count == int(std::size(local))) {
        const int remaining = SDL_PeepEvents(nullptr, 0, SDL_PEEKEVENT, SDL_EVENT_FIRST, SDL_EVENT_LAST);
        if (remaining > 0) {
            overflow = std::make_unique_for_overwrite<SDL_Event[]>(remaining);
            extra = receive(overflow.get(), remaining);
        }
    }
    // Count the prefix through quit once, including across an overflow.
    unsigned dispatched = 0;
    auto drain = [&](SDL_Event* events, int size) {
        for (int i = 0; i < size; ++i) {
            ++dispatched;
            if (!dispatch(events[i])) return false;
        }
        return true;
    };
    const bool running = drain(local, count) && drain(overflow.get(), extra);
    if (dispatched) profile::add(profile::Stage::Pump, dispatched);
    if (!running) return false;
    if (count > 0) {
        screen.menu.reset();
        screen.cadence.activity(screen.tick_start);
    }
    if (have_release) deliver(release);
    // Also recover a final configure that produced no window event.
    if (!checked_size && SDL_GetTicks() >= screen.next_size_check) sync_pixels(main_id);
    if (pending.deadline) {
        const auto now = SDL_GetTicks();
        if (pending.due(now)) pending.poll(now, [] {
            wl_surface_commit(screen.viewport.destination());
            wl_display_flush(static_cast<wl_display*>(screen.connection));
        }, SDL_GetWindowFlags(screen.window));
    }
    publish_change();
    return true;
}

bool stain_display_wait(int looper_fd, int frame_fd) {
    profile::Scope wait(profile::Stage::Wait);
    const auto now = SDL_GetTicksNS();
    auto& fds = screen.sources;
    const bool first_wait = !screen.waiting;
    if (first_wait) {
        if (!screen.tick_start) screen.tick_start = now;
        screen.waiting = true;
        fds[0] = {screen.connection_fd, POLLIN, 0};
        fds[1] = {screen.posted, POLLIN, 0};
        fds[2] = {looper_fd, POLLIN, 0};
    }
    // A pointer-only seat can be active without keyboard focus. A retained
    // pointer must not override an explicit background cap or minimization.
    const bool capped = screen.background.active();
    const bool idle = capped || screen.visibility != Visibility::Visible ||
                      (!screen.focused && !screen.mouse_inside);
    const auto target = stain::framerate::target();
    using Phase = StainFrameState::Phase;
    const auto state = stain::join::state.load(std::memory_order_relaxed);
    const bool in_game = state.phase == Phase::Game;
    auto budget = stain::framerate::tick_ns(target, screen.ready, idle, in_game);
    // Only relax the fallback poll for messages that have no wake source.
    // Keep SDL and looper wakes armed and restore the normal deadline in
    // the same tick as input, including an early wake during a quiet tick.
    const bool wakeable = screen.posted >= 0 && (!screen.connection || screen.connection_fd >= 0);
    if (in_game && target >= 2400 && screen.ready && !idle && wakeable) {
        budget = screen.cadence.budget(now, target, first_wait, stain_frames);
    } else if (screen.cadence.sample) screen.cadence.reset();
    if (screen.ready && !idle && wakeable &&
        (state.phase == Phase::Menu || state.phase == Phase::Left || state.phase == Phase::Failed)) {
        // A source can remain readable and be masked after an early wake.
        // Only the first wait of a tick has all its sources armed.
        if (screen.menu.quiet(now) && first_wait) budget = 2'000'000;
    } else screen.menu.reset();
    auto deadline = screen.tick_start + budget;
    if (screen.resume_by) deadline = std::min(deadline, screen.resume_by);
    if (now < deadline) {
        // Only suppress sources that stayed ready through the last pump.
        // A guest can leave an fd readable indefinitely. Keep its separate
        // frame timer eligible even when that happens.
        auto busy = [](pollfd& source) { return source.revents && poll(&source, 1, 0) != 0; };
        if (busy(fds[0])) fds[0].fd = -1;
        if (busy(fds[2]))
            fds[2].fd = fds[2].fd == looper_fd && frame_fd != looper_fd ? frame_fd : -1;
        // Extend only an uninterrupted idle wait with working wake sources.
        // A readable source, even a stuck looper, keeps the regular deadline.
        auto timeout = deadline;
        if (capped && first_wait && wakeable) {
            const auto fps = stain::framerate::background_target();
            timeout = std::max(deadline, screen.tick_start + stain::framerate::background_tick_ns(fps));
        }
        timespec left{0, static_cast<long>(timeout - now)};
        if (ppoll(fds, 3, &left, nullptr) > 0) {
            // One wake may have multiple sources.
            profile::add(profile::Stage::Wait);
            if (fds[0].revents) profile::add(profile::Stage::DisplayWake);
            if (fds[1].revents) profile::add(profile::Stage::PostedWake);
            if (fds[2].revents) profile::add(profile::Stage::LooperWake);
            // Draining the eventfd allows another worker notification in
            // this tick without spinning on an unchanged counter.
            if (fds[1].revents) {
                eventfd_t count;
                if (!(fds[1].revents & POLLIN) || eventfd_read(screen.posted, &count) < 0)
                    fds[1].fd = -1;
            }
            // A descriptor can wake us at or after the deadline. The next
            // tick already pumps SDL and polls the looper, so do both once.
            if (SDL_GetTicksNS() < deadline) return false;
        }
    } else {
        // The host had already used the full tick budget before waiting.
        profile::record(profile::Stage::WaitOverrun, now - deadline);
    }
    screen.tick_start = screen.resume_by = 0;
    screen.waiting = false;
    return true;
}

void stain_display_close() {
    if (!screen.window) return;
    stain_assets_set_etc1_fallback(false);
    screen.connection_fd = -1;
    screen.tick_start = 0;
    screen.waiting = false;
    if (screen.posted >= 0) {
        SDL_RemoveEventWatch(posted_event, nullptr);
        close(screen.posted);
        screen.posted = -1;
    }
    stain_display_client_ready(false);
    screen.viewport.close();
    screen.egl_window.clear();
    SDL_DestroyWindow(screen.window);
    screen.cursor_hidden = false;
    screen.lost_focus = false;
    screen.fullscreen_key.reset();
    screen.fullscreen_enter.reset();
    screen.fullscreen_request.reset();
    screen.window = nullptr;
    {
        std::lock_guard lock(measured_chain);
        screen.swapchain = 0;
        screen.pending_images.clear();
        screen.acquire_pending = screen.acquire_notified = false;
        screen.swap_pixels = screen.retry_pixels = screen.retry_origin = {};
        screen.resize_hint = ResizeHint::Idle;
        screen.pixels.store({});
    }
    screen.logical = {};
    screen.output.store({});
    screen.render_percent = 100;
    screen.input = {0, 0, 1.f, 1.f};
    screen.next_size_check = 0;
    screen.refresh_rate = 0;
    screen.wsi = nullptr;
    screen.create_wsi = nullptr;
    screen.connection = nullptr;
    screen.drawable = 0;
    screen.format = 1;
    on_event = nullptr;
    SDL_QuitSubSystem(SDL_INIT_VIDEO);
}
