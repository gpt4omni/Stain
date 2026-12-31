"""Private, single-window viewer for Roblox pages requested by Stain."""

import json
import os
import re
import resource
import signal
import sys
import tempfile
import time


MAX_LINE = 64 * 1024
DESKTOP_ID = os.environ.get("FLATPAK_ID") or "stain"


def permitted(url):
    # Match the authority literally. In particular, reject userinfo, escapes
    # in the host, other ports and backslashes before passing anything to WebKit.
    return (isinstance(url, str) and len(url) <= MAX_LINE and
            re.fullmatch(r"https://www\.roblox\.com(?::443)?(?:[/?#][^\x00-\x20\x7f\\]*)?",
                         url, re.ASCII | re.IGNORECASE) is not None and
            not any(0xD800 <= ord(c) <= 0xDFFF for c in url))


def read_request(fd):
    # The writer keeps the pipe open for the lifetime of this one request.
    line = bytearray()
    while len(line) < MAX_LINE:
        chunk = os.read(fd, MAX_LINE - len(line))
        if not chunk:
            break
        line.extend(chunk)
        if b"\n" in chunk:
            break
    if not line.endswith(b"\n") or line.count(b"\n") != 1:
        raise ValueError
    data = json.loads(line.decode("utf-8"))
    if (not isinstance(data, dict) or data.keys() - {"url", "session", "version"}
            or not permitted(data.get("url"))):
        raise ValueError
    session = data.get("session", "")
    if not isinstance(session, str) or any(c < "!" or c > "~" or c in ';,"\\' for c in session):
        raise ValueError
    version = data.get("version", "")
    if not isinstance(version, str) or len(version) > 32:
        raise ValueError
    if version and not re.fullmatch(r"[0-9]+(?:\.[0-9]+){1,4}", version):
        raise ValueError
    return data["url"], session, version


def server_selection(request):
    if not isinstance(request, dict):
        return None
    place = request.get("placeId")
    if type(place) not in (int, str) or not re.fullmatch(r"[1-9][0-9]{0,18}", str(place)):
        return None
    kind = request.get("requestType")
    private = ("accessCode", "linkCode", "reservedServerAccessCode")
    if kind not in ("RequestGameJob", "RequestPrivateGame"):
        return None
    parts = ["placeId=" + str(place)]
    for key in ("instanceId", *private):
        value = request.get(key)
        if value is None or value == "":
            continue
        if not isinstance(value, str) or not re.fullmatch(r"[A-Za-z0-9_-]{1,256}", value):
            return None
        parts.append(("gameInstanceId" if key == "instanceId" else key) + "=" + value)
    # Never degrade a missing private target to a random public join.
    if kind == "RequestPrivateGame":
        if not any(request.get(k) for k in private):
            return None
    elif not request.get("instanceId") or any(request.get(k) for k in private):
        return None
    query = "&".join(parts)
    return query.encode("ascii") if len(query) <= 1024 else None


# Roblox's server list calls the Android app's launchGame interface. Only
# forward the fields needed to identify a selected server, in the main frame.
SERVER_BRIDGE = r"""
(() => {
    if (location.origin !== 'https://www.roblox.com') return;
    function attach() {
        const game = window.Roblox?.Hybrid?.Game;
        if (!game || typeof game.launchGame !== 'function' || game.launchGame.stain) return;
        const launch = game.launchGame;
        function select(value, ...rest) {
            try {
                const data = typeof value === 'string' ? JSON.parse(value) : value;
                if (['RequestGameJob', 'RequestPrivateGame'].includes(data.requestType)) {
                    const fields = ['requestType', 'placeId', 'instanceId',
                                    'accessCode', 'linkCode', 'reservedServerAccessCode'];
                    window.webkit.messageHandlers.stainServer.postMessage(JSON.stringify(data, fields));
                }
            } catch (_) {}
            return launch.call(this, value, ...rest);
        }
        select.stain = true;
        game.launchGame = select;
    }
    addEventListener('click', attach, true);
    addEventListener('keydown', attach, true);
    addEventListener('load', attach, true);
})();
"""


def connect_servers(view, WebKit, Gtk, Gdk, gtk4, version, loop):
    manager = view.get_user_content_manager()
    handler = "stainServer"
    gesture = 0

    def pointer(*_):
        nonlocal gesture
        gesture = time.monotonic()

    def key(_, keyval, *_args):
        if keyval in (Gdk.KEY_Return, Gdk.KEY_KP_Enter, Gdk.KEY_space):
            pointer()
        return False

    def selected(_, result):
        nonlocal gesture
        if not gesture or time.monotonic() - gesture > 4 or not permitted(view.get_uri()):
            return
        value = result if gtk4 else result.get_js_value()
        if not value.is_string():
            return
        message = value.to_string()
        if not message or len(message) > 4096:
            return
        try:
            choice = server_selection(json.loads(message))
        except (ValueError, RecursionError):
            return
        if choice:
            gesture = 0
            try:
                os.write(0, choice)
            finally:
                loop.quit()

    manager.connect("script-message-received::" + handler, selected)
    if gtk4:
        manager.register_script_message_handler(handler, None)
        click = Gtk.GestureClick()
        keys = Gtk.EventControllerKey()
        view.add_controller(click)
        view.add_controller(keys)
    else:
        manager.register_script_message_handler(handler)
        click = Gtk.GestureMultiPress.new(view)
        keys = Gtk.EventControllerKey.new(view)
    click.set_button(1)
    for controller in (click, keys):
        controller.set_propagation_phase(Gtk.PropagationPhase.CAPTURE)
    click.connect("pressed", pointer)
    keys.connect("key-pressed", key)
    manager.add_script(WebKit.UserScript.new(
        SERVER_BRIDGE, WebKit.UserContentInjectedFrames.TOP_FRAME,
        WebKit.UserScriptInjectionTime.START, ["https://www.roblox.com/*"], None))
    settings = view.get_settings()
    settings.set_user_agent(f"{settings.get_user_agent()} ROBLOX Android App {version} "
                            f"Tablet Hybrid() Stain RobloxApp/{version} (GlobalDist; Stain)")
    return click, keys


def private_view(WebKit, gtk4):
    if gtk4:
        # WebKit 6 always sandboxes its web processes. Its network session
        # owns the cookie jar, separately from the shared WebContext.
        owner = WebKit.NetworkSession.new_ephemeral()
        owner.set_persistent_credential_storage_enabled(False)
        view = WebKit.WebView(network_session=owner)
    else:
        owner = WebKit.WebContext.new_ephemeral()
        owner.set_sandbox_enabled(True)
        if not owner.get_sandbox_enabled():
            raise RuntimeError
        owner.get_website_data_manager().set_persistent_credential_storage_enabled(False)
        view = WebKit.WebView(web_context=owner)
    if not owner.is_ephemeral():
        raise RuntimeError
    owner.connect("download-started", lambda _, download: download.cancel())
    cookies = owner.get_cookie_manager()
    cookies.set_accept_policy(WebKit.CookieAcceptPolicy.NO_THIRD_PARTY)
    settings = view.get_settings()
    settings.set_javascript_can_access_clipboard(False)
    settings.set_javascript_can_open_windows_automatically(False)
    settings.set_enable_developer_extras(False)
    settings.set_enable_fullscreen(False)
    settings.set_enable_write_console_messages_to_stdout(False)
    settings.set_allow_top_navigation_to_data_urls(False)
    # The asynchronous clipboard API is distinct from execCommand(). The
    # per-feature switches are available in both ports since WebKitGTK 2.42.
    features = WebKit.Settings.get_all_features()
    for i in range(features.get_length()):
        feature = features.get(i)
        if feature.get_identifier() in ("AsyncClipboardAPI", "DOMPasteAccessRequests",
                                         "DownloadAttribute", "WebShare"):
            settings.set_feature_enabled(feature, False)
    view.connect("permission-request", lambda _, request: request.deny() or True)
    view.connect("authenticate", lambda _, request: request.cancel() or True)
    view.connect("run-file-chooser", lambda _, request: request.cancel() or True)
    view.connect("create", lambda *_: None)
    for signal in ("context-menu", "print", "script-dialog"):
        view.connect(signal, lambda *_: True)
    return view, cookies


def private_environment(folder):
    # AppImages supply their own library paths. WebKit's subprocesses must
    # use the same system libraries as the host Python interpreter.
    keep = ("LANG", "LANGUAGE", "LC_ALL", "XDG_RUNTIME_DIR", "WAYLAND_DISPLAY",
            "DISPLAY", "XAUTHORITY", "GDK_BACKEND", "FLATPAK_ID",
            "DBUS_SESSION_BUS_ADDRESS", "XDG_SESSION_TYPE", "XDG_CURRENT_DESKTOP")
    clean = {k: os.environ[k] for k in keep if k in os.environ}
    os.environ.clear()
    os.environ.update(clean)
    os.environ.update(PATH="/usr/bin:/bin", HOME=folder, TMPDIR=folder,
                      WEBKIT_DISABLE_DMABUF_RENDERER="1", GSK_RENDERER="cairo",
                      GSETTINGS_BACKEND="memory")


def missing_viewer(gi, GLib):
    # AppImages use the distribution's GTK bindings. Keep the player
    # responsive and make a missing optional dependency visible from the GUI.
    gi.require_version("Gtk", "4.0")
    from gi.repository import Gtk
    loop = GLib.MainLoop()
    window = Gtk.Window(title="Stain", icon_name=DESKTOP_ID, resizable=False)
    box = Gtk.Box(orientation=Gtk.Orientation.VERTICAL, spacing=14,
                  margin_top=24, margin_bottom=24, margin_start=24, margin_end=24)
    box.append(Gtk.Label(label="WebKitGTK is needed to open this Roblox page."))
    box.append(Gtk.Label(label="Install WebKitGTK 6.0 or 4.1 with Soup 3, then try again."))
    close = Gtk.Button(label="Back to Roblox", halign=Gtk.Align.CENTER)
    box.append(close)
    window.set_child(box)
    close.connect("clicked", lambda *_: loop.quit())
    window.connect("close-request", lambda *_: loop.quit() or False)
    GLib.io_add_watch(0, GLib.PRIORITY_DEFAULT,
                      GLib.IO_IN | GLib.IO_HUP | GLib.IO_ERR | GLib.IO_NVAL,
                      lambda *_: loop.quit() or GLib.SOURCE_REMOVE)
    window.present()
    loop.run()


def main():
    url, session, version = read_request(0)
    import gi
    from gi.repository import Gio, GLib
    GLib.set_prgname(DESKTOP_ID)
    GLib.set_application_name("Stain")
    if ("3.0" not in gi.Repository.get_default().enumerate_versions("Soup") or
            not any(version in gi.Repository.get_default().enumerate_versions(name)
                    for name, version in (("WebKit", "6.0"), ("WebKit2", "4.1")))):
        del session
        return missing_viewer(gi, GLib)
    gi.require_version("Soup", "3.0")
    from gi.repository import Soup
    try:
        gi.require_version("WebKit", "6.0")
    except ValueError:
        gi.require_version("Gtk", "3.0")
        gi.require_version("WebKit2", "4.1")
        from gi.repository import WebKit2 as WebKit
        gtk4 = False
    else:
        gi.require_version("Gtk", "4.0")
        from gi.repository import WebKit
        gtk4 = True
    from gi.repository import Gdk, Gtk

    loop = GLib.MainLoop()
    if gtk4:
        # The Flatpak portal checks the identity of each sandboxed WebKit
        # process against its parent. Register before constructing the view.
        application = Gtk.Application(application_id=os.environ.get("FLATPAK_ID") or "org.stain.Page",
                                      flags=Gio.ApplicationFlags.NON_UNIQUE)
        application.register(None)
        window = Gtk.ApplicationWindow(application=application)
    else:
        window = Gtk.Window()
    window.set_title("Roblox · Stain")
    window.set_icon_name(DESKTOP_ID)
    window.set_default_size(960, 640)
    header = Gtk.HeaderBar()
    title = Gtk.Label(label="www.roblox.com")
    back = Gtk.Button(label="Back", sensitive=False)
    close = Gtk.Button(label="Close")
    spinner = Gtk.Spinner()
    header.pack_start(back)
    header.pack_start(spinner)
    header.pack_end(close)
    window.set_titlebar(header)
    stack = Gtk.Stack()
    error = Gtk.Box(orientation=Gtk.Orientation.VERTICAL, spacing=14,
                    halign=Gtk.Align.CENTER, valign=Gtk.Align.CENTER)
    message = Gtk.Label(label="This Roblox page couldn’t load.", wrap=True)
    retry = Gtk.Button(label="Try again", halign=Gtk.Align.CENTER)
    view, cookies = private_view(WebKit, gtk4)
    if session and version:
        server_controls = connect_servers(view, WebKit, Gtk, Gdk, gtk4, version, loop)
    stack.add_named(view, "page")
    stack.add_named(error, "error")
    if gtk4:
        header.set_show_title_buttons(False)
        header.set_title_widget(title)
        error.append(message)
        error.append(retry)
        window.set_child(stack)
        keys = Gtk.EventControllerKey()
        window.add_controller(keys)
    else:
        header.set_custom_title(title)
        error.add(message)
        error.add(retry)
        window.add(stack)
        keys = Gtk.EventControllerKey.new(window)

    def key_pressed(_, key, code, state):
        if key == Gdk.KEY_Escape:
            loop.quit()
            return True
        if state & Gdk.ModifierType.CONTROL_MASK:
            return Gdk.keyval_to_lower(key) in (Gdk.KEY_c, Gdk.KEY_v, Gdk.KEY_x, Gdk.KEY_Insert)
        return bool(state & Gdk.ModifierType.SHIFT_MASK and key in (Gdk.KEY_Insert, Gdk.KEY_Delete))

    keys.set_propagation_phase(Gtk.PropagationPhase.CAPTURE)
    keys.connect("key-pressed", key_pressed)
    desktop = Gtk.Settings.get_default()
    if desktop.find_property("gtk-enable-primary-paste"):
        desktop.set_property("gtk-enable-primary-paste", False)

    timer = 0

    def stop_spinner():
        nonlocal timer
        if timer:
            GLib.source_remove(timer)
            timer = 0
        spinner.stop()

    def failed(*_):
        stop_spinner()
        stack.set_visible_child(error)
        retry.grab_focus()
        return True

    def stalled():
        nonlocal timer
        timer = 0
        view.stop_loading()
        failed()
        return GLib.SOURCE_REMOVE

    def decide(_, decision, kind):
        # Never delegate unknown schemes, pop-ups or downloads to the desktop.
        allowed = False
        if kind == WebKit.PolicyDecisionType.NAVIGATION_ACTION:
            allowed = permitted(decision.get_navigation_action().get_request().get_uri())
        elif kind == WebKit.PolicyDecisionType.RESPONSE:
            response = decision.get_response()
            headers = response.get_http_headers()
            disposition = headers.get_one("Content-Disposition") if headers else None
            allowed = (decision.is_mime_type_supported() and
                       not (disposition or "").lstrip().lower().startswith("attachment"))
            if decision.is_main_frame_main_resource():
                allowed = allowed and permitted(response.get_uri()) and response.get_status_code() < 400
                if not allowed:
                    failed()
        if allowed:
            decision.use()
        else:
            decision.ignore()
        return True

    def changed(_, event):
        nonlocal timer
        if event == WebKit.LoadEvent.STARTED:
            spinner.start()
            if not timer:
                timer = GLib.timeout_add_seconds(45, stalled)
        elif event == WebKit.LoadEvent.COMMITTED:
            stack.set_visible_child(view)
        elif event == WebKit.LoadEvent.FINISHED:
            stop_spinner()
        back.set_sensitive(view.can_go_back())

    def load_failed(_, event, uri, reason):
        if reason.matches(WebKit.NetworkError.quark(), WebKit.NetworkError.CANCELLED):
            return True
        if (view.get_main_resource() and
                reason.matches(WebKit.PolicyError.quark(),
                               WebKit.PolicyError.FRAME_LOAD_INTERRUPTED_BY_POLICY_CHANGE)):
            return True
        return failed()

    cookie = None
    if session:
        cookie = Soup.Cookie.new(".ROBLOSECURITY", session, ".roblox.com", "/", -1)
        cookie.set_secure(True)
        cookie.set_http_only(True)
        cookie.set_same_site_policy(Soup.SameSitePolicy.LAX)
    del session

    def installed(manager, result, *_):
        nonlocal cookie
        try:
            if not manager.add_cookie_finish(result):
                return failed()
        except GLib.Error:
            return failed()
        cookie = None
        view.load_uri(url)

    def load(*_):
        stack.set_visible_child(view)
        spinner.start()
        if cookie is None:
            view.load_uri(url)
        else:
            cookies.add_cookie(cookie, None, installed)
        return GLib.SOURCE_REMOVE

    def finish(*_):
        loop.quit()
        return GLib.SOURCE_REMOVE

    view.connect("decide-policy", decide)
    view.connect("load-changed", changed)
    view.connect("load-failed", load_failed)
    view.connect("web-process-terminated", failed)
    view.connect("close", finish)
    back.connect("clicked", lambda _: view.go_back())
    close.connect("clicked", finish)
    retry.connect("clicked", load)
    window.connect("close-request" if gtk4 else "delete-event", finish)
    GLib.io_add_watch(0, GLib.PRIORITY_DEFAULT,
                      GLib.IO_IN | GLib.IO_HUP | GLib.IO_ERR | GLib.IO_NVAL, finish)
    if not gtk4:
        window.show_all()
    window.present()
    GLib.idle_add(load)
    loop.run()


if __name__ == "__main__":
    # Neither the request nor WebKit diagnostics belong in the player's logs.
    resource.setrlimit(resource.RLIMIT_CORE, (0, 0))
    with open(os.devnull, "wb") as sink:
        os.dup2(sink.fileno(), 1)
        os.dup2(sink.fileno(), 2)
    sys.excepthook = lambda *_: os._exit(1)
    signal.pthread_sigmask(signal.SIG_SETMASK, [])
    with tempfile.TemporaryDirectory(prefix="stain-page-") as folder:
        private_environment(folder)
        main()
