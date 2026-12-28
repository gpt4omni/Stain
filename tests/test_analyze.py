"""Use synthetic counters so CLI tests do not need a game, GPU or desktop."""

from contextlib import redirect_stdout
import io
import json
from pathlib import Path
import tempfile
import unittest

from tools import analyze


def sample(game=True, **changes):
    return dict({
        "schema": 1, "build_code": 28000, "phase": "game" if game else "menu",
        "join_status": "loaded" if game else "unknown", "game_loaded": game,
        "interval_ms": 1000, "user_ms": 480, "system_ms": 20, "rss_mib": 230,
        "presents": 100, "p50_ms": 9, "p95_ms": 14, "p99_ms": 15, "max_ms": 16,
        "involuntary_cs": 6, "buffer_mismatches": 0, "frame_overflow": 0,
        "render_width": 1280, "render_height": 720, "first_present_ms": 908.25,
        "stages": {"poll": {"count": 128, "timed_count": 2, "ns": 100, "max_ns": 60, "units": 1}},
    }, **changes)


class Analysis(unittest.TestCase):
    def setUp(self):
        files = tempfile.TemporaryDirectory()
        self.addCleanup(files.cleanup)
        self.root = Path(files.name)

    def save(self, name, *rows):
        path = self.root / name
        path.write_text("".join(json.dumps(r) + "\n" for r in rows))
        return path

    def output(self, *names):
        stream = io.StringIO()
        with redirect_stdout(stream):
            analyze.main([str(self.root), *map(str, names)])
        return stream.getvalue()

    def test_weighted_throughput_excludes_loading_and_incomplete_transitions(self):
        file = self.save("99.jsonl", sample(False, presents=3000), sample(presents=1900),
                         sample(), sample(interval_ms=2000, presents=100, p99_ms=30),
                         sample(False), sample(presents=5000))
        result = analyze.read(file)
        self.assertEqual(result.frames, 200)
        self.assertAlmostEqual(result.fps, 200/3)
        self.assertAlmostEqual(result.cores, 1/3)
        self.assertEqual(result.typical("p99_ms"), 22.5)
        self.assertEqual(result.work["poll"].timed, 4)
        self.assertEqual(result.work["poll"].calls, 256)
        self.assertIn("Sampled rows", self.output(file))
        self.assertNotIn("Main thread", self.output(file))

    def test_budget_counts_include_overflow_and_exclude_join(self):
        row = sample(fps_target=2000, frame_count=96, frame_overflow=4,
                     frames_over_target=64, frames_over_60hz=1)
        path = self.save("1.jsonl", row, row, row)
        self.assertIn("200 intervals   128 over the 2000 FPS budget   2 over 16.67 ms", self.output(path))
        path = self.save("2.jsonl", row, dict(row, frames_over_target=101))
        with self.assertRaises(ValueError):
            analyze.read(path)

    def test_fast_rejoin_excludes_only_the_interval_with_the_join(self):
        join = {"count": 1, "ns": 90000000, "max_ns": 90000000, "units": 0}
        file = self.save("1.jsonl", sample(), sample(),
                         sample(presents=8210, join_duration_ms=90, stages={"join": join}),
                         sample())
        result = analyze.read(file)
        self.assertEqual(result.total["join"].calls, 1)
        self.assertEqual(result.join, 90)
        self.assertEqual(result.frames, 200)
        self.assertEqual(result.fps, 100)

    def test_shutdown_excludes_teardown_but_keeps_gameplay_stalls(self):
        stopped = {"count": 1, "ns": 90000000, "max_ns": 90000000, "units": 0}
        running = {"count": 0, "ns": 0, "max_ns": 0, "units": 0}
        stalled = sample(presents=0, stages={"shutdown": running})
        shutdown = sample(presents=0, interval_ms=90, stages={"shutdown": stopped})
        short = self.save("1.jsonl", sample(), shutdown)
        self.assertIn("No complete gameplay", self.output(short))
        longer = self.save("2.jsonl", sample(), sample(), stalled, shutdown)
        result = analyze.read(longer)
        self.assertEqual(result.total["shutdown"].calls, 1)
        self.assertEqual(result.work["shutdown"].calls, 0)
        self.assertEqual(result.wall, 2000)
        self.assertEqual(result.fps, 50)

    def test_main_thread_cpu_uses_only_measured_gameplay_time(self):
        file = self.save("1.jsonl", sample(ui_user_ms=900, ui_system_ms=50),
                         sample(ui_user_ms=180, ui_system_ms=20),
                         sample(interval_ms=2000, ui_user_ms=90, ui_system_ms=10),
                         sample(ui_user_ms=None, ui_system_ms=50),
                         sample(ui_user_ms=80), sample())
        result = analyze.read(file)
        self.assertAlmostEqual(result.ui_cores, 0.1)
        self.assertAlmostEqual(result.cores, 2.5/6)
        self.assertIn("Main thread   0.100 CPU cores   3.00 s measured", self.output(file))
        self.assertNotIn("Main CPU cores", self.output(file, file))

    def test_main_thread_comparison_includes_measured_zero(self):
        first = self.save("1.jsonl", sample(), sample(ui_user_ms=0, ui_system_ms=0))
        last = self.save("2.jsonl", sample(), sample(ui_user_ms=120, ui_system_ms=5))
        line = next(s for s in self.output(first, last).splitlines() if s.startswith("Main CPU cores"))
        self.assertEqual(line.split(), ["Main", "CPU", "cores", "0.000", "→", "0.125"])

    def test_gpu_measurement_requires_both_value_and_known_source(self):
        file = self.save("1.jsonl", sample(), sample(gpu_busy_pct=98),
                         sample(gpu_busy_pct=99, gpu_busy_source=None),
                         sample(gpu_busy_pct=100, gpu_busy_source="unknown"),
                         sample(gpu_busy_source="sysfs_device"),
                         sample(gpu_busy_pct=0, gpu_busy_source="drm_client"),
                         sample(gpu_busy_pct=44, gpu_busy_source="sysfs_device"))
        self.assertEqual(analyze.read(file).gpu, {"process": [0], "whole device": [44]})

    def test_latest_ignores_symlinks_and_partial_last_write(self):
        self.save("9.jsonl", sample(False))
        latest = self.save("10.jsonl", sample(False), sample(), sample())
        (self.root/"11.jsonl").symlink_to(latest)
        self.assertEqual(analyze.latest(self.root), latest)
        with latest.open("ab") as stream:
            stream.write(b'{"elapsed_ms":')
        self.assertIn("100.0 FPS", self.output())

    def test_no_performance_claims_for_menus_or_failed_joins(self):
        self.save("1.jsonl", sample(False), sample(join_duration_ms=40),
                  sample(join_status="failed", join_duration_ms=95))
        self.assertIn("No complete gameplay", self.output())
        self.assertIn("Loaded join 40.0 ms", self.output())
        self.assertNotIn(" FPS", self.output())

    def test_invalid_and_empty_profiles(self):
        with self.assertRaises(SystemExit):
            self.output()
        for row in (sample(schema=2), sample(interval_ms=-1), sample(interval_ms=0),
                    sample(False, interval_ms=0), sample(ui_user_ms=-1, ui_system_ms=1),
                    sample(p99_ms=float("nan")), {}):
            with self.assertRaises(SystemExit):
                self.output(self.save("1.jsonl", sample(), row))

    def test_comparison_warns_about_workload_and_sample_loss(self):
        first = self.save("1.jsonl", sample(), sample())
        last = self.save("2.jsonl", sample(), sample(
            presents=120, gpu_busy_pct=65, gpu_busy_source="nvml_device",
            render_width=640, render_height=360, buffer_mismatches=3, frame_overflow=7))
        result = self.output(first, last)
        for value in ("+20.0%", "Workloads may differ", "3 buffer size", "7 frames omitted", "whole device"):
            self.assertIn(value, result)
