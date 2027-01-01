"""Exercise native package selection on either host using synthetic archives."""

import contextlib
import importlib.util
import io
import os
from pathlib import Path
import struct
import tempfile
from types import SimpleNamespace
import unittest
from unittest.mock import patch
import zipfile

from test_packages import listing
from tools import launcher


def elf_header(machine, *, elf_class=2, byte_order=1, elf_type=3):
    return struct.pack("<4sBB10xHH", b"\x7fELF", elf_class, byte_order, elf_type, machine)


def mock_host(machine):
    return patch("os.uname", return_value=SimpleNamespace(machine=machine))


def packages_for(machine):
    # packages.py selects its ABI at import. Leave other tests' module intact.
    spec = importlib.util.find_spec("tools.packages")
    pkg = importlib.util.module_from_spec(spec)
    with mock_host(machine):
        spec.loader.exec_module(pkg)
    return pkg


class Arm64Packages(unittest.TestCase):
    def setUp(self):
        self.home = Path(self.enterContext(tempfile.TemporaryDirectory()))
        self.arm = packages_for("aarch64")

    def test_listing_requests_android_abi(self):
        with patch.object(self.arm, "fetch", return_value=io.BytesIO(listing())) as fetch:
            self.assertEqual(self.arm.read_listing()[:2], (42, "2.3.4"))
        self.assertEqual(fetch.call_args.args[1]["x-abis"], "arm64-v8a")
        self.assertEqual(packages_for("ARM64").ABI, "arm64-v8a")
        with self.assertRaises(self.arm.Error):
            self.arm.android_target("armv7l")

    def test_split_requires_android_manifest_id(self):
        pkg = self.arm
        self.assertEqual(pkg.SPLIT, "split_config.arm64_v8a.apk")
        apk = self.home / pkg.SPLIT
        fields = {"name": pkg.PACKAGE, "versionCode": "42", "split": "config.arm64_v8a"}
        with patch.object(pkg, "VERIFIER", self.home / "absent"), \
                patch.object(pkg, "sdk_identity", return_value=(pkg.SIGNERS, fields)):
            self.assertEqual(pkg.verify(apk, split=True)[:2], (42, ""))
            for wrong in ("config.x86_64", "config.arm64-v8a", "config.armeabi_v7a"):
                fields["split"] = wrong
                with self.subTest(split=wrong), self.assertRaisesRegex(pkg.Error, "wrong split"):
                    pkg.verify(apk, split=True)

    def test_arm_directory_requires_aarch64_elf(self):
        pkg = self.arm
        for header in (elf_header(62), elf_header(183, elf_class=1), elf_header(183, byte_order=2),
                       elf_header(183, elf_type=2), elf_header(183)[:-1]):
            with self.subTest(header=header):
                with zipfile.ZipFile(self.home / pkg.SPLIT, "w") as apk:
                    apk.writestr("lib/arm64-v8a/libroblox.so", header)
                with self.assertRaisesRegex(pkg.Error, "arm64-v8a shared library"):
                    pkg.engine(self.home, base=None)
                self.assertFalse((self.home / pkg.ENGINE).exists())

    def test_same_universal_apk_uses_separate_native_caches(self):
        base = self.home / "universal.apk"
        with zipfile.ZipFile(base, "w") as apk:
            apk.writestr("assets/example", b"sample")
            apk.writestr("lib/x86_64/libroblox.so", elf_header(62))
            apk.writestr("lib/arm64-v8a/libroblox.so", elf_header(183))
        self.enterContext(patch.dict(os.environ, XDG_DATA_HOME=str(self.home)))
        self.enterContext(contextlib.redirect_stdout(io.StringIO()))
        for pkg, folder, machine in ((packages_for("x86_64"), "packages", 62),
                                     (self.arm, "packages-arm64", 183)):
            root = self.home / "stain" / folder
            fields = {"name": pkg.PACKAGE, "versionCode": "42", "versionName": "2.3.4"}
            with self.subTest(folder=folder), mock_host(pkg.HOST_MACHINE):
                self.assertTrue(launcher.needs_download())
                with patch.object(pkg, "VERIFIER", self.home / "absent"), \
                        patch.object(pkg, "require_verifier"), \
                        patch.object(pkg, "sdk_identity", return_value=(pkg.SIGNERS, fields)):
                    pkg.install(root, [base])
                self.assertFalse(launcher.needs_download())
                self.assertEqual((root / "current/libroblox.so").read_bytes(), elf_header(machine))
