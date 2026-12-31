# Linux ARM64 and Fedora Asahi Remix

Stain 0.5.1 ARM64 build 2 targets Linux on 64-bit Arm with 4 KiB or 16 KiB
pages. **Experimental.** We cross-compiled the packages on x86-64 and ran
the command-line help under QEMU. We have no results for startup, graphics
or gameplay on Apple Silicon. The stable x86-64 packages are separate.

## Run on Apple Silicon

Use a Linux desktop such as [Fedora Asahi Remix](https://asahilinux.org/fedora/)
on a supported Mac. This build runs natively on Linux. It has no macOS binary.
Keep the default Wayland session and the distribution's graphics drivers.
[Asahi uses 16 KiB pages](https://asahilinux.org/docs/sw/broken-software/).
There is no need to change kernels.

Get one package from [ARM64 build 2](https://github.com/gpt4omni/Stain/releases/tag/v0.5.1-arm64.2).
The system check prints the architecture and page size, asks the system
loader to resolve the player's libraries and checks Python and GTK. It
leaves Roblox closed and can run before the first download.

### AppImage

```sh
chmod +x Stain-0.5.1-aarch64.AppImage
./Stain-0.5.1-aarch64.AppImage doctor --system
./Stain-0.5.1-aarch64.AppImage
```

### Archive without FUSE

If the AppImage cannot mount, use the archive instead. Keep the extracted
directory together and start it through `AppRun`.

```sh
tar -xzf Stain-0.5.1-aarch64.tar.gz
cd Stain-0.5.1-aarch64
./AppRun doctor --system
./AppRun
```

The first time you press **Open**, Stain requests the Android `arm64-v8a`
package and verifies its signature. The ARM64 package cache and update
timestamp live in `packages-arm64` and `last-check-arm64`. Existing launcher
preferences and player profiles stay in place.

## If startup fails

- Expect `aarch64` and `16384` on Asahi. A page size of `4096` also works
  with the loader. A different architecture needs a matching package.
- Use glibc 2.38+, libstdc++ with GLIBCXX_3.4.31, libgcc, libelf, libgcrypt,
  GLib, Wayland, EGL, GLES and the Vulkan loader. The system check reports
  missing runtime libraries. Update your distribution's packages first.
- The desktop launcher uses `/usr/bin/python3` 3.11+, PyGObject and GTK 4.
  If the GTK check warns on Fedora, install `python3-gobject` and `gtk4`
  using [the PyGObject instructions](https://pygobject.gnome.org/getting_started.html#fedora).
  The `play` command skips the graphical launcher.
- The check covers shared library resolution. It cannot verify the GPU,
  a game session or a future Android release. If reporting a failure, include
  the Mac model, distro version, `doctor --system` output and first error.
  Remove account details, personal paths and tokens.

## Compatibility and build notes

The linker uses the host page size. On larger pages it tries compatible
positions for older 4 KiB segments and rejects layouts that require a
writable and executable page. AArch64 TLS descriptor relocations remain
unsupported. The player uses the system C++ runtime and libelf so Mesa and
LLVM can load their matching versions. The package includes libcrypto.so.3
for libzip.

To cross-build on x86-64 Linux, follow the [build prerequisites](build.md).
Install Clang, LLVM utilities, LLD, GNU binutils (`readelf`), bsdtar,
wayland-scanner and curl. Set `JAVA_HOME` to Temurin 17.0.21.1+2 and
`STAIN_JNI_INCLUDE_DIR` to the include directory of a Linux JDK 21. Put
`ld.lld` on `PATH`.

Run `bin/build-arm64`. It uses pinned Debian trixie packages. The build
checks each staged ELF and the AppImage runtime for AArch64, 16 KiB load
segment alignment and aligned GNU RELRO endpoints. Find the AppImage and
the tar.gz archive in `dist/arm64-experimental/`.
