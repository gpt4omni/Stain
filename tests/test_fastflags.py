"""Local FastFlag validation and isolated launcher/CLI storage checks."""

import io
import json
import os
from pathlib import Path
import stat
import subprocess
import sys
import tempfile
import unittest
from unittest.mock import patch

from tools import fastflags as flags


BOOL = "FFlagDebugSkyGray"
INT = "DFIntTextureQualityOverride"
UNKNOWN = "DFIntTaskSchedulerTargetFps"
SCRIPT = Path(flags.__file__).resolve()


class Validation(unittest.TestCase):
    def test_published_allowlist(self):
        # Roblox DevForum announcement 3966569. Catch accidental additions,
        # spelling changes and type drift even when the whole catalog parses.
        booleans = {
            "DFFlagDebugPauseVoxelizer", "DFFlagDisableDPIScale", "DFFlagTextureQualityOverrideEnabled",
            "FFlagDebugGraphicsPreferD3D11", "FFlagDebugGraphicsPreferOpenGL", "FFlagDebugGraphicsPreferVulkan",
            "FFlagDebugSkyGray", "FFlagHandleAltEnterFullscreenManually",
        }
        integers = {
            "DFIntCSGLevelOfDetailSwitchingDistance", "DFIntCSGLevelOfDetailSwitchingDistanceL12",
            "DFIntCSGLevelOfDetailSwitchingDistanceL23", "DFIntCSGLevelOfDetailSwitchingDistanceL34",
            "DFIntDebugFRMQualityLevelOverride", "DFIntTextureQualityOverride", "FIntDebugForceMSAASamples",
            "FIntFRMMaxGrassDistance", "FIntFRMMinGrassDistance", "FIntGrassMovementReducedMotionFactor",
        }
        self.assertEqual({name: spec.kind for name, spec in flags.FLAGS.items()},
                         dict.fromkeys(booleans, "bool") | dict.fromkeys(integers, "int"))

    def test_catalog_round_trip(self):
        raw = {name: False if flag.kind == "bool" else 0 for name, flag in flags.FLAGS.items()}
        expected = {name: str(value) for name, value in raw.items()}
        self.assertEqual(flags.parse(json.dumps(raw)).require_valid(), expected)
        self.assertEqual(flags.parse(flags.serialize(raw), saved=True).require_valid(), expected)
        for name, spec in flags.FLAGS.items():
            self.assertTrue(spec.label and spec.hint and spec.group)
            self.assertEqual(spec.kind, "bool" if "Flag" in name else "int")

    def test_canonicalize_imports(self):
        for raw in (True, "true", "True", "TRUE"):
            self.assertEqual(flags.validate({BOOL: raw}).require_valid(), {BOOL: "True"})
        for raw, expected in ((-2**31, "-2147483648"), (2**31-1, "2147483647"), ("-0", "0"), ("09", "9")):
            self.assertEqual(flags.validate({INT: raw}).require_valid(), {INT: expected})

    def test_declined_names_and_types(self):
        for key, bad_values in (
            (BOOL, (0, 1, "0", "1", " true", "on", [], {}, None)),
            (INT, (True, False, "True", " 1", "1\n", "1.0", "1e2", "０", 1.0, {}, [], None,
                   -(2**31)-1, 2**31, "2147483648", "-2147483649", "9"*5000)),
        ):
            for value in bad_values:
                with self.subTest(key=key, value=value):
                    self.assertIn(key, flags.validate({key: value}).declined)
        self.assertIn(INT, flags.parse('{"' + INT + '":' + "1"*5000 + '}').declined)
        unknown = {UNKNOWN: "60", "X": {}, BOOL.lower(): True, BOOL + "\0": False}
        report = flags.validate({BOOL: False, **unknown})
        self.assertEqual(report.accepted, {BOOL: "False"})
        self.assertCountEqual(report.declined, unknown)
        with self.assertRaisesRegex(ValueError, "allowlist"):
            report.require_valid()
        with self.assertRaises(ValueError):
            flags.validate({1: "True"})

    def test_malformed_json(self):
        for raw in ("", "{", "null", "[]", "42", '"test"', "{}{}", '{"x": NaN}', '{"x": -Infinity}',
                    b"\xff", b"{}\x00", "\ud800", "["*3000 + "]"*3000):
            with self.subTest(raw=raw), self.assertRaises(ValueError):
                flags.parse(raw)
        for key in (BOOL, r"\u0046FlagDebugSkyGray"):
            with self.assertRaisesRegex(ValueError, "Duplicate"):
                flags.parse(f'{{"{BOOL}":true,"{key}":false}}')

    def test_size_in_utf8_bytes(self):
        exact = b"{}".ljust(flags.MAX_BYTES)
        self.assertEqual(flags.parse(exact).require_valid(), {})
        for raw in (exact + b" ", "é" * (flags.MAX_BYTES//2 + 1)):
            with self.assertRaisesRegex(ValueError, "64 KiB"):
                flags.parse(raw)


class LocalSettings(unittest.TestCase):
    def setUp(self):
        self.home = Path(self.enterContext(tempfile.TemporaryDirectory()))
        self.data = self.home / "data home"
        self.enterContext(patch.dict(os.environ, HOME=str(self.home), XDG_DATA_HOME=str(self.data)))
        self.path = self.data / "stain/player/files/exe/ClientSettings/ClientAppSettings.json"

    def cli(self, *args, stdin=b"", status=0):
        result = subprocess.run([sys.executable, "-IB", SCRIPT, *args], input=stdin,
                                capture_output=True, cwd=self.home, timeout=10)
        self.assertEqual(result.returncode, status, (result.stdout, result.stderr))
        self.assertNotIn(b"Traceback", result.stderr)
        return result

    def test_data_paths_and_missing_settings(self):
        self.assertEqual(flags.settings_path(), self.path)
        self.assertEqual(flags.load(), {})
        flags.reset()
        self.assertFalse(self.data.exists())
        with patch.dict(os.environ, XDG_DATA_HOME=""):
            self.assertEqual(flags.settings_path(), self.home / ".local/share" / self.path.relative_to(self.data))
        with patch.dict(os.environ, XDG_DATA_HOME="relative"), self.assertRaises(ValueError):
            flags.settings_path()
        with patch.dict(os.environ, clear=True), self.assertRaises(ValueError):
            flags.settings_path()

    def test_atomic_replacement_and_reset(self):
        self.assertEqual(flags.save({BOOL: False, INT: 0}), {BOOL: "False", INT: "0"})
        self.assertEqual(stat.S_IMODE(self.path.stat().st_mode), 0o600)
        self.assertEqual(stat.S_IMODE(self.path.parent.stat().st_mode), 0o700)
        with self.path.open("rb") as previous:
            flags.save({INT: 1})
            self.assertEqual(json.load(previous), {BOOL: "False", INT: "0"})
        self.assertEqual(flags.load(), {INT: "1"})
        with self.assertRaises(ValueError):
            flags.save({BOOL: True, UNKNOWN: 0})
        for failure in ("fsync", "replace"):
            with patch.object(os, failure, side_effect=OSError), self.assertRaises(OSError):
                flags.save({INT: 3})
            self.assertEqual(list(self.path.parent.iterdir()), [self.path])
            self.assertEqual(flags.load(), {INT: "1"})
        flags.save({})
        self.assertFalse(self.path.exists())
        flags.reset()

    def test_existing_permissions_and_smoke_profile_unchanged(self):
        files = self.data / "stain/player/files"
        exe = files / "exe"
        exe.mkdir(parents=True)
        exe.chmod(0o751)
        files.chmod(0o750)
        files.parent.chmod(0o710)
        smoke = self.data / "stain/smoke/files/exe/ClientSettings/ClientAppSettings.json"
        smoke.parent.mkdir(parents=True)
        smoke.write_bytes(b"untouched")
        flags.save({BOOL: False})
        self.assertTrue(self.path.is_file())
        self.assertFalse((files / "ClientSettings").exists())
        flags.reset()
        self.assertEqual(stat.S_IMODE(exe.stat().st_mode), 0o751)
        self.assertEqual(stat.S_IMODE(files.stat().st_mode), 0o750)
        self.assertEqual(stat.S_IMODE(files.parent.stat().st_mode), 0o710)
        self.assertEqual(smoke.read_bytes(), b"untouched")

    def test_xdg_home_can_be_a_link(self):
        other = self.home / "data"
        other.mkdir()
        self.data.symlink_to(other)
        flags.save({INT: 0})
        self.assertTrue((other / self.path.relative_to(self.data)).is_file())
        self.assertEqual(flags.load(), {INT: "0"})

    def test_no_profile_symlinks(self):
        target = self.home / "other"
        target.mkdir()
        for folder in reversed(self.path.parents[:5]):
            folder.parent.mkdir(parents=True, exist_ok=True)
            folder.symlink_to(target)
            with self.subTest(folder=folder):
                for operation in (flags.load, flags.reset, lambda: flags.save({INT: 1})):
                    with self.assertRaises(OSError):
                        operation()
                self.assertEqual(list(target.iterdir()), [])
            folder.unlink()

    def test_strict_saved_file_can_be_reset(self):
        self.path.parent.mkdir(parents=True)
        for raw in ({BOOL: True}, {INT: 0}, {BOOL: "true"}, {INT: "-0"}, {INT: "01"}, {UNKNOWN: "60"}):
            self.path.write_text(json.dumps(raw), encoding="utf-8")
            with self.assertRaises(ValueError):
                flags.load()
        self.path.write_bytes(b"{")
        self.cli("check", status=1)
        self.cli("export", status=1)
        self.assertEqual(self.path.read_bytes(), b"{")
        self.cli("reset")
        self.assertFalse(self.path.exists())

    def test_special_files_and_symlinks(self):
        self.path.parent.mkdir(parents=True)
        os.mkfifo(self.path)
        self.cli("check", status=1)
        self.path.unlink()
        other = self.home / "other"
        other.write_bytes(b"{}")
        self.path.symlink_to(other)
        with self.assertRaises(OSError):
            flags.load()
        with self.assertRaises(ValueError):
            flags.save({INT: 2})
        flags.reset()
        self.assertEqual(other.read_bytes(), b"{}")

    def test_isolated_cli_round_trip(self):
        self.assertIn(b"stain flags", self.cli().stdout)
        self.assertIn(BOOL.encode(), self.cli("list").stdout)
        source = self.home / "import file.json"
        raw = json.dumps({BOOL: False, INT: 0}).encode()
        source.write_bytes(raw)
        self.assertIn(b"Allowed", self.cli("check", source).stdout)
        self.assertFalse(self.data.exists())
        self.cli("import", source)
        self.assertEqual(flags.load(), {BOOL: "False", INT: "0"})
        self.assertIn(b"False", self.cli("list").stdout)
        self.assertIn(b"False", self.cli("check").stdout)
        result = self.cli("export")
        self.assertEqual(result.stdout, self.path.read_bytes())
        self.assertEqual(result.stderr, b"")
        backup = self.home / "backup.json"
        self.cli("export", backup)
        self.assertEqual(backup.read_bytes(), result.stdout)
        self.cli("export", "--f", source, status=2)
        self.cli("export", source, status=1)
        self.assertEqual(source.read_bytes(), raw)
        self.cli("export", "--force", source)
        self.assertEqual(source.read_bytes(), result.stdout)
        self.cli("reset")
        self.assertEqual(self.cli("export", "-").stdout, b"{}\n")
        self.cli("import", "-", stdin=result.stdout)
        self.assertEqual(self.path.read_bytes(), result.stdout)
        self.cli("import", "-", stdin=b"{}")
        self.assertFalse(self.path.exists())

    def test_closed_streams(self):
        for command, stream in (("import", "stdin"), ("export", "stdout")):
            with patch.object(sys, stream, None), patch.object(sys, "stderr", io.StringIO()) as errors:
                self.assertEqual(flags.main([command, "-"]), 1)
                self.assertIn("closed", errors.getvalue())
        self.assertFalse(self.data.exists())

    def test_bad_import_never_writes(self):
        flags.save({BOOL: True})
        before = self.path.read_bytes()
        invalid = json.dumps({BOOL: False, INT: True, UNKNOWN: "private-value", "\x1b[0m\n": 123}).encode()
        result = self.cli("import", "-", stdin=invalid, status=1)
        self.assertIn(BOOL.encode(), result.stdout)
        self.assertIn(UNKNOWN.encode(), result.stderr)
        self.assertIn(INT.encode(), result.stderr)
        self.assertIn(b"Declined", result.stderr)
        self.assertNotIn(b"private-value", result.stderr)
        self.assertNotIn(b"\x1b", result.stderr)
        for raw in (b"not json", b'{"x":1,"x":2}', b"{}".ljust(flags.MAX_BYTES + 1)):
            self.cli("import", "-", stdin=raw, status=1)
        self.assertEqual(self.path.read_bytes(), before)
