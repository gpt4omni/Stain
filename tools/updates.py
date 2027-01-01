#!/usr/bin/python3
"""Stain user updates. No Roblox data or account is needed to check a release."""

import base64
from contextlib import ExitStack, suppress
import fcntl
import hashlib
import http.client
import json
import os
from pathlib import Path
import re
import shutil
import stat
import subprocess
import sys
import tempfile
import time
import urllib.error
import urllib.request
from urllib.parse import urlsplit


VERSION = "0.7.0"
ARM_BUILD = 1
APP_ID = "io.github.gpt4omni.Stain"
APP_DIR = Path(__file__).resolve().parent
RELEASES = "https://github.com/gpt4omni/Stain/releases"
MANIFEST = "Stain-updates.json"
METADATA = (MANIFEST, MANIFEST + ".sig")
# The release verification key travels with the installed application.
# A downloaded release cannot choose its own key or download origin.
PUBLIC_KEY = base64.b64decode(
    "mDMEazbmFxYJKwYBBAHaRw8BAQdAuub/cDAQwtVtFsB33fEH/obeOEA/PrKaM0dzoiCoE660JlN0YWluIHJlbGVhc2U"
    "gc2lnbmluZyAoZ3B0NG9tbmkvU3RhaW4piJAEExYKADgWIQSgiILnxHCUoeYYLYT59vkViR+IyAUCazbmFwIbAwULCQ"
    "gHAgYVCgkICwIEFgIDAQIeAQIXgAAKCRD59vkViR+IyF37AQCEEVXFfplK3H9zx7tg4vGjv0QHpoWRxWj8tkMbCBVCq"
    "gD/cEIsRSIo2pJGbfNPlQRICFWh4F8a5UIEREwUZmWTUgo="
)
MAX_DOWNLOAD = 128 * 1024 * 1024
DAY = 86400


class UpdateError(Exception):
    pass


def version_tuple(text):
    if not isinstance(text, str) or not re.fullmatch(r"(?:0|[1-9][0-9]{0,5})(?:\.(?:0|[1-9][0-9]{0,5})){2}", text):
        raise UpdateError("Invalid release version.")
    return tuple(map(int, text.split(".")))


def approved(url):
    parsed = urlsplit(url)
    return (parsed.scheme == "https" and parsed.netloc in
            ("github.com", "objects.githubusercontent.com", "release-assets.githubusercontent.com"))


class ReleaseRedirect(urllib.request.HTTPRedirectHandler):
    def redirect_request(self, req, fp, code, msg, headers, newurl):
        if not approved(newurl):
            raise UpdateError("Unexpected release download location.")
        return super().redirect_request(req, fp, code, msg, headers, newurl)


def download(url, dest, limit, *, size=None, sha256=None):
    if not approved(url):
        raise UpdateError("Unexpected release download location.")
    request = urllib.request.Request(url, headers={"User-Agent": f"Stain/{VERSION} (Linux)"})
    deadline = time.monotonic() + (90 if size else 15)
    with urllib.request.build_opener(ReleaseRedirect()).open(request, timeout=8) as response:
        if response.status != 200 or not approved(response.url):
            raise UpdateError("Could not retrieve the release.")
        _copy_release(response, dest, limit, deadline, size, sha256)


def _copy_release(source, dest, limit, deadline, size=None, sha256=None):
    digest = hashlib.sha256()
    count = 0
    with dest.open("xb") as target:
        while True:
            if time.monotonic() > deadline:
                raise TimeoutError
            block = source.read1(min(256 * 1024, limit - count + 1))
            if not block:
                break
            count += len(block)
            if count > limit:
                raise UpdateError("Unexpected release download size.")
            digest.update(block)
            target.write(block)
        if size is not None:
            target.flush()
            os.fsync(target.fileno())
    if not count or (size is not None and count != size):
        raise UpdateError("The release download is incomplete.")
    if sha256 is not None and digest.hexdigest() != sha256:
        raise UpdateError("The download does not match the signed release.")


def verify(directory):
    verifier = next((p for p in ("/usr/bin/gpgv", "/usr/bin/gpgv2") if os.access(p, os.X_OK)), None)
    if not verifier:
        raise UpdateError("Install GnuPG with gpgv to verify Stain updates.")
    key = directory / "release.gpg"
    key.write_bytes(PUBLIC_KEY)
    result = subprocess.run(
        [verifier, "--homedir", directory, "--keyring", key, directory / (MANIFEST + ".sig"),
         directory / MANIFEST],
        stdin=subprocess.DEVNULL, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL, timeout=10,
        env={"LANG": "C", "PATH": "/usr/bin:/bin"})
    if result.returncode:
        raise UpdateError("Stain could not verify the release signature.")


def select_release(manifest, kind, machine):
    if (not isinstance(manifest, dict) or manifest.get("product") != APP_ID
            or type(manifest.get("schema")) is not int or manifest["schema"] != 1):
        raise UpdateError("Unexpected update format.")
    version = manifest.get("version")
    available = version_tuple(version)
    current = version_tuple(VERSION)
    tag = "v" + version
    if machine == "aarch64" and kind == "image":
        build = manifest.get("arm_build")
        if type(build) is not int or not 1 <= build <= 999999:
            raise UpdateError("Invalid ARM64 update.")
        tag += f"-arm64.{build}"
        available += (build,)
        current += (ARM_BUILD,)
    elif machine != "x86_64" or kind not in ("image", "native"):
        raise UpdateError("No automatic update for this installation.")
    if available <= current:
        return None
    suffix = ".AppImage" if kind == "image" else "-native.tar.gz"
    filename = f"Stain-{version}-{machine}{suffix}"
    assets = manifest.get("assets")
    entry = assets.get(filename) if isinstance(assets, dict) else None
    if not isinstance(entry, dict):
        raise UpdateError("No matching package is available yet.")
    size, digest = entry.get("size"), entry.get("sha256")
    if (type(size) is not int or not 0 < size <= MAX_DOWNLOAD or not isinstance(digest, str)
            or not re.fullmatch(r"[a-f0-9]{64}", digest)):
        raise UpdateError("Invalid release details.")
    return tag, filename, size, digest


def _select(directory, kind, machine):
    verify(directory)
    return select_release(json.loads((directory / MANIFEST).read_bytes()), kind, machine)


def latest(kind, machine, snapshot=None):
    with tempfile.TemporaryDirectory(prefix="stain-release-") as temp:
        directory = Path(temp)
        for filename in METADATA:
            download(f"{RELEASES}/latest/download/{filename}", directory / filename, 16384)
        result = _select(directory, kind, machine)
        if result and snapshot is not None:
            snapshot.update({name: (directory / name).read_bytes() for name in METADATA})
        return result


def _defer(pending, snapshot, payload):
    # A fast Open can put the game in front of a background download. Keep
    # its signed metadata and bytes together and exit instead of polling the
    # player or holding a helper process open throughout the game.
    with tempfile.TemporaryDirectory(dir=pending.parent) as temp:
        folder = Path(temp)
        for name in METADATA:
            (folder / name).write_bytes(snapshot[name])
        shutil.move(payload, folder / "payload")
        if pending.is_dir() and not pending.is_symlink():
            # A previous update may have left an unrelated file in this
            # directory. Publish the payload last, under the updater lock.
            for name in (*METADATA, "payload"):
                (folder / name).replace(pending / name)
        else:
            folder.rename(pending)


def _discard(pending):
    # A leftover file must not turn a successful installation into an
    # apparent failure. Remove only the three files Stain put here.
    if pending.is_symlink() or not pending.is_dir():
        return
    with suppress(OSError):
        for name in (*METADATA, "payload"):
            (pending / name).unlink(missing_ok=True)
        pending.rmdir()


def _resume(pending, stage, kind, machine):
    # Treat the cache as untrusted. Verify an isolated copy again with the
    # running install's key, version rules and architecture before applying.
    if pending.is_symlink() or not pending.is_dir():
        return None
    try:
        deadline = time.monotonic() + 30
        with tempfile.TemporaryDirectory(dir=stage) as temp:
            directory = Path(temp)
            for name in (*METADATA, "payload"):
                if not stat.S_ISREG((pending / name).lstat().st_mode):
                    raise UpdateError("Invalid pending update.")
            for name in METADATA:
                with (pending / name).open("rb") as source:
                    _copy_release(source, directory / name, 16384, deadline)
            release = _select(directory, kind, machine)
            if release:
                _, filename, size, digest = release
                with (pending / "payload").open("rb") as source:
                    _copy_release(source, directory / filename, size, deadline, size, digest)
                (directory / filename).rename(stage / filename)
                return release
    except (UpdateError, OSError, ValueError, subprocess.SubprocessError):
        pass
    _discard(pending)
    return None


def _native_unpack(verified, stage, installer):
    import gzip
    import io
    import tarfile
    import zlib

    # Limit expansion before parsing even the first tar header. Reading through
    # EOF also checks gzip's trailer, which a tar reader alone can leave unread.
    limit = installer["MAX_NATIVE_TAR"]
    remaining = set(installer["NATIVE_FILES"])
    try:
        with gzip.open(verified, "rb") as compressed:
            raw = compressed.read(limit + 1)
        if len(raw) > limit:
            raise ValueError("Native update archive exceeds its size limit.")
        with tarfile.open(fileobj=io.BytesIO(raw), mode="r:") as archive:
            for entry in archive:
                if (entry.name not in remaining or entry.type != tarfile.REGTYPE or entry.sparse is not None
                        or entry.pax_headers or not 0 < entry.size <= limit):
                    raise ValueError("Unexpected file in the native update.")
                remaining.remove(entry.name)
                path = stage / entry.name
                path.parent.mkdir(exist_ok=True)
                # Never extract archive links, permissions or ownership.
                with archive.extractfile(entry) as source, path.open("xb") as target:
                    shutil.copyfileobj(source, target)
            tail = memoryview(raw)[archive.offset:]
            if remaining or len(tail) < 2 * tarfile.BLOCKSIZE or any(tail):
                raise ValueError("Incomplete or invalid native update.")
    except (gzip.BadGzipFile, EOFError, zlib.error, tarfile.TarError) as error:
        raise ValueError("Damaged native update archive.") from error


def install_native(app_dir: Path, verified: Path):
    """Apply an authenticated native release using the already installed copy of bin/install."""
    import runpy

    prefix = Path.home() / ".local"
    data = Path(os.getenv("XDG_DATA_HOME") or prefix / "share")
    if (os.uname().machine != "x86_64" or os.uname().sysname != "Linux" or not prefix.is_absolute()
            or not data.is_absolute() or app_dir != prefix / "lib/stain"):
        raise ValueError("Native updates require an x86-64 user installation of Stain.")
    release = re.fullmatch(r"Stain-([0-9]+\.[0-9]+\.[0-9]+)-x86_64-native\.tar\.gz", verified.name)
    if not release or verified.is_symlink() or not verified.is_file():
        raise ValueError("Expected a native Stain release archive.")
    version = release[1]
    target = tuple(map(int, version.split(".")))
    if ".".join(map(str, target)) != version or target <= tuple(map(int, VERSION.split("."))):
        raise ValueError("The native update must be newer than the installed release.")

    def matches(path, expected):
        return f'VERSION = "{expected}"' in path.read_text(encoding="utf-8").splitlines()

    # Serialize with bin/install. Check the on-disk version after acquiring
    # its lock, since a different launcher could have upgraded during download.
    lock = os.open(app_dir.parent, os.O_RDONLY | os.O_DIRECTORY)
    try:
        try:
            fcntl.flock(lock, fcntl.LOCK_EX | fcntl.LOCK_NB)
        except BlockingIOError:
            raise ValueError("Another Stain installation is in progress.") from None
        receipt = app_dir / ".stain-install.json"
        if app_dir.is_symlink() or receipt.is_symlink() or not receipt.is_file():
            raise ValueError("Unrecognized native installation.")
        hashes = json.loads(receipt.read_bytes())
        for name in ("updates.py", "installer.py"):
            path = app_dir / name
            if (not isinstance(hashes, dict) or path.is_symlink() or not path.is_file()
                    or hashlib.sha256(path.read_bytes()).hexdigest() != hashes.get(name)):
                raise ValueError("The installed Stain updater is missing or has been edited.")
        if not matches(app_dir / "updates.py", VERSION):
            raise ValueError("Stain has already changed. Reopen the launcher.")
        installer = runpy.run_path(str(app_dir / "installer.py"))
        with tempfile.TemporaryDirectory(dir=app_dir.parent) as scratch:
            stage = Path(scratch)
            _native_unpack(verified, stage, installer)
            if not matches(stage / "build/updates.py", version):
                raise ValueError("Native update version does not match the release.")
            installer["install_files"](prefix, data, root=stage)
    except subprocess.CalledProcessError as error:
        raise ValueError("The desktop shortcuts or native installation could not be updated.") from error
    finally:
        os.close(lock)


# Pin the original inode and metadata before any network requests. A second
# updater which finishes later must not overwrite a newly installed release.
_image_origins = {}
_image_proc = Path("/proc")


def _running_image(root, target):
    if root.name.startswith("appimage_extracted_"):
        # In --appimage-extract-and-run the runtime waits for AppRun. The
        # updater is either that child or a direct child of the GTK launcher.
        parent = _image_proc / str(os.getppid())
        if target.samefile(parent / "exe"):
            return True
        with (parent / "status").open("rb") as status:
            for line in status:
                if line.startswith(b"PPid:"):
                    return target.samefile(_image_proc / str(int(line.split()[1])) / "exe")
        return False
    if not root.name.startswith(".mount_"):
        return False

    invoked = os.getenv("ARGV0", "")
    cwd = Path(os.getenv("OWD", ""))
    if "/" not in invoked:
        invoked = shutil.which(invoked)
    elif not os.path.isabs(invoked):
        invoked = cwd / invoked if cwd.is_absolute() else None
    if not invoked or not target.samefile(invoked):
        return False

    # The pinned type-2 runtime uses the image's basename as the FUSE source.
    # Check the live mount, not an inherited APPIMAGE variable alone.
    def field(path):
        return re.sub(rb"[ \t\n\\]", lambda m: b"\\%03o" % m[0][0], os.fsencode(path))

    mount = field(root)
    with (_image_proc / "self/mountinfo").open("rb") as mounts:
        for row in mounts:
            head, _, tail = row.partition(b" - ")
            fields = head.split()
            if len(fields) >= 6 and fields[4] == mount:
                fs = tail.split()
                return (b"ro" in fields[5].split(b",") and len(fs) >= 2
                        and fs[0].startswith(b"fuse.") and fs[1] == field(target.name))
    return False


def _image_file(fd):
    info = os.fstat(fd)
    if (not stat.S_ISREG(info.st_mode) or info.st_uid != os.geteuid()
            or info.st_nlink != 1 or info.st_mode & 0o7000):
        raise OSError("Expected an owned AppImage with one link.")
    header = os.pread(fd, 20, 0)
    # 64-bit little-endian ELF, type-2 AppImage marker and native architecture.
    machine = {"x86_64": 62, "aarch64": 183, "arm64": 183}.get(os.uname().machine)
    if (len(header) != 20 or header[:7] != b"\x7fELF\x02\x01\x01" or header[8:11] != b"AI\x02"
            or int.from_bytes(header[18:20], "little") != machine):
        raise OSError("Expected a native type-2 AppImage.")
    return info


def _image_stamp(info):
    return info.st_dev, info.st_ino, info.st_ctime_ns, info.st_size, info.st_mode


def image_target(app_dir: Path) -> Path | None:
    """Identify the running portable installation. A standalone AppDir is manual."""
    root = Path(os.getenv("APPDIR", ""))
    target = Path(os.getenv("APPIMAGE", ""))
    try:
        if (os.getenv("FLATPAK_ID") or not root.is_absolute() or not target.is_absolute()
                or app_dir != root / "usr/bin" or app_dir.resolve(strict=True) != app_dir
                or target.resolve(strict=True) != target or not (root / "AppRun").is_file()
                or not (app_dir / "stain").is_file() or not _running_image(root, target)):
            return None
        fd = os.open(target, os.O_RDONLY | os.O_NONBLOCK | os.O_NOFOLLOW | os.O_NOCTTY)
        try:
            info = _image_file(fd)
        finally:
            os.close(fd)
        if not info.st_mode & stat.S_IXUSR:
            return None
        origin = (app_dir, _image_stamp(info))
        return target if _image_origins.setdefault(target, origin) == origin else None
    except (OSError, ValueError, RuntimeError):
        return None


def install_image(target: Path, verified: Path) -> None:
    """Commit a verified download from a private staging directory beside the image."""
    origin = _image_origins.get(target)
    if not origin or verified.parent.parent != target.parent or verified.parent.name in ("", ".."):
        raise OSError("No matching AppImage installation.")
    app_dir, current = origin
    with ExitStack() as stack:
        def opened(path, flags, parent=None):
            fd = os.open(path, flags | os.O_NOFOLLOW, dir_fd=parent)
            stack.callback(os.close, fd)
            return fd

        parent = opened(target.parent, os.O_RDONLY | os.O_DIRECTORY)
        stage = opened(verified.parent.name, os.O_RDONLY | os.O_DIRECTORY, parent)
        folder = os.fstat(stage)
        if folder.st_uid != os.geteuid() or folder.st_mode & 0o077:
            raise OSError("The AppImage staging directory must be private.")
        fd = opened(verified.name, os.O_RDONLY | os.O_NONBLOCK | os.O_NOCTTY, stage)
        _image_file(fd)
        os.fchmod(fd, stat.S_IMODE(current[-1]))
        staged = _image_stamp(os.fstat(fd))
        os.fsync(fd)
        if (image_target(app_dir) != target
                or _image_stamp(os.stat(verified.name, dir_fd=stage, follow_symlinks=False)) != staged
                or _image_stamp(os.stat(target.name, dir_fd=parent, follow_symlinks=False)) != current):
            raise OSError("The AppImage changed during the update.")
        os.replace(verified.name, target.name, src_dir_fd=stage, dst_dir_fd=parent)


def state_root():
    root = Path(os.environ.get("XDG_STATE_HOME") or Path.home() / ".local/state")
    if not root.is_absolute():
        raise UpdateError("Stain needs an absolute state directory.")
    return root / "stain" / "updates"


def daily_due(stamp, now):
    try:
        if stamp.stat().st_size > 16:
            return True
        return not 0 <= now - int(stamp.read_text()) < DAY
    except (ValueError, OSError):
        return True


def player_lock():
    data = Path(os.environ.get("XDG_DATA_HOME") or Path.home() / ".local/share")
    if not data.is_absolute():
        raise UpdateError("Stain needs an absolute data directory.")
    try:
        fd = os.open(data / "stain/player", os.O_RDONLY | os.O_NOFOLLOW | os.O_DIRECTORY)
    except FileNotFoundError:
        return None
    try:
        fcntl.flock(fd, fcntl.LOCK_EX | fcntl.LOCK_NB)
    except OSError:
        os.close(fd)
        raise
    return fd


def run(*, check=False, automatic=False):
    if os.environ.get("FLATPAK_ID") == APP_ID:
        return "managed", "Use the launcher or your software center to update Stain."
    machine = os.uname().machine
    if machine == "arm64":
        machine = "aarch64"
    image = image_target(APP_DIR)
    if image:
        kind = "image"
    elif APP_DIR == Path.home() / ".local/lib/stain" and (APP_DIR / ".stain-install.json").is_file():
        kind = "native"
    else:
        return "managed", "Update this build from its source or download a new package."
    root = state_root()
    root.mkdir(mode=0o700, parents=True, exist_ok=True)
    token = hashlib.sha256(os.fsencode(image or APP_DIR)).hexdigest()[:16]
    stamp = root / f"{token}-{VERSION}-{ARM_BUILD}"
    pending = root / f"{token}-pending"
    now = int(time.time())
    lock = os.open(root, os.O_RDONLY | os.O_NOFOLLOW | os.O_DIRECTORY)
    try:
        fcntl.flock(lock, fcntl.LOCK_EX | fcntl.LOCK_NB)
        if automatic and (root / "disabled").exists():
            return "skipped", ""
        deferred = automatic and not pending.is_symlink() and (pending / "payload").is_file()
        if automatic and not deferred and not daily_due(stamp, now):
            return "skipped", ""
        with ExitStack() as stack:
            def staging():
                return Path(stack.enter_context(tempfile.TemporaryDirectory(dir=image.parent if image else root)))

            snapshot = {}
            stage = staging() if deferred else None
            cached = _resume(pending, stage, kind, machine) if stage else None
            update = cached or (latest(kind, machine, snapshot) if automatic else latest(kind, machine))
            if automatic and (root / "disabled").exists():
                return "skipped", ""
            if update is None:
                _discard(pending)
                with tempfile.TemporaryDirectory(dir=root) as temp:
                    mark = Path(temp) / "checked"
                    mark.write_text(str(now))
                    mark.replace(stamp)
                return "current", f"Stain {VERSION} is up to date."
            tag, filename, size, digest = update
            if check:
                return "available", f"Stain {tag[1:]} is available."
            verified = (stage or staging()) / filename
            if not cached:
                download(f"{RELEASES}/download/{tag}/{filename}", verified, size, size=size, sha256=digest)
            if automatic and (root / "disabled").exists():
                return "skipped", ""
            try:
                fd = player_lock()
            except BlockingIOError:
                if not automatic:
                    raise
                if not cached:
                    _defer(pending, snapshot, verified)
                return "pending", f"Stain {tag[1:]} will install the next time you open the launcher."
            try:
                if image:
                    install_image(image, verified)
                else:
                    install_native(APP_DIR, verified)
            finally:
                if fd is not None:
                    os.close(fd)
            _discard(pending)
        return "updated", f"Stain {tag[1:]} installed. Reopen the launcher to use it."
    finally:
        os.close(lock)


def main(args):
    if args not in ([], ["--check"], ["--auto"], ["--ui"]):
        print("Usage: stain update [--check]", file=sys.stderr)
        return 2
    try:
        state, msg = run(check=args == ["--check"], automatic=args == ["--auto"])
    except BlockingIOError:
        state, msg = "error", "Stain is busy. Close the player and try again."
    except (urllib.error.URLError, http.client.HTTPException, TimeoutError, ConnectionError):
        state, msg = "error", "Couldn’t reach GitHub. Try again later."
    except UpdateError as error:
        state, msg = "error", str(error)
    except (OSError, ValueError, subprocess.SubprocessError, RecursionError):
        state, msg = "error", "Couldn’t install the update. Check the installation and folder permissions."
    if args in (["--auto"], ["--ui"]):
        try:
            print(json.dumps([state, msg]), flush=True)
        except BrokenPipeError:
            # Open can replace the launcher while this helper downloads.
            # It no longer needs a status message after the handoff.
            with open(os.devnull, "w") as sink:
                os.dup2(sink.fileno(), sys.stdout.fileno())
    else:
        print(msg, file=sys.stderr if state == "error" else sys.stdout)
    return int(state == "error")


if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))
