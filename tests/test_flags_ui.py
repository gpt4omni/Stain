"""Exercise the FastFlags page against temporary settings and a private X server."""

import json
from pathlib import Path
import shutil
import subprocess
import sys
import tempfile
import unittest
from unittest.mock import Mock, patch


class FlagsUI(unittest.TestCase):
    @unittest.skipUnless(shutil.which("xvfb-run") and shutil.which("xauth"), "needs Xvfb and xauth")
    def test_editor_on_private_display(self):
        with tempfile.TemporaryDirectory() as home:
            env = dict(PATH="/usr/bin:/bin", HOME=home, LANG="C.UTF-8",
                       XDG_RUNTIME_DIR=home, XDG_DATA_HOME=home + "/test data",
                       XDG_CONFIG_HOME=home + "/test config", GDK_BACKEND="x11",
                       DBUS_SESSION_BUS_ADDRESS="disabled:", GSETTINGS_BACKEND="memory",
                       GTK_A11Y="none", GIO_USE_VFS="local", GSK_RENDERER="cairo",
                       GDK_DISABLE="gl,vulkan")
            run = subprocess.run(["xvfb-run", "-a", "/usr/bin/python3", "-I", "-B", __file__, "--gtk"],
                                 env=env, capture_output=True, text=True, timeout=30)
        if run.returncode == 77:
            self.skipTest("needs PyGObject and GTK 4")
        self.assertEqual(run.returncode, 0, run.stderr)
        # PyGObject reports exceptions in signal handlers without setting the exit status.
        self.assertNotIn("Traceback", run.stderr)
        self.assertNotIn("CRITICAL", run.stderr)


def exercise_editor():
    try:
        import gi
        gi.require_version("Gtk", "4.0")
        from gi.repository import Gio, Gtk
    except (ImportError, ValueError):
        return 77

    sys.path.insert(0, str(Path(__file__).resolve().parents[1]))
    from tools import flags_ui, launcher

    flags = flags_ui.flags
    path = flags.settings_path()
    preferences = launcher.settings_path()
    launcher.save_settings(preferences, launcher.Settings(fps=165, theme="draft"))
    original = preferences.read_bytes()
    window = Gtk.Window(decorated=False, resizable=False, default_width=480, default_height=300,
                        css_classes=["stain", "draft", "compact"])
    provider = Gtk.CssProvider()
    provider.load_from_data(launcher.STYLE.encode())
    Gtk.StyleContext.add_provider_for_display(
        window.get_display(), provider, Gtk.STYLE_PROVIDER_PRIORITY_APPLICATION)
    stack = Gtk.Stack(hhomogeneous=False, vhomogeneous=False)
    window.set_child(stack)
    settings = Gtk.Button(label="FastFlags")
    stack.add_child(settings)
    page = flags_ui.build_flags_page(window, lambda: stack.set_visible_child(settings))
    stack.add_child(page)
    window.present()
    stack.set_visible_child(page)

    def click(button):
        assert button.get_mapped() and button.is_sensitive(), button.get_label()
        button.emit("clicked")

    def choose(file, response=Gtk.ResponseType.ACCEPT):
        dialog = Mock()
        dialog.get_file.return_value = Gio.File.new_for_path(str(file))
        with patch.object(Gtk.FileChooserNative, "new", return_value=dialog):
            click(page.choose)
        dialog.connect.call_args.args[1](dialog, response)
        dialog.destroy.assert_called_once()

    sky = "FFlagDebugSkyGray"
    level = "DFIntTextureQualityOverride"
    samples = "FIntDebugForceMSAASamples"
    sky_row, sky_switch, _, sky_value = page.rows[sky]
    level_row, level_switch, _, level_value = page.rows[level]
    assert set(page.rows) == set(flags.FLAGS)
    assert not path.exists() and not page.save.get_sensitive()
    assert "Support varies" in page.status.get_text()
    page.search.set_text("skygray")
    assert sky_row.get_visible() and not level_row.get_visible()
    page.search.set_text("texture quality level")
    assert level_row.get_visible() and not sky_row.get_visible()
    page.search.set_text("unknown flag")
    assert page.no_matches.get_visible()
    page.search.emit("stop-search")
    assert page.search.get_text() == "" and not page.no_matches.get_visible()

    # Explicit False and 0 are overrides. Off means no override.
    sky_switch.set_active(True)
    sky_value.set_selected(1)
    level_switch.set_active(True)
    for invalid in ("", "1.5", "2147483648", "-2147483649"):
        level_value.set_text(invalid)
        assert not page.save.get_sensitive() and level_value.has_css_class("invalid")
        assert page.status.has_css_class("problem")
    level_value.set_text("0")
    page.enabled.set_active(True)
    assert not page.rows[samples][0].get_visible()
    assert not path.exists()
    with patch.object(flags, "save", side_effect=PermissionError):
        click(page.save)
        assert page.status.has_css_class("problem") and not path.exists()
    click(page.save)
    saved = {sky: "False", level: "0"}
    assert flags.load() == saved
    assert "Restart Roblox" in page.status.get_text()
    assert "may have no effect" in page.status.get_text()
    assert not page.save.get_sensitive()
    level_switch.set_active(False)
    assert not level_row.get_visible()
    # A delayed keyboard click must expire when the editor is hidden.
    pause = page.save.connect("activate", lambda b: b.stop_emission_by_name("activate"))
    page.save.activate()
    page.save.disconnect(pause)
    page.search.emit("stop-search")
    click(page.keep)
    page.save.emit("clicked")
    assert flags.load() == saved
    assert not level_switch.get_active()
    page.on_escape()
    click(page.discard)
    assert stack.get_visible_child() == settings
    stack.set_visible_child(page)
    assert level_switch.get_active() and level_value.get_text() == "0"
    assert sky_value.get_selected_item().get_string() == "False"

    # Invalid input, canceled review and file-picker cancellation preserve the draft.
    click(page.import_button)
    assert not page.review.get_sensitive()
    page.source.set_text(" " * (flags.MAX_BYTES + 1))
    assert page.issue.get_visible() and not page.review.get_sensitive()
    assert not page.source.get_char_count()
    for malformed in ("[1]", "{"):
        page.source.set_text(malformed)
        click(page.review)
        assert page.issue.get_visible() and page.preview is None
    page.source.set_text('{"Unsupported": true}')
    click(page.review)
    assert not page.merge.get_sensitive()
    page.on_escape()
    choose(Path.home() / "missing.json")
    assert page.issue.get_visible()
    source = Path.home() / "chosen file.json"
    source.write_text(json.dumps({samples: 4}))
    choose(source, Gtk.ResponseType.CANCEL)
    assert page.preview is None
    choose(source)
    assert page.preview.accepted == {samples: "4"}
    click(page.cancel)
    click(page.cancel)
    assert not page.dirty and flags.load() == saved

    # Review before merge, then explicitly save. Invalid entries cannot replace prior values.
    click(page.import_button)
    page.source.set_text(json.dumps({sky: True, samples: 2, level: "bad", "Unknown": False}))
    before = page.click_target()
    click(page.review)
    assert page.click_target() != before
    assert page.preview.accepted == {sky: "True", samples: "2"}
    assert set(page.preview.declined) == {level, "Unknown"}
    click(page.merge)
    assert page.preview is None and not page.source.get_char_count()
    assert page.dirty and flags.load() == saved
    click(page.save)
    assert flags.load() == {sky: "True", samples: "2", level: "0"}
    sky_switch.set_active(False)
    click(page.save)
    assert flags.load() == {samples: "2", level: "0"}

    click(page.reset)
    page.on_escape()
    assert path.exists()
    click(page.reset)
    with patch.object(flags, "reset", side_effect=PermissionError):
        click(page.restore)
        assert path.exists() and page.get_visible_child() == page.confirm
    click(page.restore)
    assert not path.exists() and not page.dirty
    assert "Restart Roblox" in page.status.get_text()
    page.on_escape()
    path.write_text("invalid")
    stack.set_visible_child(page)
    assert page.status.has_css_class("problem") and not page.import_button.is_sensitive()
    assert not page.save.get_sensitive() and path.read_text() == "invalid"
    click(page.reset)
    click(page.restore)
    assert not path.exists() and page.import_button.get_sensitive()
    # Every supported key must round-trip through its real widget, including both
    # signed integer bounds. A file import uses the same explicit review as paste.
    values = {name: (False if spec.kind == "bool" else -2147483648)
              for name, spec in flags.FLAGS.items()}
    values[samples] = 2147483647
    source.write_text(json.dumps(values))
    click(page.import_button)
    choose(source)
    assert not path.exists()
    click(page.merge)
    assert not path.exists()
    click(page.save)
    assert flags.load() == {name: str(value) for name, value in values.items()}
    assert preferences.read_bytes() == original
    page.release()
    window.destroy()
    return 0


if __name__ == "__main__":
    if sys.argv[1:] == ["--gtk"]:
        sys.exit(exercise_editor())
    unittest.main()
