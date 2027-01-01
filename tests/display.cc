#include "configuration.h"
#include "display.h"
#include "extent.h"
#include "framerate.h"
#include "join.h"
#include "platform.h"
#include "profile.h"
#include "viewport.h"

#include <EGL/egl.h>
#include <EGL/eglext.h>
#include <GLES2/gl2.h>
#include <SDL3/SDL.h>
#include <SDL3/SDL_vulkan.h>

#include <algorithm>
#include <atomic>
#include <barrier>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <latch>
#include <string>
#include <sys/eventfd.h>
#include <sys/wait.h>
#include <thread>
#include <unistd.h>
#include <vector>

#define CHECK(condition) do { if (!(condition)) { \
    std::fprintf(stderr, "display:%d: %s failed\n", __LINE__, #condition); \
    std::exit(1); \
} } while (false)

static int frames;
void stain_present() { ++frames; }
unsigned long long stain_frames() { return frames; }

// Exercise the queue result handling in the default, GPU-free test.
static int queue_result;
static void (*during_present)(const void*);
extern "C" int vkQueuePresentKHR(void*, const void* info) {
    if (during_present) during_present(info);
    return queue_result;
}
static int create_result;
extern "C" int vkCreateSwapchainKHR(void*, const void*, const VkAllocationCallbacks*, uint64_t* out) {
    if (create_result) return create_result;
    static uint64_t next = 7;
    *out = next++;
    return 0;
}

struct TestAcquireInfo {
    uint32_t type;
    const void* next;
    uint64_t chain, timeout, semaphore, fence;
    uint32_t mask;
};
static constexpr int suboptimal = 1000001003, out_of_date = -1000001004;
static uint32_t next_image;
static int acquire_result;
extern "C" int vkAcquireNextImageKHR(void* device, uint64_t chain, uint64_t timeout,
                                     uint64_t semaphore, uint64_t fence, uint32_t* index) {
    CHECK(device == &frames && chain && timeout == UINT64_MAX && semaphore == 19 && fence == 5);
    if (acquire_result == 0 || acquire_result == suboptimal) *index = next_image;
    return acquire_result;
}
extern "C" int vkAcquireNextImage2KHR(void* device, const void* info, uint32_t* index) {
    auto p = static_cast<const TestAcquireInfo*>(info);
    CHECK(p->mask == 1);
    return vkAcquireNextImageKHR(device, p->chain, p->timeout, p->semaphore, p->fence, index);
}
extern "C" int vkQueueSubmit(void* queue, uint32_t count, const void* info, uint64_t fence) {
    CHECK(queue == &frames && count == 3 && info == &queue_result && fence == UINT64_MAX);
    return -4; // VK_ERROR_DEVICE_LOST
}
extern "C" int vkQueueSubmit2(void* queue, uint32_t count, const void* info, uint64_t fence) {
    CHECK(queue == &frames && count == 0 && !info && fence == 11);
    return 0;
}

static const uint64_t fences[]{7, UINT64_MAX};
static uint64_t expected_timeout;
extern "C" int vkWaitForFences(void* device, uint32_t count, const uint64_t* handles,
                                uint32_t all, uint64_t timeout) {
    CHECK(device == &frames && count == 2 && handles == fences);
    CHECK(timeout == expected_timeout && all == (timeout == UINT64_MAX));
    return queue_result;
}
extern "C" int vkQueueWaitIdle(void* queue) {
    CHECK(queue == &queue_result);
    return -4;
}
extern "C" int vkDeviceWaitIdle(void* device) {
    CHECK(device == &frames);
    return 0;
}
extern "C" int vkWaitSemaphores(void* device, const void* info, uint64_t timeout) {
    CHECK(device == &frames && info == fences && timeout == expected_timeout);
    return queue_result;
}
extern "C" int vkCreateGraphicsPipelines(void* device, uint64_t cache, uint32_t count, const void* infos,
                                          const VkAllocationCallbacks* alloc, uint64_t* pipelines) {
    CHECK(device == &frames && cache == UINT64_MAX && count == 2 && infos == &next_image);
    CHECK(alloc == reinterpret_cast<const VkAllocationCallbacks*>(fences));
    pipelines[0] = UINT64_MAX;
    pipelines[1] = 7;
    return 0;
}

template<typename T> T lookup(const char* name) {
    void* p = stain_graphics(name);
    CHECK(p);
    return reinterpret_cast<T>(p);
}

static void test_profile_dispatch() {
    // Resolve before and after profiling starts. The instrumented calls must
    // preserve all handles, the image index and the driver's result.
    auto& active = stain::profile::detail::active;
    bool previous = active.exchange(false);
    auto native_submit = lookup<decltype(&vkQueueSubmit)>("vkQueueSubmit");
    auto native_wait = lookup<decltype(&vkWaitForFences)>("vkWaitForFences");
    auto native_queue_idle = lookup<decltype(&vkQueueWaitIdle)>("vkQueueWaitIdle");
    auto native_device_idle = lookup<decltype(&vkDeviceWaitIdle)>("vkDeviceWaitIdle");
    auto native_pipelines = lookup<decltype(&vkCreateGraphicsPipelines)>("vkCreateGraphicsPipelines");
    auto native_semaphores = stain_graphics("vkWaitSemaphores");
    auto native_khr = stain_graphics("vkWaitSemaphoresKHR");
    char dir[] = "/tmp/stain-dispatch-XXXXXX";
    CHECK(mkdtemp(dir));
    auto path = std::string(dir) + "/trace.jsonl";
    CHECK(!setenv("STAIN_TRACE_FILE", path.c_str(), 1));
    stain::profile::start("1");
    unsetenv("STAIN_TRACE_FILE");
    std::ifstream trace(path);
    CHECK(trace && !unlink(path.c_str()) && !rmdir(dir));
    auto wait = lookup<decltype(&vkWaitForFences)>("vkWaitForFences");
    CHECK(wait != native_wait);
    auto queue_idle = lookup<decltype(&vkQueueWaitIdle)>("vkQueueWaitIdle");
    auto device_idle = lookup<decltype(&vkDeviceWaitIdle)>("vkDeviceWaitIdle");
    auto pipelines = lookup<decltype(&vkCreateGraphicsPipelines)>("vkCreateGraphicsPipelines");
    auto semaphores = lookup<decltype(&vkWaitSemaphores)>("vkWaitSemaphores");
    CHECK(queue_idle != native_queue_idle && device_idle != native_device_idle);
    CHECK(pipelines != native_pipelines && reinterpret_cast<void*>(semaphores) != native_semaphores);
    CHECK(stain_graphics("vkWaitSemaphoresKHR") == native_khr);
    CHECK(queue_idle(&queue_result) == -4 && device_idle(&frames) == 0);
    uint64_t handles[2]{};
    auto allocator = reinterpret_cast<const VkAllocationCallbacks*>(fences);
    CHECK(pipelines(&frames, UINT64_MAX, 2, &next_image, allocator, handles) == 0);
    CHECK(handles[0] == UINT64_MAX && handles[1] == 7);
    for (int status : {2, -4, 0}) { // VK_TIMEOUT, VK_ERROR_DEVICE_LOST, VK_SUCCESS
        queue_result = status;
        for (auto timeout : {UINT64_C(0), UINT64_C(1) << 32, UINT64_MAX}) {
            expected_timeout = timeout;
            CHECK(wait(&frames, 2, fences, timeout == UINT64_MAX, timeout) == status);
            CHECK(semaphores(&frames, fences, timeout) == status);
        }
    }
    auto acquire = lookup<decltype(&vkAcquireNextImageKHR)>("vkAcquireNextImageKHR");
    auto submit = lookup<decltype(&vkQueueSubmit)>("vkQueueSubmit");
    CHECK(submit != native_submit);
    uint32_t index = 0;
    next_image = 2;
    CHECK(acquire(&frames, 7, UINT64_MAX, 19, 5, &index) == 0 && index == 2);
    CHECK(submit(&frames, 3, &queue_result, UINT64_MAX) == -4);
    CHECK(lookup<decltype(&vkQueueSubmit2)>("vkQueueSubmit2")(&frames, 0, nullptr, 11) == 0);
    CHECK(stain::profile::cut(true));
    stain::profile::publish({});
    std::string row;
    CHECK(std::getline(trace, row));
    // Three of the nine calls to each wait only polled with zero timeout.
    CHECK(row.find("\"fence_wait\":{\"count\":6,") != row.npos);
    CHECK(row.find("\"semaphore_wait\":{\"count\":6,") != row.npos);
    CHECK(row.find("\"queue_idle\":{\"count\":1,") != row.npos);
    CHECK(row.find("\"device_idle\":{\"count\":1,") != row.npos);
    CHECK(row.find("\"graphics_pipelines\":{\"count\":1,") != row.npos);
    CHECK(row.find("\"acquire_image\":{\"count\":1,") != row.npos);
    CHECK(row.find("\"submit\":{\"count\":2,") != row.npos);
    CHECK(row.find("\"vk_swapchain_present_mode\":null") != row.npos);
    CHECK(row.find("\"vk_swapchain_min_images\":null") != row.npos);
    // VkSwapchainCreateInfoKHR on the 64-bit ABI. Record only successful
    // requests, and freeze each pair at the cut even if a replacement follows.
    auto create = lookup<decltype(&vkCreateSwapchainKHR)>("vkCreateSwapchainKHR");
    alignas(8) uint32_t info[26]{1000001000};
    info[11] = 640;
    info[12] = 360;
    uint64_t chain{};
    auto request = [&](uint32_t minimum, uint32_t mode, int result) {
        create_result = result;
        info[8] = minimum;
        info[22] = mode;
        CHECK(create(nullptr, info, nullptr, &chain) == result);
        CHECK(info[8] == minimum && info[22] == mode);
        create_result = 0;
    };
    auto check = [&](uint32_t minimum, uint32_t mode) {
        stain::profile::publish({});
        CHECK(std::getline(trace, row));
        CHECK(row.find("\"vk_swapchain_present_mode\":" + std::to_string(mode) + ",") != row.npos);
        CHECK(row.find("\"vk_swapchain_min_images\":" + std::to_string(minimum) + ",") != row.npos);
    };
    request(3, 0, 0);
    request(4, 2, -2); // VK_ERROR_OUT_OF_DEVICE_MEMORY
    CHECK(stain::profile::cut(true));
    request(2, 1, 0);
    check(3, 0);
    CHECK(stain::profile::cut(true));
    check(2, 1);
    CHECK(stain::profile::cut(true));
    check(2, 1);
    active = previous;
}

static void test_idle_viewport() {
    stain::VulkanResize resize;
    const auto line = [](const auto& field) {
        return reinterpret_cast<uintptr_t>(&field) / stain::display_cache_alignment;
    };
    CHECK(line(resize.deadline) != line(resize.driver));
    CHECK(line(resize.deadline) != line(resize.presented));
    CHECK(line(resize.deadline) != line(resize.overlap));
    int commits = 0;
    auto commit = [&] { ++commits; };
    resize.open();
    resize.resized(0);
    resize.poll(50, commit);
    CHECK(!commits); // No frame yet.
    CHECK(resize.present([] { return 0; }) == 0);
    resize.resized(60);
    resize.resized(100);
    CHECK(!resize.due(149) && resize.due(150));
    resize.poll(149, commit);
    CHECK(!commits);
    resize.poll(150, commit);
    CHECK(!resize.due(160));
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
    // A failed EGL probe leaves the last Vulkan buffer available. SDL
    // must neither wait for the driver nor commit during its setup.
    std::latch creating(1), finish(1);
    std::thread probe([&] {
        CHECK(!resize.create_egl([&] {
            creating.count_down();
            finish.wait();
            return EGL_NO_SURFACE;
        }));
    });
    creating.wait();
    resize.poll(1050, commit);
    CHECK(commits == 4);
    finish.count_down();
    probe.join();
    resize.poll(1100, commit);
    CHECK(commits == 5);
    // An EGL window suppresses idle commits until Vulkan presents again.
    int window;
    resize.resized(1200);
    CHECK(resize.create_egl([&]() -> EGLSurface { return &window; }) == &window);
    resize.poll(1250, commit);
    CHECK(commits == 5);
    CHECK(resize.present([] { return -4; }) == -4);
    resize.resized(1300);
    resize.poll(1350, commit);
    CHECK(commits == 5);
    CHECK(resize.present([] { return 0; }) == 0);
    resize.resized(1400);
    resize.poll(1450, commit);
    CHECK(commits == 6);

    // A continuous drag has no 50 ms quiet period. The idle client still
    // needs the latest viewport within 100 ms. An active renderer owns it.
    enum class Renderer { Idle, Before, After };
    for (auto mode : {Renderer::Idle, Renderer::Before, Renderer::After}) {
        stain::VulkanResize drag;
        drag.open();
        auto present = [&] { CHECK(!drag.present([] { return 0; })); };
        present();
        int pending = -1, last = -1;
        for (int ms = 0; ms <= 2100; ++ms) {
            const bool frame = ms % 16 == 0;
            if (frame && mode == Renderer::Before) present();
            if (frame && ms < 2000) {
                drag.resized(ms);
                if (pending < 0) pending = ms;
            }
            if (ms < 100) CHECK(!drag.due(ms));
            if (ms == 100) CHECK(drag.due(ms)); // Burst limit precedes quiet deadline.
            drag.poll(ms, [&] {
                CHECK(mode == Renderer::Idle && pending >= 0);
                if (last < 0) CHECK(ms == 100);
                last = ms;
                pending = -1;
            });
            if (frame && mode == Renderer::After) present();
            if (mode == Renderer::Idle && pending >= 0) CHECK(ms - pending < 100);
        }
        // The burst limit can win before the final 50 ms quiet deadline.
        if (mode == Renderer::Idle) CHECK(last >= 2000 && last <= 1984 + 50);
    }
}

static void test_extents() {
    using stain::fixed_resolution;
    CHECK((fixed_resolution("320x180") == stain::Extent{320, 180}));
    CHECK((fixed_resolution("7680x4320") == stain::Extent{7680, 4320}));
    CHECK((fixed_resolution("321x4320") == stain::Extent{321, 4320}));
    CHECK((fixed_resolution("5120x721") == stain::Extent{5120, 721}));
    for (auto value : {"", "native", "logical", "319x720", "1280x179", "7681x180",
                       "320x4321", "0320x180", "320x0180", "+320x180", "320x+180",
                       "320X180", " 320x180", "320x180 ", "320x180px", "320xx180",
                       "320x", "320x180x2", "4294967616x180", "320x4294967476"})
        CHECK(fixed_resolution(value) == stain::Extent{});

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

static void test_deferred_acquire() {
    auto acquire = lookup<decltype(&vkAcquireNextImageKHR)>("vkAcquireNextImageKHR");
    auto acquire2 = lookup<decltype(&vkAcquireNextImage2KHR)>("vkAcquireNextImage2KHR");
    auto present = lookup<decltype(&vkQueuePresentKHR)>("vkQueuePresentKHR");
    uint64_t chain = create_test_chain(640, 360);
    auto get = [&](uint32_t image, int status, bool second = false) {
        next_image = image;
        acquire_result = status;
        uint32_t index = UINT32_MAX;
        TestAcquireInfo info{1000060010, nullptr, chain, UINT64_MAX, 19, 5, 1};
        int result = second ? acquire2(&frames, &info, &index)
                            : acquire(&frames, chain, UINT64_MAX, 19, 5, &index);
        CHECK(result == (status == suboptimal ? 0 : status));
        CHECK(index == (result ? UINT32_MAX : image));
    };
    uint32_t image = 1;
    TestPresentInfo p{1000001001, nullptr, 0, nullptr, 1, &chain, &image, nullptr};
    queue_result = 0;
    for (int status : {1, 2, -4, out_of_date}) {
        get(1, status);
        get(1, status, true);
        CHECK(!present(nullptr, &p));
    }
    get(2, suboptimal);
    get(1, 0, true);
    CHECK(!present(nullptr, &p)); // different image in the same chain
    get(0, suboptimal, true);
    get(0, 2); // timeout leaves both outstanding images intact
    uint64_t chains[]{chain + 1, chain};
    uint32_t indices[]{0, 0};
    int results[]{0, 0};
    TestPresentInfo batch{1000001001, nullptr, 0, nullptr, 1, chains, indices, results};
    CHECK(!present(nullptr, &batch)); // unrelated swapchain
    batch.count = 2;
    during_present = [](const void* raw) {
        auto p = static_cast<const TestPresentInfo*>(raw);
        CHECK(!p->results[0] && !p->results[1]); // no hint before WSI consumes waits
    };
    CHECK(present(nullptr, &batch) == suboptimal && !results[0] && results[1] == suboptimal);
    during_present = nullptr;
    image = 2;
    CHECK(!present(nullptr, &p)); // coalesced with image 0
    chain = create_test_chain(640, 360);
    for (int i = 0; i < 74; ++i) {
        get(image, suboptimal, i % 2);
        CHECK(!present(nullptr, &p)); // same-size replacement must not loop
    }
    chain = create_test_chain(800, 600);
    get(image, suboptimal);
    int before = frames;
    queue_result = out_of_date;
    CHECK(present(nullptr, &p) == out_of_date && frames == before);
    queue_result = 0;
    CHECK(!present(nullptr, &p));
    get(image, suboptimal, true);
    queue_result = -1; // out of host memory leaves the image acquired
    CHECK(present(nullptr, &p) == -1);
    queue_result = 0;
    CHECK(present(nullptr, &p) == suboptimal && !present(nullptr, &p));
    chain = create_test_chain(980, 610);
    get(image, suboptimal);
    uint64_t old = chain;
    chain = create_test_chain(980, 610);
    CHECK(!present(nullptr, &p));
    p.swaps = &old;
    CHECK(!present(nullptr, &p)); // obsolete notice retired on replacement
    p.swaps = &chain;
    get(image, suboptimal);
    get(image, 0); // released and reacquired without presentation
    CHECK(!present(nullptr, &p));
    get(image, suboptimal);
    int failed = out_of_date;
    p.results = &failed;
    queue_result = suboptimal;
    CHECK(present(nullptr, &p) == suboptimal && failed == out_of_date);
    queue_result = 0;
    p.results = nullptr;
    CHECK(!present(nullptr, &p));
    // A replacement may be created while the driver still owns the call.
    // Never block it or publish its predecessor's pending notice afterward.
    get(image, suboptimal);
    during_present = [](const void*) { create_test_chain(980, 610); };
    CHECK(!present(nullptr, &p));
    during_present = nullptr;
}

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
    result = out_of_date;
    queue_result = suboptimal;
    CHECK(present(nullptr, &info) == suboptimal && result == out_of_date);
    result = 0; // A failed image must not consume the pending resize.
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
    stain_meter_present = [](unsigned version, unsigned w, unsigned h, StainPresenter api) {
        CHECK(api == StainPresenter::Vulkan);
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
    auto acquire = lookup<decltype(&vkAcquireNextImageKHR)>("vkAcquireNextImageKHR");
    auto present = lookup<decltype(&vkQueuePresentKHR)>("vkQueuePresentKHR");
    uint32_t image;
    TestPresentInfo info{1000001001, nullptr, 0, nullptr, 1, &active, &image, nullptr};
    queue_result = 0;
    acquire_result = suboptimal;
    CHECK(!acquire(&frames, active, UINT64_MAX, 19, 5, &image));
    resize(744, 417);
    CHECK(present(nullptr, &info) == suboptimal);
    test_swapchain(active, false); // A resize and an acquire share one hint.
    resize(w, h);
    CHECK(!acquire(&frames, active, UINT64_MAX, 19, 5, &image));
    CHECK(present(nullptr, &info) == suboptimal); // A real size change re-arms it.
    // A resize can occur between acquiring two images. The first present
    // already requests a rebuild before the degraded image is presented.
    next_image = 0;
    acquire_result = 0;
    CHECK(!acquire(&frames, active, UINT64_MAX, 19, 5, &image));
    resize(744, 417);
    next_image = 1;
    acquire_result = suboptimal;
    uint32_t delayed;
    CHECK(!acquire(&frames, active, UINT64_MAX, 19, 5, &delayed));
    CHECK(present(nullptr, &info) == suboptimal);
    image = delayed;
    CHECK(!present(nullptr, &info));
    resize(w, h);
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

    // Race the presenter against each SDL resize. A present during publication
    // must not trigger a second hint for the same transition. The last present
    // always runs after the resize completes.
    resize(960, 540);
    active = create_test_chain(960, 540);
    constexpr int moves = 128;
    std::barrier phase(2);
    std::thread renderer([&] {
        for (int i = 0; i < moves; ++i) {
            int hints = 0;
            auto draw = [&] {
                int result = present(nullptr, &info);
                CHECK(!result || result == suboptimal);
                hints += result == suboptimal;
            };
            phase.arrive_and_wait();
            for (int j = 0; j < 2048; ++j) draw();
            phase.arrive_and_wait();
            draw();
            CHECK(hints == 1);
        }
    });
    for (int i = 0; i < moves; ++i) {
        phase.arrive_and_wait();
        resize(i % 2 ? 637 : 1100, i % 2 ? 496 : 716);
        phase.arrive_and_wait();
    }
    renderer.join();

    // A driver may return SUBOPTIMAL on every present, even after a
    // same-size rebuild. Exercise the single-chain result with and without
    // a per-swapchain result, including a degraded acquire on later frames.
    resize(3024, 1964);
    active = create_test_chain(3024, 1964);
    queue_result = suboptimal;
    int status;
    for (int i = 0; i < 32; ++i) {
        acquire_result = i ? suboptimal : 0;
        CHECK(!acquire(&frames, active, UINT64_MAX, 19, 5, &image));
        status = suboptimal;
        info.results = i % 2 ? nullptr : &status;
        int expected = i ? 0 : suboptimal;
        CHECK(present(nullptr, &info) == expected);
        CHECK(!info.results || status == expected);
        if (!i) active = create_test_chain(3024, 1964);
    }
    // A new target gets a fresh hint and one retry for a stale request.
    // Alternating smaller replacements must not re-arm a consumed hint.
    resize(3456, 2234);
    queue_result = acquire_result = 0;
    CHECK(!acquire(&frames, active, UINT64_MAX, 19, 5, &image));
    CHECK(present(nullptr, &info) == suboptimal);
    queue_result = acquire_result = suboptimal;
    CHECK(!acquire(&frames, active, UINT64_MAX, 19, 5, &image));
    CHECK(!present(nullptr, &info));
    active = create_test_chain(3024, 1964);
    CHECK(!acquire(&frames, active, UINT64_MAX, 19, 5, &image));
    CHECK(present(nullptr, &info) == suboptimal);
    for (int i = 0; i < 8; ++i) {
        active = i % 2 ? create_test_chain(3024, 1964) : create_test_chain(1728, 1117);
        queue_result = i % 2 ? suboptimal : 0;
        CHECK(!acquire(&frames, active, UINT64_MAX, 19, 5, &image));
        CHECK(!present(nullptr, &info));
    }
    // Never turn errors, unrelated chains or ambiguous batches into success.
    for (int error : {out_of_date, -4, -1, -2}) {
        queue_result = error;
        CHECK(present(nullptr, &info) == error);
    }
    queue_result = suboptimal;
    uint64_t chains[]{active, active + 1};
    uint32_t indices[]{image, 0};
    TestPresentInfo batch{1000001001, nullptr, 0, nullptr, 2, chains, indices, nullptr};
    CHECK(present(nullptr, &batch) == suboptimal);
    batch.count = 1;
    batch.swaps = &chains[1];
    CHECK(present(nullptr, &batch) == suboptimal);
    queue_result = acquire_result = 0;
}

struct ExpectedLayout {
    int percent = 0;
    int width = 0, height = 0;
    int output_scale = 0;

    StainWindowSize check(SDL_Window* main) const {
        int x, y, output_w, output_h, w, h;
        CHECK(SDL_GetWindowSize(main, &x, &y));
        CHECK(SDL_GetWindowSizeInPixels(main, &output_w, &output_h));
        if (output_scale)
            CHECK(output_w == x * output_scale && output_h == y * output_scale);
        stain_display_logical_size(&w, &h);
        CHECK(w == x && h == y);
        stain_display_output_pixels(&w, &h);
        CHECK(w == output_w && h == output_h);
        stain_display_pixels(&w, &h);
        auto size = stain_window_size();
        CHECK(size.pixel_width == w && size.pixel_height == h);
        CHECK(size.scale_x == float(w) / x && size.scale_y == float(h) / y);
        const int scale = stain_render_percent();
        CHECK(!percent || scale == percent);
        CHECK(size.dp_per_pixel == 100.f / scale);
        CHECK(w == ((width ? width : output_w) * scale + 50) / 100);
        CHECK(h == ((height ? height : output_h) * scale + 50) / 100);
        using Config = stain::android::Configuration;
        auto config = Config::create();
        CHECK(Config::density(config) == (160 * scale + 50) / 100);
        CHECK(Config::width(config) == (w * 100 + scale / 2) / scale);
        CHECK(Config::height(config) == (h * 100 + scale / 2) / scale);
        Config::destroy(config);
        return size;
    }
};

// Deliver input in the same batch as the configure. The first pointer must
// already map to the new logical dimensions, even at a fixed render extent.
static void pump_stretched(SDL_Window* main) {
    int x, y;
    CHECK(SDL_GetWindowSize(main, &x, &y));
    constexpr SDL_MouseID mouse = 1234;
    SDL_Event move{};
    move.type = SDL_EVENT_MOUSE_MOTION;
    move.motion.windowID = SDL_GetWindowID(main);
    move.motion.which = mouse;
    move.motion.x = x * .25f;
    move.motion.y = y * .75f;
    static bool delivered;
    delivered = false;
    stain_on_event([](const SDL_Event& e) {
        CHECK(e.type != SDL_EVENT_WINDOW_PIXEL_SIZE_CHANGED);
        if (e.type != SDL_EVENT_MOUSE_MOTION || e.motion.which != mouse) return;
        auto size = stain_window_size();
        CHECK(std::abs(e.motion.x * size.scale_x - size.pixel_width * .25f) < .001f);
        CHECK(std::abs(e.motion.y * size.scale_y - size.pixel_height * .75f) < .001f);
        delivered = true;
    });
    auto revision = stain_display_revision();
    CHECK(SDL_PushEvent(&move) && stain_pump() && delivered);
    CHECK(stain_display_revision() != revision && !(stain_display_revision() & 1));
    stain_on_event(nullptr);
}

static void test_egl(void* window, SDL_Window* main, const ExpectedLayout& expected) {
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
    auto get = lookup<decltype(&eglGetProcAddress)>("eglGetProcAddress");
    CHECK(reinterpret_cast<decltype(query)>(get("eglQuerySurface")) == query);
    auto bind = lookup<decltype(&eglMakeCurrent)>("eglMakeCurrent");
    CHECK(reinterpret_cast<decltype(bind)>(get("eglMakeCurrent")) == bind);
    auto swap = reinterpret_cast<decltype(&eglSwapBuffers)>(get("eglSwapBuffers"));
    CHECK(swap);
    int before = frames;
    static int samples;
    int previous_samples = samples;
    auto check_size = [&] {
        EGLint w = 0, h = 0;
        CHECK(query(display, surface, EGL_WIDTH, &w));
        CHECK(query(display, surface, EGL_HEIGHT, &h));
        auto size = expected.check(main);
        CHECK(w == size.pixel_width && h == size.pixel_height);
        return size;
    };
    check_size();
    const EGLint version[] = {EGL_CONTEXT_CLIENT_VERSION, 2, EGL_NONE};
    const EGLint offscreen[] = {EGL_SURFACE_TYPE, EGL_PBUFFER_BIT, EGL_RENDERABLE_TYPE,
                                EGL_OPENGL_ES2_BIT, EGL_NONE};
    EGLConfig pbuffer_config;
    CHECK(eglChooseConfig(display, offscreen, &pbuffer_config, 1, &count));
    if (count) {
        const EGLint dimensions[] = {EGL_WIDTH, 17, EGL_HEIGHT, 11, EGL_NONE};
        auto pbuffer = eglCreatePbufferSurface(display, pbuffer_config, dimensions);
        EGLint value;
        CHECK(pbuffer && query(display, pbuffer, EGL_WIDTH, &value) && value == 17);
        CHECK(query(display, pbuffer, EGL_HEIGHT, &value) && value == 11);
        auto offscreen_context = eglCreateContext(display, pbuffer_config, nullptr, version);
        CHECK(offscreen_context && bind(display, pbuffer, pbuffer, offscreen_context));
        CHECK(swap(display, pbuffer) && frames == before);
        CHECK(!stain_meter_present);
        stain_meter_present = [](unsigned, unsigned, unsigned, StainPresenter) { ++samples; };
        CHECK(swap(display, pbuffer) && samples == previous_samples && frames == before);
        stain_meter_present = nullptr;
        CHECK(eglMakeCurrent(display, nullptr, nullptr, nullptr));
        CHECK(eglDestroyContext(display, offscreen_context));
        CHECK(destroy(display, pbuffer));
    }
    auto context = eglCreateContext(display, config, nullptr, version);
    CHECK(context && bind(display, surface, surface, context));
    lookup<decltype(&glClearColor)>("glClearColor")(1, 0, 0, 1);
    lookup<decltype(&glClear)>("glClear")(GL_COLOR_BUFFER_BIT);
    GLubyte pixel[4]{};
    glReadPixels(0, 0, 1, 1, GL_RGBA, GL_UNSIGNED_BYTE, pixel);
    CHECK(pixel[0] == 255 && pixel[1] == 0 && pixel[2] == 0);
    CHECK(swap(display, surface) && frames == before + 1);
    CHECK(!swap(display, EGL_NO_SURFACE) && frames == before + 1);
    eglGetError();
    stain_meter_present = [](unsigned revision, unsigned width, unsigned height, StainPresenter api) {
        CHECK(api == StainPresenter::EGL);
        CHECK(revision == stain_display_revision());
        if (!std::strcmp(SDL_GetCurrentVideoDriver(), "wayland")) {
            const auto size = stain_window_size();
            CHECK(width == unsigned(size.pixel_width) && height == unsigned(size.pixel_height));
        } else {
            CHECK(!width && !height);
        }
        ++samples;
    };
    CHECK(swap(display, surface) && samples == previous_samples + 1 && frames == before + 1);
    stain_meter_present = nullptr;
    // Query before the first swap, as a resize callback would do.
    if (!std::strcmp(SDL_GetCurrentVideoDriver(), "wayland")) {
        int w, h;
        CHECK(SDL_GetWindowSize(main, &w, &h));
        bool red = false;
        auto draw = [&](int x, int y) {
            int logical_w, logical_h;
            CHECK(SDL_GetWindowSize(main, &logical_w, &logical_h) && logical_w == x && logical_h == y);
            auto size = check_size();
            // Alternate colors so the previous frame cannot satisfy the readback.
            red = !red;
            glClearColor(red, !red, 0, 1);
            glClear(GL_COLOR_BUFFER_BIT);
            GLubyte corner[4]{};
            glReadPixels(size.pixel_width - 1, size.pixel_height - 1, 1, 1,
                         GL_RGBA, GL_UNSIGNED_BYTE, corner);
            CHECK(corner[0] == (red ? 255 : 0) && corner[1] == (red ? 0 : 255));
            CHECK(swap(display, surface));
            // After the swap the driver must agree with the dimensions
            // returned by the bridge before that frame was rendered.
            EGLint native_w, native_h;
            CHECK(eglQuerySurface(display, surface, EGL_WIDTH, &native_w));
            CHECK(eglQuerySurface(display, surface, EGL_HEIGHT, &native_h));
            CHECK(size.pixel_width == native_w && size.pixel_height == native_h);
            // A floating compositor can echo this size after the commit.
            // Drain that configure before requesting the next transition.
            CHECK(SDL_SyncWindow(main) && stain_pump());
        };
        auto resize = [&](int x, int y) {
            CHECK(SDL_SetWindowSize(main, x, y) && SDL_SyncWindow(main));
            if (expected.width) pump_stretched(main);
            else CHECK(stain_pump());
            draw(x, y);
        };
        // Replay the same tiled and floating sizes twice, including the odd
        // tile width that rounds differently at each tested render scale.
        for (int i = 0; i < 2; ++i) {
            resize(637, 496);
            resize(1100, 716);
        }
        if (expected.width) {
            // A narrow split and a fullscreen surface have different aspect
            // ratios. Only the viewport destination and input mapping change.
            resize(503, 901);
            SDL_Rect bounds;
            CHECK(SDL_GetDisplayBounds(SDL_GetDisplayForWindow(main), &bounds));
            for (bool fullscreen : {true, false}) {
                CHECK(SDL_SetWindowFullscreen(main, fullscreen));
                CHECK(SDL_SyncWindow(main));
                pump_stretched(main);
                CHECK(bool(SDL_GetWindowFlags(main) & SDL_WINDOW_FULLSCREEN) == fullscreen);
                draw(fullscreen ? bounds.w : 503, fullscreen ? bounds.h : 901);
            }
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
    auto regain = [&] {
        send(id, SDL_EVENT_WINDOW_MOUSE_ENTER);
        send(id, SDL_EVENT_WINDOW_FOCUS_GAINED);
    };
    for (auto restore : {SDL_EVENT_WINDOW_RESTORED, SDL_EVENT_WINDOW_MAXIMIZED, SDL_EVENT_WINDOW_SHOWN}) {
        send(id, SDL_EVENT_WINDOW_MINIMIZED);
        CHECK(SDL_CursorVisible());
        regain(); // a delayed focus gain cannot unminimize the window
        CHECK(SDL_CursorVisible());
        send(id, restore);
        regain();
        CHECK(!SDL_CursorVisible());
    }
    send(id, SDL_EVENT_WINDOW_HIDDEN);
    for (auto type : {SDL_EVENT_WINDOW_MINIMIZED, SDL_EVENT_WINDOW_RESTORED, SDL_EVENT_WINDOW_MAXIMIZED}) {
        send(id, type);
        regain();
        CHECK(SDL_CursorVisible());
    }
    send(id, SDL_EVENT_WINDOW_SHOWN);
    regain();
    CHECK(!SDL_CursorVisible());
}

static void test_pump_snapshot() {
    // More than the inline buffer. A callback can post another event, but
    // must not keep this batch alive or displace any of the original events.
    static int received;
    constexpr int count = 97;
    stain_on_event([](const SDL_Event& e) {
        if (e.type != SDL_EVENT_USER) return;
        CHECK(e.user.code == received++);
        if (!e.user.code) {
            SDL_Event next{};
            next.type = SDL_EVENT_USER;
            next.user.code = count;
            CHECK(SDL_PushEvent(&next));
        }
    });
    for (int i = 0; i < count; ++i) {
        SDL_Event e{};
        e.type = SDL_EVENT_USER;
        e.user.code = i;
        CHECK(SDL_PushEvent(&e));
    }
    CHECK(stain_pump() && received == count);
    CHECK(stain_pump() && received == count + 1);
    stain_on_event(nullptr);
}

static void test_key_repeat(SDL_WindowID id) {
    static std::string received;
    received.clear();
    stain_on_event([](const SDL_Event& e) {
        if (e.type == SDL_EVENT_KEY_DOWN) received += e.key.repeat ? 'r' : 'd';
        if (e.type == SDL_EVENT_KEY_UP) received += 'u';
    });
    auto push = [id](bool down, Uint64 ms, SDL_KeyboardID keyboard = 1,
                     SDL_Scancode sc = SDL_SCANCODE_F) {
        SDL_Event e{};
        e.type = down ? SDL_EVENT_KEY_DOWN : SDL_EVENT_KEY_UP;
        e.key.windowID = id;
        e.key.down = down;
        e.key.timestamp = SDL_MS_TO_NS(ms);
        e.key.scancode = sc;
        e.key.which = keyboard;
        CHECK(SDL_PushEvent(&e));
    };
    stain_display_client_ready(true);
    push(true, 1);
    for (int i = 0; i < 26; ++i) {
        push(false, 211 + i * 45);
        push(true, 211 + i * 45);
        CHECK(stain_pump());
    }
    push(false, 1400);
    CHECK(stain_pump() && received == "d" + std::string(26, 'r') + "u");
    // Distinct taps, devices and keys must retain their original edges.
    received.clear();
    push(true, 1500);
    push(false, 1520);
    push(true, 1521);
    push(false, 1540);
    push(true, 1540, 2);
    push(false, 1560, 2);
    push(true, 1560, 2, SDL_SCANCODE_E);
    push(false, 1580, 2, SDL_SCANCODE_E);
    CHECK(stain_pump() && received == "dudududu");

    // Split a synthetic up/down repeat across the inline buffer boundary.
    received.clear();
    for (int i = 0; i < 14; ++i) {
        SDL_Event e{.type = SDL_EVENT_USER};
        CHECK(SDL_PushEvent(&e));
    }
    push(true, 1600);
    push(false, 1620);
    push(true, 1620);
    push(false, 1640);
    CHECK(stain_pump() && received == "dru");
    stain_display_client_ready(false);
    stain_on_event(nullptr);
}

static bool defer_fullscreen = false;
static int deferred_requests = 0;
static Uint64 extra_time = 0;
static std::atomic<Uint64> fixed_time{};
static thread_local Uint64 after_read{};
extern "C" Uint64 __real_SDL_GetTicksNS();
extern "C" Uint64 __wrap_SDL_GetTicksNS() {
    auto now = fixed_time.load();
    if (after_read) {
        fixed_time = after_read;
        after_read = 0;
    }
    return now ? now : __real_SDL_GetTicksNS();
}
extern "C" Uint64 __real_SDL_GetTicks();
static thread_local unsigned millisecond_reads;
extern "C" Uint64 __wrap_SDL_GetTicks() {
    ++millisecond_reads;
    const auto now = fixed_time.load();
    return (now ? SDL_NS_TO_MS(now) : __real_SDL_GetTicks()) + extra_time;
}
extern "C" bool __real_SDL_SetWindowFullscreen(SDL_Window*, bool);
extern "C" bool __wrap_SDL_SetWindowFullscreen(SDL_Window* window, bool target) {
    if (!defer_fullscreen) return __real_SDL_SetWindowFullscreen(window, target);
    ++deferred_requests;
    return true;
}

static void test_quiet_pump() {
    constexpr Uint64 start = SDL_MS_TO_NS(1000);
    fixed_time = start;
    int w = 640, h = 360;
    CHECK(stain_display(&w, &h) && stain_pump());
    stain_display_client_ready(true);
    int count;
    auto windows = SDL_GetWindows(&count);
    CHECK(windows && count == 1);
    auto silent_resize = [&](int width) {
        CHECK(SDL_SetWindowSize(windows[0], width, h) && SDL_SyncWindow(windows[0]));
        SDL_PumpEvents();
        SDL_FlushEvents(SDL_EVENT_FIRST, SDL_EVENT_LAST);
    };
    silent_resize(800);
    const auto reads = millisecond_reads;
    for (int i = 1; i < 800; ++i) {
        fixed_time = start + i * 125'000;
        CHECK(stain_pump() && stain_window_size().pixel_width == 640);
    }
    CHECK(millisecond_reads == reads);
    fixed_time = start + SDL_MS_TO_NS(100);
    CHECK(stain_pump() && stain_window_size().pixel_width == 800);

    // An early wake crosses the fallback deadline within a single tick.
    silent_resize(900);
    fixed_time = start + SDL_MS_TO_NS(200) - 1;
    CHECK(stain_pump() && stain_window_size().pixel_width == 800);
    int ready = eventfd(1, EFD_NONBLOCK | EFD_CLOEXEC);
    CHECK(ready >= 0 && !stain_display_wait(ready));
    ++fixed_time;
    CHECK(stain_pump() && stain_window_size().pixel_width == 900);
    close(ready);
    SDL_free(windows);
    stain_display_close();
    fixed_time = 0;
}

static void test_fullscreen_key(SDL_WindowID id) {
    auto* main = SDL_GetWindowFromID(id);
    CHECK(main);
    auto fullscreen = [main] { return (SDL_GetWindowFlags(main) & SDL_WINDOW_FULLSCREEN) != 0; };
    auto push = [](SDL_WindowID window, bool down, Uint64 ms, bool repeat = false,
                   SDL_KeyboardID device = 1, SDL_Keymod mods = 0, SDL_Scancode key = SDL_SCANCODE_F11) {
        SDL_Event e{};
        e.type = down ? SDL_EVENT_KEY_DOWN : SDL_EVENT_KEY_UP;
        e.key.windowID = window;
        e.key.which = device;
        e.key.mod = mods;
        e.key.timestamp = SDL_MS_TO_NS(ms);
        e.key.scancode = key;
        e.key.key = key == SDL_SCANCODE_F11 ? SDLK_F11 : SDLK_RETURN;
        e.key.down = down;
        e.key.repeat = repeat;
        CHECK(SDL_PushEvent(&e));
    };
    stain_display_client_ready(true);
    push(UINT32_MAX, true, 1); // An IME popup has its own keyboard focus.
    push(UINT32_MAX, false, 2);
    CHECK(stain_pump() && !fullscreen());
    stain_on_event([](const SDL_Event& e) {
        if (e.type == SDL_EVENT_KEY_DOWN || e.type == SDL_EVENT_KEY_UP)
            CHECK(e.key.scancode != SDL_SCANCODE_F11);
    });
    push(id, true, 5, false, 1, SDL_KMOD_CTRL | SDL_KMOD_ALT);
    push(id, false, 6);
    CHECK(stain_pump() && !fullscreen());
    push(id, true, 10);
    CHECK(stain_pump() && fullscreen());
    push(id, false, 10, false, 2); // A different keyboard cannot release F11.
    push(id, true, 11); // Duplicate without a repeat flag.
    CHECK(stain_pump() && fullscreen());
    push(id, true, 20, true);
    CHECK(stain_pump() && fullscreen());
    push(id, false, 30);
    push(id, true, 30); // Adjacent release/press at one timestamp is also a repeat.
    CHECK(stain_pump() && fullscreen());
    push(id, false, 40);
    CHECK(stain_pump() && fullscreen());
    push(id, true, 50);
    push(id, false, 60);
    CHECK(stain_pump() && !fullscreen());

    // A focus change can drop the release entirely.
    push(id, true, 70);
    CHECK(stain_pump() && fullscreen());
    SDL_Event focus{};
    focus.window.windowID = id;
    focus.type = SDL_EVENT_WINDOW_FOCUS_LOST;
    CHECK(SDL_PushEvent(&focus));
    focus.type = SDL_EVENT_WINDOW_FOCUS_GAINED;
    CHECK(SDL_PushEvent(&focus));
    push(id, true, 80);
    push(id, false, 90);
    CHECK(stain_pump() && !fullscreen());
    CHECK(stain_pump());
    defer_fullscreen = true;
    for (int t : {100, 120, 140}) {
        push(id, true, t);
        push(id, false, t + 1);
        CHECK(stain_pump() && deferred_requests == 1);
    }
    // Ignore a denied request until the timeout, then allow one manual retry.
    extra_time = 2100;
    push(id, true, 160);
    push(id, false, 161);
    CHECK(stain_pump() && deferred_requests == 2);
    extra_time = 0;
    defer_fullscreen = false;
    CHECK(SDL_SetWindowFullscreen(main, true));
    CHECK(stain_pump() && fullscreen());
    push(id, true, 180);
    push(id, false, 181);
    CHECK(stain_pump() && !fullscreen());
    static int enters;
    stain_on_event([](const SDL_Event& e) {
        if (e.type == SDL_EVENT_KEY_DOWN || e.type == SDL_EVENT_KEY_UP) {
            CHECK(e.key.scancode == SDL_SCANCODE_RETURN);
            ++enters;
        }
    });
    for (int t : {200, 220}) {
        push(id, true, t, false, 1, SDL_KMOD_LALT, SDL_SCANCODE_RETURN);
        push(id, true, t + 1, true, 1, 0, SDL_SCANCODE_RETURN);
        push(id, false, t + 2, false, 1, 0, SDL_SCANCODE_RETURN);
        CHECK(stain_pump() && fullscreen() == (t == 200) && !enters);
    }
    for (SDL_Keymod mod : {0, int(SDL_KMOD_RALT | SDL_KMOD_MODE), int(SDL_KMOD_CTRL | SDL_KMOD_LALT)}) {
        push(id, true, 240, false, 1, mod, SDL_SCANCODE_RETURN);
        push(id, false, 241, false, 1, 0, SDL_SCANCODE_RETURN);
        CHECK(stain_pump() && !fullscreen());
    }
    CHECK(enters == 6);
    stain_on_event(nullptr);
    stain_display_client_ready(false);
}

static void test_drag_batch(SDL_WindowID id) {
    // Use SDL's real dummy driver. Switching relative mode in the button
    // callback flushes mouse motion still in SDL's queue.
    static std::vector<int> received;
    stain_on_event([](const SDL_Event& e) {
        if (e.type == SDL_EVENT_MOUSE_BUTTON_DOWN || e.type == SDL_EVENT_MOUSE_BUTTON_UP) {
            bool down = e.type == SDL_EVENT_MOUSE_BUTTON_DOWN;
            auto* window = SDL_GetWindowFromID(e.button.windowID);
            CHECK(window && SDL_SetWindowRelativeMouseMode(window, down));
            received.push_back(down ? 1 : 2);
        } else if (e.type == SDL_EVENT_WINDOW_FOCUS_LOST) {
            auto* window = SDL_GetWindowFromID(e.window.windowID);
            CHECK(window && SDL_SetWindowRelativeMouseMode(window, false));
            received.push_back(4);
        } else if (e.type == SDL_EVENT_MOUSE_MOTION) {
            received.push_back(int(e.motion.xrel));
        } else if (e.type == SDL_EVENT_KEY_DOWN) {
            received.push_back(3);
        } else if (e.type == SDL_EVENT_KEY_UP) {
            received.push_back(5);
        }
    });
    auto push = [id](SDL_EventType type, float delta = 0) {
        SDL_Event e{};
        e.type = type;
        e.button.windowID = id;
        if (type == SDL_EVENT_MOUSE_MOTION) e.motion.xrel = delta;
        else if (type == SDL_EVENT_KEY_DOWN || type == SDL_EVENT_KEY_UP) {
            e.key.scancode = SDL_SCANCODE_W;
            e.key.timestamp = SDL_MS_TO_NS(10);
        } else if (type == SDL_EVENT_MOUSE_BUTTON_DOWN || type == SDL_EVENT_MOUSE_BUTTON_UP)
            e.button.button = SDL_BUTTON_RIGHT;
        CHECK(SDL_PushEvent(&e));
    };
    push(SDL_EVENT_MOUSE_BUTTON_DOWN);
    push(SDL_EVENT_MOUSE_MOTION, 401);
    push(SDL_EVENT_KEY_DOWN);
    push(SDL_EVENT_MOUSE_MOTION, -1500);
    push(SDL_EVENT_MOUSE_BUTTON_UP);
    push(SDL_EVENT_MOUSE_MOTION, 7);
    CHECK(stain_pump());
    CHECK(received == std::vector<int>({1, 401, 3, -1500, 2, 7}));
    // A relative-mode change must preserve motion beyond the inline buffer.
    received.clear();
    push(SDL_EVENT_MOUSE_BUTTON_DOWN);
    for (int i = 0; i < 64; ++i) push(SDL_EVENT_MOUSE_MOTION, 100 + i);
    push(SDL_EVENT_MOUSE_BUTTON_UP);
    CHECK(stain_pump() && received.size() == 66);
    CHECK(received.front() == 1 && received.back() == 2);
    for (int i = 0; i < 64; ++i) CHECK(received[1 + i] == 100 + i);

    // A drag held from the previous pump ends on focus loss. Preserve
    // motion queued after the window has already regained focus.
    push(SDL_EVENT_MOUSE_BUTTON_DOWN);
    CHECK(stain_pump());
    received.clear();
    push(SDL_EVENT_WINDOW_FOCUS_LOST);
    push(SDL_EVENT_WINDOW_FOCUS_GAINED);
    push(SDL_EVENT_MOUSE_MOTION, 93);
    CHECK(stain_pump() && received == std::vector<int>({4, 93}));

    // A close inside a buffered drag must flush a deferred key release,
    // stop the pump and discard the remaining motion.
    received.clear();
    stain_display_client_ready(true);
    push(SDL_EVENT_MOUSE_BUTTON_DOWN);
    push(SDL_EVENT_KEY_DOWN);
    push(SDL_EVENT_KEY_UP);
    push(SDL_EVENT_WINDOW_CLOSE_REQUESTED);
    push(SDL_EVENT_MOUSE_MOTION, 94);
    CHECK(!stain_pump() && received == std::vector<int>({1, 3, 5}));
    stain_on_event(nullptr);
}

static void test_background_wait(bool capped) {
    // The background limit is cached for the life of the process. Isolate
    // it before SDL or any worker starts, keeping the default tests uncapped.
    auto child = fork();
    CHECK(child >= 0);
    if (child) {
        int status;
        CHECK(waitpid(child, &status, 0) == child && WIFEXITED(status) && !WEXITSTATUS(status));
        return;
    }
    CHECK(!setenv("STAIN_BACKGROUND_FPS", capped ? "15" : "off", 1));
    CHECK(stain_display(nullptr, nullptr) && stain_pump());
    SDL_Event event{};
    event.type = SDL_EVENT_WINDOW_FOCUS_LOST;
    CHECK(SDL_PushEvent(&event));
    event.type = SDL_EVENT_WINDOW_MOUSE_ENTER;
    CHECK(SDL_PushEvent(&event) && stain_pump());
    int ready = eventfd(1, EFD_CLOEXEC | EFD_NONBLOCK);
    int frame = dup(ready); // A second readable fd keeps either wait from sleeping.
    CHECK(ready >= 0 && frame >= 0);
    stain_display_client_ready(true);
    fixed_time = 1'000'000'000;
    CHECK(stain_pump());
    auto send = [&](SDL_EventType type) {
        event.type = type;
        CHECK(SDL_PushEvent(&event) && stain_pump());
    };
    fixed_time += 1'000'000;
    // A retained pointer keeps the regular budget only when uncapped.
    CHECK(stain_display_wait(ready) == !capped);
    send(SDL_EVENT_WINDOW_FOCUS_GAINED);
    if (capped) CHECK(stain_display_wait(ready, frame));

    for (auto loss : {SDL_EVENT_WINDOW_FOCUS_LOST, SDL_EVENT_WINDOW_MINIMIZED, SDL_EVENT_WINDOW_HIDDEN}) {
        send(SDL_EVENT_WINDOW_MOUSE_LEAVE);
        send(loss);
        // Minimization may omit FOCUS_LOST, and a delayed gain can follow.
        if (loss != SDL_EVENT_WINDOW_FOCUS_LOST) send(SDL_EVENT_WINDOW_FOCUS_GAINED);
        fixed_time += 3'999'999;
        CHECK(!stain_display_wait(ready));
        ++fixed_time;
        CHECK(stain_display_wait(ready, frame));
        // A wake after the regular deadline still runs an activity tick.
        CHECK(stain_pump());
        after_read = fixed_time + 4'000'000;
        CHECK(stain_display_wait(ready));
        CHECK(stain_pump());
        ++fixed_time;
        CHECK(!stain_display_wait(ready));
        if (loss == SDL_EVENT_WINDOW_HIDDEN) send(SDL_EVENT_WINDOW_SHOWN);
        if (loss == SDL_EVENT_WINDOW_MINIMIZED) send(SDL_EVENT_WINDOW_RESTORED);
        send(SDL_EVENT_WINDOW_FOCUS_GAINED);
        // A short first tick lets the key following a gain join this batch.
        fixed_time += 124'999;
        CHECK(!stain_display_wait(ready, frame));
        ++fixed_time;
        CHECK(stain_display_wait(ready, frame));
        CHECK(stain_pump());
        ++fixed_time;
        CHECK(!stain_display_wait(ready)); // The early tick is one-shot.
        fixed_time += 1'000'000;
        CHECK(stain_display_wait(ready, frame));
    }
    stain_display_close();
    _exit(0);
}

static void test_menu_wait() {
    using Phase = StainFrameState::Phase;
    const auto previous = stain::join::state.exchange({Phase::Menu});
    int ready = eventfd(1, EFD_CLOEXEC | EFD_NONBLOCK);
    int frame = dup(ready);
    CHECK(ready >= 0 && frame >= 0);
    auto send = [](Uint32 type) {
        SDL_Event e{.type = type};
        CHECK(SDL_PushEvent(&e) && stain_pump());
    };
    fixed_time = 1'000'000'000;
    stain_display_client_ready(true);
    stain_present();
    send(SDL_EVENT_WINDOW_FOCUS_GAINED);
    fixed_time += 1'000'000;
    CHECK(stain_display_wait(ready)); // Active Home.
    for (auto phase : {Phase::Menu, Phase::Left, Phase::Failed}) {
        stain::join::state.store({phase});
        fixed_time += 200'000'000;
        CHECK(stain_pump());
        fixed_time += 1'000'000;
        CHECK(!stain_display_wait(ready)); // Quiet, but still wakes early.
        // The looper stayed readable. A second ready fd would wake us
        // early again if the masked looper still had a 2 ms deadline.
        CHECK(stain_display_wait(ready, frame));
        send(SDL_EVENT_MOUSE_WHEEL);
        fixed_time += 1'000'000;
        CHECK(stain_display_wait(ready)); // Wheel restored the next full tick too.
    }
    for (auto phase : {Phase::Menu, Phase::Joining, Phase::Game, Phase::Startup}) {
        stain::join::state.store({Phase::Menu});
        send(SDL_EVENT_MOUSE_MOTION);
        fixed_time += 1'000'000;
        CHECK(stain_display_wait(ready));
        fixed_time += 200'000'000;
        CHECK(stain_pump());
        fixed_time += 1'000'000;
        CHECK(!stain_display_wait(ready));
        if (phase == Phase::Menu) stain_present();
        else stain::join::state.store({phase});
        CHECK(stain_display_wait(ready, frame));
        CHECK(stain_pump());
        fixed_time += 1'000'000;
        CHECK(stain_display_wait(ready)); // No input needed to leave idle.
    }
    close(frame);
    close(ready);
    stain_display_client_ready(false);
    stain::join::state.store(previous);
    fixed_time = 0;
}

static void test_game_cadence() {
    stain::framerate::GameCadence cadence;
    uint64_t frames = 8, now = 1'000'000'000;
    unsigned reads = 0;
    auto wait = [&](unsigned ms, unsigned presents, bool first = true, unsigned target = 4000) {
        now += uint64_t(ms) * 1'000'000;
        frames += presents;
        return cadence.budget(now, target, first, [&] { ++reads; return frames; });
    };
    CHECK(wait(0, 0) == 125'000);
    CHECK(wait(64, 192) == 125'000);
    CHECK(wait(63, 189) == 125'000 && reads == 2);
    CHECK(wait(1, 3) == 500'000);
    CHECK(wait(0, 0, false) == 125'000); // Early wake, possibly masked source.
    CHECK(wait(64, 161) == 125'000); // Lost throughput.
    cadence.activity(now);
    CHECK(wait(0, 0, false) == 62'500);
    CHECK(wait(96, 288) == 125'000);
    CHECK(wait(64, 192) == 125'000);
    CHECK(wait(64, 192) == 125'000); // Input did not erase the failed trial.
    CHECK(wait(3'776, 11328) == 125'000); // Retry after four seconds.
    CHECK(wait(64, 192) == 125'000);
    CHECK(wait(64, 192) == 500'000);
    CHECK(wait(64, 192) == 500'000); // Trial succeeded.
    CHECK(wait(64, 128) == 125'000);
    CHECK(wait(64, 192) == 125'000);
    CHECK(wait(64, 192) == 500'000); // A later dip need not delay a new trial.
    cadence.reset();
    CHECK(wait(0, 0) == 125'000);
    CHECK(wait(64, 143) == 125'000); // Below 2250.
    CHECK(wait(64, 144) == 125'000);
    CHECK(wait(64, 144) == 500'000);
    CHECK(wait(97, 291) == 125'000); // Delayed tick invalidates the sample.
    CHECK(wait(64, 192) == 125'000);
    CHECK(wait(64, 192) == 500'000);
    cadence.activity(now);
    CHECK(wait(0, 0, false) == 62'500); // Input can wake inside a quiet tick.
    CHECK(wait(95, 288, true, 3000) == 83'333);
    CHECK(wait(1, 3) == 125'000);
    CHECK(wait(64, 192) == 125'000);
    CHECK(wait(64, 192) == 500'000);
    cadence.reset();
    CHECK(wait(0, 0) == 125'000);

    // Two producers can both deliver 4,000 FPS at the normal cadence.
    // One needs a tick to start its next frame, the other runs freely.
    for (bool needs_tick : {true, false}) {
        cadence.reset();
        uint64_t next = 250'000, total = 0, quiet = 0;
        for (uint64_t elapsed = 0; elapsed < 768'000'000;) {
            if (!needs_tick) total = elapsed / 250'000;
            else if (elapsed >= next) {
                ++total;
                next = elapsed + 250'000;
            }
            const auto ns = cadence.budget(now + elapsed, 4000, true, [&] { return total; });
            CHECK(ns == 125'000 || ns == 500'000);
            if (ns == 500'000) quiet += ns;
            elapsed += ns;
        }
        CHECK(quiet == (needs_tick ? 64'000'000 : 640'000'000));
    }
}

static void test_wait() {
    using stain::framerate::tick_ns;
    using stain::framerate::background_tick_ns;
    static_assert(background_tick_ns(0) == 4'000'000);
    static_assert(background_tick_ns(15) == 16'666'666);
    static_assert(background_tick_ns(30) == 8'333'333);
    static_assert(background_tick_ns(45) == 5'555'555);
    static_assert(background_tick_ns(60) == 4'000'000);
    static_assert(background_tick_ns(240) == 4'000'000);
    static_assert(tick_ns(0, true, false, true) == 1'000'000);
    static_assert(tick_ns(240, true, false, true) == 1'000'000);
    static_assert(tick_ns(400, true, false, true) == 625'000);
    static_assert(tick_ns(500, true, false, true) == 500'000);
    static_assert(tick_ns(1000, true, false, true) == 250'000);
    static_assert(tick_ns(2000, true, false, true) == 125'000);
    static_assert(tick_ns(4000, true, false, true) == 125'000);
    static_assert(tick_ns(2000, true, false, false) == 500'000);
    static_assert(tick_ns(2000, false, true, true) == 1'000'000);
    static_assert(tick_ns(2000, true, true, true) == 4'000'000);
    // Keep real ppoll, wake sources and worker notifications. Freeze the
    // sampled tick time so descheduling or emulation cannot move a boundary.
    const auto budget = tick_ns(0, false, false, false);
    fixed_time = __real_SDL_GetTicksNS() + 1;
    // A continuously readable source can trigger at most one early wake
    // before the scheduled guest tick. Waiting must leave the event intact.
    int ready = eventfd(1, EFD_CLOEXEC | EFD_NONBLOCK);
    CHECK(ready >= 0);
    CHECK(!stain_display_wait(ready));
    CHECK(stain_display_wait(ready));
    // Advance time between entering ppoll and handling the readable fd.
    // At and after the deadline, a single regular tick covers both jobs.
    for (int delta : {-1, 0, 1}) {
        after_read = fixed_time + budget + delta;
        CHECK(stain_display_wait(ready) == (delta >= 0));
        if (delta < 0) {
            ++fixed_time;
            CHECK(stain_display_wait(ready));
        }
    }
    // A busy looper must not hide a newly ready frame until the next tick.
    // Keep both sources readable and verify neither can cause a spin.
    int frame = eventfd(1, EFD_CLOEXEC | EFD_NONBLOCK);
    CHECK(frame >= 0);
    CHECK(!stain_display_wait(ready, frame));
    CHECK(!stain_display_wait(ready, frame));
    CHECK(stain_display_wait(ready, frame));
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
    // Start the worker before timing the burst. Creating a fresh native
    // thread for each event can consume the whole tick under emulation.
    constexpr int runs = 4;
    std::barrier posted(2);
    std::thread worker([&] {
        for (int i = 0; i < runs * 2; ++i) {
            posted.arrive_and_wait();
            SDL_Event e{.type = SDL_EVENT_USER};
            CHECK(SDL_PushEvent(&e));
            posted.arrive_and_wait();
        }
    });
    auto post = [&] {
        posted.arrive_and_wait();
        posted.arrive_and_wait();
    };
    for (int i = 0; i < runs; ++i) {
        post();
        CHECK(!stain_display_wait(-1) && delivered == 2 * i);
        CHECK(stain_pump() && delivered == 2 * i + 1);
        post();
        fixed_time += (i % 2) ? budget : budget - 1;
        // At the exact deadline, deliver on the following tick instead.
        if (i % 2) CHECK(stain_display_wait(-1));
        CHECK(!stain_display_wait(-1));
        CHECK(stain_pump() && delivered == 2 * i + 2);
        fixed_time += budget;
        CHECK(stain_display_wait(-1));
    }
    worker.join();
    fixed_time = 0;
    stain_on_event(nullptr);
}

static void test_burst_wakes(SDL_WindowID id) {
    static std::vector<SDL_Event> burst;
    auto key = [id](bool down) {
        auto& e = burst.emplace_back().key;
        e.type = down ? SDL_EVENT_KEY_DOWN : SDL_EVENT_KEY_UP;
        e.windowID = id;
        e.timestamp = SDL_MS_TO_NS(10);
        e.scancode = SDL_SCANCODE_W;
        e.down = down;
    };
    auto move = [id](int count) {
        while (count--) {
            auto& e = burst.emplace_back().motion;
            e.type = SDL_EVENT_MOUSE_MOTION;
            e.windowID = id;
            e.which = 1 + (burst.size() / 32);
            // At an edge, two different signed deltas can share one position.
            e.x = e.y = 0;
            e.xrel = burst.size() * (burst.size() % 2 ? -.5f : .5f);
            e.yrel = burst.size() % 3 ? .25f : -.25f;
        }
    };
    key(true);
    move(14);
    key(false);
    move(1); // A motion across the inline buffer boundary separates the edges.
    key(true); // Same timestamp, but not an adjacent repeat.
    move(48);
    key(false);
    for (auto type : {SDL_EVENT_WINDOW_FOCUS_LOST, SDL_EVENT_WINDOW_FOCUS_GAINED}) {
        auto& e = burst.emplace_back().window;
        e.type = type;
        e.windowID = id;
        move(1);
    }

    static size_t received;
    stain_on_event([](const SDL_Event& e) {
        if (e.type != SDL_EVENT_MOUSE_MOTION && e.type != SDL_EVENT_KEY_DOWN && e.type != SDL_EVENT_KEY_UP &&
            e.type != SDL_EVENT_WINDOW_FOCUS_LOST && e.type != SDL_EVENT_WINDOW_FOCUS_GAINED) return;
        CHECK(received < burst.size());
        const auto& expected = burst[received++];
        CHECK(e.type == expected.type);
        if (e.type == SDL_EVENT_MOUSE_MOTION) {
            CHECK(e.motion.which == expected.motion.which);
            CHECK(e.motion.xrel == expected.motion.xrel && e.motion.yrel == expected.motion.yrel);
        } else if (e.type == SDL_EVENT_KEY_DOWN || e.type == SDL_EVENT_KEY_UP) {
            CHECK(e.key.scancode == SDL_SCANCODE_W && !e.key.repeat);
        }
    });
    // The looper and frame descriptor remain readable. After both have
    // woken once, only fresh SDL posts can wake again in this frozen tick.
    fixed_time = __real_SDL_GetTicksNS() + 1;
    stain_display_client_ready(true);
    int ready = eventfd(1, EFD_NONBLOCK | EFD_CLOEXEC);
    int frame = eventfd(1, EFD_NONBLOCK | EFD_CLOEXEC);
    CHECK(ready >= 0 && frame >= 0 && stain_pump());
    CHECK(!stain_display_wait(ready, frame));
    CHECK(!stain_display_wait(ready, frame));
    for (int i = 0; i < 2; ++i) {
        received = 0;
        std::thread([] {
            for (auto e : burst) CHECK(SDL_PushEvent(&e));
        }).join();
        CHECK(!stain_display_wait(ready, frame) && !received);
        CHECK(stain_pump() && received == burst.size());
    }
    CHECK(stain_display_wait(ready, frame)); // No leftover wake per motion.
    close(ready);
    close(frame);
    stain_display_client_ready(false);
    fixed_time = 0;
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

static void test_zoom_pacing() {
    using namespace stain::framerate;
    constexpr std::uint64_t start = 1'000'000'000;
    CHECK(!zoom_deadline(0, start) && !zoom_deadline(500, start));
    CHECK(!zoom_wait_ns(0, 0, start));
    const auto end = zoom_deadline(501, start);
    CHECK(end == start + zoom_duration_ns);
    CHECK(zoom_wait_ns(end, 0, start) == zoom_period_ns);
    CHECK(zoom_wait_ns(end, start, start + 500'000) == zoom_period_ns - 500'000);
    CHECK(!zoom_wait_ns(end, start, start + 2 * zoom_period_ns)); // already slower
    CHECK(zoom_wait_ns(end, end - 1000, end - 200) == 200);
    CHECK(!zoom_wait_ns(end, end - 1000, end));
    // A second qualified wheel event extends the window from that event.
    const auto extended = zoom_deadline(4000, end - 1);
    CHECK(zoom_wait_ns(extended, start, end) == zoom_period_ns - 1);
    CHECK(!zoom_wait_ns(extended, end, extended + 1));

    // A worker handoff must share the same timeline. Simulate a second
    // presenter entering while the first is asleep, then a late wake.
    ZoomSchedule schedule;
    auto now = start + 250'000;
    unsigned waits = 0;
    schedule.pace(end, now, [&](auto first) {
        ++waits;
        CHECK(now + first == start + zoom_period_ns);
        schedule.pace(end, now, [&](auto second) {
            ++waits;
            CHECK(now + second == start + 2 * zoom_period_ns);
            return now + second + 80'000;
        });
        return now + first + 20'000;
    });
    now = start + 2 * zoom_period_ns + 80'000 + 250'000;
    schedule.pace(end, now, [&](auto wait) {
        ++waits;
        CHECK(wait == zoom_period_ns - 250'000);
        return now + wait;
    });
    CHECK(waits == 3);
    auto no_wait = [](auto) { CHECK(false); return uint64_t{}; };
    schedule.pace(end, start + 8 * zoom_period_ns, no_wait); // slow frame
    schedule.pace(end, end, no_wait);

    // An old presenter sampled its deadline just before an extension.
    // Finishing its shorter wait cannot replace the newer reservation.
    ZoomSchedule renewed;
    renewed.pace(extended, end - 1, [&](auto first) {
        CHECK(first == zoom_period_ns);
        renewed.pace(end, end - 2, [&](auto stale) {
            CHECK(stale == 2);
            return end;
        });
        renewed.pace(extended, end - 1, [&](auto next) {
            CHECK(next == 2 * zoom_period_ns);
            return end - 1 + next;
        });
        return end - 1 + first;
    });
}

static void test_egl_pacing() {
    using stain::framerate::skip_egl_wait;
    CHECK(!skip_egl_wait(0, 60));
    CHECK(!skip_egl_wait(60, 59.94f));
    CHECK(!skip_egl_wait(144, 143.86f));
    CHECK(!skip_egl_wait(120, 144));
    CHECK(skip_egl_wait(90, 60));
    CHECK(skip_egl_wait(240, 144));
    CHECK(!skip_egl_wait(240, 0));
    CHECK(skip_egl_wait(241, 0));
    CHECK(skip_egl_wait(300, 360));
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
    CHECK(egl.current(&window) && !egl.current(&other) && !egl.current(EGL_NO_SURFACE));
    CHECK(!egl.first_bind(&other) && !egl.first_bind(EGL_NO_SURFACE));
    CHECK(egl.first_bind(&window) && !egl.first_bind(&window));
    egl.created(&other);
    egl.destroyed(&other);
    CHECK(!egl.first_bind(&other));
    egl.created(&window); // Handle reused after recreation.
    CHECK(egl.first_bind(&window));
    EGLint width = 637, height = 496;
    CHECK(!egl.resolve(EGL_FALSE, &window, EGL_WIDTH, &width, target) && width == 637);
    CHECK(egl.resolve(EGL_TRUE, &other, EGL_WIDTH, &width, target) && width == 637);
    CHECK(egl.resolve(EGL_TRUE, &window, EGL_CONFIG_ID, &width, target) && width == 637);
    egl.destroyed(&other);
    CHECK(egl.resolve(EGL_TRUE, &window, EGL_WIDTH, &width, target));
    CHECK(egl.resolve(EGL_TRUE, &window, EGL_HEIGHT, &height, target));
    CHECK(width == 1100 && height == 716);
    egl.destroyed(&window);
    CHECK(!egl.current(&window));
    width = 17;
    CHECK(egl.resolve(EGL_TRUE, &window, EGL_WIDTH, &width, target) && width == 17);
    egl.created(&window);
    egl.clear(); // eglTerminate implicitly destroys the window.
    CHECK(!egl.current(&window) && !egl.first_bind(&window));
    CHECK(egl.resolve(EGL_TRUE, &window, EGL_WIDTH, &width, target) && width == 17);
}

static void test_fixed_fallback() {
    // A fixed request cannot be stretched by the dummy driver. Fall back
    // atomically, even if the user also requested a reduced render scale.
    auto env = SDL_GetEnvironment();
    CHECK(SDL_SetEnvironmentVariable(env, "STAIN_RESOLUTION", "1280x960", true));
    CHECK(SDL_SetEnvironmentVariable(env, "STAIN_RENDER_SCALE", "73", true));
    int w = 637, h = 496;
    CHECK(stain_display(&w, &h) && stain_pump());
    CHECK(w == 637 && h == 496 && stain_render_percent() == 100);
    CHECK(stain_window_size().dp_per_pixel == 1.f);
#if defined(__aarch64__)
    int count = 0;
    auto windows = SDL_GetWindows(&count);
    CHECK(windows && count == 1);
    CHECK(!(SDL_GetWindowFlags(windows[0]) & SDL_WINDOW_HIGH_PIXEL_DENSITY));
    SDL_free(windows);
#endif
    stain_display_close();
    SDL_UnsetEnvironmentVariable(env, "STAIN_RESOLUTION");
    SDL_UnsetEnvironmentVariable(env, "STAIN_RENDER_SCALE");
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
            CHECK(size.scale_x == 1 && size.scale_y == 1);
            if (!pointers) CHECK(size.pixel_width == 637 && size.pixel_height == 496 && !resizes);
            else CHECK(size.pixel_width == 1100 && size.pixel_height == 716 && resizes == 1);
            ++pointers;
        }
    });
    SDL_Event e{};
    e.type = SDL_EVENT_MOUSE_MOTION;
    e.motion.windowID = main_id;
    CHECK(SDL_PushEvent(&e));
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
    CHECK(resizes == 1 && pointers == 2);
    CHECK(stain_display_revision() == before + 2);
    stain_display_output_pixels(&w, &h);
    CHECK(w == 1100 && h == 716);

    // A window state change can follow a reentrant configure before
    // either a size notification or the next pointer event.
    static int requested = 1100, seen;
    static Uint32 refresh;
    stain_on_event([](const SDL_Event& e) {
        if (e.type == SDL_EVENT_WINDOW_FOCUS_GAINED) {
            auto main = SDL_GetWindowFromID(e.window.windowID);
            CHECK(SDL_SetWindowSize(main, requested, 716) && SDL_SyncWindow(main));
        }
        if (e.type == refresh) {
            CHECK(stain_window_size().pixel_width == requested);
            seen = requested;
        }
    });
    for (auto type : {SDL_EVENT_WINDOW_EXPOSED, SDL_EVENT_WINDOW_DISPLAY_SCALE_CHANGED,
                      SDL_EVENT_WINDOW_ENTER_FULLSCREEN, SDL_EVENT_WINDOW_LEAVE_FULLSCREEN,
                      SDL_EVENT_WINDOW_DISPLAY_CHANGED, SDL_EVENT_WINDOW_RESTORED,
                      SDL_EVENT_WINDOW_FOCUS_LOST}) {
        ++requested;
        refresh = type;
        SDL_Event focus{};
        focus.type = SDL_EVENT_WINDOW_FOCUS_GAINED;
        focus.window.windowID = main_id;
        CHECK(SDL_PushEvent(&focus));
        focus.type = type;
        CHECK(SDL_PushEvent(&focus));
        CHECK(stain_pump() && seen == requested);
    }
    test_drag_batch(main_id);
    stain_display_close();
    stain_display_output_pixels(&w, &h);
    CHECK(w == 0 && h == 0 && stain_window_size().pixel_width == 0);
    SDL_UnsetEnvironmentVariable(SDL_GetEnvironment(), "STAIN_RENDER_SCALE");
}

int main(int argc, char** argv) {
    if (argc == 1) {
        CHECK(!setenv("SDL_VIDEO_DRIVER", "dummy", 1));
        test_background_wait(true);
        test_background_wait(false);
    }
    test_profile_dispatch();
    test_idle_viewport();
    test_zoom_pacing();
    test_egl_pacing();
    test_extents();
    test_present_count();
    test_buffer_meter();
    test_deferred_acquire();
    // The default test never opens a desktop window. Opt in on a private
    // Xvfb/Wayland display with --egl and/or --vulkan for real driver tests.
    if (argc == 1) {
        test_decorations();
        test_fixed_fallback();
        test_quiet_pump();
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
    auto rates = stain_display_refresh_rates();
    CHECK(std::is_sorted(rates.begin(), rates.end()));
    CHECK(std::adjacent_find(rates.begin(), rates.end()) == rates.end());
    for (auto hz : rates) CHECK(hz > 0 && std::isfinite(hz));
    if (mode && mode->refresh_rate > 0)
        CHECK(std::binary_search(rates.begin(), rates.end(), mode->refresh_rate));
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
    if (argc == 1) {
        test_wait();
        test_game_cadence();
        test_burst_wakes(main_id);
        test_menu_wait();
        test_pump_snapshot();
        test_key_repeat(main_id);
        test_fullscreen_key(main_id);
    }
    ExpectedLayout expected;
    bool egl = false, vulkan = false;
    for (int i = 1; i < argc; ++i) {
        if (!std::strcmp(argv[i], "--egl")) egl = true;
        else if (!std::strcmp(argv[i], "--vulkan")) vulkan = true;
        else if (!std::strcmp(argv[i], "--expect-scale") && i + 1 < argc) {
            expected.percent = std::atoi(argv[++i]);
            CHECK(expected.percent >= 25 && expected.percent <= 100);
        } else if (!std::strcmp(argv[i], "--expect-resolution") && i + 2 < argc) {
            expected.width = std::atoi(argv[++i]);
            expected.height = std::atoi(argv[++i]);
            CHECK(expected.width >= 320 && expected.width <= 7680);
            CHECK(expected.height >= 180 && expected.height <= 4320);
        } else if (!std::strcmp(argv[i], "--expect-output-scale") && i + 1 < argc) {
            expected.output_scale = std::atoi(argv[++i]);
            CHECK(expected.output_scale == 1 || expected.output_scale == 2);
        } else return 2;
    }
    auto main = SDL_GetWindowFromID(main_id);
    const bool dynamic = !expected.width;
    if (egl) test_egl(window, main, expected);
    if (vulkan) test_vulkan(window);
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
    int tile_w, tile_h;
    CHECK(main && SDL_GetWindowSize(main, &tile_w, &tile_h));
    CHECK(main && SDL_SetWindowSize(main, 744, 417));
    CHECK(SDL_SyncWindow(main));
    SDL_PumpEvents();
    SDL_FlushEvent(SDL_EVENT_WINDOW_PIXEL_SIZE_CHANGED);
    event.type = SDL_EVENT_WINDOW_DISPLAY_CHANGED;
    CHECK(SDL_PushEvent(&event));
    CHECK(stain_pump() && resizes == (dynamic ? 1 : 0));
    auto size = expected.check(main);
    int w = size.pixel_width, h = size.pixel_height;
    CHECK(width(window) == w && height(window) == h && (w != x || h != y) == dynamic);
    CHECK(stain_pump() && resizes == (dynamic ? 1 : 0));
    test_swapchain(swapchain, dynamic);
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
    test_swapchain(swapchain, dynamic);
    // A background render thread can query the extent, pause across a burst
    // of configure events and only then create the old-size swapchain.
    event.type = SDL_EVENT_WINDOW_FOCUS_LOST;
    CHECK(SDL_PushEvent(&event) && stain_pump());
    CHECK(SDL_SetWindowSize(main, 643, 399));
    CHECK(SDL_SetWindowSize(main, 988, 515));
    CHECK(SDL_SetWindowSize(main, 1100, 716));
    CHECK(SDL_SyncWindow(main) && stain_pump());
    CHECK((width(window) != w) == dynamic && (height(window) != h) == dynamic);
    CHECK(dynamic || !resizes);
    expected.check(main);
    test_swapchain(create_test_chain(w, h), dynamic);
    // At a fixed target only a mismatched buffer (not the window resize)
    // requests a replacement. A dynamic target already sent its hint above.
    if (!dynamic && (w != 320 || h != 180))
        test_swapchain(create_test_chain(320, 180), true);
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
    CHECK(stain_display_refresh_rates().empty());
    CHECK(!stain_pump());
    std::puts("display tests passed");
}
