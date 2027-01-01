"""The support command must work offline with no installed game or desktop."""

import json
import os
from pathlib import Path
import subprocess
import sys
import tempfile
from types import SimpleNamespace
import unittest
from unittest.mock import patch

from tools import diagnostics


def sample(**changes):
    return dict({
        "schema": 1, "phase": "game", "game_loaded": True, "join_status": "loaded",
        "display_backend": "x11", "interval_ms": 1000, "presents": 100, "build_code": 123,
        "p50_ms": 8, "p95_ms": 12, "involuntary_cs": 6, "buffer_mismatches": 0, "frame_overflow": 0,
        "render_width": 1280, "render_height": 720,
        "user_ms": 440, "system_ms": 60, "rss_mib": 300, "p99_ms": 13, "max_ms": 22,
        "stages": {}, "fps_target": 3333, "requested_scale_pct": 73,
    }, **changes)


class Diagnostics(unittest.TestCase):
    def setUp(self):
        folder = tempfile.TemporaryDirectory(prefix="stain private ")
        self.addCleanup(folder.cleanup)
        self.home = Path(folder.name)
        self.data = self.home / "private data"
        self.root = self.data / "stain"
        self.enterContext(patch.dict(os.environ, {
            "HOME": str(self.home), "XDG_DATA_HOME": str(self.data),
            "XDG_CURRENT_DESKTOP": "private:GNOME", "WAYLAND_DISPLAY": "private",
            "DISPLAY": "private-host:3", "STAIN_TRACE_FILE": "private",
        }, clear=True))

    def cli(self, *args, status=0):
        result = subprocess.run([sys.executable, "-I", diagnostics.__file__, *args],
                                capture_output=True, text=True, timeout=5)
        self.assertEqual(result.returncode, status, result.stderr)
        self.assertNotIn("private", result.stdout + result.stderr)
        if not status:
            self.assertEqual(result.stderr, "")
        return result

    def test_no_recording_or_game_required_and_no_files_created(self):
        text = self.cli().stdout
        self.assertIn("Stain 0.7.0", text)
        self.assertIn("unavailable", text)
        report = json.loads(self.cli("--json").stdout)
        self.assertEqual(report["version"], "0.7.0")
        self.assertEqual(report["system"]["desktop"], "GNOME")
        self.assertEqual(report["system"]["session"], "Wayland")
        self.assertIn("GTK 4", report["dependencies"])
        self.assertTrue(all(type(v) is bool for v in report["dependencies"].values()))
        self.assertEqual(report["recent_gameplay"], {})
        self.assertIn("--json", self.cli("--help").stdout)
        self.assertIn("Usage", self.cli("--json", "private", status=2).stderr)
        self.assertEqual(list(self.home.iterdir()), [])

    def test_generic_system_labels_and_memory(self):
        os.environ.update(XDG_CURRENT_DESKTOP="private", XDG_SESSION_TYPE="x11")
        fake = SimpleNamespace(sysname="Linux", nodename="private", machine="aarch64", release="6.10.1-private")
        sizes = {"SC_PAGE_SIZE": 16384, "SC_PHYS_PAGES": 1048576}
        with patch.object(os, "uname", return_value=fake), patch.object(os, "sysconf", side_effect=sizes.get):
            system = diagnostics.system_info()
        self.assertNotIn("private", json.dumps(system))
        self.assertEqual(system["architecture"], "aarch64")
        self.assertEqual(system["kernel"], "6.10.1")
        self.assertEqual(system["page_size_bytes"], 16384)
        self.assertEqual(system["total_ram_mib"], 16384)
        self.assertEqual(system["session"], "X11")

    def test_failed_probes_do_not_print_errors_or_hide_other_results(self):
        self.root.mkdir(parents=True)
        (self.root / "frames.json").write_text('{"fps": 60}')
        with patch.object(os, "sysconf", side_effect=OSError("private")), \
                patch.object(os, "confstr", side_effect=ValueError("private")), \
                patch.object(Path, "is_file", side_effect=PermissionError("private")), \
                patch.object(diagnostics, "find_spec", side_effect=ImportError("private")):
            report = diagnostics.collect()
        self.assertIsNone(report["system"]["total_ram_mib"])
        self.assertIsNone(report["system"]["page_size_bytes"])
        self.assertEqual(report["system"]["glibc"], "unknown")
        self.assertFalse(any(report["dependencies"].values()))
        self.assertIn("60 FPS", diagnostics.render(report))
        self.assertNotIn("private", json.dumps(report))

    def test_only_known_measurements_and_no_settings_or_log_reads(self):
        self.root.mkdir(parents=True)
        bogus = {"fps_target": 3333, "volume": 81, "placeId": 987654321, "job": "private"}
        (self.root / "frames.json").write_text(json.dumps(dict(bogus, frames=1024, fps=60, p99_ms=17.25)))
        (self.root / "game.json").write_text(json.dumps(dict(bogus, phase="game", game_loaded=True,
                                                             fps=190, run_game_max_ms=55)))
        for name in ("launcher.json", "last-server", "player.log"):
            (self.root / name).write_text("private")
        with patch.object(os, "open", wraps=os.open) as opened, patch("socket.socket", side_effect=AssertionError), \
                patch("subprocess.Popen", side_effect=AssertionError):
            report = diagnostics.collect()
        self.assertEqual([c.args[0] for c in opened.call_args_list],
                         [self.root, "frames.json", "game.json", "profiles"])
        self.assertEqual(report["meter"], {"fps": 60, "frames": 1024, "p99_ms": 17.25})
        self.assertEqual(report["saved_game"], {"fps": 190, "run_game_max_ms": 55})
        text = self.cli().stdout
        self.assertIn("60 FPS", text)
        self.assertIn("190 FPS", text)
        self.assertNotIn("987654321", text)

    def test_recent_profile_weights_stalls_and_skips_transitions(self):
        profiles = self.root / "profiles"
        profiles.mkdir(parents=True)
        stage = {"count": 1, "ns": 1, "max_ns": 1, "units": 0}
        rows = [
            sample(phase="menu"), sample(presents=3000), sample(),
            sample(interval_ms=2000, presents=0, rss_mib=330, p99_ms=15, max_ms=48),
            sample(presents=3000, stages={"join": stage}),
            sample(presents=3000, stages={"shutdown": stage}),
        ]
        content = "".join(json.dumps(r) + "\n" for r in rows) + '{"private":'
        (profiles / "10.jsonl").write_text(content)
        (profiles / "9.jsonl").write_text("private")
        (profiles / "private.jsonl").write_text("private")
        (profiles / "11.jsonl").symlink_to("9.jsonl")
        report = json.loads(self.cli("--json").stdout)
        self.assertEqual(report["profile_backend"], "X11")
        self.assertEqual(report["system"]["session"], "Wayland")
        self.assertEqual(report["recent_gameplay"], {
            "seconds": 3, "fps": 33.33, "median_rss_mib": 315, "median_p99_ms": 14, "max_ms": 48, "cpu_cores": 0.33,
            "sampled_peak_rss_mib": 330, "render_width": 1280, "render_height": 720,
        })

    def test_memory_parts_and_applied_resolution_come_from_gameplay(self):
        def summary(*rows):
            content = "".join(json.dumps(row) + "\n" for row in (sample(), *rows))
            return diagnostics.profile_summary(content.encode())[1]

        row = sample(rss_anon_mib=229, rss_file_mib=70, rss_shmem_mib=1, logical_width=960,
                     logical_height=540, output_width=1920, output_height=1080, applied_scale_pct=75,
                     render_width=1440, render_height=810)
        values = summary(row, dict(row, rss_anon_mib=231, rss_mib=302))
        self.assertEqual(values["median_rss_anon_mib"], 230)
        self.assertEqual(values["median_rss_file_mib"], 70)
        self.assertEqual(values["median_rss_shmem_mib"], 1)
        self.assertEqual((values["render_width"], values["render_height"]), (1440, 810))
        self.assertEqual(values["applied_scale_pct"], 75)
        self.assertNotIn("render_width", summary(row, sample()))
        self.assertNotIn("render_height", summary(dict(row, render_width=0)))
        resize = {"display_resize": {"count": 1, "ns": 10, "max_ns": 10, "units": 0}}
        self.assertNotIn("render_width", summary(dict(row, stages=resize)))
        self.assertNotIn("median_rss_anon_mib", summary(row, sample()))
        self.assertNotIn("applied_scale_pct", summary(row, sample()))

    def test_checkpoint_lows_and_long_gaps_require_comparable_coverage(self):
        profiles = self.root / "profiles"
        profiles.mkdir(parents=True)
        first = sample(frame_count=100, frame_tail_1pct_us=20_000, frames_over_100ms=0, max_ms=20)
        hitch = sample(frame_count=100, frame_tail_1pct_us=125_000, frames_over_100ms=1, max_ms=125)
        idle = sample(frame_count=0, presents=0, frame_tail_1pct_us=0, frames_over_100ms=0,
                      p50_ms=None, p95_ms=None, p99_ms=None, max_ms=None)

        def game(last):
            rows = [sample(rss_mib=1400), first, hitch, last]
            (profiles / "1.jsonl").write_text("".join(json.dumps(r) + "\n" for r in rows))
            return diagnostics.collect()["recent_gameplay"]

        measured = game(idle)
        self.assertEqual(measured["median_low_1pct_fps"], 29)  # Median of 50 and 8 FPS.
        self.assertEqual(measured["long_gaps_per_minute"], 20)  # One gap over three seconds.
        self.assertEqual(measured["sampled_peak_rss_mib"], 300)
        self.assertIn("median 1% low 29", self.cli().stdout)
        dropped = game(dict(idle, frame_overflow=1))
        self.assertNotIn("median_low_1pct_fps", dropped)
        self.assertNotIn("median_p99_ms", dropped)
        self.assertEqual(dropped["long_gaps_per_minute"], 20)
        incomplete = game(sample(frame_count=100))
        self.assertNotIn("median_low_1pct_fps", incomplete)
        self.assertNotIn("long_gaps_per_minute", incomplete)
        self.assertEqual(incomplete["fps"], 100)

    def test_invalid_profile_still_leaves_meter_data_and_no_error_details(self):
        profiles = self.root / "profiles"
        profiles.mkdir(parents=True)
        (self.root / "frames.json").write_text('{"fps":60}')
        for bad in (sample(frame_count=10, frame_tail_1pct_us=0), sample(frame_count=1, frames_over_100ms=2),
                    sample(elapsed_ms=9000), sample(fps_target=3999), sample(stages={"private": {}})):
            rows = [sample(elapsed_ms=1000), bad]
            (profiles / "1.jsonl").write_text("".join(json.dumps(r) + "\n" for r in rows))
            report = diagnostics.collect()
            self.assertEqual(report["meter"], {"fps": 60})
            self.assertEqual(report["recent_gameplay"], {})
            self.assertNotIn("private", json.dumps(report))

    def test_corrupt_oversized_and_non_regular_reports(self):
        self.root.mkdir(parents=True)
        frame = self.root / "frames.json"
        frame.write_text('{"fps":NaN, "max_ms":1e999, "frames":true, "p50_ms":-1, "p99_ms":"private"}')
        os.mkfifo(self.root / "game.json")
        (self.root / "profiles").symlink_to(self.home)
        (self.home / "123.jsonl").write_text((json.dumps(sample()) + "\n") * 2)
        report = json.loads(self.cli("--json").stdout)
        self.assertFalse(report["meter"] or report["saved_game"] or report["recent_gameplay"])
        for data in (b"\xff", b"[" * 4000, b"[]", b'{"fps":2}' + b" " * 65536):
            frame.write_bytes(data)
            self.assertEqual(diagnostics.collect()["meter"], {})
        frame.unlink()
        (self.home / "private").write_text('{"fps": 123}')
        frame.symlink_to(self.home / "private")
        self.assertEqual(diagnostics.collect()["meter"], {})

    def test_home_fallback_and_bounded_profile_tail(self):
        del os.environ["XDG_DATA_HOME"]
        profiles = self.home / ".local/share/stain/profiles"
        profiles.mkdir(parents=True)
        with (profiles / "1.jsonl").open("wb") as file:
            file.write((json.dumps(sample(presents=5000)) + "\n").encode() * 2)
            file.seek(2 * diagnostics.PROFILE_BYTES)
            file.write(b"\n" + (json.dumps(sample()) + "\n").encode() * 2)
        self.assertEqual(diagnostics.collect()["recent_gameplay"]["fps"], 100)
        os.environ["XDG_DATA_HOME"] = "relative"
        self.assertEqual(diagnostics.collect()["recent_gameplay"], {})
