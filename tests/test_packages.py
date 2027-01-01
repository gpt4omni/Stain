"""Run with python3 -B -m unittest discover -s tests. No APKs or network needed."""

import contextlib
import http.client
import io
from pathlib import Path
import tempfile
from types import SimpleNamespace
import unittest
from unittest.mock import patch
from urllib.error import HTTPError
import zipfile

from tools import packages as pkg


def varint(n):
    if n < 128:
        return bytes([n])
    return bytes([128 | (n & 127)]) + varint(n >> 7)


def field(number, value):
    return varint((number << 3) | 2) + varint(len(value)) + value


def listing(code=42, name="2.3.4", *, url=b"https://download.pureapk.com/b/APK/example", extra=b""):
    # Include a following field whose tag is also printable ASCII.
    asset = field(9, url) + field(10, b"metadata") + extra
    app = field(4, pkg.PACKAGE.encode()) + field(5, str(code).encode()) + field(6, name.encode())
    row = field(1, b"version_list") + field(3, field(2, app + field(24, asset)))
    return field(1, field(7, field(2, row)))


def http_body(data, expected=None):
    # Let the standard HTTP reader handle a clean EOF on a short response.
    length = b"" if expected is None else f"Content-Length: {expected}\r\n".encode()
    stream = io.BytesIO(b"HTTP/1.1 200 OK\r\n" + length + b"\r\n" + data)
    response = http.client.HTTPResponse(SimpleNamespace(makefile=lambda mode: stream))
    response.begin()
    return response


# Synthetic data for checking the copy and ABI paths, never executed.
HEADER = b"\x7fELF\x02\x01" + bytes(10) + b"\x03\x00\x3e\x00"


class Packages(unittest.TestCase):
    def setUp(self):
        temp = tempfile.TemporaryDirectory()
        self.addCleanup(temp.cleanup)
        self.require_verifier = self.enterContext(patch.object(pkg, "require_verifier"))
        self.folder = Path(temp.name)
        self.root = self.folder / "store"
        self.current = self.root / "current"
        self.base = self.folder / "any base.apk"
        self.split = self.folder / "any split.apk"
        with zipfile.ZipFile(self.base, "w") as z:
            z.writestr("assets/example", "sample")
        with zipfile.ZipFile(self.split, "w") as z:
            z.writestr("lib/x86_64/libroblox.so", HEADER)
            z.writestr("lib/x86_64/libunused.so", HEADER)
            z.writestr("lib/x86_64/../../outside.so", b"ignored")

    def install(self, *files):
        with contextlib.redirect_stdout(io.StringIO()):
            pkg.install(self.root, files)

    def assert_receipt(self):
        expected = ""
        for name in ("base.apk", "libroblox.so"):
            st = (self.current / name).stat()
            expected += f"{name} {st.st_size} {st.st_mtime_ns} {st.st_ino}\n"
        self.assertEqual((self.current / "verified.txt").read_bytes(), expected.encode("ascii"))

    def sync_installed(self):
        with patch.object(pkg, "fetch", return_value=io.BytesIO(listing())) as fetch:
            self.install()
            fetch.assert_called_once()

    def test_launcher_arguments_and_diagnostics(self):
        for command, paths in (("sync", []), ("import", ["--help"]), ("import", ["my base", "-split"])):
            args = ["packages.py", command, "--root", str(self.root)]
            if paths:
                args.extend(["--", *paths])
            with self.subTest(args=args), patch.object(pkg.sys, "argv", args), patch.object(pkg, "install") as install:
                pkg.main()
                install.assert_called_once_with(self.root, [Path(p) for p in paths])
        for command, paths in (("sync", ["unexpected"]), ("import", ["--"]), ("import", ["--", "a", "b", "c"])):
            args = ["packages.py", command, "--root", str(self.root), *paths]
            with self.subTest(args=args), patch.object(pkg.sys, "argv", args), patch.object(pkg, "install") as install:
                with contextlib.redirect_stderr(io.StringIO()), self.assertRaises(SystemExit) as stopped:
                    pkg.main()
                self.assertEqual(stopped.exception.code, 2)
                install.assert_not_called()

    def test_missing_native_tool_stops_before_large_transfer(self):
        self.require_verifier.side_effect = pkg.MissingTools("Java not installed")
        with patch.object(pkg, "fetch", return_value=io.BytesIO(listing())) as fetch:
            with self.assertRaises(pkg.MissingTools):
                self.install()
        fetch.assert_called_once()
        self.assertFalse(self.current.exists())

    def test_asset_layout_shared_parents_and_archive_order(self):
        with zipfile.ZipFile(io.BytesIO(), "w") as archive:
            archive.writestr("assets/z/fonts/a", b"first", zipfile.ZIP_DEFLATED)
            archive.writestr("assets/!intro/game.txt", b"stored")
            archive.writestr("assets/z/fonts/b", b"stored")
            archive.writestr("assets/z/icons/small/c", b"stored")
            archive.writestr("assets/root", b"second", zipfile.ZIP_DEFLATED)
            archive.writestr("assets/z/fonts/d", b"third", zipfile.ZIP_DEFLATED)
            folders, compressed = pkg.asset_layout(archive)
            self.assertEqual(folders, [Path(p) for p in (
                ".", "!intro", "ExtraContent", "android", "content", "z", "z/fonts", "z/icons", "z/icons/small")])
            self.assertEqual([entry.filename for entry in compressed],
                             ["assets/z/fonts/a", "assets/root", "assets/z/fonts/d"])

    def test_asset_layout_validates_every_path_in_known_folders(self):
        for suffix in ("..", ".", "/bad", "./bad", "../bad", "nested//bad", "nested/.."):
            with self.subTest(suffix=suffix), zipfile.ZipFile(io.BytesIO(), "w") as archive:
                archive.writestr("assets/content/ui/good", b"example")
                archive.writestr("assets/content/ui/" + suffix, b"invalid")
                with self.assertRaisesRegex(pkg.Error, "Invalid asset path"):
                    pkg.asset_layout(archive)

    def test_listing_and_redirects(self):
        self.assertEqual(pkg.latest(listing() + listing(11))[:2], (42, "2.3.4"))
        for bad in (b"<html>challenge</html>", listing(url=b"https://download.pureapk.com/b/XAPK/example")):
            with self.assertRaises(pkg.Error):
                pkg.latest(bad)
        for url in ("http://data.winudf.com/a", "https://data.winudf.com.example/a",
                    "https://data.winudf.com@example.org/a"):
            with self.assertRaises(pkg.Error):
                pkg.check_url(url)

    @patch.object(pkg, "verify", return_value=(42, "2.3.4", pkg.SIGNERS))
    @patch("urllib.request.build_opener")
    @patch("time.sleep")
    def test_short_http_bodies_preserve_current_build(self, sleep, opener, check):
        self.install(self.base, self.split)
        fetch = opener.return_value.open
        # A complete first record can look like a successful update check.
        prefix = listing()
        shorts = [http_body(prefix, len(prefix) + len(listing(43))) for _ in range(3)]
        fetch.side_effect = shorts
        with self.assertRaisesRegex(pkg.Error, "Incomplete"):
            self.install()
        self.assertTrue(all(short.closed for short in shorts))
        self.assertEqual(fetch.call_count, 3)
        check.reset_mock()
        newer = listing(43)
        shorts = [http_body(body, 512) for body in (b"", b"unfinished", b"partial")]
        fetch.side_effect = [http_body(newer, len(newer)), *shorts]
        with self.assertRaisesRegex(pkg.Error, "Incomplete"):
            self.install()
        self.assertTrue(all(short.closed for short in shorts))
        check.assert_not_called()
        self.assertEqual(self.current.readlink(), Path("builds/42"))
        self.assertEqual(list((self.root / "builds").iterdir()), [self.root / "builds/42"])
        self.assert_receipt()

    @patch("urllib.request.build_opener")
    def test_http_listing_without_content_length(self, opener):
        response = http_body(listing())
        opener.return_value.open.return_value = response
        with contextlib.redirect_stdout(io.StringIO()):
            self.assertEqual(pkg.latest_release()[:2], (42, "2.3.4"))
        self.assertTrue(response.closed)

    def test_signatures_and_identity(self):
        first, second = sorted(pkg.SIGNERS)
        report = ("Verified using v3 scheme (APK Signature Scheme v3): true\n"
                  "Number of signers: 1\n"
                  f"V3.0 Signer: (minSdkVersion=24) certificate SHA-256 digest: {first}\n"
                  f"V3.1 Signer: (minSdkVersion=33) certificate SHA-256 digest: {second}\n"
                  f"Source Stamp Signer: certificate SHA-256 digest: {'a'*64}\n")
        meta = "package: name='com.roblox.client' versionCode='42' versionName='2.3.4'"
        with patch.object(pkg, "android_tool", side_effect=[report, meta]):
            self.assertEqual(pkg.verify(self.base), (42, "2.3.4", pkg.SIGNERS))
        for sig, info in ((report.replace(first, "a"*64), meta),
                          (report.replace("true", "false"), meta),
                          (report, meta.replace("roblox", "other")),
                          (report, meta + " split='config.arm64_v8a'")):
            with patch.object(pkg, "android_tool", side_effect=[sig, info]), self.assertRaises(pkg.Error):
                pkg.verify(self.base)

    @patch("subprocess.run")
    def test_bundled_verifier(self, run):
        # The output has a final, empty split field for a universal APK.
        pins = ",".join(sorted(pkg.SIGNERS))
        def response(certs=pins, name=pkg.PACKAGE, version="2.3", split=""):
            return f"{certs}\n{name}\n42\n{version}\n{split}\n".encode()

        with patch.object(pkg, "VERIFIER", self.folder), patch.object(pkg, "android_tool") as sdk:
            run.return_value.returncode = 0
            run.return_value.stdout = response()
            self.assertEqual(pkg.verify(self.base), (42, "2.3", pkg.SIGNERS))
            self.assertEqual(run.call_args.args[0][0], self.folder / "bin/java")
            self.assertEqual(run.call_args.kwargs["cwd"], self.folder)
            run.return_value.stdout = response(version="", split="config.x86_64")
            self.assertEqual(pkg.verify(self.split, True), (42, "", pkg.SIGNERS))
            for invalid in (response(certs=""), response(certs=pins + "," + "a"*64),
                            response(name="com.other"), response(version=""), response(split="other"),
                            response() + b"extra\n", b""):
                run.return_value.stdout = invalid
                with self.assertRaises(pkg.Error):
                    pkg.verify(self.base)
            run.return_value.stdout = response()
            run.return_value.returncode = 1
            with self.assertRaises(pkg.Error):
                pkg.verify(self.base)
            sdk.assert_not_called()

    @patch.object(pkg, "verify", return_value=(42, "2.3.4", pkg.SIGNERS))
    def test_import_split_and_rollback(self, check):
        self.install(self.base, self.split)
        self.assertEqual(self.current.readlink(), Path("builds/42"))
        self.assertEqual((self.current / "libroblox.so").read_bytes(), HEADER)
        self.assertEqual({p.name for p in self.current.iterdir()},
                         {"base.apk", "split_config.x86_64.apk", "libroblox.so", "verified.txt",
                          "resources", "version.txt", "deflated.bin"})
        self.assertEqual((self.current / "version.txt").read_text(), "2.3.4\n")
        self.assertEqual((self.current / "deflated.bin").stat().st_size, 0)
        self.assert_receipt()
        self.assertFalse((self.root / "outside.so").exists())
        self.assertFalse((self.current / pkg.SPLIT).is_symlink())
        check.return_value = (41, "2.3.3", pkg.SIGNERS)
        with self.assertRaisesRegex(pkg.Error, "downgrade"):
            self.install(self.base, self.split)
        check.side_effect = [(43, "2.3.5", pkg.SIGNERS), (42, "2.3.4", pkg.SIGNERS)]
        with self.assertRaisesRegex(pkg.Error, "same version"):
            self.install(self.base, self.split)
        self.assertEqual(self.current.readlink(), Path("builds/42"))
        self.assertFalse((self.root / "builds/43").exists())

    @patch.object(pkg, "verify", return_value=(42, "2.3.4", pkg.SIGNERS))
    def test_universal_import_and_repair_parse_the_archive_once(self, check):
        with zipfile.ZipFile(self.base, "a") as archive:
            archive.writestr("lib/x86_64/libroblox.so", HEADER)
            archive.writestr("assets/content/font", b"sample", zipfile.ZIP_DEFLATED)
        with patch("zipfile.ZipFile", wraps=zipfile.ZipFile) as opened:
            self.install(self.base)
            opened.assert_called_once()
            (self.current / pkg.ENGINE).unlink()
            opened.reset_mock()
            self.sync_installed()
            opened.assert_called_once()
        self.assertEqual((self.current / "deflated.bin").read_bytes(), b"sample")
        self.assert_receipt()
        self.assertEqual(check.call_count, 2)

    @patch.object(pkg, "verify", return_value=(42, "2.3.4", pkg.SIGNERS))
    def test_reject_missing_assets_before_publication(self, check):
        with self.assertRaisesRegex(pkg.Error, "no Roblox assets"):
            self.install(self.split)
        self.assertFalse(self.current.is_symlink())

    @patch.object(pkg, "verify", return_value=(42, "2.3.4", pkg.SIGNERS))
    def test_valid_bytes_through_symlinks_do_not_count_as_cache_hits(self, check):
        self.install(self.base, self.split)
        for name in (pkg.RECEIPT, "version.txt", "deflated.bin"):
            with self.subTest(name=name):
                path = self.current / name
                outside = self.folder / name
                original = path.read_bytes()
                path.rename(outside)
                path.symlink_to(outside)
                check.reset_mock()
                self.sync_installed()
                self.assertEqual(check.call_count, 2)
                self.assertFalse(path.is_symlink())
                self.assertEqual(path.read_bytes(), original)
                self.assertEqual(outside.read_bytes(), original)

    @patch.object(pkg, "verify", return_value=(42, "2.3.4", pkg.SIGNERS))
    def test_combined_and_sync(self, check):
        with zipfile.ZipFile(self.base, "a") as z:
            z.writestr("lib/x86_64/libroblox.so", HEADER)
        with patch.object(pkg, "fetch", side_effect=[io.BytesIO(listing()), self.base.open("rb")]):
            self.install()
        self.assertEqual((self.current / pkg.SPLIT).readlink(), Path(pkg.BASE))
        self.assertEqual((self.current / pkg.BASE).read_bytes(), self.base.read_bytes())
        self.assert_receipt()
        check.reset_mock()
        with patch("tempfile.TemporaryDirectory", side_effect=AssertionError("created staging area on cache hit")):
            self.sync_installed()
        check.assert_not_called()
        self.install(self.base)
        self.assert_receipt()
        with patch.object(pkg, "fetch", side_effect=[io.BytesIO(listing(43)), self.base.open("rb")]):
            with self.assertRaisesRegex(pkg.Error, "mirror listing"):
                self.install()
        self.assertEqual(self.current.readlink(), Path("builds/42"))

    @patch.object(pkg, "verify", return_value=(42, "2.3.4", pkg.SIGNERS))
    def test_sync_restores_missing_build_but_keeps_version_floor(self, check):
        self.root.mkdir()
        self.current.symlink_to("builds/42")
        with zipfile.ZipFile(self.base, "a") as z:
            z.writestr("lib/x86_64/libroblox.so", HEADER)
        with patch.object(pkg, "fetch", return_value=io.BytesIO(listing(41))) as fetch:
            with self.assertRaisesRegex(pkg.Error, "older than installed"):
                self.install()
            fetch.assert_called_once()
        with patch.object(pkg, "fetch", side_effect=[io.BytesIO(listing()), self.base.open("rb")]):
            check.side_effect = pkg.Error("unexpected signer")
            with self.assertRaisesRegex(pkg.Error, "unexpected signer"):
                self.install()
        self.assertFalse(self.current.exists())
        self.assertEqual(self.current.readlink(), Path("builds/42"))
        check.side_effect = None
        with patch.object(pkg, "fetch", side_effect=[io.BytesIO(listing()), self.base.open("rb")]):
            self.install()
        self.assertEqual((self.current / pkg.BASE).read_bytes(), self.base.read_bytes())
        self.assert_receipt()
        self.sync_installed()

    @patch.object(pkg, "verify", return_value=(42, "2.3.4", pkg.SIGNERS))
    def test_migrate_split_checks_both_apks_and_keeps_extra_files(self, check):
        self.install(self.base, self.split)
        (self.current / "verified.txt").unlink()
        other = self.current / "libunused.so"
        other.write_bytes(b"previous install")
        check.reset_mock()
        self.sync_installed()
        self.assertEqual(check.call_count, 2)
        self.assert_receipt()
        self.assertEqual(other.read_bytes(), b"previous install")

    @patch.object(pkg, "verify", return_value=(42, "2.3.4", pkg.SIGNERS))
    def test_sync_repairs_derived_files_without_downloading_again(self, check):
        with zipfile.ZipFile(self.base, "a") as z:
            z.writestr("assets/content/fonts/a", b"first", zipfile.ZIP_DEFLATED)
            z.writestr("assets/android/icons/b", b"stored")
            z.writestr("assets/content/fonts/c", b"second", zipfile.ZIP_DEFLATED)
        self.install(self.base, self.split)
        version = self.current / "version.txt"
        cache = self.current / "deflated.bin"
        nested = self.current / "resources/android/icons"
        for damage in (lambda: version.write_bytes(b"2.3.1\n"), nested.rmdir,
                       lambda: cache.write_bytes(b""), lambda: cache.write_bytes(b"xxxxxsecond")):
            damage()
            check.reset_mock()
            self.sync_installed()
            self.assertEqual(check.call_count, 2)
            self.assertEqual(version.read_bytes(), b"2.3.4\n")
            self.assertTrue(nested.is_dir())
            self.assertEqual(cache.read_bytes(), b"firstsecond")
            self.assert_receipt()
        check.reset_mock()
        self.sync_installed()
        check.assert_not_called()

    @patch.object(pkg, "verify", return_value=(42, "2.3.4", pkg.SIGNERS))
    def test_sync_uses_signed_version_for_repairs(self, check):
        self.install(self.base, self.split)
        version = self.current / "version.txt"
        version.unlink()
        with patch.object(pkg, "fetch", return_value=io.BytesIO(listing(name="9.9.9"))):
            self.install()
        self.assertEqual(version.read_bytes(), b"2.3.4\n")
        version.unlink()
        check.return_value = (41, "2.3.3", pkg.SIGNERS)
        with self.assertRaisesRegex(pkg.Error, "version 41"):
            self.sync_installed()
        self.assertFalse(version.exists())

    @patch.object(pkg, "verify", return_value=(42, "2.3.4", pkg.SIGNERS))
    def test_interrupted_repair_does_not_publish_receipt(self, check):
        self.install(self.base, self.split)
        receipt = self.current / pkg.RECEIPT
        version = self.current / "version.txt"
        replace = Path.replace

        def interrupt(path, dest):
            if path.name == "version.txt":
                raise InterruptedError("metadata write interrupted")
            return replace(path, dest)

        for repair in (self.sync_installed, lambda: self.install(self.base, self.split)):
            receipt.write_bytes(b"stale")
            version.unlink()
            with patch.object(Path, "replace", interrupt), self.assertRaises(InterruptedError):
                repair()
            self.assertEqual(receipt.read_bytes(), b"stale")
            self.assertEqual(self.current.readlink(), Path("builds/42"))
            repair()
            self.assert_receipt()
            self.assertEqual(version.read_bytes(), b"2.3.4\n")

    @patch.object(pkg, "verify", return_value=(42, "2.3.4", pkg.SIGNERS))
    def test_reimport_repairs_directories_without_following_links(self, check):
        with zipfile.ZipFile(self.base, "a") as z:
            z.writestr("assets/content/fonts/a", b"stored")
        self.install(self.base, self.split)
        content = self.current / "resources/content"
        (content / "fonts").rmdir()
        content.rmdir()
        content.symlink_to(self.folder)
        with self.assertRaisesRegex(pkg.Error, "asset directory"):
            self.install(self.base, self.split)
        self.assertFalse((self.folder / "fonts").exists())
        content.unlink()
        self.install(self.base, self.split)
        self.assertTrue((content / "fonts").is_dir())

    @patch.object(pkg, "verify", return_value=(42, "2.3.4", pkg.SIGNERS))
    def test_repair_missing_engine_on_sync_or_import(self, check):
        self.install(self.base, self.split)
        engine = self.current / pkg.ENGINE
        for repair in (self.sync_installed, lambda: self.install(self.base, self.split)):
            engine.unlink()
            check.side_effect = pkg.Error("unexpected signer")
            with self.assertRaisesRegex(pkg.Error, "unexpected signer"):
                repair()
            self.assertFalse(engine.exists())
            check.side_effect = None
            check.reset_mock()
            repair()
            self.assertEqual(check.call_count, 2)
            self.assertEqual(engine.read_bytes(), HEADER)
            self.assert_receipt()

    @patch.object(pkg, "verify", return_value=(42, "2.3.4", pkg.SIGNERS))
    def test_reject_different_engine_on_sync_or_import(self, check):
        self.install(self.base, self.split)
        receipt = self.current / "verified.txt"
        receipt.unlink()
        engine = self.current / "libroblox.so"
        engine.write_bytes(b"x" * len(HEADER))
        with self.assertRaisesRegex(pkg.Error, "does not match the signed APK"):
            self.sync_installed()
        with self.assertRaisesRegex(pkg.Error, "Different files"):
            self.install(self.base, self.split)
        self.assertFalse(receipt.exists())
        self.assertEqual(engine.read_bytes(), b"x" * len(HEADER))

    @patch.object(pkg, "verify", return_value=(42, "2.3.4", pkg.SIGNERS))
    def test_stale_receipt_requires_correct_version_and_signatures(self, check):
        self.install(self.base, self.split)
        path = self.current / "verified.txt"
        path.write_bytes(b"stale")
        check.return_value = (41, "2.3.3", pkg.SIGNERS)
        with self.assertRaisesRegex(pkg.Error, "version 41"):
            self.sync_installed()
        check.side_effect = pkg.Error("unexpected signer")
        with self.assertRaisesRegex(pkg.Error, "unexpected signer"):
            self.sync_installed()
        self.assertEqual(path.read_bytes(), b"stale")

    @patch.object(pkg, "verify", return_value=(42, "2.3.4", pkg.SIGNERS))
    def test_missing_or_wrong_engine(self, check):
        with self.assertRaisesRegex(pkg.Error, "Missing"):
            self.install(self.base)
        with zipfile.ZipFile(self.base, "a") as z:
            z.writestr("lib/x86_64/libroblox.so", b"wrong ABI")
        with self.assertRaisesRegex(pkg.Error, "shared library"):
            self.install(self.base)
        self.assertFalse(self.current.is_symlink())

    @patch("time.sleep")
    def test_http_error_closes_response(self, sleep):
        body = io.BytesIO(b"busy")
        error = HTTPError(pkg.INDEX, 503, "Unavailable", {}, body)
        self.addCleanup(error.close)
        with patch.object(pkg.sys, "argv", ["packages.py", "sync", "--root", str(self.root)]), \
                patch.object(pkg, "fetch", side_effect=error), contextlib.redirect_stdout(io.StringIO()):
            with contextlib.redirect_stderr(io.StringIO()) as stderr, self.assertRaises(SystemExit):
                pkg.main()
        self.assertIn("HTTP 503", stderr.getvalue())
        self.assertTrue(body.closed)


if __name__ == "__main__":
    unittest.main()
