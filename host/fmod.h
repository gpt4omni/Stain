#pragma once

#include <jni.h>
#include <string_view>

// Supply the application context before JNI_OnLoad. The mixer opens a
// playback stream when it creates its Java AudioDevice.
void stain_fmod_configure(bool ready);
bool stain_fmod_call(JNIEnv*, jobject, std::string_view type, std::string_view name,
                     std::string_view signature, const jvalue* args, jvalue& result);
