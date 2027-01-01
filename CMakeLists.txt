cmake_minimum_required(VERSION 3.22)
project(Stain VERSION 0.7.0 LANGUAGES C CXX)
set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_POSITION_INDEPENDENT_CODE ON)
set(CMAKE_CXX_VISIBILITY_PRESET hidden)
# Keep build-machine paths out of the embedded linker's diagnostics.
add_compile_options("-ffile-prefix-map=${CMAKE_SOURCE_DIR}=.")
include(CTest)
find_package(Threads REQUIRED)
find_package(PkgConfig REQUIRED)
# Stain provides its own JNI implementation. A cross build can use the
# Linux JDK headers without finding or linking a target JVM or AWT.
set(STAIN_JNI_INCLUDE_DIR "" CACHE PATH "Linux JDK include directory containing jni.h")
if(STAIN_JNI_INCLUDE_DIR)
    set(JNI_INCLUDE_DIRS "${STAIN_JNI_INCLUDE_DIR}" "${STAIN_JNI_INCLUDE_DIR}/linux")
else()
    find_package(JNI REQUIRED)
endif()
pkg_check_modules(PLATFORM REQUIRED IMPORTED_TARGET sdl3 vulkan egl glesv2 libzip libdeflate)
pkg_check_modules(WAYLAND_EGL REQUIRED IMPORTED_TARGET wayland-egl wayland-client)
pkg_check_modules(SESSION REQUIRED IMPORTED_TARGET libsecret-1 json-c)
include(host/linker.cmake)
# The linker can also come from an out-of-tree FetchContent cache.
target_compile_options(linker PRIVATE
    "-ffile-prefix-map=${stain_linker_SOURCE_DIR}=./_deps/stain_linker-src"
    -ffunction-sections -fdata-sections $<$<CONFIG:Release>:-Os>)
# Optimize startup, configuration and the optional web UI for size. Keep
# the frame, audio and JNI paths at the normal Release optimization level.
set_source_files_properties(
    host/activity.cc host/loader.cc host/main.cc host/preferences.cc
    host/connectivity.cc host/session.cc host/session_data.cc host/rejoin.cc
    host/web_bus.cc host/webview.cc
    PROPERTIES COMPILE_OPTIONS "$<$<CONFIG:Release>:-Os>")
include(host/audio.cmake)
# Keep the generated header and archive together for each target ABI.
set(STAIN_RUNTIME_DIR "${CMAKE_SOURCE_DIR}/build" CACHE PATH "Directory containing runtime.h and libstain_runtime.a")
add_library(stain_blood STATIC IMPORTED)
set_target_properties(stain_blood PROPERTIES
    IMPORTED_LOCATION "${STAIN_RUNTIME_DIR}/libstain_runtime.a"
    INTERFACE_INCLUDE_DIRECTORIES "${STAIN_RUNTIME_DIR}")
add_library(stain_profile STATIC host/profile.cc host/gpu_profile.cc)
target_link_libraries(stain_profile PRIVATE ${CMAKE_DL_LIBS})
target_compile_options(stain_profile PRIVATE -Wall -Wextra -ffunction-sections -fdata-sections)
add_library(platform INTERFACE)
target_include_directories(platform INTERFACE host ${JNI_INCLUDE_DIRS})
target_link_libraries(platform INTERFACE Threads::Threads PkgConfig::PLATFORM stain_audio_headers stain_profile ${CMAKE_DL_LIBS})
target_compile_options(platform INTERFACE -Wall -Wextra -ffunction-sections -fdata-sections)
# Standalone display and meter tests omit the native event loop callbacks.
target_link_options(platform INTERFACE -Wl,--gc-sections)
add_library(stain_display STATIC host/display.cc)
target_link_libraries(stain_display PRIVATE platform PkgConfig::WAYLAND_EGL stain_blood)
add_library(stain_session STATIC host/session.cc host/session_data.cc host/keyring.cc host/rejoin.cc
    host/web_bus.cc host/webview.cc)
target_link_libraries(stain_session PRIVATE platform PkgConfig::SESSION)
add_executable(stain-runtime host/main.cc host/platform.cc host/preferences.cc host/assets.cc host/texture.cc
    host/activity.cc host/audio.cc host/audio_device.cc host/bionic.cc host/looper.cc host/jni_vm.cc host/ime.cc host/java.cc
    host/input.cc host/frames.cc host/connectivity.cc host/fmod.cc)
target_link_libraries(stain-runtime PRIVATE platform stain_loader stain_display stain_session stain_blood)
# Compress relative relocations only when the target glibc and linker support DT_RELR.
include(CheckCXXSourceCompiles)
include(CMakePushCheckState)
cmake_push_check_state(RESET)
set(CMAKE_REQUIRED_LINK_OPTIONS "-Wl,-z,pack-relative-relocs")
check_cxx_source_compiles("
    #include <features.h>
    #if !__GLIBC_PREREQ(2, 36)
    #error DT_RELR requires glibc 2.36
    #endif
    int main() { return 0; }" STAIN_HAVE_RELR FAIL_REGEX "pack-relative-relocs.*ignored")
cmake_pop_check_state()
if(STAIN_HAVE_RELR)
    target_link_options(stain-runtime PRIVATE -Wl,-z,pack-relative-relocs)
endif()
if(BUILD_TESTING)
    # Run measurements explicitly on an idle machine. Only check the policy in CTest.
    add_executable(stain-latency tests/latency.cc host/looper.cc)
    target_link_libraries(stain-latency PRIVATE platform stain_display)
    add_test(NAME pacing COMMAND stain-latency --check)
    set_tests_properties(pacing PROPERTIES TIMEOUT 20 ENVIRONMENT "SDL_AUDIODRIVER=dummy;SDL_VIDEODRIVER=dummy")
    add_executable(stain-gpu EXCLUDE_FROM_ALL tests/gpu.cc)
    target_link_libraries(stain-gpu PRIVATE platform stain_display)
    function(stain_test name)
        add_executable(${name} ${ARGN})
        target_link_libraries(${name} PRIVATE platform)
        target_compile_options(${name} PRIVATE -UNDEBUG)
        add_test(NAME ${name} COMMAND ${name})
        set_tests_properties(${name} PROPERTIES TIMEOUT 20 ENVIRONMENT "SDL_AUDIODRIVER=dummy;SDL_VIDEODRIVER=dummy")
    endfunction()
    stain_test(looper tests/test_looper.cc host/looper.cc)
    stain_test(display tests/display.cc)
    target_link_options(display PRIVATE -Wl,--wrap=SDL_SetWindowFullscreen -Wl,--wrap=SDL_GetTicks
        -Wl,--wrap=SDL_GetTicksNS)
    target_link_libraries(display PRIVATE stain_display stain_blood PkgConfig::WAYLAND_EGL)
    stain_test(egl_imports tests/egl_imports.cc)
    target_link_libraries(egl_imports PRIVATE stain_display stain_blood)
    target_link_options(egl_imports PRIVATE -Wl,--wrap=eglGetProcAddress)
    add_test(NAME egl_imports_capped COMMAND egl_imports capped)
    stain_test(configuration tests/configuration.cc)
    target_link_libraries(configuration PRIVATE stain_display stain_blood)
    stain_test(frames tests/frames.cc host/frames.cc)
    stain_test(profile tests/profile.cc)
    stain_test(gpu_profile tests/gpu_profile.cc)
    target_link_libraries(profile PRIVATE PkgConfig::SESSION)
    target_link_libraries(frames PRIVATE stain_blood)
    add_test(NAME frames_smoke COMMAND frames smoke)
    add_test(NAME frames_disabled COMMAND frames disabled)
    stain_test(runtime tests/runtime.cc)
    target_link_libraries(runtime PRIVATE stain_blood)
    stain_test(bionic tests/bionic.cc host/bionic.cc)
    stain_test(preferences tests/preferences.cc host/preferences.cc)
    stain_test(asset_paths tests/asset_paths.cc host/platform.cc host/preferences.cc host/assets.cc host/texture.cc)
    target_link_libraries(asset_paths PRIVATE stain_blood)
    stain_test(texture tests/texture.cc host/texture.cc)
    stain_test(jni tests/test_vm.cc host/jni_vm.cc host/ime.cc)
    stain_test(ime tests/ime.cc host/ime.cc host/jni_vm.cc)
    stain_test(activity tests/activity.cc host/activity.cc host/looper.cc host/jni_vm.cc host/ime.cc)
    target_link_libraries(activity PRIVATE stain_session)
    stain_test(audio tests/test_audio.cc host/audio.cc host/audio_device.cc)
    target_link_options(audio PRIVATE -Wl,--wrap=SDL_OpenAudioDeviceStream)
    stain_test(input tests/test_input.cc host/input.cc)
    stain_test(java_adapter tests/java.cc host/java.cc host/jni_vm.cc host/ime.cc
        host/fmod.cc host/audio_device.cc)
    target_link_options(java_adapter PRIVATE -Wl,--wrap=SDL_PutAudioStreamData
        -Wl,--wrap=SDL_OpenAudioDeviceStream -Wl,--wrap=SDL_DestroyAudioStream)
    target_link_libraries(java_adapter PRIVATE stain_session stain_blood)
    stain_test(rejoin tests/rejoin.cc host/rejoin.cc)
    stain_test(webview tests/webview.cc host/webview.cc)
    target_link_libraries(webview PRIVATE PkgConfig::SESSION)
    stain_test(web_bus tests/web_bus.cc host/web_bus.cc host/rejoin.cc host/jni_vm.cc)
    target_link_libraries(web_bus PRIVATE PkgConfig::SESSION)
    stain_test(session tests/session.cc host/jni_vm.cc)
    target_link_libraries(session PRIVATE stain_session)
    add_executable(keyring tests/keyring.cc)
    target_link_libraries(keyring PRIVATE platform stain_session)
    target_compile_options(keyring PRIVATE -UNDEBUG)
    add_test(NAME keyring COMMAND ${CMAKE_SOURCE_DIR}/tests/test_keyring.sh $<TARGET_FILE:keyring>)
    set_tests_properties(keyring PROPERTIES TIMEOUT 25 SKIP_RETURN_CODE 77)
endif()
