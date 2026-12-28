#pragma once

#include <atomic>
#include <cstddef>
#include <cstdint>

void* stain_looper(const char* name);
// Borrowed readiness descriptor for the calling thread, or -1 without a looper.
int stain_looper_fd();
// Borrowed until the thread's looper is destroyed. Poll only, never read.
// Returns -1 until this thread has requested a choreographer.
int stain_looper_frame_fd();
// One nonblocking batch of registered fd callbacks before surface teardown.
// Do not dispatch frames or consume wakeups and non-callback identifiers.
void stain_looper_dispatch_on_close();

// SDL reports zero for unknown modes. Share the normalized rate with Java.
namespace stain {
inline std::atomic<float> display_hz{60.0f};
}
inline float stain_refresh_rate() { return stain::display_hz.load(std::memory_order_relaxed); }
// Called on the SDL thread after initialization and display mode changes.
void stain_looper_set_refresh_rate(float hz);

struct ALooper;
struct AChoreographer;
struct AChoreographerFrameCallbackData;

enum {
    ALOOPER_PREPARE_ALLOW_NON_CALLBACKS = 1,
    ALOOPER_POLL_WAKE = -1,
    ALOOPER_POLL_CALLBACK = -2,
    ALOOPER_POLL_TIMEOUT = -3,
    ALOOPER_POLL_ERROR = -4,
    ALOOPER_EVENT_INPUT = 1,
    ALOOPER_EVENT_OUTPUT = 2,
    ALOOPER_EVENT_ERROR = 4,
    ALOOPER_EVENT_HANGUP = 8,
    ALOOPER_EVENT_INVALID = 16,
};

using ALooper_callbackFunc = int (*)(int fd, int events, void* data);
using AChoreographer_frameCallback = void (*)(long, void*);
using AChoreographer_frameCallback64 = void (*)(int64_t, void*);
using AChoreographer_vsyncCallback = void (*)(const AChoreographerFrameCallbackData*, void*);
using AChoreographer_refreshRateCallback = void (*)(int64_t, void*);

extern "C" {
// Both accessors borrow the thread's reference. Acquire before handing off.
ALooper* ALooper_prepare(int opts);
ALooper* ALooper_forThread();
void ALooper_acquire(ALooper*);
void ALooper_release(ALooper*);
void ALooper_wake(ALooper*);
int ALooper_addFd(ALooper*, int fd, int ident, int events, ALooper_callbackFunc, void*);
int ALooper_removeFd(ALooper*, int fd);
int ALooper_pollOnce(int timeout_ms, int* fd, int* events, void** data);
int ALooper_pollAll(int timeout_ms, int* fd, int* events, void** data);

AChoreographer* AChoreographer_getInstance();
void AChoreographer_postFrameCallback(AChoreographer*, AChoreographer_frameCallback, void*);
void AChoreographer_postFrameCallback64(AChoreographer*, AChoreographer_frameCallback64, void*);
void AChoreographer_postFrameCallbackDelayed(AChoreographer*, AChoreographer_frameCallback, void*, long);
void AChoreographer_postFrameCallbackDelayed64(AChoreographer*, AChoreographer_frameCallback64, void*, uint32_t);
void AChoreographer_postVsyncCallback(AChoreographer*, AChoreographer_vsyncCallback, void*);
void AChoreographer_registerRefreshRateCallback(AChoreographer*, AChoreographer_refreshRateCallback, void*);
void AChoreographer_unregisterRefreshRateCallback(AChoreographer*, AChoreographer_refreshRateCallback, void*);
int64_t AChoreographerFrameCallbackData_getFrameTimeNanos(const AChoreographerFrameCallbackData*);
size_t AChoreographerFrameCallbackData_getFrameTimelinesLength(const AChoreographerFrameCallbackData*);
size_t AChoreographerFrameCallbackData_getPreferredFrameTimelineIndex(const AChoreographerFrameCallbackData*);
int64_t AChoreographerFrameCallbackData_getFrameTimelineVsyncId(const AChoreographerFrameCallbackData*, size_t);
int64_t AChoreographerFrameCallbackData_getFrameTimelineExpectedPresentationTimeNanos(
    const AChoreographerFrameCallbackData*, size_t);
int64_t AChoreographerFrameCallbackData_getFrameTimelineDeadlineNanos(const AChoreographerFrameCallbackData*, size_t);
}
