cmake_minimum_required(VERSION 3.20)

# Also runnable on its own via cmake -S tests/loader -B build/loader-test.
if(CMAKE_CURRENT_SOURCE_DIR STREQUAL CMAKE_SOURCE_DIR)
    project(stain_loader_test LANGUAGES C CXX)
    enable_testing()
    set(BUILD_TESTING OFF) # Avoid re-adding this directory in linker.cmake.
    include(../../host/linker.cmake)
endif()

# Supply the guest's link-time dependencies using NDK SONAMEs and versions.
# The loader must resolve the imports itself, without loading these files.
foreach(lib IN ITEMS android dl m c)
    add_library(loader_fixture_${lib} SHARED fixture.c)
    set_target_properties(loader_fixture_${lib} PROPERTIES OUTPUT_NAME "${lib}")
    target_compile_definitions(loader_fixture_${lib} PRIVATE "FIXTURE_${lib}")
    target_link_options(loader_fixture_${lib} PRIVATE -nostdlib)
    if(NOT lib STREQUAL "android")
        target_link_options(loader_fixture_${lib} PRIVATE
            "-Wl,--version-script=${CMAKE_CURRENT_SOURCE_DIR}/fixture.map")
    endif()
endforeach()

add_library(loader_guest SHARED guest.c)
target_compile_options(loader_guest PRIVATE -fno-builtin)
target_link_options(loader_guest PRIVATE -nostdlib)
target_link_libraries(loader_guest PRIVATE
    loader_fixture_android loader_fixture_dl loader_fixture_m loader_fixture_c)
set_target_properties(loader_guest PROPERTIES SKIP_BUILD_RPATH TRUE)

add_executable(loader_test check.cc)
add_dependencies(loader_test loader_guest)
target_link_libraries(loader_test PRIVATE stain_loader)
add_test(NAME android-loader COMMAND loader_test "$<TARGET_FILE:loader_guest>")
