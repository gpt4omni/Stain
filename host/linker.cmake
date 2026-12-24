include(FetchContent)

# The Android linker and both of its source trees are fixed by this git tree.
FetchContent_Declare(stain_linker
    GIT_REPOSITORY https://github.com/minecraft-linux/mcpelauncher-linker.git
    GIT_TAG 1ac3ea6c1cf4f73a84d73f0bff510fba94a7d0f2
    GIT_SUBMODULES bionic core
    GIT_SUBMODULES_RECURSE FALSE
    UPDATE_DISCONNECTED TRUE)
FetchContent_MakeAvailable(stain_linker)

find_package(PkgConfig REQUIRED)
pkg_check_modules(STAIN_ELF REQUIRED IMPORTED_TARGET libelf)
add_library(stain_loader STATIC "${CMAKE_CURRENT_LIST_DIR}/loader.cc")
target_compile_features(stain_loader PRIVATE cxx_std_20)
target_include_directories(stain_loader PUBLIC "${CMAKE_CURRENT_LIST_DIR}")
target_link_libraries(stain_loader PRIVATE linker PkgConfig::STAIN_ELF ${CMAKE_DL_LIBS} m)

if(BUILD_TESTING)
    add_subdirectory("${CMAKE_CURRENT_LIST_DIR}/../tests/loader" "${CMAKE_CURRENT_BINARY_DIR}/loader-test")
endif()
