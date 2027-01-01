"""Ask Flatpak to update this app from its installed origin, using the session portal."""

import os


PORTAL = "org.freedesktop.portal.Flatpak"
ROOT = "/org/freedesktop/portal/Flatpak"
MONITOR = PORTAL + ".UpdateMonitor"
MESSAGES = {
    "checking": "Checking for Stain updates…",
    "monitoring": "Flatpak is watching for Stain updates.",
    "current": "Flatpak reports no available Stain update.",
    "available": "A Stain update is available.",
    "updating": "Updating Stain…",
    "updated": "Quit and reopen Stain to use the update.",
    "unavailable": "Check for Stain updates in your app store.",
    "error": "Stain couldn’t update. Try your app store.",
}


class FlatpakUpdates:
    """One GTK window's monitor. Only a user action should call update()."""

    def __init__(self, Gio, GLib, on_change):
        self.gio, self.glib, self.changed = Gio, GLib, on_change
        self.state = "idle"
        self.watch = self.subscription = 0
        self.path = None

    def _show(self, state):
        if state in ("updated", "unavailable", "error"):
            self._release()
        self.state = state
        self.changed(state, MESSAGES[state])

    def check(self):
        if self.state in ("checking", "updating", "updated", "closed"):
            return
        self._release()
        if os.environ.get("FLATPAK_ID") != "io.github.gpt4omni.Stain":
            self._show("unavailable")
            return
        self.watch = self.gio.bus_watch_name(
            self.gio.BusType.SESSION, PORTAL, self.gio.BusNameWatcherFlags.AUTO_START,
            self._appeared, self._vanished)
        self._show("checking")

    def _vanished(self, *_):
        if self.watch:
            self._show("unavailable")

    def _appeared(self, bus, name, owner):
        if self.state != "checking":
            return
        self.bus, self.owner = bus, owner
        # Subscribe before creation. The portal need only announce an update once.
        token = "stain" + os.urandom(8).hex()
        sender = bus.get_unique_name()[1:].replace(".", "_")
        self.path = f"{ROOT}/update_monitor/{sender}/{token}"
        self.early = None
        self.subscription = bus.signal_subscribe(
            owner, MONITOR, None, self.path, None, self.gio.DBusSignalFlags.NO_MATCH_RULE,
            self._signal, None)
        options = {"handle_token": self.glib.Variant("s", token)}
        bus.call(owner, ROOT, PORTAL, "CreateUpdateMonitor", self.glib.Variant("(a{sv})", (options,)),
                 self.glib.VariantType.new("(o)"), self.gio.DBusCallFlags.NONE,
                 10000, None, self._created, (owner, self.path))

    def _created(self, bus, result, request):
        owner, path = request
        try:
            reply = bus.call_finish(result).unpack()
        except self.glib.Error:
            reply = ()
        if path != self.path:
            if reply == (path,):
                self._close_monitor(bus, owner, path)
        elif reply != (path,):
            self._show("unavailable")
        else:
            # Creation only registers a watch. Silence is not proof of freshness.
            self._show(self.early or "monitoring")

    def update(self, parent_window=""):
        if self.state != "available":
            return
        self.bus.call(self.owner, self.path, MONITOR, "Update",
                      self.glib.Variant("(sa{sv})", (parent_window, {})),
                      self.glib.VariantType.new("()"), self.gio.DBusCallFlags.NONE,
                      -1, None, self._started, self.path)
        self._show("updating")

    def _started(self, bus, result, path):
        # The call only acknowledges the request. Progress gives the result.
        try:
            bus.call_finish(result)
        except self.glib.Error:
            if path == self.path and self.state == "updating":
                self._show("error")

    def _signal(self, bus, sender, path, interface, name, parameters, *_):
        if path != self.path or sender != self.owner or parameters.get_type_string() != "(a{sv})":
            return
        info, = parameters.unpack()
        if name == "UpdateAvailable" and self.state != "updating":
            running, local, remote = (info.get(k + "-commit") for k in ("running", "local", "remote"))
            if not all(isinstance(c, str) and c for c in (running, local, remote)):
                return
            if local != running:
                state = "updated"
            else:
                state = "available" if remote != local else "monitoring"
            if self.state == "checking":
                self.early = state
            else:
                self._show(state)
        elif name == "Progress" and self.state == "updating":
            # Even 100% may refer to one operation of several.
            status = info.get("status", 0)
            if type(status) is int and status:
                self._show({1: "current", 2: "updated"}.get(status, "error"))

    def _close_monitor(self, bus, owner, path):
        bus.call(owner, path, MONITOR, "Close", None, None,
                 self.gio.DBusCallFlags.NONE, -1, None, None)

    def _release(self):
        if self.watch:
            self.gio.bus_unwatch_name(self.watch)
            self.watch = 0
        if self.subscription:
            self.bus.signal_unsubscribe(self.subscription)
            self.subscription = 0
            if self.state != "checking":
                self._close_monitor(self.bus, self.owner, self.path)
            self.path = None

    def close(self):
        """Stop monitoring. The portal also cancels any unfinished installation."""
        self._release()
        self.state = "closed"
        self.changed = None
