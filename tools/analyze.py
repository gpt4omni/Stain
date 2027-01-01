"""Summarize Stain's per-interval profiles, optionally comparing two runs."""

from dataclasses import dataclass, field
import json
from math import isfinite
from pathlib import Path
from statistics import median
import sys


GPU_SOURCES = {"drm_client": "process", "nvml_device": "whole device", "sysfs_device": "whole device"}


def number(value):
    if type(value) not in (int, float) or not isfinite(value) or value < 0:
        raise ValueError("expected a nonnegative measurement")
    return value


def counter(value):
    if type(value) is not int or value < 0:
        raise ValueError("expected a nonnegative integer counter")
    return value


def fmt(value, digits=1):
    return "—" if value is None else f"{value:,.{digits}f}"


def add_schedule(samples, policy, priority):
    if type(priority) is int and (
        (policy in ("other", "idle", "batch") and priority == 0)
        or (policy in ("fifo", "rr") and 1 <= priority <= 99)
    ):
        key = (policy, priority)
        samples[key] = samples.get(key, 0) + 1


@dataclass
class Stage:
    calls: int = 0
    timed: int = 0
    ns: int = 0
    peak: int = 0
    units: int = 0

    @property
    def mean_ms(self):
        return self.ns / (1e6 * self.timed) if self.timed else None

    def update(self, data):
        self.calls += number(data["count"])
        self.timed += number(data.get("timed_count", data["count"]))
        self.ns += number(data["ns"])
        self.peak = max(self.peak, number(data["max_ns"]))
        self.units += number(data["units"])


@dataclass
class Run:
    # Keep aggregate counters and one set of samples per interval.
    build: int | None = None
    target: int | None = None
    scale: int | None = None
    first: float | None = None
    join: float | None = None
    rss: float | None = None
    peak_rss: float | None = None
    game_rss: list = field(default_factory=list)
    game_rss_parts: list = field(default_factory=list)
    wall: float = 0
    user_cpu: float = 0
    system_cpu: float = 0
    machine_wall: float = 0
    machine_cpu: float = 0
    ui_wall: float = 0
    ui_cpu: float = 0
    ui_switch_wall: float = 0
    ui_switches: int = 0
    ui_schedules: dict = field(default_factory=dict)
    present_on_ui: int = 0
    present_off_ui: int = 0
    frames: int = 0
    no_present_ms: float = 0
    no_present_cpu: float = 0
    trailing_ms: float = 0
    unfinished_ms: float = 0
    mismatches: int = 0
    dropped: int = 0
    lows: list = field(default_factory=list)
    single_gap_lows: int = 0
    missing_lows: bool = False
    over_100ms: int = 0
    gap_count: int = 0
    gap_wall: float = 0
    measured_intervals: int = 0
    over_target: int = 0
    over_60hz: int = 0
    budget_count: int = 0
    excess_us: int = 0
    spare_us: int = 0
    excess_twice_us: int = 0
    worst: float = 0
    worst_end: float | None = None
    switches: int = 0
    geometry: set = field(default_factory=set)
    sizes: set = field(default_factory=set)
    backends: set = field(default_factory=set)
    missing_backend: bool = False
    presenters: dict = field(default_factory=dict)
    schedules: dict = field(default_factory=dict)
    times: dict = field(default_factory=lambda: {k: [] for k in ("p50_ms", "p95_ms", "p99_ms")})
    work: dict = field(default_factory=dict)
    total: dict = field(default_factory=dict)
    gpu: dict = field(default_factory=dict)

    def update(self, row, game):
        interval = number(row["interval_ms"])
        if not interval:
            raise ValueError("expected a positive profile interval")
        self.build = row["build_code"]
        if self.build is not None:
            number(self.build)
        if "fps_target" in row:
            self.target = number(row["fps_target"])
        if "requested_scale_pct" in row:
            self.scale = number(row["requested_scale_pct"])
        backend = row.get("display_backend")
        if backend in ("wayland", "x11"):
            self.backends.add(backend)
        elif game:
            self.missing_backend = True
        if row.get("first_present_ms") is not None:
            self.first = number(row["first_present_ms"])
        if row.get("peak_rss_mib") is not None:
            self.peak_rss = max(self.peak_rss or 0, number(row["peak_rss_mib"]))
        if row.get("rss_mib") is not None:
            rss = number(row["rss_mib"])
            self.rss = max(self.rss or 0, rss)
            if game:
                self.game_rss.append(rss)
                parts = (row.get("rss_anon_mib"), row.get("rss_file_mib"), row.get("rss_shmem_mib"))
                if None not in parts:
                    self.game_rss_parts.append(tuple(number(value) for value in parts))
        self.mismatches += number(row["buffer_mismatches"])
        for name, data in row["stages"].items():
            if not name.isidentifier() or not name.isascii():
                raise ValueError("invalid stage name")
            self.total.setdefault(name, Stage()).update(data)
            if game:
                self.work.setdefault(name, Stage()).update(data)
        if not game:
            self.finish_game()
            return
        self.wall += interval
        user, system = number(row["user_ms"]), number(row["system_ms"])
        self.user_cpu += user
        self.system_cpu += system
        if row.get("machine_busy_ms") is not None:
            self.machine_wall += interval
            self.machine_cpu += number(row["machine_busy_ms"])
        # Older profiles and failed thread samples have no usable CPU pair.
        if row.get("ui_user_ms") is not None and row.get("ui_system_ms") is not None:
            self.ui_wall += interval
            self.ui_cpu += number(row["ui_user_ms"]) + number(row["ui_system_ms"])
        # UI checkpoints continue during a pause with no presentation sample.
        if row.get("ui_involuntary_cs") is not None:
            self.ui_switch_wall += interval
            self.ui_switches += counter(row["ui_involuntary_cs"])
        add_schedule(self.ui_schedules, row.get("ui_policy"), row.get("ui_priority"))
        frames = counter(row["presents"])
        self.frames += frames
        # A pause can still be open when gameplay ends. Start at the last
        # successful present in a measured row, or use only whole empty
        # checkpoints if the timestamp is absent or predates gameplay.
        if frames:
            age = row.get("present_age_ms")
            self.trailing_ms = number(age) if age is not None else 0
            if self.trailing_ms > interval + .002:
                raise ValueError("last present predates an interval with presents")
        else:
            self.no_present_ms += interval
            self.no_present_cpu += user + system
            self.trailing_ms += interval
        # Successful window presentations are measured under the frame
        # lock. A driver span can also describe a failed or offscreen call.
        known = 0
        for key, api in (("vulkan_presents", "Vulkan"), ("egl_presents", "EGL")):
            count = number(row.get(key, 0))
            if count:
                self.presenters[api] = self.presenters.get(api, 0) + count
                known += count
        if known > frames:
            raise ValueError("graphics API counts exceed the number of presentations")
        if frames:
            add_schedule(self.schedules, row.get("present_policy"), row.get("present_priority"))
            if row.get("present_on_ui") is True:
                self.present_on_ui += 1
            elif row.get("present_on_ui") is False:
                self.present_off_ui += 1
        self.switches += number(row["involuntary_cs"])
        self.update_gaps(row, interval)
        self.sizes.add((number(row["render_width"]), number(row["render_height"])))
        # Equal render targets can have different desktop and Android scales.
        geometry = tuple(row.get(k) for k in ("logical_width", "logical_height",
                                              "output_width", "output_height", "applied_scale_pct"))
        valid = all(type(n) is int and n > 0 for n in geometry) and 25 <= geometry[-1] <= 100
        self.geometry.add(geometry if valid else None)
        source = GPU_SOURCES.get(row.get("gpu_busy_source"))
        if source and row.get("gpu_busy_pct") is not None:
            self.gpu.setdefault(source, []).append(number(row["gpu_busy_pct"]))

    def finish_game(self):
        self.unfinished_ms = max(self.unfinished_ms, self.trailing_ms)
        self.trailing_ms = 0

    def update_gaps(self, row, interval):
        overflow = counter(row["frame_overflow"])
        self.dropped += overflow
        # Each checkpoint ranks its own retained gaps. The summaries cannot
        # reconstruct a run-wide ranking or a 1% low from p99 alone.
        if row.get("frame_tail_1pct_us") is not None:
            n = (counter(row["frame_count"]) + 99) // 100
            tail_us = counter(row["frame_tail_1pct_us"])
            if not n <= tail_us <= n * 0xffffffff:
                raise ValueError("inconsistent 1% tail duration")
            if n:
                self.lows.append(n * 1_000_000 / tail_us)
                self.single_gap_lows += n == 1
        elif row.get("frame_count") != 0:
            self.missing_lows = True
        # Unlike the per-checkpoint tails, the long-gap counts include
        # overflow. Keep zero-present checkpoints in the time denominator.
        if row.get("frames_over_100ms") is not None:
            count = counter(row["frame_count"]) + overflow
            long_gaps = counter(row["frames_over_100ms"])
            if long_gaps > count or long_gaps > number(row.get("frames_over_60hz", count)):
                raise ValueError("inconsistent count of gaps over 100 ms")
            self.over_100ms += long_gaps
            self.gap_count += count
            self.gap_wall += interval
        if "frames_over_60hz" in row:
            count = number(row["frame_count"]) + overflow
            over = number(row["frames_over_60hz"])
            late = number(row["frames_over_target"]) if self.target else 0
            if max(over, late) > count:
                raise ValueError("frame budget count exceeds the number of intervals")
            self.measured_intervals += count
            self.over_60hz += over
            self.over_target += late
            if self.target and "frame_excess_us" in row:
                excess = number(row["frame_excess_us"])
                spare = number(row["frame_spare_us"])
                twice = number(row["frame_excess_twice_us"])
                if twice > excess or (not late and excess) or (late == count and spare):
                    raise ValueError("inconsistent frame budget durations")
                self.budget_count += count
                self.excess_us += excess
                self.spare_us += spare
                self.excess_twice_us += twice
        if row.get("max_ms") is not None:
            peak = number(row["max_ms"])
            end = row.get("max_frame_end_ms")
            if peak > self.worst:
                self.worst = peak
                self.worst_end = number(end) if end is not None else None
        for key, values in self.times.items():
            if row[key] is not None:
                values.append(number(row[key]))

    @property
    def fps(self):
        return self.frames * 1000 / self.wall if self.wall else None

    @property
    def median_low(self):
        return median(self.lows) if self.lows else None

    @property
    def long_gaps_per_minute(self):
        return self.over_100ms * 60_000 / self.gap_wall if self.gap_count else None

    @property
    def has_unfinished_pause(self):
        # Completed gaps are rounded to microseconds. Highlight an open gap
        # longer than any completed one even if it falls below 100 ms.
        return self.unfinished_ms > 100 or (self.worst > 0 and round(self.unfinished_ms, 3) > self.worst)

    @property
    def cpu(self):
        return self.user_cpu + self.system_cpu

    @property
    def cpu_ms_per_frame(self):
        # CPU covers all threads and all gameplay time, including pauses.
        # Count successful presents, even when their gap wasn't sampled.
        return self.cpu / self.frames if self.frames else None

    @property
    def cores(self):
        return self.cpu / self.wall if self.wall else None

    @property
    def machine_cores(self):
        return self.machine_cpu / self.machine_wall if self.machine_wall else None

    @property
    def ui_cores(self):
        return self.ui_cpu / self.ui_wall if self.ui_wall else None

    def typical(self, key):
        return median(self.times[key]) if self.times[key] else None

    @property
    def median_rss(self):
        return median(self.game_rss) if self.game_rss else None

    @property
    def median_rss_parts(self):
        # Use the same checkpoints for the total and the component medians.
        if self.game_rss and len(self.game_rss_parts) == len(self.game_rss):
            return tuple(map(median, zip(*self.game_rss_parts)))


def read(path):
    if not path.is_file():
        raise ValueError(f"no such profile file {path}")
    with path.open("rb") as file:
        return read_stream(file)


def read_stream(file):
    """Read complete JSONL checkpoints from a caller-owned binary stream."""
    run = Run()
    playing = False
    launch = None
    previous_end = previous_total = None
    rows = 0
    while line := file.readline(65537):
        if len(line) > 65536:
            raise ValueError("oversized profile record")
        if not line.endswith(b"\n"):  # In progress or interrupted.
            break
        row = json.loads(line)
        if row["schema"] != 1:
            raise ValueError("unsupported profile schema")
        # The host records a single launch request. A concatenated file
        # can otherwise relabel earlier budget counts with the final cap.
        settings = (row["build_code"], row.get("fps_target"), row.get("requested_scale_pct"))
        if launch is not None and launch != settings:
            raise ValueError("build, FPS target or requested scale changed within one profile")
        launch = settings
        # A lost zero-present row removes stall time without changing the
        # frame counter. Check both cumulative clocks when available.
        end = row.get("elapsed_ms")
        if end is not None:
            end = number(end)
            duration = number(row["interval_ms"])
            # Allow independently rounded timestamps in older reports.
            if previous_end is not None and (end <= previous_end or abs(end - previous_end - duration) > .002):
                raise ValueError("nonconsecutive profile times. Use one uninterrupted profile")
        total = row.get("total_frames")
        if total is not None:
            total = number(total)
            if previous_total is not None and total - previous_total != number(row["presents"]):
                raise ValueError("nonconsecutive presentation totals. Use one uninterrupted profile")
        previous_end, previous_total = end, total
        # The phase is observed at the end of each interval. Exclude
        # transitions so menu frames never inflate the game average.
        loaded = row["phase"] == "game" and row["game_loaded"] is True and row["join_status"] == "loaded"
        if loaded and row.get("join_duration_ms") is not None:
            run.join = number(row["join_duration_ms"])
        # A fast rejoin can start and finish between loaded checkpoints.
        joined = row["stages"].get("join", {}).get("count", 0)
        # Shutdown can finish without a leave callback. Keep the final
        # counters in the run totals even if the phase still says game.
        shutdown = row["stages"].get("shutdown", {}).get("count", 0)
        run.update(row, playing and loaded and not joined and not shutdown)
        playing = loaded and not shutdown
        rows += 1
    if not rows:
        raise ValueError("no complete profile intervals yet")
    run.finish_game()
    return run


def latest(directory):
    paths = (p for p in directory.glob("*.jsonl") if p.stem.isdecimal() and p.is_file() and not p.is_symlink())
    path = max(paths, key=lambda p: int(p.stem), default=None)
    if path is None:
        raise ValueError("no profiles yet. Start a game with stain profile")
    return path


def report(path, run):
    print(f"\n{path}   ·   build {run.build or '—'}")
    if run.target is not None and run.scale is not None:
        limit = f"{run.target} FPS" if run.target else "in-game FPS"
        print(f"Requested {limit} at {run.scale}% scale")
    print(f"First frame {fmt(run.first)} ms   Loaded join {fmt(run.join)} ms   Peak RSS {fmt(run.rss)} MiB sampled")
    if run.peak_rss is not None:
        print(f"Process high-water RSS   {fmt(run.peak_rss)} MiB including startup and menus")
    if run.backends:
        display = ", ".join(name for key, name in (("wayland", "Wayland"), ("x11", "X11")) if key in run.backends)
        print(f"Display   {display}")
    assets = run.total
    print("Full run   "
          f"{assets.get('asset_hit', Stage()).units:,} asset hits   "
          f"{assets.get('asset_miss', Stage()).units:,} misses   "
          f"{fmt(assets.get('inflate', Stage()).ns / 1e6)} ms inflate   "
          f"{fmt(assets.get('convert', Stage()).ns / 1e6)} ms textures")
    if run.mismatches:
        print(f"Warning   {run.mismatches:,} buffer size mismatches")
    if not run.wall:
        print("No complete gameplay intervals. Wait for two consecutive loaded samples.")
        return
    sizes = ", ".join(f"{w}×{h}" for w, h in sorted(run.sizes))
    print(f"Game   {fmt(run.fps)} FPS   {run.frames:,} presents in {run.wall/1000:.2f} s   {sizes}")
    cost = f"   {fmt(run.cpu_ms_per_frame, 3)} CPU ms/frame" if run.frames else ""
    print(f"Gameplay CPU   {run.cpu/1000:,.3f} s across all threads "
          f"({run.user_cpu/1000:,.3f} s user, {run.system_cpu/1000:,.3f} s system){cost}")
    if run.lows:
        detail = "in one checkpoint"
        if len(run.lows) > 1:
            detail = f"median over {len(run.lows):,} checkpoints   {fmt(min(run.lows))} FPS worst checkpoint"
        print(f"1% low   {fmt(run.median_low)} FPS {detail}")
        print("Each checkpoint divides 1,000 by the mean of its longest 1% of gaps in ms (count rounded up).")
        if run.single_gap_lows:
            print(f"Checkpoints with a single gap in the slowest 1%   {run.single_gap_lows:,} of {len(run.lows):,}")
        if run.missing_lows:
            print("Warning   Some checkpoints lack 1% low data.")
    if run.gap_count:
        print(f"Completed gaps over 100 ms   {run.over_100ms:,} in {run.gap_wall/1000:.2f} s measured"
              f"   ({run.long_gaps_per_minute:,.2f}/min)")
        if run.gap_wall != run.wall:
            print("Warning   Some checkpoints lack counts of gaps over 100 ms.")
    if run.no_present_ms:
        print(f"Checkpoints without presents total {run.no_present_ms/1000:.2f} s "
              f"({run.no_present_ms/run.wall:.1%} of gameplay) "
              f"and account for {run.no_present_cpu/1000:,.3f} s of gameplay CPU.")
    if run.has_unfinished_pause:
        print(f"At least {run.unfinished_ms:,.3f} ms without a present at the end of a gameplay segment. "
              "Completed gap statistics exclude this pause.")
    if run.game_rss:
        samples = "sample" if len(run.game_rss) == 1 else "samples"
        print(f"Gameplay RSS   {run.median_rss:,.1f} MiB median over {len(run.game_rss):,} {samples}"
              f"   {max(run.game_rss):,.1f} MiB sampled peak")
        if parts := run.median_rss_parts:
            anon, file, shared = parts
            print(f"Gameplay RSS medians   {anon:,.1f} MiB anonymous   {file:,.1f} MiB file-backed"
                  f"   {shared:,.1f} MiB shared memory")
    if len(run.geometry) > 1:
        print("Window dimensions or applied scale changed or were unavailable at some checkpoints.")
    elif run.geometry and None not in run.geometry:
        (w, h, ow, oh, scale), = run.geometry
        print(f"Window   {w}×{h} SDL units   {ow}×{oh} base pixels   {scale}% applied scale")
        if run.scale is not None and run.scale != scale:
            print("The applied scale differs from the launch request.")
    if run.presenters:
        counts = dict(run.presenters)
        unknown = run.frames - sum(counts.values())
        if unknown:
            counts["Unknown"] = unknown
        print("Game presents   " + "   ".join(f"{api} {n:,}" for api, n in counts.items()))
    if run.present_on_ui or run.present_off_ui:
        print(f"Presenter thread samples   Main {run.present_on_ui:,}   Other {run.present_off_ui:,}")
    for label, samples in (("Presenter", run.schedules), ("Main thread", run.ui_schedules)):
        if samples:
            print(f"{label} scheduling samples   " + "   ".join(
                f"SCHED_{policy.upper()} {priority} × {n:,}"
                for (policy, priority), n in sorted(samples.items())))
    if run.work.get("display_resize", Stage()).calls:
        print("The window changed during gameplay. Sizes are snapshots. Timing can omit gaps across a resize.")
    print("Median interval percentiles   " + "   ".join(
        f"{key[:-3]} {fmt(run.typical(key), 3)} ms" for key in run.times) +
        f"   Worst frame {fmt(run.worst or None, 3)} ms")
    if run.worst_end is not None:
        print(f"Longest frame ended {run.worst_end / 1000:.3f} s after profiling started.")
    if run.dropped:
        omitted = " and 1% lows" if run.lows else ""
        print(f"Warning   {run.dropped:,} frames omitted from percentiles{omitted}")
    if run.measured_intervals:
        budget = f"   {run.over_target:,} over the {run.target} FPS budget" if run.target else ""
        print(f"Frame timing   {run.measured_intervals:,} intervals{budget}   {run.over_60hz:,} over 16.67 ms")
        if run.target:
            within = run.measured_intervals - run.over_target
            print(f"Within budget   {within:,} of {run.measured_intervals:,} intervals "
                  f"({within / run.measured_intervals:.4%})")
            if run.budget_count == run.measured_intervals:
                n = run.budget_count
                print(f"Per measured interval   Mean excess {run.excess_us/n:.2f} µs "
                      f"(includes {run.excess_twice_us/n:.2f} µs beyond twice the budget)   "
                      f"Mean spare time {run.spare_us/n:.2f} µs")
    print(f"Process   {run.cores:.2f} CPU cores   {run.switches*1000/run.wall:.0f} involuntary switches/s")
    if run.ui_switch_wall:
        print(f"Main thread involuntary switches   {run.ui_switches*1000/run.ui_switch_wall:,.1f}/s"
              f"   {run.ui_switch_wall/1000:.2f} s measured")
    if run.machine_wall:
        print(f"Whole machine   {run.machine_cores:.2f} busy CPU cores including Stain"
              f"   {run.machine_wall/1000:.2f} s measured")
    if run.ui_wall:
        detail = ""
        if run.frames and run.ui_wall == run.wall:
            detail = f"   {run.ui_cpu * 1000 / run.frames:,.2f} µs CPU per present"
        print(f"Main thread   {run.ui_cores:.3f} CPU cores   {run.ui_wall/1000:.2f} s measured{detail}")
    for source, values in run.gpu.items():
        print(f"GPU   {median(values):.1f}% median busy ({source})")
    print("\nGameplay spans          calls/s      ms/s    mean µs    peak ms")
    for name, stage in sorted(run.work.items(), key=lambda pair: -pair[1].ns):
        if not stage.calls:
            continue
        rate = stage.calls * 1000 / run.wall
        full = stage.calls == stage.timed
        total = fmt(stage.ns / (1000 * run.wall), 2) if full else "sample"
        avg = fmt(stage.mean_ms * 1000, 2) if stage.timed else "—"
        print(f"{name:<20} {rate:10,.1f} {total:>9} {avg:>10} {stage.peak/1e6:10.3f}")
    print("Spans can overlap and include waits. Driver calls measure host time.")
    if any(s.calls != s.timed for s in run.work.values()):
        print("Sampled rows count all calls and time only a subset.")
    if run.target and run.frames:
        budget = 1000 / run.target
        print(f"\n{run.target} FPS needs {budget:.3f} ms/frame. Mean interval {run.wall/run.frames:.3f} ms.")
        present = run.work.get("present", Stage()).mean_ms
        if present is not None:
            print(f"Mean present call {present:.3f} ms ({present/budget:.1%} of the requested frame budget).")


def compare(before, after):
    if not before.wall or not after.wall:
        print("Both runs need complete gameplay intervals for a comparison.")
        return
    print("\nChange from first to second")
    if before.geometry != after.geometry or len(before.geometry) != 1 or None in before.geometry:
        print("Window dimensions or applied scales differ, varied during play or are unknown.")
    if (before.sizes != after.sizes or len(before.sizes) != 1 or before.build != after.build
            or before.build is None or any(not w or not h for w, h in before.sizes)):
        print("Builds or render dimensions vary or are unknown. Workloads may differ.")
    if before.scale != after.scale or before.scale is None:
        print("Requested scales differ or are unknown. Check the actual render and output sizes.")
    if (before.backends != after.backends or len(before.backends) != 1
            or before.missing_backend or after.missing_backend):
        print("Display backends differ or are unknown. Presentation timing may vary.")
    if (before.presenters.keys() != after.presenters.keys() or len(before.presenters) != 1
            or any(sum(run.presenters.values()) != run.frames for run in (before, after))):
        print("Graphics APIs differ, changed during play or are unknown. Compare runs using the same API.")
    for label, run in (("First", before), ("Second", after)):
        if run.has_unfinished_pause:
            print(f"{label} run   Gap statistics omit an unfinished pause of at least {run.unfinished_ms:,.3f} ms.")
    if before.schedules and after.schedules and before.schedules.keys() != after.schedules.keys():
        print("Presentation threads used different scheduling policies or priorities.")
    if before.ui_schedules and after.ui_schedules and before.ui_schedules.keys() != after.ui_schedules.keys():
        print("Main threads used different scheduling policies or priorities.")
    if before.target != after.target or before.target is None:
        print("Frame targets differ or are unknown. The cap can change measured FPS.")
    for metric, get in (("FPS", lambda r: r.fps),
                        ("Median 1% low FPS", lambda r: r.median_low if not (r.dropped or r.missing_lows) else None),
                        ("Median p99 ms", lambda r: r.typical("p99_ms") if not r.dropped else None),
                        ("Worst gap ms", lambda r: r.worst or None),
                        (">100 ms gaps/min", lambda r: r.long_gaps_per_minute if r.gap_wall == r.wall else None),
                        ("Present ms", lambda r: r.work.get("present", Stage()).mean_ms),
                        ("CPU cores", lambda r: r.cores),
                        ("Game RSS MiB", lambda r: r.median_rss),
                        ("Game peak MiB", lambda r: max(r.game_rss, default=None)),
                        ("Process peak MiB", lambda r: r.peak_rss),
                        ("Machine cores", lambda r: r.machine_cores if r.machine_wall == r.wall else None),
                        ("Main CPU cores", lambda r: r.ui_cores if r.ui_wall == r.wall else None),
                        ("CPU ms/frame", lambda r: r.cpu_ms_per_frame)):
        a, b = get(before), get(after)
        if a is not None and b is not None:
            change = f"   {100*(b/a-1):+7.1f}%" if a else ""
            print(f"{metric:<17} {a:9.3f} → {b:9.3f}{change}")


def main(argv):
    if not 1 <= len(argv) <= 3:
        raise SystemExit("Run stain analyze [FILE [FILE]]")
    try:
        paths = [Path(name) for name in argv[1:]] or [latest(Path(argv[0]))]
        runs = [read(p) for p in paths]
        for path, run in zip(paths, runs):
            report(path, run)
        if len(runs) == 2:
            compare(*runs)
    except (OSError, ValueError, OverflowError, TypeError, KeyError, AttributeError, RecursionError) as error:
        raise SystemExit(f"Cannot analyze profile. {error}") from None


if __name__ == "__main__":
    main(sys.argv[1:])
