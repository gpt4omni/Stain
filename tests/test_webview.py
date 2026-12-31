"""The optional web helper must validate requests before importing GTK."""

import io
import json
import os
from pathlib import Path
import sys
import unittest
from unittest.mock import patch

if __name__ == "__main__":
    sys.path.insert(0, str(Path(__file__).resolve().parents[1]))

from tools import webview


class Viewer(unittest.TestCase):
    url = "https://www.roblox.com/games/123?tab=servers#view"

    def read(self, wire):
        stream = io.BytesIO(wire)
        with patch.object(os, "read", side_effect=lambda fd, n: stream.read(min(n, 57))):
            return webview.read_request(0)

    def test_only_official_https_pages(self):
        self.assertTrue(webview.permitted(self.url))
        self.assertTrue(webview.permitted("https://www.roblox.com:443/"))
        for url in (None, 1, "", "file:///etc/passwd", "javascript:void(0)",
                    "http://www.roblox.com/", "https://www.roblox.com.evil.invalid/",
                    "https://www.roblox.com@evil.invalid/", "https://evil.invalid@www.roblox.com/",
                    "https://www.roblox.com:80/", "https://www.roblox.com%2f.evil.invalid/",
                    "https://www.roblox.com\\@evil.invalid/", self.url + "\n", self.url + "\x00",
                    self.url + "\ud800", self.url + "z" * webview.MAX_LINE):
            self.assertFalse(webview.permitted(url))

    def test_private_channel(self):
        def encode(**record):
            return json.dumps(record).encode() + b"\n"

        wire = encode(url=self.url, session="synthetic")
        self.assertEqual(self.read(wire), (self.url, "synthetic", ""))
        self.assertEqual(self.read(encode(url=self.url)), (self.url, "", ""))
        self.assertEqual(self.read(encode(url=self.url, version="2.751.1608")),
                         (self.url, "", "2.751.1608"))
        for data in (b"\n", b"[]\n", b"{}\n", b"\xff\n", b"{}\n{}\n", wire[:-1],
                     encode(url=self.url, other=1), encode(url="https://elsewhere.invalid/"),
                     encode(url=self.url, session="x" * webview.MAX_LINE),
                     encode(url=self.url, version="1.0\n")):
            with self.assertRaises(ValueError):
                self.read(data)
        for value in ([], 42, None, "a b", "a;more", "x\n", "a,b", 'a"', "a\\", "a\x7f"):
            with self.assertRaises(ValueError):
                self.read(encode(url=self.url, session=value))

    def test_only_explicit_server_destinations(self):
        select = webview.server_selection
        public = dict(placeId="123", requestType="RequestGameJob", instanceId="job-1")
        private = dict(placeId=123, requestType="RequestPrivateGame", accessCode="demo")
        self.assertEqual(select(public), b"placeId=123&gameInstanceId=job-1")
        self.assertEqual(select(private), b"placeId=123&accessCode=demo")
        self.assertEqual(select(dict(private, accessCode=None, linkCode="a_b")),
                         b"placeId=123&linkCode=a_b")
        for bad in (None, False, [], {}, dict(public, placeId=True), dict(public, placeId=-4),
                    dict(public, instanceId="job&url=x"), dict(public, instanceId=""),
                    dict(public, requestType="RequestGame"), dict(public, accessCode="demo"),
                    dict(private, accessCode=None, instanceId="job"), dict(private, accessCode=".")):
            self.assertIsNone(select(bad))

    def test_isolated_runtime(self):
        original = {"DISPLAY": ":81", "WAYLAND_DISPLAY": "private",
                    "LD_LIBRARY_PATH": "/bad", "STAIN_TEST": "bad",
                    "WEBKIT_INSPECTOR_SERVER": "bad", "XDG_CACHE_HOME": "/persistent",
                    "WEBKIT_DISABLE_SANDBOX_THIS_IS_DANGEROUS": "1"}
        with patch.dict(os.environ, original, clear=True):
            webview.private_environment("/temporary")
            self.assertEqual(os.environ["WAYLAND_DISPLAY"], "private")
            self.assertEqual(os.environ["DISPLAY"], ":81")
            self.assertEqual(os.environ["HOME"], "/temporary")
            self.assertEqual(os.environ["TMPDIR"], "/temporary")
            for key in set(original) - {"DISPLAY", "WAYLAND_DISPLAY"}:
                self.assertNotIn(key, os.environ)


if __name__ == "__main__":
    unittest.main()
