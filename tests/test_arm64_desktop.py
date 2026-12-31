"""Exercise the portable desktop installer without mounting or running a game."""

import configparser
from pathlib import Path
import shutil
import subprocess
import tempfile
import unittest


PACKAGING = Path(__file__).resolve().parents[1] / "packaging"
DESKTOP = Path("applications/stain.desktop")
ICON = Path("icons/hicolor/scalable/apps/stain.svg")


class Arm64Desktop(unittest.TestCase):
    def setUp(self):
        self.root = Path(self.enterContext(tempfile.TemporaryDirectory())).resolve()
        self.home = self.root / "test user"
        self.home.mkdir()
        self.data = self.root / "custom data"
        self.env = {"HOME": str(self.home), "XDG_DATA_HOME": str(self.data),
                    "PATH": "/usr/bin:/bin"}
        app = self.root / "Stain extracted"
        bin_dir = app / "usr/bin"
        bin_dir.mkdir(parents=True)
        self.entry = app / "AppRun"
        shutil.copy2(PACKAGING / "arm64/AppRun", self.entry)
        shutil.copy2(PACKAGING / "arm64/desktop.py", bin_dir)
        # A fallthrough to the regular launcher must fail even a refusal test.
        launcher = bin_dir / "stain"
        launcher.write_text('#!/bin/sh\ntouch "$HOME/launched"\n')
        launcher.chmod(0o755)
        # Mirror the desktop and icon staged by bin/stage-arm64-appdir.
        share = app / "usr/share"
        for path in (share / DESKTOP, share / ICON):
            path.parent.mkdir(parents=True)
        template = (PACKAGING / "stain.desktop").read_text()
        staged = template.replace('"@STAIN@"', "stain").replace("xdg-terminal-exec --hold -- ", "")
        (share / DESKTOP).write_text(staged)
        shutil.copyfile(PACKAGING / "stain.svg", share / ICON)

    def install(self, *args, success=True):
        result = subprocess.run([self.entry, "--install-desktop", *args], cwd=self.root,
                                env=self.env, text=True, capture_output=True)
        self.assertFalse((self.home / "launched").exists())
        self.assertEqual(result.returncode == 0, success, result)

    def check_shortcut(self, command):
        path = self.data / DESKTOP
        if validator := shutil.which("desktop-file-validate", path=self.env["PATH"]):
            subprocess.run([validator, path], env=self.env, check=True)
        config = configparser.ConfigParser(interpolation=None)
        config.optionxform = str
        config.read_string(path.read_text())
        entry = config["Desktop Entry"]
        self.assertEqual(entry["Type"], "Application")
        self.assertEqual(entry["Name"], "Stain")
        self.assertEqual(entry["Terminal"], "false")
        self.assertEqual(entry["Icon"], path.stem)
        self.assertEqual(entry["StartupWMClass"], path.stem)
        self.assertEqual((self.data / ICON).read_bytes(), (PACKAGING / "stain.svg").read_bytes())
        self.assertEqual(entry["Exec"], command)
        self.assertEqual(entry["Actions"], "scale75;meter;sync;")
        for action, args in (("scale75", "play --scale 75"), ("meter", "meter"), ("sync", "sync")):
            self.assertEqual(config[f"Desktop Action {action}"]["Exec"], f"{command} {args}")

    def test_archive_with_default_data_home(self):
        del self.env["XDG_DATA_HOME"]
        self.data = self.home / ".local/share"
        link = self.root / "linked AppRun"
        link.symlink_to(self.entry)
        self.entry = link
        self.install()
        link.unlink()
        self.check_shortcut(f'"{self.root}/Stain extracted/AppRun"')

    def test_appimage_survives_unmount_and_reinstall(self):
        image = self.root / "Stain portable.AppImage"
        shutil.copy2(self.entry.parent / "usr/bin/stain", image)
        self.env["APPIMAGE"] = str(image)
        self.install()
        self.check_shortcut(f'"{image}"')
        self.assertFalse((self.home / ".local/share" / DESKTOP).exists())
        # GIO checks the first executable token before expanding literal %%.
        moved = image.rename(self.root / '50% $ "test".AppImage')
        self.env["APPIMAGE"] = str(moved)
        self.install()
        shutil.rmtree(self.entry.parent)
        self.check_shortcut(f'/usr/bin/env -- "{self.root}/' + r'50%% \\$ \\"test\\".AppImage"')

    def test_native_shortcut_is_preserved(self):
        path = self.data / DESKTOP
        path.parent.mkdir(parents=True)
        template = (PACKAGING / "stain.desktop").read_text()
        native = template.replace("@STAIN@", str(self.home / ".local/lib/stain/stain"))
        path.write_text(native)
        self.install(success=False)
        self.assertEqual(path.read_text(), native)
        self.assertFalse((self.data / ICON).exists())

    def test_unowned_icon_and_dangling_link_are_preserved(self):
        icon = self.data / ICON
        icon.parent.mkdir(parents=True)
        icon.write_bytes(b"other application")
        self.install(success=False)
        self.assertEqual(icon.read_bytes(), b"other application")
        self.assertFalse((self.data / DESKTOP).exists())
        icon.unlink()
        icon.symlink_to("absent")
        self.install(success=False)
        self.assertEqual(icon.readlink(), Path("absent"))
        self.assertFalse(icon.exists())
        self.assertFalse((self.data / DESKTOP).exists())

    def test_local_edits_block_reinstall(self):
        self.install()
        for path in (self.data / DESKTOP, self.data / ICON):
            with self.subTest(path=path):
                original = path.read_bytes()
                path.write_bytes(original + b"\n# local edit")
                self.install(success=False)
                self.assertEqual(path.read_bytes(), original + b"\n# local edit")
                path.write_bytes(original)

    def test_failed_shortcut_publication_rolls_back_icon(self):
        self.data.mkdir()
        blocked = self.data / "applications"
        blocked.write_bytes(b"existing file")
        self.install(success=False)
        self.assertEqual(blocked.read_bytes(), b"existing file")
        self.assertFalse((self.data / ICON).exists())
        blocked.unlink()
        self.install()
        self.check_shortcut(f'"{self.entry}"')

    def test_invalid_arguments_and_paths_leave_no_shortcut(self):
        self.install("play", success=False)
        self.env["XDG_DATA_HOME"] = "relative"
        self.install(success=False)
        self.assertFalse((self.root / "relative").exists())
        self.env["XDG_DATA_HOME"] = str(self.data)
        image = self.root / "bad\nname.AppImage"
        shutil.copy2(self.entry, image)
        self.env["APPIMAGE"] = str(image)
        self.install(success=False)
        self.assertFalse((self.data / DESKTOP).exists())
        self.assertFalse((self.data / ICON).exists())
