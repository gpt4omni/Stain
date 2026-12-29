# Frame timing

Open **Stain Meter** from the app menu or run `stain meter`. Both use the
same player profile as **Stain**. The desktop action **Play and record frame
statistics** also starts the meter where supported. Run `stain report` in a
terminal to see the latest window. Use `stain report game` for the most
recent gameplay sample. Ordinary launches leave the reports alone.
The meter writes files without an on-screen overlay.

When `stain meter` runs in the foreground with both output streams attached
to a terminal, a single line on standard error shows the current phase, FPS,
requested render size and join status. It shows `waiting` until the current
window has a complete interval or when no presentation has arrived for a
second. Desktop launches and redirected commands use the file reports.

The [display adapter](../host/display.cc) records a timestamp after each
successful Vulkan present or EGL window swap, including suboptimal Vulkan
presents. Offscreen EGL swaps do not count as frames.
The [host](../host/frames.cc) starts a new timing window when
the client changes phase or starts another join attempt. A change in the
reported refresh rate, render size or output size also starts a new window.
The first presentation starts the clock. The [Blood summary function](lib.blood)
analyzes up to the most recent 1,024 positive intervals in that window.
No pixels are sampled.

The reports live in `$XDG_DATA_HOME/stain`, normally `~/.local/share/stain`.
The host checks for new samples about once a second. In meter mode it
also checks on the next activity tick after a phase or join-attempt change,
and before and after normal activity shutdown. An abrupt exit can still
leave the previous checkpoint on disk. A final `joining` status means
the report has no later outcome for that attempt.
`frames.json` shows the latest phase with measurements. Starting a join
begins a separate `joining` window. The meter accepts a load callback only
while a join is pending and the place ID is positive. It ignores the menu's
zero ID and never stores the ID. Leaving, stopping or reporting an error
ends the attempt. A load callback alone cannot establish that the game
was playable.

`game.json` keeps the last measured game window across menus, failed joins
and sessions. `stain report game` requires `phase` set to `game` and
`game_loaded` set to true. Older archives with both markers remain readable
and may include menu frames from before the positive ID check.
The startup test writes separately to `smoke/frames.json`.
Saved reports can outlast a package change. Check `build_code` before
comparing them. Matching codes alone cannot identify the recording session
or the Stain launcher revision. Older reports can lack this field.

| JSON field | Meaning |
| --- | --- |
| `build_code` | Numeric Android package version code at launch, or `null` if absent or invalid. |
| `phase` | `startup`, `menu`, `joining` or `game`. |
| `game_loaded` | True for a measured `game` window. That window can belong to a previous attempt. |
| `sample_current` | In `frames.json` only. True when the measured window matches the phase, join attempt and display settings at the last checkpoint and a presentation arrived less than a second earlier. |
| `join_status` | `unknown`, `joining`, `loaded`, `failed` or `left`. Only an explicit exit-with-error callback marks a failure. |
| `first_present_ms` | Milliseconds from meter setup to the first successful presentation in this run. |
| `total_frames` | Successful presentations since process start through the end of the measured window, including the first in each phase. |
| `frames` | Complete intervals in this phase's window, up to 1,024. |
| `elapsed_ms` | Sum of those intervals in milliseconds. |
| `fps` | Window interval count divided by their total duration in seconds. |
| `low_1pct_fps` | Throughput over the longest 1% of intervals. Divide their count, rounded up, by their combined duration in seconds. |
| `p50_ms`, `p99_ms` | Nearest-rank median and 99th percentile in milliseconds. |
| `max_ms` | Longest interval in the window, in milliseconds. |
| `run_game_max_ms` | Longest measured gameplay interval across all games in the recording process, in milliseconds. Only in `game.json`. |
| `run_game_max_end_ms` | Milliseconds from meter setup to the end of the first such interval. Only in `game.json`. |
| `run_game_over_100ms` | Number of measured gameplay intervals longer than 100 ms in the recording process. Only in `game.json`. |
| `render_width`, `render_height` | Host-requested Android render target in pixels. The client may use a different internal resolution. |
| `output_width`, `output_height` | Native window size in pixels. |
| `refresh_hz` | Monitor mode refresh rate reported by SDL. |
| `budget_us` | One refresh period rounded to the nearest microsecond. |
| `within_budget_pct` | Percentage of measured intervals less than or equal to `budget_us`. |

If the display rate is unavailable the last three fields are `null`.
The budget uses SDL's rate before rounding `refresh_hz` to three decimals.
The host rounds each interval to microseconds and clamps it to 1 through
4,294,967,295 µs. At 60 Hz an interval of 16,667 µs counts as within budget
and 16,668 µs counts as over. Small fluctuations near the threshold can
shift this percentage even when the average FPS barely changes.

In `frames.json`, `join_status` reflects the latest callback even when the
window still describes the preceding phase. For example, a failed join can
leave a final `joining` sample with status `failed` if rendering stops.
On a fast reconnect, `phase` can still be `game` and `join_status` can
already be `loaded` while the FPS belongs to the previous game. In that
case `sample_current` is false until the new game has a complete interval.
If a presentation or checkpoint detects a change in refresh rate or pixel
dimensions, the previous window stays stale until two new presentations.
After a second without a presentation the next checkpoint marks the sample
stale. The next successful presentation in the same window still includes
the entire pause in its interval. This flag describes the last checkpoint
and cannot establish whether the process is still running.

To check a workspace resize, run `stain report` while the issue is visible.
After the first complete timing interval, `frames.json` also tracks the
current display settings independently of the timing window. These counts
restart when the refresh rate, target size or output size changes. A change
of phase alone leaves them intact. Presentations during an unsettled display
update are excluded.

| JSON field | Meaning at the last checkpoint |
| --- | --- |
| `target_width`, `target_height` | Current requested render size in pixels, even if the timing window is stale. |
| `buffer_width`, `buffer_height` | Most recent successful presentation's buffer size in pixels, or `null` if unknown or no presentation occurred. |
| `buffer_presents` | Successful presentations with these display settings, including unknown sizes. |
| `buffer_mismatches` | Presentations whose known buffer size differed from the requested target. |
| `buffer_unknown` | Presentations whose buffer size could not be established. |

For Wayland EGL the meter reads the attached size after a successful swap
on the tracked window. For Vulkan it checks that the presentation used the
active swapchain and reports its image extent. X11 EGL window swaps and
ambiguous swapchain submissions count as unknown. A few mismatches during
resize can be temporary. A rising mismatch count with the old buffer size
suggests the renderer kept using it. Matching sizes alone cannot show
whether the client drew across the entire buffer or the compositor displayed
it correctly. These fields appear only in the live meter report.

Only `stain meter` adds these join observations to `frames.json`. They
reset on each join and stop changing when it loads, ends or reports an
error. Read them with `stain report`.

| JSON field | What happened during the join |
| --- | --- |
| `network_query` | A method on Android's connectivity manager, network info or network capabilities was called. |
| `network_unsupported` | One of those calls had no implementation, including `hasCapability`. |
| `resolver_called` | A call reached the host's `getaddrinfo` adapter. |
| `resolver_failed` | A resolver call returned an error, including invalid flags rejected before lookup. |
| `resources_unsupported` | True if an unsupported `AssetManager.open`, `AssetManager.list` or `Resources.getIdentifier` call was observed. Otherwise `null`. |
| `window_unsupported` | True if an unsupported `WindowManager.getMaximumWindowMetrics` or `WindowMetrics.getWindowInsets` call was observed. Otherwise `null`. |
| `asset_lookup_normalized` | True if a package asset lookup missed the literal path and succeeded after path normalization during the join. This includes metadata checks. `null` means no such success was observed. |
| `join_duration_ms` | Whole milliseconds from the start callback to the first accepted load, leave, stop or error. Null before a result. A later exit preserves the initial duration. |
| `join_outcome` | First result for the attempt. An accepted load gives `loaded`, a leave or stop gives `left`, and an error gives `failed`. It stays `null` until the first result. |
| `join_saved` | True if the meter saved the latest gameplay window for this attempt to `game.json`. Remains true after an ordinary leave and resets on the next join. |

For example, a load followed immediately by a leave gives `join_outcome`
of `loaded` and `join_status` of `left`. These callbacks can occur before
two successful presentations, in which case the attempt produced no
gameplay sample. When `join_saved` is false after that leave,
`stain report game` warns before printing an older archive. The live timing
window may already show a new menu or still describe a previous game.
A failed attempt to replace `game.json` also sets `join_saved` to false
until a checkpoint saves the latest gameplay window.

The observations contain no arguments, names, addresses or error codes.
Other work in the same process can set them during a join. A null resource
or window flag means support is unknown. These observations cannot identify
the cause of a rejected join or establish network reachability.

## Comparing gameplay

Check that `stain report` shows `phase` set to `game`, `join_status` set to
`loaded` and `sample_current` set to true in the current run. The meter
includes warmup frames. Once the scene settles, note `total_frames` and
wait for at least 1,024 more presents in the same game and display mode
before capturing `stain report game`.
Check that `frames` is 1,024. Compare the same scene and camera motion at
the same display settings, and record `frames`, `elapsed_ms` and both pixel
sizes with each result.
Neighboring reports can overlap. Use separate runs for independent samples.

A high p99 can expose stalls hidden by an average. With fewer than 100
intervals p99 equals the maximum, and with 100 or fewer the 1% low uses
only the single longest interval. A full window uses 11. These are intervals
between API returns. They cannot establish display scanout, dropped refreshes
or input latency.

## Comparing startup times

`first_present_ms` starts at `stain_record`, immediately before asset
initialization. It includes window creation, library loading and startup
through the first successful presentation call. It excludes launcher work
and profile setup. A loading screen counts. The measurement stays fixed
across phase changes. As with any frame report, publication requires at
least one complete interval within a phase.

Run `stain smoke` and read the number after a successful exit.

```sh
stain smoke && jq -er '.first_present_ms' "${XDG_DATA_HOME:-$HOME/.local/share}/stain/smoke/frames.json"
```

For a warm-start comparison, use the same timing code, compiler options,
client build, display mode and smoke profile for both hosts. Warm each
once, then run at least five pairs, alternating which host goes first.
Record each result before starting the next run. Compare medians and
report the spread and any failed runs separately.

## Offscreen event latency

From a build configured with `BUILD_TESTING=ON`, run the optional target
on an idle machine. It uses SDL's dummy video driver. No client or desktop
session is needed.

```sh
cmake --build build/standalone --target stain-latency
build/standalone/stain-latency
build/standalone/stain-latency --rates
```

The default run tests 100 Hz in about eight seconds. `--rates` takes about
32 seconds to test 60, 100, 144 and 240 Hz. These are simulated Android
callback rates. At each rate, four pairs alternate which strategy goes first.
Each trial posts 200 synthetic SDL events from a worker and requests one
second's worth of recurring frame callbacks. Both strategies use the same
event pump. One sleeps for 1 ms each iteration. The other can wake early
on SDL or looper readiness.

Each row pools four trials and gives delivered counts, p50/p95/p99 in
microseconds, and main-thread CPU milliseconds per elapsed second.
SDL timing starts just before posting an event and ends at dispatch.
Callback delay is relative to the most recent tick at dispatch. A late
callback can have a small delay if the looper advanced to a newer tick.
`skipped ticks` counts missing periods between successive callback timestamps
within each trial. It excludes the wait for the first callback.
This excludes physical input, client work, GPU rendering and scanout.
The benchmark runs separately from CTest and has no latency thresholds.

## Offline checks

With recording disabled, `stain_present` checks whether a report path is
set and increments one atomic counter. It skips display reads, clocks,
sampling locks and file I/O. A local release build measured **4.4 ns of
thread CPU time per call** on the disabled path. This was the median of 11
warmed batches of 3 million synthetic calls on one pinned CPU, timed with
`CLOCK_THREAD_CPUTIME_ID`. This measures just the host callback, excluding
the actual presentation, rendering and client work.

The [runtime package](../runtime/abi.blood) exposes the meter through the
host's shared C interface. Run `meter/smoke.sh` from the repository root
to check that interface with synthetic intervals. Run
`python3 tests/test_meter_tty.py build/standalone/frames` with a test build
to check terminal updates and redirected output. To test the meter alone
and time a full window of 1,024 intervals, run these commands from the root.

```sh
blood test meter
blood bench -k bench_full_window --samples 11 --warmup-ms 100 --min-ms 100
```
