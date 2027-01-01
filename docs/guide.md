# Stain player guide

For the quick install, see the [README](../README.md#install).

For Flatpak, replace `stain` in these examples with
`flatpak run io.github.gpt4omni.Stain`. For the AppImage, use
`./Stain-0.7.0-x86_64.AppImage` or `./Stain-0.7.0-aarch64.AppImage`
according to your architecture.
For a one-time Flatpak import from Downloads, grant read access for that command.

```sh
flatpak run --filesystem=xdg-download:ro io.github.gpt4omni.Stain import "$HOME/Downloads/base.apk"
```

## Install the client and launch

Choose one package source. Use `stain sync` to check the third-party APKPure
mirror, or import an official APK from disk.

```sh
stain import base.apk
```

If the native engine comes in a separate APK, use
`stain import base.apk split_config.x86_64.apk` on x86-64 or
`stain import base.apk split_config.arm64_v8a.apk` on ARM64. Both files
must belong to the same release. Run `stain doctor` to check the local installation,
then open **Stain** or run `stain` in a terminal.

| Command | Purpose |
| --- | --- |
| `stain` or `stain launcher` | Open the launch screen and check for [Stain updates](#update-stain) if enabled. |
| `stain update --check` | Check for a signed Stain release without installing it. |
| `stain update` | Install a newer signed Stain release on a supported native install or AppImage. |
| `stain sync` | Check for a newer Roblox package. |
| `stain play` | Start the player directly. |
| `stain rejoin` | Try the [last selected public server](#rejoin-a-public-server). |
| `stain flags list` | List the supported [FastFlag names](#fastflags) and your local overrides. |
| `stain shaders list` | Show [shader presets](#optional-shaders) and local effects. |
| `stain diagnostics [--json]` | Print an [offline summary](#offline-diagnostics) of your setup and saved measurements. |
| `stain smoke` | Run a 15-second startup test in a separate profile. |
| `stain meter` | Launch with [frame timing](../meter/README.md) enabled. |
| `stain profile` | Record both frame timing and per-interval performance data. |
| `stain analyze [FILE [FILE]]` | Summarize the newest profile, open a specific run or compare two runs. |
| `stain report` | Print the latest timing window as JSON, including menus. |
| `stain report game` | Print the last archived game sample as JSON. |
| `stain assets` | Time the mapped asset reader and verify every asset. |
| `stain assets zip` | Repeat with the ZIP reader as a baseline. |
| `stain doctor` | Check for the runtime, installer and current package receipt. |

The launcher opens in **Split**. Select the gear, then **General → Theme**
and **Save** to switch to Rift, Afterimage, Draft or Weave. **Cancel**
discards unsaved edits on the settings tabs. The launcher saves preferences
in `$XDG_CONFIG_HOME/stain/launcher.json` (normally
`~/.config/stain/launcher.json`). **Open** applies them on every launch.

Direct commands and desktop shortcuts use their own arguments. For one
launch, pass any of these options once to `play`, `rejoin`, `meter`, `profile`
or `smoke` in any order. Use whole numbers without leading zeros.

| Option | Value |
| --- | --- |
| `--fps` | 30–4000. Omit for the in-game limit. |
| `--background-fps` | `off` or 15–240 when the window loses focus. |
| `--resolution` | `native`, `logical` or a size like `1280x960`. |
| `--scale` | 25–100 percent of the selected base size. |
| `--arrows` | `camera` or `game` for the left and right arrows. |
| `--arrow-speed` | 25–500 percent in camera mode. The default is 200. |
| `--volume` | 0–100 percent. The default is 100. |

For example, `stain play --fps 240 --background-fps 30 --volume 60`
sets two frame limits and lowers Stain's volume for one session.

With no valid Roblox installation, starting the player triggers a sync. After a
successful sync or import, normal launches wait 24 hours before checking
again. If an automatic update check fails, Stain can use the previous
installation while its receipt still matches.

The [updater](../tools/packages.py) uses Android apksig in release packages and SDK tools in native installs to check APK
signatures against pinned signing certificates, the package name, version
and split. It checks that the native library's ELF header matches the
architecture of your Stain build and rejects
downgrades. On launch, the [Blood launcher](../src/main.blood) checks the size,
modification time and inode of the base APK and extracted library against
the installation receipt. That fast check cannot authenticate local edits.

Stain stores packages, the `player/` and `smoke/` profiles and timing reports
under `$XDG_DATA_HOME/stain`, defaulting to `~/.local/share/stain`. Only one
process can run each profile at a time. **Stain** and **Stain Meter** share
the player profile. Smoke tests use separate XDG directories for data,
cache, configuration and state. The AppImage and native installations use your user permissions.
The Flatpak keeps its own data under
`~/.var/app/io.github.gpt4omni.Stain/data/stain`. Keep profiles and logs private.

## Update Stain

For a first upgrade from 0.6 or earlier, install 0.7 in the same format.
Select the download arrow beside Minimize to see the update status.
Updates leave your player data and launcher preferences in place.

**AppImage and native Linux installs** check GitHub when you open the
launcher. A successful check is good for 24 hours. Turn off **Install
automatically** to check on demand with **Check and install**. The setting
applies to both formats in the same user account. Direct launches such as
`stain play` skip the Stain check. The Roblox package check runs separately.

Stain verifies the release manifest with `gpgv` from GnuPG, then checks the
download's size and SHA-256 digest. Keep your AppImage in a writable directory.
An update replaces the file **at its existing path**, so the filename can
still contain the old version. Open the download arrow to see the version
you are running. ARM64 AppImages follow the experimental ARM64 channel.

If you start playing before a download finishes, Stain can save the signed
update for your next launch. It verifies the saved files again before
installing. Reopen the launcher after installation. If the updater reports an
error, close the player and run `stain update --check` or check the folder
permissions. Native updates require a standard x86-64 `bin/install` layout,
the installation receipt and unmodified files. Update custom builds and
unpacked archives from their source.

**Flatpak** uses its own signed repository. Choose **Check now** in the
launcher and **Install update** when available, or use your desktop's
software center. Desktop policy controls automatic Flatpak updates. You
can also run this command from a terminal outside the sandbox.

```sh
flatpak update --user io.github.gpt4omni.Stain
```

### If the first Roblox install fails

Wait for any other install to finish. Press **Open** to retry, or run
`stain sync` in a terminal to retry with more detail. Keep your profile
and package files in place.

| Launcher message | What to check |
| --- | --- |
| Download failed | Check your internet connection. |
| TLS connection failed | Check the system clock and update your system’s trusted certificates. |
| APKPure couldn’t supply Roblox | The mirror may be unavailable or lack a compatible build. Retry later or [import an official APK](#install-the-client-and-launch). |
| APK verification failed or Roblox package error | Import an unmodified official Roblox APK. For split packages, pass the base APK first, then the split for your CPU from the same release. |
| Missing APK tools | For native installs, install Android SDK Build Tools and Java 17+. All release packages include the verifier. |
| Couldn’t save Roblox | Check free space and write access to the Stain data directory above. |

### Stay signed in

Sign in once in Stain after upgrading. Stain and Stain Meter share one
**Stain sign-in** entry in your desktop keyring. The [session adapter](../host/session.cc)
saves the client's sign-in cookie and account fields together. It never
saves your password. An empty `.remember-sign-in` file in the player
profile lets Stain know it can look up the entry. Smoke runs skip the keyring.

This requires a running Secret Service provider, such as GNOME Keyring,
with its default collection unlocked. If the keyring is unavailable, Stain
can run without saving a sign-in. There is no plaintext fallback. Unlock
the keyring and relaunch Stain to use an existing saved session.

Sign out in Roblox to disable restoration and delete the saved entry. If
the keyring is locked during sign-out, Stain disables restoration and
the old item may remain in the keyring. You can remove it with your
desktop's keyring manager. Expired or revoked sessions require a new sign-in.

The startup and session handling follow the Android interfaces documented
by [Cordial](https://github.com/luohoa97/cordial/tree/aed936215a3ecad9306f4157f82af21d83410e8b/crates/cordial-runtime/src)
and [Mocktail](https://github.com/komaruworld/mocktail/blob/8423a4c43c4cfdce14510408c77b5239ebc49417/src/jnivm/jnivm.cc).
Stain uses its own keyring entries. The keyring integration test runs on
a temporary D-Bus session when `dbus-run-session`, `gdbus` and
`gnome-keyring-daemon` are installed.

## Game pages and servers

Select a game card to open its details. Scroll to **Servers** and select
**View**. Stain opens web content requested by the player in a separate
window. Press **Esc** or **Close** to return to Roblox. The list depends
on the experience and the servers your account can access.

The viewer uses the current sign-in for official Roblox pages. It uses
a temporary browser session and closes when you sign out or exit Stain.
For native installs and the AppImage, install the Python bindings for
Soup 3 and WebKitGTK 2.42 or later (WebKit 6.0 or WebKit2 4.1). Fedora
provides the [webkitgtk6.0 package](https://packages.fedoraproject.org/pkgs/webkitgtk/webkitgtk6.0/). Stain can
launch games without the viewer.

### Rejoin a public server

In the server list, go to **Other Servers** and click **Join** on a
public server. Once Roblox reports that the place loaded, Stain remembers
that selection. Press **Ctrl+Shift+J** on Home after leaving, or use
**Rejoin** in the launcher after closing the player. From a terminal, run
`stain rejoin`. The launcher uses your saved display and audio settings
and leaves recording off for Rejoin.

Roblox chooses whether the requested instance is still available. It can
fill up, shut down or redirect you. Stain verifies the place loaded and
cannot confirm which instance Roblox ultimately assigned. The regular
**Play** button doesn't tell Stain the instance ID, so loading a game that
way clears the previous selection. Private access codes are never saved
for Rejoin. Signing out or switching accounts also clears the selection.

The record contains only the place ID and public instance ID in
`player/last-server` under Stain's data directory. Delete that file while
the player is closed to forget the selection.

## Keyboard and sound

<img src="split-general.png" width="560" alt="General settings with Stain volume, arrow speed, recording and theme">

In a game, hold the interaction key until the prompt completes. Stain
sends a single press for the duration of a hold and releases held keys
when the window loses focus or the keyboard disconnects. Text fields still
use desktop key repeat.

Press **F11** by itself or **Left Alt+Enter** to toggle fullscreen. Allow the desktop to finish
resizing the window. Avoid forcing fullscreen with desktop shortcuts.

Game audio follows the default desktop output. Adjust **Volume** on the
**General** tab or use `stain play --volume 70`. **Ctrl+Shift+M** toggles mute
for the current session. The title shows **Stain · Muted** while the
shortcut is active. The mute and rejoin shortcuts leave text fields alone.

If a game is quiet, check
the Roblox volume and the Stain stream in your desktop mixer while the
game is running. For a one-time test on a system with PulseAudio support,
run `SDL_AUDIO_DRIVER=pulseaudio stain play`. If the audio server itself
restarts, reopen Stain to reconnect to it.

## Camera and frame rate

Hold the right mouse button to turn past the window edge. Release it to
return the pointer to the start of the drag. In first person and Shift
Lock, Stain follows the game's request to keep the pointer centered.
Switching away from the game releases the pointer.

By default, holding **←** or **→** on its own turns the camera at a speed
that follows your in-game **Camera Sensitivity**, including in Shift Lock.
Open **Settings → General → Arrow speed** to adjust only the keyboard
multiplier. The default is **200%**, twice the 0.5 camera speed. Choose
**100%** or run `stain play --arrow-speed 100` for the old rate.
For steering or other game controls, open **General**, set **Left/right arrows**
to **Game keys** and save.
For one launch, use `stain play --arrows game`.
The up and down arrows keep their usual behavior.

In a game, press **Esc** and open **Settings → Display & Graphics**.
Scroll past **Reduce motion** to **Maximum Frame Rate**. On build 24086
you can select **Default** or a limit from 60 to 240 FPS. Stain asks the
player to leave a loaded game on normal window close so it can save your
camera sensitivity and frame limit. A crash or forced exit can lose changes.

For a higher limit, choose **Settings → Display → FPS target** in the launcher.
The launcher remembers your selection, including the optional 3,000 and
4,000 FPS targets. For one launch, run `stain play --fps 2000` with any
whole number from 30 to 4000. Stain supplies the request through the player's
`FramerateCap` preference and preserves the previous in-game limit on
save unless you change it in the game. Select **In-game** to use your saved
in-game limit on future launches. Higher targets can increase heat and
power consumption. A target of 2,000 FPS allows 0.5 ms per frame.

Use **Display → Background FPS** to reduce GPU work when the window loses
focus. For example, `stain play --fps 240 --background-fps 30` returns to
the 240 target as soon as the window regains focus. Background limiting is
off by default. It can slow rendering in the background but doesn't pause
a multiplayer game or raise an existing lower cap.

At targets above 500 FPS, Stain briefly paces frames to let the avatar
fade out in first person and become visible again on the way back out.
This covers wheel zoom while turning with the right mouse button, Shift
Lock and keyboard zoom with **I** and **O**. The temporary 240 FPS limit
ends 0.55 seconds after the last qualifying zoom action. Your saved frame
rate stays the same.

The OpenGL ES fallback normally waits one display refresh per frame.
When your target exceeds the display's reported refresh rate, Stain asks
EGL to skip that wait on the first window bind. Targets above 240 FPS
always request this, even if the refresh rate is unknown. The driver can enforce a
[minimum swap interval](https://github.com/KhronosGroup/EGL-Registry/blob/main/sdk/docs/man/eglSwapInterval.xml).
Stain leaves subsequent in-game changes alone. Vulkan uses its own
presentation settings.

## Try a lower render resolution

On a high-density Wayland desktop, **Settings → Display → Resolution → Logical**
uses the desktop window's dimensions as the base resolution. At 2× density,
a 1280×720 window uses a 1280×720 base instead of 2560×1440. **Native**
uses full display density. ARM64 defaults to Logical and x86-64 defaults
to Native. You can override the choice for one launch with
`stain play --resolution logical` or `stain play --resolution native`.

**Render scale** applies to that base resolution.
On Wayland, run `stain play --scale 75` or choose **Play at 75% render scale**
from Stain's desktop menu. Stain keeps the same window size and adjusts
Android display density so controls keep their apparent size, subject to
pixel rounding. At 1920×1080, 75% requests a 1440×810 render target,
about 44% fewer pixels. Text and fine details may look softer. The setting
doesn't change the client's frame limit.

`--scale` accepts a whole percentage from 25 to 100 for one launch.
Omit it to return to 100%. Scaling requires SDL3 to obtain a viewport from
a Wayland compositor with `wp_viewporter` support. If you request scaling on
X11 or Stain cannot set up the scaled surface, it warns and uses the base
resolution.

### True stretch

Open **Settings → Display → Resolution → Stretch**. Choose a preset or
enter a width from 320 to 7680 and a height from 180 to 4320. Set
**Render scale** to 100% for the exact dimensions. Select **Save** and
**Open**, then press **F11** for fullscreen.

```sh
stain meter --resolution 1280x960 --scale 75
```

The example requests a 960×720 game buffer. Stain keeps that size as you
resize and stretches the image across the entire Wayland window. A square
looks wider on a 16∶9 screen with this 4∶3 buffer. Horizontal and vertical
pointer coordinates follow their respective axes. Choose **Native** or
**Logical** to follow the window's aspect ratio again.

On X11, on Wayland without `wp_viewporter`, or if the scaled surface fails
to open, Stain uses the window's pixel size. On ARM64, Stretch keeps the
window at logical density even during fallback. Only **Native** requests
the display's full pixel density.

To check the result, run `stain report` in a second terminal and wait for
`sample_current` to be `true`. Compare `render_width` and `render_height`
with the submitted `buffer_width` and `buffer_height`. The window's
`output_width` and `output_height` can differ. After a resize the previous
sample can remain visible until another two frames arrive.

### Compare frame timing

Run `stain meter` in the foreground with both output streams attached to
a terminal to see one live line showing phase, FPS, requested render size
and join status. There is no in-game overlay. For desktop launches or
redirected output, use `stain report`.

Match the report's `build_code` to the Android build printed at launch.
The same Android build can appear in reports from different sessions
and Stain revisions.

1. Run `stain meter` and wait for a game to load. In another terminal,
   run `stain report`. Look for `"phase":"game"`, `"join_status":"loaded"`
   and `"sample_current":true`. After the scene settles, wait for 1,024 more
   presentations in `total_frames` to fill the timing window.
2. Save the sample with `stain report game > native.json`. Close Stain and
   repeat with `stain meter --scale 75` in the same scene, window size and
   display mode. Check the current report again before saving `scaled.json`.
3. Confirm the dimensions and `"frames":1024` in both files. Compare
   `fps` with `low_1pct_fps`, the rate over the 11 slowest intervals in a
   full window. Check `p99_ms` for delays. When SDL reports a refresh rate,
   `within_budget_pct` shows the share of intervals no longer than one
   refresh period (`budget_us`).

The meter accepts a load callback only during a pending join with a positive
place ID. It ignores the menu's zero ID and never saves the ID.
`stain report game` can return an older session's sample, including menu
frames recorded before this check. Use `stain report` for the latest attempt.
`join_outcome` gives the first result and `join_status` tracks later changes.
The meter cannot identify an error code or verify that the game was playable.

The [meter](../meter/README.md) measures intervals between successful presentation
calls. It cannot measure scanout or the engine's internal rendering resolution.
At 2,000 FPS its 1,024 intervals cover only 0.512 seconds. The game report
also keeps the longest gameplay interval (`run_game_max_ms`) and the count
over 100 ms (`run_game_over_100ms`) across all games in that run. Use a
detailed profile to measure sustained throughput and locate stalls.

## Profile a game

Choose **Settings → General → Performance data → Detailed profile** or run
`stain profile --fps 2000`. Play for at least a minute. Leave the game,
then run `stain analyze`. Each run writes a private, timestamped JSONL
file under `$XDG_DATA_HOME/stain/profiles` (normally
`~/.local/share/stain/profiles`). The terminal prints its path on launch.
Profile files accumulate until you remove them.

For a comparison, run the same scene with one change, then pass the first
and second filenames to `stain analyze`. Keep the scene, camera, window size
and player count as similar as possible. Alternate the order on repeat runs.

```sh
stain profile --fps 2000 --scale 100
stain profile --fps 2000 --scale 75
stain analyze /path/to/first.jsonl /path/to/second.jsonl
```

- Gameplay FPS divides successful presents by elapsed time across intervals
  that start and end in a loaded game. The launch, menu and join still
  appear in the raw data. Frame-time percentiles are medians of individual
  intervals' percentiles. A lower p99 means the 99th-percentile gap is
  shorter. Check the longest gap and the count over 100 ms for isolated
  stalls.
  The time of the longest frame is measured from the start of profiling.
  Each raw row records when its longest interval ended (`max_frame_end_ms`)
  and how long ago the last frame arrived (`present_age_ms`). A pause can
  span several rows before the next frame completes the interval.
- **1% low** uses the mean duration of the slowest 1% of frames in
  each checkpoint, rounded up to a whole frame count. Stain converts that
  duration to FPS and reports the median and worst checkpoint. **Gaps over
  100 ms** count long intervals between successful presentations. Older
  profiles may lack these measurements.
- **Gameplay RSS** is the median resident memory reported at the end of
  complete gameplay intervals. **Peak RSS** includes the menu and loading
  screens. Both figures include shared memory and file-backed pages.
  On supported kernels, raw checkpoints break current RSS into anonymous
  memory (`rss_anon_mib`), file pages (`rss_file_mib`) and shared memory
  (`rss_shmem_mib`). Anonymous memory also includes thread stacks and other
  private mappings, so it can exceed the amount allocated on the heap.
  Compare the same scene after a similar warmup to measure changes.
- **Game presents** shows how many frames the client submitted successfully
  through Vulkan and EGL during gameplay. The monitor can display fewer frames.
  A menu can use a different graphics API from the game. Check this line
  before comparing profiles. Older profiles omit these counts.
- Compare `logical_width` and `logical_height` in SDL window units with
  `output_width` and `output_height` in base pixels to check desktop scaling.
  `requested_scale_pct` records the launch option. `applied_scale_pct`
  includes fallback to 100%. `render_width` and `render_height` give Stain's
  target in pixels. The game can choose a different internal draw size.
  These dimensions describe the end of each profile interval. They are zero
  and the applied scale is null when the display is unavailable.
- The budget counts show how often a frame took longer than the requested
  interval or 16.67 ms. **Within budget** shows the share of measured
  gameplay intervals at or below the requested time, rounded to the nearest
  microsecond. The counts include samples omitted from percentiles.
  When recorded, the analyzer also totals the microseconds above and
  below the requested budget separately. Each total is divided by all
  measured intervals, including overflow. The portion above twice the
  budget is part of the excess. For example, at 2,000 FPS a 1,500 µs
  frame adds 1,000 µs of excess, including 500 µs beyond twice the budget.
  A 400 µs frame offsets that with 100 µs to spare. A pause counts when
  the next successful presentation completes it. Use gameplay FPS for
  throughput because timing can omit intervals across transitions.
  The main thread's CPU time is part of the process total. When Linux exposes
  aggregate CPU counters, **Whole machine** shows how many CPU cores were
  busy on average, including Stain. Compare this with **Process** to spot
  competing workloads. The profiler reads no other process names or IDs.
  A comparison includes machine load only when both runs have complete
  measurements. **Presenter scheduling samples** shows the Linux scheduling
  policy and priority of the thread that completed the first measured frame
  interval in each reporting period. The count after × is the number of
  observations. **Presenter thread samples** counts how often that first
  interval ended on the main thread or another thread. A single sample
  cannot establish where every frame ran. **Main thread scheduling samples**
  records the policy at each checkpoint, including those with no frames.
  **Main thread involuntary switches** uses only intervals with two valid
  readings. It counts switches per second and does not measure time spent
  waiting for the CPU. Compare runs with the same policy when possible.
  These observations never change scheduling or record thread IDs.
  GPU activity is optional.
  A device-wide reading includes other applications. If GPU activity is high,
  try reducing the scale and check both frame times and readability.
- Stage timings include waits and may overlap. For example, the activity tick
  includes the message callback. Driver calls measure host time. A long
  call appears in the reporting interval when it returns. The worker
  wait deliberately sleeps until a command arrives or its deadline expires.
  A sampled row counts every call but reports durations only for timed calls.
- In Vulkan profiles, `queue_idle` and `device_idle` measure waits for a
  queue or the whole device to finish work. `fence_wait` and `semaphore_wait`
  exclude zero-timeout polls. Only the core `vkWaitSemaphores` entry point
  contributes to `semaphore_wait`. `graphics_pipelines` counts calls to
  `vkCreateGraphicsPipelines`, even when one call creates several pipelines.
- `vk_swapchain_present_mode` and `vk_swapchain_min_images` record the
  requested base mode and minimum image count from the last successful
  Vulkan swapchain creation at each checkpoint. Both stay null until
  that first creation. Common mode values are 0 (immediate), 1 (mailbox),
  2 (FIFO) and 3 (relaxed FIFO). The values persist through quiet intervals
  and switches to EGL. They don't measure the actual image count, per-frame
  mode changes, queue depth or display latency.
- The `resolve` row measures time in the system address resolver. It includes
  numeric lookups and failures. Stain records only counts and timings,
  keeping host names, addresses and service names out of the profile.
- With an FPS target, compare the mean time spent in a `present` call to
  the requested frame budget. At 2,000 FPS the budget is 0.5 ms. A mean
  of 0.75 ms takes 150% of that budget for the driver call alone. This
  includes any time waiting to hand the frame to the display system.
  The Display line shows which native connection the window used. X11 includes
  Xwayland. Wayland presentation timing alone cannot establish whether the
  graphics driver used explicit synchronization through DRM syncobj.
  On a Wayland desktop with Xwayland available, compare `SDL_VIDEO_DRIVER=wayland stain profile --fps 2000`
  and `SDL_VIDEO_DRIVER=x11 stain profile --fps 2000` at the same window
  size and 100% scale. Check both the `Present ms` and FPS rows in
  `stain analyze` before choosing a backend.
- Detailed measurement has overhead. Confirm changes with the lighter
  `stain meter`. Ordinary play disables both recorders. The profile format
  records aggregate counts and timings without account IDs, game names,
  typed text, session contents or GPU identifiers.

## Offline diagnostics

`stain diagnostics` summarizes your platform, available desktop components,
local installation and recent measurements without starting Roblox or
making a network request. Use `stain diagnostics --json` for a machine-readable
version. Review the output before sharing it. The command does not post
anything. Run `stain meter` or `stain profile` for fresh measurements.

To compare memory use, run `stain profile --fps 240`, play the same scene
for a minute and close the player. Run `stain diagnostics` and compare
**median RSS** at the same render size and applied scale. A 0.7 profile
also reports separate medians for anonymous, file-backed and shared
memory when all three are available. These medians can come from different
seconds. The process high-water mark in `stain analyze` includes startup
and menus. GPU allocations may be accounted for separately by your driver.

## Optional shaders

Shaders are experimental and off by default. On Wayland, use the AppImage
or native Stain with a Vulkan-capable GPU,
Xwayland and [Gamescope with ReShade FX support](https://github.com/ValveSoftware/gamescope#reshade-support).
In **Settings → Shaders**, choose **Vivid** for stronger colors,
**Sharpen** for crisper edges or **CRT** for scanlines. Select **Save**,
then **Open** or **Rejoin**. Gamescope applies the effect to the whole
player window, including menus. This adds GPU work and latency.

**Off** is the default and the only option in the Flatpak. It skips
Gamescope. If a shader fails to load, choose **Off** or run `stain play`.

In a private Wayland test on a GTX 1080 Ti, Gamescope 3.16.31 and 3.17.4
rendered Vivid correctly, then crashed during shutdown after the test client
exited. This also happened with all effects disabled inside Gamescope.
Choosing **Off** in Stain avoids starting that compositor entirely.

For a custom effect, put a trusted, user-owned `.fx` file in
`~/.local/share/gamescope/reshade/Shaders/` and reopen Stain. Use a regular
file only you can edit. Start the name with an ASCII letter or digit and
use letters, digits, spaces, dots, hyphens or underscores. Keep it within
96 characters including `.fx`. Gamescope uses the first technique and
supports a subset of ReShade FX. Choose screen-color effects without depth
or add-on dependencies. Stain writes a built-in preset under `Shaders/Stain/`
only when you launch with it.

```sh
stain shaders list
stain shaders play sharp --fps 144
stain shaders rejoin "Sunset 2.fx"
stain shaders profile vivid --resolution 1280x960 --scale 75
```

With **Stretch**, Gamescope uses its nested Xwayland display at the scaled
size. The last example renders at 960×720 and stretches it to the outer
Wayland window. For **Native** or **Logical**, render scaling depends on
the nested compositor's viewport support. Use **Super+F** to toggle the
Gamescope window's fullscreen mode.

## FastFlags

<img src="split-fastflags.png" width="560" alt="The FastFlags editor with search, JSON import and per-flag switches">

Use **Settings → FastFlags** to search 18 names from
[Roblox’s published allowlist](https://devforum.roblox.com/t/allowlist-for-local-client-configuration-via-fast-flags/3966569).
Roblox can change the list. The Android player decides which settings take
effect. For frame rate or screen size, use the launcher’s regular settings.

Turn on a row’s switch to override that setting. Choose **True** or **False**,
or enter a whole number, then select **Save flags**. Turn the switch off and
save to return that row to its default. **False** and **0** are explicit
values. **Reset all** asks for confirmation and clears every saved FastFlag
without changing your other preferences.

Choose **Import JSON** and paste a JSON object, then select **Review**.
You can also select **Open file…** to preview a local file. Check the list of
skipped entries. **Merge flags** updates matching entries and leaves the
others alone. Select **Save flags** to keep the changes for the next launch.

### Terminal

Run `stain flags list` to see exact names, types and saved values. These
commands work before installing Roblox.
Use a UTF-8 JSON object up to 64 KiB. Names are case-sensitive. Stain
accepts booleans, signed 32-bit integers and their string equivalents.
To check an example without changing your settings, run

```sh
printf '%s\n' '{"FFlagDebugSkyGray":false,"FIntDebugForceMSAASamples":2}' | stain flags check -
```

**Terminal imports replace every saved override.** Back up your previous
values first. If Stain declines any entry, the import leaves them unchanged.
Importing an empty object (`{}`) clears all saved overrides.

```sh
stain flags export backup.json &&
  stain flags check settings.json &&
  stain flags import settings.json &&
  stain flags check
```

Run `stain flags import backup.json` to restore that backup or
`stain flags reset` to clear all overrides. Use a new backup name each time.
Omit the filename from `export` to print JSON. In Flatpak, pass local files
through standard input. This example checks a file without saving it.

```sh
flatpak run io.github.gpt4omni.Stain flags check - < settings.json
```

To import the same file, replace `check` with `import`.

Stain saves `player/files/exe/ClientSettings/ClientAppSettings.json`
under its data directory. Smoke tests use a separate profile. The editor
and `flags import` store values as strings such as `"True"`, `"False"` and
`"2"`. Use `stain flags check` without a filename to verify the saved format.

Restart Roblox to let it read changes. On Android build 27600 Stain observed
two reads from this location during a Home-to-Baseplate run. We saw no sky
color change with `FFlagDebugSkyGray` and no switch from Vulkan when we
requested OpenGL. A successful save or read only verifies the file.
Stain's editor uses the [local settings file](https://devforum.roblox.com/t/allowlist-for-local-client-configuration-via-fast-flags/3966569/310)
and does not edit flags in a running game.

## Early release notes

The host implements a subset of Android and JNI. Android media codecs and
image capture are unavailable. A successful startup test checks the app-ready
signal and presentation activity. It runs without a player sign-in.
Client updates can change compatibility.

Some Android text fields show what you typed only after you click away.
On Wayland, Stain may show dots and a caret in the lower left as you type.
On X11, Stain omits this indicator to keep keyboard focus in the client.

For public joins, Stain supplies the Android production channel, app policy
and account information during startup. Roblox can still return
[524 for a server or account restriction](https://en.help.roblox.com/hc/en-us/articles/41933144508180-Error-Code-524-You-do-not-have-permission-to-join-this-game).
