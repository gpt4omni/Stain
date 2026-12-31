include(FetchContent)

# The Android linker and both of its source trees are fixed by this git tree.
FetchContent_Declare(stain_linker
    GIT_REPOSITORY https://github.com/minecraft-linux/mcpelauncher-linker.git
    GIT_TAG 1ac3ea6c1cf4f73a84d73f0bff510fba94a7d0f2
    GIT_SUBMODULES bionic core
    GIT_SUBMODULES_RECURSE FALSE
    UPDATE_DISCONNECTED TRUE)
FetchContent_MakeAvailable(stain_linker)

if(CMAKE_SYSTEM_NAME STREQUAL "Linux" AND CMAKE_SYSTEM_PROCESSOR MATCHES "^(aarch64|arm64|AARCH64|ARM64)$")
    # Keep the pinned checkout reusable by other targets and out-of-tree builds.
    find_package(Git REQUIRED)
    set(phdr_source "${stain_linker_SOURCE_DIR}/bionic/linker/linker_phdr.cpp")
    set(phdr_patch "${CMAKE_CURRENT_LIST_DIR}/../packaging/arm64/linker-pages.patch")
    set(phdr_work "${CMAKE_CURRENT_BINARY_DIR}/arm64-linker")
    set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS "${phdr_patch}")
    configure_file("${phdr_source}" "${phdr_work}/input/linker_phdr.cpp" COPYONLY)
    execute_process(COMMAND "${GIT_EXECUTABLE}" apply --no-index -p3 "${phdr_patch}"
        WORKING_DIRECTORY "${phdr_work}/input" COMMAND_ERROR_IS_FATAL ANY)
    configure_file("${phdr_work}/input/linker_phdr.cpp" "${phdr_work}/linker_phdr.cpp" COPYONLY)
    set_source_files_properties("${phdr_source}" TARGET_DIRECTORY linker PROPERTIES HEADER_FILE_ONLY ON)
    set_source_files_properties("${phdr_work}/linker_phdr.cpp" TARGET_DIRECTORY linker PROPERTIES
        INCLUDE_DIRECTORIES "${stain_linker_SOURCE_DIR}/bionic/linker"
        COMPILE_OPTIONS "-ffile-prefix-map=${phdr_work}=./_deps/stain_linker-src/bionic/linker")
    target_sources(linker PRIVATE "${phdr_work}/linker_phdr.cpp")
endif()

find_package(PkgConfig REQUIRED)
pkg_check_modules(STAIN_ELF REQUIRED IMPORTED_TARGET libelf)
add_library(stain_loader STATIC "${CMAKE_CURRENT_LIST_DIR}/loader.cc")
target_compile_features(stain_loader PRIVATE cxx_std_20)
target_include_directories(stain_loader PUBLIC "${CMAKE_CURRENT_LIST_DIR}")
target_link_libraries(stain_loader PRIVATE linker PkgConfig::STAIN_ELF ${CMAKE_DL_LIBS} m)

if(BUILD_TESTING)
    add_subdirectory("${CMAKE_CURRENT_LIST_DIR}/../tests/loader" "${CMAKE_CURRENT_BINARY_DIR}/loader-test")
endif()
