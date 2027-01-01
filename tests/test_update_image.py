"""Offline AppImage updater tests. All images and /proc data are synthetic."""

import fcntl
import hashlib
import json
import os
from pathlib import Path
import stat
import tempfile
from types import SimpleNamespace
import unittest
from unittest.mock import patch

from tools import updates


def image(payload, machine=62):
    return b"\x7fELF\x02\x01\x01\0AI\x02" + bytes(7) + machine.to_bytes(2, "little") + payload


class ImageUpdates(unittest.TestCase):
    def setUp(self):
        temp = tempfile.TemporaryDirectory(prefix="image test ")
        self.addCleanup(temp.cleanup)
        self.base = Path(temp.name)
        self.root = self.base / ".mount_Stainxyz"
        self.bin = self.root / "usr/bin"
        self.bin.mkdir(parents=True)
        (self.root / "AppRun").touch()
        (self.bin / "stain").touch()
        self.target = self.base / "My Stain.AppImage"
        self.target.write_bytes(image(b"old"))
        self.target.chmod(0o751)
        stage = self.base / ".staging"
        stage.mkdir(mode=0o700)
        self.new = stage / "Stain-0.8.0-x86_64.AppImage"
        self.new.write_bytes(image(b"new"))
        self.proc = self.base / "proc"
        self.mounts = self.proc / "self/mountinfo"
        self.mounts.parent.mkdir(parents=True)
        self.mounted = f"1 2 0:3 / {self.root} ro,nodev - fuse.Stain {self.target.name} ro\n"
        self.mounted = self.mounted.replace("image test ", r"image\040test\040").replace("My ", r"My\040")
        self.mounts.write_text(self.mounted)
        self.enterContext(patch.dict(os.environ, {
            "APPIMAGE": str(self.target), "APPDIR": str(self.root),
            "ARGV0": "./" + self.target.name, "OWD": str(self.base),
        }, clear=True))
        self.enterContext(patch.object(updates, "_image_proc", self.proc))
        self.enterContext(patch.object(updates, "_image_origins", {}))
        self.enterContext(patch.object(os, "uname", return_value=SimpleNamespace(machine="x86_64")))

    def detect(self):
        return updates.image_target(self.bin)

    def reject(self):
        with self.assertRaises(OSError):
            updates.install_image(self.target, self.new)
        self.assertEqual(self.target.read_bytes(), image(b"old"))

    def test_quick_open_then_resume_on_new_mount(self):
        self.enterContext(patch.dict(os.environ, HOME=str(self.base)))
        self.enterContext(patch.object(updates, "VERSION", "0.7.0"))
        self.enterContext(patch.object(updates, "APP_DIR", self.bin))
        body = self.new.read_bytes()
        release = {"schema": 1, "product": updates.APP_ID, "version": "0.8.0",
                   "assets": {self.new.name: {"size": len(body), "sha256": hashlib.sha256(body).hexdigest()}}}
        snapshot = {updates.MANIFEST: json.dumps(release).encode(), updates.MANIFEST + ".sig": b"fixture"}
        downloaded = []

        def download(url, dest, limit, **kwargs):
            if dest.name == self.new.name:
                dest.write_bytes(body)
                downloaded.append(dest.stat().st_ino)
            else:
                dest.write_bytes(snapshot[dest.name])

        player = self.base / ".local/share/stain/player"
        player.mkdir(parents=True)
        self.enterContext(patch.object(updates, "verify"))
        lock = os.open(player, os.O_RDONLY | os.O_DIRECTORY)
        try:
            fcntl.flock(lock, fcntl.LOCK_EX | fcntl.LOCK_NB)
            with patch.object(updates, "download", download):
                self.assertEqual(updates.run(automatic=True)[0], "pending")
        finally:
            os.close(lock)
        pending, = updates.state_root().glob("*-pending")
        self.assertEqual(downloaded, [(pending / "payload").stat().st_ino])
        self.assertEqual(self.target.read_bytes(), image(b"old"))
        (pending / "extra").write_bytes(b"keep")

        # A new process opens the same image under a different FUSE directory.
        root = self.base / ".mount_Next"
        self.root.rename(root)
        self.mounts.write_text(self.mounted.replace(self.root.name, root.name))
        os.environ["APPDIR"] = str(root)
        updates._image_origins.clear()
        updates.APP_DIR = root / "usr/bin"
        with patch.object(updates, "download", side_effect=AssertionError("offline")):
            self.assertEqual(updates.run(automatic=True)[0], "updated")
        self.assertEqual(self.target.read_bytes(), body)
        self.assertEqual(stat.S_IMODE(self.target.stat().st_mode), 0o751)
        self.assertEqual((pending / "extra").read_bytes(), b"keep")
        self.assertFalse((pending / "payload").exists())

    def test_atomic_replacement_keeps_mode_and_open_readers(self):
        self.assertEqual(self.detect(), self.target)
        with self.target.open("rb") as reader:
            self.assertIsNone(updates.install_image(self.target, self.new))
            self.assertEqual(reader.read(), image(b"old"))
        self.assertEqual(self.target.read_bytes(), image(b"new"))
        self.assertEqual(stat.S_IMODE(self.target.stat().st_mode), 0o751)
        self.assertFalse(self.new.exists())
        self.assertIsNone(self.detect())

    def test_appdir_and_live_mount_must_match(self):
        self.assertIsNone(updates.image_target(self.root))
        for key, value in (("FLATPAK_ID", "test"), ("APPIMAGE", "relative.AppImage"),
                           ("APPDIR", "/wrong"), ("ARGV0", "missing"), ("OWD", "")):
            with self.subTest(key=key), patch.dict(os.environ, {key: value}):
                self.assertIsNone(self.detect())
        for bad in ("", self.mounted.replace("ro,", "rw,"), self.mounted.replace("My", "Other"),
                    self.mounted.replace("fuse.", "ext4."), self.mounted.replace(".mount_", "wrong")):
            self.mounts.write_text(bad)
            self.assertIsNone(self.detect())

    def test_temporary_extraction_requires_waiting_appimage(self):
        self.mounts.unlink()
        extracted = self.base / "appimage_extracted_1234"
        self.root.rename(extracted)
        self.bin = extracted / "usr/bin"
        os.environ["APPDIR"] = str(extracted)
        parent = self.proc / str(os.getppid())
        parent.mkdir()
        self.assertIsNone(self.detect())
        (parent / "exe").symlink_to(self.target)
        self.assertEqual(self.detect(), self.target)
        (parent / "exe").unlink()
        (parent / "exe").symlink_to(self.bin / "stain")
        (parent / "status").write_text("PPid:\t0\n")
        self.assertIsNone(self.detect())
        (self.proc / "0").mkdir()
        (self.proc / "0/exe").symlink_to(self.target)
        self.assertEqual(self.detect(), self.target)

    def test_reject_wrong_owner_mode_type_architecture_and_links(self):
        with patch.object(os, "geteuid", return_value=os.geteuid() + 1):
            self.assertIsNone(self.detect())
        for mode in (0o644, 0o4755, 0o2755):
            self.target.chmod(mode)
            self.assertIsNone(self.detect())
        self.target.chmod(0o755)
        for wrong in (b"", b"unrelated", image(b"bad").replace(b"AI", b"XX"), image(b"other", 183)):
            self.target.write_bytes(wrong)
            self.assertIsNone(self.detect())
        self.target.write_bytes(image(b"old"))
        extra = self.base / "alias"
        extra.hardlink_to(self.target)
        self.assertIsNone(self.detect())
        self.target.unlink()
        self.target.symlink_to(extra)
        self.assertIsNone(self.detect())
        self.target.unlink()
        os.mkfifo(self.target, 0o700)
        self.assertIsNone(self.detect())

    def test_arm64_and_absolute_launch(self):
        self.target.write_bytes(image(b"old", 183))
        self.new.write_bytes(image(b"new", 183))
        with patch.object(os, "uname", return_value=SimpleNamespace(machine="aarch64")), \
                patch.dict(os.environ, ARGV0=str(self.target)):
            self.assertEqual(self.detect(), self.target)
            updates.install_image(self.target, self.new)
        self.assertEqual(self.target.read_bytes(), image(b"new", 183))

    def test_changed_destination_never_overwritten(self):
        self.assertEqual(self.detect(), self.target)
        other = self.base / "other"
        other.write_bytes(image(b"changed"))
        other.chmod(0o751)
        other.replace(self.target)
        with self.assertRaises(OSError):
            updates.install_image(self.target, self.new)
        self.assertEqual(self.target.read_bytes(), image(b"changed"))
        self.target.rename(other)
        self.target.symlink_to(other)
        with self.assertRaises(OSError):
            updates.install_image(self.target, self.new)
        self.assertTrue(self.target.is_symlink())
        self.assertEqual(other.read_bytes(), image(b"changed"))

    def test_pending_download_requires_private_stage_and_original_target(self):
        self.reject()  # No detection before the download.
        self.assertEqual(self.detect(), self.target)
        self.new.parent.chmod(0o755)
        self.reject()
        self.new.parent.chmod(0o700)
        self.new.write_bytes(image(b"other", 183))
        self.reject()
        self.new.unlink()
        self.new.symlink_to(self.target)
        self.reject()
        self.assertEqual(stat.S_IMODE(self.target.stat().st_mode), 0o751)

    def test_failure_and_last_moment_changes_keep_original(self):
        self.assertEqual(self.detect(), self.target)
        for name in ("fsync", "replace"):
            with self.subTest(name=name), patch.object(os, name, side_effect=OSError("I/O failure")):
                self.reject()
        with patch.object(os, "fsync", side_effect=lambda _: self.new.write_bytes(image(b"modified"))):
            self.reject()
