#include "configuration.h"
#include "display.h"
#include "extent.h"
#include "platform.h"
#include "viewport.h"

#include <EGL/egl.h>
#include <EGL/eglext.h>
#include <GLES2/gl2.h>
#include <SDL3/SDL.h>
#include <SDL3/SDL_vulkan.h>

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <latch>
#include <sys/eventfd.h>
#include <thread>
#include <unistd.h>
#include <vector>

#define CHECK(condition) do { if (!(condition)) { \
    std::fprintf(stderr, "display:%d: %s failed\n", __LINE__, #condition); \
    std::exit(1); \
} } while (false)

static int frames;
void stain_present() { ++frames; }

// Exercise the queue result handling in the default, GPU-free test.
static int queue_result;
extern "C" int vkQueuePresentKHR(void*, const void*) { return queue_result; }
extern "C" int vkCreateSwapchainKHR(void*, const void*, const VkAllocationCallbacks*, uint64_t* out) {
    static uint64_t next = 7;
    *out = next++;
    return 0;
}

template<typename T> T lookup(const char* name) {
    void* p = stain_graphics(name);
    CHECK(p);
    return reinterpret_cast<T>(p);
}

static void test_idle_viewport() {
    stain::VulkanResize resize;
    int commits = 0;
    auto commit = [&] { ++commits; };
    resize.open();
    resize.resized(0);
    resize.poll(50, commit);
    CHECK(!commits); // No frame yet.
    CHECK(resize.present([] { return 0; }) == 0);
    resize.resized(60);
    resize.resized(100);
    resize.poll(149, commit);
    CHECK(!commits);
    resize.poll(150, commit);
    resize.poll(160, commit);
    CHECK(commits == 1); // Only the latest destination, once.
    resize.resized(200);
    CHECK(resize.present([] { return 1000001003; }) == 1000001003);
    resize.poll(250, commit);
    CHECK(commits == 1); // The driver already committed it.

    std::latch started(1), resume(1);
    std::thread render([&] {
        resize.present([&] { started.count_down(); resume.wait(); return 0; });
    });
    started.wait();
    resize.resized(300);
    resize.poll(350, commit);
    CHECK(commits == 1); // Do not wait for or interrupt an older present.
    resume.count_down();
    render.join();
    resize.poll(400, commit);
    CHECK(commits == 1);
    resize.poll(450, commit);
    CHECK(commits == 2);
    resize.resized(500);
    resize.poll(550, commit, SDL_WINDOW_MINIMIZED);
    CHECK(commits == 2);
    resize.poll(600, commit); // Restore at the same logical size.
    resize.poll(650, commit);
    CHECK(commits == 3);
    resize.resized(700);
    resize.poll(750, commit, SDL_WINDOW_HIDDEN);
    resize.resized(800);
    resize.poll(850, commit);
    CHECK(commits == 3); // No buffer left to scale after hide.
    CHECK(resize.present([] { return 0; }) == 0);
    resize.resized(900);
    resize.poll(950, commit);
    CHECK(commits == 4);
    resize.resized(1000);
    resize.using_egl();
    resize.poll(1050, commit);
    CHECK(commits == 4);
}

static void test_extents() {
    constexpr stain::Extent dynamic{UINT32_MAX, UINT32_MAX};
    stain::SurfaceCapabilities caps{};
    caps.minimum = {64, 32};
    caps.maximum = {4096, 2160};
    caps.current = dynamic;
    stain::resolve_extent(caps, {1920, 1080});
    CHECK(caps.current.width == 1920 && caps.current.height == 1080);

    caps.current = dynamic;
    stain::resolve_extent(caps, {1, 3000});
    CHECK(caps.current.width == 64 && caps.current.height == 2160);
    caps.current = dynamic;
    stain::resolve_extent(caps, {5000, 0});
    CHECK(caps.current.width == 4096 && caps.current.height == 32);

    // Fixed extents, including a minimized window, belong to the driver.
    for (auto fixed : {stain::Extent{800, 600}, stain::Extent{0, 0}}) {
        caps.current = fixed;
        stain::resolve_extent(caps, {1280, 720});
        CHECK(caps.current.width == fixed.width && caps.current.height == fixed.height);
    }
}

static void test_present_count() {
    auto present = lookup<int (*)(void*, const void*)>("vkQueuePresentKHR");
    auto swap = lookup<decltype(&eglSwapBuffers)>("eglSwapBuffers");
    int before = frames;
    queue_result = -1000001004; // VK_ERROR_OUT_OF_DATE_KHR
    CHECK(present(nullptr, nullptr) == queue_result && frames == before);
    queue_result = 0; // VK_SUCCESS
    CHECK(present(nullptr, nullptr) == queue_result && frames == before + 1);
    queue_result = 1000001003; // VK_SUBOPTIMAL_KHR still presented
    CHECK(present(nullptr, nullptr) == queue_result && frames == before + 2);
    CHECK(!swap(EGL_NO_DISPLAY, EGL_NO_SURFACE) && frames == before + 2);
    eglGetError();
}

static uint64_t create_test_chain(int width, int height) {
    // VkSwapchainCreateInfoKHR, x86-64. imageExtent starts at byte 44.
    alignas(8) uint32_t info[26]{1000001000};
    info[11] = width;
    info[12] = height;
    auto create = lookup<decltype(&vkCreateSwapchainKHR)>("vkCreateSwapchainKHR");
    uint64_t chain = 0;
    CHECK(!create(nullptr, info, nullptr, &chain) && chain);
    return chain;
}

struct TestPresentInfo {
    uint32_t type;
    const void* next;
    uint32_t wait_count;
    const uint64_t* waits;
    uint32_t count;
    const uint64_t* swaps;
    const uint32_t* indices;
    int* results;
};

static void test_swapchain(uint64_t handle, bool expect_resize) {
    auto present = lookup<int (*)(void*, const void*)>("vkQueuePresentKHR");
    int result = 0;
    uint64_t swap = handle + 1;
    TestPresentInfo info{1000001001, nullptr, 0, nullptr, 1, &swap, nullptr, &result};
    queue_result = 0;
    CHECK(present(nullptr, &info) == 0 && result == 0); // unrelated
    swap = handle;
    queue_result = -1000001004;
    CHECK(present(nullptr, &info) == queue_result); // preserve driver failures
    queue_result = 0;
    int expected = expect_resize ? 1000001003 : 0;
    CHECK(present(nullptr, &info) == expected && result == expected);
    result = 0;
    CHECK(present(nullptr, &info) == 0 && result == 0); // no repeated hint
}

static void test_buffer_meter() {
    static int count;
    static unsigned width, height;
    CHECK(!stain_meter_present);
    stain_meter_present = [](unsigned version, unsigned w, unsigned h) {
        CHECK(version == stain_display_revision());
        ++count;
        width = w;
        height = h;
    };
    auto present = lookup<int (*)(void*, const void*)>("vkQueuePresentKHR");
    auto old = create_test_chain(637, 496);
    auto active = create_test_chain(1114, 720);
    int result = 0;
    TestPresentInfo info{1000001001, nullptr, 0, nullptr, 1, &old, nullptr, &result};
    queue_result = 0;
    CHECK(present(nullptr, &info) == 0 && count == 1 && !width && !height);
    info.swaps = &active;
    queue_result = -1000001004;
    CHECK(present(nullptr, &info) == queue_result && count == 1);
    result = queue_result = 1000001003;
    CHECK(present(nullptr, &info) == queue_result && count == 2 && width == 1114 && height == 720);
    result = -1000001004;
    CHECK(present(nullptr, &info) == queue_result && count == 3 && !width && !height);
    stain_meter_present = nullptr;
}

static void test_stale_replacements(SDL_Window* main) {
    auto resize = [&](int w, int h) {
        CHECK(SDL_SetWindowSize(main, w, h) && SDL_SyncWindow(main) && stain_pump());
        auto size = stain_window_size();
        CHECK(size.pixel_width == w && size.pixel_height == h);
    };
    int w = 637, h = 496;
    resize(w, h);
    auto active = create_test_chain(w, h);
    for (int move = 0; move < 20; ++move) {
        int old_w = w, old_h = h;
        w = move % 2 ? 637 : 1100;
        h = move % 2 ? 496 : 716;
        resize(w, h);
        test_swapchain(active, true);
        // The first replacement after the notice may still use an extent
        // queried before the move. Only that replacement gets a retry.
        if ((move / 2) % 2 == 0)
            test_swapchain(create_test_chain(old_w, old_h), true);
        else
            test_swapchain(create_test_chain(320, 180), false);
        for (int i = 0; i < 3; ++i) {
            test_swapchain(create_test_chain(old_w, old_h), false);
            test_swapchain(create_test_chain(512, 288), false);
        }
        active = create_test_chain(w, h);
        test_swapchain(active, false);
    }

    // Two separate pumps can publish different sizes before the next
    // present. The first replacement can still be based on the original
    // tile, or the intermediate size. A deliberate smaller chain may stay.
    constexpr stain::Extent reduced{320, 180};
    for (auto replacement : {stain::Extent{637, 496}, stain::Extent{744, 417}, reduced}) {
        resize(637, 496);
        active = replacement == reduced ? create_test_chain(320, 180) : create_test_chain(637, 496);
        resize(744, 417);
        resize(1100, 716);
        test_swapchain(active, true);
        test_swapchain(create_test_chain(replacement.width, replacement.height), replacement != reduced);
        test_swapchain(create_test_chain(637, 496), false);
        test_swapchain(create_test_chain(744, 417), false);
        test_swapchain(create_test_chain(1100, 716), false);
        // A later reduced chain may happen to match the old tile. The
        // original retry must not carry over to this independent resize.
        active = create_test_chain(637, 496);
        resize(1200, 800);
        test_swapchain(active, true);
        test_swapchain(create_test_chain(637, 496), false);
    }
}

static void test_egl(void* window, SDL_Window* main) {
    auto display = lookup<EGLDisplay (*)(void*)>("eglGetDisplay")(nullptr);
    CHECK(display);
    auto platform = lookup<PFNEGLGETPLATFORMDISPLAYPROC>("eglGetPlatformDisplay");
    CHECK(platform(EGL_PLATFORM_ANDROID_KHR, nullptr, nullptr) == display);
    CHECK(eglInitialize(display, nullptr, nullptr));
    const EGLint attrs[] = {EGL_SURFACE_TYPE, EGL_WINDOW_BIT, EGL_RENDERABLE_TYPE,
                            EGL_OPENGL_ES2_BIT, EGL_NONE};
    EGLConfig config;
    EGLint count;
    CHECK(eglChooseConfig(display, attrs, &config, 1, &count) && count);
    using Create = EGLSurface (*)(EGLDisplay, EGLConfig, void*, const EGLint*);
    auto surface = lookup<Create>("eglCreateWindowSurface")(display, config, window, nullptr);
    CHECK(surface);
    auto query = lookup<decltype(&eglQuerySurface)>("eglQuerySurface");
    auto destroy = lookup<decltype(&eglDestroySurface)>("eglDestroySurface");
    auto check_size = [&] {
        EGLint w = 0, h = 0;
        CHECK(query(display, surface, EGL_WIDTH, &w));
        CHECK(query(display, surface, EGL_HEIGHT, &h));
        auto size = stain_window_size();
        CHECK(w == size.pixel_width && h == size.pixel_height);
        return size;
    };
    check_size();
    const EGLint offscreen[] = {EGL_SURFACE_TYPE, EGL_PBUFFER_BIT, EGL_NONE};
    EGLConfig pbuffer_config;
    CHECK(eglChooseConfig(display, offscreen, &pbuffer_config, 1, &count));
    if (count) {
        const EGLint dimensions[] = {EGL_WIDTH, 17, EGL_HEIGHT, 11, EGL_NONE};
        auto pbuffer = eglCreatePbufferSurface(display, pbuffer_config, dimensions);
        EGLint value;
        CHECK(pbuffer && query(display, pbuffer, EGL_WIDTH, &value) && value == 17);
        CHECK(query(display, pbuffer, EGL_HEIGHT, &value) && value == 11);
        CHECK(destroy(display, pbuffer));
    }
    const EGLint version[] = {EGL_CONTEXT_CLIENT_VERSION, 2, EGL_NONE};
    auto context = eglCreateContext(display, config, nullptr, version);
    CHECK(context && eglMakeCurrent(display, surface, surface, context));
    lookup<decltype(&glClearColor)>("glClearColor")(1, 0, 0, 1);
    lookup<decltype(&glClear)>("glClear")(GL_COLOR_BUFFER_BIT);
    GLubyte pixel[4]{};
    glReadPixels(0, 0, 1, 1, GL_RGBA, GL_UNSIGNED_BYTE, pixel);
    CHECK(pixel[0] == 255 && pixel[1] == 0 && pixel[2] == 0);
    auto get = lookup<decltype(&eglGetProcAddress)>("eglGetProcAddress");
    CHECK(reinterpret_cast<decltype(query)>(get("eglQuerySurface")) == query);
    auto swap = reinterpret_cast<decltype(&eglSwapBuffers)>(get("eglSwapBuffers"));
    int before = frames;
    CHECK(swap && swap(display, surface));
    CHECK(frames == before + 1);
    CHECK(!swap(display, EGL_NO_SURFACE) && frames == before + 1);
    eglGetError();
    // Query before the first swap, as a resize callback would do.
    if (!std::strcmp(SDL_GetCurrentVideoDriver(), "wayland")) {
        int w, h;
        CHECK(SDL_GetWindowSize(main, &w, &h));
        auto resize = [&](int x, int y) {
            CHECK(SDL_SetWindowSize(main, x, y) && SDL_SyncWindow(main) && stain_pump());
            int logical_w, logical_h, output_w, output_h;
            CHECK(SDL_GetWindowSize(main, &logical_w, &logical_h) && logical_w == x && logical_h == y);
            CHECK(SDL_GetWindowSizeInPixels(main, &output_w, &output_h));
            const int scale = stain_render_percent();
            auto size = check_size();
            CHECK(size.pixel_width == (output_w * scale + 50) / 100);
            CHECK(size.pixel_height == (output_h * scale + 50) / 100);
            // Alternate colors so the previous frame cannot satisfy the readback.
            const bool large = x == 1100;
            glClearColor(large, !large, 0, 1);
            glClear(GL_COLOR_BUFFER_BIT);
            GLubyte corner[4]{};
            glReadPixels(size.pixel_width - 1, size.pixel_height - 1, 1, 1,
                         GL_RGBA, GL_UNSIGNED_BYTE, corner);
            CHECK(corner[0] == (large ? 255 : 0) && corner[1] == (large ? 0 : 255));
            CHECK(swap(display, surface));
            // After the swap the driver must agree with the dimensions
            // returned by the bridge before that frame was rendered.
            EGLint native_w, native_h;
            CHECK(eglQuerySurface(display, surface, EGL_WIDTH, &native_w));
            CHECK(eglQuerySurface(display, surface, EGL_HEIGHT, &native_h));
            CHECK(size.pixel_width == native_w && size.pixel_height == native_h);
        };
        // Replay the same tiled and floating sizes twice, including the odd
        // tile width that rounds differently at each tested render scale.
        for (int i = 0; i < 2; ++i) {
            resize(637, 496);
            resize(1100, 716);
        }
        resize(w, h);
    }
    CHECK(eglMakeCurrent(display, nullptr, nullptr, nullptr));
    CHECK(eglDestroyContext(display, context));
    CHECK(destroy(display, surface));
    EGLint ignored;
    CHECK(!query(display, EGL_NO_SURFACE, EGL_WIDTH, &ignored));
    CHECK(eglGetError() == EGL_BAD_SURFACE);
    auto create = lookup<PFNEGLCREATEPLATFORMWINDOWSURFACEPROC>("eglCreatePlatformWindowSurface");
    surface = create(display, config, window, nullptr);
    CHECK(surface);
    check_size();
    CHECK(destroy(display, surface));
    auto terminate = lookup<decltype(&eglTerminate)>("eglTerminate");
    CHECK(terminate(display));
}

static void test_vulkan(void* window) {
    using Proc = void (*)();
    auto get = lookup<Proc (*)(VkInstance, const char*)>("vkGetInstanceProcAddr");
    struct Extension { char name[256]; uint32_t version; };
    using Enum = int (*)(const char*, uint32_t*, Extension*);
    auto list = reinterpret_cast<Enum>(get(nullptr, "vkEnumerateInstanceExtensionProperties"));
    uint32_t count{};
    CHECK(list && !list(nullptr, &count, nullptr) && count);
    std::vector<Extension> extensions(count);
    CHECK(!list(nullptr, &count, extensions.data()));
    bool android = false;
    for (const auto& ext : extensions)
        if (!std::strcmp(ext.name, "VK_KHR_android_surface")) android = true;
    CHECK(android);
    const char* names[] = {"VK_KHR_surface", "VK_KHR_android_surface"};
    struct {
        uint32_t type;
        const void* next;
        uint32_t flags;
        const void* application;
        uint32_t layer_count;
        const char* const* layers;
        uint32_t extension_count;
        const char* const* extensions;
    } instance_info{1, nullptr, 0, nullptr, 0, nullptr, 2, names};
    using Create = int (*)(const void*, const void*, VkInstance*);
    auto create = reinterpret_cast<Create>(get(nullptr, "vkCreateInstance"));
    VkInstance instance{};
    CHECK(create && !create(&instance_info, nullptr, &instance));
    CHECK(!std::strcmp(names[1], "VK_KHR_android_surface"));
    struct {
        uint32_t type;
        const void* next;
        uint32_t flags;
        void* window;
    } surface_info{1000008000, nullptr, 0, window};
    using Surface = int (*)(VkInstance, const void*, const void*, VkSurfaceKHR*);
    auto create_surface = reinterpret_cast<Surface>(get(instance, "vkCreateAndroidSurfaceKHR"));
    VkSurfaceKHR surface{};
    CHECK(create_surface && !create_surface(instance, &surface_info, nullptr, &surface));
    CHECK(surface);
    using Devices = int (*)(VkInstance, uint32_t*, VkPhysicalDevice*);
    using Caps = int (*)(VkPhysicalDevice, VkSurfaceKHR, stain::SurfaceCapabilities*);
    auto devices = reinterpret_cast<Devices>(get(instance, "vkEnumeratePhysicalDevices"));
    auto query = reinterpret_cast<Caps>(get(instance, "vkGetPhysicalDeviceSurfaceCapabilitiesKHR"));
    CHECK(devices && query && query == lookup<Caps>("vkGetPhysicalDeviceSurfaceCapabilitiesKHR"));
    CHECK(!devices(instance, &count, nullptr) && count);
    std::vector<VkPhysicalDevice> gpu(count);
    CHECK(!devices(instance, &count, gpu.data()));
    stain::SurfaceCapabilities caps{};
    CHECK(!query(gpu[0], surface, &caps));
    CHECK(caps.current.width == uint32_t(lookup<int (*)(void*)>("ANativeWindow_getWidth")(window)));
    CHECK(caps.current.height == uint32_t(lookup<int (*)(void*)>("ANativeWindow_getHeight")(window)));
    lookup<void (*)(VkInstance, VkSurfaceKHR, const void*)>("vkDestroySurfaceKHR")(instance, surface, nullptr);
    lookup<void (*)(VkInstance, const void*)>("vkDestroyInstance")(instance, nullptr);
}

static void test_cursor(SDL_WindowID id) {
    auto send = [](SDL_WindowID window, Uint32 type) {
        SDL_Event e{};
        e.type = type;
        e.window.windowID = window;
        CHECK(SDL_PushEvent(&e) && stain_pump());
    };
    send(id, SDL_EVENT_WINDOW_FOCUS_GAINED);
    send(id, SDL_EVENT_WINDOW_MOUSE_ENTER);
    CHECK(SDL_CursorVisible()); // loading or startup failure
    stain_display_client_ready(true);
    CHECK(!SDL_CursorVisible());
    send(UINT32_MAX, SDL_EVENT_WINDOW_MOUSE_LEAVE); // IME popup
    CHECK(!SDL_CursorVisible());
    send(id, SDL_EVENT_WINDOW_FOCUS_LOST);
    CHECK(SDL_CursorVisible());
    send(id, SDL_EVENT_WINDOW_FOCUS_GAINED);
    CHECK(!SDL_CursorVisible());
    send(id, SDL_EVENT_WINDOW_MOUSE_LEAVE);
    CHECK(SDL_CursorVisible());
    send(id, SDL_EVENT_WINDOW_MOUSE_ENTER);
    CHECK(!SDL_CursorVisible());
    stain_display_client_ready(false);
    CHECK(SDL_CursorVisible());
    stain_display_client_ready(true);
    CHECK(!SDL_CursorVisible());
    send(id, SDL_EVENT_WINDOW_MINIMIZED);
    CHECK(SDL_CursorVisible());
    send(id, SDL_EVENT_WINDOW_MOUSE_ENTER);
    CHECK(SDL_CursorVisible());
    send(id, SDL_EVENT_WINDOW_FOCUS_GAINED);
    CHECK(!SDL_CursorVisible());
}

static void test_wait() {
    // A continuously readable source can trigger at most one early wake
    // before the scheduled guest tick. Waiting must leave the event intact.
    int ready = eventfd(1, EFD_CLOEXEC | EFD_NONBLOCK);
    CHECK(ready >= 0);
    CHECK(!stain_display_wait(ready));
    CHECK(stain_display_wait(ready));
    // A busy looper must not hide a newly ready frame until the next tick.
    // Keep both sources readable and verify neither can cause a spin. Retry
    // if the test itself was descheduled across the 1 ms tick boundary.
    int frame = eventfd(1, EFD_CLOEXEC | EFD_NONBLOCK);
    CHECK(frame >= 0);
    int early_frames = 0;
    for (int i = 0; i < 4; ++i) {
        CHECK(!stain_display_wait(ready, frame));
        if (!stain_display_wait(ready, frame)) {
            ++early_frames;
            CHECK(stain_display_wait(ready, frame));
        }
    }
    CHECK(early_frames > 0);
    CHECK(!stain_display_wait(ready, ready));
    CHECK(stain_display_wait(ready, ready));
    eventfd_t value;
    CHECK(eventfd_read(frame, &value) == 0 && value == 1);
    close(frame);
    CHECK(eventfd_read(ready, &value) == 0 && value == 1);
    close(ready);

    int pipe_fds[2];
    CHECK(pipe(pipe_fds) == 0);
    close(pipe_fds[1]);
    CHECK(!stain_display_wait(pipe_fds[0]));
    CHECK(stain_display_wait(pipe_fds[0]));
    close(pipe_fds[0]);

    static int delivered;
    stain_on_event([](const SDL_Event& e) {
        if (e.type == SDL_EVENT_USER) ++delivered;
    });
    std::thread([] {
        SDL_Event e{.type = SDL_EVENT_USER};
        CHECK(SDL_PushEvent(&e));
    }).join();
    CHECK(!stain_display_wait(-1) && !delivered);
    CHECK(stain_pump() && delivered == 1);
    CHECK(stain_display_wait(-1));
    stain_on_event(nullptr);
}

static void test_decorations() {
    auto env = SDL_GetEnvironment();
    constexpr auto allow = SDL_HINT_VIDEO_WAYLAND_ALLOW_LIBDECOR;
    constexpr auto prefer = SDL_HINT_VIDEO_WAYLAND_PREFER_LIBDECOR;
    SDL_UnsetEnvironmentVariable(env, allow);
    SDL_UnsetEnvironmentVariable(env, prefer);
    auto check = [&](const char* desktop, bool expected) {
        CHECK(SDL_SetEnvironmentVariable(env, "XDG_CURRENT_DESKTOP", desktop, true));
        SDL_ResetHint(allow);
        CHECK(stain_display(nullptr, nullptr));
        CHECK(SDL_GetHintBoolean(allow, true) == expected);
        stain_display_close();
    };
    check("GNOME", true);
    check("other:hyprland:session", false);
    CHECK(SDL_SetEnvironmentVariable(env, prefer, "1", true));
    check("Hyprland", true);
    SDL_UnsetEnvironmentVariable(env, prefer);
    CHECK(SDL_SetEnvironmentVariable(env, allow, "1", true));
    check("Hyprland", true);
}

// Simulate a driver that still reports the last swapped buffer during a
// resize. The SDL callback below is the only point at which we query EGL.
static void test_cached_egl_size() {
    int w, h;
    stain_display_pixels(&w, &h);
    stain::Extent target{uint32_t(w), uint32_t(h)};
    int window, other;
    stain::EglWindow egl;
    egl.created(&window);
    egl.created(EGL_NO_SURFACE); // Failed creation must not forget the window.
    EGLint width = 637, height = 496;
    CHECK(!egl.resolve(EGL_FALSE, &window, EGL_WIDTH, &width, target) && width == 637);
    CHECK(egl.resolve(EGL_TRUE, &other, EGL_WIDTH, &width, target) && width == 637);
    CHECK(egl.resolve(EGL_TRUE, &window, EGL_CONFIG_ID, &width, target) && width == 637);
    egl.destroyed(&other);
    CHECK(egl.resolve(EGL_TRUE, &window, EGL_WIDTH, &width, target));
    CHECK(egl.resolve(EGL_TRUE, &window, EGL_HEIGHT, &height, target));
    CHECK(width == 1100 && height == 716);
    egl.destroyed(&window);
    width = 17;
    CHECK(egl.resolve(EGL_TRUE, &window, EGL_WIDTH, &width, target) && width == 17);
    egl.created(&window);
    egl.clear(); // eglTerminate implicitly destroys the window.
    CHECK(egl.resolve(EGL_TRUE, &window, EGL_WIDTH, &width, target) && width == 17);
}

// Re-entering SDL during a focus callback can change the window size even
// after the first event in a batch. The next input needs the new geometry.
static void test_resize_during_focus() {
    CHECK(SDL_SetEnvironmentVariable(SDL_GetEnvironment(), "STAIN_RENDER_SCALE", "73", true));
    int w = 637, h = 496;
    CHECK(stain_display(&w, &h) && stain_pump());
    CHECK(stain_render_percent() == 100 && stain_window_size().dp_per_pixel == 1.f);
    CHECK(w == 637 && h == 496); // No Wayland viewport on the dummy driver.
    auto before = stain_display_revision();
    CHECK(!(before & 1));
    int count;
    auto windows = SDL_GetWindows(&count);
    CHECK(windows && count == 1);
    auto main_id = SDL_GetWindowID(windows[0]);
    SDL_free(windows);
    static int resizes, pointers;
    stain_on_event([](const SDL_Event& e) {
        if (e.type == SDL_EVENT_WINDOW_FOCUS_GAINED) {
            auto main = SDL_GetWindowFromID(e.window.windowID);
            CHECK(SDL_SetWindowSize(main, 1100, 716));
            CHECK(SDL_SyncWindow(main));
        }
        if (e.type == SDL_EVENT_WINDOW_PIXEL_SIZE_CHANGED) {
            CHECK(stain_display_revision() & 1);
            test_cached_egl_size();
            ++resizes;
        }
        if (e.type == SDL_EVENT_MOUSE_MOTION || e.type == SDL_EVENT_FINGER_MOTION ||
            e.type == SDL_EVENT_MOUSE_WHEEL || e.type == SDL_EVENT_MOUSE_BUTTON_DOWN) {
            auto size = stain_window_size();
            CHECK(size.pixel_width == 1100 && size.pixel_height == 716);
            CHECK(size.scale_x == 1 && size.scale_y == 1 && resizes == 1);
            ++pointers;
        }
    });
    SDL_Event e{};
    e.type = SDL_EVENT_WINDOW_FOCUS_GAINED;
    e.window.windowID = main_id;
    CHECK(SDL_PushEvent(&e));
    e.type = SDL_EVENT_MOUSE_MOTION;
    CHECK(SDL_PushEvent(&e));
    e.motion.windowID = UINT32_MAX;
    for (auto type : {SDL_EVENT_MOUSE_MOTION, SDL_EVENT_MOUSE_WHEEL, SDL_EVENT_MOUSE_BUTTON_DOWN}) {
        e.type = type;
        CHECK(SDL_PushEvent(&e));
    }
    e.type = SDL_EVENT_FINGER_MOTION;
    e.tfinger.windowID = UINT32_MAX;
    CHECK(SDL_PushEvent(&e));
    CHECK(stain_pump() && stain_pump());
    CHECK(resizes == 1 && pointers == 1);
    CHECK(stain_display_revision() == before + 2);
    stain_display_output_pixels(&w, &h);
    CHECK(w == 1100 && h == 716);
    stain_display_close();
    stain_display_output_pixels(&w, &h);
    CHECK(w == 0 && h == 0 && stain_window_size().pixel_width == 0);
    SDL_UnsetEnvironmentVariable(SDL_GetEnvironment(), "STAIN_RENDER_SCALE");
}

int main(int argc, char** argv) {
    test_idle_viewport();
    test_extents();
    test_present_count();
    test_buffer_meter();
    // The default test never opens a desktop window. Opt in on a private
    // Xvfb/Wayland display with --egl and/or --vulkan for real driver tests.
    if (argc == 1) {
        setenv("SDL_VIDEO_DRIVER", "dummy", 1);
        test_decorations();
        test_resize_during_focus();
    }
    int x = 640, y = 360;
    void* window = stain_display(&x, &y);
    CHECK(window && x > 0 && y > 0);
    int n = 0;
    SDL_Window** windows = SDL_GetWindows(&n);
    CHECK(windows && n == 1);
    auto main_id = SDL_GetWindowID(windows[0]);
    auto mode = SDL_GetCurrentDisplayMode(SDL_GetDisplayForWindow(windows[0]));
    CHECK(stain_display_refresh_rate() == (mode ? mode->refresh_rate : 0));
    SDL_free(windows);
    CHECK(stain_display(nullptr, nullptr) == window);
    auto from = lookup<void* (*)(void*, void*)>("ANativeWindow_fromSurface");
    CHECK(from(nullptr, &x) == window && !from(nullptr, nullptr));
    auto width = lookup<int (*)(void*)>("ANativeWindow_getWidth");
    auto height = lookup<int (*)(void*)>("ANativeWindow_getHeight");
    CHECK(width(window) == x && height(window) == y);
    auto geometry = lookup<int (*)(void*, int, int, int)>("ANativeWindow_setBuffersGeometry");
    CHECK(geometry(window, 0, y, 1) < 0);
    CHECK(!geometry(window, x, y, 1));
    CHECK(!stain_graphics("ANativeWindow_unknown") && !stain_graphics("unknown"));
    CHECK(!stain_graphics("glob") && !stain_graphics("glUnknown"));
    CHECK(stain_pump());
    if (argc == 1) test_wait();
    int expected_scale = 0;
    for (int i = 1; i < argc; ++i) {
        if (!std::strcmp(argv[i], "--egl")) test_egl(window, SDL_GetWindowFromID(main_id));
        else if (!std::strcmp(argv[i], "--vulkan")) test_vulkan(window);
        else if (!std::strcmp(argv[i], "--expect-scale") && i + 1 < argc) {
            expected_scale = std::atoi(argv[++i]);
            CHECK(expected_scale >= 50 && expected_scale <= 100);
        }
        else return 2;
    }
    static int resizes;
    static bool popup_event;
    stain_on_event([](const SDL_Event& e) {
        if (e.type >= SDL_EVENT_WINDOW_FIRST && e.type <= SDL_EVENT_WINDOW_LAST &&
            e.window.windowID == UINT32_MAX) popup_event = true;
        if (e.type == SDL_EVENT_WINDOW_PIXEL_SIZE_CHANGED) {
            int w, h;
            stain_display_pixels(&w, &h);
            CHECK(w > 0 && h > 0 && w == e.window.data1 && h == e.window.data2);
            ++resizes;
        }
    });
    SDL_Event event{};
    event.window.windowID = UINT32_MAX;
    event.window.data1 = 321;
    event.window.data2 = 123;
    for (auto type : {SDL_EVENT_WINDOW_PIXEL_SIZE_CHANGED, SDL_EVENT_WINDOW_FOCUS_LOST,
                      SDL_EVENT_WINDOW_CLOSE_REQUESTED}) {
        event.type = type;
        CHECK(SDL_PushEvent(&event));
    }
    CHECK(stain_pump() && !popup_event && width(window) == x && height(window) == y);
    event.type = SDL_EVENT_WINDOW_PIXEL_SIZE_CHANGED;
    event.window.windowID = main_id;
    CHECK(SDL_PushEvent(&event));
    CHECK(stain_pump() && !resizes); // stale queued pixel dimensions
    auto swapchain = create_test_chain(x, y);
    auto main = SDL_GetWindowFromID(main_id);
    int tile_w, tile_h;
    CHECK(main && SDL_GetWindowSize(main, &tile_w, &tile_h));
    CHECK(main && SDL_SetWindowSize(main, 744, 417));
    CHECK(SDL_SyncWindow(main));
    SDL_PumpEvents();
    SDL_FlushEvent(SDL_EVENT_WINDOW_PIXEL_SIZE_CHANGED);
    event.type = SDL_EVENT_WINDOW_DISPLAY_CHANGED;
    CHECK(SDL_PushEvent(&event));
    CHECK(stain_pump() && resizes == 1);
    int native_w, native_h, output_w, output_h, logical_w, logical_h;
    CHECK(SDL_GetWindowSizeInPixels(main, &native_w, &native_h));
    CHECK(SDL_GetWindowSize(main, &logical_w, &logical_h));
    stain_display_output_pixels(&output_w, &output_h);
    CHECK(output_w == native_w && output_h == native_h);
    auto size = stain_window_size();
    int w = size.pixel_width, h = size.pixel_height;
    CHECK(w > 0 && h > 0 && w <= native_w && h <= native_h);
    if (expected_scale) {
        CHECK(stain_render_percent() == expected_scale && size.dp_per_pixel == 100.f / expected_scale);
        CHECK(w == (native_w * expected_scale + 50) / 100);
        CHECK(h == (native_h * expected_scale + 50) / 100);
        using Config = stain::android::Configuration;
        auto config = Config::create();
        CHECK(Config::density(config) == (160 * expected_scale + 50) / 100);
        CHECK(Config::width(config) == (w * 100 + expected_scale / 2) / expected_scale);
        CHECK(Config::height(config) == (h * 100 + expected_scale / 2) / expected_scale);
        Config::destroy(config);
    }
    CHECK(size.scale_x == float(w) / logical_w && size.scale_y == float(h) / logical_h);
    CHECK(width(window) == w && height(window) == h && (w != x || h != y));
    CHECK(stain_pump() && resizes == 1);
    test_swapchain(swapchain, true);
    // Move back to the tile and then float again at the same size. The old
    // swapchain can survive both transitions while the client is idle.
    auto configure = [&](int logical_w, int logical_h) {
        CHECK(SDL_SetWindowSize(main, logical_w, logical_h));
        CHECK(SDL_SyncWindow(main) && stain_pump());
    };
    configure(tile_w, tile_h);
    CHECK(width(window) == x && height(window) == y);
    test_swapchain(swapchain, false);
    configure(744, 417);
    CHECK(width(window) == w && height(window) == h);
    test_swapchain(swapchain, true);
    // A background render thread can query the extent, pause across a burst
    // of configure events and only then create the old-size swapchain.
    event.type = SDL_EVENT_WINDOW_FOCUS_LOST;
    CHECK(SDL_PushEvent(&event) && stain_pump());
    CHECK(SDL_SetWindowSize(main, 643, 399));
    CHECK(SDL_SetWindowSize(main, 988, 515));
    CHECK(SDL_SetWindowSize(main, 1100, 716));
    CHECK(SDL_SyncWindow(main) && stain_pump());
    CHECK(width(window) != w && height(window) != h);
    test_swapchain(create_test_chain(w, h), true);
    // Intentional lower-resolution replacements must not cause an endless
    // recreate loop when the target window has not changed.
    for (int i = 0; i < 3; ++i)
        test_swapchain(create_test_chain(320, 180), false);
    test_swapchain(create_test_chain(width(window), height(window)), false);
    if (argc == 1) test_stale_replacements(main);
    test_cursor(main_id);
    event.type = SDL_EVENT_QUIT;
    CHECK(SDL_PushEvent(&event));
    CHECK(!stain_pump());
    CHECK(SDL_CursorVisible());
    stain_display_close();
    CHECK(stain_display_refresh_rate() == 0);
    CHECK(!stain_pump());
    std::puts("display tests passed");
}
