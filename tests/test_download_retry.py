"""Exercise APK retries through the real fetch and transfer paths, offline."""

import contextlib
import errno
import http.client
import io
from pathlib import Path
import socket
import ssl
import tempfile
from types import SimpleNamespace
import unittest
from unittest.mock import patch
from urllib.error import HTTPError, URLError

from tools import packages as pkg


URL = "https://download.pureapk.com/b/APK/example"


def response(body, length):
    stream = io.BytesIO(f"HTTP/1.1 200 OK\r\nContent-Length: {length}\r\n\r\n".encode() + body)
    reply = http.client.HTTPResponse(SimpleNamespace(makefile=lambda mode: stream))
    reply.begin()
    return reply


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
        from test_packages import listing
        body = listing()
        self.open.side_effect = [HTTPError(pkg.INDEX, 429, "Busy", {"Retry-After": "3"}, None),
                                 response(body, len(body))]
        self.assertEqual(pkg.latest_release()[:2], (42, "2.3.4"))
        self.sleep.assert_called_once_with(3)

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
