#pragma once

#include <cstdint>
#include <vector>

union SDL_Event;

// Main thread only. Pass requested dimensions (zero for default), receive
// render dimensions. STAIN_RESOLUTION=logical opts out of high pixel density.
// WIDTHxHEIGHT fixes the Wayland render base before scaling and stretches
// it to the entire window. Stop rendering and destroy surfaces before close.
void* stain_display(int* width, int* height);
// Last nonempty Android render target and SDL output, each one snapshot.
void stain_display_pixels(int* width, int* height);
void stain_display_output_pixels(int* width, int* height);
// Main thread only. Last nonempty window size in SDL coordinates.
void stain_display_logical_size(int* width, int* height);
// Applied render percentage, including native fallback. Safe on any thread.
int stain_render_percent();
// Main thread only. Convert SDL window units to Android render pixels.
struct StainWindowSize {
    int pixel_width, pixel_height;
    float scale_x, scale_y;
    float dp_per_pixel = 1.f;
};
StainWindowSize stain_window_size();
// Main thread only. A remapped window can retain keyboard focus in SDL.
bool stain_display_focused();
// Once the client draws its pointer, suppress the OS cursor over the active
// window. Call from the SDL thread when the activity starts or stops rendering.
void stain_display_client_ready(bool ready);
// The input adapter confirmed a first-person or center-locked wheel zoom.
void stain_zoom_transition();
// Current monitor mode, in Hz. Returns zero if the refresh rate is unknown.
float stain_display_refresh_rate();
// Main thread only. Start of this activity tick on SDL's nanosecond clock.
std::uint64_t stain_display_tick_start();
// Main thread only. Sorted rates reported for the window's current monitor.
std::vector<float> stain_display_refresh_rates();
// Meter readers accept matching even revisions around the size and rate reads.
unsigned stain_display_revision();
// Forward SDL coordinates unchanged. The input adapter converts to dp for
// direct engine callbacks and to render pixels for Android MotionEvent.
void stain_on_event(void (*handler)(const SDL_Event&));
bool stain_pump();
// True when the next activity tick is due, false on early SDL or looper input.
// Drained sources may wake again within a tick. The optional frame timer
// remains eligible when another descriptor keeps the looper readable.
bool stain_display_wait(int looper_fd, int frame_fd = -1);
void stain_display_close();

void* stain_graphics(const char* name);
