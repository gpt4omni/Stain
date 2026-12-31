#pragma once

// Owned by the SDL thread. The host retains the window until stop returns.
int stain_activity_start(void* handle, const char* apk, const char* files,
                         const char* libdir, int width, int height, void* native_window);
void stain_activity_poll();
// Request the last known public instance once Home and its bus are ready.
void stain_activity_rejoin();
void stain_activity_tick();
void stain_activity_stop();

// JNI notifications can arrive on the engine thread.
void stain_activity_bootstrap();
void stain_activity_flags_failed();
void stain_activity_engine_ready();
void stain_activity_flags_loaded();
