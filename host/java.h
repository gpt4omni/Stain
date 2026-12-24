#pragma once
#include <jni.h>

// Configure before loading native libraries. files points to files/
// with cache/ and code_cache/ alongside it.
void stain_java_config(const char* apk, const char* files, const char* libdir,
                       int width, int height);
void stain_java_resize(int width, int height);
jobject stain_java_assets();
jobject stain_java_configuration();
jobject stain_java_surface();
bool stain_app_ready();
bool stain_in_game();

// One atomic snapshot. A join can start and finish between two presents.
struct alignas(8) StainFrameState {
    enum class Phase : unsigned { Startup, Menu, Joining, Game, Failed, Left };
    Phase phase{};
    unsigned attempt{};
    bool operator==(const StainFrameState&) const = default;
};
StainFrameState stain_frame_state();
