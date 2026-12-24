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

## Offline checks

From the repository root, `meter/smoke.sh` runs Blood tests and checks
the generated C interface against synthetic intervals. To benchmark the
summary calculation on a full window, run the following commands.

```sh
cd meter
blood bench -k bench_full_window --samples 11 --warmup-ms 100 --min-ms 100
```
