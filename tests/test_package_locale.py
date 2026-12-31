"""Exercise APK import, repair and verification with non-ASCII paths."""

import contextlib
import io
import os
from pathlib import Path
import tempfile
import unittest
from unittest.mock import patch
import zipfile

from test_packages import HEADER, listing
from tools import packages as pkg


class PackageLocale(unittest.TestCase):
    def setUp(self):
        root = self.enterContext(tempfile.TemporaryDirectory())
        self.apk = Path(root) / "Téléchargements" / "ゲーム 1.apk"
        self.enterContext(patch.dict(os.environ, clear=True, LC_ALL="C", LANG="C",
                                     ANDROID_HOME=root, JAVA_HOME=root, CLASSPATH="untrusted"))
        self.run = self.enterContext(patch.object(pkg.subprocess, "run"))
        self.run.return_value.returncode = 0

    def assert_utf8_path(self):
        self.run.assert_called_once()
        self.assertEqual(self.run.call_args.args[0][-1], self.apk)
        self.assertEqual(self.run.call_args.kwargs["env"]["LC_ALL"], "C.UTF-8")
        self.assertEqual(os.environ["LC_ALL"], "C")

    def test_native_preflight(self):
        with patch.object(pkg, "VERIFIER", self.apk.parent), patch.object(pkg.shutil, "which") as which:
            which.return_value = None
            with self.assertRaisesRegex(pkg.MissingTools, "aapt"):
                pkg.require_verifier()
            which.side_effect = ["/sdk/aapt", "/sdk/apksigner", None]
            with self.assertRaisesRegex(pkg.MissingTools, "Java"):
                pkg.require_verifier()
            self.apk.parent.mkdir()
            pkg.require_verifier()
            self.run.assert_not_called()

    def test_sdk_apksigner(self):
        with patch.object(pkg.shutil, "which", return_value="/sdk/apksigner"):
            pkg.android_tool("apksigner", "verify", self.apk)
        self.assert_utf8_path()

    def test_bundled_verifier(self):
        pins = ",".join(pkg.SIGNERS)
        self.run.return_value.stdout = f"{pins}\n{pkg.PACKAGE}\n42\n2.3\n\n".encode()
        pkg.bundled_identity(self.apk, runtime=pkg.VERIFIER)
        self.assert_utf8_path()
        self.assertNotIn("CLASSPATH", self.run.call_args.kwargs["env"])


class PackageFiles(unittest.TestCase):
    def setUp(self):
        self.enterContext(contextlib.redirect_stdout(io.StringIO()))
        folder = Path(self.enterContext(tempfile.TemporaryDirectory()))
        self.root = folder / "インストール"
        self.current = self.root / "current"
        self.apk = folder / "ゲーム 1.apk"
        self.split = folder / "コード 1.apk"
        with zipfile.ZipFile(self.apk, "w") as base:
            base.writestr("assets/example", b"example", zipfile.ZIP_DEFLATED)
        with zipfile.ZipFile(self.split, "w") as split:
            split.writestr("lib/x86_64/libroblox.so", HEADER)
        self.require_verifier = self.enterContext(patch.object(pkg, "require_verifier"))
        self.verify = self.enterContext(patch.object(pkg, "verify", return_value=(42, "2.3.4", pkg.SIGNERS)))
        self.fetch = self.enterContext(patch.object(pkg, "fetch", side_effect=AssertionError("unexpected download")))

    def test_missing_second_apk_is_a_package_error(self):
        self.split.unlink()
        with self.assertRaisesRegex(pkg.Error, "Expected an APK file"):
            pkg.install(self.root, [self.apk, self.split])
        self.require_verifier.assert_not_called()
        self.verify.assert_not_called()
        self.fetch.assert_not_called()

    def test_missing_tools_stop_import_before_copying(self):
        self.require_verifier.side_effect = pkg.MissingTools("missing Java")
        with patch.object(pkg, "transfer") as copy, self.assertRaises(pkg.MissingTools):
            pkg.install(self.root, [self.apk, self.split])
        copy.assert_not_called()
        self.assertFalse(self.current.is_symlink())

    def test_reject_oversized_import_before_copying(self):
        destination = self.apk.with_suffix(".partial")
        with self.apk.open("rb") as source, self.assertRaisesRegex(pkg.Error, "size limit"):
            pkg.transfer(source, destination, limit=4, local=True)
        self.assertFalse(destination.exists())

    def test_sync_restores_missing_universal_apk_only_after_verification(self):
        with zipfile.ZipFile(self.apk, "a") as base:
            base.writestr("lib/x86_64/libroblox.so", HEADER)
        pkg.install(self.root, [self.apk])
        for name in (pkg.BASE, pkg.SPLIT):
            path = self.current / name
            path.unlink()
            original = (self.current / pkg.RECEIPT).read_bytes()
            self.fetch.side_effect = [io.BytesIO(listing()), io.BytesIO(self.apk.read_bytes()),
                                      io.BytesIO(listing()), io.BytesIO(self.apk.read_bytes())]
            self.verify.side_effect = pkg.VerificationError("signature rejected")
            with self.assertRaisesRegex(pkg.VerificationError, "signature rejected"):
                pkg.install(self.root, [])
            self.assertFalse(os.path.lexists(path))
            self.assertEqual((self.current / pkg.RECEIPT).read_bytes(), original)
            self.verify.side_effect = None
            pkg.install(self.root, [])
            self.assertEqual((self.current / pkg.SPLIT).readlink(), Path(pkg.BASE))
            self.assertEqual((self.current / pkg.BASE).read_bytes(), self.apk.read_bytes())
            self.assertEqual((self.current / pkg.RECEIPT).read_bytes(), pkg.receipt(self.current))

    def test_reimport_repairs_split_package_and_preserves_other_files(self):
        files = [self.apk, self.split]
        pkg.install(self.root, files)
        extra = self.current / "unrelated"
        extra.write_bytes(b"preserve")
        for names in ((pkg.BASE,), (pkg.SPLIT,), (pkg.BASE, pkg.SPLIT, pkg.ENGINE)):
            for name in names:
                (self.current / name).unlink()
            self.verify.reset_mock()
            pkg.install(self.root, files)
            self.assertEqual(self.verify.call_count, 2)
            self.assertEqual((self.current / pkg.BASE).read_bytes(), self.apk.read_bytes())
            self.assertEqual((self.current / pkg.SPLIT).read_bytes(), self.split.read_bytes())
            self.assertEqual((self.current / pkg.ENGINE).read_bytes(), HEADER)
            self.assertEqual((self.current / pkg.RECEIPT).read_bytes(), pkg.receipt(self.current))
            self.assertEqual(extra.read_bytes(), b"preserve")
        self.fetch.assert_not_called()

    def test_missing_base_does_not_allow_a_conflicting_or_linked_split(self):
        files = [self.apk, self.split]
        pkg.install(self.root, files)
        base, split = self.current / pkg.BASE, self.current / pkg.SPLIT
        original = (self.current / pkg.RECEIPT).read_bytes()
        base.unlink()
        split.write_bytes(b"conflict")
        with self.assertRaisesRegex(pkg.Error, "Different files"):
            pkg.install(self.root, files)
        self.assertEqual(split.read_bytes(), b"conflict")
        split.unlink()
        split.symlink_to(self.split)
        with self.assertRaises(pkg.Error):
            pkg.install(self.root, files)
        self.assertFalse(base.exists())
        self.assertEqual(split.readlink(), self.split)
        self.assertEqual((self.current / pkg.RECEIPT).read_bytes(), original)

    def test_repair_never_overwrites_a_file_that_appears_during_verification(self):
        files = [self.apk, self.split]
        pkg.install(self.root, files)
        base = self.current / pkg.BASE
        base.unlink()
        original = (self.current / pkg.RECEIPT).read_bytes()
        link = Path.hardlink_to

        def late_file(path, source):
            path.write_bytes(b"appeared")
            link(path, source)

        with patch.object(Path, "hardlink_to", late_file), self.assertRaises(FileExistsError):
            pkg.install(self.root, files)
        self.assertEqual(base.read_bytes(), b"appeared")
        self.assertEqual((self.current / pkg.RECEIPT).read_bytes(), original)
