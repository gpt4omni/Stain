# Experimental ARM64 AppImage

Stain 0.5.1 for Linux ARM64 is **experimental**. We have not run this
build on ARM64. The launcher requests Android `arm64-v8a` packages, checks
their signatures and stores them in `packages-arm64` to keep the ARM64
and x86-64 caches separate.

## Compatibility

The Android linker now uses the host page size to map libraries on both
4 KiB and 16 KiB systems. Run `getconf PAGESIZE` on the target machine to
check its page size in bytes (`4096` or `16384`).

Startup can still fail. On 16 KiB hosts, the linker rejects libraries
that require a single page to be both writable and executable. AArch64
TLS descriptor relocations remain unsupported on either page size.

## Cross-build on x86-64 Linux

Follow the [build prerequisites](build.md). Install Clang, LLVM utilities,
LLD, GNU binutils (`readelf`), bsdtar, wayland-scanner and curl. Set
`JAVA_HOME` to Temurin 17.0.21.1+2 and `STAIN_JNI_INCLUDE_DIR` to the
include directory of a Linux JDK 21. Put `ld.lld` on `PATH`.

Run `bin/build-arm64` from a fresh checkout. It uses pinned Debian trixie
packages and runs `readelf` on the staged binaries to check 16 KiB alignment
of load segments and the end of each GNU RELRO region. These checks do
not run any ARM64 code. The resulting AppImage is
`dist/arm64-experimental/Stain-0.5.1-aarch64.AppImage`.
