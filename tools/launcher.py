#!/usr/bin/python3
"""Stain's desktop launch screen. Only Open starts a player process."""

import json
import os
from pathlib import Path
import sys
import tempfile
from typing import NamedTuple


MIN_SCALE = 25
DESKTOP_ID = os.environ.get("FLATPAK_ID") or "stain"
FPS_TARGETS = (0, 60, 90, 120, 144, 165, 240, 360, 480, 1000, 2000)
RECORDINGS = {
    "play": ("Off", "Local CPU and frame timing."),
    "meter": ("Frame meter", "View FPS with “stain report”."),
    "profile": ("Detailed profile", "View details with “stain analyze”."),
}
MODES = tuple(RECORDINGS)


class Settings(NamedTuple):
    scale: int = 100
    fps: int = 0
    mode: str = "play"

    def valid(self):
        return (type(self.scale) is int and MIN_SCALE <= self.scale <= 100
                and type(self.fps) is int and self.fps in FPS_TARGETS
                and type(self.mode) is str and self.mode in MODES)

    def command(self, stain):
        if not self.valid():
            raise ValueError("Invalid launch settings")
        argv = [stain, self.mode, "--scale", str(self.scale)]
        if self.fps:
            argv.extend(["--fps", str(self.fps)])
        return argv


def settings_path():
    base = Path(os.environ.get("XDG_CONFIG_HOME", ""))
    if not base.is_absolute():
        base = Path.home() / ".config"
    return base / "stain" / "launcher.json"


def needs_download(stain):
    # Only the two portable packages include a self-contained verifier.
    data = Path(os.environ.get("XDG_DATA_HOME") or Path.home() / ".local/share")
    return (Path(stain).with_name("verify-android").is_dir()
            and not (data / "stain/packages/current").exists())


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
    if not settings.valid():
        raise ValueError("Invalid launch settings")
    path.parent.mkdir(mode=0o700, parents=True, exist_ok=True)
    # Replace the file in one operation, even if two open windows save together.
    with tempfile.TemporaryDirectory(dir=path.parent) as folder:
        staged = Path(folder) / path.name
        staged.write_text(json.dumps(settings._asdict()) + "\n", encoding="utf-8")
        staged.chmod(0o600)
        staged.replace(path)


STYLE = """
window.stain, .stain headerbar { background: #171515; color: #fff9ec; }
window.stain.solid-csd { border: 1px solid #514948; box-shadow: none; }
.stain headerbar { min-height: 38px; box-shadow: none; border: 0; padding: 2px 8px; }
.stain windowcontrols button { color: #fff9ec; }
.stain .page { padding: 0 30px 28px; }
.stain.compact .page { padding-bottom: 16px; }
.stain .title { font-size: 4.6em; font-weight: 900; font-style: italic; }
.stain .subtitle { font-size: 1.22em; color: #e7dfd7; }
.stain .summary { color: #d9d1c9; font-weight: 500; }
.stain .error { color: #ff967a; font-weight: 600; margin: -8px 30px 24px; }
.stain.compact .error { margin-bottom: 12px; }
.stain .heading { font-weight: 800; font-size: 1.65em; }
.stain .setting { font-weight: 700; font-size: 1.07em; }
.stain .hint { color: #c4bcb7; }
.stain .value { color: #ff886a; font-weight: 700; }
.stain button.action {
  background: #292626; color: #fff9ec; border: 1px solid #796e6a; border-radius: 12px;
  min-height: 46px; padding: 0 20px; font-size: 1.12em; font-weight: 700;
  box-shadow: none; text-shadow: none; -gtk-icon-shadow: none;
}
.stain button.action:hover { background: #393433; }
.stain button.action:active { background: #484140; }
.stain button.primary { background: #ff5834; color: #180d09; border-color: transparent; }
.stain button.primary:hover { background: #ff7454; }
.stain button.primary:active { background: #ed4723; }
.stain dropdown button {
  background: #292626; color: #fff9ec; border: 1px solid #796e6a;
  box-shadow: none; text-shadow: none; border-radius: 9px; min-width: 8.9em;
}
.stain dropdown button:hover { background: #393433; }
.stain dropdown popover contents, .stain dropdown listview { background: #292626; color: #fff9ec; }
.stain dropdown row:hover { background: #484140; }
.stain dropdown row:selected { background: #ff5834; color: #180d09; }
.stain dropdown row image { margin-left: 8px; }
.stain scale { padding: 6px 10px; }
.stain scale trough, .stain scale highlight {
  border: 0; min-height: 6px; border-radius: 6px; margin: 0;
}
.stain scale trough { background: #796e6a; }
.stain scale slider {
  background: #fff9ec; border: 2px solid #171515; box-shadow: none;
  min-width: 18px; min-height: 18px; margin: -8px;
}
.stain scale highlight { background: #ff5834; }
.stain button:focus-visible, .stain scale:focus-visible trough {
  outline: 2px solid #fff9ec; outline-offset: 3px;
}
.stain scale:focus-visible trough { outline-offset: 6px; }
"""


def build_window(app, stain, player_env):
    import gi
    from gi.repository import GLib, Gtk

    path = settings_path()
    settings = load_settings(path)
    window = Gtk.ApplicationWindow(application=app, title="Stain", icon_name=DESKTOP_ID,
                                   resizable=False, default_width=500)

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
    compact = any(screen.get_geometry().height <= 480 for screen in monitors)
    if compact:
        window.add_css_class("compact")
    header = Gtk.HeaderBar()
    header.set_title_widget(Gtk.Label())
    window.set_titlebar(header)

    def column(spacing=0):
        return Gtk.Box(orientation=Gtk.Orientation.VERTICAL, spacing=spacing)

    def label(text, style):
        item = Gtk.Label(label=text, xalign=0)
        item.add_css_class(style)
        return item

    body = column()
    stack = Gtk.Stack()
    body.append(stack)
    feedback = Gtk.Label(visible=False, wrap=True, max_width_chars=48, xalign=0,
                         accessible_role=Gtk.AccessibleRole.ALERT)
    feedback.add_css_class("error")
    body.append(feedback)
    window.set_child(body)

    def actions(page, primary, secondary, primary_icon, secondary_icon):
        row = Gtk.Box(spacing=12)
        page.append(row)
        buttons = []
        for name, icon in ((primary, primary_icon), (secondary, secondary_icon)):
            button = Gtk.Button()
            button.add_css_class("action")
            if name == primary:
                button.add_css_class("primary")
                button.set_hexpand(True)
            content = Gtk.Box(spacing=8, halign=Gtk.Align.CENTER)
            if icon:
                content.append(Gtk.Image.new_from_icon_name(icon))
            text = Gtk.Label(label="_" + name, use_underline=True, mnemonic_widget=button)
            content.append(text)
            button.set_child(content)
            row.append(button)
            buttons.append(button)
        return buttons

    home = column(12 if compact else 20)
    home.add_css_class("page")
    stack.add_child(home)
    hero = Gtk.Box(spacing=18, vexpand=True, valign=Gtk.Align.CENTER)
    home.append(hero)
    brand = column()
    brand.set_valign(Gtk.Align.CENTER)
    brand.set_hexpand(True)
    brand.append(label("Stain", "title"))
    brand.append(label("Roblox for Linux", "subtitle"))
    hero.append(brand)
    logo = Path(__file__).with_name("launcher.svg")
    if not logo.is_file() and logo.parent.name == "tools":
        logo = logo.parents[1] / "packaging" / "stain.svg"
    stamp = (Gtk.Image.new_from_file(str(logo)) if logo.is_file()
             else Gtk.Image.new_from_icon_name(DESKTOP_ID))
    stamp.set_pixel_size(144 if compact else 176)
    hero.append(stamp)
    summary = label("", "summary")
    home.append(summary)
    installing = Gtk.Box(spacing=10, visible=False)
    installing.append(Gtk.Spinner(spinning=True))
    installing.append(label("Downloading and verifying Roblox…", "summary"))
    home.append(installing)
    launch, edit = actions(home, "Open", "Settings", "media-playback-start-symbolic",
                           "applications-system-symbolic")

    preferences = column(8 if compact else 16)
    preferences.add_css_class("page")
    stack.add_child(preferences)
    preferences.append(label("Settings", "heading"))

    def setting(name, hint, control, accessory=None):
        row = Gtk.Box(spacing=18, vexpand=True)
        description = column(3)
        description.set_hexpand(True)
        title = label(name, "setting")
        title.set_mnemonic_widget(control)
        description.append(title)
        note = label("", "hint")
        description.append(note)
        row.append(description)
        accessory = accessory or control
        accessory.set_valign(Gtk.Align.CENTER)
        row.append(accessory)
        preferences.append(row)

        def set_hint(text):
            note.set_label(text)
            control.update_property([Gtk.AccessibleProperty.DESCRIPTION], [text])

        set_hint(hint)
        return set_hint

    fps = Gtk.DropDown.new_from_strings(["In-game" if not n else f"{n} FPS" for n in FPS_TARGETS])
    setting("FPS target", "Up to 2,000 FPS. Actual rates vary.", fps)
    value = label("", "value")
    value.set_width_chars(5)
    value.set_xalign(1)
    scale = Gtk.Scale.new_with_range(Gtk.Orientation.HORIZONTAL, MIN_SCALE, 100, 1)
    scale.set_round_digits(0)

    def show_percent(slider):
        percent = f"{slider.get_value():.0f}%"
        value.set_label(percent)
        slider.update_property([Gtk.AccessibleProperty.VALUE_TEXT], [percent])

    scale.connect("value-changed", show_percent)
    show_percent(scale)
    setting("Render scale", "Lower values render fewer pixels on Wayland.", scale, value)
    preferences.append(scale)
    choices, hints = zip(*RECORDINGS.values())
    recording = Gtk.DropDown.new_from_strings(choices)
    show_hint = setting("Performance data", hints[0], recording)
    recording.connect("notify::selected", lambda r, _: show_hint(hints[r.get_selected()]))
    save, cancel = actions(preferences, "Save", "Cancel", None, None)

    def show_home(*_):
        feedback.set_visible(False)
        limit = f"{settings.fps} FPS target" if settings.fps else "In-game FPS"
        mode = "Recording off" if settings.mode == "play" else RECORDINGS[settings.mode][0]
        summary.set_label(f"{settings.scale}% scale    ·    {limit}    ·    {mode}")
        stack.set_visible_child(home)
        window.set_default_widget(launch)
        launch.grab_focus()

    def show_settings(*_):
        feedback.set_visible(False)
        fps.set_selected(FPS_TARGETS.index(settings.fps))
        scale.set_value(settings.scale)
        recording.set_selected(MODES.index(settings.mode))
        stack.set_visible_child(preferences)
        window.set_default_widget(save)
        fps.grab_focus()

    def error(message):
        feedback.set_label(message)
        feedback.set_visible(True)

    def apply(*_):
        nonlocal settings
        updated = Settings(round(scale.get_value()), FPS_TARGETS[fps.get_selected()],
                           MODES[recording.get_selected()])
        try:
            save_settings(path, updated)
        except OSError:
            error("Could not save settings. Check folder permissions.")
            return
        settings = updated
        show_home()

    def play():
        # Replacing this process leaves no launcher event loop running during play.
        try:
            os.execve(stain, settings.command(stain), player_env)
        except OSError:
            error("Could not open Stain. Check the installation.")

    def start(*_):
        if not needs_download(stain):
            play()
            return

        # Let the launcher own the first sync so a long download has visible
        # progress and a failed install can be retried without reopening it.
        import subprocess
        try:
            process = subprocess.Popen([stain, "sync"], env=player_env, start_new_session=True)
        except OSError:
            error("Could not start the installer. Check the Stain installation.")
            return
        feedback.set_visible(False)
        summary.set_visible(False)
        installing.set_visible(True)
        launch.set_sensitive(False)
        edit.set_sensitive(False)

        def closing(*_):
            # Stop both the launcher command and the updater it started.
            import signal
            if process.poll() is None:
                try:
                    os.killpg(process.pid, signal.SIGTERM)
                except ProcessLookupError:
                    pass
            return False

        def check():
            status = process.poll()
            if status is None:
                return GLib.SOURCE_CONTINUE
            window.disconnect(close_handler)
            installing.set_visible(False)
            summary.set_visible(True)
            launch.set_sensitive(True)
            edit.set_sensitive(True)
            launch.grab_focus()
            if status == 0:
                play()
            else:
                error("Roblox installation failed. Check your connection and disk space, then press Open to retry.")
            return GLib.SOURCE_REMOVE

        close_handler = window.connect("close-request", closing)
        GLib.timeout_add(200, check)

    def escape(*_):
        if stack.get_visible_child() == preferences:
            show_home()
        else:
            window.close()
        return True

    launch.connect("clicked", start)
    edit.connect("clicked", show_settings)
    save.connect("clicked", apply)
    cancel.connect("clicked", show_home)
    keys = Gtk.ShortcutController()
    keys.add_shortcut(Gtk.Shortcut.new(Gtk.ShortcutTrigger.parse_string("Escape"),
                                      Gtk.CallbackAction.new(escape)))
    window.add_controller(keys)
    show_home()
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
