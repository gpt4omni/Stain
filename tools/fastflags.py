#!/usr/bin/python3
"""Local FastFlag overrides for the Stain launcher and `stain flags`."""

from contextlib import contextmanager, suppress
import json
import os
from pathlib import Path
import re
import stat
import sys
from typing import NamedTuple


class Flag(NamedTuple):
    kind: str
    group: str
    label: str
    hint: str


# Roblox can change this list. Android may ignore the file or individual options.
# https://devforum.roblox.com/t/allowlist-for-local-client-configuration-via-fast-flags/3966569
FLAGS = {
    "DFFlagTextureQualityOverrideEnabled": Flag(
        "bool", "Rendering", "Override texture quality", "Use the texture quality level below."),
    "DFIntTextureQualityOverride": Flag(
        "int", "Rendering", "Texture quality level", "Pair with Override texture quality."),
    "FIntDebugForceMSAASamples": Flag(
        "int", "Rendering", "MSAA samples", "Request a sample count for multisample anti-aliasing."),
    "DFIntDebugFRMQualityLevelOverride": Flag(
        "int", "Rendering", "Graphics quality level", "Override the frame rate manager’s quality level."),
    "FIntFRMMinGrassDistance": Flag(
        "int", "Rendering", "Minimum grass distance", "Set the lower distance limit for grass rendering."),
    "FIntFRMMaxGrassDistance": Flag(
        "int", "Rendering", "Maximum grass distance", "Set the upper distance limit for grass rendering."),
    "FFlagDebugSkyGray": Flag(
        "bool", "Rendering", "Gray sky", "Request the gray debug sky."),
    "DFFlagDebugPauseVoxelizer": Flag(
        "bool", "Rendering", "Pause voxelizer", "Pause voxel updates for rendering diagnostics."),
    "DFFlagDisableDPIScale": Flag(
        "bool", "Rendering", "Disable DPI scaling", "Request that the client skip display scaling."),
    "FFlagHandleAltEnterFullscreenManually": Flag(
        "bool", "Rendering", "Manual Alt+Enter handling", "Stain also handles its own fullscreen shortcuts."),
    "FFlagDebugGraphicsPreferVulkan": Flag(
        "bool", "Rendering", "Prefer Vulkan", "Request Vulkan where supported by the client."),
    "FFlagDebugGraphicsPreferOpenGL": Flag(
        "bool", "Rendering", "Prefer OpenGL", "Request OpenGL where supported by the client."),
    "FFlagDebugGraphicsPreferD3D11": Flag(
        "bool", "Rendering", "Prefer Direct3D 11", "This Windows option may have no effect on Android."),
    "DFIntCSGLevelOfDetailSwitchingDistance": Flag(
        "int", "Geometry", "Detail switching distance", "Set the distance at which solid geometry changes detail."),
    "DFIntCSGLevelOfDetailSwitchingDistanceL12": Flag(
        "int", "Geometry", "Detail level 1 to 2", "Set the switching distance between detail levels 1 and 2."),
    "DFIntCSGLevelOfDetailSwitchingDistanceL23": Flag(
        "int", "Geometry", "Detail level 2 to 3", "Set the switching distance between detail levels 2 and 3."),
    "DFIntCSGLevelOfDetailSwitchingDistanceL34": Flag(
        "int", "Geometry", "Detail level 3 to 4", "Set the switching distance between detail levels 3 and 4."),
    "FIntGrassMovementReducedMotionFactor": Flag(
        "int", "User interface", "Reduced grass motion", "Adjust grass movement when reduced motion is enabled."),
}
MAX_BYTES = 64 * 1024
SETTINGS_DIR = Path("stain/player/files/exe/ClientSettings")
SETTINGS_FILE = "ClientAppSettings.json"


def _data_home():
    data = os.environ.get("XDG_DATA_HOME")
    if not data:
        home = os.environ.get("HOME")
        data = Path(home) / ".local/share" if home else Path()
    if not Path(data).is_absolute():
        raise ValueError("Stain needs an absolute XDG_DATA_HOME or HOME directory.")
    return Path(data)


def settings_path():
    return _data_home() / SETTINGS_DIR / SETTINGS_FILE


def display_name(name):
    """Keep untrusted keys compact and safe for plain-text diagnostics."""
    if re.fullmatch(r"[a-zA-Z0-9_]{1,80}", name):
        return name
    return ascii(name[:80]) + ("..." if len(name) > 80 else "")


class Report(NamedTuple):
    accepted: dict[str, str]
    declined: dict[str, str]

    def require_valid(self):
        if self.declined:
            name, reason = next(iter(self.declined.items()))
            raise ValueError(f"Declined {display_name(name)}: {reason}.")
        return self.accepted


def _canonical(kind, value):
    if kind == "bool":
        if type(value) is bool:
            return str(value)
        if isinstance(value, str) and value.isascii() and value.lower() in ("true", "false"):
            return value.capitalize()
        raise ValueError("expected True or False")
    if isinstance(value, str) and re.fullmatch(r"-?[0-9]{1,10}", value):
        value = int(value)
    if type(value) is int and -(2**31) <= value < 2**31:
        return str(value)
    raise ValueError("expected a whole number from -2147483648 to 2147483647")


def validate(values, *, saved=False):
    """Report every declined entry. Only imports can use native JSON scalars."""
    if not isinstance(values, dict):
        raise ValueError("Expected a JSON object of FastFlag names and values.")
    report = Report({}, {})
    for name, value in values.items():
        if not isinstance(name, str):
            raise ValueError("FastFlag names must be strings.")
        if name not in FLAGS:
            report.declined[name] = "unknown name or outside the Roblox allowlist"
            continue
        try:
            result = _canonical(FLAGS[name].kind, value)
            if saved and value != result:
                raise ValueError(f'expected the string "{result}" in saved settings')
            report.accepted[name] = result
        except ValueError as error:
            report.declined[name] = str(error)
    return report


def _unique(pairs):
    values = {}
    for name, value in pairs:
        if name in values:
            raise ValueError(f"Duplicate FastFlag name {display_name(name)}.")
        values[name] = value
    return values


def _nonfinite(_):
    raise ValueError("JSON numbers must be finite.")


def parse(text, *, saved=False):
    """Validate pasted JSON text or bounded UTF-8 file data."""
    try:
        if len(text) > MAX_BYTES or (isinstance(text, str) and len(text.encode()) > MAX_BYTES):
            raise ValueError("FastFlags JSON exceeds the 64 KiB limit.")
        if isinstance(text, bytes):
            text = text.decode("utf-8")
        # No signed 32-bit integer needs more than 11 characters. Treat
        # larger literals as invalid values without converting huge ints.
        values = json.loads(text, object_pairs_hook=_unique, parse_constant=_nonfinite,
                            parse_int=lambda token: int(token) if len(token) <= 11 else None)
    except UnicodeError:
        raise ValueError("FastFlags JSON must be UTF-8.") from None
    except json.JSONDecodeError as error:
        raise ValueError(f"Invalid JSON at line {error.lineno}, column {error.colno}: {error.msg}.") from None
    except RecursionError:
        raise ValueError("FastFlags JSON is nested too deeply.") from None
    return validate(values, saved=saved)


def read(path, *, directory=None, saved=False):
    def opener(name, flags):
        return os.open(name, flags | os.O_NOFOLLOW | os.O_NONBLOCK, dir_fd=directory)

    with open(path, "rb", opener=opener) as file:
        if not stat.S_ISREG(os.fstat(file.fileno()).st_mode):
            raise ValueError("Choose a regular JSON file.")
        return parse(file.read(MAX_BYTES + 1), saved=saved)


@contextmanager
def _directory(path, parts=(), *, create=False):
    # XDG_DATA_HOME may itself be a link. Pin each profile subdirectory
    # without following links or changing any existing permissions.
    if create:
        path.mkdir(mode=0o700, parents=True, exist_ok=True)
    directory = os.open(path, os.O_RDONLY | os.O_DIRECTORY)
    try:
        for part in parts:
            if create:
                with suppress(FileExistsError):
                    os.mkdir(part, mode=0o700, dir_fd=directory)
            child = os.open(part, os.O_RDONLY | os.O_DIRECTORY | os.O_NOFOLLOW, dir_fd=directory)
            os.close(directory)
            directory = child
        yield directory
    finally:
        os.close(directory)


def _saved_report():
    try:
        with _directory(_data_home(), SETTINGS_DIR.parts) as directory:
            return read(SETTINGS_FILE, directory=directory, saved=True)
    except FileNotFoundError:
        return Report({}, {})


def load():
    """Load the complete saved file or raise if it fails Stain's checks."""
    return _saved_report().require_valid()


def serialize(values):
    return json.dumps(validate(values).require_valid(), indent=2, sort_keys=True) + "\n"


def _write(directory, name, text, *, replace):
    import secrets

    if replace:
        with suppress(FileNotFoundError):
            info = os.stat(name, dir_fd=directory, follow_symlinks=False)
            if not stat.S_ISREG(info.st_mode):
                raise ValueError("Only a regular JSON file can be replaced.")
    temporary = ".stain-" + secrets.token_hex(12)
    fd = os.open(temporary, os.O_WRONLY | os.O_CREAT | os.O_EXCL, 0o600, dir_fd=directory)
    try:
        with os.fdopen(fd, "w", encoding="ascii") as file:
            file.write(text)
            file.flush()
            os.fsync(file.fileno())
        if replace:
            os.replace(temporary, name, src_dir_fd=directory, dst_dir_fd=directory)
        else:
            os.link(temporary, name, src_dir_fd=directory, dst_dir_fd=directory)
    finally:
        with suppress(FileNotFoundError):
            os.unlink(temporary, dir_fd=directory)


def save(values):
    """Replace the override set as a unit, leaving previous settings on error."""
    canonical = validate(values).require_valid()
    if canonical:
        with _directory(_data_home(), SETTINGS_DIR.parts, create=True) as directory:
            _write(directory, SETTINGS_FILE, serialize(canonical), replace=True)
    else:
        reset()
    return canonical


def reset():
    with suppress(FileNotFoundError):
        with _directory(_data_home(), SETTINGS_DIR.parts) as directory:
            os.unlink(SETTINGS_FILE, dir_fd=directory)


def _check(source):
    if source is None:
        report = _saved_report()
    elif source == "-":
        if sys.stdin is None:
            raise ValueError("Standard input is closed. Provide a JSON file.")
        stream = getattr(sys.stdin, "buffer", sys.stdin)
        report = parse(stream.read(MAX_BYTES + 1))
    else:
        report = read(source)
    for name, value in report.accepted.items():
        print(f"Allowed   {name} = {value}")
    for name, reason in report.declined.items():
        print(f"Declined  {display_name(name)} — {reason}", file=sys.stderr)
    if report.declined:
        raise ValueError("The whole file was declined. No settings changed.")
    if not report.accepted:
        print("No FastFlag overrides in this configuration.")
    return report.accepted


def main(argv=None):
    import argparse

    parser = argparse.ArgumentParser(
        prog="stain flags",
        description="Manage allowlisted FastFlags in ClientAppSettings.json. "
                    "Roblox on Android may ignore this file or individual flags.",
        epilog="Use a UTF-8 JSON object up to 64 KiB. Names are case-sensitive. "
               "Use booleans, signed 32-bit integers or their string equivalents. "
               "For example, run stain flags check settings.json before importing.")
    commands = parser.add_subparsers(dest="command", metavar="COMMAND")
    commands.add_parser("list", help="show allowed names, types and saved overrides")
    check = commands.add_parser("check", help="validate a file or saved settings without changing them")
    check.add_argument("file", metavar="FILE", nargs="?", help="JSON file, - for stdin, or omit to check saved settings")
    apply = commands.add_parser("import", help="replace saved overrides if every entry passes validation",
                                description="Replace all saved overrides. An empty JSON object clears them. "
                                            "Any unknown name or invalid value cancels the import.")
    apply.add_argument("file", metavar="FILE", help="JSON file or - for stdin")
    commands.add_parser("reset", help="remove all saved FastFlag overrides")
    export = commands.add_parser("export", allow_abbrev=False, help="write saved overrides to a file or stdout")
    export.add_argument("file", metavar="FILE", nargs="?", default="-", help="output file or - for stdout (default)")
    export.add_argument("--force", action="store_true", help="replace an existing output file")
    args = parser.parse_args(argv)
    try:
        if args.command == "list":
            values = load()
            print(f"{'FastFlag':42} {'Type':5} Saved")
            for name, flag in FLAGS.items():
                print(f"{name:42} {flag.kind:5} {values.get(name, 'default')}")
            print("Roblox on Android may ignore this file or individual flags.")
        elif args.command in ("check", "import"):
            values = _check(args.file)
            if args.command == "import":
                save(values)
                noun = "override" if len(values) == 1 else "overrides"
                print(f"Saved {len(values)} FastFlag {noun} for the next launch.")
        elif args.command == "reset":
            reset()
            print("Cleared FastFlag overrides for the next launch.")
        elif args.command == "export":
            text = serialize(load())
            if args.file == "-":
                if sys.stdout is None:
                    raise ValueError("Standard output is closed. Choose an output file.")
                sys.stdout.write(text)
            else:
                try:
                    target = Path(args.file)
                    with _directory(target.parent) as directory:
                        _write(directory, target.name, text, replace=args.force)
                except FileExistsError:
                    raise ValueError("Output file exists. Use --force to replace it.") from None
        else:
            parser.print_help()
        return 0
    except (OSError, ValueError) as error:
        print(f"stain flags: {error}", file=sys.stderr)
        return 1


if __name__ == "__main__":
    sys.exit(main())
