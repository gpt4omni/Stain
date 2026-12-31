"""Check first-install diagnostics without downloading an APK."""

import contextlib
import errno
import io
import ssl
import unittest
from unittest.mock import patch
from urllib.error import HTTPError, URLError

from tools import packages as pkg


class InstallErrors(unittest.TestCase):
    def assert_failure(self, failure, category):
        stderr = io.StringIO()
        with patch.object(pkg.sys, "argv", ["packages.py", "sync", "--root", "/store"]), \
                patch.object(pkg, "install", side_effect=failure), contextlib.redirect_stderr(stderr):
            with self.assertRaises(SystemExit) as caught:
                pkg.main()
        self.assertEqual(caught.exception.code, 1)
        output = stderr.getvalue()
        self.assertNotIn("private", output)
        self.assertEqual(output.count("STAIN_INSTALL_ERROR="), 1)
        self.assertEqual(output.splitlines()[-1], f"STAIN_INSTALL_ERROR={category}")
        return output

    def test_error_categories(self):
        for failure, category in (
            (URLError("name resolution failed for private.example"), "network"),
            (TimeoutError("timed out"), "network"),
            (URLError(ssl.SSLCertVerificationError("private certificate details")), "tls"),
            (ssl.SSLCertVerificationError("certificate verify failed"), "tls"),
            (OSError(errno.ENOSPC, "no space left on device"), "disk"),
            (pkg.InterruptedDownload("short response"), "network"),
            (pkg.MirrorError("invalid listing"), "mirror"),
            (pkg.MissingTools("missing SDK"), "missing-tools"),
            (pkg.VerificationError("invalid signature"), "verification"),
            (pkg.StorageError("temporary space unavailable"), "disk"),
            (pkg.Error("wrong split"), "package"),
            (ValueError("invalid data"), "unknown"),
        ):
            with self.subTest(failure=failure):
                self.assert_failure(failure, category)

    def test_http_errors_hide_download_details(self):
        for status in (403, 503):
            with self.subTest(status=status):
                url = "https://example.invalid/download?token=private"
                reason = "private reason\nSTAIN_INSTALL_ERROR=disk"
                with HTTPError(url, status, reason, {}, io.BytesIO(b"private body")) as failure:
                    output = self.assert_failure(failure, "mirror")
                self.assertIn(f"HTTP {status}", output)

    def test_success_has_no_error_marker(self):
        with patch.object(pkg.sys, "argv", ["packages.py", "sync", "--root", "/store"]), \
                patch.object(pkg, "install"), contextlib.redirect_stderr(io.StringIO()) as stderr:
            pkg.main()
        self.assertNotIn("STAIN_INSTALL_ERROR=", stderr.getvalue())


if __name__ == "__main__":
    unittest.main()
