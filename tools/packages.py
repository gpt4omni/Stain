#!/usr/bin/env python3
"""Fetch or import a Roblox Android build. No login, client data or runtime hooks."""

import argparse
import contextlib
import fcntl
import hashlib
import http.client
import os
from pathlib import Path
import re
import shutil
import stat
import subprocess
import sys
import tempfile
import urllib.error
import urllib.parse
import urllib.request
import zipfile
import zlib

PACKAGE = "com.roblox.client"
BASE = "base.apk"
ENGINE, RECEIPT = "libroblox.so", "verified.txt"
VERIFIER = Path(__file__).resolve().with_name("verify-android")
# SHA-256 of the Android signing certificates for com.roblox.client, independently
# published at https://www.roblox.com/.well-known/assetlinks.json (2026-12-24).
# The current APK uses a signing-key rotation at API 33. Ignore source stamps.
SIGNERS = {
    "44932ea35a17a267372d71b54d1a0cb3da0dca5113e94406ae2fe18090ba1477",
    "2bebd189e8d3106401347056c93d045b61e20e22d0c3cbed85474aeb00a3d12a",
}
INDEX = f"https://api.pureapk.com/m/v3/cms/app_version?hl=en-US&package_name={PACKAGE}"
HOSTS = {"api.pureapk.com", "download.pureapk.com", "data.winudf.com"}
MAX_APK = 512 * 1024**2


class Error(Exception):
    pass


def android_target(machine):
    """Return the Android ABI and ELF e_machine for the native Linux host."""
    machine = machine.lower()
    if machine in ("x86_64", "amd64"):
        return "x86_64", 62  # EM_X86_64
    if machine in ("aarch64", "arm64"):
        return "arm64-v8a", 183  # EM_AARCH64
    raise Error(f"Unsupported architecture {machine!r}. Stain requires x86-64 or ARM64.")


HOST_MACHINE = os.uname().machine
try:
    ABI, ELF_MACHINE = android_target(HOST_MACHINE)
except Error as exc:
    if __name__ == "__main__":
        sys.exit(str(exc))
    raise

# Android uses a hyphen in the library directory but an underscore in split IDs.
SPLIT_ID = "config." + ABI.replace("-", "_")
SPLIT = f"split_{SPLIT_ID}.apk"
ENGINE_ENTRY = f"lib/{ABI}/{ENGINE}"


def check_url(url):
    parts = urllib.parse.urlsplit(url)
    if parts.scheme != "https" or parts.netloc not in HOSTS:
        raise Error("APKPure returned an unexpected download location. Import an APK instead.")


class Redirects(urllib.request.HTTPRedirectHandler):
    def redirect_request(self, req, fp, code, msg, headers, newurl):
        check_url(newurl)
        return super().redirect_request(req, fp, code, msg, headers, newurl)


@contextlib.contextmanager
def fetch(url, headers=None):
    check_url(url)
    headers = {"User-Agent": f"Stain/0.1 (Linux; {HOST_MACHINE})", **(headers or {})}
    req = urllib.request.Request(url, headers=headers)
    with urllib.request.build_opener(Redirects()).open(req, timeout=45) as response:
        if response.status != 200 or response.headers.get_content_type() == "text/html":
            raise Error("APKPure did not provide a download. Import an APK instead.")
        yield response
        # Bounded HTTPResponse.read(size) can return EOF with bytes outstanding.
        # A partial listing may still contain a complete, older release record.
        if response.length:
            raise Error("Incomplete APKPure response. Try again or import an official APK.")


def latest(data):
    # APKPure's binary listing uses one version_list record per release.
    # Treat it only as a hint. Verify the signed package and version independently.
    records = {}
    for row in data.split(b"\x0cversion_list")[1:]:
        version = re.search(rb'com\.roblox\.client\*.(\d{1,10})2.([0-9.]{1,48}):', row, re.S)
        if version:
            code, name = version.groups()
            records[int(code)] = (name.decode(), row)
    if not records:
        raise Error(f"No {ABI} versions found in APKPure's response. Use import.")
    code = max(records)
    name, row = records[code]
    urls = re.findall(rb'https://download\.pureapk\.com/b/APK/[!-~]+', row)
    if len(urls) != 1:
        raise Error(f"The newest listing lacks a single {ABI} APK. Import a base and split.")
    return code, name, urls[0].decode()


def transfer(source, destination, limit=MAX_APK):
    with destination.open("xb") as out:
        while block := source.read(1024 * 1024):
            limit -= len(block)
            if limit < 0:
                raise Error(f"{destination.name} exceeds its size limit.")
            out.write(block)
        if not out.tell():
            raise Error(f"{destination.name} is empty.")


def android_tool(name, *args):
    sdk = Path(os.getenv("ANDROID_HOME") or os.getenv("ANDROID_SDK_ROOT") or Path.home() / "Android/Sdk")
    versions = sorted((sdk / "build-tools").glob("*"), reverse=True)
    exe = next((d / name for d in versions if os.access(d / name, os.X_OK)), shutil.which(name))
    if not exe:
        raise Error(f"Install Android SDK Build Tools and set ANDROID_HOME to find {name}.")
    env = dict(os.environ, LC_ALL="C")
    jdk = Path(os.getenv("JAVA_HOME") or Path.home() / ".local/share/mise/installs/java/17")
    if (jdk / "bin/java").is_file():
        env["PATH"] = f"{jdk}/bin:{env.get('PATH', '')}"
    result = subprocess.run([exe, *args], env=env, capture_output=True, text=True,
                            errors="replace", timeout=90)
    if result.returncode:
        detail = (result.stderr or result.stdout).strip().splitlines()
        raise Error(f"{name} failed. Check the APK and Java 17+. {detail[0][:200] if detail else ''}")
    return result.stdout


def sdk_identity(apk):
    report = android_tool("apksigner", "verify", "--verbose", "--print-certs", apk)
    # Build Tools print either 'Signer #1' or a per-platform V3.x signer.
    digests = frozenset(re.findall(
        r"^(?:Signer #\d+|V[\d.]+ Signer: \([^\n]*?\)) certificate SHA-256 digest: ([\da-f]{64})$",
        report, re.M))
    if (not digests or not digests <= SIGNERS or not re.search(r"^Number of signers: 1$", report, re.M)
            or not re.search(r"^Verified using v[23] .*: true$", report, re.M)):
        raise Error(f"{apk.name} lacks a trusted Roblox signature. Use an unmodified official build.")
    badging = android_tool("aapt", "dump", "badging", apk)
    line = next((s for s in badging.splitlines() if s.startswith("package: ")), "")
    fields = dict(re.findall(r"(\w+)='([^']*)'", line))
    return digests, fields


@contextlib.contextmanager
def verification_runtime():
    """Use a direct JRE in AppImage, or unpack Flatpak's JRE for this check."""
    archive = VERIFIER / "runtime.tar.xz"
    if not archive.is_file():
        yield VERIFIER
        return

    import lzma
    import tarfile

    # Flatpak supplies private tmpfs directories. Ignore caller-provided TMPDIR.
    for directory in ("/tmp", f"/run/user/{os.getuid()}"):
        try:
            if os.statvfs(directory).f_flag & (os.ST_NOEXEC | os.ST_RDONLY):
                continue
            scratch = tempfile.TemporaryDirectory(prefix="stain-verify-", dir=directory)
            break
        except OSError:
            continue
    else:
        raise Error("Stain needs executable temporary space for APK verification.")

    with scratch as runtime:
        try:
            with lzma.open(archive) as stream, tarfile.open(fileobj=stream, mode="r:") as image:
                image.extractall(runtime, filter="data")
                # tar ends before the XZ footer. Check the entire stream before exec.
                while stream.read(65536):
                    pass
        except (EOFError, lzma.LZMAError, tarfile.TarError) as exc:
            raise Error("Stain's packaged Java runtime is damaged. Reinstall Stain.") from exc
        yield Path(runtime)


def bundled_identity(apk, runtime=None):
    # The release bundles supply a private Java runtime and Android apksig.
    # Never resolve a verifier from the game's data directory or PATH.
    env = os.environ.copy()
    for key in ("_JAVA_OPTIONS", "JDK_JAVA_OPTIONS", "JAVA_TOOL_OPTIONS", "CLASSPATH"):
        env.pop(key, None)
    jre = verification_runtime() if runtime is None else contextlib.nullcontext(runtime)
    with jre as root:
        result = subprocess.run(
            [root / "bin/java", "-cp", ".:apksig.jar", "VerifyApk", apk.absolute()],
            cwd=VERIFIER, env=env, capture_output=True, timeout=90,
        )
    lines = result.stdout.decode("ascii", errors="replace").splitlines()
    if result.returncode or len(lines) != 5:
        raise Error(f"{apk.name} failed Android APK verification. Use an unmodified official build.")
    pins, package, code, name, split = lines
    fields = {"name": package, "versionCode": code, "versionName": name}
    if split:
        fields["split"] = split
    return frozenset(pins.split(",")), fields


def verify(apk, split=False, *, runtime=None):
    digests, fields = bundled_identity(apk, runtime) if VERIFIER.is_dir() else sdk_identity(apk)
    if not digests or not digests <= SIGNERS:
        raise Error(f"{apk.name} lacks a trusted Roblox signature. Use an unmodified official build.")
    code, name = fields.get("versionCode", ""), fields.get("versionName", "")
    # Bundle-generated splits can omit the display name. The numeric code is mandatory.
    if fields.get("name") != PACKAGE or not re.fullmatch(r"[1-9]\d{0,9}", code) or not (name or split):
        raise Error(f"{apk.name} is not a versioned {PACKAGE} APK.")
    if fields.get("split") != (SPLIT_ID if split else None):
        raise Error(f"{apk.name} is the wrong split. Supply the base first, then {SPLIT_ID}.")
    return int(code), name, digests


def verify_build(directory):
    # Unpack once even when the base and the ABI split need separate checks.
    with verification_runtime() as runtime:
        code, name, keys = verify(directory / BASE, runtime=runtime)
        split = directory / SPLIT
        if not split.is_symlink():
            scode, sname, skeys = verify(split, True, runtime=runtime)
            if scode != code or (sname and sname != name) or skeys != keys:
                raise Error("Base and split must share the same version and signing certificates.")
        elif split.readlink() != Path(BASE):
            raise Error(f"Unexpected split link in {directory}.")
    with zipfile.ZipFile(directory / BASE) as base:
        if not any(p.startswith("assets/") for p in base.namelist()):
            raise Error("The base APK has no Roblox assets.")
    return code, name


def engine(directory, *, check_only=False):
    # Only the engine needs to exist outside the signed APK for the linker.
    with zipfile.ZipFile(directory / SPLIT) as apk:
        entries = [e for e in apk.infolist() if e.filename == ENGINE_ENTRY]
        if len(entries) != 1:
            raise Error(f"Missing or duplicate {ENGINE_ENTRY}. Provide the matching {ABI} split.")
        if entries[0].file_size > MAX_APK:
            raise Error("Native library exceeds the size limit.")
        with apk.open(entries[0]) as src:
            # ELF64, little-endian, ET_DYN and the selected machine.
            header = src.read(20)
            expected = b"\x03\0" + ELF_MACHINE.to_bytes(2, "little")
            if header[:6] != b"\x7fELF\x02\x01" or header[16:] != expected:
                raise Error(f"{ENGINE} is not an {ABI} shared library.")
            src.seek(0)
            if check_only:
                if hashlib.file_digest(src, "sha256").digest() != digest(directory / ENGINE):
                    raise Error(f"{directory / ENGINE} does not match the signed APK. Refusing to certify it.")
            else:
                transfer(src, directory / ENGINE, entries[0].file_size)


def digest(path):
    with path.open("rb") as src:
        return hashlib.file_digest(src, "sha256").digest()


def receipt(directory):
    """The runtime's two stat records. These are a change detector, not proof of origin."""
    rows = []
    for name in (BASE, ENGINE):
        info = (directory / name).lstat()
        if not stat.S_ISREG(info.st_mode):
            raise Error(f"Expected a regular file at {directory / name}.")
        rows.append(f"{name} {info.st_size} {info.st_mtime_ns} {info.st_ino}\n")
    return "".join(rows).encode("ascii")


def certify_existing(directory, tmp, version, *, staged=None):
    """Migrate an old build in place only after checking the actual installed bytes."""
    if directory.is_symlink() or not directory.is_dir():
        raise Error(f"Expected a local build directory at {directory}.")
    split = directory / SPLIT
    if (split.is_symlink() and split.readlink() != Path(BASE)) or not split.is_file():
        raise Error(f"Expected a local split APK or link to {BASE} in {directory}.")
    before = receipt(directory)
    dest = directory / RECEIPT
    if staged is None:
        certified = (not dest.is_symlink() and dest.is_file() and dest.stat().st_size == len(before)
                     and dest.read_bytes() == before)
        # A mirror label can trigger a recheck, but only write the signed name.
        if certified and assets_ready(directory, version):
            return
        print(f"Rechecking installed build {directory.name} against its signed APKs…", flush=True)
        code, version = verify_build(directory)
        if str(code) != directory.name:
            raise Error(f"Signed APK version {code} does not match {directory}.")
        if not certified:
            engine(directory, check_only=True)
    else:
        # The staged files have just passed SDK verification. Compare the
        # original files, then use their own inodes and timestamps in the record.
        names = (BASE, ENGINE) if split.is_symlink() and (staged / SPLIT).is_symlink() else (BASE, SPLIT, ENGINE)
        if any(digest(staged / name) != digest(directory / name) for name in names):
            raise Error(f"Different files already exist in {directory}. Keeping current.")
    prepare_assets(directory, tmp, version)
    if receipt(directory) != before:
        raise Error(f"Files in {directory} changed during verification. Try again.")
    pending = tmp / RECEIPT
    pending.write_bytes(before)
    pending.replace(dest)


def latest_release():
    print(f"Checking APKPure for an {ABI} Roblox build…", flush=True)
    # Target ABI and Android API level only. No per-device or account identifiers.
    with fetch(INDEX, {"x-abis": ABI, "x-sv": "36"}) as response:
        data = response.read(4 * 1024**2 + 1)
        if len(data) > 4 * 1024**2:
            raise Error("Oversized APKPure version listing. Use import.")
    return latest(data)


def asset_layout(archive):
    """Directory parents first, compressed entries in the APK's central-directory order."""
    folders = {"", "content", "android", "ExtraContent"}
    compressed = []
    total = 0
    for info in archive.infolist():
        if not info.filename.startswith("assets/") or info.is_dir():
            continue
        parts = info.filename.split("/")[1:]
        if not parts or any(part in {"", ".", ".."} for part in parts):
            raise Error("Invalid asset path.")
        # A known folder already has all its ancestors in the set.
        folder = "/".join(parts[:-1])
        while folder not in folders:
            folders.add(folder)
            folder = folder.rpartition("/")[0]
        if info.compress_type == zipfile.ZIP_STORED:
            continue
        total += info.file_size
        if info.compress_type != zipfile.ZIP_DEFLATED or total > MAX_APK:
            raise Error("Unsupported compressed asset layout.")
        compressed.append(info)
    # Sort before Path turns the empty root into ".", which can follow "!intro".
    return [Path(folder) for folder in sorted(folders)], compressed


def assets_ready(directory, version):
    meta = directory / "version.txt"
    expected = (version + "\n").encode("utf-8")
    if (meta.is_symlink() or not meta.is_file() or meta.stat().st_size != len(expected)
            or meta.read_bytes() != expected):
        return False
    with zipfile.ZipFile(directory / BASE) as archive:
        folders, compressed = asset_layout(archive)
    for folder in folders:
        path = directory / "resources" / folder
        if path.is_symlink() or not path.is_dir():
            return False
    cache = directory / "deflated.bin"
    if (cache.is_symlink() or not cache.is_file()
            or cache.stat().st_size != sum(info.file_size for info in compressed)):
        return False
    with cache.open("rb") as src:
        for info in compressed:
            remaining, crc = info.file_size, 0
            while remaining:
                data = src.read(min(remaining, 1 << 20))
                if not data:
                    return False
                crc = zlib.crc32(data, crc)
                remaining -= len(data)
            if crc != info.CRC:
                return False
    return True


def prepare_assets(directory, tmp, version):
    """Build the small DEFLATE sidecar. Stored assets stay inside the original APK."""
    cache = tmp / "deflated.bin"
    with zipfile.ZipFile(directory / BASE) as archive, cache.open("xb") as out:
        folders, compressed = asset_layout(archive)
        for info in compressed:
            with archive.open(info) as src:
                shutil.copyfileobj(src, out, 1 << 20)
    for folder in folders:
        target = directory / "resources" / folder
        if target.is_symlink() or (target.exists() and not target.is_dir()):
            raise Error("Invalid asset directory.")
        target.mkdir(exist_ok=True)
    cache.replace(directory / "deflated.bin")
    meta = tmp / "version.txt"
    meta.write_text(version + "\n", encoding="utf-8")
    meta.replace(directory / "version.txt")


def install(root, files):
    root.mkdir(parents=True, exist_ok=True, mode=0o700)
    with (root / ".update.lock").open("a") as lock, tempfile.TemporaryDirectory(dir=root) as tmp:
        fcntl.flock(lock, fcntl.LOCK_EX)
        if (root / "builds").is_symlink():
            raise Error(f"Expected a local builds directory in {root}.")
        current = root / "current"
        active = 0
        if current.is_symlink():
            target = os.readlink(current)
            if not re.fullmatch(r"builds/[1-9]\d{0,9}", target):
                raise Error("Unexpected current link. Check your Stain package directory.")
            active = int(Path(target).name)
        elif current.exists():
            raise Error("Expected current to be a symlink. Check your Stain package directory.")
        stage = Path(tmp) / "build"
        stage.mkdir()
        expected = None
        if files:
            if len(files) == 2 and files[0].samefile(files[1]):
                files = files[:1]
            for src, dst in zip(files, (BASE, SPLIT)):
                if not src.is_file():
                    raise Error(f"Expected an APK file at {src}.")
                with src.open("rb") as stream:
                    transfer(stream, stage / dst)
        else:
            offered, label, url = latest_release()
            if offered < active:
                raise Error(f"Mirror offers {offered}, older than installed build {active}. Keeping current.")
            # A dangling current link still sets the version floor. Re-fetch only
            # if its target is missing, never overwrite a conflicting build.
            live = root / "builds" / str(active)
            if offered == active and os.path.lexists(live):
                certify_existing(live, Path(tmp), label)
                print(f"Already using the newest listed {ABI} build ({active}).")
                return
            print(f"Downloading Roblox {label} ({offered}) from APKPure…", flush=True)
            with fetch(url) as response:
                transfer(response, stage / BASE)
            expected = offered, label

        if len(files) != 2 or digest(stage / BASE) == digest(stage / SPLIT):
            # A universal APK serves both roles. Keep its signed bytes intact.
            (stage / SPLIT).unlink(missing_ok=True)
            (stage / SPLIT).symlink_to(BASE)
        code, name = verify_build(stage)
        if expected and (code, name) != expected:
            raise Error("Signed APK does not match the mirror listing. Keeping current.")
        if code < active:
            raise Error(f"Refusing downgrade from {active} to {code}.")
        engine(stage)
        dest = root / "builds" / str(code)
        dest.parent.mkdir(exist_ok=True)
        if dest.exists() or dest.is_symlink():
            certify_existing(dest, Path(tmp), name, staged=stage)
        else:
            prepare_assets(stage, Path(tmp), name)
            (stage / RECEIPT).write_bytes(receipt(stage))
            stage.rename(dest)
        link = Path(tmp) / "current"
        link.symlink_to(dest.relative_to(root))
        link.replace(current)
        print(f"Verified Roblox {name} ({code}) at {dest}.")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    actions = parser.add_subparsers(dest="action", required=True)
    for cmd in ("sync", "import"):
        action = actions.add_parser(cmd)
        action.add_argument("--root", required=True, type=Path)
        if cmd == "import":
            action.add_argument("base", type=Path)
            action.add_argument("split", type=Path, nargs="?")
    args = parser.parse_args()
    files = [] if args.action == "sync" else [p for p in (args.base, args.split) if p]
    try:
        install(args.root.absolute(), files)
    except urllib.error.HTTPError as exc:
        exc.close()
        sys.exit(f"APKPure returned HTTP {exc.code}. Try later or import an official APK.")
    except (OSError, Error, ValueError, zipfile.BadZipFile, subprocess.TimeoutExpired,
            http.client.HTTPException) as exc:
        sys.exit(f"Stain package update failed: {exc}")


if __name__ == "__main__":
    import signal

    # A desktop launcher can inherit an ignored SIGINT. On cancellation,
    # unwind the temporary download directory before exiting.
    def cancelled(signum, _frame):
        raise SystemExit(128 + signum)

    signal.signal(signal.SIGTERM, cancelled)
    main()
