#!/usr/bin/python3
"""Print an offline support summary. Only the explicit diagnostics command calls this."""

from contextlib import contextmanager
from importlib.util import find_spec
import io
import json
import os
from pathlib import Path
import re
import runpy
import stat
import sys


VERSION = "0.7.0"
USAGE = "Usage: stain diagnostics [--json]"
DESKTOPS = {
    "gnome": "GNOME", "kde": "KDE", "plasma": "KDE", "xfce": "Xfce", "mate": "MATE",
    "cinnamon": "Cinnamon", "x-cinnamon": "Cinnamon", "lxqt": "LXQt", "cosmic": "COSMIC",
    "hyprland": "Hyprland", "sway": "Sway", "i3": "i3", "niri": "niri", "gamescope": "Gamescope",
}
BACKENDS = {"wayland": "Wayland", "x11": "X11"}
METER_FIELDS = {
    "frames": "{} intervals", "fps": "{} FPS", "low_1pct_fps": "1% low {} FPS",
    "p50_ms": "p50 {} ms", "p99_ms": "p99 {} ms", "max_ms": "max {} ms",
    "run_game_max_ms": "run max {} ms", "run_game_over_100ms": "{} intervals over 100 ms in run",
    "buffer_mismatches": "{} buffer mismatches",
}
PROFILE_FIELDS = {
    "seconds": "{} s", "fps": "{} FPS", "median_low_1pct_fps": "median 1% low {} FPS",
    "median_p99_ms": "median p99 {} ms", "max_ms": "max {} ms",
    "long_gaps_per_minute": "{} gaps/min over 100 ms",
    "median_rss_mib": "median RSS {} MiB", "sampled_peak_rss_mib": "sampled peak RSS {} MiB",
    "median_rss_anon_mib": "median anonymous {} MiB", "median_rss_file_mib": "median file-backed {} MiB",
    "median_rss_shmem_mib": "median shared memory {} MiB",
    "render_width": "render width {} px", "render_height": "render height {} px",
    "applied_scale_pct": "applied scale {}%",
    "cpu_cores": "{} CPU cores",
}
RECORD_BYTES = 65536
PROFILE_BYTES = 1024 * 1024


def probe(query, *args):
    # Keep a failed probe local. OS and import errors can include private paths.
    try:
        return query(*args)
    except (OSError, ValueError, ImportError):
        return None


def system_info():
    # Kernel suffixes, display names and desktop session strings can be personal.
    host = probe(os.uname)
    kernel = re.match(r"[0-9]+\.[0-9]+(?:\.[0-9]+)?", host.release) if host else None
    machine = host.machine if host and host.machine in ("x86_64", "aarch64", "arm64", "i686", "riscv64") else "other"
    desktop = os.getenv("XDG_CURRENT_DESKTOP") or os.getenv("XDG_SESSION_DESKTOP", "")
    desktop = next((DESKTOPS[k] for k in desktop.lower().split(":") if k in DESKTOPS), "other" if desktop else "unknown")
    session = BACKENDS.get(os.getenv("XDG_SESSION_TYPE", "").lower())
    if not session:
        session = "Wayland" if os.getenv("WAYLAND_DISPLAY") else "X11" if os.getenv("DISPLAY") else "unknown"
    page = probe(os.sysconf, "SC_PAGE_SIZE") or 0
    pages = probe(os.sysconf, "SC_PHYS_PAGES") or 0
    libc = re.fullmatch(r"glibc ([0-9]+\.[0-9]+)", probe(os.confstr, "CS_GNU_LIBC_VERSION") or "")
    return {
        "os": "Linux" if host and host.sysname == "Linux" else "other",
        "kernel": kernel[0] if kernel else "unknown", "architecture": machine,
        "page_size_bytes": page if page > 0 else None,
        "total_ram_mib": page * pages // (1024 * 1024) if min(page, pages) > 0 else None,
        "desktop": desktop, "session": session,
        "python": ".".join(map(str, sys.version_info[:3])), "glibc": libc[1] if libc else "unknown",
    }


def dependencies():
    # Look for installed files only. Loading GTK or a graphics driver can
    # contact desktop services and send their own messages to the terminal.
    here = Path(__file__).parent
    dirs = (here.parent / "lib/stain", Path("/app/lib"), Path("/usr/lib"), Path("/usr/lib64"),
            Path("/usr/lib") / getattr(sys.implementation, "_multiarch", ""))

    def found(name):
        return any(probe((directory / name).is_file) for directory in dirs)

    def typelib(name):
        return found(f"girepository-1.0/{name}.typelib")

    return {
        "Stain runtime": bool(probe((here / "stain-runtime").is_file)),
        "PyGObject": probe(find_spec, "gi") is not None, "GTK 4": typelib("Gtk-4.0"),
        "Soup 3": typelib("Soup-3.0"), "WebKitGTK": typelib("WebKit-6.0") or typelib("WebKit2-4.1"),
        "SDL3": found("libSDL3.so.0"), "Vulkan": found("libvulkan.so.1"),
        "EGL": found("libEGL.so.1"), "libsecret": found("libsecret-1.so.0"),
    }


@contextmanager
def directory(path, parent=None):
    fd = os.open(path, os.O_RDONLY | os.O_DIRECTORY | os.O_NOFOLLOW, dir_fd=parent)
    try:
        yield fd
    finally:
        os.close(fd)


def read_sample(folder, name, *, profile=False):
    # Report files are replaced atomically or appended while the game runs.
    # Only read a bounded snapshot of a regular file, never a link or pipe.
    try:
        fd = os.open(name, os.O_RDONLY | os.O_NONBLOCK | os.O_NOFOLLOW | os.O_NOCTTY, dir_fd=folder)
        try:
            info = os.fstat(fd)
            if not stat.S_ISREG(info.st_mode) or info.st_nlink != 1 or info.st_uid != os.geteuid():
                return b""
            if not profile and info.st_size > RECORD_BYTES:
                return b""
            start = max(0, info.st_size - PROFILE_BYTES)
            data = os.pread(fd, info.st_size - start, start)
            if start and os.pread(fd, 1, start - 1) != b"\n":
                return data.partition(b"\n")[2]
            return data
        finally:
            os.close(fd)
    except OSError:
        return b""


def record(data):
    if data and len(data) <= RECORD_BYTES:
        try:
            value = json.loads(data)
            if isinstance(value, dict):
                return value
        except (ValueError, RecursionError):
            pass
    return {}


def number(value):
    # Exclude booleans, non-finite numbers and implausibly large measurements.
    if type(value) in (int, float) and 0 <= value <= 1_000_000_000:
        return value


def meter(row):
    return {key: round(value, 3) for key in METER_FIELDS if (value := number(row.get(key))) is not None}


def profile_summary(data):
    # Share analyze's validation, gameplay boundaries and incomplete-row handling.
    # Under python -I only load the installed sibling, without creating bytecode.
    if not data:
        return None, {}
    try:
        analyzer = runpy.run_path(str(Path(__file__).with_name("analyze.py")))
        run = analyzer["read_stream"](io.BytesIO(data))
        backend = ", ".join(label for key, label in BACKENDS.items() if key in run.backends) or None
        if not run.wall:
            return backend, {}
        # Use the same completeness requirements as an analyze comparison.
        low = run.median_low if not (run.dropped or run.missing_lows) else None
        gaps = run.long_gaps_per_minute if run.gap_wall == run.wall else None
        metrics = {
            "seconds": (run.wall / 1000, 3), "fps": (run.fps, 2), "median_low_1pct_fps": (low, 2),
            "median_p99_ms": (run.typical("p99_ms") if not run.dropped else None, 3),
            "max_ms": (run.worst or None, 3),
            "long_gaps_per_minute": (gaps, 2), "median_rss_mib": (run.median_rss, 1),
            "sampled_peak_rss_mib": (max(run.game_rss, default=None), 1), "cpu_cores": (run.cores, 2),
        }
        if parts := run.median_rss_parts:
            for name, value in zip(("anon", "file", "shmem"), parts):
                metrics[f"median_rss_{name}_mib"] = (value, 1)
        # Avoid claiming a single render size when the player resized or
        # checkpoints disagreed. Only include measured dimensions.
        resize = run.work.get("display_resize")
        if len(run.sizes) == 1 and not (resize and resize.calls):
            (width, height), = run.sizes
            if all(type(n) is int and 0 < n <= 65535 for n in (width, height)):
                metrics.update(render_width=(width, 0), render_height=(height, 0))
        if len(run.geometry) == 1 and None not in run.geometry:
            metrics["applied_scale_pct"] = (next(iter(run.geometry))[-1], 0)
        return backend, {key: round(value, digits) for key, (value, digits) in metrics.items()
                         if number(value) is not None}
    except (OSError, ImportError, ValueError, ArithmeticError, TypeError, KeyError, AttributeError, RecursionError):
        return None, {}


def collect():
    report = {"version": VERSION, "system": system_info(), "dependencies": dependencies(),
              "profile_backend": None, "meter": {}, "saved_game": {}, "recent_gameplay": {}}
    data = os.getenv("XDG_DATA_HOME") or Path(os.getenv("HOME", "")) / ".local/share"
    if not Path(data).is_absolute():
        return report
    try:
        with directory(Path(data) / "stain") as root:
            report["meter"] = meter(record(read_sample(root, "frames.json")))
            game = record(read_sample(root, "game.json"))
            if game.get("phase") == "game" and game.get("game_loaded") is True:
                report["saved_game"] = meter(game)
            with directory("profiles", root) as profiles, os.scandir(profiles) as entries:
                names = (p.name for p in entries if re.fullmatch(r"[0-9]{1,20}\.jsonl", p.name)
                         and p.is_file(follow_symlinks=False))
                latest = max(names, key=lambda name: int(name[:-6]), default=None)
                if latest:
                    tail = read_sample(profiles, latest, profile=True)
                    report["profile_backend"], report["recent_gameplay"] = profile_summary(tail)
    except OSError:
        pass  # No recording yet, unavailable or removed while we were reading.
    return report


def render(report):
    s = report["system"]
    lines = [
        f"Stain {report['version']} diagnostics (offline)",
        f"System    {s['os']} {s['kernel']}  {s['architecture']}  glibc {s['glibc']}  Python {s['python']}",
        f"Memory    RAM {s['total_ram_mib'] or 'unknown'} MiB  Page size {s['page_size_bytes'] or 'unknown'} bytes",
        f"Desktop   {s['desktop']}  Session {s['session']}  Latest profile backend {report['profile_backend'] or 'unknown'}",
    ]
    for state, label in ((True, "Detected"), (False, "Not found")):
        names = [key for key, found in report["dependencies"].items() if found is state]
        if names:
            lines.append(f"{label:<10}" + ", ".join(names))
    if not (report["meter"] or report["saved_game"] or report["recent_gameplay"]):
        lines.extend(["", "Saved measurements unavailable. Run stain meter or stain profile to record a session."])
        return "\n".join(lines)
    lines.extend(["", "Saved measurements may come from different runs."])
    for key, label, fields in (("meter", "Latest meter sample", METER_FIELDS),
                               ("saved_game", "Saved game sample", METER_FIELDS),
                               ("recent_gameplay", "Latest profile, recent gameplay", PROFILE_FIELDS)):
        values = [fmt.format(report[key][k]) for k, fmt in fields.items() if k in report[key]]
        if values:
            lines.append(label)
            lines.extend("  " + "   ".join(values[i:i + 3]) for i in range(0, len(values), 3))
    return "\n".join(lines)


def main(argv=None):
    args = sys.argv[1:] if argv is None else argv
    if args in (["-h"], ["--help"]):
        print(USAGE)
        print("Print local system, dependency and saved performance information. Nothing is uploaded.")
        return 0
    if args and args != ["--json"]:
        print(USAGE, file=sys.stderr)
        return 2
    report = collect()
    print(json.dumps(report, indent=2, allow_nan=False) if args else render(report))
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
