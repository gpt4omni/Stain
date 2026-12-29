# Experimental ARM64 AppImage

This Linux ARM64 build is **untested**. The v0.5.0 release remains x86-64.
The launcher requests Android arm64-v8a and uses `packages-arm64` to keep
the two package caches separate. It preserves Android signature checks.

On x86-64 Linux, follow the [build prerequisites](build.md). Install
Clang, LLVM utilities, LLD, bsdtar, wayland-scanner and curl. Set
`JAVA_HOME` to Temurin 17.0.21.1+2 and `STAIN_JNI_INCLUDE_DIR` to the
include directory of a Linux JDK 21. Put `ld.lld` on `PATH`.

Run `bin/build-arm64` from a fresh checkout to cross-build with the pinned
Debian trixie packages. Output goes to `dist/arm64-experimental/`.

The Android linker assumes 4 KiB pages and lacks support for AArch64
TLS descriptor relocations. Either limitation could prevent startup.
