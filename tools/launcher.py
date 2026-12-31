#!/usr/bin/python3
"""Stain's desktop launch screen. Only Open starts a player process."""

import json
import os
from pathlib import Path
import stat
import sys
from typing import NamedTuple


VERSION = "0.5.2"
THEMES = ("split", "rift", "afterimage", "draft", "weave")
MIN_SCALE = 25
DESKTOP_ID = os.environ.get("FLATPAK_ID") or "stain"
FPS_TARGETS = (0, 60, 90, 120, 144, 165, 240, 360, 480, 1000, 2000, 3000, 4000)
RECORDINGS = {
    "play": ("Off", "Local CPU and frame timing."),
    "meter": ("Frame meter", "View FPS with “stain report”."),
    "profile": ("Detailed profile", "View details with “stain analyze”."),
}
MODES = tuple(RECORDINGS)
ARROW_MODES = {
    "camera": ("Camera", "Turn using your mouse sensitivity."),
    "game": ("Game keys", "Let the game handle both keys."),
}
ARROWS = tuple(ARROW_MODES)
RESOLUTION_MODES = {
    "native": ("Native", "Use the display’s full pixel density."),
    "logical": ("Logical", "Match desktop size on HiDPI screens."),
}
RESOLUTIONS = tuple(RESOLUTION_MODES)
DEFAULT_RESOLUTION = "logical" if os.uname().machine.lower() in ("aarch64", "arm64") else "native"
INSTALL_ERRORS = {
    b"network": "Download failed. Check your network and press Open to retry.",
    b"tls": "TLS connection failed. Check your clock and system certificates.",
    b"mirror": "APKPure couldn’t supply Roblox. Retry later or import an official APK.",
    b"missing-tools": "Missing APK tools. Install Android SDK Build Tools and Java 17+.",
    b"verification": "APK verification failed. Import an unmodified official Roblox APK.",
    b"disk": "Couldn’t save Roblox. Check free space and folder permissions.",
    b"busy": "Another install is running. Wait for it to finish, then press Open.",
    b"package": "Roblox package error. Try importing a compatible official APK.",
    b"unknown": "Install failed. Press Open to retry or run “stain sync” for details.",
}


class Settings(NamedTuple):
    scale: int = 100
    fps: int = 0
    mode: str = "play"
    arrows: str = "camera"
    theme: str = "split"
    resolution: str = DEFAULT_RESOLUTION

    def valid(self):
        return (type(self.scale) is int and MIN_SCALE <= self.scale <= 100
                and type(self.fps) is int and self.fps in FPS_TARGETS
                and type(self.mode) is str and self.mode in MODES
                and type(self.arrows) is str and self.arrows in ARROWS
                and type(self.theme) is str and self.theme in THEMES
                and type(self.resolution) is str and self.resolution in RESOLUTIONS)

    def command(self, stain):
        if not self.valid():
            raise ValueError("Invalid launch settings")
        argv = [stain, self.mode, "--scale", str(self.scale)]
        if self.fps:
            argv.extend(["--fps", str(self.fps)])
        if self.arrows == "game":
            argv.extend(["--arrows", "game"])
        if self.resolution != DEFAULT_RESOLUTION:
            argv.extend(["--resolution", self.resolution])
        return argv


def settings_path():
    base = Path(os.environ.get("XDG_CONFIG_HOME", ""))
    if not base.is_absolute():
        base = Path.home() / ".config"
    return base / "stain" / "launcher.json"


def needs_download():
    # Keep first-run and repair progress visible on native installs too.
    # This only controls feedback. The native launcher checks the receipt.
    machine = os.uname().machine.lower()
    if machine in ("aarch64", "arm64"):
        packages = "packages-arm64"
    elif machine in ("x86_64", "amd64"):
        packages = "packages"
    else:
        raise ValueError(f"Unsupported architecture {machine!r}. Stain requires x86-64 or ARM64.")
    data = Path(os.environ.get("XDG_DATA_HOME") or Path.home() / ".local/share")
    current = data / "stain" / packages / "current"
    if not current.is_symlink():
        return True
    try:
        for name in ("verified.txt", "base.apk", "libroblox.so"):
            info = (current / name).lstat()
            if not stat.S_ISREG(info.st_mode) or not info.st_size:
                return True
    except OSError:
        return True
    return False


def install_error(log):
    # Only display known messages. Diagnostics may contain private paths or URLs.
    fallback = INSTALL_ERRORS[b"unknown"]
    if log is None:
        return fallback
    try:
        fd = log.fileno()
        start = max(0, os.fstat(fd).st_size - 4096)
        tail = os.pread(fd, 4096, start)
    except OSError:
        return fallback
    if start:
        tail = tail.partition(b"\n")[2]  # Discard a possibly truncated first line.
    for line in reversed(tail.splitlines()):
        if line.startswith(b"STAIN_INSTALL_ERROR="):
            return INSTALL_ERRORS.get(line.partition(b"=")[2], fallback)
    return fallback


def load_settings(path):
    try:
        if not path.is_file():
            return Settings()
        with path.open("rb") as file:
            data = file.read(4097)
        if len(data) <= 4096:
            values = json.loads(data)
            if isinstance(values, dict):
                settings = Settings(**values)
                if settings.valid():
                    return settings
    except (OSError, TypeError, ValueError, RecursionError):
        pass
    return Settings()


def save_settings(path, settings):
    import tempfile

    if not settings.valid():
        raise ValueError("Invalid launch settings")
    path.parent.mkdir(mode=0o700, parents=True, exist_ok=True)
    # Replace the file in one operation, even if two open windows save together.
    with tempfile.TemporaryDirectory(dir=path.parent) as folder:
        staged = Path(folder) / path.name
        staged.write_text(json.dumps(settings._asdict()) + "\n", encoding="utf-8")
        staged.chmod(0o600)
        staged.replace(path)


RIFT = 'M43 30H117L49 58L101 67V78L86 98H12L77 71L26 63V51Z'
# The logotype and angular glyph are the paths from packaging/launcher.svg.
WORD = """
<g transform="translate(12 0) skewX(-11)" fill="#fafafa" fill-rule="evenodd">
<path d="M10 0H55L51 14H16V21H41L51 31V46L41 56H-1L3 42H35V35H10L0 25V10Z"/>
<path d="M58 0H110V14H92V56H76V14H58Z"/>
<path d="M100 56L118 0H142L160 56H143L140 46H119L116 56ZM123 33H136L130 11Z"/>
<path d="M164 0H180V56H164Z"/>
<path d="M187 0H204L226 31V0H242V56H225L203 25V56H187Z"/>
</g>"""
RAIL = f"""
<defs><pattern id="r" width="4.7" height="4.7" patternUnits="userSpaceOnUse"
 patternTransform="rotate(45)"><rect width="2.5" height="5" fill="#08080a"/></pattern></defs>
<g transform="translate(-102.5 14) scale(3.05)">
<path transform="translate(-7 8)" d="{RIFT}" fill="url(#r)"/>
<path d="{RIFT}" stroke="#e30024" stroke-width="1.6" fill="#070709"/>
</g>"""
SYMBOLS = {
    'FPS target': 'M4 20v-6m5 6V8m5 12V4m5 16V9',
    'Render scale': 'M3 4h18v14H3ZM8 21h8m-4-3v3',
    'Recording': 'M21 12a9 9 0 1 1-18 0a9 9 0 1 1 18 0M16 12a4 4 0 1 1-8 0a4 4 0 1 1 8 0',
    'Arrow keys': 'M2 12h20m-15-5-5 5 5 5m10-10 5 5-5 5',
    'right': 'm9 5 7 7-7 7',
    'minimize': 'M5 16h14',
    'close': 'M5 5l14 14M19 5 5 19',
    'gear': ('M9 4 10 2h4l1 2 2 .95 2-.2 2.1 3.45-1.4 1.9v3.8l1.4 1.9-2.1 3.45-2-.2-2 .95-1 2h-4'
             'l-1-2-2-.95-2 .2L2.9 15.8l1.4-1.9v-3.8L2.9 8.2 5 4.75l2 .2Z'
             'M15.3 12a3.3 3.3 0 1 1-6.6 0a3.3 3.3 0 1 1 6.6 0'),
    'play': 'M5 4.2Q5 2 7 3L21 11Q23 12 21 13L7 21Q5 22 5 19Z',
}

# Static themes are rasterized only on selection. The wireframe is redrawn
# on a drag, never on a timer. None of this work runs in the player.
def afterimage():
    trails = "".join(
        f'<path d="{RIFT}" fill="none" stroke="#ff0a2d" stroke-width=".56" '
        f'transform="translate({-i * 2.55} {i * 1.6})" opacity="{.12 + .74 * ((15-i)/14)**2:.2f}"/>'
        for i in range(15, 0, -1))
    return (f'<g transform="translate(295 -51) scale(2.02)">{trails}'
            f'<path d="{RIFT}" stroke="#000" stroke-width="2" fill="#e10021"/></g>'
            f'<g transform="translate(30 66)">{WORD}</g>')


def weave():
    from math import pi, sin

    bands = []
    for i in range(45):
        t = i / 44
        p = 92 * (t - .5)
        curve = (f'M-10 {120+p:.2f}C88 {-98+p*1.52:.2f} 166 {251-p*.91:.2f} 280 {113-p*.61:.2f}'
                 f'S417 {-16+p*1.92:.2f} 570 {126+p:.2f}')
        bands.append(f'<path d="{curve}" fill="none" stroke="#ff042a" '
                     f'stroke-width="{.68+t*.45:.2f}" opacity="{.45+.52*sin(pi*t):.2f}"/>')
    return "".join(bands) + f'<g transform="translate(144 76) scale(1.07)">{WORD}</g>'


def wireframe(yaw, tilt):
    from math import cos, sin

    points = ((43, 30), (117, 30), (49, 58), (101, 67), (101, 78),
              (86, 98), (12, 98), (77, 71), (26, 63), (26, 51))
    cy, sy, ct, st = cos(yaw), sin(yaw), cos(tilt), sin(tilt)

    # Project two faces and the cross sections between them.
    def project(x, y, z):
        x -= 64.5
        depth = z * cy - x * sy
        x, y = x * cy + z * sy, (y - 64) * ct - depth * st
        f = 1.84 * 330 / (330 - depth)
        return f"{122+f*(.994*x+.11*y):.2f},{121+f*(-.11*x+.994*y):.2f}"

    drawing = ['<defs><pattern id="grid" width="30.5" height="30.25" patternUnits="userSpaceOnUse">'
               '<path d="M0 31V0H31" stroke="#28282e" stroke-width="1.4" fill="none"/>'
               '</pattern></defs><rect width="244" height="242" fill="url(#grid)"/>'
               '<path d="M8 13h10m-5-5v10M226 13h10m-5-5v10M8 229h10m-5-5v10M226 229h10m-5-5v10" '
               'stroke="#898997"/>']
    for i in range(14):
        edge = [project(x, y, -13 + 2*i) for x, y in points]
        if i == 0:
            rear = edge
        outline = "M" + "L".join(edge) + "Z"
        drawing.append(f'<path d="{outline}" fill="none" stroke="#ff1437" '
                       f'stroke-width="{1.5 if i == 0 else .7}" opacity="{.38+.036*i:.2f}"/>')
    for a, b in zip(rear, edge):
        drawing.append(f'<path d="M{a}L{b}" stroke="#ff7484" stroke-width=".95"/>')
    drawing.append(f'<path d="{outline}" fill="#7c0011" fill-opacity=".24" '
                   'stroke="#ff2942" stroke-width="1.75"/>')
    for vertex in edge:
        drawing.append(f'<rect transform="translate({vertex})" x="-1.38" y="-1.38" '
                       'width="2.76" height="2.76" fill="#ffd9dd"/>')
    return "".join(drawing)


def texture(body, width, height, view_box, scale):
    import gi
    gi.require_version("GdkPixbuf", "2.0")
    from gi.repository import Gdk, GdkPixbuf, Gio, GLib

    # Only paths and numbers defined above are interpolated, never config text.
    svg = f'<svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 {view_box}">{body}</svg>'
    stream = Gio.MemoryInputStream.new_from_bytes(GLib.Bytes.new(svg.encode()))
    pixbuf = GdkPixbuf.Pixbuf.new_from_stream_at_scale(
        stream, width * scale, height * scale, False, None)
    return Gdk.Texture.new_for_pixbuf(pixbuf)


STYLE = """
window.stain {
  background: #000; color: #fafafa; border: 1px solid #363639; border-radius: 7px;
  box-shadow: none; font-family: sans-serif;
}
window.stain.split { background: #070709; }
window.stain.draft { background: #0a0a0d; }
.stain .rail { background: #e30024; border-radius: 6px 0 0 6px; }
.stain .platform {
  color: #070709; font: bold 10px monospace; letter-spacing: .6px; margin-bottom: 26px;
}
.stain .bar { min-height: 46px; padding: 0 8px 0 30px; }
.stain.split .bar { padding-left: 28px; }
.stain.draft .bar { min-height: 58px; padding-left: 24px; border-bottom: 1px solid #2b2b30; }
.stain .eyebrow, .stain .version, .stain .caption {
  font-family: monospace; font-size: .78em; letter-spacing: 1.25px; color: #aeafb7;
}
.stain .eyebrow { color: #dddde1; }
.stain .version { color: #a2a2ab; letter-spacing: .6px; }
.stain .rail, .stain .bar { color: #f6f6f6; }
.stain .page { padding: 0 30px 28px; }
.stain.split .page { padding: 0 28px 27px; }
.stain.draft .page { padding: 12px 24px 24px; }
.stain.draft .home { padding-top: 24px; }
.stain.weave .home { padding: 0 0 26px; }
.stain.rift .home, .stain.afterimage .home { padding: 0 0 28px; }
.stain.rift .home .actions, .stain.rift .summary,
.stain.afterimage .home .actions, .stain.afterimage .summary { margin-left: 30px; margin-right: 30px; }
.stain .actions { margin-top: 18px; }
.stain.split .home .actions, .stain.draft .home .actions { margin-top: 24px; }
.stain.weave .page .actions { margin: 18px 32px 0; }
.stain.weave .home .actions { margin: 20px 64px 0; }
.stain .home .summary { border-top: 1px solid #333337; padding-top: 12px; }
.stain.split .home .summary, .stain.draft .home .summary, .stain.weave .home .summary {
  border: none; padding: 0;
}
.stain.split .art { margin: 17px 0 28px; }
.stain.draft .art { background: #0c0c0f; border: 1px solid #34343b; border-radius: 3px; }
.stain.weave .art { margin-bottom: 16px; }
.stain .stat { color: #fafafa; font-weight: 700; font-size: 1.1em; }
.stain.draft .stat { font-size: 1em; }
.stain .installing { padding: 12px 0; }
.stain .error { color: #ff899b; font-weight: 600; margin: -9px 28px 17px; }
.stain .heading { font-weight: 900; font-size: 1.75em; letter-spacing: -1px; margin-bottom: 6px; }
.stain .setting { font-weight: 600; }
.stain .hint { color: #b4b4ba; font-size: .87em; }
.stain .value { color: #fafafa; font-weight: 700; }
.stain.split .field + .field, .stain.draft .field + .field { border-top: 1px solid #2b2b30; }
.stain.split .setting { color: #c7c7cf; font-size: .94em; font-weight: 500; }
.stain button.cap, .stain button.readout, .stain button.action, .stain dropdown > button {
  color: #fafafa; background: transparent; text-shadow: none; box-shadow: none;
  border: 0; border-radius: 0; padding: 0; margin: 0; min-height: 0; min-width: 0;
  -gtk-icon-shadow: none;
}
.stain button.cap { min-width: 37px; min-height: 34px; border-radius: 4px; }
.stain button.cap:hover { background: #29292d; }
.stain button.close:hover { background: #ce0021; }
.stain button.readout { padding: 5px 0; }
.stain.split button.readout + button, .stain.draft button.readout + button {
  border-top: 1px solid #2c2c31;
}
.stain.split .caption, .stain.draft .caption {
  font-family: sans-serif; font-size: .94em; letter-spacing: 0; color: #bcbcc4; font-weight: 500;
}
.stain button.readout:hover .stat { color: #ff4866; }
.stain button.readout:hover .caption { color: #fafafa; }
.stain button.action {
  background: #111114; border: 1px solid #49494f; border-radius: 5px;
  min-height: 49px; padding: 0 24px; font-size: 1.1em; font-weight: 700;
}
.stain.split button.gear { min-width: 49px; padding: 0; }
.stain.weave button.action { border-radius: 30px; }
.stain button.action:hover { background: #252528; }
.stain button.action:active { background: #313135; }
.stain button.primary { background: #cf001f; color: #fff; border-color: transparent; }
.stain button.primary:hover { background: #e70027; }
.stain button.primary:active { background: #a50016; }
.stain button.action:disabled { background: #17171a; color: #a2a2a6; border-color: #313135; }
.stain dropdown > button {
  background: #111113; border: 1px solid #45454a; border-radius: 4px;
  min-width: 9.5em; padding: 6px 10px;
}
.stain.split dropdown > button {
  background: transparent; border-color: transparent; padding: 5px 2px 5px 6px;
  font-weight: 600; font-size: .95em; min-width: 0;
}
.stain dropdown > button:hover { background: #252528; }
.stain dropdown popover contents, .stain dropdown listview { background: #111113; color: #fafafa; }
.stain dropdown row:hover { background: #313135; }
.stain dropdown row:selected { background: #cf001f; color: #fff; }
.stain dropdown row image { margin-left: 8px; }
.stain scale { padding: 6px 8px; }
.stain scale trough, .stain scale highlight {
  border: 0; min-height: 5px; min-width: 0; border-radius: 0; margin: 0; padding: 0;
}
.stain scale trough { background: #525257; }
.stain scale slider {
  background: #fafafa; border: 2px solid #070709; box-shadow: none;
  min-width: 12px; min-height: 18px; margin: -9px -7px; border-radius: 2px;
}
.stain scale highlight { background: #ed0024; }
.stain button:focus-visible, .stain scale:focus-visible trough {
  outline: 2px solid #fafafa; outline-offset: 2px;
}
.stain button.readout:focus-visible, .stain button.cap:focus-visible { outline-offset: -2px; }
.stain scale:focus-visible trough { outline-offset: 6px; }
.stain.compact .bar { min-height: 34px; padding: 0 6px 0 15px; }
.stain.compact .page, .stain.compact .home { padding: 0 16px 14px; }
.stain.compact .page .actions, .stain.compact .home .actions { margin: 10px 0 0; }
.stain.compact .error { margin: -4px 16px 8px; font-size: .88em; }
.stain.compact .art { margin: 4px 0 8px; }
.stain.compact button.action { min-height: 38px; padding: 0 14px; }
.stain.compact.split button.gear { min-width: 38px; padding: 0; }
.stain.compact dropdown > button { padding: 3px 6px; min-width: 0; }
.stain.compact .heading { font-size: 1.45em; margin: 0; }
.stain.compact .hint { font-size: .8em; }
"""


def build_window(app, stain, player_env):
    import gi
    from gi.repository import Gdk, GLib, Gtk

    path = settings_path()
    settings = load_settings(path)
    window = Gtk.ApplicationWindow(application=app, title="Stain", icon_name=DESKTOP_ID,
                                   resizable=False, default_width=560)

    # GTK uses the D-Bus name on Wayland. Match stain.desktop after GTK maps.
    try:
        gi.require_version("GdkWayland", "4.0")
        from gi.repository import GdkWayland
    except (ImportError, ValueError):
        pass
    else:
        if isinstance(window.get_display(), GdkWayland.WaylandDisplay):
            window.connect_after("map", lambda w: w.get_surface().set_application_id(DESKTOP_ID))
    window.add_css_class("stain")
    monitors = window.get_display().get_monitors()
    areas = [screen.get_geometry() for screen in monitors]
    compact = any(area.height <= 540 for area in areas)
    if compact:
        window.add_css_class("compact")
    window.set_decorated(False)
    window.set_default_size(min(560, min((a.width for a in areas), default=560)),
                            min(428, min((a.height for a in areas), default=428)))
    horizontal, vertical = Gtk.Orientation.HORIZONTAL, Gtk.Orientation.VERTICAL
    center = Gtk.Align.CENTER
    hidpi = window.get_scale_factor()

    def column(spacing=0):
        return Gtk.Box(orientation=vertical, spacing=spacing)

    def label(text, style):
        item = Gtk.Label(label=text, xalign=0)
        item.add_css_class(style)
        return item

    def icon(key, size=18, color="#a5a4ac"):
        fill = color if key == "play" else "none"
        width = 0 if key == "play" else 1.9
        shape = (f'<path d="{SYMBOLS[key]}" fill="{fill}" stroke="{color}" '
                 f'stroke-width="{width}" stroke-linejoin="round" stroke-linecap="round"/>')
        image = Gtk.Image.new_from_paintable(texture(shape, size, size, "24 24", hidpi))
        image.set_pixel_size(size)
        return image

    def canvas(style, width=-1, height=-1):
        # Do not let an image's physical pixel dimensions set the window
        # minimum. GTK allocates the overlay in logical pixels on HiDPI.
        frame = Gtk.Overlay()
        frame.add_css_class(style)
        frame.set_child(Gtk.Box())
        frame.set_size_request(width, height)
        picture = Gtk.Picture(can_shrink=True, alternative_text="Stain")
        frame.add_overlay(picture)
        return frame, picture

    root = Gtk.Box()
    window.set_child(root)
    rail = Gtk.WindowHandle()
    stripe, mark = canvas("rail", 188)
    mark.set_paintable(texture(RAIL, 188, 426, "180.94 410", hidpi))
    if hasattr(Gtk, "ContentFit"):
        mark.set_content_fit(Gtk.ContentFit.COVER)
    platform = label("ROBLOX FOR LINUX", "platform")
    platform.set_halign(center)
    platform.set_valign(Gtk.Align.END)
    stripe.add_overlay(platform)
    rail.set_child(stripe)
    root.append(rail)

    body = column()
    body.set_hexpand(True)
    root.append(body)
    header = Gtk.WindowHandle()
    bar = Gtk.Box(spacing=9)
    bar.add_css_class("bar")
    header.set_child(bar)
    body.append(header)
    stamp, badge = canvas("badge", 32, 22)
    badge.set_paintable(texture(f'<path transform="translate(-12 -30)" d="{RIFT}" '
                                'fill="#ef0028"/>', 32, 22, "105 68", hidpi))
    bar.append(stamp)
    brand, small_word = canvas("brand", 98, 22)
    small_word.set_paintable(texture(WORD, 98, 22, "255 56", hidpi))
    bar.append(brand)
    eyebrow = label("ROBLOX FOR LINUX", "eyebrow")
    version = label(VERSION, "version")
    bar.append(eyebrow)
    bar.append(version)
    bar.append(Gtk.Box(hexpand=True))
    tools = Gtk.Box(valign=center, spacing=2)
    bar.append(tools)
    for name in ("minimize", "close"):
        cap = Gtk.Button(tooltip_text=name.capitalize())
        cap.add_css_class("cap")
        cap.add_css_class(name)
        cap.set_child(icon(name, 16, "#dedee3"))
        cap.update_property([Gtk.AccessibleProperty.LABEL], [name.capitalize()])
        cap.connect("clicked", lambda button, operation=name: getattr(button.get_root(), operation)())
        tools.append(cap)

    stack = Gtk.Stack(vexpand=True)
    stack.add_css_class("pages")
    body.append(stack)
    feedback = Gtk.Label(visible=False, wrap=True, max_width_chars=48, xalign=0,
                         accessible_role=Gtk.AccessibleRole.ALERT)
    feedback.add_css_class("error")
    body.append(feedback)

    def actions(page, primary, secondary, primary_icon=None, secondary_icon=None):
        row = Gtk.Box(spacing=11)
        row.add_css_class("actions")
        page.append(row)
        buttons = []
        for name, key in ((primary, primary_icon), (secondary, secondary_icon)):
            button = Gtk.Button()
            button.add_css_class("action")
            if name == primary:
                button.add_css_class("primary")
                button.set_hexpand(True)
            content = Gtk.Box(spacing=8, halign=center)
            if key:
                content.append(icon(key, 21 if key == "gear" else 16, "#fff"))
            text = Gtk.Label(label="_" + name, use_underline=True, mnemonic_widget=button)
            content.append(text)
            button.set_child(content)
            row.append(button)
            buttons.append(button)
        return buttons

    home = column()
    home.add_css_class("page")
    home.add_css_class("home")
    stack.add_child(home)
    stage = column()
    stage.set_vexpand(True)
    home.append(stage)
    frame, hero = canvas("art")
    stage.append(frame)
    status_view = Gtk.Stack(hhomogeneous=False, vhomogeneous=False)
    stage.append(status_view)
    summary = Gtk.Box()
    summary.add_css_class("summary")
    status_view.add_child(summary)
    readings = []

    def stat(name):
        button = Gtk.Button()
        button.add_css_class("readout")
        button.set_tooltip_text(name)
        cell = Gtk.Box(valign=center)
        glyph = icon(name)
        caption = label(name, "caption")
        value = label("", "stat")
        chevron = icon("right", 13, "#9999a2")
        for widget in (glyph, caption, value, chevron):
            cell.append(widget)
        button.set_child(cell)
        summary.append(button)
        readings.append((button, cell, glyph, caption, value, chevron, name))
        return value

    rate_stat = stat("FPS target")
    scale_stat = stat("Render scale")
    mode_stat = stat("Recording")
    arrow_stat = stat("Arrow keys")
    installing = Gtk.Box(spacing=10, valign=center, halign=center,
                         accessible_role=Gtk.AccessibleRole.STATUS)
    installing.add_css_class("installing")
    installing.append(Gtk.Spinner(spinning=True, valign=center))
    installing.append(Gtk.Label(label="Downloading and verifying Roblox…", wrap=True,
                                 css_classes=["stat"]))
    status_view.add_child(installing)
    launch, edit = actions(home, "Open", "Settings", "play", "gear")
    edit.add_css_class("gear")
    edit.set_tooltip_text("Settings")
    edit.update_property([Gtk.AccessibleProperty.LABEL], ["Settings"])

    preferences = column()
    preferences.add_css_class("page")
    stack.add_child(preferences)
    heading = label("Settings", "heading")
    preferences.append(heading)
    fields = column()
    fields.set_homogeneous(True)
    fields.set_vexpand(True)
    preferences.append(fields)
    notes = []

    def setting(name, hint, control, accessory=None):
        row = Gtk.Box(spacing=10)
        row.add_css_class("field")
        description = column(2)
        description.set_hexpand(True)
        description.set_valign(center)
        title = label(name, "setting")
        title.set_mnemonic_widget(control)
        description.append(title)
        note = label("", "hint")
        notes.append(note)
        description.append(note)
        row.append(description)
        accessory = accessory or control
        accessory.set_valign(center)
        row.append(accessory)
        fields.append(row)

        def set_hint(control, text):
            note.set_label(text)
            control.set_tooltip_text(text)
            control.update_property([Gtk.AccessibleProperty.DESCRIPTION], [text])

        set_hint(control, hint)
        return set_hint

    fps = Gtk.DropDown.new_from_strings(["In-game" if not n else f"{n:,} FPS" for n in FPS_TARGETS])
    setting("FPS target", f"Up to {FPS_TARGETS[-1]:,} FPS. Actual rates vary.", fps)
    value = label("", "value")
    value.set_width_chars(5)
    value.set_xalign(1)
    scale = Gtk.Scale.new_with_range(horizontal, MIN_SCALE, 100, 1)
    scale.set_round_digits(0)
    scale.set_hexpand(True)
    slider = Gtk.Box(spacing=4)
    slider.append(scale)
    slider.append(value)

    def show_percent(slider):
        percent = f"{slider.get_value():.0f}%"
        value.set_label(percent)
        slider.update_property([Gtk.AccessibleProperty.VALUE_TEXT], [percent])

    scale.connect("value-changed", show_percent)
    show_percent(scale)
    setting("Render scale", "Lower values render fewer pixels on Wayland.", scale, slider)

    def choice(name, options):
        choices, hints = zip(*options.values())
        control = Gtk.DropDown.new_from_strings(choices)
        show_hint = setting(name, hints[0], control)
        control.connect("notify::selected", lambda c, _: show_hint(c, hints[c.get_selected()]))
        return control

    resolution = choice("Resolution", RESOLUTION_MODES)
    recording = choice("Performance data", RECORDINGS)
    arrows = choice("Left/right arrows", ARROW_MODES)
    theme = Gtk.DropDown.new_from_strings([name.title() for name in THEMES])
    setting("Theme", "Change the look of the launcher.", theme)
    save, cancel = actions(preferences, "Save", "Cancel")

    default_view = (-.53, .31)
    view = default_view

    def draw_draft(yaw, tilt):
        hero.set_paintable(texture(wireframe(yaw, tilt), 244, 242, "244 242", hidpi))

    def rotate(gesture, dx, dy, finished):
        nonlocal view
        if not frame.has_css_class("wireframe"):
            return
        yaw = view[0] + dx * .014
        tilt = max(-1.3, min(1.3, view[1] - dy * .011))
        draw_draft(yaw, tilt)
        if finished:
            view = yaw, tilt

    def reset(_gesture, count, _x, _y):
        nonlocal view
        if count == 2 and frame.has_css_class("wireframe"):
            view = default_view
            draw_draft(*view)

    drag = Gtk.GestureDrag()
    drag.connect("drag-update", rotate, False)
    drag.connect("drag-end", rotate, True)
    frame.add_controller(drag)
    tap = Gtk.GestureClick()
    tap.connect("pressed", reset)
    frame.add_controller(tap)

    def style_home():
        name = settings.theme
        split, draft, waves = name == "split", name == "draft", name == "weave"
        rows = split or draft
        for style in THEMES:
            window.remove_css_class(style)
        window.add_css_class(name)
        rail.set_visible(split)
        stamp.set_visible(draft or waves)
        brand.set_visible(draft)
        version.set_visible(rows)
        eyebrow.set_visible(not rows)
        edit.get_child().get_last_child().set_visible(not split)
        feedback.set_max_width_chars(28 if split else 48)
        for note in notes:
            note.set_visible(not split and not compact)
        slider.set_size_request(158 if split else 186, -1)
        stage.set_orientation(horizontal if draft else vertical)
        stage.set_spacing(24 if draft else 0)
        status_view.set_vexpand(rows)
        status_view.set_hexpand(draft)
        status_view.set_halign(center if waves else Gtk.Align.FILL)
        summary.set_orientation(vertical if rows else horizontal)
        summary.set_homogeneous(not waves)
        summary.set_spacing(24 if waves else 0)
        for button, cell, glyph, caption, value, chevron, title in readings:
            button.set_visible(title != "Arrow keys" or draft)
            cell.set_orientation(horizontal if rows or waves else vertical)
            cell.set_spacing(8 if rows or waves else 4)
            glyph.set_visible(rows or waves)
            caption.set_visible(not waves)
            caption.set_label(title if rows else title.upper())
            caption.set_hexpand(rows)
            value.set_wrap(compact)
            chevron.set_visible(rows)

        frame.set_vexpand(not split)
        frame.set_halign(Gtk.Align.START if split else Gtk.Align.FILL)
        frame.set_can_target(draft)
        frame.set_cursor_from_name("grab" if draft else None)
        frame.set_tooltip_text("Drag to turn · Double-click to reset" if draft else None)
        frame.remove_css_class("wireframe")
        frame.get_child().set_size_request(-1, -1)
        if split:
            frame.set_size_request(-1, -1)
            frame.get_child().set_size_request(180 if compact else 207, 40 if compact else 45)
            hero.set_paintable(texture(WORD, 207, 45, "255 56", hidpi))
        elif draft:
            frame.add_css_class("wireframe")
            frame.set_size_request(208 if compact else 220, -1)
            draw_draft(*view)
        else:
            frame.set_size_request(-1, 76 if compact else 120)
            if waves:
                hero.set_paintable(texture(weave(), 560, 210, "560 210", hidpi))
            elif name == "afterimage":
                hero.set_paintable(texture(afterimage(), 560, 200, "560 200", hidpi))
            else:
                logo = Path(__file__).with_name("launcher.svg")
                if not logo.is_file() and logo.parent.name == "tools":
                    logo = logo.parents[1] / "packaging" / "launcher.svg"
                hero.set_filename(str(logo))

    def show_home(*_):
        feedback.set_visible(False)
        rate_stat.set_label(f"{settings.fps:,} FPS" if settings.fps else "In-game")
        scale_stat.set_label(f"{settings.scale}%")
        mode_stat.set_label(RECORDINGS[settings.mode][0])
        arrow_stat.set_label(ARROW_MODES[settings.arrows][0])
        for button, _, _, _, value, _, title in readings:
            button.update_property([Gtk.AccessibleProperty.LABEL], [f"{title}, {value.get_text()}"])
        stack.set_visible_child(home)
        window.set_default_widget(launch)
        launch.grab_focus()

    def show_settings(focus=fps):
        feedback.set_visible(False)
        fps.set_selected(FPS_TARGETS.index(settings.fps))
        scale.set_value(settings.scale)
        recording.set_selected(MODES.index(settings.mode))
        arrows.set_selected(ARROWS.index(settings.arrows))
        theme.set_selected(THEMES.index(settings.theme))
        resolution.set_selected(RESOLUTIONS.index(settings.resolution))
        stack.set_visible_child(preferences)
        window.set_default_widget(save)
        focus.grab_focus()

    def error(message):
        feedback.set_label(message)
        feedback.set_visible(True)

    def apply(*_):
        nonlocal settings
        updated = Settings(round(scale.get_value()), FPS_TARGETS[fps.get_selected()],
                           MODES[recording.get_selected()], ARROWS[arrows.get_selected()],
                           THEMES[theme.get_selected()], RESOLUTIONS[resolution.get_selected()])
        try:
            save_settings(path, updated)
        except OSError:
            error("Could not save settings. Check folder permissions.")
            return
        changed = settings.theme != updated.theme
        settings = updated
        if changed:
            style_home()
        show_home()


    def play():
        # Replacing this process leaves no launcher event loop running during play.
        try:
            os.execve(stain, settings.command(stain), player_env)
        except OSError:
            error("Could not open Stain. Check the installation.")

    def start(*_):
        try:
            missing = needs_download()
        except ValueError as exc:
            error(str(exc))
            return
        if not missing:
            play()
            return

        # Let the launcher own the first sync so a long download has visible
        # progress and a failed install can be retried without reopening it.
        import subprocess
        import tempfile

        # Polling a child with an undrained stderr pipe can block the installer.
        # Keep its diagnostics private and let sync proceed even without temp space.
        try:
            log = tempfile.TemporaryFile()
        except OSError:
            log = None
        try:
            process = subprocess.Popen([stain, "sync"], env=player_env, start_new_session=True,
                                       stderr=log if log is not None else subprocess.DEVNULL)
        except OSError:
            if log is not None:
                log.close()
            error("Could not start the installer. Check the Stain installation.")
            return
        feedback.set_visible(False)
        status_view.set_visible_child(installing)
        launch.set_sensitive(False)
        edit.set_sensitive(False)

        cancelled = False

        def disconnect():
            app.disconnect(remove_handler)
            app.disconnect(shutdown_handler)
            if log is not None:
                log.close()

        def closing(_app, removed=window):
            nonlocal cancelled
            if removed != window:
                return
            cancelled = True
            disconnect()
            # Stop both the launcher command and the updater it started.
            import signal
            if process.poll() is None:
                try:
                    os.killpg(process.pid, signal.SIGTERM)
                except ProcessLookupError:
                    pass

        def check():
            status = process.poll()
            if status is None:
                return GLib.SOURCE_CONTINUE
            # A new activation can keep the app alive after this window closes.
            if cancelled:
                return GLib.SOURCE_REMOVE
            message = install_error(log) if status != 0 else None
            disconnect()
            status_view.set_visible_child(summary)
            launch.set_sensitive(True)
            edit.set_sensitive(True)
            launch.grab_focus()
            if status == 0:
                play()
            else:
                error(message)
            return GLib.SOURCE_REMOVE

        # A window can be destroyed without close-request. A request
        # can also be refused, leaving the same window and install alive.
        remove_handler = app.connect("window-removed", closing)
        shutdown_handler = app.connect("shutdown", closing)
        GLib.timeout_add(200, check)

    def escape(*_):
        if stack.get_visible_child() == preferences:
            show_home()
        else:
            window.close()
        return True

    # GTK delivers keyboard clicks after a short animation. A queued
    # click expires if its button disappears, even on a quick round trip.
    pending = {}

    def activated(button):
        pending[button] = True

    def invalidate(button, *_):
        if button in pending:
            pending[button] = False

    def clicked(button, action):
        if pending.pop(button, True) and button.get_mapped() and button.is_sensitive():
            action()

    handlers = [(launch, start), (edit, show_settings), (save, apply), (cancel, show_home)]
    for reading, target in zip(readings, (fps, scale, recording, arrows)):
        handlers.append((reading[0], lambda control=target: show_settings(control)))
    for button, action in handlers:
        button.connect("activate", activated)
        button.connect("unmap", invalidate)
        button.connect("notify::sensitive", invalidate)
        button.connect("clicked", clicked, action)

    # The two pages place buttons at the same coordinates. Keep a
    # double-click on Save from also pressing Open on the new page.
    last_press = None

    def pressed(gesture, _count, x, y):
        nonlocal last_press
        page = stack.get_visible_child()
        now = gesture.get_current_event_time()
        if last_press:
            previous, before, px, py = last_press
            limits = window.get_settings().props
            if (page != previous and (now - before) % (1 << 32) <= limits.gtk_double_click_time
                    and max(abs(x - px), abs(y - py)) <= limits.gtk_double_click_distance):
                gesture.set_state(Gtk.EventSequenceState.CLAIMED)
                return
        last_press = page, now, x, y

    clicks = Gtk.GestureClick()
    clicks.set_propagation_phase(Gtk.PropagationPhase.CAPTURE)
    clicks.connect("pressed", pressed)
    stack.add_controller(clicks)
    # Holding the key that saves must not also launch the player on
    # the next page. Let navigation and slider keys repeat normally.
    held = set()

    def key_down(_controller, key, code, state):
        if code in held:
            return True
        if (key in (Gdk.KEY_Return, Gdk.KEY_KP_Enter, Gdk.KEY_ISO_Enter,
                    Gdk.KEY_space, Gdk.KEY_KP_Space, Gdk.KEY_Escape)
                or state & Gdk.ModifierType.ALT_MASK):
            held.add(code)
        return False

    def guard_keys(widget):
        keyboard = Gtk.EventControllerKey()
        keyboard.set_propagation_phase(Gtk.PropagationPhase.CAPTURE)
        keyboard.connect("key-pressed", key_down)
        keyboard.connect("key-released", lambda _, key, code, state: held.discard(code))
        widget.add_controller(keyboard)

    # Each dropdown popup receives keys on its own surface. Keep Enter
    # and Escape held until release even when the first press closes it.
    popups = set()

    def watch_popup(win, _):
        focus = win.get_focus()
        native = focus and focus.get_native()
        if isinstance(native, Gtk.Popover) and native not in popups:
            popups.add(native)
            guard_keys(native)

    def lost_focus(win, _):
        # Opening a popup can deactivate the window for part of a frame.
        if not win.is_active():
            GLib.idle_add(lambda: None if win.is_active() else held.clear())

    guard_keys(window)
    window.connect("notify::focus-widget", watch_popup)
    window.connect("notify::is-active", lost_focus)
    keys = Gtk.ShortcutController()
    keys.add_shortcut(Gtk.Shortcut.new(Gtk.ShortcutTrigger.parse_string("Escape"),
                                      Gtk.CallbackAction.new(escape)))
    window.add_controller(keys)

    # Another activation can keep the application alive. Break the signal
    # and controller callbacks that would retain the entire closed window.
    def release(application, removed):
        if removed == window:
            window.remove_controller(keys)
            frame.remove_controller(tap)
            frame.remove_controller(drag)
            stack.remove_controller(clicks)
            for button, _ in handlers:
                button.disconnect_by_func(clicked)
            pending.clear()
            application.disconnect(release_handler)

    release_handler = app.connect("window-removed", release)
    style_home()
    show_home()
    if areas:
        # Keep controls accessible with small displays or enlarged system text.
        width = window.measure(horizontal, -1).minimum
        height = window.measure(vertical, width).minimum
        if any(a.width < width or a.height < height + 55 for a in areas):
            if not compact:
                compact = True
                window.add_css_class("compact")
                style_home()
            heading.set_visible(False)
            stack.set_vhomogeneous(False)
    return window


def main(stain):
    try:
        import gi
        gi.require_version("Gtk", "4.0")
        # A small static window needs no graphics driver or shader cache. Leave
        # explicit GTK renderer choices alone and keep our defaults out of play.
        player_env = os.environ.copy()
        if "GSK_RENDERER" not in player_env:
            os.environ["GSK_RENDERER"] = "cairo"
            os.environ.setdefault("GDK_DISABLE", "gl,vulkan")
        from gi.repository import Gtk, Gdk, GLib
    except (ImportError, ValueError):
        print("Stain requires GTK 4 and PyGObject. Run 'stain play' to skip the launcher.",
              file=sys.stderr)
        return 1

    GLib.set_prgname(DESKTOP_ID)
    GLib.set_application_name("Stain")
    display = Gdk.Display.get_default()
    if not display:
        print("Stain needs a display to show the launcher.", file=sys.stderr)
        return 1

    def activate(app):
        window = app.get_active_window() or build_window(app, stain, player_env)
        window.present()

    provider = Gtk.CssProvider()
    provider.load_from_data(STYLE.encode())
    Gtk.StyleContext.add_provider_for_display(
        display, provider, Gtk.STYLE_PROVIDER_PRIORITY_APPLICATION)
    app = Gtk.Application(application_id=os.environ.get("FLATPAK_ID") or "org.stain.Launcher")
    app.connect("activate", activate)
    return app.run(["stain"])


if __name__ == "__main__":
    if len(sys.argv) != 2 or not os.path.isabs(sys.argv[1]):
        sys.exit("Usage: launcher.py /path/to/stain")
    sys.exit(main(sys.argv[1]))
