# Linux ARM64 and Fedora Asahi Remix

Stain 0.7.0 ARM64 build 1 targets Linux on 64-bit Arm with 4 KiB or 16 KiB
pages. **Experimental.** The x86-64 and ARM64 downloads are separate.
This is a cross-build. We have not verified gameplay on Apple Silicon.

## Run on Apple Silicon

Use a Linux desktop such as [Fedora Asahi Remix](https://asahilinux.org/fedora/)
on a supported Mac. This build runs natively on Linux. It has no macOS binary.
Keep the default Wayland session and the distribution's graphics drivers.
[Asahi uses 16 KiB pages](https://asahilinux.org/docs/sw/broken-software/).
There is no need to change kernels.

Get one package from [ARM64 build 1](https://github.com/gpt4omni/Stain/releases/tag/v0.7.0-arm64.1).
The system check prints the architecture and page size, asks the system
loader to resolve the player's libraries and checks Python and GTK. It
leaves Roblox closed and can run before the first download. For more
details, run the same package with `diagnostics --json`.

### AppImage

```sh
chmod +x Stain-0.7.0-aarch64.AppImage
./Stain-0.7.0-aarch64.AppImage doctor --system
./Stain-0.7.0-aarch64.AppImage --install-desktop
./Stain-0.7.0-aarch64.AppImage
```

### Archive without FUSE

If the AppImage cannot mount, use the archive instead. Keep the extracted
directory together and start it through `AppRun`.

```sh
tar -xzf Stain-0.7.0-aarch64.tar.gz
cd Stain-0.7.0-aarch64
./AppRun doctor --system
./AppRun --install-desktop
./AppRun
```

The optional `--install-desktop` step adds **Stain** and its red icon to your
application menu. Put the package in a permanent location first. Run the
command again after moving or updating it. Stain leaves unrelated or edited
shortcuts alone. If the old icon stays pinned, unpin it and pin the new entry.

The first time you press **Open**, Stain requests the Android `arm64-v8a`
package and verifies its signature. The ARM64 package cache and update
timestamp live in `packages-arm64` and `last-check-arm64`. Existing launcher
preferences and player profiles stay in place. For a manual import, use a
universal APK or supply the ARM64 split with the matching base, for example
`./AppRun import base.apk split_config.arm64_v8a.apk`.

## Updating Stain

The AppImage launcher checks for Stain updates once a day. Open **Stain
updates** to turn **Install automatically** on or off. The updater needs
`gpgv` or `gpgv2` to verify releases. You can check without installing an
update, then install it with the player closed.

```sh
./Stain-0.7.0-aarch64.AppImage update --check
./Stain-0.7.0-aarch64.AppImage update
```

Reopen the launcher after installing. For the tar.gz archive, download
the new archive, extract it in a new directory and run
`./AppRun --install-desktop` there if you use the shortcut.
The `sync` command updates the Android player separately.

## Display and input

Start windowed. **Settings → Display → Resolution → Logical** is the ARM64 default.
At 2× scaling it uses one quarter as many base pixels as **Native**. Choose
**Native** to use the panel's full density or **Stretch** to choose a
fixed size. **Render scale** applies to the size you choose. For example,
`./AppRun play --resolution 1280x960 --scale 75` draws at 960 × 720 on
Wayland and stretches the result to fit the window.

Use **F11** or **Left Alt+Enter** to switch window modes. One Asahi tester
reported a frozen screen after forcing fullscreen in an earlier build.
The cause is unknown. Avoid forcing a mode switch with desktop shortcuts.
If you experienced that freeze, stay windowed for now.

Scroll follows the desktop setting. Press **/** or select the chat field
to type on Wayland. Close the editor with **Esc** to resume movement.
See the [player guide](guide.md#game-pages-and-servers) for server lists.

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
- For game pages and server lists, install
  [webkitgtk6.0](https://packages.fedoraproject.org/pkgs/webkitgtk/webkitgtk6.0/)
  on Fedora. The GTK 3 port with WebKit2 4.1 and Soup 3 also works.
- The check covers shared library resolution. It cannot verify the GPU,
  a game session or a future Android release. If reporting a failure, include
  the Mac model, distro version, `doctor --system` output and first error.
  Remove account details, personal paths and tokens.

## Compatibility and build notes

The linker uses the host page size. On larger pages it tries compatible
positions for older 4 KiB segments and rejects layouts that require a
writable and executable page. Large, aligned regions inside segments can
stay file-backed even when their edges require a copy. AArch64 TLS descriptor relocations remain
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
