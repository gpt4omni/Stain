"""Offline release signer checks using temporary GnuPG keys and synthetic packages."""

import hashlib
import json
import os
from pathlib import Path
import re
import runpy
import shutil
import subprocess
import tempfile
import unittest


ROOT = Path(__file__).resolve().parents[1]
GPG = "/usr/bin/gpg"
GPGCONF = "/usr/bin/gpgconf"


@unittest.skipUnless(all(os.access(p, os.X_OK) for p in (GPG, GPGCONF, "/usr/bin/gpgv")),
                     "requires GnuPG with gpgv")
class SignUpdates(unittest.TestCase):
    def setUp(self):
        scratch = tempfile.TemporaryDirectory()
        self.addCleanup(scratch.cleanup)
        work = Path(scratch.name)
        keydir = work / "keys"
        keydir.mkdir(mode=0o700)
        self.env = {"HOME": str(work), "GNUPGHOME": str(keydir), "PATH": "/usr/bin:/bin",
                    "STAIN_FLATPAK_GNUPGHOME": str(keydir), "LANG": "C"}
        self.addCleanup(subprocess.run, [GPGCONF, "--homedir", keydir, "--kill", "gpg-agent"],
                        env=self.env, check=True)
        self.gpg = [GPG, "--batch", "--no-options", "--homedir", keydir]
        self.env["STAIN_FLATPAK_SIGN"] = self.make_key("Stain fixture")
        public = subprocess.check_output([*self.gpg, "--export", self.env["STAIN_FLATPAK_SIGN"]],
                                         env=self.env)
        # Bind a scratch copy of the updater to the disposable fixture signer.
        helper = (ROOT / "tools/updates.py").read_text()
        helper = (helper[:helper.index("PUBLIC_KEY =")] + f"PUBLIC_KEY = {public!r}\n"
                  + helper[helper.index("MAX_DOWNLOAD ="):])
        helper = re.sub(r'^VERSION = .+$', 'VERSION = "7.13.42"', helper, flags=re.M)
        helper = re.sub(r'^ARM_BUILD = .+$', 'ARM_BUILD = 7', helper, flags=re.M)
        self.helper = work / "tools/updates.py"
        self.helper.parent.mkdir()
        self.helper.write_text(helper)
        self.cli = work / "bin/sign-updates"
        self.cli.parent.mkdir()
        shutil.copy(ROOT / "bin/sign-updates", self.cli)
        self.main = work / "v7.13.42"
        self.arm = work / "v7.13.42-arm64.7"
        self.main.mkdir()
        self.arm.mkdir()
        self.packages = (self.main / "Stain-7.13.42-x86_64.AppImage",
                         self.main / "Stain-7.13.42-x86_64-native.tar.gz",
                         self.arm / "Stain-7.13.42-aarch64.AppImage")
        for p in self.packages:
            p.write_bytes(b"synthetic " + p.name.encode())
        self.manifest = self.main / "Stain-updates.json"
        self.signature = self.main / "Stain-updates.json.sig"

    def make_key(self, name):
        subprocess.run([*self.gpg, "--pinentry-mode", "loopback", "--passphrase", "",
                        "--quick-generate-key", name, "ed25519", "sign", "1d"],
                       env=self.env, check=True, stderr=subprocess.DEVNULL)
        rows = subprocess.check_output([*self.gpg, "--with-colons", "--list-keys", name],
                                       env=self.env, text=True, stderr=subprocess.DEVNULL)
        return next(row.split(":")[9] for row in rows.splitlines() if row.startswith("fpr:"))

    def invoke(self, ok=True, **env):
        result = subprocess.run([self.cli, self.main, self.arm], env=self.env | env,
                                capture_output=True, text=True, timeout=20)
        self.assertEqual(result.returncode == 0, ok, result.stderr)
        self.assertNotIn("Traceback", result.stderr)

    def test_release_index(self):
        self.invoke()
        data = self.manifest.read_bytes()
        doc = json.loads(data)
        self.assertEqual(data, (json.dumps(doc, indent=2, sort_keys=True) + "\n").encode())
        self.assertFalse((self.main / "release.gpg").exists())
        self.assertFalse((self.arm / self.manifest.name).exists())
        # Model an older installed app using the regular verifier and selector.
        self.helper.write_text(self.helper.read_text().replace('VERSION = "7.13.42"', 'VERSION = "7.13.41"'))
        older = runpy.run_path(str(self.helper))
        older["verify"](self.main)
        self.assertEqual(set(doc["assets"]), {p.name for p in self.packages})
        for p, kind, machine in zip(self.packages, ("image", "native", "image"),
                                    ("x86_64", "x86_64", "aarch64")):
            self.assertEqual(older["select_release"](doc, kind, machine),
                             (p.parent.name, p.name, p.stat().st_size, hashlib.sha256(p.read_bytes()).hexdigest()))

    def test_repeated_signing_and_failures(self):
        self.invoke()
        original = self.manifest.read_bytes(), self.signature.read_bytes()
        inode = self.signature.stat().st_ino
        self.invoke()
        self.assertEqual(inode, self.signature.stat().st_ino)
        self.invoke(False, STAIN_FLATPAK_SIGN=self.make_key("Different fixture"))
        self.invoke(False, STAIN_FLATPAK_SIGN="")
        self.invoke(False, STAIN_FLATPAK_GNUPGHOME="")
        native = self.packages[1]
        native.unlink()
        self.invoke(False)
        native.symlink_to(self.packages[0])
        self.invoke(False)
        native.unlink()
        native.touch()
        self.invoke(False)
        with native.open("wb") as package:
            package.truncate(128 * 1024 * 1024 + 1)
        self.invoke(False)
        self.assertEqual(original, (self.manifest.read_bytes(), self.signature.read_bytes()))
        self.assertFalse(list(self.main.glob(".sign-updates-*")))


if __name__ == "__main__":
    unittest.main()
