#pragma once

union SDL_Event;

// Main thread only. Pass requested dimensions (zero for default), receive
// actual pixel dimensions. Stop rendering and destroy surfaces before close.
void* stain_display(int* width, int* height);
// Last nonempty framebuffer size, read as one snapshot.
void stain_display_pixels(int* width, int* height);
// Once the client draws its pointer, suppress the OS cursor over the active
// window. Call from the SDL thread when the activity starts or stops rendering.
void stain_display_client_ready(bool ready);
// Current monitor mode, in Hz. Returns zero if the refresh rate is unknown.
float stain_display_refresh_rate();
// Forward SDL coordinates unchanged. The input adapter converts absolute and
// relative pointer coordinates from window units to framebuffer pixels once.
void stain_on_event(void (*handler)(const SDL_Event&));
bool stain_pump();
// True when the next activity tick is due, false on early SDL or looper input.
bool stain_display_wait(int looper_fd);
void stain_display_close();

void* stain_graphics(const char* name);
