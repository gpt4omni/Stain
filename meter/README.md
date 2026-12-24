# Frame timing

Run `stain meter` or select **Play and record frame statistics** from the
desktop entry. In another terminal, run `stain report` to see the latest
window. Use `stain report game` for the most recent gameplay sample. Ordinary
launches leave the reports alone.

The [display adapter](../host/display.cc) records a timestamp after each
successful Vulkan present or EGL buffer swap, including suboptimal Vulkan
presents. The [host](../host/frames.cc) starts a new timing window when
the client changes phase. The first presentation in each phase starts the
clock. The [Blood summary function](lib.blood) analyzes the most recent
1,024 positive intervals in that phase, or fewer if the phase just began.
No pixels are sampled.

The reports live in `$XDG_DATA_HOME/stain`, normally `~/.local/share/stain`.
The host checks for new samples about once a second and at normal exit.
`frames.json` shows the latest phase with measurements. Starting a join
begins a separate `joining` window. A game load notification counts only
while a join is pending. Leaving, stopping or reporting an error ends the
attempt. The meter uses only the callback sequence and ignores arguments.

`game.json` keeps the last confirmed gameplay sample across menus, failed
joins and sessions until a new one replaces it. `stain report game` ignores
older reports that lack the `game_loaded` marker.
The startup test writes separately to `smoke/frames.json`.

| JSON field | Meaning |
| --- | --- |
| `phase` | `startup`, `menu`, `joining` or `game`. |
| `game_loaded` | True only for a gameplay window after a confirmed load. |
| `join_status` | `unknown`, `joining`, `loaded`, `failed` or `left`. Only an explicit exit-with-error callback marks a failure. |
| `first_present_ms` | Milliseconds from meter setup to the first successful presentation in this run. |
| `total_frames` | Successful presentations since process start, including the first in each phase. |
| `frames` | Complete intervals in this phase's window, up to 1,024. |
| `fps` | Window interval count divided by their total duration in seconds. |
| `p50_ms`, `p99_ms` | Nearest-rank median and 99th percentile in milliseconds. |
| `max_ms` | Longest interval in the window, in milliseconds. |

In `frames.json`, `join_status` reflects the latest callback even when the
window still describes the preceding phase. For example, a failed join can
leave a final `joining` sample with status `failed` if rendering stops.

Only `stain meter` adds four yes/no observations to `frames.json`. They
reset on each join and stop changing when it loads, ends or reports an
error. Read them with `stain report`.

| JSON field | What happened during the join |
| --- | --- |
| `network_query` | A method on Android's connectivity manager, network info or network capabilities was called. |
| `network_unsupported` | One of those calls had no implementation, including `hasCapability`. |
| `resolver_called` | A call reached the host's `getaddrinfo` adapter. |
| `resolver_failed` | A resolver call returned an error, including invalid flags rejected before lookup. |

The observations contain no arguments, names, addresses or error codes.
Other work in the same process can set them during a join. They cannot
identify the cause of a rejected join or establish network reachability.

A high p99 can expose stalls hidden by an average. With fewer than 100
samples p99 equals the maximum. These are intervals between API returns.
They cannot measure display scanout or input latency.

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
on an idle machine. It uses SDL's dummy video driver and runs for about
eight seconds. No client or desktop session is needed.

```sh
cmake --build build/standalone --target stain-latency
build/standalone/stain-latency
```

Four pairs alternate which strategy goes first. Each trial posts 200
synthetic SDL events from a worker and requests 100 recurring Android
frame callbacks at 100 Hz. Both strategies use the same event pump.
One sleeps for 1 ms each iteration. The other wakes on SDL or looper
readiness.

The output gives delivered counts, p50/p95/p99 in microseconds, and
main-thread CPU milliseconds per elapsed second. SDL timing starts just
before posting an event and ends at dispatch. Callback timing measures
dispatch delay relative to the frame timestamp supplied by the looper.
This excludes physical input, client work, GPU rendering and scanout.
The benchmark runs separately from CTest and has no latency thresholds.

## Offline checks

From the repository root, `meter/smoke.sh` runs Blood tests and checks
the generated C interface against synthetic intervals. To benchmark the
summary calculation on a full window, run the following commands.

```sh
cd meter
blood bench -k bench_full_window --samples 11 --warmup-ms 100 --min-ms 100
```
