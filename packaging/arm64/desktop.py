"""Register a portable Stain package in the current user's desktop menu."""

from contextlib import ExitStack
import fcntl
import hashlib
import json
import os
from pathlib import Path
import re
import sys
import tempfile


SHARE = Path(__file__).resolve().parents[1] / "share"
DESKTOP = Path("applications/stain.desktop")
THEME = Path("icons/hicolor")
ICON = THEME / "scalable/apps/stain.svg"


def desktop_command(path):
    if not path.is_absolute() or not path.is_file() or not os.access(path, os.X_OK):
        raise ValueError(f"Expected an absolute executable path, got {path}")
    value = str(path)
    if any(c in value for c in "\r\n\t="):
        raise ValueError("Unsupported character in the package path for a desktop entry")
    # Match bin/install. Escape Exec quotes, then the desktop string itself.
    for char in "\\\"$`":
        value = value.replace(char, "\\" + char)
    # GIO checks the executable before expanding %% into a literal percent.
    prefix = "/usr/bin/env -- " if "%" in value else ""
    value = value.replace("\\", "\\\\").replace("%", "%%")
    return f'{prefix}"{value}"'


def publish(data, files):
    # A separate receipt keeps native bin/install shortcuts and local edits safe.
    receipt = data / "stain/.arm64-desktop.json"
    existing = set()
    for target in (*files, receipt):
        if target.is_symlink() or (target.exists() and not target.is_file()):
            raise ValueError(f"Refusing to replace {target}")
        if target.exists():
            existing.add(target)
    previous = {}
    if receipt in existing:
        previous = json.loads(receipt.read_bytes())
        if not isinstance(previous, dict) or set(previous) != {p.name for p in files}:
            raise ValueError(f"Invalid receipt at {receipt}")
    for target in existing - {receipt}:
        if target.name not in previous or previous[target.name] != hashlib.sha256(target.read_bytes()).hexdigest():
            raise ValueError(f"Refusing to overwrite an unrelated or edited file at {target}")

    hashes = {p.name: hashlib.sha256(content).hexdigest() for p, content in files.items()}
    files[receipt] = json.dumps(hashes).encode()
    # Publish the receipt last. If a later write fails, restore earlier files.
    with ExitStack() as staging, ExitStack() as rollback:
        for target, content in files.items():
            target.parent.mkdir(parents=True, exist_ok=True)
            temp = Path(staging.enter_context(tempfile.TemporaryDirectory(dir=target.parent)))
            pending = temp / "pending"
            pending.write_bytes(content)
            if target in existing:
                saved = temp / "previous"
                os.link(target, saved)
                pending.replace(target)
                rollback.callback(saved.replace, target)
            else:
                # Fail if another application created this file after preflight.
                os.link(pending, target)
                rollback.callback(target.unlink)
        # Let desktop icon caches notice a new file in an existing theme.
        os.utime(data / THEME)
        rollback.pop_all()


def install(executable):
    command = desktop_command(executable)
    data = Path(os.getenv("XDG_DATA_HOME") or Path(os.getenv("HOME", "")) / ".local/share")
    if not data.is_absolute():
        raise ValueError("Set an absolute XDG_DATA_HOME or HOME")
    # Preserve every desktop action in the staged AppDir, including arguments.
    template = (SHARE / DESKTOP).read_text(encoding="utf-8")
    desktop, count = re.subn(r"^Exec=stain(?= |$)", lambda _: "Exec=" + command, template, flags=re.M)
    if not count or count != len(re.findall(r"^Exec=", template, re.M)):
        raise ValueError("Unexpected desktop command in the bundled Stain shortcut")
    files = {data / ICON: (SHARE / ICON).read_bytes(), data / DESKTOP: desktop.encode()}
    data.mkdir(parents=True, exist_ok=True)
    lock = os.open(data, os.O_DIRECTORY | os.O_RDONLY)
    try:
        fcntl.flock(lock, fcntl.LOCK_EX)
        publish(data, files)
    finally:
        os.close(lock)
    print(f"Installed Stain in your application menu at {data / DESKTOP}")
    print(f"Keep {executable} in place. If you move it, run --install-desktop again.")


if __name__ == "__main__":
    try:
        install(Path(sys.argv[1]))
    except (OSError, ValueError) as error:
        raise SystemExit(f"Desktop installation failed: {error}") from error
