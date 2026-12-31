"""APK verification must accept UTF-8 paths even from a C-locale launcher."""

import os
from pathlib import Path
import tempfile
import unittest
from unittest.mock import patch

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
