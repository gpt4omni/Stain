# Stain host dependencies

The [notice file](NOTICE) contains the license texts and attributions for
the following sources fetched during the build. The upstream trees retain
their per-file notices.

| Source | Revision | Use |
| --- | --- | --- |
| [mcpelauncher-linker](https://github.com/minecraft-linux/mcpelauncher-linker/tree/1ac3ea6c1cf4f73a84d73f0bff510fba94a7d0f2) | `1ac3ea6c1c` | Generic Android ELF linker interface, MIT |
| [android_bionic](https://github.com/minecraft-linux/android_bionic/tree/081b55b1f45745b1e6f93c49b3831107542a426d) | `081b55b1f4` | Android linker, libdl and selected libc sources and headers, BSD, ISC and Apache 2.0 |
| [android_core](https://github.com/minecraft-linux/android_core/tree/0235714fbf5593df145e8f991f82c5926c2df2df) | `0235714fbf` | Android base utilities, logging and ZIP support, Apache 2.0 |
| [Android frameworks/wilhelm](https://android.googlesource.com/platform/frameworks/wilhelm/+/5674f27e4c8333495518d07a676d0664d92fd74d/include/SLES/) | `5674f27e4c` | Khronos OpenSL ES declarations and Apache 2.0 Android extensions |

[linker.cmake](linker.cmake) builds the linker and its submodules as a
static library. [audio.cmake](audio.cmake) retrieves five headers for the
OpenSL ES interface. Stain implements PCM playback with SDL3.

System libraries and tools are supplied separately by the build environment.
See the [build requirements](../docs/build.md#build-and-install).
