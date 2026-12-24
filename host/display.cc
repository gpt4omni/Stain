#include "display.h"
#include "extent.h"
#include "platform.h"

#include <EGL/egl.h>
#include <EGL/eglext.h>
#include <SDL3/SDL.h>
#include <SDL3/SDL_vulkan.h>
#include <dlfcn.h>
#include <poll.h>
#include <sys/eventfd.h>
#include <unistd.h>

#include <atomic>
#include <cerrno>
#include <cstddef>
#include <cstdio>
#include <cstring>
#include <string_view>
#include <vector>

namespace {
// SDL supplies opaque Vulkan handles even with only the Vulkan loader installed.
// These are the x86-64 ABI structures needed for the surface translation.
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
};
static_assert(offsetof(SwapchainCreatePrefix, image_extent) == 44);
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
Proc vkGetInstanceProcAddr(VkInstance, const char*);
Proc vkGetDeviceProcAddr(void*, const char*);
int vkQueuePresentKHR(void*, const void*);
int vkCreateSwapchainKHR(void*, const void*, const VkAllocationCallbacks*, uint64_t*);
int vkGetPhysicalDeviceSurfaceCapabilitiesKHR(VkPhysicalDevice, VkSurfaceKHR, stain::SurfaceCapabilities*);
int vkGetPhysicalDeviceSurfaceCapabilities2KHR(VkPhysicalDevice, const void*, Capabilities2*);
}

struct Display {
    SDL_Window* window = nullptr;
    bool ready = false;
    bool focused = false;
    bool mouse_inside = false;
    bool cursor_hidden = false;
    // The render thread must not observe half of a resize.
    std::atomic<stain::Extent> pixels{};
    std::atomic<uint64_t> swapchain{};
    std::atomic<stain::Extent> swap_pixels{};
    std::atomic<stain::Extent> notified_pixels{};
    Uint64 next_size_check = 0;
    std::atomic<float> refresh_rate{};
    std::atomic<int> format{1}; // WINDOW_FORMAT_RGBA_8888
    const char* wsi = nullptr;
    const char* create_wsi = nullptr;
    EGLenum platform{};
    void* connection = nullptr;
    int connection_fd = -1;
    int posted = -1;
    Uint64 tick_deadline = 0;
    pollfd sources[3]{};
    uintptr_t drawable{};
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

// SDL cursor visibility belongs to this video subsystem. Never capture the
// mouse, and restore only the cursor that this window hid.
void update_cursor() {
    bool hide = screen.ready && screen.focused && screen.mouse_inside;
    if (hide && !screen.cursor_hidden && SDL_CursorVisible()) {
        screen.cursor_hidden = SDL_HideCursor();
    } else if (!hide && screen.cursor_hidden && SDL_ShowCursor()) {
        screen.cursor_hidden = false;
    }
}

void cursor_event(Uint32 type) {
    switch (type) {
        case SDL_EVENT_WINDOW_FOCUS_GAINED: screen.focused = true; break;
        case SDL_EVENT_WINDOW_FOCUS_LOST: screen.focused = false; break;
        case SDL_EVENT_WINDOW_MOUSE_ENTER: screen.mouse_inside = true; break;
        case SDL_EVENT_WINDOW_MOUSE_LEAVE: screen.mouse_inside = false; break;
        case SDL_EVENT_WINDOW_HIDDEN:
        case SDL_EVENT_WINDOW_MINIMIZED:
            screen.focused = screen.mouse_inside = false;
            break;
        case SDL_EVENT_WINDOW_SHOWN:
        case SDL_EVENT_WINDOW_RESTORED:
            screen.focused = SDL_GetKeyboardFocus() == screen.window;
            screen.mouse_inside = SDL_GetMouseFocus() == screen.window;
            break;
        default: return;
    }
    update_cursor();
}

void update_refresh_rate() {
    auto display = SDL_GetDisplayForWindow(screen.window);
    auto mode = display ? SDL_GetCurrentDisplayMode(display) : nullptr;
    screen.refresh_rate = mode ? mode->refresh_rate : 0;
}

// Configure events can arrive in batches, and a monitor change may update
// pixel density without changing the logical window size. Read SDL's final
// drawable size instead of replaying potentially stale event dimensions.
void sync_pixels(SDL_WindowID id) {
    screen.next_size_check = SDL_GetTicks() + 100;
    int w, h;
    if (!SDL_GetWindowSizeInPixels(screen.window, &w, &h) || w <= 0 || h <= 0) return;
    stain::Extent pixels{uint32_t(w), uint32_t(h)};
    if (pixels == screen.pixels.load()) return;
    screen.pixels = pixels;
    // A tiled window can return to the same floating size while retaining
    // its original swapchain. Each actual transition needs a fresh hint.
    screen.notified_pixels.store({});
    if (on_event) {
        SDL_Event resized{};
        resized.type = SDL_EVENT_WINDOW_PIXEL_SIZE_CHANGED;
        resized.window.timestamp = SDL_GetTicksNS();
        resized.window.windowID = id;
        resized.window.data1 = w;
        resized.window.data2 = h;
        on_event(resized);
    }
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
    std::vector<const char*> names;
    for (uint32_t i = 0; i < info.extension_count; ++i) {
        auto name = info.extensions[i];
        if (!std::strcmp(name, android_wsi)) {
            if (!screen.wsi) return -7; // VK_ERROR_EXTENSION_NOT_PRESENT
            name = screen.wsi;
        }
        names.push_back(name);
    }
    info.extensions = names.data();
    return vkCreateInstance(&info, alloc, instance);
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

int create_swapchain(void* device, const void* info, const VkAllocationCallbacks* alloc, uint64_t* out) {
    int result = vkCreateSwapchainKHR(device, info, alloc, out);
    if (result == 0) {
        // The render thread may have built this request before a configure.
        // Only the image extent in the successful request describes its buffers.
        stain::Extent requested;
        auto bytes = static_cast<const std::byte*>(info);
        std::memcpy(&requested, bytes + offsetof(SwapchainCreatePrefix, image_extent), sizeof requested);
        screen.swap_pixels = requested;
        if (requested == screen.pixels.load()) screen.notified_pixels.store({});
        screen.swapchain = *out;
    }
    return result;
}

int present(void* queue, const void* info) {
    int result = vkQueuePresentKHR(queue, info);
    constexpr int suboptimal = 1000001003; // VK_SUBOPTIMAL_KHR
    if (result != 0 && result != suboptimal) return result;
    stain_present();
    // Wayland permits a successful present of the previous-size buffer.
    // Notify the client once, after the driver consumed the image and waits.
    auto pixels = screen.pixels.load();
    if (pixels != screen.swap_pixels.load() && pixels != screen.notified_pixels.load() && info) {
        auto active = screen.swapchain.load();
        auto& p = *static_cast<const PresentInfo*>(info);
        for (uint32_t i = 0; i < p.count; ++i) {
            if (!active || active != p.swaps[i]) continue;
            screen.notified_pixels = pixels;
            if (p.results && !p.results[i]) p.results[i] = suboptimal;
            return suboptimal;
        }
    }
    return result;
}

Proc instance_proc(VkInstance, const char*);
Proc device_proc(void*, const char*);

#define SYMBOL(api, fn) if (name == #api) return reinterpret_cast<Proc>(&fn)
Proc vulkan(std::string_view name) {
    SYMBOL(vkEnumerateInstanceExtensionProperties, extensions);
    SYMBOL(vkCreateInstance, create_instance);
    SYMBOL(vkCreateAndroidSurfaceKHR, create_surface);
    SYMBOL(vkGetPhysicalDeviceSurfaceCapabilitiesKHR, capabilities);
    SYMBOL(vkGetPhysicalDeviceSurfaceCapabilities2KHR, capabilities2);
    SYMBOL(vkCreateSwapchainKHR, create_swapchain);
    SYMBOL(vkGetInstanceProcAddr, instance_proc);
    SYMBOL(vkGetDeviceProcAddr, device_proc);
    SYMBOL(vkQueuePresentKHR, present);
    return nullptr;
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
    if (native && !std::strcmp(symbol, "vkCreateSwapchainKHR"))
        return reinterpret_cast<Proc>(&create_swapchain);
    if (native && !std::strcmp(symbol, "vkQueuePresentKHR"))
        return reinterpret_cast<Proc>(&present);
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

EGLSurface create_platform_window(EGLDisplay d, EGLConfig config, void* window, const EGLAttrib* attrs) {
    if (window != &screen || !screen.drawable) return EGL_NO_SURFACE;
    // Unlike eglCreateWindowSurface, the platform API takes a pointer to the XID.
    void* native = screen.platform == EGL_PLATFORM_X11_KHR
        ? &screen.drawable : reinterpret_cast<void*>(screen.drawable);
    return eglCreatePlatformWindowSurface(d, config, native, attrs);
}

EGLSurface create_window(EGLDisplay d, EGLConfig config, void* window, const EGLint* attrs) {
    if (window != &screen || !screen.drawable) return EGL_NO_SURFACE;
    return eglCreateWindowSurface(d, config, screen.drawable, attrs);
}

EGLBoolean swap(EGLDisplay d, EGLSurface surface) {
    auto success = eglSwapBuffers(d, surface);
    if (success) stain_present();
    return success;
}

template<bool khr>
EGLBoolean swap_damage(EGLDisplay d, EGLSurface s, const EGLint* rects, EGLint n) {
    static auto native = reinterpret_cast<PFNEGLSWAPBUFFERSWITHDAMAGEKHRPROC>(
        eglGetProcAddress(khr ? "eglSwapBuffersWithDamageKHR" : "eglSwapBuffersWithDamageEXT"));
    auto success = native ? native(d, s, rects, n) : eglSwapBuffers(d, s);
    if (success) stain_present();
    return success;
}

Proc egl_proc(const char* symbol) {
    std::string_view name(symbol);
    SYMBOL(eglGetDisplay, get_display);
    SYMBOL(eglGetPlatformDisplay, get_platform<EGLAttrib>);
    SYMBOL(eglGetPlatformDisplayEXT, get_platform<EGLint>);
    SYMBOL(eglCreateWindowSurface, create_window);
    SYMBOL(eglCreatePlatformWindowSurface, create_platform_window);
    SYMBOL(eglCreatePlatformWindowSurfaceEXT, create_window);
    SYMBOL(eglGetProcAddress, egl_proc);
    SYMBOL(eglSwapBuffers, swap);
    auto native = eglGetProcAddress(symbol);
    if (native) {
        SYMBOL(eglSwapBuffersWithDamageKHR, swap_damage<true>);
        SYMBOL(eglSwapBuffersWithDamageEXT, swap_damage<false>);
    }
    return native;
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
    if (name.starts_with("egl")) return reinterpret_cast<void*>(egl_proc(symbol));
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
        SDL_SetAppMetadata("Stain", nullptr, "stain");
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
        SDL_SetBooleanProperty(props, SDL_PROP_WINDOW_CREATE_HIGH_PIXEL_DENSITY_BOOLEAN, true);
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
        int x, y;
        if (!SDL_GetWindowSizeInPixels(screen.window, &x, &y)) {
            std::fprintf(stderr, "Stain: SDL window size: %s\n", SDL_GetError());
            stain_display_close();
            return nullptr;
        }
        screen.pixels = {uint32_t(x), uint32_t(y)};
        cursor_event(SDL_EVENT_WINDOW_SHOWN);
        update_refresh_rate();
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
        auto native = SDL_GetWindowProperties(screen.window);
        if (auto wl = SDL_GetPointerProperty(native, SDL_PROP_WINDOW_WAYLAND_DISPLAY_POINTER, nullptr)) {
            screen.platform = EGL_PLATFORM_WAYLAND_KHR;
            screen.connection = wl;
            screen.drawable = reinterpret_cast<uintptr_t>(
                SDL_GetPointerProperty(native, SDL_PROP_WINDOW_WAYLAND_EGL_WINDOW_POINTER, nullptr));
        } else {
            screen.platform = EGL_PLATFORM_X11_KHR;
            screen.connection = SDL_GetPointerProperty(native, SDL_PROP_WINDOW_X11_DISPLAY_POINTER, nullptr);
            screen.drawable = SDL_GetNumberProperty(native, SDL_PROP_WINDOW_X11_WINDOW_NUMBER, 0);
        }
        screen.connection_fd = display_fd();
        screen.posted = eventfd(0, EFD_NONBLOCK | EFD_CLOEXEC);
        if (screen.posted >= 0) SDL_AddEventWatch(posted_event, nullptr);
        if (!SDL_StartTextInput(screen.window))
            std::fprintf(stderr, "Stain: SDL text input: %s\n", SDL_GetError());
    }
    stain_display_pixels(width, height);
    return &screen;
}

void stain_display_pixels(int* width, int* height) {
    auto size = screen.pixels.load();
    if (width) *width = int(size.width);
    if (height) *height = int(size.height);
}

float stain_display_refresh_rate() { return screen.refresh_rate.load(); }

void stain_display_client_ready(bool ready) {
    if (!screen.window) return;
    screen.ready = ready;
    update_cursor();
}

void stain_on_event(void (*handler)(const SDL_Event&)) { on_event = handler; }

bool stain_pump() {
    if (!screen.window) return false;
    const auto main_id = SDL_GetWindowID(screen.window);
    bool checked_size = false;
    SDL_Event event;
    while (SDL_PollEvent(&event)) {
        // Popups have their own size, focus and lifetime.
        if (event.type >= SDL_EVENT_WINDOW_FIRST && event.type <= SDL_EVENT_WINDOW_LAST &&
            event.window.windowID && event.window.windowID != main_id)
            continue;
        if (event.type == SDL_EVENT_QUIT || event.type == SDL_EVENT_WINDOW_CLOSE_REQUESTED) {
            stain_display_client_ready(false);
            return false;
        }
        cursor_event(event.type);
        if (event.type == SDL_EVENT_WINDOW_DISPLAY_CHANGED ||
            event.type == SDL_EVENT_DISPLAY_CURRENT_MODE_CHANGED ||
            event.type == SDL_EVENT_DISPLAY_DESKTOP_MODE_CHANGED) {
            update_refresh_rate();
        }
        if (!checked_size && event.type >= SDL_EVENT_WINDOW_FIRST && event.type <= SDL_EVENT_WINDOW_LAST) {
            sync_pixels(main_id);
            checked_size = true;
        }
        if (event.type == SDL_EVENT_WINDOW_PIXEL_SIZE_CHANGED) continue;
        if (on_event) on_event(event);
    }
    // Also recover a final configure that produced no window event.
    if (!checked_size && SDL_GetTicks() >= screen.next_size_check) sync_pixels(main_id);
    return true;
}

bool stain_display_wait(int looper_fd) {
    const auto now = SDL_GetTicksNS();
    auto& fds = screen.sources;
    if (!screen.tick_deadline) {
        screen.tick_deadline = now + SDL_NS_PER_MS;
        fds[0] = {screen.connection_fd, POLLIN, 0};
        fds[1] = {screen.posted, POLLIN, 0};
        fds[2] = {looper_fd, POLLIN, 0};
    }
    if (now < screen.tick_deadline) {
        timespec left{0, static_cast<long>(screen.tick_deadline - now)};
        if (ppoll(fds, 3, &left, nullptr) > 0) {
            if (fds[1].revents & POLLIN) {
                eventfd_t count;
                eventfd_read(screen.posted, &count);
            }
            // At most one early wake per source per tick. A guest fd left
            // readable or a backend hangup cannot spin or defer messages.
            for (auto& fd : fds) if (fd.revents) fd.fd = -1;
            return false;
        }
    }
    screen.tick_deadline = 0;
    return true;
}

void stain_display_close() {
    if (!screen.window) return;
    screen.connection_fd = -1;
    screen.tick_deadline = 0;
    if (screen.posted >= 0) {
        SDL_RemoveEventWatch(posted_event, nullptr);
        close(screen.posted);
        screen.posted = -1;
    }
    stain_display_client_ready(false);
    SDL_DestroyWindow(screen.window);
    screen.cursor_hidden = false;
    screen.window = nullptr;
    screen.swapchain = 0;
    screen.swap_pixels.store({});
    screen.notified_pixels.store({});
    screen.pixels.store({});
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
