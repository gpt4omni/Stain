"""Exercise native profile locking before the runtime encounters a missing APK."""

import fcntl
import os
from pathlib import Path
import subprocess
import tempfile
import unittest

RUNNER = Path(__file__).resolve().parents[1] / "build/stain-runtime"


@unittest.skipUnless(RUNNER.is_file(), "build the runtime before testing profile locks")
class ProfileLock(unittest.TestCase):
    def setUp(self):
        temp = tempfile.TemporaryDirectory(prefix="stain profile ")
        self.addCleanup(temp.cleanup)
        self.root = Path(temp.name)
        self.profile = self.root / "player"
        self.profile.mkdir()

    def directory(self, path):
        fd = os.open(path, os.O_RDONLY | os.O_DIRECTORY)
        self.addCleanup(os.close, fd)
        return fd

    def launch(self, *, blocked, fd=None):
        env = {"HOME": str(self.root), "SDL_VIDEO_DRIVER": "dummy"}
        if fd is not None:
            env["STAIN_PROFILE_FD"] = str(fd)
        result = subprocess.run(
            [RUNNER, "--package", self.root, "--profile", self.profile],
            env=env, pass_fds=(fd,) if isinstance(fd, int) else (),
            capture_output=True, text=True, timeout=5)
        # A successful lock creates the profile layout, then stops at the missing APK.
        self.assertEqual(result.returncode, 1)
        self.assertEqual("cannot lock" in result.stderr, blocked, result.stderr)
        self.assertEqual((self.profile / "files").exists(), not blocked)

    def test_direct_and_inherited_lock(self):
        held = self.directory(self.profile)
        fcntl.flock(held, fcntl.LOCK_EX)
        self.launch(blocked=True)
        self.launch(blocked=True, fd=self.directory(self.profile))
        self.launch(blocked=False, fd=held)

    def test_invalid_handoff_does_not_fall_back(self):
        self.launch(blocked=True, fd="invalid")
        self.launch(blocked=True, fd=self.directory(self.root))
        self.launch(blocked=False)
