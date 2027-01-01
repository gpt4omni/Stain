"""Real GTK and GIO, a local mock update helper, and an isolated display."""

import os
from pathlib import Path
import shutil
import subprocess
import sys
import tempfile
import unittest
from unittest.mock import patch


class UpdateMenu(unittest.TestCase):
    @unittest.skipUnless(shutil.which("xvfb-run") and shutil.which("xauth"), "needs Xvfb and xauth")
    def test_update_menu(self):
        with tempfile.TemporaryDirectory() as home:
            env = dict(PATH="/usr/bin:/bin", HOME=home, XDG_RUNTIME_DIR=home, LANG="C.UTF-8",
                       DBUS_SESSION_BUS_ADDRESS="disabled:", GTK_A11Y="none", GSK_RENDERER="cairo",
                       GSETTINGS_BACKEND="memory", GIO_USE_VFS="local", GDK_BACKEND="x11")
            result = subprocess.run(["xvfb-run", "-a", "/usr/bin/python3", "-IB", __file__, "--gtk"],
                                    env=env, capture_output=True, text=True, timeout=15)
        if result.returncode == 77:
            self.skipTest("needs GTK 4 and PyGObject")
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertNotIn("Traceback", result.stderr)
        self.assertNotIn("CRITICAL", result.stderr)


def exercise():
    try:
        import gi
        gi.require_version("Gtk", "4.0")
        from gi.repository import Gio, GLib, Gtk
    except (ImportError, ValueError):
        return 77
    sys.path.insert(0, str(Path(__file__).resolve().parents[1]))
    from tools import updates_ui
    folder = Path.home() / ".local/lib/stain"
    folder.mkdir(parents=True)
    (folder / ".stain-install.json").write_text("{}")
    (folder / "updates.py").write_text("""
from pathlib import Path
import sys
assert sys.flags.isolated and sys.dont_write_bytecode
with (Path.home() / 'requests').open('a') as output:
    print(sys.argv[1], file=output)
if sys.argv[1] == '--auto':
    print('["current","Current"]')
else:
    print('["updated","Reopen"]')
""")
    events = Path.home() / "requests"

    def open_menu():
        with patch.object(updates_ui, "__file__", str(folder / "updates_ui.py")):
            controller = updates_ui.Updates(Gtk, Gio, GLib, None, Gtk.Image(), "0.7.0")
        window = Gtk.Window(child=controller.button)
        window.present()
        controller.button.popup()
        return window, controller

    def wait_until(done):
        loop = GLib.MainLoop()

        def check():
            if done():
                loop.quit()
                return False
            return True

        GLib.timeout_add(10, check)
        stop = GLib.timeout_add(4500, loop.quit)
        loop.run()
        assert done()
        GLib.source_remove(stop)

    window, menu = open_menu()
    panel = menu.button.get_popover()
    assert panel and menu.toggle.get_active()
    assert panel.get_child().get_first_child().get_label() == "Stain 0.7.0"
    menu.toggle.set_active(False)
    assert menu.disabled.is_file()
    menu.button.popdown()
    menu.button.popup()
    assert menu.button.get_popover() == panel
    wait_until(lambda: not menu.timer)
    assert not events.exists()
    menu.action.emit("clicked")
    assert not menu.action.get_sensitive()
    wait_until(lambda: menu.state == "updated")
    assert menu.status.get_label() == "Reopen" and menu.button.has_css_class("ready")
    assert events.read_text() == "--ui\n"
    menu.close()
    window.destroy()

    window, menu = open_menu()
    assert not menu.toggle.get_active()
    menu.toggle.set_active(True)
    assert not menu.disabled.exists()
    wait_until(lambda: menu.state == "current")
    assert events.read_text() == "--ui\n--auto\n"
    menu._show("available", "New version")
    assert menu.button.has_css_class("ready")
    menu._show("error", "Interrupted")
    assert not menu.button.has_css_class("ready") and menu.button.get_tooltip_text() == "Stain updates"
    menu.close()
    menu._show("updated", "Late signal")
    assert menu.state == "closed"
    window.destroy()
    return 0


if __name__ == "__main__":
    if sys.argv[1:] == ["--gtk"]:
        sys.exit(exercise())
    unittest.main()
