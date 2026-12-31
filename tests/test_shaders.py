"""Offline compositor and player doubles. Never open a real display or profile."""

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

from tools import shaders


class Shaders(unittest.TestCase):
    def setUp(self):
        temp = tempfile.TemporaryDirectory(prefix="stain shaders ")
        self.addCleanup(temp.cleanup)
        self.home = Path(temp.name)
        self.directory = self.home / ".local/share/gamescope/reshade/Shaders"
        self.script = self.home / "shaders.py"
        shutil.copyfile(shaders.__file__, self.script)
        self.stain = self.home / "stain"
        self.stain.write_text("""#!/usr/bin/python3 -I
import json, os, sys
print(json.dumps([sys.argv, dict(os.environ)]))
""")
        self.stain.chmod(0o700)
        self.gamescope = self.home / "gamescope"
        self.gamescope.write_text("""#!/usr/bin/python3 -I
import json, os, sys
assert os.environ.get("ENABLE_GAMESCOPE_WSI") == "0"
assert os.environ.get("DISABLE_GAMESCOPE_WSI") == "1"
if sys.argv[1:] == ["--help"]:
    print("--backend --expose-wayland --reshade-effect --reshade-technique-idx", file=sys.stderr)
    print("--scaler --force-windows-fullscreen", file=sys.stderr)
    sys.exit(0)
assert sys.argv[1:5] == ["--backend", "wayland", "--expose-wayland", "--reshade-effect"]
assert sys.argv[6:8] == ["--reshade-technique-idx", "0"]
assert os.path.isfile(os.path.join(os.environ["HOME"], ".local/share/gamescope/reshade/Shaders", sys.argv[5]))
start = sys.argv.index("--") + 1
print(json.dumps(sys.argv[:start]), flush=True)
os.environ.pop("SDL_VIDEO_DRIVER", None)
os.execv(sys.argv[start], sys.argv[start:])
""")
        self.gamescope.chmod(0o700)
        self.env = {"HOME": str(self.home), "PATH": str(self.home),
                    "XDG_DATA_HOME": str(self.home / "different data"), "WAYLAND_DISPLAY": "fake"}
        self.command = [str(self.stain), "play", "--fps", "144"]

    def cli(self, *args, env=None, code=0):
        run = subprocess.run([sys.executable, "-I", "-B", self.script, *args],
                             env=self.env if env is None else env, capture_output=True,
                             text=True, timeout=5, cwd=self.home)
        self.assertEqual(run.returncode, code, run.stderr)
        return run

    def test_off_keeps_arguments_environment_and_files_untouched(self):
        self.gamescope.unlink()
        env = {"HOME": str(self.home), "FLATPAK_ID": "test", "ENABLE_GAMESCOPE_WSI": "user"}
        expected = env.copy()
        with patch("subprocess.run", side_effect=AssertionError):
            argv, child = shaders.launch_plan("off", self.command, env)
        self.assertIs(argv, self.command)
        self.assertIs(child, env)
        self.assertEqual(env, expected)
        player, actual = json.loads(self.cli("play", "off", "--fps", "144", env=env).stdout)
        self.assertEqual(player, self.command)
        self.assertEqual(actual["ENABLE_GAMESCOPE_WSI"], "user")
        self.assertNotIn("DISABLE_GAMESCOPE_WSI", actual)
        args = ["play", "--scale", "75", "--resolution", "1280x960"]
        player, actual = json.loads(self.cli("play", "off", *args[1:], env=env).stdout)
        self.assertEqual(player, [str(self.stain), *args])
        self.assertNotIn("SDL_VIDEO_DRIVER", actual)
        self.assertFalse(self.directory.exists())

    def test_end_to_end_presets_and_player_options(self):
        for command, effect in (("play", "vivid"), ("meter", "crt"), ("rejoin", "sharp"),
                                ("profile", "sharp")):
            with self.subTest(command=command):
                options = ["--fps", "240", "--resolution", "logical", "--scale", "75"]
                lines = self.cli(command, effect, *options).stdout.splitlines()
                wrapper, (player, actual) = map(json.loads, lines)
                self.assertEqual(player, [str(self.stain), command, *options])
                self.assertNotIn("SDL_VIDEO_DRIVER", actual)
                self.assertNotIn("-S", wrapper)
                self.assertEqual(actual["XDG_DATA_HOME"], self.env["XDG_DATA_HOME"])
                self.assertEqual(actual["ENABLE_GAMESCOPE_WSI"], "0")
                self.assertEqual(actual["DISABLE_GAMESCOPE_WSI"], "1")
                self.assertFalse(any(k.startswith(("VK_", "LD_")) for k in actual))
                self.assertRegex(wrapper[5], rf"^Stain/{effect}-[0-9a-f]{{12}}\.fx$")
                preset = self.directory / wrapper[5]
                self.assertEqual(preset.stat().st_mode & 0o777, 0o600)
                source = preset.read_text()
                self.assertIn(" : COLOR", source)
                self.assertEqual(source.count("pass {"), 1)
                self.assertNotIn("#include", source)
                self.assertNotIn("DEPTH", source)
        self.assertEqual(len(list((self.directory / "Stain").iterdir())), 3)
        self.assertEqual(shaders.effects(self.env), shaders.PRESETS)

    def test_fixed_stretch_applies_scale_once_inside_one_compositor(self):
        cases = (("play", "1280x960", "75", "960", "720"),
                 ("rejoin", "1305x707", "50", "653", "354"),
                 ("profile", "320x180", "25", "80", "45"),
                 ("meter", "7680x4320", None, "7680", "4320"))
        for command, size, scale, width, height in cases:
            with self.subTest(command=command):
                opts = ["--scale", scale] if scale else []
                opts += ["--volume", "0", "--resolution", size, "--arrows", "game"]
                lines = self.cli(command, "sharp", *opts).stdout.splitlines()
                wrapper, (player, actual) = map(json.loads, lines)
                self.assertEqual(wrapper[8:], ["-w", width, "-h", height, "-S", "stretch",
                                                "--force-windows-fullscreen", "--"])
                self.assertEqual(wrapper.count("--backend"), 1)
                self.assertEqual(actual["SDL_VIDEO_DRIVER"], "x11")
                expected = ["--scale", "100"] if scale else []
                expected += ["--volume", "0", "--resolution", "native", "--arrows", "game"]
                self.assertEqual(player, [str(self.stain), command, *expected])

    def test_bad_stretch_options_never_become_gamescope_arguments(self):
        fixed = ["--resolution", "1280x960"]
        for options in (["--resolution"], fixed * 2, fixed + ["--scale", "80"] * 2,
                        fixed + ["--scale", "24"], fixed + ["--scale", "010"],
                        fixed + ["--scale", "101"], ["--resolution", "319x180"],
                        ["--resolution", "320x179"], ["--resolution", "7681x4320"],
                        ["--resolution", "7680x4321"], ["--resolution", "0320x180"],
                        ["--resolution", "800x600 -f"]):
            with self.subTest(options=options), self.assertRaises(shaders.ShaderError):
                shaders.launch_plan("vivid", [*self.command, *options], self.env)
        self.assertFalse(self.directory.exists())

    def test_labels_and_custom_effects_are_read_only(self):
        for args in ((), ("list",), ("help",), ("--help",)):
            with self.subTest(args=args):
                message = self.cli(*args).stdout
                self.assertIn("Experimental Gamescope shaders", message)
                self.assertIn("crash on exit", message)
                self.assertIn("Off skips Gamescope", message)
                self.assertIn("Sharpen", message)
        self.assertFalse(self.directory.exists())
        self.directory.mkdir(parents=True)
        path = self.directory / "Sunset 2.fx"
        path.write_text("// trusted user file")
        path.chmod(0o644)
        self.assertEqual(shaders.effects(self.env), {**shaders.PRESETS, path.name: path.name})
        self.assertIn(path.name, self.cli("list").stdout)
        before = self.env.copy()
        argv, child = shaders.launch_plan(path.name, self.command, self.env)
        self.assertIsNot(child, self.env)
        self.assertEqual(self.env, before)
        self.assertEqual(argv[5], path.name)
        self.assertEqual(argv[9:], self.command)
        self.assertEqual(path.read_text(), "// trusted user file")
        self.assertEqual(list(self.directory.iterdir()), [path])
        path.unlink()
        with self.assertRaises(shaders.ShaderError):
            shaders.launch_plan(path.name, self.command, self.env)

    def test_compositor_failure_status_is_preserved(self):
        self.gamescope.write_text("""#!/bin/sh
if [ "$1" = --help ]; then
    echo --backend --expose-wayland --reshade-effect --reshade-technique-idx
    exit 0
fi
echo 'mock compositor failed' >&2
exit 47
""")
        run = self.cli("play", "crt", code=47)
        self.assertEqual(run.stderr, "mock compositor failed\n")
        self.assertFalse(run.stdout)

    def test_bad_custom_filenames_cannot_be_paths_or_options(self):
        for name in (None, 0, False, [], {}, "", "/tmp/look.fx", "a/b.fx", "../look.fx",
                     ".hidden.fx", "--help.fx", "bad\n.fx", "$(id).fx", "a;b.fx", "x.ini",
                     "look.fx\0", "a" * 94 + ".fx"):
            with self.subTest(name=name):
                self.assertFalse(shaders.valid_effect(name))
                with self.assertRaises(shaders.ShaderError):
                    shaders.launch_plan(name, self.command, self.env)
        self.assertTrue(shaders.valid_effect("a" * 93 + ".fx"))
        self.assertFalse(self.directory.exists())

    def test_only_regular_readable_owned_files(self):
        self.directory.mkdir(parents=True)
        (self.directory / "link.fx").symlink_to(self.stain)
        (self.directory / "folder.fx").mkdir()
        (self.directory / "empty.fx").touch()
        os.mkfifo(self.directory / "fifo.fx")
        public = self.directory / "public.fx"
        public.write_text("public")
        public.chmod(0o666)
        self.assertEqual(shaders.effects(self.env), shaders.PRESETS)
        for path in self.directory.iterdir():
            with self.subTest(path=path), self.assertRaises(shaders.ShaderError):
                shaders.launch_plan(path.name, self.command, self.env)

    def test_presets_are_never_overwritten_or_followed(self):
        cmd, _ = shaders.launch_plan("crt", self.command, self.env)
        preset = self.directory / cmd[5]
        info = preset.stat()
        shaders.launch_plan("crt", self.command, self.env)
        self.assertEqual(preset.stat().st_ino, info.st_ino)
        preset.write_text("edited")
        with self.assertRaises(shaders.ShaderError):
            shaders.launch_plan("crt", self.command, self.env)
        self.assertEqual(preset.read_text(), "edited")
        preset.unlink()
        preset.symlink_to(self.stain)
        with self.assertRaises(shaders.ShaderError):
            shaders.launch_plan("crt", self.command, self.env)
        preset.unlink()
        preset.parent.rmdir()
        preset.parent.symlink_to(self.home)
        with self.assertRaises(shaders.ShaderError):
            shaders.launch_plan("crt", self.command, self.env)
        self.assertFalse((self.home / preset.name).exists())

    def test_preset_rejects_linked_and_public_directories(self):
        parent = self.directory.parent
        parent.mkdir(parents=True)
        self.directory.symlink_to(self.home)
        with self.assertRaises(shaders.ShaderError):
            shaders.launch_plan("vivid", self.command, self.env)
        self.assertFalse((self.home / "Stain").exists())
        self.directory.unlink()
        self.directory.mkdir()
        self.directory.chmod(0o777)
        with self.assertRaises(shaders.ShaderError):
            shaders.launch_plan("vivid", self.command, self.env)
        self.assertFalse((self.directory / "Stain").exists())

    def test_another_launcher_publishes_the_preset_first(self):
        link = os.link

        def publish_first(source, target):
            link(source, target)
            raise FileExistsError()

        with patch("os.link", side_effect=publish_first):
            argv, _ = shaders.launch_plan("vivid", self.command, self.env)
        self.assertEqual(list((self.directory / "Stain").iterdir()), [self.directory / argv[5]])

    def test_unsupported_launch_fails_before_any_write(self):
        for changes, hint in (({"FLATPAK_ID": "test"}, "Flatpak"), ({"PATH": ""}, "Install"),
                              ({"HOME": "relative"}, "HOME"), ({"WAYLAND_DISPLAY": ""}, "Wayland")):
            env = {**self.env, **changes}
            with self.subTest(env=changes), self.assertRaisesRegex(shaders.ShaderError, hint):
                shaders.launch_plan("crt", self.command, env)
        with patch("subprocess.run", side_effect=subprocess.TimeoutExpired("gamescope", 2)):
            with self.assertRaisesRegex(shaders.ShaderError, "did not start"):
                shaders.launch_plan("vivid", self.command, self.env)
        self.gamescope.write_text("#!/bin/sh\necho --backend --expose-wayland\n")
        run = self.cli("play", "sharp", code=1)
        self.assertIn("Update Gamescope", run.stderr)
        self.assertNotIn(str(self.home), run.stderr)
        self.assertFalse(run.stdout)
        self.assertFalse(self.directory.exists())

    def test_cli_rejects_nonplay_commands_and_never_parses_arbitrary_options(self):
        for args in (("sync", "sharp"), ("play",), ("flags", "crt"), ("launcher", "sharp")):
            self.cli(*args, code=2)
        self.assertFalse(self.directory.exists())
        # Unsupported options remain literal and go to Stain for validation.
        literal = "$(touch file)"
        lines = self.cli("play", "vivid", "--bogus", literal).stdout.splitlines()
        player, _ = json.loads(lines[1])
        self.assertEqual(player[2:], ["--bogus", literal])
        self.assertFalse((self.home / "file").exists())


if __name__ == "__main__":
    unittest.main()
