"""Exercise the launcher with synthetic settings, a private X server and a fake player."""

import gc
import io
import json
import os
from pathlib import Path
import shutil
import signal
import subprocess
import sys
import tempfile
import unittest
from unittest.mock import patch
import weakref

if __name__ == "__main__":
    sys.path.insert(0, str(Path(__file__).resolve().parents[1]))

from tools import launcher


THEMES = ("split", "rift", "afterimage", "draft", "weave")
SERVER = b"placeId=123&gameInstanceId=12345678-1234-1234-1234-123456789abc\n"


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

    def test_older_settings_keep_their_values_and_default_to_camera(self):
        self.config.parent.mkdir(parents=True)
        self.config.write_text('{"fps":165,"scale":85,"mode":"meter"}')
        old = launcher.load_settings(self.config)
        self.assertEqual(old, launcher.Settings(85, 165, "meter", "camera"))
        self.assertEqual(old.command("stain"), ["stain", "meter", "--scale", "85", "--fps", "165"])
        launcher.save_settings(self.config, old._replace(fps=0, arrows="game"))
        self.assertEqual(launcher.load_settings(self.config).command("stain"),
                         ["stain", "meter", "--scale", "85", "--arrows", "game"])

    def test_pre_theme_config_preserves_game_keys_without_rewriting(self):
        self.config.parent.mkdir(parents=True)
        raw = b'{"scale":67,"fps":144,"mode":"profile","arrows":"game"}'
        self.config.write_bytes(raw)
        loaded = launcher.load_settings(self.config)
        self.assertEqual(loaded, launcher.Settings(67, 144, "profile", "game", "split"))
        self.assertEqual(self.config.read_bytes(), raw)

    def test_camera_speed_is_independent_of_game_keys_and_preserves_old_speed(self):
        self.assertEqual(launcher.Settings().arrow_speed, 200)
        for speed in (25, 100, 137, 200, 500):
            settings = launcher.Settings(arrow_speed=speed)
            with self.subTest(speed=speed):
                args = ["--scale", "100"]
                if speed != 200:
                    args.extend(["--arrow-speed", str(speed)])
                self.assertEqual(settings.command("stain"), ["stain", "play", *args])
                self.assertEqual(settings.command("stain", rejoin=True), ["stain", "rejoin", *args])
                launcher.save_settings(self.config, settings._replace(arrows="game"))
                game = launcher.load_settings(self.config)
                self.assertEqual(game.arrow_speed, speed)
                self.assertEqual(game.command("stain"), ["stain", "play", "--scale", "100",
                                                         "--arrows", "game"])

    def test_theme_round_trip_does_not_change_player_arguments(self):
        base = launcher.Settings(67, 144, "profile", "game")
        self.assertEqual(base.theme, "split")
        for theme in THEMES:
            with self.subTest(theme=theme):
                expected = base._replace(theme=theme)
                launcher.save_settings(self.config, expected)
                self.assertEqual(json.loads(self.config.read_text())["theme"], theme)
                loaded = launcher.load_settings(self.config)
                self.assertEqual(loaded, expected)
                self.assertEqual(loaded.command("stain"),
                                 ["stain", "profile", "--scale", "67", "--fps", "144",
                                  "--arrows", "game"])

    def test_base_resolution_is_independent_of_scale(self):
        for default in ("logical", "native"):
            with patch.object(launcher, "DEFAULT_RESOLUTION", default):
                for mode in ("logical", "native"):
                    settings = launcher.Settings(scale=65, resolution=mode)
                    launcher.save_settings(self.config, settings)
                    loaded = launcher.load_settings(self.config)
                    self.assertEqual(loaded, settings)
                    args = ["stain", "play", "--scale", "65"]
                    if mode != default:
                        args.extend(["--resolution", mode])
                    self.assertEqual(loaded.command("stain"), args)

    def test_stretch_presets_custom_sizes_and_play_options(self):
        presets = [f"{w}x{h}" for w, h, _ in launcher.STRETCH_PRESETS]
        self.assertIn("1280x960", presets)
        self.assertEqual(len(presets), len(set(presets)))
        for size in (*presets, "320x180", "7680x4320", "321x4320", "7680x181", "1213x907"):
            with self.subTest(size=size):
                settings = launcher.Settings(75, 144, "profile", "game", "weave", size, 15, 0)
                launcher.save_settings(self.config, settings)
                loaded = launcher.load_settings(self.config)
                self.assertEqual(loaded, settings)
                expected = ["--scale", "75", "--fps", "144", "--arrows", "game",
                            "--resolution", size, "--background-fps", "15", "--volume", "0"]
                self.assertEqual(loaded.command("stain"), ["stain", "profile", *expected])
                self.assertEqual(loaded.command("stain", rejoin=True),
                                 ["stain", "rejoin", *expected])
        self.assertEqual(launcher.Settings(background_fps=240, volume=99).command("stain"),
                         ["stain", "play", "--scale", "100", "--background-fps", "240",
                          "--volume", "99"])
        self.assertEqual(launcher.Settings(background_fps=73).command("stain")[-1], "73")

    def test_stretch_rejects_invalid_and_noncanonical_sizes(self):
        self.config.parent.mkdir(parents=True)
        for size in ("", "stretch", "320", "x180", "320x", "320x180x1", "319x180", "320x179",
                     "7681x4320", "7680x4321", "7680x-180", "0320x180", "320x0180", "320×180",
                     "320X180", "３２０x180", "320x١٨٠", " 320x180", "320 x 180", "320x180\n",
                     "+320x180", "320x+180", "320x180 --fps 60", "1" * 5000 + "x180", ["320x180"]):
            with self.subTest(size=str(size)[:40]):
                settings = launcher.Settings(fps=144, resolution=size)
                self.config.write_text(json.dumps(settings._asdict()))
                self.assertEqual(launcher.load_settings(self.config), launcher.Settings())
                with self.assertRaises(ValueError):
                    settings.command("stain")
                with self.assertRaises(ValueError):
                    launcher.save_settings(self.config, settings)

    def test_shader_round_trip_keeps_launcher_options_out_of_player_arguments(self):
        for effect in ("off", "vivid", "sharp", "crt", "Local effect.fx"):
            settings = launcher.Settings(shader=effect)
            launcher.save_settings(self.config, settings)
            self.assertEqual(launcher.load_settings(self.config), settings)
            self.assertEqual(settings.command("stain"), ["stain", "play", "--scale", "100"])

    def test_only_private_complete_server_record_offers_rejoin(self):
        with patch.dict(os.environ, XDG_DATA_HOME=str(self.home)):
            server = self.home / "stain/player/last-server"
            self.assertFalse(launcher.can_rejoin())
            server.parent.mkdir(parents=True)
            server.write_bytes(SERVER)
            server.chmod(0o600)
            self.assertTrue(launcher.can_rejoin())
            server.chmod(0o644)
            self.assertFalse(launcher.can_rejoin())
            server.chmod(0o600)
            for data in (b"", SERVER.rstrip(), SERVER * 2, SERVER + b"private", b"\xff",
                         SERVER.replace(b"123&", b"9223372036854775808&"),
                         SERVER.replace(b"123&", b"0123&"), SERVER.replace(b"123&", b"0&"),
                         SERVER.split(b"=")[0], SERVER.replace(b"abc", b"ZZZ"),
                         SERVER.split(b"&")[0] + b"&gameInstanceId="
                         b"00000000-0000-0000-0000-000000000000\n"):
                server.write_bytes(data)
                self.assertFalse(launcher.can_rejoin())
            server.write_bytes(SERVER)
            other = server.with_suffix(".other")
            os.link(server, other)
            self.assertFalse(launcher.can_rejoin())
            server.unlink()
            server.symlink_to(other)
            self.assertFalse(launcher.can_rejoin())
            server.unlink()
            os.mkfifo(server, 0o600)
            self.assertFalse(launcher.can_rejoin())

    def test_round_trip(self):
        self.assertEqual(launcher.FPS_TARGETS[-1], 4000)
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
                             ("arrows", True), ("arrows", ["game"]), ("arrows", "game --fps 100"),
                             ("arrow_speed", 24), ("arrow_speed", 501), ("arrow_speed", False),
                             ("arrow_speed", 100.0), ("arrow_speed", "100"),
                             ("theme", False), ("theme", None), ("theme", ["rift"]),
                             ("theme", "../rift"), ("theme", "split --fps 60"),
                             ("resolution", False), ("resolution", "logical --scale 65"),
                             ("background_fps", False), ("background_fps", "15"),
                             ("background_fps", 14), ("background_fps", 241),
                             ("volume", True), ("volume", -1), ("volume", 101), ("volume", 15.0),
                             ("shader", "../effect.fx"), ("shader", False), ("shader", "fake"),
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

    def test_missing_or_incomplete_package_shows_install_progress(self):
        with patch.dict(os.environ, XDG_DATA_HOME=str(self.home)):
            self.assertTrue(launcher.needs_download())
            packages = "packages-arm64" if os.uname().machine.lower() in ("aarch64", "arm64") else "packages"
            current = self.home / "stain" / packages / "current"
            current.parent.mkdir(parents=True)
            current.symlink_to("builds/123")
            self.assertTrue(launcher.needs_download())
            (current.parent / "builds/123").mkdir(parents=True)
            for name in ("verified.txt", "base.apk", "libroblox.so"):
                self.assertTrue(launcher.needs_download())
                (current / name).touch()
                self.assertTrue(launcher.needs_download())
                (current / name).write_text("placeholder")
            self.assertFalse(launcher.needs_download())
            (current / "libroblox.so").unlink()
            (current / "libroblox.so").symlink_to("base.apk")
            self.assertTrue(launcher.needs_download())

    def test_install_failure_messages(self):
        for category, detail in ((b"network", "network"), (b"tls", "certificates"),
                                 (b"mirror", "APKPure"), (b"missing-tools", "Android SDK"),
                                 (b"verification", "verification"), (b"disk", "free space"),
                                 (b"busy", "Another install"), (b"package", "package"),
                                 (b"unknown", "retry")):
            with self.subTest(category=category), tempfile.TemporaryFile() as log:
                os.write(log.fileno(), b"private URL\xff\nSTAIN_INSTALL_ERROR=" + category + b"\n")
                message = launcher.install_error(log)
                self.assertIn(detail, message)
                self.assertNotIn("private", message)

    def test_install_failure_ignores_untrusted_or_stale_output(self):
        fallback = launcher.install_error(None)
        self.assertIn("retry", fallback)
        marker = b"STAIN_INSTALL_ERROR=tls\n"
        for data in (b"", b"private path\xff", b"private " + marker,
                     b"STAIN_INSTALL_ERROR=tls private\n", marker + b"x" * 8192,
                     marker + b"STAIN_INSTALL_ERROR=private\n"):
            with self.subTest(length=len(data)), tempfile.TemporaryFile() as log:
                os.write(log.fileno(), data)
                self.assertEqual(launcher.install_error(log), fallback)
        with tempfile.TemporaryFile() as log, patch.object(os, "pread", side_effect=OSError):
            self.assertEqual(launcher.install_error(log), fallback)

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
        self.assertNotIn("Traceback", run.stderr)
        self.assertEqual((self.home / "arguments").read_text().splitlines(),
                         ["profile", "--scale", "75", "--fps", "2000", "--arrows", "game",
                          "--resolution", "1222x902", "--background-fps", "30", "--volume", "0"])
        self.assertEqual(launcher.load_settings(self.config),
                         launcher.Settings(75, 2000, "profile", "game", "weave", "1222x902", 30, 0))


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

    def controls_for(window):
        from gi.repository import Gtk

        return {w.get_text(): w.get_mnemonic_widget() for w in widgets(window.get_child())
                if isinstance(w, Gtk.Label) and w.get_mnemonic_widget()}

    def shortcut(window, title):
        from gi.repository import Gtk

        button = next(w for w in widgets(window) if w.has_css_class("readout")
                      and w.get_tooltip_text() == title)
        assert button.get_mapped()
        button.emit("clicked")

    def reopen():
        from gi.repository import Gtk

        app = Gtk.Application.get_default()
        old = app.get_active_window()
        try:
            # Open needs neither the settings widgets nor a shader directory scan.
            with patch.object(launcher, "needs_download", return_value=False), \
                    patch.object(os, "execve") as launch:
                old.get_default_widget().emit("clicked")
                launch.assert_called_once()
            scans.assert_not_called()
            assert not any(isinstance(w, (Gtk.DropDown, Gtk.Spinner)) for w in widgets(old))

            # A readout can be the first way into Settings. Reuse its page,
            # refresh canceled values and release the entire window on close.
            for title, name in (("Recording", "Performance data"), ("Render scale", "Render scale"),
                                ("FPS target", "FPS target")):
                shortcut(old, title)
                controls = controls_for(old)
                target = controls[name]
                assert target.get_mapped()
                assert old.get_focus() == target or old.get_focus().is_ancestor(target)
                assert controls["Volume"].get_value() == 100
                controls["Volume"].set_value(17)
                controls["Cancel"].emit("clicked")
            scans.assert_called_once()
            scans.reset_mock()
            old.close()
            app.activate()
            GLib.idle_add(interact, weakref.ref(old))
        except Exception:
            app.quit()
            raise

    def interact(previous):
        from gi.repository import Gdk, Gtk

        app = Gtk.Application.get_default()
        try:
            gc.collect()
            assert previous() is None, "closed launcher is still retained"
            window = app.get_active_window()
            app.activate()
            assert app.get_windows() == [window]
            assert not launcher.settings_path().exists()
            feedback = next(w for w in widgets(window.get_child())
                            if w.get_accessible_role() == Gtk.AccessibleRole.ALERT)
            assert not feedback.get_visible()
            controls = controls_for(window)
            scans.assert_not_called()
            assert "Save" not in controls
            hero = next(w for w in widgets(window.get_child()) if isinstance(w, Gtk.Picture))
            assert hero.get_paintable() and hero.get_alternative_text() == "Stain"

            def summary():
                return [w.get_text() for w in widgets(window.get_child())
                        if isinstance(w, Gtk.Label) and w.has_css_class("stat") and w.get_mapped()]

            assert summary() == ["In-game", "100%", "Off"]
            assert window.get_default_widget() == controls["Open"]
            assert not controls["Rejoin"].get_visible()

            def activation_keys(widget):
                return next(c for c in widget.observe_controllers()
                            if isinstance(c, Gtk.EventControllerKey)
                            and c.get_propagation_phase() == Gtk.PropagationPhase.CAPTURE)

            keyboard = activation_keys(window)
            # Activation repeats on a new page must await a release.
            key = Gdk.KEY_Return, 36, Gdk.ModifierType(0)
            assert not keyboard.emit("key-pressed", *key)
            controls["Settings"].emit("clicked")
            scans.assert_called_once()
            controls = controls_for(window)
            assert keyboard.emit("key-pressed", *key)
            keyboard.emit("key-released", *key)
            assert not keyboard.emit("key-pressed", *key)
            keyboard.emit("key-released", *key)
            for _ in range(2):
                assert not keyboard.emit("key-pressed", Gdk.KEY_Left, 113, Gdk.ModifierType(0))
            tabs = next(w.get_stack() for w in widgets(window) if isinstance(w, Gtk.StackSwitcher))
            resolution = controls["Resolution"]
            assert resolution.get_selected() == launcher.RESOLUTIONS.index(launcher.DEFAULT_RESOLUTION)
            entries = {w.get_placeholder_text(): w for w in widgets(window) if isinstance(w, Gtk.Entry)}
            width, height = entries["Width"], entries["Height"]
            assert not width.get_mapped() and not height.get_mapped()
            resolution.set_selected(len(launcher.RESOLUTIONS))
            assert resolution.get_selected_item().get_string() == "Stretch"
            assert width.get_mapped() and height.get_mapped()
            presets = next(w for w in widgets(window) if isinstance(w, Gtk.MenuButton)
                           and w.has_css_class("presets"))
            presets.popup()
            preset = next(w for w in widgets(presets.get_popover())
                          if isinstance(w, Gtk.Label) and w.get_text() == "1440 × 1080")
            preset.get_ancestor(Gtk.Button).emit("clicked")
            assert (width.get_text(), height.get_text()) == ("1440", "1080")
            controls["Background FPS"].set_selected(launcher.BACKGROUND_FPS.index(45))
            width.set_text("0319")
            assert width.has_css_class("invalid") and not height.has_css_class("invalid")
            tabs.set_visible_child_name("_General")
            controls["Volume"].set_value(40)
            controls["Save"].emit("clicked")
            assert not launcher.settings_path().exists()
            assert width.get_mapped() and window.get_focus().is_ancestor(width)
            width.set_text("1222")
            height.set_text("902")
            assert not width.has_css_class("invalid")
            tabs.set_visible_child_name("S_haders")
            shader = controls["Shader"]
            assert any(isinstance(w, Gtk.Label) and w.get_mapped() and
                       "Experimental" in w.get_text() for w in widgets(window))
            shader.set_selected(1)
            assert shader.get_selected_item().get_string() == "Vivid"
            tabs.set_visible_child_name("_General")
            # FastFlags has its own Save. Returning to Settings must keep
            # all unsaved controls without writing launcher.json.
            controls["FastFlags"].emit("clicked")
            assert window.get_default_widget() is None
            flags = next(w for w in widgets(window) if isinstance(w, Gtk.Stack)
                         and w.has_css_class("flags"))
            assert flags.get_mapped()
            assert flags.search == window.get_focus() or window.get_focus().is_ancestor(flags.search)
            flags.on_escape()
            assert not flags.get_mapped() and window.get_default_widget() == controls["Save"]
            assert controls["Volume"].get_mapped() and controls["Volume"].get_value() == 40
            assert width.get_text() == "1222" and not launcher.settings_path().exists()
            # A key that dismisses a popup must not also close Settings
            # or reopen the same dropdown when the next repeat arrives.
            arrows = controls["Left/right arrows"]
            theme = controls["Theme"]
            assert isinstance(theme, Gtk.DropDown)
            assert list(controls).index("Theme") > list(controls).index("Left/right arrows")
            model = theme.get_model()
            assert tuple(model.get_item(i).get_string().casefold()
                         for i in range(model.get_n_items())) == THEMES
            assert theme.get_selected() == THEMES.index("split")
            menu = Gtk.Popover()
            menu.set_parent(arrows)
            menu.set_child(Gtk.Button(label="Choice"))
            for event in (key, (Gdk.KEY_Escape, 9, Gdk.ModifierType(0))):
                menu.popup()
                menu.get_child().grab_focus()
                assert not activation_keys(menu).emit("key-pressed", *event)
                menu.popdown()
                arrows.grab_focus()
                assert keyboard.emit("key-pressed", *event)
                keyboard.emit("key-released", *event)
                assert not keyboard.emit("key-pressed", *event)
                keyboard.emit("key-released", *event)
            menu.unparent()
            # Queued keyboard activations can arrive after switching pages.
            with patch.object(os, "execve") as launch:
                controls["Open"].emit("clicked")
                launch.assert_not_called()
            theme.set_selected(THEMES.index("draft"))
            controls["Render scale"].set_value(80)
            assert arrows.get_selected_item().get_string() == "Camera"
            speed = controls["Arrow speed"]
            assert speed.get_mapped() and speed.get_value() == 200
            speed.set_value(100)
            arrows.set_selected(launcher.ARROWS.index("game"))
            assert arrows.get_selected_item().get_string() == "Game keys"
            assert not speed.get_mapped()
            arrows.set_selected(launcher.ARROWS.index("camera"))
            assert speed.get_mapped() and speed.get_value() == 100
            arrows.set_selected(launcher.ARROWS.index("game"))
            controls["Cancel"].emit("clicked")
            controls["Save"].emit("clicked")
            assert not launcher.settings_path().exists()
            assert summary() == ["In-game", "100%", "Off"]
            controls["Settings"].emit("clicked")
            assert controls["Render scale"].get_value() == 100
            assert controls["Volume"].get_value() == 100
            assert controls["Arrow speed"].get_value() == 200
            assert controls["Background FPS"].get_selected() == 0
            assert shader.get_selected() == 0 and not width.get_mapped()
            assert resolution.get_selected() == launcher.RESOLUTIONS.index(launcher.DEFAULT_RESOLUTION)
            assert theme.get_selected() == THEMES.index("split")
            assert arrows.get_selected_item().get_string() == "Camera"
            # Deliver a keyboard activation after canceling and reopening.
            # Split the two signals explicitly to avoid a timing-dependent test.
            save = controls["Save"]
            pause = save.connect("activate", lambda b: b.stop_emission_by_name("activate"))
            save.activate()
            save.disconnect(pause)
            controls["Cancel"].emit("clicked")
            controls["Settings"].emit("clicked")
            save.emit("clicked")
            assert not launcher.settings_path().exists()
            assert window.get_default_widget() == save
            controls["Render scale"].set_value(75)
            resolution.set_selected(len(launcher.RESOLUTIONS))
            width.set_text("1222")
            height.set_text("902")
            assert any(isinstance(w, Gtk.Label) and w.get_mapped() and
                       "917 × 677" in w.get_text() for w in widgets(window))
            controls["Background FPS"].set_selected(launcher.BACKGROUND_FPS.index(30))
            controls["Volume"].set_value(0)
            controls["FPS target"].set_selected(launcher.FPS_TARGETS.index(2000))
            controls["Performance data"].set_selected(launcher.MODES.index("profile"))
            arrows.set_selected(launcher.ARROWS.index("game"))
            theme.set_selected(THEMES.index("rift"))
            with patch.object(launcher, "save_settings", side_effect=PermissionError):
                controls["Save"].emit("clicked")
            assert feedback.get_visible() and "save settings" in feedback.get_text()
            assert window.get_default_widget() == controls["Save"]
            assert not launcher.settings_path().exists()
            assert theme.get_selected() == THEMES.index("rift")
            # Double-clicking Save must not click Open in the same spot.
            stack = next(w for w in widgets(window.get_child())
                         if isinstance(w, Gtk.Stack) and w.has_css_class("pages"))
            clicks = next(c for c in stack.observe_controllers() if isinstance(c, Gtk.GestureClick))
            with patch.object(clicks, "set_state") as claim:
                clicks.emit("pressed", 1, 100, 100)
                controls["Save"].emit("clicked")
                clicks.emit("pressed", 2, 100, 100)
                claim.assert_called_once_with(Gtk.EventSequenceState.CLAIMED)
                clicks.emit("pressed", 1, 200, 100)
                claim.assert_called_once()
            assert not feedback.get_visible()
            assert summary() == ["2,000 FPS", "75%", "Detailed profile"]
            # Check the visible home artwork before reopening Settings or restarting.
            def artwork():
                picture = next(w for w in widgets(window.get_child())
                               if isinstance(w, Gtk.Picture) and w.get_mapped())
                assert picture.get_paintable()
                return picture.get_paintable(), tuple(picture.get_css_classes()), tuple(
                    stack.get_visible_child().get_css_classes()), tuple(window.get_css_classes())

            cycle = ("rift", "afterimage", "draft", "split", "weave")
            for index, name in enumerate(cycle):
                assert window.get_default_widget() == controls["Open"]
                assert launcher.load_settings(launcher.settings_path()) == launcher.Settings(
                    75, 2000, "profile", "game", name, "1222x902", 30, 0)
                current = artwork()
                assert all(w.get_paintable() for w in widgets(window)
                           if isinstance(w, Gtk.Picture) and w.get_mapped())
                if name == "draft":
                    shortcut(window, "Arrow keys")
                    assert arrows.get_mapped()
                    assert window.get_focus() == arrows or window.get_focus().is_ancestor(arrows)
                else:
                    controls["Settings"].emit("clicked")
                scans.assert_called_once()
                assert theme.get_selected() == THEMES.index(name)
                assert (width.get_text(), height.get_text()) == ("1222", "902")
                assert controls["Volume"].get_value() == 0
                if index == len(cycle) - 1:
                    break
                next_name = cycle[index + 1]
                theme.set_selected(THEMES.index(next_name))
                controls["Save"].emit("clicked")
                assert artwork() != current, next_name
            assert arrows.get_selected_item().get_string() == "Game keys"
            record = launcher.data_root() / "player/last-server"
            record.parent.mkdir(parents=True)
            record.write_bytes(SERVER)
            record.chmod(0o600)
            controls["Cancel"].emit("clicked")
            assert window.get_default_widget() == controls["Open"]
            assert controls["Rejoin"].get_mapped()
            with patch.object(launcher, "needs_download", return_value=False), \
                    patch.object(os, "execve") as attempt:
                controls["Rejoin"].emit("clicked")
                assert attempt.call_args.args[1] == [
                    str(program), "rejoin", "--scale", "75", "--fps", "2000",
                    "--arrows", "game", "--resolution", "1222x902",
                    "--background-fps", "30", "--volume", "0"]
                record.unlink()
                controls["Rejoin"].emit("clicked")
                assert feedback.get_visible() and not controls["Rejoin"].get_visible()
                attempt.assert_called_once()
                # The private X server has no Wayland session. A shader
                # request must explain this instead of silently starting.
                controls["Settings"].emit("clicked")
                shader.set_selected(1)
                controls["Save"].emit("clicked")
                controls["Open"].emit("clicked")
                assert feedback.get_visible() and "Wayland" in feedback.get_text()
                attempt.assert_called_once()
                controls["Settings"].emit("clicked")
                assert shader.get_selected() == 1
                shader.set_selected(0)
                controls["Save"].emit("clicked")
            with patch.object(launcher, "needs_download", return_value=False), \
                    patch.object(os, "execve", side_effect=FileNotFoundError) as attempt:
                controls["Open"].emit("clicked")
            player_env = attempt.call_args.args[2]
            assert "GSK_RENDERER" not in player_env and "GDK_DISABLE" not in player_env
            assert feedback.get_visible() and "open Stain" in feedback.get_text()
            assert not (Path.home() / "arguments").exists()
            # A native installation has no bundled verifier. Its first Open
            # still shows installation progress and offers a retry on failure.
            with patch.object(subprocess, "Popen", side_effect=PermissionError) as spawn:
                controls["Open"].emit("clicked")
                assert spawn.call_args.kwargs["stderr"].closed
            assert feedback.get_visible() and "start the installer" in feedback.get_text()
            assert controls["Open"].get_sensitive() and controls["Settings"].get_sensitive()
            with patch.object(subprocess, "Popen") as spawn, patch.object(GLib, "timeout_add") as timer:
                spawn.return_value.poll.side_effect = [None, 1]
                controls["Open"].emit("clicked")
                check_sync = timer.call_args.args[1]
                assert spawn.call_args.args[0] == [str(program), "sync"]
                log = spawn.call_args.kwargs["stderr"]
                assert os.fstat(log.fileno()).st_mode & 0o077 == 0
                os.write(log.fileno(), b"x" * 131072 + b"\nprivate URL\nSTAIN_INSTALL_ERROR=network\n"
                                       b"Parent launcher notice\n")
                assert check_sync() and not controls["Open"].get_sensitive()
                controls["Open"].emit("clicked")
                controls["Settings"].emit("clicked")
                spawn.assert_called_once()
                timer.assert_called_once()
                assert summary() == ["Downloading and verifying Roblox…"]
                assert any(w.get_accessible_role() == Gtk.AccessibleRole.STATUS and w.get_mapped()
                           for w in widgets(window.get_child()))
                assert not check_sync() and controls["Open"].get_sensitive()
                assert summary() == ["2,000 FPS", "75%", "Detailed profile"]
                assert feedback.get_visible()
                assert feedback.get_text() == launcher.INSTALL_ERRORS[b"network"]
                assert log.closed
                assert not any(isinstance(w, Gtk.Spinner) for w in widgets(window))
                with patch.object(tempfile, "TemporaryFile", side_effect=OSError):
                    spawn.return_value.poll.side_effect = [1]
                    controls["Open"].emit("clicked")
                    assert spawn.call_args.kwargs["stderr"] == subprocess.DEVNULL
                    assert not timer.call_args.args[1]()
                    assert feedback.get_text() == launcher.INSTALL_ERRORS[b"unknown"]
                controls["Open"].emit("clicked")
                assert not feedback.get_visible()
                # A completed sync may still have a pending poll when the
                # user closes the launcher and immediately reopens it.
                spawn.return_value.poll.side_effect = None
                spawn.return_value.poll.return_value = 0
                check_sync = timer.call_args.args[1]
                with patch.object(os, "execve") as launch:
                    window.close()
                    assert spawn.call_args.kwargs["stderr"].closed
                    app.activate()
                    reopened = app.get_active_window()
                    assert reopened is not window
                    assert not check_sync()
                    # GTK can detach a window without a close request.
                    # Cancel only its own running install, exactly once.
                    spawn.return_value.poll.return_value = None
                    reopened.get_default_widget().emit("clicked")
                    check_sync = timer.call_args.args[1]
                    with patch.object(os, "killpg") as stop:
                        reopened.destroy()
                        assert spawn.call_args.kwargs["stderr"].closed
                        app.activate()
                        reopened = app.get_active_window()
                        stop.assert_called_once_with(spawn.return_value.pid, signal.SIGTERM)
                    spawn.return_value.poll.return_value = 0
                    assert not check_sync()
                    launch.assert_not_called()
                reopened.get_default_widget().emit("clicked")
            # An explicit Open in the new window replaces it with the fake player.
            timer.call_args.args[1]()
        finally:
            # Only a successful exec reaches the fake player's exit code.
            app.quit()

    shaders = launcher.sibling("shaders")
    with patch.object(shaders, "effects", wraps=shaders.effects) as scans:
        GLib.idle_add(reopen)
        return launcher.main(str(program))


if __name__ == "__main__":
    if sys.argv[1:] == ["--gtk"]:
        sys.exit(exercise_window())
    unittest.main()
