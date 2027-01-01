#!/usr/bin/env python3
"""Fetch or import a Roblox Android build. No login, client data or runtime hooks."""

import contextlib
import errno
import fcntl
from functools import cache
import os
from pathlib import Path
import re
import shutil
import stat
import sys
import tempfile
import time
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
MAX_LISTING = 4 * 1024**2
MAX_APK = 512 * 1024**2


class Error(Exception):
    category = "package"


class MirrorError(Error):
    category = "mirror"


class InterruptedDownload(Error):
    category = "network"


class VerificationError(Error):
    category = "verification"


class MissingTools(Error):
    category = "missing-tools"


class StorageError(Error):
    category = "disk"


class InstallBusy(Error):
    category = "busy"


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
    import urllib.parse

    parts = urllib.parse.urlsplit(url)
    if parts.scheme != "https" or parts.netloc not in HOSTS:
        raise MirrorError("APKPure returned an unexpected download location. Import an APK instead.")


@contextlib.contextmanager
def fetch(url, headers=None):
    # Local imports never need the HTTP or TLS stack.
    import urllib.request

    class Redirects(urllib.request.HTTPRedirectHandler):
        def redirect_request(self, req, fp, code, msg, headers, newurl):
            check_url(newurl)
            return super().redirect_request(req, fp, code, msg, headers, newurl)

    check_url(url)
    req = urllib.request.Request(url, headers={"User-Agent": f"Stain/0.7.0 (Linux; {HOST_MACHINE})", **(headers or {})})
    # A stalled update check also holds up launches of an installed build.
    # Allow slower reads on the large APK itself.
    listing = url == INDEX
    with urllib.request.build_opener(Redirects()).open(req, timeout=5 if listing else 45) as response:
        if response.status != 200 or response.headers.get_content_type() == "text/html":
            raise MirrorError("APKPure did not provide a download. Import an APK instead.")
        if response.length is not None and response.length > (MAX_LISTING if listing else MAX_APK):
            raise MirrorError("APKPure download exceeds its size limit. Import an official APK instead.")
        yield response
        # Bounded HTTPResponse.read(size) can return EOF with bytes outstanding.
        # A partial listing may still contain a complete, older release record.
        if response.length:
            raise InterruptedDownload("Incomplete APKPure response. Try again or import an official APK.")


def listing_fields(data, field, *path):
    """Walk only the requested protobuf path. Skip unrelated scalar fields."""
    pos = 0

    def varint():
        nonlocal pos
        value = 0
        for shift in range(0, 70, 7):
            if pos >= len(data):
                break
            byte = data[pos]
            pos += 1
            value |= (byte & 127) << shift
            if byte < 128 and value < 1 << 64:
                return value
        raise MirrorError("Malformed APKPure listing. Try again or import an official APK.")

    while pos < len(data):
        number, wire = divmod(varint(), 8)
        if not 0 < number < 1 << 29 or wire not in (0, 1, 2, 5):
            raise MirrorError("Malformed APKPure listing. Try again or import an official APK.")
        if wire == 0:
            varint()
            continue
        length = varint() if wire == 2 else (8 if wire == 1 else 4)
        end = pos + length
        if end > len(data):
            raise MirrorError("Truncated APKPure listing. Try again or import an official APK.")
        if number == field and wire == 2:
            if path:
                yield from listing_fields(data[pos:end], *path)
            else:
                yield data[pos:end]
        pos = end


def single(data, *path):
    items = listing_fields(data, *path)
    first = next(items, b"")
    if next(items, None) is not None:
        raise MirrorError("Ambiguous APKPure listing. Try again or import an official APK.")
    return first


def latest(data):
    records = {}
    for row in listing_fields(data, 1, 7, 2):
        if single(row, 1) != b"version_list":
            continue
        app = single(row, 3, 2)
        if single(app, 4) != PACKAGE.encode():
            continue
        code, name = single(app, 5), single(app, 6)
        if not re.fullmatch(rb'[1-9][0-9]{0,9}', code) or not re.fullmatch(rb'[0-9.]{1,48}', name):
            raise MirrorError("Invalid APKPure version. Try again or import an official APK.")
        records.setdefault(int(code), []).append((name.decode(), app))
    if not records:
        raise MirrorError(f"No {ABI} versions found in APKPure's response. Use import.")
    code = max(records)
    names = {name for name, _ in records[code]}
    # Separate records can advertise XAPK and APK for one build. Field 10
    # starts with ASCII 'R', so use field 9's length, never a printable suffix.
    urls = {url for _, app in records[code] for url in listing_fields(app, 24, 9)
            if re.fullmatch(rb'https://download\.pureapk\.com/b/APK/[!-~]+', url)}
    if len(names) != 1 or len(urls) != 1:
        raise MirrorError(f"The newest listing lacks a single {ABI} APK. Import a base and split.")
    return code, names.pop(), urls.pop().decode()


def dropped_connection(reason):
    import http.client
    import ssl

    # TLS EOF is an interrupted stream. Certificate and protocol failures stay final.
    if isinstance(reason, ssl.SSLError):
        return isinstance(reason, ssl.SSLEOFError)
    return (isinstance(reason, (TimeoutError, ConnectionError, InterruptedDownload, http.client.IncompleteRead))
            or isinstance(reason, OSError) and reason.errno == errno.ENETRESET)


def retry_delay(exc, attempt):
    """Bound the wait. Respect longer server cooldowns by leaving retry to the user."""
    import socket
    import urllib.error

    delay = 1 << attempt
    if isinstance(exc, urllib.error.HTTPError):
        exc.close()
        if exc.code not in (408, 429, 500, 502, 503, 504):
            return None
        after = (exc.headers or {}).get("Retry-After")
        if after is not None:
            if not re.fullmatch(r"[0-9]{1,2}", after) or int(after) > 5:
                return None
            delay = max(delay, int(after))
        return delay
    reason = exc.reason if isinstance(exc, urllib.error.URLError) else exc
    if dropped_connection(reason):
        return delay
    if isinstance(reason, socket.gaierror) and reason.errno == socket.EAI_AGAIN:
        return delay
    return None


def retry_download(operation):
    import http.client

    for attempt in range(3):
        try:
            return operation()
        except (OSError, InterruptedDownload, http.client.HTTPException) as exc:
            delay = retry_delay(exc, attempt)
            if delay is None or attempt == 2:
                raise
            print(f"Download interrupted. Retrying in {delay}s…", flush=True)
            time.sleep(delay)


def download_apk(url, destination):
    # Each attempt owns its own partial file. Nothing is installed until
    # the complete response, package identity, and APK signature all pass.
    def attempt():
        with tempfile.TemporaryDirectory(dir=destination.parent) as scratch:
            partial = Path(scratch) / destination.name
            with fetch(url) as response:
                transfer(response, partial)
            partial.rename(destination)
    retry_download(attempt)


def transfer(source, destination, limit=MAX_APK, *, local=False):
    if local and os.fstat(source.fileno()).st_size > limit:
        raise Error(f"{destination.name} exceeds its size limit.")
    with destination.open("xb") as out:
        if local and hasattr(os, "copy_file_range"):
            # A short or unsupported copy leaves the rest to the normal loop.
            try:
                limit -= os.copy_file_range(source.fileno(), out.fileno(), limit)
            except OSError as exc:
                if exc.errno not in (errno.EXDEV, errno.EINVAL, errno.ENOSYS, errno.EOPNOTSUPP, errno.EPERM):
                    raise
        while block := source.read(1024 * 1024):
            limit -= len(block)
            if limit < 0:
                raise Error(f"{destination.name} exceeds its size limit.")
            out.write(block)
        # A 200 response can close immediately even without a Content-Length.
        if not out.tell() and hasattr(source, "length"):
            raise InterruptedDownload("Incomplete APKPure response. Try again or import an official APK.")
        if not out.tell():
            raise Error(f"{destination.name} is empty.")


def sdk_tool(name):
    sdk = Path(os.getenv("ANDROID_HOME") or os.getenv("ANDROID_SDK_ROOT") or Path.home() / "Android/Sdk")
    versions = sorted((sdk / "build-tools").glob("*"), reverse=True)
    exe = next((d / name for d in versions if os.access(d / name, os.X_OK)), None) or shutil.which(name)
    if not exe:
        raise MissingTools(f"Install Android SDK Build Tools and set ANDROID_HOME to find {name}.")
    return exe


def sdk_environment():
    env = dict(os.environ, LC_ALL="C.UTF-8")
    jdk = Path(os.getenv("JAVA_HOME") or Path.home() / ".local/share/mise/installs/java/17")
    if (jdk / "bin/java").is_file():
        env["PATH"] = f"{jdk}/bin:{env.get('PATH', '')}"
    return env


def require_verifier():
    # Native installs depend on the SDK. Discover missing prerequisites
    # before fetching a large APK, without disturbing already verified builds.
    if not VERIFIER.is_dir():
        sdk_tool("aapt")
        sdk_tool("apksigner")
        if not shutil.which("java", path=sdk_environment().get("PATH")):
            raise MissingTools("Install Java 17+ and set JAVA_HOME or PATH to find it.")


def android_tool(name, *args):
    import subprocess

    result = subprocess.run([sdk_tool(name), *args], env=sdk_environment(), capture_output=True, text=True,
                            errors="replace", timeout=90)
    if result.returncode:
        detail = (result.stderr or result.stdout).strip().splitlines()
        raise VerificationError(f"{name} failed. Check the APK and Java 17+. {detail[0][:200] if detail else ''}")
    return result.stdout


def sdk_identity(apk):
    report = android_tool("apksigner", "verify", "--verbose", "--print-certs", apk)
    # Build Tools print either 'Signer #1' or a per-platform V3.x signer.
    digests = frozenset(re.findall(
        r"^(?:Signer #\d+|V[\d.]+ Signer: \([^\n]*?\)) certificate SHA-256 digest: ([\da-f]{64})$",
        report, re.M))
    if (not digests or not digests <= SIGNERS or not re.search(r"^Number of signers: 1$", report, re.M)
            or not re.search(r"^Verified using v[23] .*: true$", report, re.M)):
        raise VerificationError(f"{apk.name} lacks a trusted Roblox signature. Use an unmodified official build.")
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
        except OSError:
            continue

        with scratch as runtime:
            try:
                with lzma.open(archive) as stream, tarfile.open(fileobj=stream, mode="r:") as image:
                    image.extractall(runtime, filter="data")
                    # tar ends before the XZ footer. Check the entire stream before exec.
                    while stream.read(65536):
                        pass
            except OSError as exc:
                if exc.errno in (errno.ENOSPC, errno.EDQUOT):
                    continue
                raise
            except (EOFError, lzma.LZMAError, tarfile.TarError) as exc:
                raise VerificationError("Stain's packaged Java runtime is damaged. Reinstall Stain.") from exc
            yield Path(runtime)
            return
    raise StorageError("Stain needs executable temporary space for APK verification.")


def bundled_identity(apk, runtime=None):
    import subprocess

    # The release bundles supply a private Java runtime and Android apksig.
    # Never resolve a verifier from the game's data directory or PATH.
    env = dict(os.environ, LC_ALL="C.UTF-8")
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
        raise VerificationError(f"{apk.name} failed Android APK verification. Use an unmodified official build.")
    pins, package, code, name, split = lines
    fields = {"name": package, "versionCode": code, "versionName": name}
    if split:
        fields["split"] = split
    return frozenset(pins.split(",")), fields


def verify(apk, split=False, *, runtime=None):
    digests, fields = bundled_identity(apk, runtime) if VERIFIER.is_dir() else sdk_identity(apk)
    if not digests or not digests <= SIGNERS:
        raise VerificationError(f"{apk.name} lacks a trusted Roblox signature. Use an unmodified official build.")
    code, name = fields.get("versionCode", ""), fields.get("versionName", "")
    # Bundle-generated splits can omit the display name. The numeric code is mandatory.
    if fields.get("name") != PACKAGE or not re.fullmatch(r"[1-9]\d{0,9}", code) or not (name or split):
        raise Error(f"{apk.name} is not a versioned {PACKAGE} APK.")
    if fields.get("split") != (SPLIT_ID if split else None):
        raise Error(f"{apk.name} is the wrong split. Supply the base first, then {SPLIT_ID}.")
    return int(code), name, digests


@contextlib.contextmanager
def verified_build(directory):
    """Authenticate both APKs and keep the base open for the engine and asset passes."""
    # Unpack once even when the base and the ABI split need separate checks.
    with verification_runtime() as runtime:
        code, name, keys = verify(directory / BASE, runtime=runtime)
        split = directory / SPLIT
        if not split.is_symlink():
            scode, sname, skeys = verify(split, True, runtime=runtime)
            if scode != code or (sname and sname != name) or skeys != keys:
                raise VerificationError("Base and split must share the same version and signing certificates.")
        elif split.readlink() != Path(BASE):
            raise Error(f"Unexpected split link in {directory}.")
    with zipfile.ZipFile(directory / BASE) as archive:
        if not any(info.filename.startswith("assets/") for info in archive.infolist()):
            raise Error("The base APK has no Roblox assets.")
        yield code, name, archive


def engine(directory, base, *, check_only=False, destination=None):
    # Only the engine needs to exist outside the signed APK for the linker.
    split = directory / SPLIT
    if split.is_symlink():
        if split.readlink() != Path(BASE):
            raise Error(f"Unexpected split link in {directory}.")
        source = contextlib.nullcontext(base)
    else:
        source = zipfile.ZipFile(split)
    with source as apk:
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
                import hashlib

                if hashlib.file_digest(src, "sha256").digest() != digest(directory / ENGINE):
                    raise Error(f"{directory / ENGINE} does not match the signed APK. Refusing to certify it.")
            else:
                transfer(src, (destination or directory) / ENGINE, entries[0].file_size)


def digest(path):
    import hashlib

    with path.open("rb") as src:
        return hashlib.file_digest(src, "sha256").digest()


def receipt(directory, names=(BASE, ENGINE)):
    """The runtime's two stat records. These are a change detector, not proof of origin."""
    rows = []
    for name in names:
        info = (directory / name).lstat()
        if not stat.S_ISREG(info.st_mode):
            raise Error(f"Expected a regular file at {directory / name}.")
        rows.append(f"{name} {info.st_size} {info.st_mtime_ns} {info.st_ino}\n")
    return "".join(rows).encode("ascii")


def regular_file(path, size):
    try:
        info = path.lstat()
    except FileNotFoundError:
        return False
    return stat.S_ISREG(info.st_mode) and info.st_size == size


def certify_existing(directory, workspace, version, *, staged=None, archive=None):
    """Check or repair an installed build. Return False if we need fresh APKs."""
    if directory.is_symlink() or not directory.is_dir():
        raise Error(f"Expected a local build directory at {directory}.")
    missing = [name for name in (BASE, SPLIT, ENGINE) if not os.path.lexists(directory / name)]
    split = directory / SPLIT
    if split.is_symlink():
        if split.readlink() != Path(BASE) or (staged is not None and not (staged / SPLIT).is_symlink()):
            raise Error(f"Unexpected split link in {directory}.")
    elif SPLIT not in missing and not split.is_file():
        raise Error(f"Expected a local split APK or link to {BASE} in {directory}.")
    names = tuple(name for name in (BASE, ENGINE) if name not in missing)
    before = receipt(directory, names)
    dest = directory / RECEIPT
    if staged is None:
        if BASE in missing or SPLIT in missing:
            return False
        certified = not missing and regular_file(dest, len(before)) and dest.read_bytes() == before
        # A mirror label can trigger a recheck, but only write the signed name.
        if certified and assets_ready(directory, version):
            return True

    tmp = workspace()
    if staged is None:
        print(f"Rechecking installed build {directory.name} against its signed APKs…", flush=True)
        if missing:
            original = split.stat()
        with verified_build(directory) as (code, version, base):
            if str(code) != directory.name:
                raise Error(f"Signed APK version {code} does not match {directory}.")
            if missing:
                engine(directory, base, destination=tmp)
                current = split.stat()
                if not os.path.samestat(original, current) or original.st_mtime_ns != current.st_mtime_ns:
                    raise Error(f"{split} changed during verification. Try again.")
            elif not certified:
                engine(directory, base, check_only=True)
            prepare_assets(directory, tmp, version, base)
    else:
        # Verify every surviving file against the authenticated staged build
        # before restoring even one missing file.
        if SPLIT not in missing and not split.is_symlink():
            names += (SPLIT,)
        if any(digest(staged / name) != digest(directory / name) for name in names):
            raise Error(f"Different files already exist in {directory}. Keeping current.")
        prepare_assets(directory, tmp, version, archive)
    source = staged or tmp
    if BASE in missing:
        before = receipt(source, (BASE,)) + before
    if ENGINE in missing:
        before += receipt(source, (ENGINE,))
    # Links preserve the recorded inodes and never overwrite a file that
    # appeared while the verifier was running.
    for name in missing:
        if name == SPLIT and (source / name).is_symlink():
            split.symlink_to(BASE)
        else:
            (directory / name).hardlink_to(source / name)
    if receipt(directory) != before:
        raise Error(f"Files in {directory} changed during verification. Try again.")
    pending = tmp / RECEIPT
    pending.write_bytes(before)
    pending.replace(dest)
    return True


def latest_release():
    print(f"Checking APKPure for an {ABI} Roblox build…", flush=True)
    return retry_download(read_listing)


def read_listing():
    # Target ABI and Android API level only. No per-device or account identifiers.
    with fetch(INDEX, {"x-abis": ABI, "x-sv": "36"}) as response:
        data = response.read(MAX_LISTING + 1)
        if not data:
            raise InterruptedDownload("Empty APKPure response. Try again or import an official APK.")
        if len(data) > MAX_LISTING:
            raise MirrorError("Oversized APKPure version listing. Use import.")
    return latest(data)


def asset_layout(archive):
    """Directory parents first, compressed entries in the APK's central-directory order."""
    folders = {"", "content", "android", "ExtraContent"}
    compressed = []
    total = 0
    for info in archive.infolist():
        path = info.filename
        if not path.startswith("assets/") or info.is_dir():
            continue
        # Check every component, including the leaf, without building a list
        # of parts for each entry. The assets/ prefix supplies the first slash.
        if "//" in path or "/./" in path or "/../" in path or path.endswith(("/.", "/..")):
            raise Error("Invalid asset path.")
        # A known folder already has all its ancestors in the set.
        folder = path.removeprefix("assets/").rpartition("/")[0]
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


def asset_directories(directory, folders, *, create=False):
    # Visit parents first. A single lstat checks both type and symlink status.
    resources = directory / "resources"
    for folder in folders:
        target = resources / folder
        try:
            if not stat.S_ISDIR(target.lstat().st_mode):
                return False
        except FileNotFoundError:
            if not create:
                return False
            target.mkdir()
    return True


def assets_ready(directory, version):
    meta = directory / "version.txt"
    expected = (version + "\n").encode("utf-8")
    if not regular_file(meta, len(expected)) or meta.read_bytes() != expected:
        return False
    with zipfile.ZipFile(directory / BASE) as archive:
        folders, compressed = asset_layout(archive)
    if not asset_directories(directory, folders):
        return False
    cache = directory / "deflated.bin"
    if not regular_file(cache, sum(info.file_size for info in compressed)):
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


def prepare_assets(directory, tmp, version, archive):
    """Build the small DEFLATE sidecar. Stored assets stay inside the original APK."""
    cache = tmp / "deflated.bin"
    with cache.open("xb") as out:
        folders, compressed = asset_layout(archive)
        for info in compressed:
            with archive.open(info) as src:
                shutil.copyfileobj(src, out, 1 << 20)
    if not asset_directories(directory, folders, create=True):
        raise Error("Invalid asset directory.")
    cache.replace(directory / "deflated.bin")
    meta = tmp / "version.txt"
    meta.write_text(version + "\n", encoding="utf-8")
    meta.replace(directory / "version.txt")


def install(root, files):
    root.mkdir(parents=True, exist_ok=True, mode=0o700)
    with (root / ".update.lock").open("a") as lock, contextlib.ExitStack() as stack:
        try:
            fcntl.flock(lock, fcntl.LOCK_EX | fcntl.LOCK_NB)
        except BlockingIOError:
            raise InstallBusy("Another install is running. Wait for it to finish and retry.") from None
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

        # Allocate at most one private workspace, and none on a cache hit.
        @cache
        def workspace():
            return Path(stack.enter_context(tempfile.TemporaryDirectory(dir=root)))

        expected = None
        if files:
            for src in files:
                if not src.is_file():
                    raise Error(f"Expected an APK file at {src}.")
            if len(files) == 2 and files[0].samefile(files[1]):
                files = files[:1]
        else:
            offered, label, url = latest_release()
            if offered < active:
                raise MirrorError(f"Mirror offers {offered}, older than installed build {active}. Keeping current.")
            # A dangling current link still sets the version floor. Re-fetch
            # missing APKs, never overwrite a conflicting build.
            live = root / "builds" / str(active)
            if offered == active and os.path.lexists(live) and certify_existing(live, workspace, label):
                print(f"Already using the newest listed {ABI} build ({active}).")
                return
            expected = offered, label

        require_verifier()
        tmp = workspace()
        stage = tmp / "build"
        stage.mkdir()
        if files:
            for src, dst in zip(files, (BASE, SPLIT)):
                with src.open("rb") as stream:
                    transfer(stream, stage / dst, local=True)
        else:
            print(f"Downloading Roblox {label} ({offered}) from APKPure…", flush=True)
            download_apk(url, stage / BASE)

        if len(files) != 2 or (
            (stage / BASE).stat().st_size == (stage / SPLIT).stat().st_size
            and digest(stage / BASE) == digest(stage / SPLIT)
        ):
            # A universal APK serves both roles. Keep its signed bytes intact.
            (stage / SPLIT).unlink(missing_ok=True)
            (stage / SPLIT).symlink_to(BASE)
        code, name, archive = stack.enter_context(verified_build(stage))
        if expected and (code, name) != expected:
            raise VerificationError("Signed APK does not match the mirror listing. Keeping current.")
        if code < active:
            raise Error(f"Refusing downgrade from {active} to {code}.")
        engine(stage, archive)
        dest = root / "builds" / str(code)
        dest.parent.mkdir(exist_ok=True)
        if dest.exists() or dest.is_symlink():
            certify_existing(dest, workspace, name, staged=stage, archive=archive)
        else:
            prepare_assets(stage, tmp, name, archive)
            (stage / RECEIPT).write_bytes(receipt(stage))
            stage.rename(dest)
        link = tmp / "current"
        link.symlink_to(dest.relative_to(root))
        link.replace(current)
        print(f"Verified Roblox {name} ({code}) at {dest}.")


def failure(exc):
    if isinstance(exc, Error):
        return exc.category, str(exc)
    import http.client
    import socket
    import ssl
    import subprocess
    import urllib.error

    if isinstance(exc, urllib.error.HTTPError):
        exc.close()
        return "mirror", f"APKPure returned HTTP {exc.code}. Try later or import an official APK."
    reason = exc.reason if isinstance(exc, urllib.error.URLError) else exc
    if isinstance(reason, ssl.SSLError) and not dropped_connection(reason):
        return "tls", "TLS connection failed. Check your clock and trusted CA certificates."
    if (isinstance(exc, (urllib.error.URLError, socket.gaierror, http.client.HTTPException))
            or dropped_connection(reason)
            or isinstance(exc, OSError) and exc.errno in (errno.ENETDOWN, errno.ENETUNREACH, errno.EHOSTUNREACH)):
        return "network", "Could not complete the APKPure download. Check your connection and retry."
    if isinstance(exc, (subprocess.TimeoutExpired, zipfile.BadZipFile)):
        return "verification", "Could not verify the Android package. Use an unmodified official APK."
    if isinstance(exc, OSError) and exc.errno in (errno.ENOSPC, errno.EDQUOT, errno.EROFS, errno.EACCES,
                                                 errno.EPERM, errno.EIO, errno.ENOENT, errno.EFBIG):
        return "disk", str(exc)
    return "unknown", str(exc)


def arguments():
    # The launcher supplies an absolute root and separates positional paths
    # with "--". Keep argparse's help and diagnostics for other invocations.
    args = sys.argv[1:]
    if len(args) >= 3 and args[1] == "--root" and args[2].startswith("/"):
        if args[0] == "sync" and len(args) == 3:
            return Path(args[2]), []
        if args[0] == "import" and len(args) in (5, 6) and args[3] == "--":
            return Path(args[2]), [Path(p) for p in args[4:]]

    import argparse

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
    return args.root, files


def install_errors():
    # Resolve the exception classes only on failure. A verified cache hit
    # never starts a verifier, and a local import never fetches a listing.
    import http.client
    import subprocess

    return OSError, Error, ValueError, zipfile.BadZipFile, subprocess.TimeoutExpired, http.client.HTTPException


def main():
    root, files = arguments()
    try:
        install(root.absolute(), files)
    except install_errors() as exc:
        category, detail = failure(exc)
        print(f"Stain package update failed: {detail}", file=sys.stderr)
        print(f"STAIN_INSTALL_ERROR={category}", file=sys.stderr)
        raise SystemExit(1) from None


if __name__ == "__main__":
    import signal

    # A desktop launcher can inherit an ignored SIGINT. On cancellation,
    # unwind the temporary download directory before exiting.
    def cancelled(signum, _frame):
        raise SystemExit(128 + signum)

    signal.signal(signal.SIGTERM, cancelled)
    main()
