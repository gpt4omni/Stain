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


def fmt(value, digits=1):
    return "—" if value is None else f"{value:,.{digits}f}"


@dataclass
class Stage:
    calls: int = 0
    timed: int = 0
    ns: int = 0
    peak: int = 0
    units: int = 0

    def update(self, data):
        self.calls += number(data["count"])
        self.timed += number(data.get("timed_count", data["count"]))
        self.ns += number(data["ns"])
        self.peak = max(self.peak, number(data["max_ns"]))
        self.units += number(data["units"])


@dataclass
class Run:
    # Keep only aggregate counters and one set of percentiles per interval.
    build: int | None = None
    target: int | None = None
    scale: int | None = None
    first: float | None = None
    join: float | None = None
    rss: float | None = None
    wall: float = 0
    cpu: float = 0
    ui_wall: float = 0
    ui_cpu: float = 0
    frames: int = 0
    mismatches: int = 0
    dropped: int = 0
    measured_intervals: int = 0
    over_target: int = 0
    over_60hz: int = 0
    worst: float = 0
    switches: int = 0
    sizes: set = field(default_factory=set)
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
        if row.get("first_present_ms") is not None:
            self.first = number(row["first_present_ms"])
        if row.get("rss_mib") is not None:
            self.rss = max(self.rss or 0, number(row["rss_mib"]))
        self.mismatches += number(row["buffer_mismatches"])
        for name, data in row["stages"].items():
            if not name.isidentifier() or not name.isascii():
                raise ValueError("invalid stage name")
            self.total.setdefault(name, Stage()).update(data)
            if game:
                self.work.setdefault(name, Stage()).update(data)
        if not game:
            return
        self.wall += interval
        self.cpu += number(row["user_ms"]) + number(row["system_ms"])
        # Older profiles and failed thread samples have no usable CPU pair.
        if row.get("ui_user_ms") is not None and row.get("ui_system_ms") is not None:
            self.ui_wall += interval
            self.ui_cpu += number(row["ui_user_ms"]) + number(row["ui_system_ms"])
        self.frames += number(row["presents"])
        self.switches += number(row["involuntary_cs"])
        self.dropped += number(row["frame_overflow"])
        if "frames_over_60hz" in row:
            count = number(row["frame_count"]) + number(row["frame_overflow"])
            over = number(row["frames_over_60hz"])
            late = number(row["frames_over_target"]) if self.target else 0
            if max(over, late) > count:
                raise ValueError("frame budget count exceeds the number of intervals")
            self.measured_intervals += count
            self.over_60hz += over
            self.over_target += late
        self.sizes.add((number(row["render_width"]), number(row["render_height"])))
        source = GPU_SOURCES.get(row.get("gpu_busy_source"))
        if source and row.get("gpu_busy_pct") is not None:
            self.gpu.setdefault(source, []).append(number(row["gpu_busy_pct"]))
        if row.get("max_ms") is not None:
            self.worst = max(self.worst, number(row["max_ms"]))
        for key, values in self.times.items():
            if row[key] is not None:
                values.append(number(row[key]))

    @property
    def fps(self):
        return self.frames * 1000 / self.wall if self.wall else None

    @property
    def cores(self):
        return self.cpu / self.wall if self.wall else None

    @property
    def ui_cores(self):
        return self.ui_cpu / self.ui_wall if self.ui_wall else None

    def typical(self, key):
        return median(self.times[key]) if self.times[key] else None


def read(path):
    if not path.is_file():
        raise ValueError(f"no such profile file {path}")
    run = Run()
    playing = False
    rows = 0
    with path.open("rb") as file:
        while line := file.readline(65537):
            if len(line) > 65536:
                raise ValueError("oversized profile record")
            if not line.endswith(b"\n"):  # In progress or interrupted.
                break
            row = json.loads(line)
            if row["schema"] != 1:
                raise ValueError("unsupported profile schema")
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
    print(f"First frame {fmt(run.first)} ms   Loaded join {fmt(run.join)} ms   Peak RSS {fmt(run.rss)} MiB")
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
    print("Median interval percentiles   " + "   ".join(
        f"{key[:-3]} {fmt(run.typical(key), 3)} ms" for key in run.times) +
        f"   Worst frame {fmt(run.worst or None, 3)} ms")
    if run.dropped:
        print(f"Warning   {run.dropped:,} frames omitted from percentiles")
    if run.measured_intervals:
        budget = f"   {run.over_target:,} over the {run.target} FPS budget" if run.target else ""
        print(f"Frame timing   {run.measured_intervals:,} intervals{budget}   {run.over_60hz:,} over 16.67 ms")
    print(f"Process   {run.cores:.2f} CPU cores   {run.switches*1000/run.wall:.0f} involuntary switches/s")
    if run.ui_wall:
        print(f"Main thread   {run.ui_cores:.3f} CPU cores   {run.ui_wall/1000:.2f} s measured")
    for source, values in run.gpu.items():
        print(f"GPU   {median(values):.1f}% median busy ({source})")
    print("\nGameplay spans          calls/s      ms/s    mean µs    peak ms")
    for name, stage in sorted(run.work.items(), key=lambda pair: -pair[1].ns):
        if not stage.calls:
            continue
        rate = stage.calls * 1000 / run.wall
        full = stage.calls == stage.timed
        total = fmt(stage.ns / (1000 * run.wall), 2) if full else "sample"
        avg = fmt(stage.ns / (1000 * stage.timed), 2) if stage.timed else "—"
        print(f"{name:<20} {rate:10,.1f} {total:>9} {avg:>10} {stage.peak/1e6:10.3f}")
    print("Spans can overlap and include waits. Driver calls measure host time.")
    if any(s.calls != s.timed for s in run.work.values()):
        print("Sampled rows count all calls and time only a subset.")
    if run.target and run.frames:
        budget = 1000 / run.target
        print(f"\n{run.target} FPS needs {budget:.3f} ms/frame. Mean interval {run.wall/run.frames:.3f} ms.")


def compare(before, after):
    if not before.wall or not after.wall:
        print("Both runs need complete gameplay intervals for a comparison.")
        return
    print("\nChange from first to second")
    if before.sizes != after.sizes or len(before.sizes) != 1 or before.build != after.build:
        print("Builds or render dimensions vary. Workloads may differ.")
    if before.target != after.target:
        print("Frame targets differ or are unknown. The cap can change measured FPS.")
    for metric, get in (("FPS", lambda r: r.fps),
                        ("p99 ms", lambda r: r.typical("p99_ms")),
                        ("CPU cores", lambda r: r.cores),
                        ("Main CPU cores", lambda r: r.ui_cores if r.ui_wall == r.wall else None),
                        ("CPU ms/frame", lambda r: r.cpu / r.frames if r.frames else None)):
        a, b = get(before), get(after)
        if a is not None and b is not None:
            change = f"   {100*(b/a-1):+7.1f}%" if a else ""
            print(f"{metric:<14} {a:9.3f} → {b:9.3f}{change}")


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
