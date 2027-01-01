"""Offline Stain update checks with synthetic releases, clocks and temporary state."""

from contextlib import redirect_stdout
import fcntl
import hashlib
import io
import json
import os
from pathlib import Path
import tempfile
from types import SimpleNamespace
import unittest
from unittest.mock import patch
import urllib.request

from tools import updates


PAYLOAD = b"synthetic package"
SIZE = len(PAYLOAD)
DIGEST = hashlib.sha256(PAYLOAD).hexdigest()
IMAGE = "Stain-0.10.0-x86_64.AppImage"
NATIVE = "Stain-0.10.0-x86_64-native.tar.gz"
ARM = "Stain-0.10.0-aarch64.AppImage"
URL = updates.RELEASES + "/download/v0.10.0/" + IMAGE


def manifest():
    return {
        "schema": 1, "product": updates.APP_ID, "version": "0.10.0", "arm_build": 2,
        "assets": {name: {"size": SIZE, "sha256": DIGEST} for name in (IMAGE, NATIVE, ARM)},
    }


def response(body=PAYLOAD, status=200, url=URL):
    stream = io.BytesIO(body)
    stream.status, stream.url = status, url
    return stream


class Selection(unittest.TestCase):
    def setUp(self):
        self.enterContext(patch.object(updates, "VERSION", "0.9.0"))
        self.enterContext(patch.object(updates, "ARM_BUILD", 1))

    def test_versions_are_canonical_decimal_triples(self):
        self.assertEqual(updates.version_tuple("0.10.999999"), (0, 10, 999999))
        for bad in (None, True, 7, "", "v1.0.0", "01.2.3", "1.2", "1.2.3.4",
                    "1.2.3\n", "1.٢.3", "1.2.-1", "1.2.1000000", "1.2.3-beta"):
            with self.subTest(version=bad), self.assertRaises(updates.UpdateError):
                updates.version_tuple(bad)

    def test_exact_package_and_numeric_order(self):
        for kind, machine, tag, name in (
            ("native", "x86_64", "v0.10.0", NATIVE),
            ("image", "x86_64", "v0.10.0", IMAGE),
            ("image", "aarch64", "v0.10.0-arm64.2", ARM),
        ):
            self.assertEqual(updates.select_release(manifest(), kind, machine), (tag, name, SIZE, DIGEST))
        for version in ("0.8.9", "0.9.0"):
            self.assertIsNone(updates.select_release(dict(manifest(), version=version), "image", "x86_64"))
        for kind, machine in (("native", "aarch64"), ("image", "other"), ("source", "x86_64")):
            with self.assertRaises(updates.UpdateError):
                updates.select_release(manifest(), kind, machine)

    def test_arm_revision_orders_only_within_the_same_version(self):
        with patch.object(updates, "VERSION", "0.10.0"):
            self.assertEqual(updates.select_release(manifest(), "image", "aarch64")[0], "v0.10.0-arm64.2")
            for old in (dict(manifest(), arm_build=1), dict(manifest(), version="0.9.9", arm_build=999999)):
                self.assertIsNone(updates.select_release(old, "image", "aarch64"))
        for bad in (None, True, 0, "1", 1000000):
            with self.assertRaises(updates.UpdateError):
                updates.select_release(dict(manifest(), arm_build=bad), "image", "aarch64")

    def test_reject_unrelated_or_incomplete_manifest_and_invalid_asset(self):
        for bad in ([], {}, dict(manifest(), product="other"), dict(manifest(), schema=True),
                    dict(manifest(), schema=2), dict(manifest(), assets=[]),
                    dict(manifest(), assets={NATIVE: manifest()["assets"][NATIVE]})):
            with self.subTest(doc=bad), self.assertRaises(updates.UpdateError):
                updates.select_release(bad, "image", "x86_64")
        for key, values in (("size", (None, True, 0, -1, "1", updates.MAX_DOWNLOAD + 1)),
                            ("sha256", (None, 0, "a" * 63, "z" * 64, DIGEST.upper()))):
            for value in values:
                doc = manifest()
                doc["assets"][IMAGE][key] = value
                with self.subTest(key=key, value=value), self.assertRaises(updates.UpdateError):
                    updates.select_release(doc, "image", "x86_64")

    def test_metadata_is_verified_before_parsing_and_removed_afterward(self):
        for accepted in (False, True):
            paths = []

            def fetch(url, dest, limit):
                self.assertEqual(url, f"{updates.RELEASES}/latest/download/{dest.name}")
                self.assertLessEqual(limit, 16384)
                paths.append(dest)
                if dest.name == updates.MANIFEST:
                    dest.write_text(json.dumps(manifest()) if accepted else "invalid JSON")
                else:
                    dest.touch()

            def verify(folder):
                self.assertEqual({p.name for p in paths}, {updates.MANIFEST, updates.MANIFEST + ".sig"})
                self.assertTrue(all(p.parent == folder and p.is_file() for p in paths))
                if not accepted:
                    raise updates.UpdateError("synthetic rejection")

            with patch.object(updates, "download", fetch), patch.object(updates, "verify", verify):
                if accepted:
                    self.assertEqual(updates.latest("image", "x86_64"), ("v0.10.0", IMAGE, SIZE, DIGEST))
                else:
                    with self.assertRaisesRegex(updates.UpdateError, "synthetic rejection"):
                        updates.latest("image", "x86_64")
            self.assertFalse(paths[0].parent.exists())


class Download(unittest.TestCase):
    def setUp(self):
        self.folder = Path(self.enterContext(tempfile.TemporaryDirectory()))
        self.opener = self.enterContext(patch.object(urllib.request, "build_opener"))
        self.fetch = self.opener.return_value.open

    def test_only_approved_https_downloads_and_redirects(self):
        handler = updates.ReleaseRedirect()
        request = urllib.request.Request(URL)
        for host in ("github.com", "objects.githubusercontent.com", "release-assets.githubusercontent.com"):
            target = f"https://{host}/asset?part=1"
            redirected = handler.redirect_request(request, None, 302, "Found", {}, target)
            self.assertEqual(redirected.full_url, target)
        for target in ("http://github.com/a", "https://other.invalid/a", "file:///tmp/a"):
            with self.subTest(url=target):
                with self.assertRaises(updates.UpdateError):
                    updates.download(target, self.folder / "unused", SIZE)
                with self.assertRaises(updates.UpdateError):
                    handler.redirect_request(request, None, 302, "Found", {}, target)
        self.opener.assert_not_called()

    def test_streamed_bytes_must_match_expected_size_and_digest(self):
        dest = self.folder / "download"
        self.fetch.return_value = response()
        updates.download(URL, dest, SIZE, size=SIZE, sha256=DIGEST)
        self.assertIsInstance(self.opener.call_args.args[0], updates.ReleaseRedirect)
        self.assertEqual(dest.read_bytes(), PAYLOAD)
        for i, stream in enumerate((response(b""), response(PAYLOAD[:-1]), response(PAYLOAD + b"!"),
                                    response(b"x" * SIZE), response(status=404), response(url="https://other.invalid"))):
            self.fetch.return_value = stream
            with self.subTest(i=i), self.assertRaises(updates.UpdateError):
                updates.download(URL, self.folder / str(i), SIZE, size=SIZE, sha256=DIGEST)

    def test_metadata_limit_deadline_and_exclusive_destination(self):
        dest = self.folder / "prior"
        dest.write_bytes(b"keep")
        self.fetch.return_value = response()
        with self.assertRaises(FileExistsError):
            updates.download(URL, dest, SIZE)
        self.assertEqual(dest.read_bytes(), b"keep")
        self.fetch.return_value = response()
        with self.assertRaises(updates.UpdateError):
            updates.download(URL, self.folder / "large", SIZE - 1)
        self.fetch.return_value = response()
        with patch.object(updates.time, "monotonic", side_effect=[0, 1000]), self.assertRaises(TimeoutError):
            updates.download(URL, self.folder / "late", SIZE)


class UpdateFlow(unittest.TestCase):
    def setUp(self):
        home = Path(self.enterContext(tempfile.TemporaryDirectory(prefix="stain user ")))
        self.data = home / "data"
        self.enterContext(patch.dict(os.environ, {
            "HOME": str(home), "XDG_STATE_HOME": str(home / "state"), "XDG_DATA_HOME": str(self.data),
        }, clear=True))
        self.root = updates.state_root()
        self.disabled = self.root / "disabled"
        self.image = home / "portable/Stain.AppImage"
        self.image.parent.mkdir()
        self.image.write_bytes(b"installed")
        self.app = home / ".local/lib/stain"
        self.enterContext(patch.object(updates, "APP_DIR", self.app))
        self.enterContext(patch.object(os, "uname", return_value=SimpleNamespace(machine="x86_64")))
        self.clock = self.enterContext(patch.object(updates.time, "time", return_value=1700000000))
        self.target = self.enterContext(patch.object(updates, "image_target", return_value=self.image))
        self.latest = self.enterContext(patch.object(updates, "latest", return_value=None))
        self.install = self.enterContext(patch.object(updates, "install_image"))
        self.native = self.enterContext(patch.object(updates, "install_native"))
        self.fetch = self.enterContext(patch.object(urllib.request, "build_opener")).return_value.open
        self.fetch.side_effect = lambda *args, **kwargs: response()

    def test_automatic_daily_window_manual_refresh_and_clock_rollback(self):
        self.assertEqual(updates.run(automatic=True)[0], "current")
        self.clock.return_value += updates.DAY - 1
        self.assertEqual(updates.run(automatic=True)[0], "skipped")
        self.latest.assert_called_once_with("image", "x86_64", {})
        self.clock.return_value += 1
        self.assertEqual(updates.run(automatic=True)[0], "current")
        self.assertEqual(updates.run(check=True)[0], "current")
        self.clock.return_value -= 1
        self.assertEqual(updates.run(automatic=True)[0], "current")
        self.assertEqual(self.latest.call_count, 4)
        self.fetch.assert_not_called()

    def test_disabled_only_blocks_automatic_updates(self):
        self.root.mkdir(parents=True)
        self.disabled.touch()
        self.latest.return_value = ("v0.10.0", IMAGE, SIZE, DIGEST)
        self.assertEqual(updates.run(automatic=True)[0], "skipped")
        self.latest.assert_not_called()
        self.assertEqual(updates.run(check=True)[0], "available")
        self.fetch.assert_not_called()
        self.assertEqual(updates.run()[0], "updated")
        self.install.assert_called_once()
        self.assertTrue(self.disabled.exists())

    def test_cancel_during_release_check_avoids_package_download(self):
        def cancel(*args):
            self.disabled.touch()
            return "v0.10.0", IMAGE, SIZE, DIGEST

        self.latest.side_effect = cancel
        self.assertEqual(updates.run(automatic=True)[0], "skipped")
        self.fetch.assert_not_called()
        self.install.assert_not_called()

    def test_arm64_machine_alias_selects_aarch64_image(self):
        with patch.object(os, "uname", return_value=SimpleNamespace(machine="arm64")):
            self.assertEqual(updates.run(check=True)[0], "current")
        self.latest.assert_called_once_with("image", "aarch64")

    def test_cancel_during_transfer_discards_staging(self):
        self.latest.return_value = ("v0.10.0", IMAGE, SIZE, DIGEST)

        def cancel(*args, **kwargs):
            self.disabled.touch()
            return response()

        self.fetch.side_effect = cancel
        self.assertEqual(updates.run(automatic=True)[0], "skipped")
        self.install.assert_not_called()
        self.assertEqual(list(self.image.parent.iterdir()), [self.image])

    def test_failed_transfer_or_install_never_leaves_staging(self):
        self.latest.return_value = ("v0.10.0", IMAGE, SIZE, DIGEST)
        self.fetch.side_effect = [response(b"x" * SIZE), response()]
        with self.assertRaises(updates.UpdateError):
            updates.run()
        self.install.assert_not_called()
        self.assertEqual(list(self.image.parent.iterdir()), [self.image])
        self.install.side_effect = ValueError("synthetic failure")
        with self.assertRaisesRegex(ValueError, "synthetic failure"):
            updates.run()
        self.assertEqual(list(self.image.parent.iterdir()), [self.image])
        self.assertEqual(self.image.read_bytes(), b"installed")

    def test_busy_updater_or_player_does_not_commit_then_can_retry(self):
        self.latest.return_value = ("v0.10.0", IMAGE, SIZE, DIGEST)
        for directory in (self.root, self.data / "stain/player"):
            directory.mkdir(parents=True, exist_ok=True)
            fd = os.open(directory, os.O_DIRECTORY | os.O_RDONLY)
            try:
                fcntl.flock(fd, fcntl.LOCK_EX | fcntl.LOCK_NB)
                with redirect_stdout(io.StringIO()) as output:
                    self.assertEqual(updates.main(["--ui"]), 1)
                self.assertEqual(json.loads(output.getvalue())[0], "error")
                if directory == self.root:
                    self.latest.assert_not_called()
                self.install.assert_not_called()
                self.assertEqual(list(self.image.parent.iterdir()), [self.image])
            finally:
                os.close(fd)
        self.assertEqual(updates.run()[0], "updated")
        self.assertEqual(self.fetch.call_args.args[0].full_url, URL)
        target, staged = self.install.call_args.args
        self.assertEqual((target, staged.name), (self.image, IMAGE))
        self.assertFalse(staged.parent.exists())

    def pending_update(self):
        def signed(kind, machine, snapshot):
            snapshot.update({updates.MANIFEST: json.dumps(manifest()).encode(),
                             updates.MANIFEST + ".sig": b"fixture"})
            return updates.select_release(manifest(), kind, machine)

        self.latest.side_effect = signed
        with patch.object(updates, "player_lock", side_effect=BlockingIOError):
            self.assertEqual(updates.run(automatic=True)[0], "pending")
        self.install.assert_not_called()
        pending, = self.root.glob("*-pending")
        self.assertEqual((pending / "payload").read_bytes(), PAYLOAD)
        self.assertEqual(pending.stat().st_mode & 0o077, 0)
        self.latest.reset_mock()
        self.latest.side_effect = None
        self.fetch.reset_mock()
        return pending

    def test_quick_launch_rechecks_pending_signature_and_bytes_even_offline(self):
        pending = self.pending_update()
        self.disabled.touch()
        self.assertEqual(updates.run(automatic=True)[0], "skipped")
        self.disabled.unlink()
        with patch.object(updates, "verify") as verify:
            with patch.object(updates, "player_lock", side_effect=BlockingIOError):
                self.assertEqual(updates.run(automatic=True)[0], "pending")
                self.install.assert_not_called()
            self.install.side_effect = lambda image, file: self.assertEqual(file.read_bytes(), PAYLOAD)
            self.assertEqual(updates.run(automatic=True)[0], "updated")
            self.assertEqual(verify.call_count, 2)
        self.install.assert_called_once()
        self.latest.assert_not_called()
        self.fetch.assert_not_called()
        self.assertFalse(pending.exists())

    def test_bad_pending_signature_falls_back_to_a_fresh_check(self):
        pending = self.pending_update()
        with patch.object(updates, "verify", side_effect=updates.UpdateError("bad signature")):
            self.assertEqual(updates.run(automatic=True)[0], "current")
        self.latest.assert_called_once()
        self.install.assert_not_called()
        self.assertFalse(pending.exists())

    def test_modified_pending_bytes_are_not_installed(self):
        pending = self.pending_update()
        (pending / "payload").write_bytes(b"?" * SIZE)
        with patch.object(updates, "verify"):
            self.assertEqual(updates.run(automatic=True)[0], "current")
        self.latest.assert_called_once()
        self.install.assert_not_called()
        self.assertFalse(pending.exists())

    def test_cache_cleanup_leaves_unrelated_files_and_reports_install_result(self):
        pending = self.pending_update()
        extra = pending / "extra"
        extra.write_bytes(b"keep")
        with patch.object(updates, "verify"):
            self.assertEqual(updates.run(automatic=True)[0], "updated")
        self.install.assert_called_once()
        self.assertEqual(list(pending.iterdir()), [extra])
        self.assertEqual(extra.read_bytes(), b"keep")
        self.assertEqual(updates.run(automatic=True)[0], "current")
        self.assertEqual(updates.run(automatic=True)[0], "skipped")
        self.latest.assert_called_once()
        self.clock.return_value += updates.DAY
        self.install.reset_mock()
        self.assertEqual(self.pending_update(), pending)
        self.assertEqual(extra.read_bytes(), b"keep")

    def test_managed_builds_do_not_contact_release_server_and_native_uses_its_own_asset(self):
        with patch.dict(os.environ, FLATPAK_ID=updates.APP_ID):
            self.assertEqual(updates.run()[0], "managed")
        self.target.return_value = None
        self.assertEqual(updates.run()[0], "managed")
        self.latest.assert_not_called()
        self.app.mkdir(parents=True)
        (self.app / ".stain-install.json").write_text("{}")
        self.latest.return_value = ("v0.10.0", NATIVE, SIZE, DIGEST)
        self.assertEqual(updates.run()[0], "updated")
        self.latest.assert_called_once_with("native", "x86_64")
        self.install.assert_not_called()
        target, staged = self.native.call_args.args
        self.assertEqual((target, staged.name), (self.app, NATIVE))
        self.assertFalse(staged.parent.exists())
