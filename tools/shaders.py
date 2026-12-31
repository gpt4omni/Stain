#!/usr/bin/python3
"""Optional, compositor-only Gamescope effects for Stain."""

import os
from pathlib import Path
import re
import stat
import sys


PRESETS = {"off": "Off", "vivid": "Vivid", "sharp": "Sharpen", "crt": "CRT"}
COMMANDS = ("play", "rejoin", "meter", "profile")
SHADER_DIR = Path(".local/share/gamescope/reshade/Shaders")
FLATPAK_ERROR = "Shaders need native Stain or the AppImage. Choose Off to play in Flatpak."

# Self-contained ReShade FX. Gamescope expects a nonempty uniform buffer.
# All three techniques use only the displayed color, including its original alpha.
_PASS = """// Stain, single-pass SDR effect for Gamescope
texture2D Image : COLOR;
sampler2D Source { Texture = Image; AddressU = CLAMP; AddressV = CLAMP; };
uniform float Strength = 1.0;

void Triangle(uint vertex : SV_VertexID, out float4 pos : SV_Position, out float2 uv : TEXCOORD)
{
    uv = float2((vertex * 2u) & 2u, vertex & 2u);
    pos = float4(2.0 * uv.x - 1.0, 1.0 - 2.0 * uv.y, 0.0, 1.0);
}

float4 Filter(float2 uv : TEXCOORD) : SV_Target
{
    float4 pixel = tex2D(Source, uv);
%s
    return float4(lerp(pixel.rgb, saturate(color), Strength), pixel.a);
}

technique Stain
{
    pass { VertexShader = Triangle; PixelShader = Filter; }
}
"""
_FILTERS = {
    "vivid": """    float luma = dot(pixel.rgb, float3(0.2126, 0.7152, 0.0722));
    float3 color = pixel.rgb + 0.18 * (pixel.rgb - luma);""",
    "sharp": """    float2 dx = float2(BUFFER_RCP_WIDTH, 0.0);
    float2 dy = float2(0.0, BUFFER_RCP_HEIGHT);
    float3 sum = tex2D(Source, uv - dx).rgb + tex2D(Source, uv + dx).rgb
               + tex2D(Source, uv - dy).rgb + tex2D(Source, uv + dy).rgb;
    float3 color = pixel.rgb + clamp(0.4 * (pixel.rgb - 0.25 * sum), -0.05, 0.05);""",
    "crt": """    float row = frac(0.5 * floor(uv.y * BUFFER_HEIGHT));
    float2 radius = uv * 2.0 - 1.0;
    float3 color = pixel.rgb * (1.04 - 0.28 * row) * (1.0 - 0.07 * dot(radius, radius));""",
}


class ShaderError(Exception):
    """Short, path-free feedback suitable for the launcher."""


def valid_effect(value):
    if type(value) is not str:
        return False
    return value in PRESETS or re.fullmatch(r"[A-Za-z0-9][A-Za-z0-9_. -]{0,92}\.fx", value) is not None


def _trusted_file(path, expected=None):
    try:
        info = path.lstat()
        if (not stat.S_ISREG(info.st_mode) or info.st_uid != os.geteuid()
                or info.st_mode & 0o022 or not info.st_size):
            return False
        if expected is None:
            return os.access(path, os.R_OK)
        fd = os.open(path, os.O_RDONLY | os.O_NOFOLLOW | os.O_NONBLOCK | os.O_NOCTTY)
        try:
            return os.read(fd, len(expected) + 1) == expected
        finally:
            os.close(fd)
    except OSError:
        return False


def effects(env=None):
    """Read-only list. A saved custom filename is checked again at launch."""
    if env is None:
        env = os.environ
    if env.get("FLATPAK_ID"):
        return {"off": PRESETS["off"]}
    found = PRESETS.copy()
    home = Path(env.get("HOME", ""))
    if home.is_absolute():
        try:
            for path in sorted((home / SHADER_DIR).glob("*.fx")):
                if valid_effect(path.name) and _trusted_file(path):
                    found[path.name] = path.name
        except OSError:
            pass
    return found


def _preset(directory, effect):
    import hashlib
    import tempfile

    # Gamescope looks up names relative to its own Shaders directory. Publish
    # complete, versioned files on first use without overwriting anyone's edits.
    source = (_PASS % _FILTERS[effect]).encode("ascii")
    digest = hashlib.sha256(source).hexdigest()[:12]
    folder = directory / "Stain"
    # Keep generated presets in the user's private Gamescope tree. Never
    # create files through a linked shader folder or in a public directory.
    for parent in (directory.parent.parent, directory.parent, directory, folder):
        parent.mkdir(mode=0o700, parents=True, exist_ok=True)
        info = parent.lstat()
        if not stat.S_ISDIR(info.st_mode) or info.st_uid != os.geteuid() or info.st_mode & 0o002:
            raise ShaderError("Check the Gamescope Stain shader folder or choose Off.")
    path = folder / f"{effect}-{digest}.fx"
    if not path.exists():
        with tempfile.NamedTemporaryFile(dir=folder) as temp:
            temp.write(source)
            temp.flush()
            try:
                os.link(temp.name, path)
            except FileExistsError:
                pass  # Another launcher may just have published the same preset.
    if _trusted_file(path, source):
        return str(path.relative_to(directory))
    raise ShaderError("The Gamescope preset was changed. Move it out of Shaders/Stain or choose Off.")


def _stretch(argv):
    """Give Gamescope the scaled extent once for a fixed, stretched surface."""
    flags = argv[2::2]
    if "--resolution" not in flags:
        return [], argv
    if len(argv) % 2 or flags.count("--resolution") != 1 or flags.count("--scale") > 1:
        raise ShaderError("Use each player option once with one value.")
    args = dict(zip(flags, argv[3::2]))
    resolution = args["--resolution"]
    if resolution in ("logical", "native"):
        return [], argv
    # Match Stain's canonical bounds and surface.scaled rounding. Only
    # consume the original options after checking both of them.
    size = re.fullmatch(r"([1-9][0-9]{2,3})x([1-9][0-9]{2,3})", resolution)
    width, height = map(int, size.groups()) if size else (0, 0)
    scale = args.get("--scale", "100")
    if not (320 <= width <= 7680 and 180 <= height <= 4320):
        raise ShaderError("Use WIDTHxHEIGHT from 320x180 to 7680x4320.")
    if not re.fullmatch(r"[0-9]{2}|100", scale) or int(scale) < 25:
        raise ShaderError("Use a whole render scale from 25 to 100.")
    w, h = (str((n * int(scale) + 50) // 100) for n in (width, height))
    # Gamescope forces window geometry on its nested Xwayland server.
    # The outer compositor stays on Wayland. Gamescope clears SDL hints,
    # so set the child driver after its command separator.
    player = list(argv)
    player[3 + 2 * flags.index("--resolution")] = "native"
    if "--scale" in flags:
        player[3 + 2 * flags.index("--scale")] = "100"
    return (["-w", w, "-h", h, "-S", "stretch", "--force-windows-fullscreen"],
            ["/usr/bin/env", "SDL_VIDEO_DRIVER=x11", *player])


def _gamescope(env, stretch):
    import shutil
    import subprocess

    search = os.pathsep.join(p for p in os.get_exec_path(env) if os.path.isabs(p))
    binary = shutil.which("gamescope", path=search)
    if not binary:
        raise ShaderError("Install Gamescope with ReShade FX support or choose Off.")
    try:
        probe = subprocess.run([binary, "--help"], env=env, timeout=2, stdin=subprocess.DEVNULL,
                               stdout=subprocess.PIPE, stderr=subprocess.STDOUT)
    except (OSError, subprocess.TimeoutExpired):
        raise ShaderError("Gamescope did not start. Check its installation or choose Off.") from None
    required = {b"--backend", b"--expose-wayland", b"--reshade-effect", b"--reshade-technique-idx"}
    if stretch:
        required.update((b"--scaler", b"--force-windows-fullscreen"))
    if probe.returncode or not required.issubset(probe.stdout.split()):
        raise ShaderError("Update Gamescope for Wayland and ReShade FX support or choose Off.")
    return binary


def launch_plan(effect, argv, env):
    """Prepare a single explicit play launch before Stain opens the profile."""
    if effect == "off":
        return argv, env
    if not valid_effect(effect) or len(argv) < 2 or argv[1] not in COMMANDS:
        raise ShaderError("Choose a built-in effect or a trusted .fx filename.")
    if env.get("FLATPAK_ID"):
        raise ShaderError(FLATPAK_ERROR)
    if not env.get("WAYLAND_DISPLAY"):
        raise ShaderError("Shaders need a Wayland session. Choose Off to play without them.")
    home = Path(env.get("HOME", ""))
    if not home.is_absolute():
        raise ShaderError("Gamescope needs an absolute HOME directory.")
    # Nested Gamescope normally enables its optional WSI layer for children.
    # Use the compositor alone and leave the launcher environment unchanged.
    child = dict(env, ENABLE_GAMESCOPE_WSI="0", DISABLE_GAMESCOPE_WSI="1")
    stretch, player = _stretch(argv)
    binary = _gamescope(child, stretch)
    directory = home / SHADER_DIR
    try:
        if effect in _FILTERS:
            name = _preset(directory, effect)
        elif _trusted_file(directory / effect):
            name = effect
        else:
            raise ShaderError("Check the .fx file exists, belongs to you and only you can edit it.")
    except OSError:
        raise ShaderError("Check the selected Gamescope shader and folder permissions or choose Off.") from None
    return [binary, "--backend", "wayland", "--expose-wayland", "--reshade-effect", name,
            "--reshade-technique-idx", "0", *stretch, "--", *player], child


USAGE = """Experimental Gamescope shaders
Usage: stain shaders list
       stain shaders MODE EFFECT [player options]
MODE is play, rejoin, meter or profile.
Example: stain shaders play sharp --fps 144

Use native Stain or the AppImage on Wayland with a Vulkan GPU, Xwayland
and Gamescope supporting ReShade FX. Effects add GPU work and latency.
Gamescope may report a crash on exit. Off skips Gamescope.
Place trusted .fx files in ~/.local/share/gamescope/reshade/Shaders/.
Gamescope reads their first technique and supports a subset of ReShade FX."""


def main(args):
    if not args or args in (["list"], ["--help"], ["help"]):
        print(USAGE)
        if os.environ.get("FLATPAK_ID"):
            print(FLATPAK_ERROR)
        for key, label in effects().items():
            print(key if key == label else f"{key:<10} {label}")
        return 0
    if len(args) < 2 or args[0] not in COMMANDS:
        print(USAGE, file=sys.stderr)
        return 2
    stain = str(Path(__file__).resolve().with_name("stain"))
    try:
        argv, env = launch_plan(args[1], [stain, args[0], *args[2:]], os.environ)
        os.execve(argv[0], argv, env)
    except ShaderError as exc:
        print(f"Stain: {exc}", file=sys.stderr)
    except OSError:
        print("Could not launch Stain. Check the installation.", file=sys.stderr)
    return 1


if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))
