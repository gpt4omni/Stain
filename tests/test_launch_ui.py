"""Exercise the launcher with synthetic settings, a private X server and a fake player."""

import io
import json
import os
from pathlib import Path
import shutil
import subprocess
import sys
import tempfile
import unittest
from unittest.mock import patch

if __name__ == "__main__":
    sys.path.insert(0, str(Path(__file__).resolve().parents[1]))

from tools import launcher


class Launcher(unittest.TestCase):
    def setUp(self):
        temp = tempfile.TemporaryDirectory()
        self.addCleanup(temp.cleanup)
        self.home = Path(temp.name)
        self.config = self.home / "config with spaces" / "stain" / "launcher.json"

    def test_settings_location(self):
        for base in ("", "relative", str(self.config.parents[1])):
            with self.subTest(base=base), patch.dict(os.environ, HOME=str(self.home),
                                                     XDG_CONFIG_HOME=base):
                default = self.home / ".config" / "stain" / "launcher.json"
                expected = self.config if base.startswith("/") else default
                self.assertEqual(launcher.settings_path(), expected)

    def test_missing_gtk_reports_cli_alternative(self):
        with patch.dict(sys.modules, gi=None), patch("sys.stderr", io.StringIO()) as error:
            self.assertEqual(launcher.main("/fake/stain"), 1)
        self.assertIn("stain play", error.getvalue())

    def test_defaults_do_not_write_files(self):
        settings = launcher.load_settings(self.config)
        self.assertEqual(settings.command("/bin/stain"), ["/bin/stain", "play", "--scale", "100"])
        self.assertFalse(self.config.parent.exists())

    def test_round_trip(self):
        program = "/path with spaces/stain"
        for scale in (launcher.MIN_SCALE, 75, 100):
            for fps in launcher.FPS_TARGETS:
                settings = launcher.Settings(scale=scale, fps=fps, mode="meter")
                launcher.save_settings(self.config, settings)
                loaded = launcher.load_settings(self.config)
                self.assertEqual(loaded, settings)
                args = [program, "meter", "--scale", str(scale)]
                if fps:
                    args.extend(["--fps", str(fps)])
                self.assertEqual(loaded.command(program), args)
        self.assertEqual(self.config.stat().st_mode & 0o777, 0o600)
        self.assertEqual(list(self.config.parent.iterdir()), [self.config])

    def test_invalid_config_never_supplies_command_arguments(self):
        self.config.parent.mkdir(parents=True)
        for data in (b"[]", b"null", b"\xff", b"{", b'{"command": "sync"}',
                     b"[" * 1500 + b"]" * 1500, b'{"scale":50}' + b" " * 4096):
            self.config.write_bytes(data)
            self.assertEqual(launcher.load_settings(self.config), launcher.Settings())
        for field, value in (("fps", False), ("fps", 240.0), ("fps", -1), ("mode", "sync"),
                             ("mode", False), ("mode", ["profile"]), ("mode", "play --scale 75"),
                             ("scale", 101), ("scale", launcher.MIN_SCALE - 1),
                             ("scale", "75 --fps 60")):
            with self.subTest(field=field, value=value):
                invalid = launcher.Settings(**{field: value})
                self.config.write_text(json.dumps(invalid._asdict()))
                self.assertEqual(launcher.load_settings(self.config), launcher.Settings())
                with self.assertRaises(ValueError):
                    invalid.command("stain")
                with self.assertRaises(ValueError):
                    launcher.save_settings(self.config, invalid)

    def test_failed_save_preserves_previous_settings(self):
        original = launcher.Settings(scale=75)
        launcher.save_settings(self.config, original)
        with patch.object(Path, "replace", side_effect=OSError), self.assertRaises(OSError):
            launcher.save_settings(self.config, launcher.Settings(mode="meter"))
        self.assertEqual(launcher.load_settings(self.config), original)
        self.assertEqual(list(self.config.parent.iterdir()), [self.config])

    def test_only_first_packaged_open_downloads(self):
        with patch.dict(os.environ, XDG_DATA_HOME=str(self.home)):
            program = self.home / "stain-bin"
            self.assertFalse(launcher.needs_download(program))
            (self.home / "verify-android").mkdir()
            self.assertTrue(launcher.needs_download(program))
            (self.home / "stain/packages/current").mkdir(parents=True)
            self.assertFalse(launcher.needs_download(program))

    @unittest.skipUnless(shutil.which("xvfb-run") and shutil.which("xauth"), "needs Xvfb and xauth")
    def test_open_from_private_display(self):
        env = dict(PATH="/usr/bin:/bin", HOME=str(self.home), LANG="C.UTF-8",
                   XDG_RUNTIME_DIR=str(self.home), XDG_CONFIG_HOME=str(self.config.parents[1]),
                   GDK_BACKEND="x11",
                   DBUS_SESSION_BUS_ADDRESS="disabled:", GSETTINGS_BACKEND="memory",
                   GTK_A11Y="none", GIO_USE_VFS="local")
        run = subprocess.run(["xvfb-run", "-a", "/usr/bin/python3", "-I", "-B", __file__, "--gtk"],
                             env=env, timeout=30, capture_output=True, text=True)
        if run.returncode == 77:
            self.skipTest("needs PyGObject and GTK 4")
        self.assertEqual(run.returncode, 42, run.stderr)
        self.assertEqual((self.home / "arguments").read_text().splitlines(),
                         ["profile", "--scale", "75", "--fps", "2000"])
        self.assertEqual(launcher.load_settings(self.config),
                         launcher.Settings(75, 2000, "profile"))


def exercise_window():
    try:
        import gi
        gi.require_version("Gtk", "4.0")
        from gi.repository import GLib
    except (ImportError, ValueError):
        return 77

    program = Path.home() / "fake player"
    program.write_text('#!/bin/sh\nprintf "%s\\n" "$@" > "$HOME/arguments"\nexit 42\n')
    program.chmod(0o700)

    def widgets(root):
        yield root
        child = root.get_first_child()
        while child:
            yield from widgets(child)
            child = child.get_next_sibling()

    def interact():
        from gi.repository import Gtk

        app = Gtk.Application.get_default()
        try:
            window = app.get_active_window()
            app.activate()
            assert app.get_windows() == [window]
            assert not launcher.settings_path().exists()
            feedback = next(w for w in widgets(window.get_child())
                            if w.get_accessible_role() == Gtk.AccessibleRole.ALERT)
            assert not feedback.get_visible()
            controls = {w.get_text(): w.get_mnemonic_widget() for w in widgets(window.get_child())
                        if isinstance(w, Gtk.Label) and w.get_mnemonic_widget()}
            assert window.get_default_widget() == controls["Open"]
            controls["Settings"].emit("clicked")
            controls["Render scale"].set_value(80)
            controls["Cancel"].emit("clicked")
            assert not launcher.settings_path().exists()
            controls["Settings"].emit("clicked")
            assert controls["Render scale"].get_value() == 100
            controls["Render scale"].set_value(75)
            controls["FPS target"].set_selected(launcher.FPS_TARGETS.index(2000))
            controls["Performance data"].set_selected(launcher.MODES.index("profile"))
            with patch.object(launcher, "save_settings", side_effect=PermissionError):
                controls["Save"].emit("clicked")
            assert feedback.get_visible() and "save settings" in feedback.get_text()
            assert window.get_default_widget() == controls["Save"]
            assert not launcher.settings_path().exists()
            controls["Save"].emit("clicked")
            assert not feedback.get_visible()
            assert window.get_default_widget() == controls["Open"]
            with patch.object(os, "execve", side_effect=FileNotFoundError) as attempt:
                controls["Open"].emit("clicked")
            player_env = attempt.call_args.args[2]
            assert "GSK_RENDERER" not in player_env and "GDK_DISABLE" not in player_env
            assert feedback.get_visible() and "open Stain" in feedback.get_text()
            assert not (Path.home() / "arguments").exists()
            (Path.home() / "verify-android").mkdir()
            with patch.object(subprocess, "Popen") as spawn, patch.object(GLib, "timeout_add") as timer:
                spawn.return_value.poll.side_effect = [None, 1, 0]
                controls["Open"].emit("clicked")
                check_sync = timer.call_args.args[1]
                assert spawn.call_args.args[0] == [str(program), "sync"]
                assert check_sync() and not controls["Open"].get_sensitive()
                assert not check_sync() and controls["Open"].get_sensitive()
                assert feedback.get_visible() and "retry" in feedback.get_text()
                controls["Open"].emit("clicked")
                assert not feedback.get_visible()
            # The successful retry replaces the launcher with the fake player.
            timer.call_args.args[1]()
        finally:
            # Only a successful exec reaches the fake player's exit code.
            app.quit()

    GLib.idle_add(interact)
    return launcher.main(str(program))


if __name__ == "__main__":
    if sys.argv[1:] == ["--gtk"]:
        sys.exit(exercise_window())
    unittest.main()
