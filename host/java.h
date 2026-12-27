#pragma once
#include "join.h"
#include <jni.h>

// Configure before loading native libraries. files points to files/
// with cache/ and code_cache/ alongside it.
void stain_java_config(const char* apk, const char* files, const char* libdir,
                       int width, int height);
void stain_java_resize(int width, int height);
// Publish the activity with keyboard focus, or nullptr on focus loss.
void stain_java_focus(jobject activity);
jobject stain_java_assets();
jobject stain_java_configuration();
jobject stain_java_surface();
bool stain_app_ready();
bool stain_in_game();

inline StainFrameState stain_frame_state() { return stain::join::state.load(); }
