"""Update controls for a launcher window. Keep network and installs off GTK's thread."""

import json
import os
from pathlib import Path


class Updates:
    def __init__(self, Gtk, Gio, GLib, sibling, glyph, version):
        self.gtk, self.gio, self.glib = Gtk, Gio, GLib
        self.version = version
        self.button = Gtk.MenuButton(child=glyph, tooltip_text="Stain updates")
        self.button.add_css_class("updates")
        self.button.update_property([Gtk.AccessibleProperty.LABEL], ["Stain updates"])
        self.button.set_create_popup_func(self._build)
        self.portal = None
        self.folder = Path(__file__).resolve().parent
        self.timer = 0
        self.action = None
        self.changing = False
        self.state = "idle"
        self.message = "Stain checks daily and installs signed updates when you open the launcher."
        self.disabled = None
        if os.getenv("FLATPAK_ID") == "io.github.gpt4omni.Stain":
            self.portal = sibling("update_portal").FlatpakUpdates(Gio, GLib, self._show)
            self.message = "Flatpak manages this installation."
        elif ((self.folder == Path.home() / ".local/lib/stain" and
               (self.folder / ".stain-install.json").is_file()) or
              (os.getenv("APPIMAGE") and self.folder == Path(os.getenv("APPDIR", "")) / "usr/bin")):
            root = Path(os.getenv("XDG_STATE_HOME") or Path.home() / ".local/state")
            if root.is_absolute():
                self.disabled = root / "stain/updates/disabled"
                if self.disabled.exists():
                    self.message = "Automatic updates are off. You can still update here."
            else:
                self.state = "managed"
                self.message = "Set XDG_STATE_HOME to an absolute path to enable updates."
        else:
            self.state = "managed"
            self.message = "Update this build from its source or download a new package."
        if self.portal:
            self.timer = GLib.timeout_add(1500, self._automatic)
        elif self.disabled:
            # Run after GTK draws the window. Open replaces this process,
            # so a long timer can prevent quick launches from ever checking.
            self.timer = GLib.idle_add(self._automatic, priority=GLib.PRIORITY_LOW)

    def _build(self, *_):
        if self.button.get_popover():
            return
        Gtk = self.gtk
        popup = Gtk.Popover(has_arrow=False)
        popup.add_css_class("update-card")
        box = Gtk.Box(orientation=Gtk.Orientation.VERTICAL, spacing=10)
        popup.set_child(box)
        title = Gtk.Label(label=f"Stain {self.version}", xalign=0)
        title.add_css_class("value")
        box.append(title)
        self.status = Gtk.Label(xalign=0, wrap=True, width_chars=29, max_width_chars=31)
        self.status.add_css_class("hint")
        box.append(self.status)
        if self.disabled:
            self.toggle = Gtk.CheckButton(label="Install automatically", active=not self.disabled.exists())
            self.toggle.connect("toggled", self._toggle)
            box.append(self.toggle)
        self.action = Gtk.Button()
        self.action.add_css_class("open-flags")
        self.action.connect("clicked", self._request)
        box.append(self.action)
        self.button.set_popover(popup)
        self._render()

    def _render(self):
        if self.action is None:
            return
        self.status.set_label(self.message)
        self.action.set_label("Install update" if self.state == "available" else
                              "Check now" if self.portal else "Check and install")
        self.action.set_visible(self.state not in ("managed", "updated"))
        self.action.set_sensitive(self.state not in ("checking", "updating"))
        if self.disabled:
            self.toggle.set_visible(self.state != "managed")

    def _show(self, state, message):
        if self.state == "closed":
            return
        self.state, self.message = state, message
        if state in ("available", "updated", "pending"):
            self.button.add_css_class("ready")
            self.button.set_tooltip_text(message)
        else:
            self.button.remove_css_class("ready")
            self.button.set_tooltip_text("Stain updates")
        self._render()

    def _toggle(self, toggle):
        if self.changing:
            return
        try:
            if toggle.get_active():
                self.disabled.unlink(missing_ok=True)
            else:
                self.disabled.parent.mkdir(mode=0o700, parents=True, exist_ok=True)
                self.disabled.touch(mode=0o600, exist_ok=False)
        except OSError:
            self.changing = True
            toggle.set_active(not self.disabled.exists())
            self.changing = False
            self._show("error", "Couldn’t save your update preference.")
            return
        if self.state in ("idle", "error", "pending"):
            self._show("idle", "Stain will check once a day." if toggle.get_active()
                       else "Automatic updates are off. You can still update here.")

    def _automatic(self):
        self.timer = 0
        if self.state == "idle" and self.button.get_sensitive() and (self.portal or not self.disabled.exists()):
            self._request(None)
        return False

    def _request(self, button):
        if self.state in ("closed", "checking", "updating", "updated", "managed"):
            return
        if self.portal:
            if self.state == "available":
                self.portal.update()
            else:
                self.portal.check()
            return
        self._show("checking", "Checking for a signed Stain update…")
        flags = self.gio.SubprocessFlags
        argv = ["/usr/bin/python3", "-IB", str(self.folder / "updates.py"),
                "--ui" if button else "--auto"]
        try:
            proc = self.gio.Subprocess.new(argv, flags.STDOUT_PIPE | flags.STDERR_SILENCE)
            proc.communicate_utf8_async(None, None, self._done)
        except self.glib.Error:
            self._show("error", "Couldn’t start the updater.")

    def _done(self, proc, result):
        try:
            _, output, _ = proc.communicate_utf8_finish(result)
            state, message = json.loads(output)
            if state == "skipped":
                state = "idle"
                message = ("Automatic updates are off. You can still update here."
                           if self.disabled and self.disabled.exists() else "Stain checks once a day.")
        except (self.glib.Error, ValueError, TypeError):
            state, message = "error", "Couldn’t check for Stain updates."
        self._show(state, message)

    def close(self):
        self.state = "closed"
        if self.timer:
            self.glib.source_remove(self.timer)
            self.timer = 0
        if self.portal:
            self.portal.close()
        self.button.set_create_popup_func(None)
        self.button.set_popover(None)
        self.button = self.action = self.toggle = self.status = None
