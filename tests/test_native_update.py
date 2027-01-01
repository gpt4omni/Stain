"""Exercise native update staging and publication with synthetic builds in a private HOME."""

import fcntl
import hashlib
import io
import json
import os
from pathlib import Path
import runpy
import shutil
import subprocess
import sys
import tarfile
import tempfile
import unittest
from unittest.mock import patch

from tools import updates


ROOT = Path(__file__).resolve().parents[1]


@unittest.skipUnless(os.uname().machine == "x86_64", "native Stain packages target x86-64")
class NativeUpdate(unittest.TestCase):
    def setUp(self):
        root = Path(self.enterContext(tempfile.TemporaryDirectory()))
        home = root / "test user"
        self.data = root / "data with spaces"
        self.enterContext(patch.dict(os.environ, HOME=str(home), XDG_DATA_HOME=str(self.data)))
        self.app = home / ".local/lib/stain"
        self.desktop = self.data / "applications/stain.desktop"

        self.repo = root / "source"
        for folder in ("bin", "build", "packaging"):
            (self.repo / folder).mkdir(parents=True)
        for script in ("install", "build-native"):
            shutil.copyfile(ROOT / "bin" / script, self.repo / "bin" / script)
        self.installer = runpy.run_path(str(self.repo / "bin/install"))
        for name in ("stain.desktop", "stain-meter.desktop", "stain.svg"):
            shutil.copyfile(ROOT / "packaging" / name, self.repo / "packaging" / name)
        build = self.repo / "build"
        for name in self.installer["PROGRAMS"]:
            (build / name).write_text(f"synthetic {name}\n")
        shutil.copyfile(self.repo / "bin/install", build / "installer.py")
        (build / "updates.py").write_text(f'VERSION = "{updates.VERSION}"\n')
        self.installer["install_files"](home / ".local", self.data)
        os.utime(self.app / "stain-runtime", (42, 42))

        major, minor, patchlevel = updates.VERSION.split(".")
        self.version = f"{major}.{minor}.{int(patchlevel) + 1}"
        (self.repo / "CMakeLists.txt").write_text(f"project(Stain VERSION {self.version} LANGUAGES C CXX)\n")
        (build / "updates.py").write_text(f'VERSION = "{self.version}"\nraise AssertionError("ran new updater")\n')
        (build / "stain").write_text("new synthetic launcher")
        (build / "unrelated").write_text("leave this out")
        with (self.repo / "packaging/stain.desktop").open("a") as desktop:
            desktop.write("# new version\n")
        self.archive = self.repo / f"dist/Stain-{self.version}-x86_64-native.tar.gz"
        self.pack()

    def pack(self):
        subprocess.run([sys.executable, "-IB", self.repo / "bin/build-native"], check=True,
                       capture_output=True)

    def rewrite(self, *extra, omit=None):
        with tarfile.open(self.archive, "w:gz", format=tarfile.USTAR_FORMAT) as archive:
            for name in self.installer["NATIVE_FILES"]:
                if name != omit:
                    archive.add(self.repo / name, name)
            for name, kind in extra:
                item = tarfile.TarInfo(name)
                item.type = kind
                if kind == tarfile.REGTYPE:
                    item.size = 1
                else:
                    item.linkname = "build/stain"
                archive.addfile(item, io.BytesIO(b"x"))

    def test_build_is_reproducible_and_contains_only_the_installer_layout(self):
        original = self.archive.read_bytes()
        os.utime(self.repo / "build/stain", (10, 10))
        self.pack()
        self.assertEqual(self.archive.read_bytes(), original)
        with tarfile.open(self.archive) as archive:
            self.assertEqual(archive.getnames(), list(self.installer["NATIVE_FILES"]))
            self.assertTrue(all(item.isreg() for item in archive))
        (self.repo / "build/launcher.py").unlink()
        (self.repo / "build/launcher.py").symlink_to("unrelated")
        with self.assertRaises(subprocess.CalledProcessError):
            self.pack()
        self.assertEqual(self.archive.read_bytes(), original)

    def test_apply_runs_only_the_installed_installer_and_rejects_stale_launcher(self):
        payload = b'raise AssertionError("ran downloaded installer")\n'
        (self.repo / "build/installer.py").write_bytes(payload)
        self.rewrite()
        updates.install_native(self.app, self.archive)
        self.assertEqual((self.app / "stain").read_text(), "new synthetic launcher")
        self.assertEqual((self.app / "installer.py").read_bytes(), payload)
        self.assertEqual((self.app / "stain-runtime").stat().st_mtime, 42)
        self.assertTrue(os.access(self.app / "stain", os.X_OK))
        self.assertFalse(os.access(self.app / "updates.py", os.X_OK))
        self.assertIn("# new version", self.desktop.read_text())
        self.assertIn(f'Exec="{self.app}/stain"', self.desktop.read_text())
        receipt = json.loads((self.app / self.installer["RECEIPT"]).read_bytes())
        for name in self.installer["PROGRAMS"]:
            self.assertEqual(receipt[name], self.installer["digest"](self.app / name))
        with self.assertRaisesRegex(ValueError, "already changed"):
            updates.install_native(self.app, self.archive)

    def test_quick_launch_defers_native_install_then_resumes_offline(self):
        self.enterContext(patch.dict(os.environ, XDG_STATE_HOME=str(self.data / "state"),
                                    APPIMAGE="", FLATPAK_ID=""))
        self.enterContext(patch.object(updates, "APP_DIR", self.app))
        payload = self.archive.read_bytes()
        asset = {"size": len(payload), "sha256": hashlib.sha256(payload).hexdigest()}
        manifest = {"schema": 1, "product": updates.APP_ID, "version": self.version,
                    "assets": {self.archive.name: asset}}
        files = {updates.MANIFEST: json.dumps(manifest).encode(), updates.MANIFEST + ".sig": b"fixture",
                 self.archive.name: payload}

        def download(url, dest, limit, **kwargs):
            dest.write_bytes(files[dest.name])

        fetch = self.enterContext(patch.object(updates, "download", side_effect=download))
        verify = self.enterContext(patch.object(updates, "verify"))
        player = self.data / "stain/player"
        player.mkdir(parents=True)
        lock = os.open(player, os.O_DIRECTORY | os.O_RDONLY)
        try:
            fcntl.flock(lock, fcntl.LOCK_EX)
            self.assertEqual(updates.run(automatic=True)[0], "pending")
            self.assertEqual((self.app / "stain").read_text(), "synthetic stain\n")
            pending, = updates.state_root().glob("*-pending")
            self.assertEqual((pending / "payload").read_bytes(), payload)
            fetch.side_effect = AssertionError("unexpected network request")
            self.assertEqual(updates.run(automatic=True)[0], "pending")
        finally:
            os.close(lock)
        self.assertEqual(updates.run(automatic=True)[0], "updated")
        self.assertEqual(verify.call_count, 3)
        self.assertEqual((self.app / "stain").read_text(), "new synthetic launcher")
        self.assertFalse(pending.exists())

    def test_rejects_malformed_layouts_without_publishing(self):
        for omit, extra in (
            ("build/launcher.py", ()),
            (None, (("build/stain", tarfile.REGTYPE),)),
            (None, (("../unexpected", tarfile.REGTYPE),)),
            (None, (("/unexpected", tarfile.REGTYPE),)),
            (None, (("build/unrelated", tarfile.REGTYPE),)),
            *(("build/launcher.py", (("build/launcher.py", kind),))
              for kind in (tarfile.SYMTYPE, tarfile.LNKTYPE, tarfile.FIFOTYPE, tarfile.DIRTYPE)),
        ):
            with self.subTest(omit=omit, extra=extra):
                self.rewrite(*extra, omit=omit)
                with self.assertRaises(ValueError):
                    updates.install_native(self.app, self.archive)
        self.assertEqual(list(self.app.parent.iterdir()), [self.app])
        self.assertNotIn("# new version", self.desktop.read_text())

    def test_truncated_oversized_and_mismatched_archives(self):
        with patch.object(runpy, "run_path", return_value=dict(self.installer, MAX_NATIVE_TAR=512)):
            with self.assertRaisesRegex(ValueError, "size limit"):
                updates.install_native(self.app, self.archive)
        self.archive.write_bytes(self.archive.read_bytes()[:-1])
        with self.assertRaisesRegex(ValueError, "Damaged"):
            updates.install_native(self.app, self.archive)
        (self.repo / "build/updates.py").write_text(f'VERSION = "{updates.VERSION}"\n')
        self.rewrite()
        with self.assertRaisesRegex(ValueError, "does not match"):
            updates.install_native(self.app, self.archive)

    def test_only_newer_native_user_installs(self):
        with self.assertRaises(ValueError):
            updates.install_native(self.repo / "build", self.archive)
        for version in ("0.0.0", updates.VERSION, "01.0.0", "1.2"):
            archive = self.archive.with_name(f"Stain-{version}-x86_64-native.tar.gz")
            shutil.copyfile(self.archive, archive)
            with self.subTest(version=version), self.assertRaises(ValueError):
                updates.install_native(self.app, archive)
        self.assertNotIn("# new version", self.desktop.read_text())

    def test_busy_prefix_and_edited_files_are_preserved(self):
        fd = os.open(self.app.parent, os.O_RDONLY | os.O_DIRECTORY)
        try:
            fcntl.flock(fd, fcntl.LOCK_EX)
            with self.assertRaisesRegex(ValueError, "in progress"):
                updates.install_native(self.app, self.archive)
        finally:
            os.close(fd)
        self.desktop.write_text("local change")
        with self.assertRaisesRegex(ValueError, "Refusing"):
            updates.install_native(self.app, self.archive)
        self.assertEqual(self.desktop.read_text(), "local change")
        (self.app / "installer.py").write_text('raise AssertionError("ran edited installer")')
        with self.assertRaisesRegex(ValueError, "edited"):
            updates.install_native(self.app, self.archive)

    def test_failed_exchange_rolls_back_shortcuts(self):
        original = self.desktop.read_bytes()
        run = subprocess.run

        def exchange(argv, **kwargs):
            if argv[0] == "mv":
                raise subprocess.CalledProcessError(1, argv)
            return run(argv, **kwargs)

        with patch.object(subprocess, "run", exchange), self.assertRaises(ValueError):
            updates.install_native(self.app, self.archive)
        self.assertEqual(self.desktop.read_bytes(), original)
        self.assertEqual((self.app / "stain").read_text(), "synthetic stain\n")
        updates.install_native(self.app, self.archive)
