"""Exercise APK retries through the real fetch and transfer paths, offline."""

import contextlib
import errno
import fcntl
import io
from pathlib import Path
import socket
import ssl
import subprocess
import sys
import tempfile
import unittest
from unittest.mock import call, patch
from urllib.error import HTTPError, URLError

from test_packages import http_body as response, listing
from tools import packages as pkg


URL = "https://download.pureapk.com/b/APK/example"


class DownloadRetry(unittest.TestCase):
    def setUp(self):
        self.enterContext(contextlib.redirect_stdout(io.StringIO()))
        self.apk = Path(self.enterContext(tempfile.TemporaryDirectory())) / pkg.BASE
        self.open = self.enterContext(patch.object(pkg.urllib.request, "build_opener")).return_value.open
        self.sleep = self.enterContext(patch("time.sleep"))

    def test_restarts_after_unavailable_and_truncated_responses(self):
        short = response(b"partial", 100)
        self.open.side_effect = [HTTPError(URL, 503, "Unavailable", {}, None), short,
                                 response(b"complete", 8)]
        pkg.download_apk(URL, self.apk)
        self.assertTrue(short.closed)
        self.assertEqual(self.apk.read_bytes(), b"complete")
        self.assertEqual(self.open.call_count, 3)
        self.assertEqual(self.sleep.call_count, 2)

    def test_listing_retry_respects_cooldown(self):
        body = listing()
        self.open.side_effect = [HTTPError(pkg.INDEX, 429, "Busy", {"Retry-After": "3"}, None),
                                 response(body, len(body))]
        self.assertEqual(pkg.latest_release()[:2], (42, "2.3.4"))
        self.sleep.assert_called_once_with(3)

    def test_listing_stalls_use_short_socket_timeout(self):
        self.open.side_effect = [URLError(TimeoutError()), TimeoutError(), response(listing())]
        self.assertEqual(pkg.latest_release()[:2], (42, "2.3.4"))
        self.assertEqual(self.sleep.call_args_list, [call(1), call(2)])
        for request in self.open.call_args_list:
            self.assertLessEqual(request.kwargs["timeout"], 10)
        self.open.side_effect = [response(b"abc", 3)]
        pkg.download_apk(URL, self.apk)
        self.assertEqual(self.open.call_args.kwargs["timeout"], 45)

    def test_empty_http_replies_retry_with_and_without_content_length(self):
        for operation, data in ((pkg.latest_release, listing()), (lambda: pkg.download_apk(URL, self.apk), b"apk")):
            empty = [response(b"", 0), response(b"")]
            self.open.side_effect = [*empty, response(data)]
            operation()
            self.assertTrue(all(body.closed for body in empty))
        self.assertEqual(self.apk.read_bytes(), b"apk")
        self.assertEqual(self.sleep.call_count, 4)

    def test_oversized_content_length_rejected_before_reading(self):
        for operation, limit in ((pkg.latest_release, 4 * 1024**2),
                                 (lambda: pkg.download_apk(URL, self.apk), pkg.MAX_APK)):
            reply = response(b"tiny", limit + 1)
            self.open.return_value = reply
            with patch.object(reply, "read", side_effect=AssertionError("read oversized body")):
                with self.assertRaises(pkg.MirrorError):
                    operation()
            self.assertTrue(reply.closed)
        self.sleep.assert_not_called()
        self.assertFalse(self.apk.exists())

    def test_abrupt_tls_eof_and_network_reset_recover(self):
        for error in (ssl.SSLEOFError("interrupted"), URLError(ssl.SSLEOFError("interrupted")),
                      OSError(errno.ENETRESET, "network reset")):
            with self.subTest(error=error):
                self.assertEqual(pkg.failure(error)[0], "network")
                self.open.side_effect = [error, response(b"complete", 8)]
                pkg.download_apk(URL, self.apk)
                self.assertEqual(self.apk.read_bytes(), b"complete")
                self.apk.unlink()

    def test_offline_read_is_final_and_does_not_modify_existing_destination(self):
        self.apk.write_bytes(b"original")
        for code in (errno.ENETDOWN, errno.ENETUNREACH, errno.EHOSTUNREACH):
            with self.subTest(code=code):
                reply = response(b"", 20)
                self.open.return_value = reply
                with patch.object(reply, "read", side_effect=[b"partial", OSError(code, "offline")]):
                    with self.assertRaises(OSError) as caught:
                        pkg.download_apk(URL, self.apk)
                self.assertEqual(pkg.failure(caught.exception)[0], "network")
                self.assertTrue(reply.closed)
                self.assertEqual(self.apk.read_bytes(), b"original")
                self.assertEqual(list(self.apk.parent.iterdir()), [self.apk])
                self.sleep.assert_not_called()

    def test_cancellation_discards_partial_apk_without_retry(self):
        reply = response(b"", 20)
        self.open.return_value = reply
        with patch.object(reply, "read", side_effect=[b"partial", SystemExit(143)]):
            with self.assertRaises(SystemExit) as stopped:
                pkg.download_apk(URL, self.apk)
        self.assertEqual(stopped.exception.code, 143)
        self.assertTrue(reply.closed)
        self.assertEqual(list(self.apk.parent.iterdir()), [])
        self.sleep.assert_not_called()

    def test_concurrent_import_reports_busy_without_waiting_for_download(self):
        root = self.apk.parent
        with (root / ".update.lock").open("a") as lock:
            fcntl.flock(lock, fcntl.LOCK_EX)
            result = subprocess.run([sys.executable, "-I", pkg.__file__, "import", "--root", root, "--", self.apk],
                                    capture_output=True, text=True, timeout=5)
        self.assertEqual(result.returncode, 1)
        self.assertEqual(result.stderr.splitlines()[-1], "STAIN_INSTALL_ERROR=busy")
        self.assertEqual(list(root.iterdir()), [root / ".update.lock"])

    def test_long_cooldown_and_permanent_dns_failure_are_final(self):
        for exc in (HTTPError(URL, 429, "Busy", {"Retry-After": "60"}, None),
                    URLError(socket.gaierror(socket.EAI_NONAME, "unknown host"))):
            with self.subTest(exc=exc):
                self.open.reset_mock()
                self.open.side_effect = exc
                with self.assertRaises(URLError):
                    pkg.download_apk(URL, self.apk)
                self.open.assert_called_once()
                self.sleep.assert_not_called()
                self.assertFalse(self.apk.exists())

    def test_temporary_dns_and_connection_reset_recover(self):
        self.open.side_effect = [URLError(socket.gaierror(socket.EAI_AGAIN, "try again")),
                                 ConnectionResetError(), response(b"abc", 3)]
        pkg.download_apk(URL, self.apk)
        self.assertEqual(self.apk.read_bytes(), b"abc")
        self.assertEqual(list(self.apk.parent.iterdir()), [self.apk])

    def test_stops_after_three_attempts(self):
        self.open.side_effect = [HTTPError(URL, 503, "Unavailable", {}, None) for _ in range(3)]
        with self.assertRaises(HTTPError) as caught:
            pkg.download_apk(URL, self.apk)
        self.assertEqual(caught.exception.code, 503)
        self.assertEqual(self.open.call_count, 3)
        self.assertEqual(self.sleep.call_count, 2)

    def test_forbidden_and_certificate_failures_are_final(self):
        for error in (HTTPError(URL, 403, "Forbidden", {}, None),
                      ssl.SSLError("TLS protocol error"),
                      ssl.SSLCertVerificationError("untrusted"),
                      URLError(ssl.SSLCertVerificationError("untrusted"))):
            with self.subTest(error=error):
                self.open.reset_mock()
                self.open.side_effect = error
                with self.assertRaises(type(error)):
                    pkg.download_apk(URL, self.apk)
                self.open.assert_called_once()
                self.sleep.assert_not_called()

    def test_disk_full_is_final(self):
        self.open.return_value = response(b"abc", 3)
        with patch.object(Path, "open", side_effect=OSError(errno.ENOSPC, "disk full")):
            with self.assertRaises(OSError) as caught:
                pkg.download_apk(URL, self.apk)
        self.assertEqual(caught.exception.errno, errno.ENOSPC)
        self.open.assert_called_once()
        self.sleep.assert_not_called()
