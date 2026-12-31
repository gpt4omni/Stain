#!/usr/bin/python3
"""Stain's desktop launch screen. Only Open starts a player process."""

import json
import os
from pathlib import Path
import stat
import sys
from typing import NamedTuple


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

    def valid(self):
        return (type(self.scale) is int and MIN_SCALE <= self.scale <= 100
                and type(self.fps) is int and self.fps in FPS_TARGETS
                and type(self.mode) is str and self.mode in MODES
                and type(self.arrows) is str and self.arrows in ARROWS)

    def command(self, stain):
        if not self.valid():
            raise ValueError("Invalid launch settings")
        argv = [stain, self.mode, "--scale", str(self.scale)]
        if self.fps:
            argv.extend(["--fps", str(self.fps)])
        if self.arrows == "game":
            argv.extend(["--arrows", "game"])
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


STYLE = """
window.stain, .stain headerbar { background: #000; color: #fafafa; }
window.stain.solid-csd { border: 1px solid #383838; box-shadow: none; }
.stain headerbar { min-height: 38px; box-shadow: none; border: 0; padding: 2px 8px; }
.stain windowcontrols button { color: #fafafa; }
.stain .page { padding: 0 30px 28px; }
.stain.compact .page { padding: 0 14px 14px; }
.stain .eyebrow, .stain .caption {
  font-family: monospace; font-size: 0.79em; letter-spacing: 1.3px; font-weight: 600;
  color: #adadb4;
}
.stain .eyebrow { margin-left: 20px; color: #dedee1; }
.stain.compact .eyebrow { margin-left: 4px; }
.stain .summary {
  margin: 0 30px; border-top: 1px solid #323234; padding-top: 18px;
}
.stain .stat { color: #fff; font-weight: 700; font-size: 1.12em; }
.stain .home .actions { margin: 0 30px 28px; }
.stain.compact .home .actions { margin: 0 14px 14px; }
.stain.compact .summary { padding-top: 12px; margin: 0 14px; }
.stain button.action:disabled { background: #17171a; color: #a2a2a6; border-color: #313135; }
.stain .error { color: #ff8896; font-weight: 600; margin: -8px 30px 24px; }
.stain.compact .error { margin: -8px 14px 8px; }
.stain .heading { font-weight: 900; font-size: 1.85em; letter-spacing: -1px; }
.stain .setting { font-weight: 700; font-size: 1.07em; }
.stain .hint { color: #b4b4ba; }
.stain.large-text .hint, .stain.large-text .error { font-size: 0.8em; }
.stain .value { color: #ff465d; font-weight: 700; }
.stain button.action {
  background: #111113; color: #fafafa; border: 1px solid #525257; border-radius: 4px;
  min-height: 48px; padding: 0 25px; font-size: 1.12em; font-weight: 700;
  box-shadow: none; text-shadow: none; -gtk-icon-shadow: none;
}
.stain button.action:hover { background: #252528; }
.stain button.action:active { background: #313135; }
.stain button.primary { background: #cd001b; color: #fff; border-color: transparent; }
.stain button.primary:hover { background: #df0020; }
.stain button.primary:active { background: #a50016; }
.stain dropdown button {
  background: #111113; color: #fafafa; border: 1px solid #525257;
  box-shadow: none; text-shadow: none; border-radius: 4px; min-width: 9em; padding: 4px 10px;
}
.stain.compact dropdown button { min-width: 8em; }
.stain dropdown button:hover { background: #252528; }
.stain dropdown popover contents, .stain dropdown listview { background: #111113; color: #fafafa; }
.stain dropdown row:hover { background: #313135; }
.stain dropdown row:selected { background: #cd001b; color: #fff; }
.stain dropdown row image { margin-left: 8px; }
.stain scale { padding: 6px 10px; }
.stain scale trough, .stain scale highlight {
  border: 0; min-height: 5px; border-radius: 0; margin: 0;
}
.stain scale trough { background: #525257; }
.stain scale slider {
  background: #fafafa; border: 2px solid #000; box-shadow: none;
  min-width: 12px; min-height: 20px; margin: -10px -7px; border-radius: 2px;
}
.stain scale highlight { background: #ed0024; }
.stain button:focus-visible, .stain scale:focus-visible trough {
  outline: 2px solid #fafafa; outline-offset: 3px;
}
.stain scale:focus-visible trough { outline-offset: 6px; }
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
    header = Gtk.HeaderBar()
    header.set_title_widget(Gtk.Label())
    window.set_titlebar(header)

    def column(spacing=0):
        return Gtk.Box(orientation=Gtk.Orientation.VERTICAL, spacing=spacing)

    def label(text, style):
        item = Gtk.Label(label=text, xalign=0)
        item.add_css_class(style)
        return item

    header.pack_start(label("ROBLOX FOR LINUX", "eyebrow"))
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
        row.add_css_class("actions")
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
    home.add_css_class("home")
    stack.add_child(home)
    logo = Path(__file__).with_name("launcher.svg")
    if not logo.is_file() and logo.parent.name == "tools":
        logo = logo.parents[1] / "packaging" / "launcher.svg"
    hero = Gtk.Picture.new_for_filename(str(logo))
    hero.set_alternative_text("Stain")
    hero.set_can_shrink(True)
    hero.set_size_request(-1, 120 if compact else 200)
    hero.set_vexpand(True)
    home.append(hero)
    status_view = Gtk.Stack()
    home.append(status_view)
    summary = Gtk.Box(homogeneous=True)
    summary.add_css_class("summary")
    status_view.add_child(summary)

    def stat(name):
        cell = column(4)
        cell.append(label(name, "caption"))
        value = label("", "stat")
        value.set_wrap(compact)
        cell.append(value)
        summary.append(cell)
        return value

    rate_stat = stat("FPS TARGET")
    scale_stat = stat("RENDER SCALE")
    mode_stat = stat("RECORDING")
    installing = Gtk.Box(spacing=10, accessible_role=Gtk.AccessibleRole.STATUS)
    installing.add_css_class("summary")
    installing.append(Gtk.Spinner(spinning=True, valign=Gtk.Align.CENTER))
    installing.append(label("Downloading and verifying Roblox…", "stat"))
    status_view.add_child(installing)
    launch, edit = actions(home, "Open", "Settings", "media-playback-start-symbolic",
                           "applications-system-symbolic")

    preferences = column(6 if compact else 10)
    preferences.add_css_class("page")
    stack.add_child(preferences)
    heading = label("Settings", "heading")
    preferences.append(heading)

    def setting(name, hint, control, accessory=None):
        row = Gtk.Box(spacing=10 if compact else 18, vexpand=True)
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
    setting("FPS target", f"Up to {FPS_TARGETS[-1]:,} FPS. Actual rates vary.", fps)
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

    def choice(name, options):
        choices, hints = zip(*options.values())
        control = Gtk.DropDown.new_from_strings(choices)
        show_hint = setting(name, hints[0], control)
        control.connect("notify::selected", lambda c, _: show_hint(hints[c.get_selected()]))
        return control

    recording = choice("Performance data", RECORDINGS)
    arrows = choice("Left/right arrows", ARROW_MODES)
    save, cancel = actions(preferences, "Save", "Cancel", None, None)

    def show_home(*_):
        feedback.set_visible(False)
        rate_stat.set_label(f"{settings.fps:,} FPS" if settings.fps else "In-game")
        scale_stat.set_label(f"{settings.scale}%")
        mode_stat.set_label(RECORDINGS[settings.mode][0])
        stack.set_visible_child(home)
        window.set_default_widget(launch)
        launch.grab_focus()

    def show_settings(*_):
        feedback.set_visible(False)
        fps.set_selected(FPS_TARGETS.index(settings.fps))
        scale.set_value(settings.scale)
        recording.set_selected(MODES.index(settings.mode))
        arrows.set_selected(ARROWS.index(settings.arrows))
        stack.set_visible_child(preferences)
        window.set_default_widget(save)
        fps.grab_focus()

    def error(message):
        feedback.set_label(message)
        feedback.set_visible(True)

    def apply(*_):
        nonlocal settings
        updated = Settings(round(scale.get_value()), FPS_TARGETS[fps.get_selected()],
                           MODES[recording.get_selected()], ARROWS[arrows.get_selected()])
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

    for button, action in ((launch, start), (edit, show_settings),
                           (save, apply), (cancel, show_home)):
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
            stack.remove_controller(clicks)
            for button in (launch, edit, save, cancel):
                button.disconnect_by_func(clicked)
            pending.clear()
            application.disconnect(release_handler)

    release_handler = app.connect("window-removed", release)
    show_home()
    if areas:
        # Large fonts can exceed the screen width even on a tall monitor.
        # Reserve two lines of feedback plus the alert's vertical margins.
        width = window.measure(Gtk.Orientation.HORIZONTAL, -1).minimum
        height = window.measure(Gtk.Orientation.VERTICAL, width).minimum
        height += 16 + 2 * rate_stat.measure(Gtk.Orientation.VERTICAL, -1).minimum
        available = min(area.height for area in areas)
        if height > available or any(area.width < width for area in areas):
            window.add_css_class("compact")
            window.add_css_class("large-text")
            mode_stat.set_wrap(True)
            home.set_spacing(12)
            preferences.set_spacing(4)
        if height > available:
            # Let the logo and Settings heading yield space to the alert.
            # Each page should only impose its own minimum height.
            heading.set_visible(False)
            hero.set_size_request(-1, 96)
            stack.set_vhomogeneous(False)
            window.props.default_height = available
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
