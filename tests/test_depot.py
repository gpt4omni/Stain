"""Test the actual APK reader on synthetic data only. Never touches installed assets."""

import json
import os
from pathlib import Path
import subprocess
import tempfile
import unittest
import zipfile

RUNNER = Path(__file__).resolve().parents[1] / "build/stain-runtime"


@unittest.skipUnless(RUNNER.is_file(), "build the runtime before testing the adapter")
class Depot(unittest.TestCase):
    def test_private_mapping_and_fallback(self):
        with tempfile.TemporaryDirectory(prefix="stain assets ") as tmp:
            root = Path(tmp)
            large = bytes(range(256)) * 129
            with zipfile.ZipFile(root / "base.apk", "w") as archive:
                archive.writestr("assets/large", large, compress_type=zipfile.ZIP_DEFLATED)
                archive.writestr("assets/stored", large)
                archive.writestr("assets/empty", b"")
                archive.writestr("assets/sub/small", b"abc")
                archive.writestr("META-INF/example", b"ignored")

            def bench(mapped, control=False):
                env = dict(os.environ, STAIN_ASSET_BENCH=tmp)
                env.pop("STAIN_ZIP_ONLY", None)
                if control:
                    env["STAIN_ZIP_ONLY"] = "1"
                row = json.loads(subprocess.check_output([RUNNER], env=env))
                self.assertTrue(row["verified"])
                self.assertEqual(row["assets"], 4)
                self.assertEqual(row["mapped_bytes"], mapped * len(large))
                self.assertEqual(row["bytes"], 2 * len(large) + 3)

            bench(2)
            bench(0, control=True)
            # Only substitute fixture bytes. A mismatched CRC, a short file
            # and an absent cache entry must all return the exact ZIP contents.
            extracted = root / "assets/large"
            extracted.write_bytes(b"x" * len(large))
            bench(1)
            extracted.write_bytes(b"short")
            bench(1)
            extracted.unlink()
            bench(1)
            extracted.symlink_to("stored")
            bench(1)
