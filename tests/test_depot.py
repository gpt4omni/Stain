"""Exercise the runtime's read-only APK reader with synthetic archives."""

import json
from pathlib import Path
import subprocess
import tempfile
import unittest
import zipfile
import zlib

RUNNER = Path(__file__).resolve().parents[1] / "build/stain-runtime"
DEFLATE = zipfile.ZIP_DEFLATED


@unittest.skipUnless(RUNNER.is_file(), "build the runtime before testing the adapter")
class Depot(unittest.TestCase):
    def setUp(self):
        temp = tempfile.TemporaryDirectory(prefix="stain assets ")
        self.addCleanup(temp.cleanup)
        self.apk = Path(temp.name) / "base.apk"
        self.cache = self.apk.with_name("deflated.bin")
        self.large = bytes(range(256)) * 513
        self.small = b"small"
        with zipfile.ZipFile(self.apk, "w") as z:
            z.comment = b"A ZIP comment"
            z.writestr("assets/z", self.small, compress_type=DEFLATE)
            z.writestr("assets/stored", self.large)
            z.writestr("assets/empty", b"")
            z.writestr("assets/sub/", b"", compress_type=DEFLATE)
            z.writestr("META-INF/example", b"ignored", compress_type=DEFLATE)
            z.writestr("assets/sub/empty", b"", compress_type=DEFLATE)
            z.writestr("assets/sub/a", self.large, compress_type=DEFLATE)

    def bench(self, mapped, *args):
        command = [RUNNER, "--assets", self.apk, *args]
        row = json.loads(subprocess.check_output(command, text=True).strip().splitlines()[-1])
        self.assertTrue(row["verified"])
        self.assertEqual(row["assets"], 5)
        self.assertEqual(row["bytes"], 2 * len(self.large) + len(self.small))
        # The cumulative checksum must survive empty entries and cache fallbacks.
        self.assertEqual(row["crc32"], zlib.crc32(self.small + self.large + self.large))
        self.assertEqual(row["mapped_bytes"], mapped)
        self.assertGreater(row["first_us"], 0)
        self.assertGreater(row["repeat64_us"], 0)

    def test_mapping_and_control(self):
        # Central directory order, no padding, no non-assets or stored data.
        self.cache.write_bytes(self.small + self.large)
        self.bench(2 * len(self.large) + len(self.small))
        self.bench(0, "zip")

    def test_missing_or_unusable_cache(self):
        self.bench(len(self.large))
        other = self.cache.with_suffix(".other")
        other.write_bytes(self.small + self.large)
        self.cache.symlink_to(other)
        self.bench(len(self.large))
        self.cache.unlink()
        self.cache.mkdir()
        self.bench(len(self.large))

    def test_per_entry_fallback(self):
        self.cache.write_bytes(b"x" * len(self.small) + self.large)
        self.bench(2 * len(self.large))
        self.cache.write_bytes(self.small + b"short")
        self.bench(len(self.large) + len(self.small))
        self.cache.write_bytes(b"")
        self.bench(len(self.large))

    def test_reject_malformed_archives(self):
        original = self.apk.read_bytes()
        count = original.rindex(b"PK\x05\x06") + 8
        damaged = [
            b"",
            original[:-1],
            original[:count] + b"\x01\0\x01\0" + original[count + 4:],
            original.replace(b"assets/z", b"assets/x", 1),  # local and central names differ
            original.replace(b"PK\x01\x02", b"xxxx", 1),
        ]
        for data in damaged:
            with self.subTest(length=len(data)):
                self.apk.write_bytes(data)
                result = subprocess.run([RUNNER, "--assets", self.apk], capture_output=True)
                self.assertGreater(result.returncode, 0)

    def test_control_rejects_damaged_stored_bytes(self):
        original = self.apk.read_bytes()
        self.apk.write_bytes(original.replace(self.large, b"x" * len(self.large), 1))
        for mode in ([], ["zip"]):
            result = subprocess.run([RUNNER, "--assets", self.apk, *mode], capture_output=True)
            self.assertGreater(result.returncode, 0)
