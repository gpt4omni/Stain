# Stain 0.7.0 performance checks

Compared with 0.6, Stain 0.7 drew the launcher **34 ms sooner**
and spent **33% less time** on repeated asset lookups. In standard
Baseplate, Stain averaged **1.8% fewer** frames per second. Tower of Hell averaged
**0.2% more** with profiling on.

## Frame rates

| Game | Pairs | 0.6 FPS | 0.7 FPS | Change | 0.7 wins | Mean per pair | SD |
| --- | ---: | ---: | ---: | ---: | ---: | ---: | ---: |
| Baseplate | 6 | 3,228 | 3,168 | −1.8% | 2/6 | −1.8% | 4.8 pp |
| Tower of Hell, profiled | 4 | 1,285 | 1,287 | +0.2% | 1/4 | +0.1% | 1.8 pp |
| Baseplate, profiled | 4 | 3,272 | 3,150 | −3.7% | 0/4 | −3.7% | 4.3 pp |

FPS counts new game buffers submitted to Wayland. The display can
show fewer frames. **Change** compares total frames divided by total
time for each version. **Mean per pair** gives each pair of launches
equal weight. **SD** is the sample standard deviation of those paired
changes in percentage points. We saw more variation between pairs
than the average change in either game.

![Average FPS, changes and background CPU use for all launch pairs](benchmarks-0.7.svg)

The first two Baseplate pairs from the [release check](https://github.com/gpt4omni/Stain/blob/v0.7.0/docs/benchmarks-0.7.md)
are included in the six pairs above.

We retried three 0.7 attempts before gameplay. The test could not
verify the Tower tile once or the Baseplate details page once. Another
launch timed out after 22 seconds waiting for Home. Its trace showed
one 33-second player callback and zero submitted frames. We logged
these attempts separately and kept every completed game run.

[Download the measurements for each launch](benchmarks-0.7.csv).

## Frame gaps

| Game | Stain | 1% low | p99 gap | Longest gap | Gaps over 100 ms |
| --- | ---: | ---: | ---: | ---: | ---: |
| Baseplate | 0.6.0 | 1,163 | 482.5 µs | 4,706.1 ms | 1 |
| Baseplate | 0.7.0 | 1,134 | 490.0 µs | 4,704.3 ms | 3 |
| Tower of Hell, profiled | 0.6.0 | 353 | 1,777.5 µs | 4,711.4 ms | 1 |
| Tower of Hell, profiled | 0.7.0 | 386 | 1,731.0 µs | 4,707.7 ms | 2 |
| Baseplate, profiled | 0.6.0 | 1,187 | 473.5 µs | 15.5 ms | 0 |
| Baseplate, profiled | 0.7.0 | 1,042 | 467.0 µs | 4,703.9 ms | 1 |

In Tower of Hell the median 1% low rose from **353 to 386 FPS**.
In standard Baseplate it fell from **1,163 to 1,134 FPS**. These small
samples include occasional pauses that changed individual results
substantially.

On this PC, the longest gaps lasted about **4.7 seconds** and began
about **45 seconds after startup**. We observed them on 0.5.2, 0.6 and
0.7. In the first Tower pair the UI loop kept ticking in both versions
through four consecutive one-second intervals with no new game frames.
The timing alone doesn't identify the cause.
[See pause timing by launch](benchmarks-0.7-pauses.csv).

## CPU time and memory

| Game | Stain | Player cores | Other cores | CPU time per frame | RSS |
| --- | ---: | ---: | ---: | ---: | ---: |
| Baseplate | 0.6.0 | 2.14 | 1.29 | 645 µs | 967.3 MiB |
| Baseplate | 0.7.0 | 2.11 | 1.79 | 640 µs | 965.2 MiB |
| Tower of Hell, profiled | 0.6.0 | 2.65 | 1.57 | 2,069 µs | 1,107.8 MiB |
| Tower of Hell, profiled | 0.7.0 | 2.76 | 1.75 | 2,080 µs | 1,119.1 MiB |
| Baseplate, profiled | 0.6.0 | 2.16 | 1.78 | 643 µs | 981.4 MiB |
| Baseplate, profiled | 0.7.0 | 2.14 | 2.09 | 644 µs | 979.5 MiB |

The player includes the game and Stain's host code. Its CPU time
per frame is an estimate across all of its threads. RSS is the
resident memory of the player process.

### Work on the UI thread

| Game | Stain | Home CPU ms/s | Home ticks/s | Game CPU ms/s | Game ticks/s |
| --- | ---: | ---: | ---: | ---: | ---: |
| Tower of Hell, profiled | 0.6.0 | 22.6 | 1,944 | 38.0 | 4,017 |
| Tower of Hell, profiled | 0.7.0 | 23.5 | 1,943 | 37.1 | 3,803 |
| Baseplate, profiled | 0.6.0 | 23.9 | 1,936 | 52.8 | 6,917 |
| Baseplate, profiled | 0.7.0 | 22.1 | 1,938 | 40.4 | 3,650 |

One tick is an opportunity to handle messages and input. Home values
cover scrolling before the named game. The game columns cover time at
spawn.

When the game sustains a high submission rate without input, 0.7
checks for work less often. During profiled Baseplate runs the UI
thread handled **47% fewer ticks** and used **23% less CPU time**
per second. Total player CPU time per frame stayed close to 644 µs.
Frame submissions fell 3.7% in this set. The biggest difference was
in the second pair, where 0.7 had a 4.7-second pause.

### Does background CPU use explain the Baseplate result?

Other programs used an average of 1.29 logical cores during the 0.6
runs and 1.79 during the 0.7 runs. To compare periods with similar
load, we matched whole seconds within each launch pair. We picked the
most matches possible and then minimized the difference in CPU use.
Each second could appear only once per comparison.

| Maximum difference in other CPU use | Matched seconds per version | 0.6 FPS | 0.7 FPS | Change |
| --- | ---: | ---: | ---: | ---: |
| 0.10 cores | 180 | 3,259 | 3,214 | −1.4% |
| 0.25 cores | 214 | 3,265 | 3,219 | −1.4% |
| 0.50 cores | 234 | 3,259 | 3,204 | −1.7% |

Matching narrowed the gap a little. It can also omit pauses. For
example, the middle row includes three seconds with zero submissions
on 0.7 and none on 0.6, even though both versions had a long pause.
The full runs are the primary comparison. Seconds from the same
launch share conditions and are not independent trials.

The [per-second Baseplate data](benchmarks-0.7-cpu.csv) give the
second number within each launch and its match in the other version.
For example, `match_025` identifies the corresponding second at the
0.25-core limit. An empty cell means that second had no match. Each
launch contributes 48 complete samples inside both measurement windows.

## Memory at 240 FPS

| Stain | RSS | PSS | Anonymous PSS | File PSS | Shmem PSS | Highest RSS |
| --- | ---: | ---: | ---: | ---: | ---: | ---: |
| 0.5.2 | 965.9 | 900.0 | 759.3 | 140.4 | 0.3 | 981.7 |
| 0.6.0 | 949.7 | 883.8 | 743.1 | 140.4 | 0.3 | 963.2 |
| 0.7.0 | 968.8 | 902.9 | 762.1 | 140.5 | 0.3 | 985.4 |

All values are in MiB. For each version we sampled Linux
`smaps_rollup` nine times per run in Baseplate. Each column shows the
median of the two launch medians, except **Highest RSS**, which is
the highest process RSS recorded by Linux up to our last sample.
It includes memory used before the scene loaded.

Resident set size (RSS) counts shared pages in full. Proportional
set size (PSS) divides their cost among processes using them. The
anonymous, file-backed and shared memory columns break down PSS. Their medians can differ
slightly from the total.

With the 240 FPS cap, 0.7 used **19.1 MiB more** resident memory than
0.6 and **2.9 MiB more** than 0.5.2. Almost all of the difference
from 0.6 was anonymous memory. Both 0.7 launches used more than either
0.6 launch. At the 4,000 FPS target in standard Baseplate, 0.7 used
about 2 MiB less than 0.6. We saw no consistent reduction across tests.

These tests ran on x86-64. They cannot establish memory use on
Asahi Linux. On ARM64, use the same resolution, applied scale, scene
and FPS target when [comparing profiles](guide.md#profile-a-game).

## Launcher

The launcher creates the settings pages on first use. That saves work on
the way to **Open**. The first click on **Settings** takes a little longer.

| Median per fresh process | 0.6.0 | 0.7.0 |
| --- | ---: | ---: |
| Time to first paint | 273.9 ms | 240.2 ms |
| CPU time to first paint | 239.0 ms | 204.9 ms |
| Build the first window | 88.4 ms | 59.0 ms |
| Widgets in the first window | 608 | 75 |
| First Settings activation | 0.5 ms | 27.9 ms |
| Next Settings activation | 0.2 ms | 0.2 ms |

We ran 12 fresh Python processes per version in alternating pairs on one
logical CPU. Each used the shipped GTK launcher code, a temporary home
directory, Cairo and a 1920×1080 Xvfb display. First paint starts before
Python launches and ends at GTK's first completed paint. This excludes
package mounting, network checks and the game's own startup. We also
reopened the window three times in each process and timed the Settings
button handler on the last window. Those button timings exclude repaint.

## Game assets

| Median time in `stain assets` | 0.6.0 | 0.7.0 |
| --- | ---: | ---: |
| First lookup of each asset | 1,207 µs | 1,100 µs |
| First lookups plus reading and checksumming all asset bytes | 5,149 µs | 5,074 µs |
| 64 more passes over every name | 649 µs | 434 µs |

Each version ran twice to warm the file cache, then 12 times across six
blocks in 0.6, 0.7, 0.7, 0.6 order. All 607 assets passed verification
in every run. Each version read 78,976,400 bytes in archive order with
the same CRC-32. The 33% saving applies to the repeated lookup step.
Download time, decompression on a cache miss and GPU uploads are separate.

## Camera regression check

In 1 Player Baseplate we reproduced an avatar staying partly transparent
after leaving first person at a 4,000 FPS target. We repeated the
transition in 0.7 with the mouse wheel, right mouse button held, slow
wheel steps and the I/O keys. The avatar returned to full opacity.

In a separate test we entered first person before each of eight
105 ms O-key taps and four 400 ms holds. All 12 returned to third
person. Stain briefly paces the transition at up to 240 FPS when
the requested rate exceeds 500. It leaves the saved target in place.

## How to read these results

We used a Core i9-11900, a GTX 1080 Ti with driver 580.178.04 and
native Linux x86-64 builds. Each game launch used Android player
build 27600, the same graphics settings, dummy audio, a 1280×720 buffer and
a private 60 Hz Wayland compositor. Both versions had access to all
16 logical CPUs at the same reduced scheduling priority.

Each pair used two fresh launches. We switched which version went
first across pairs. We scrolled up and down on Home eight times,
joined the game and stayed at spawn. Server activity and other
programs on the computer could vary.

- **Standard Baseplate** used a 4,000 FPS target with the profiler
  off. We verified the scene and sampled 50 seconds per launch.
- **Profiled games** used the same target with detailed profiling
  on. We waited ten seconds after the player reported the game had
  loaded. We observed 50 seconds in Tower of Hell and 45 seconds in
  Baseplate. These are separate comparisons.
- **Memory runs** used a 240 FPS target in Baseplate with profiling
  off. We verified the scene and observed 41 seconds per launch.
  We ran 0.5.2, 0.6.0 and 0.7.0, then reversed that order.

**Average FPS** divides new game buffers by the total observed time
across launches. The display can show fewer frames. We used complete
one-second compositor intervals inside each observation window. We
checked the size of the game surface and the timing and number of
buffers against the compositor logs. All pauses count.

**1% low** is the reciprocal of the mean of the slowest 1% of gaps
between submissions, rounding the gap count up. **p99** is the 99th
percentile of the gaps. We report the median of each metric across
launches. A single long pause can barely move p99, so we also report
the longest gap and count all gaps over 100 ms.

**CPU time** comes from Linux process and machine counters over the
full observation window, which can extend slightly past the compositor
intervals. Other CPU use is machine busy time less player CPU time,
divided by elapsed time. We report its mean across launches. Player
CPU, per-frame CPU and memory are medians of launch values. UI thread
results use complete profile intervals during scrolling and gameplay.
Other CPU use can include the compositor.

**Files** · [Game launches](benchmarks-0.7.csv) ·
[Launcher and asset timings](benchmarks-0.7-launcher.csv)
