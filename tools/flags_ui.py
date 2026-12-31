"""GTK editor for Roblox's local FastFlags. Only Save flags or a confirmed reset writes."""

import importlib.util
from pathlib import Path

import gi

gi.require_version("Gtk", "4.0")
from gi.repository import Gtk, Pango


# The launcher runs with python -I. Only load the installed sibling module.
_spec = importlib.util.spec_from_file_location("fastflags", Path(__file__).with_name("fastflags.py"))
flags = importlib.util.module_from_spec(_spec)
_spec.loader.exec_module(flags)

SAVED = "Saved. Restart Roblox. Some flags may have no effect on this client."
CLEARED = "Local overrides cleared. Restart Roblox to use the defaults."


STYLE = """
.stain .flags .heading { margin: 0; }
.stain .flags button.action { min-height: 36px; padding: 0 16px; font-size: 1em; }
.stain .flags button.tool { min-height: 30px; padding: 0 12px; font-size: .92em; }
.stain .flags button.tool:checked { background: #460817; border-color: #f13b58; }
.stain .flags entry, .stain .flags searchentry, .stain .flags dropdown > button,
.stain .flags textview, .stain .flags textview text {
  color: #fafafa; background: #111114; caret-color: #fff; box-shadow: none;
}
.stain .flags entry, .stain .flags searchentry, .stain .flags dropdown > button,
.stain .flags .json {
  border: 1px solid #45454a; border-radius: 4px; padding: 3px 8px;
  min-height: 24px; min-width: 0;
}
.stain .flags .json { background: #111114; padding: 8px; }
.stain .flags entry:focus-within, .stain .flags searchentry:focus-within,
.stain .flags .json:focus-within { border-color: #dbdbe0; }
.stain .flags entry.invalid { border-color: #ff627d; }
.stain .flags .problem { color: #ff91a3; }
.stain .flags .list { border-top: 1px solid #353539; border-bottom: 1px solid #353539; }
.stain .flags .flag { padding: 7px 12px 7px 2px; }
.stain .flags .flag + .flag { border-top: 1px solid #26262b; }
.stain .flags .key { font-family: monospace; font-size: .83em; }
.stain .flags switch { background: #414147; border: 0; }
.stain .flags switch:checked { background: #d60024; }
.stain .flags switch slider { background: #fafafa; border-color: transparent; }
.stain .flags switch:focus-visible { outline: 2px solid #fafafa; outline-offset: 1px; }
.stain.compact .flags .flag { padding-top: 4px; padding-bottom: 4px; }
.stain.compact .flags button.action { min-height: 27px; padding: 0 10px; }
.stain.compact .flags button.cap { min-height: 28px; min-width: 30px; }
"""


def label(text="", *styles, **options):
    return Gtk.Label(label=text, xalign=0, wrap=True, wrap_mode=Pango.WrapMode.WORD_CHAR,
                     css_classes=styles, **options)


def column(spacing=6):
    return Gtk.Box(orientation=Gtk.Orientation.VERTICAL, spacing=spacing)


def scroll(child, style):
    view = Gtk.ScrolledWindow(vexpand=True, hscrollbar_policy=Gtk.PolicyType.NEVER,
                              css_classes=[style])
    view.set_child(child)
    return view


def accessible(widget, text):
    widget.update_property([Gtk.AccessibleProperty.LABEL], [text])


class FlagsPage(Gtk.Stack):
    def __init__(self, window, on_back):
        super().__init__(hhomogeneous=False, vhomogeneous=False, vexpand=True,
                         css_classes=["page", "flags"])
        self.back = on_back
        self.handlers = []
        self.pending = {}
        self.dialog = None
        self.updating = False
        self.rows = {}
        self.provider = Gtk.CssProvider()
        self.provider.load_from_data(STYLE.encode())
        self.display = window.get_display()
        self.compact = window.has_css_class("compact")
        Gtk.StyleContext.add_provider_for_display(
            self.display, self.provider, Gtk.STYLE_PROVIDER_PRIORITY_APPLICATION)
        self._build_editor()
        self._build_import()
        self._build_confirmation()
        self._connect(self, "map", self._load)

    def _connect(self, widget, signal, callback, *args):
        self.handlers.append((widget, widget.connect(signal, callback, *args)))

    def release(self):
        self._close_dialog()
        for widget, handler in self.handlers:
            widget.disconnect(handler)
        self.handlers.clear()
        self.pending.clear()
        self.back = None
        Gtk.StyleContext.remove_provider_for_display(self.display, self.provider)

    def _button(self, text, action, *styles, primary=False):
        button = Gtk.Button(label=text, css_classes=["action", *styles])
        if primary:
            button.add_css_class("primary")
        self._connect(button, "activate", lambda b: self.pending.update({b: True}))
        self._connect(button, "unmap", self._invalidate)
        self._connect(button, "notify::sensitive", self._invalidate)
        self._connect(button, "clicked", self._clicked, action)
        return button

    def _invalidate(self, button, *_):
        # GTK animates keyboard activation before delivering the click.
        if button in self.pending:
            self.pending[button] = False

    def _clicked(self, button, action):
        if self.pending.pop(button, True) and button.get_mapped() and button.is_sensitive():
            action()

    def _header(self, page, title, back, tool):
        bar = Gtk.Box(spacing=6)
        button = self._button("", self.on_escape)
        button.set_css_classes(["cap"])
        button.set_icon_name("go-previous-symbolic")
        button.set_tooltip_text(back)
        accessible(button, back)
        bar.append(button)
        bar.append(label(title, "heading", hexpand=True))
        bar.append(tool)
        page.append(bar)

    def _build_editor(self):
        self.editor = column(3 if self.compact else 8)
        self.add_child(self.editor)
        self.import_button = self._button("Import JSON", self._start_import, "tool")
        self._header(self.editor, "FastFlags", "Back to Settings", self.import_button)
        filters = Gtk.Box(spacing=8)
        self.search = Gtk.SearchEntry(placeholder_text="Find a flag", hexpand=True)
        accessible(self.search, "Find a flag")
        self.enabled = Gtk.ToggleButton(css_classes=["action", "tool"])
        self.enabled.set_tooltip_text("Show only enabled overrides")
        self._connect(self.search, "changed", self._filter)
        self._connect(self.search, "stop-search", self._stop_search)
        self._connect(self.enabled, "toggled", self._filter)
        filters.append(self.search)
        filters.append(self.enabled)
        self.editor.append(filters)

        rows = column(0)
        self.no_matches = label("", "hint", margin_top=12)
        rows.append(self.no_matches)
        # A wrapped name must still read exactly like the JSON key.
        attributes = Pango.AttrList()
        attributes.insert(Pango.attr_insert_hyphens_new(False))
        for name, spec in flags.FLAGS.items():
            row = Gtk.Box(spacing=10, css_classes=["flag"])
            toggle = Gtk.Switch(valign=Gtk.Align.CENTER,
                                tooltip_text="Turn off to use the Roblox default.")
            accessible(toggle, "Enable " + spec.label)
            toggle.update_property([Gtk.AccessibleProperty.DESCRIPTION], [spec.hint])
            row.append(toggle)
            details = column(2)
            details.set_hexpand(True)
            details.set_tooltip_text(f"{name}\n{spec.hint}")
            details.append(label(spec.label, "setting"))
            key = label(name, "hint", "key", attributes=attributes)
            if self.compact:
                key.set_wrap(False)
                key.set_ellipsize(Pango.EllipsizeMode.MIDDLE)
            details.append(key)
            row.append(details)
            default = Gtk.Label(label="Default", css_classes=["hint"])
            row.append(default)
            if spec.kind == "bool":
                value = Gtk.DropDown.new_from_strings(["True", "False"])
                signal = "notify::selected"
            else:
                value = Gtk.Entry(width_chars=9, max_width_chars=11, placeholder_text="Integer",
                                  input_purpose=Gtk.InputPurpose.NUMBER)
                signal = "changed"
            value.set_valign(Gtk.Align.CENTER)
            value.set_tooltip_text(spec.hint)
            accessible(value, name)
            row.append(value)
            rows.append(row)
            self.rows[name] = (row, toggle, default, value)
            self._connect(toggle, "notify::active", self._toggle, value)
            self._connect(value, signal, self._refresh)

        self.list = scroll(rows, "list")
        self.editor.append(self.list)
        self.status = label("", "hint", accessible_role=Gtk.AccessibleRole.STATUS)
        self.editor.append(self.status)
        actions = Gtk.Box(spacing=10)
        self.reset = self._button("Reset all", lambda: self._confirm(True))
        self.save = self._button("Save flags", self._save, primary=True)
        self.save.set_hexpand(True)
        actions.append(self.reset)
        actions.append(self.save)
        self.editor.append(actions)

    def _stop_search(self, search):
        # GtkSearchEntry consumes Escape before the launcher shortcut can run.
        if search.get_text():
            search.set_text("")
        else:
            self.on_escape()

    def _filter(self, *_):
        query = self.search.get_text().strip().casefold()
        only_enabled = self.enabled.get_active()
        found = False
        for name, (row, toggle, _, _) in self.rows.items():
            spec = flags.FLAGS[name]
            visible = ((not only_enabled or toggle.get_active())
                       and query in f"{name} {spec.label} {spec.group}".casefold())
            row.set_visible(visible)
            found |= visible
        self.no_matches.set_visible(not found)
        self.no_matches.set_text("No enabled flags match. Clear the filter to browse all flags."
                                 if only_enabled else "No supported flags match this search.")

    def _set_values(self, values, replace=False):
        self.updating = True
        for name, (_, toggle, _, value) in self.rows.items():
            if not replace and name not in values:
                continue
            toggle.set_active(name in values)
            if isinstance(value, Gtk.Entry):
                value.set_text(values.get(name, ""))
            else:
                value.set_selected(1 if values.get(name) == "False" else 0)
        self.updating = False
        self._refresh()

    def _message(self, text, problem=False):
        self.status.set_text(text)
        if problem:
            self.status.add_css_class("problem")
        else:
            self.status.remove_css_class("problem")

    def _toggle(self, toggle, _property, value):
        if not self.updating:
            self._refresh()
            if toggle.get_active() and isinstance(value, Gtk.Entry):
                value.grab_focus()

    def _refresh(self, *_):
        if self.updating:
            return
        values = {}
        for name, (_, toggle, default, value) in self.rows.items():
            active = toggle.get_active()
            default.set_visible(not active)
            value.set_visible(active)
            if active:
                values[name] = (value.get_text() if isinstance(value, Gtk.Entry)
                                else value.get_selected_item().get_string())
        self.report = flags.validate(values)
        invalid = self.report.declined
        self.dirty = bool(invalid) or self.report.accepted != self.saved
        for name, (_, _, _, value) in self.rows.items():
            if (name in invalid) == value.has_css_class("invalid"):
                continue
            if name in invalid:
                value.add_css_class("invalid")
                value.update_state([Gtk.AccessibleState.INVALID], [Gtk.AccessibleInvalidState.TRUE])
            else:
                value.remove_css_class("invalid")
                value.reset_state(Gtk.AccessibleState.INVALID)
            value.set_tooltip_text(invalid.get(name, flags.FLAGS[name].hint))
        self.enabled.set_label(f"Enabled ({len(values)})")
        self._filter()
        self.save.set_sensitive(self.dirty and not invalid and not self.load_error)
        self.reset.set_sensitive(bool(self.saved or values or self.load_error))
        if self.load_error:
            self._message(self.load_error, True)
        elif invalid:
            name = next(iter(invalid))
            self._message(f"{flags.FLAGS[name].label} — {invalid[name]}", True)
        elif self.dirty:
            self._message("Unsaved changes. Save flags, then restart Roblox.")
        elif values:
            self._message(SAVED)
        else:
            self._message("Switch on a flag to edit it. Support varies by Roblox client.")

    def _load(self, *_):
        self.saved = {}
        self.load_error = ""
        try:
            self.saved = flags.load()
        except ValueError:
            self.load_error = "Invalid saved flags. Use Reset all to restore Roblox defaults."
        except OSError:
            self.load_error = "Couldn’t read saved flags. Check folder permissions."
        self.import_button.set_sensitive(not self.load_error)
        self.list.set_sensitive(not self.load_error)
        self.search.set_text("")
        self.enabled.set_active(False)
        self._set_values(self.saved, replace=True)
        self.set_visible_child(self.editor)
        self.list.get_vadjustment().set_value(0)
        self.search.grab_focus()

    def _save(self):
        try:
            self.saved = flags.save(self.report.accepted)
        except (ValueError, OSError):
            self._message("Couldn’t save flags. Check the values and folder permissions.", True)
            return
        self._set_values(self.saved, replace=True)
        if not self.saved:
            self._message(CLEARED)

    def _build_import(self):
        self.importer = column(3 if self.compact else 8)
        self.add_child(self.importer)
        self.choose = self._button("Open file…", self._choose_file, "tool")
        self._header(self.importer, "Import JSON", "Back to FastFlags", self.choose)
        self.instructions = label("", "hint")
        self.importer.append(self.instructions)
        self.paste = Gtk.TextView(monospace=True, wrap_mode=Gtk.WrapMode.WORD_CHAR,
                                  accepts_tab=False)
        self.source = Gtk.TextBuffer()
        self._connect(self.source, "insert-text", self._limit_paste)
        self._connect(self.source, "changed", self._source_changed)
        self.importer.append(scroll(self.paste, "json"))
        self.issue = label("", "hint", "problem", accessible_role=Gtk.AccessibleRole.ALERT,
                           lines=2, ellipsize=Pango.EllipsizeMode.END)
        self.importer.append(self.issue)
        actions = Gtk.Box(spacing=10)
        self.cancel = self._button("Cancel", self.on_escape)
        self.review = self._button("Review", self._review, primary=True)
        self.merge = self._button("Merge flags", self._merge, primary=True)
        for button in (self.cancel, self.review, self.merge):
            button.set_hexpand(button != self.cancel)
            actions.append(button)
        self.importer.append(actions)

    def _limit_paste(self, source, _where, text, length):
        # Reject an oversized paste before GTK tries to lay out a very long line.
        if length > flags.MAX_BYTES or source.get_char_count() + len(text) > flags.MAX_BYTES:
            source.stop_emission_by_name("insert-text")
            self.review.set_sensitive(False)
            self._import_error(f"FastFlags JSON exceeds the {flags.MAX_BYTES // 1024} KiB limit.")

    def _source_changed(self, source):
        self.issue.set_visible(False)
        self.review.set_sensitive(source.get_char_count() > 0)

    def _start_import(self):
        self.source.set_text("")
        self._paste_mode()

    def _paste_mode(self):
        self.preview = None
        self.instructions.set_text("Paste a JSON object or open a file to review its flags.")
        self.choose.set_visible(True)
        self._source_changed(self.source)
        self.review.set_visible(True)
        self.merge.set_visible(False)
        self.cancel.set_label("Cancel")
        accessible(self.paste, "Paste FastFlags JSON")
        self.paste.set_buffer(self.source)
        self.paste.set_editable(True)
        self.set_visible_child(self.importer)
        self.paste.grab_focus()

    def _choose_file(self):
        self.dialog = Gtk.FileChooserNative.new("Import FastFlags JSON", self.get_root(),
                                               Gtk.FileChooserAction.OPEN, "Open", "Cancel")
        self.dialog.set_modal(True)
        self.response = self.dialog.connect("response", self._file_response)
        self.dialog.show()

    def _close_dialog(self):
        if self.dialog:
            self.dialog.disconnect(self.response)
            self.dialog.destroy()
            self.dialog = None

    def _file_response(self, dialog, response):
        file = dialog.get_file() if response == Gtk.ResponseType.ACCEPT else None
        self._close_dialog()
        if file:
            self._review(file.get_path())

    def _import_error(self, message):
        self.issue.set_label(message)
        self.issue.set_tooltip_text(message)
        self.issue.set_visible(True)

    def _review(self, path=""):
        try:
            if path is None:
                raise ValueError("Select a local JSON file.")
            if path:
                report = flags.read(Path(path))
            else:
                report = flags.parse(self.source.get_text(*self.source.get_bounds(), True))
        except (ValueError, OSError) as error:
            self._import_error(str(error) if isinstance(error, ValueError)
                               else "Couldn’t read the file. Check its permissions.")
            return
        self.preview = report
        self.issue.set_visible(False)
        action = "Only matching flags will be replaced." if report.accepted else "Nothing to merge."
        self.instructions.set_text(f"{len(report.accepted)} supported · {len(report.declined)} skipped"
                                   f" · {action}")
        lines = [f"{name} = {value}" for name, value in report.accepted.items()]
        if report.declined:
            lines.append("\nSkipped" if lines else "Skipped")
            lines.extend(f"{flags.display_name(name)} — {reason}"
                         for name, reason in report.declined.items())
        preview = Gtk.TextBuffer()
        preview.set_text("\n".join(lines) or "This object has no flags.")
        accessible(self.paste, "FastFlags import review")
        self.paste.set_buffer(preview)
        self.paste.set_editable(False)
        self.choose.set_visible(False)
        self.review.set_visible(False)
        self.merge.set_visible(True)
        self.merge.set_sensitive(bool(report.accepted))
        self.cancel.set_label("Back")
        self.cancel.grab_focus()

    def _merge(self):
        self.search.set_text("")
        self.enabled.set_active(True)
        self._set_values(self.preview.accepted)
        self.list.get_vadjustment().set_value(0)
        self._return_to_editor()

    def _return_to_editor(self):
        if self.get_visible_child() == self.importer:
            self.preview = None
            self.source.set_text("")
            self.paste.set_buffer(self.source)
        self.set_visible_child(self.editor)
        self.search.grab_focus()

    def _build_confirmation(self):
        self.confirm = column(12)
        self.add_child(self.confirm)
        self.question = label("", "heading", vexpand=True, valign=Gtk.Align.END)
        self.explanation = label("", "hint", vexpand=True, valign=Gtk.Align.START)
        self.confirm.append(self.question)
        self.confirm.append(self.explanation)
        actions = Gtk.Box(spacing=10, homogeneous=True)
        self.keep = self._button("Cancel", self.on_escape)
        self.restore = self._button("Reset all", self._reset, primary=True)
        self.discard = self._button("Discard", self.back, primary=True)
        for button in (self.keep, self.restore, self.discard):
            actions.append(button)
        self.confirm.append(actions)

    def _confirm(self, reset):
        self.question.set_text("Reset all FastFlags?" if reset else "Discard unsaved changes?")
        self.explanation.set_text("This removes all saved flags and edits. Other settings stay the same."
                                  if reset else "Your saved FastFlags will stay as they are.")
        self.restore.set_visible(reset)
        self.discard.set_visible(not reset)
        self.set_visible_child(self.confirm)
        self.keep.grab_focus()

    def _reset(self):
        try:
            flags.reset()
        except (OSError, ValueError):
            self.explanation.set_text("Couldn’t reset flags. Check folder permissions.")
            return
        self._load()
        if not self.load_error:
            self._message(CLEARED)

    def click_target(self):
        # Review and Merge share the same area. Each step needs its own click.
        return self.get_visible_child(), self.merge.get_visible()

    def on_escape(self):
        page = self.get_visible_child()
        if page == self.importer and self.preview is not None:
            self._paste_mode()
        elif page != self.editor:
            self._return_to_editor()
        elif self.dirty:
            self._confirm(False)
        else:
            self.back()


def build_flags_page(window, on_back):
    return FlagsPage(window, on_back)
