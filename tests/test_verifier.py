"""Exercise the Flatpak verifier layout with a tiny stand-in runtime."""

import errno
import os
from pathlib import Path
import shutil
import subprocess
import sys
import tarfile
import tempfile
from types import SimpleNamespace
import unittest
from unittest.mock import patch

from tools import packages as pkg


ROOT = Path(__file__).resolve().parents[1]


class FlatpakVerifier(unittest.TestCase):
    def setUp(self):
        work = tempfile.TemporaryDirectory(prefix="stain verifier ")
        self.addCleanup(work.cleanup)
        root = Path(work.name)
        (root / "bin").mkdir()
        shutil.copyfile(ROOT / "bin/pack-verifier", root / "bin/pack-verifier")
        source = root / "build/verify-android"
        for name in ("bin", "conf", "lib", "legal/java.base", "legal/jdk.crypto.ec"):
            (source / name).mkdir(parents=True)
        (source / "legal/java.base/LICENSE").write_text("license")
        (source / "legal/jdk.crypto.ec/LICENSE").symlink_to("../java.base/LICENSE")
        (source / "release").write_text("fixture")
        (source / "lib/modules").write_text("modules")
        (source / "apksig.jar").write_text("jar")
        (source / "bin/java").write_text("java")
        (source / "bin/java").chmod(0o755)
        self.dest = root / "staging/verify-android"
        subprocess.run([sys.executable, "-I", root / "bin/pack-verifier", self.dest], check=True)
        self.enterContext(patch.object(pkg, "VERIFIER", self.dest))

    def test_layout_and_cleanup(self):
        self.assertEqual((self.dest / "legal/jdk.crypto.ec/LICENSE").read_text(), "license")
        self.assertEqual((self.dest / "apksig.jar").read_text(), "jar")
        self.assertFalse((self.dest / "bin").exists())
        self.assertFalse((self.dest / "lib").exists())
        with pkg.verification_runtime() as runtime:
            self.assertEqual(runtime.stat().st_mode & 0o777, 0o700)
            self.assertTrue(os.access(runtime / "bin/java", os.X_OK))
            self.assertEqual((runtime / "lib/modules").read_text(), "modules")
        self.assertFalse(runtime.exists())

    def mock_scratch(self):
        temporary = tempfile.TemporaryDirectory

        def scratch(*, prefix, dir):
            return temporary(prefix=prefix, dir=self.dest.parent)

        self.enterContext(patch.object(os, "statvfs", return_value=SimpleNamespace(f_flag=0)))
        return self.enterContext(patch.object(tempfile, "TemporaryDirectory", side_effect=scratch))

    def test_full_scratch_retries_extraction(self):
        tmp = self.mock_scratch()
        extract = tarfile.TarFile.extractall
        for code in (errno.ENOSPC, errno.EDQUOT):
            tmp.reset_mock()
            attempts = []

            def unpack(image, path, **kwargs):
                attempts.append(Path(path))
                if len(attempts) == 1:
                    (Path(path) / "partial").touch()
                    raise OSError(code, os.strerror(code))
                self.assertFalse(attempts[0].exists())
                extract(image, path, **kwargs)

            with self.subTest(code=code), patch.object(tarfile.TarFile, "extractall", unpack):
                with pkg.verification_runtime() as runtime:
                    self.assertEqual((runtime / "lib/modules").read_text(), "modules")
                self.assertFalse(runtime.exists())
                self.assertEqual([c.kwargs["dir"] for c in tmp.call_args_list],
                                 ["/tmp", f"/run/user/{os.getuid()}"])

    def test_full_disk_during_check_does_not_retry(self):
        tmp = self.mock_scratch()
        failure = OSError(errno.ENOSPC, "disk full")
        with self.assertRaises(OSError) as caught:
            with pkg.verification_runtime() as runtime:
                raise failure
        self.assertIs(caught.exception, failure)
        tmp.assert_called_once()
        self.assertFalse(runtime.exists())

    def test_cancelled_check_cleans_runtime(self):
        apk = Path("game file.apk")
        with patch.object(pkg.subprocess, "run", side_effect=SystemExit(143)) as run:
            with self.assertRaises(SystemExit):
                pkg.bundled_identity(apk)
        executable, *args = run.call_args.args[0]
        self.assertEqual(args, ["-cp", ".:apksig.jar", "VerifyApk", apk.absolute()])
        self.assertEqual(run.call_args.kwargs["cwd"], self.dest)
        self.assertFalse(executable.parents[1].exists())

    def test_split_reuses_runtime_but_is_checked_separately(self):
        # A second base response must be rejected when a split is expected.
        with patch.object(pkg.subprocess, "run") as run:
            run.return_value.returncode = 0
            run.return_value.stdout = f"{','.join(pkg.SIGNERS)}\n{pkg.PACKAGE}\n1\n1.0\n\n".encode()
            with self.assertRaisesRegex(pkg.Error, "wrong split"):
                pkg.verify_build(self.dest.parent)
        base, split = [call.args[0] for call in run.call_args_list]
        self.assertEqual([base[-1].name, split[-1].name], [pkg.BASE, pkg.SPLIT])
        self.assertEqual(base[0], split[0])
        self.assertFalse(base[0].parents[1].exists())

    def test_truncated_archive_never_executes(self):
        archive = self.dest / "runtime.tar.xz"
        archive.write_bytes(archive.read_bytes()[:-1])
        with patch.object(pkg.subprocess, "run") as run:
            with self.assertRaisesRegex(pkg.Error, "damaged"):
                pkg.bundled_identity(Path("base.apk"))
            run.assert_not_called()

    def test_no_executable_scratch_fails_closed(self):
        noexec = SimpleNamespace(f_flag=os.ST_NOEXEC)
        with patch.object(os, "statvfs", return_value=noexec), patch.object(pkg.subprocess, "run") as run:
            with self.assertRaisesRegex(pkg.Error, "executable temporary space"):
                pkg.bundled_identity(Path("base.apk"))
            run.assert_not_called()
