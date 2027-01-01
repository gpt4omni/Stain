"""Exercise the portable archive with synthetic files in memory."""

import io
import os
from pathlib import Path
import runpy
import tarfile
import tempfile
import unittest

builder = runpy.run_path(str(Path(__file__).resolve().parents[1] / "bin/build-tar-arm64"))


class PortableTar(unittest.TestCase):
    helpers = ("launcher.py", "webview.py", "updates.py", "updates_ui.py", "update_portal.py")

    def setUp(self):
        temp = tempfile.TemporaryDirectory()
        self.addCleanup(temp.cleanup)
        self.app = Path(temp.name) / "AppDir with spaces"
        for name in builder["ENTRY_POINTS"]:
            path = self.app / name
            path.parent.mkdir(parents=True, exist_ok=True)
            path.write_bytes(b"test")
            path.chmod(0o755)
        (self.app / "LICENSE").write_text("test")
        (self.app / "usr/legal").symlink_to("../LICENSE")
        for helper in self.helpers:
            (self.app / "usr/bin" / helper).write_text(helper)

    def build(self, version="1.2.3"):
        out = io.BytesIO()
        builder["archive"](self.app, version, out)
        return out.getvalue()

    def test_layout_and_repeatability(self):
        data = self.build()
        os.utime(self.app / "AppRun", (100, 100))
        self.assertEqual(self.build(), data)
        root = "Stain-1.2.3-aarch64"
        with tarfile.open(fileobj=io.BytesIO(data), mode="r:gz") as tar:
            for entry in tar:
                self.assertTrue(Path(entry.name).is_relative_to(root))
                self.assertNotIn("..", Path(entry.name).parts)
                self.assertEqual((entry.uid, entry.gid, entry.mtime), (0, 0, 0))
            for name in builder["ENTRY_POINTS"]:
                self.assertEqual(tar.getmember(f"{root}/{name}").mode, 0o755)
            for helper in self.helpers:
                path = f"{root}/usr/bin/{helper}"
                self.assertEqual(tar.getmember(path).mode, 0o644)
                self.assertEqual(tar.extractfile(path).read(), helper.encode())
            self.assertEqual(tar.getmember(f"{root}/LICENSE").mode, 0o644)
            self.assertEqual(tar.getmember(f"{root}/usr/legal").linkname, "../LICENSE")

    def test_reject_unsafe_inputs(self):
        self.assertRaises(ValueError, self.build, "../1.2.3")
        outside = self.app.parent / "outside"
        outside.touch()
        link = self.app / "unsafe"
        for target in (self.app / "LICENSE", "../outside", f"../{self.app.name}/LICENSE"):
            link.symlink_to(target)
            self.assertRaises(ValueError, self.build)
            link.unlink()
        (self.app / "AppRun").chmod(0o644)
        self.assertRaises(ValueError, self.build)
