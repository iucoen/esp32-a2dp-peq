#!/usr/bin/env python3
"""PEQ Remote for Linux."""
from concurrent.futures import ThreadPoolExecutor
from dataclasses import replace
from decimal import Decimal, ROUND_HALF_UP
import locale
from pathlib import Path

import gi

gi.require_version("Gtk", "3.0")
gi.require_foreign("cairo")
from gi.repository import Gio, GLib, Gtk, Pango

from model import Band, FILTERS, MAX_BANDS, Preset, Q_MAX, Q_MIN
from bluez import BlueZ
from graph import ResponseGraph
from receiver import BYPASS, CUSTOM, RAM, Receiver


COMPACT_STYLE = b"""
.peq-compact { font-size: 0.9em; }
.peq-compact button {
    min-height: 20px;
    min-width: 0;
    padding: 1px 7px;
}
.peq-compact entry {
    min-height: 20px;
    padding: 1px 5px;
}
.peq-compact spinbutton button {
    min-width: 14px;
    padding: 0 3px;
}
.peq-compact menuitem {
    min-height: 20px;
    padding: 2px 7px;
}
"""


def flat_profile():
    return dict(name="Bypass", preamp=65535, bands=[], parameters=[])


def spin(value, minimum, maximum, step, digits, label):
    control = Gtk.SpinButton.new_with_range(minimum, maximum, step)
    control.set_digits(digits)
    control.set_value(value)
    control.set_numeric(True)
    control.set_update_policy(Gtk.SpinButtonUpdatePolicy.IF_VALID)
    control.get_accessible().set_name(label)
    return control


class RoundedSpinButton(Gtk.SpinButton):
    def __init__(self, value, minimum, maximum, step, places, label):
        self.quantum = Decimal(1).scaleb(-places)
        self.decimal_point = locale.localeconv()["decimal_point"]
        self.displayed = ""
        adjustment = Gtk.Adjustment(value=value, lower=minimum, upper=maximum,
                                    step_increment=step, page_increment=10 * step)
        super().__init__(adjustment=adjustment, climb_rate=step, digits=12, numeric=True, width_chars=8)
        self.set_update_policy(Gtk.SpinButtonUpdatePolicy.IF_VALID)
        self.get_accessible().set_name(label)
        self.do_output()

    def do_output(self):
        value = Decimal(str(self.get_value())).quantize(self.quantum, rounding=ROUND_HALF_UP)
        text = format(value, "f")
        if "." in text:
            text = text.rstrip("0").rstrip(".")
        self.displayed = text.replace(".", self.decimal_point) if value else "0"
        self.set_text(self.displayed)
        return True

    def do_input(self, _new_value):
        # GTK reads the entry even when the user leaves it without editing.
        # Let its default parser see the original value in that case.
        text = self.get_text()
        if text == self.displayed:
            original = format(Decimal(str(self.get_value())), "f")
            self.set_text(original.replace(".", self.decimal_point))
        elif not any(character.isdecimal() for character in text):
            return Gtk.INPUT_ERROR
        return 0


def gain_controls(value, minimum, maximum, slider_min, slider_max, slider_step, label, changed):
    number = RoundedSpinButton(value, minimum, maximum, 1 / 256, 1, label)
    slider = Gtk.Scale.new_with_range(Gtk.Orientation.HORIZONTAL, slider_min, slider_max, slider_step)
    slider.set_draw_value(False)
    slider.set_hexpand(True)
    slider.set_value(value)
    slider.get_accessible().set_name(label + " slider")

    def update_slider(_):
        level = number.get_value()
        slider.handler_block(slider_handler)
        slider.set_range(min(slider_min, level), max(slider_max, level))
        slider.set_value(level)
        slider.handler_unblock(slider_handler)
        changed(level)

    def update_number(_):
        number.set_value(slider.get_value())

    slider.set_range(min(slider_min, value), max(slider_max, value))
    slider.set_value(value)
    slider_handler = slider.connect("value-changed", update_number)
    number.connect("value-changed", update_slider)
    return slider, number


class EditorWindow(Gtk.ApplicationWindow):
    def __init__(self, app):
        super().__init__(application=app, title="PEQ Remote")
        self.set_default_size(720, 650)
        style = Gtk.CssProvider()
        style.load_from_data(COMPACT_STYLE)
        Gtk.StyleContext.add_provider_for_screen(self.get_screen(), style,
                                                 Gtk.STYLE_PROVIDER_PRIORITY_APPLICATION)
        self.get_style_context().add_class("peq-compact")
        self.worker = ThreadPoolExecutor(max_workers=1, thread_name_prefix="Bluetooth")
        self.transport = BlueZ()
        self.receiver = Receiver(self.transport)
        self.connected = False
        self.busy = False
        self.live = False
        self.polling = False
        self.closed = False
        self.dialog_open = False
        self.devices = {}
        self.status = None
        self.slots = {}
        self.choice = CUSTOM
        self.opaque = None
        self.readback = None
        self.debounce = 0
        self.dirty = False
        self.draft_path = Path(GLib.get_user_config_dir()) / "peq-remote" / "draft.json"
        self.notice = "Connect a receiver to apply edits live."
        self.error = ""
        try:
            self.preset = Preset.load(self.draft_path)
        except (ValueError, OSError):
            self.preset = Preset("Custom", 0)

        content = Gtk.Box(orientation=Gtk.Orientation.VERTICAL, spacing=7, margin=12)
        self.add(content)
        connection = Gtk.Box(spacing=7)
        self.devices_menu = Gtk.ComboBoxText()
        self.devices_menu.set_tooltip_text("Discovered EQ receivers")
        self.devices_menu.connect("changed", lambda *_: self.update_connection_button())
        self.connection_button = Gtk.Button(label="Connect")
        self.connection_button.connect("clicked", self.connection_clicked)
        self.connection_label = self.label("Looking for EQ receivers…")
        self.connection_label.set_ellipsize(Pango.EllipsizeMode.END)
        connection.pack_start(self.devices_menu, False, False, 0)
        connection.pack_start(self.connection_label, True, True, 0)
        connection.pack_end(self.connection_button, False, False, 0)
        content.pack_start(connection, False, False, 0)
        content.pack_start(Gtk.Separator(), False, False, 0)

        actions = Gtk.Box(spacing=8)
        actions.pack_start(self.label("Profile"), False, False, 0)
        self.profile_button = Gtk.MenuButton()
        self.profile_button.set_size_request(145, -1)
        actions.pack_start(self.profile_button, False, False, 0)
        self.progress = Gtk.Spinner()
        self.import_button = Gtk.Button(label="Import…")
        self.import_button.connect("clicked", lambda *_: self.choose_file())
        self.export_button = Gtk.MenuButton(label="Export")
        self.export_button.set_popup(self.menu([
            ("Editable preset (.json)…", lambda: self.choose_file("json"), True),
            ("Equalizer APO text…", lambda: self.choose_file("txt"), True),
        ]))
        self.save_button = Gtk.Button(label="Save As…")
        self.save_button.connect("clicked", self.save_clicked)
        for widget in (self.progress, self.save_button, self.export_button, self.import_button):
            actions.pack_end(widget, False, False, 0)
        content.pack_start(actions, False, False, 0)

        self.preamp_row = Gtk.Box(spacing=8)
        content.pack_start(self.preamp_row, False, False, 0)
        self.graph = ResponseGraph()
        content.pack_start(self.graph, False, False, 0)
        header = Gtk.Box(spacing=8)
        header.pack_start(self.label("Parametric filters"), True, True, 0)
        self.band_count = spin(10, 0, MAX_BANDS, 1, 0, "Band count")
        self.band_count_handler = self.band_count.connect("value-changed", self.resize_bands)
        header.pack_end(self.band_count, False, False, 0)
        header.pack_end(self.label(f"Bands (max {MAX_BANDS})"), False, False, 0)
        content.pack_start(header, False, False, 0)

        self.bands = Gtk.Grid(column_spacing=8, row_spacing=3)
        content.pack_start(self.bands, False, False, 0)
        self.footer = self.label("")
        self.footer.set_selectable(True)
        self.footer.set_line_wrap(True)
        content.pack_start(self.footer, False, False, 0)

        self.rebuild_editor()
        self.rebuild_profiles()
        self.show_all()
        self.render()
        self.connect("destroy", self.close)
        keys = Gtk.AccelGroup()
        self.add_accel_group(keys)
        key, modifiers = Gtk.accelerator_parse("<Primary>o")
        self.import_button.add_accelerator("clicked", keys, key, modifiers, Gtk.AccelFlags.VISIBLE)
        self.poll_timer = GLib.timeout_add(1000, self.poll)
        self.poll()

    @staticmethod
    def label(value):
        return Gtk.Label(label=value, xalign=0)

    @staticmethod
    def menu(items):
        menu = Gtk.Menu()
        menu.get_style_context().add_class("peq-compact")
        for title, callback, enabled in items:
            item = Gtk.MenuItem(label=title)
            item.set_sensitive(enabled)
            item.connect("activate", lambda _, action=callback: action())
            menu.append(item)
        menu.show_all()
        return menu

    def slot_title(self, slot):
        saved = self.slots.get(slot)
        return f"{slot + 1} · {saved['name'] or 'Unnamed'}" if saved else f"{slot + 1} · Empty"

    def rebuild_profiles(self):
        title = "Bypass" if self.choice == BYPASS else "Custom"
        if self.choice in range(8):
            title = self.slot_title(self.choice)
        self.profile_button.set_label(title)
        options = [("Bypass", lambda: self.choose(BYPASS), True)]
        options.extend((self.slot_title(slot), lambda i=slot: self.choose(i), self.connected)
                       for slot in range(8))
        options.append(("Custom", lambda: self.choose(CUSTOM), True))
        self.profile_button.set_popup(self.menu(options))

    def rebuild_editor(self):
        for child in self.preamp_row.get_children():
            child.destroy()
        slider, number = gain_controls(self.preset.preamp, -120, 0, -24, 0, 0.25, "Preamp",
                                       self.change_preamp)
        for widget in (self.label("Preamp"), slider, number, self.label("dB")):
            self.preamp_row.pack_start(widget, widget is slider, widget is slider, 0)
        self.eq = Gtk.Switch(valign=Gtk.Align.CENTER)
        self.eq.get_accessible().set_name("Enable EQ filters")
        self.eq.set_tooltip_text("Bypass the filters while retaining preamp attenuation")
        self.eq.connect("state-set", self.switch_eq)
        self.preamp_row.pack_end(self.eq, False, False, 0)
        self.preamp_row.pack_end(self.label("EQ"), False, False, 0)
        self.preamp_row.show_all()
        self.rebuild_bands()

    def rebuild_bands(self):
        for child in self.bands.get_children():
            child.destroy()
        self.band_count.handler_block(self.band_count_handler)
        self.band_count.set_value(len(self.preset.bands))
        self.band_count.handler_unblock(self.band_count_handler)
        for column, text in enumerate(("On", "Filter", "Hz", "Gain", "dB", "Q")):
            self.bands.attach(self.label(text), column, 0, 1, 1)
        for row, band in enumerate(self.preset.bands, 1):
            self.add_band_row(row, band)
        self.bands.show_all()

    def add_band_row(self, row, band):
        prefix = f"Band {row}"
        enabled = Gtk.CheckButton(label=str(row), active=band.enabled)
        enabled.get_accessible().set_name(prefix + " enabled")
        types = Gtk.ComboBoxText()
        types.get_accessible().set_name(prefix + " filter type")
        for key, title in FILTERS.items():
            types.append(key, title)
        types.set_active_id(band.kind)
        frequency = spin(band.frequency, 1, 22049, 1, 0, prefix + " frequency (Hz)")
        quality = RoundedSpinButton(band.q, Q_MIN, Q_MAX, 1 / 256, 2, prefix + " Q")
        gain, number = gain_controls(band.gain, -120, 120, -24, 24, 0.25, prefix + " gain",
                                    lambda value: self.change_band(band, "gain", value))

        def change_type(_):
            kind = types.get_active_id()
            for widget in (gain, number, quality):
                widget.set_sensitive(kind not in ("LP", "HP"))
            self.change_band(band, "kind", kind)

        change_type(types)
        types.connect("changed", change_type)
        enabled.connect("toggled", lambda w: self.change_band(band, "enabled", w.get_active()))
        frequency.connect("value-changed", lambda w: self.change_band(band, "frequency", w.get_value()))
        quality.connect("value-changed", lambda w: self.change_band(band, "q", w.get_value()))
        for column, widget in enumerate((enabled, types, frequency, gain, number, quality)):
            self.bands.attach(widget, column, row, 1, 1)

    def wire(self):
        try:
            return self.preset.wire(), ""
        except ValueError as exc:
            return None, str(exc)

    def render(self):
        can_edit = self.choice != BYPASS and self.opaque is None and (not self.busy or self.live)
        profile, validation = self.wire() if self.opaque is None else (self.opaque, "")
        filters = self.status["eq_enabled"] if self.status else True
        self.graph.update(flat_profile() if self.choice == BYPASS else self.readback or profile,
                          filters)
        self.bands.set_sensitive(can_edit)
        self.band_count.set_sensitive(can_edit)
        self.preamp_row.set_sensitive(can_edit)
        self.eq.set_state(filters)
        self.eq.set_active(filters)
        self.eq.set_sensitive(self.connected and not self.busy)
        self.profile_button.set_sensitive(not self.busy)
        self.import_button.set_sensitive(self.choice != BYPASS and not self.busy)
        self.export_button.set_sensitive(can_edit and not self.busy and not validation)
        self.save_button.set_label("Save As…" if self.choice == CUSTOM else "Save")
        self.save_button.set_sensitive(can_edit and self.connected and not self.busy and not validation)
        self.footer.set_text(self.error or (validation if can_edit else "") or self.notice)
        if self.busy:
            self.progress.start()
        else:
            self.progress.stop()
        self.update_connection_button()
        if self.connected and self.status:
            selected = self.status["selected"]
            source = "RAM preview" if selected == RAM else "Bypass" if selected is None else self.slot_title(selected)
            rate = self.status["sample_rate"]
            pending = self.status["applied_generation"] != self.status["desired_generation"]
            status = f"{source} · {f'{rate} Hz' if rate else 'No playback yet'} · {'Pending' if pending else 'Applied'}"
            if rate and rate != 44100 and selected is not None:
                status += " · Filters bypassed at this rate"
            self.set_connection_label(f"{self.device_name} · {status}")

    def set_connection_label(self, value):
        self.connection_label.set_text(value)
        self.connection_label.set_tooltip_text(value)

    def update_connection_button(self):
        self.devices_menu.set_visible(not self.connected)
        self.devices_menu.set_sensitive(not self.busy)
        self.connection_button.set_label("Disconnect" if self.connected else "Connect")
        self.connection_button.set_sensitive(not self.busy and
                                             (self.connected or self.devices_menu.get_active_id() is not None))

    def submit(self, work, finish):
        def complete(result):
            GLib.idle_add(deliver, result)

        def deliver(result):
            if not self.closed:
                try:
                    value = result.result()
                except Exception as exc:
                    finish(None, exc)
                else:
                    finish(value, None)
            return GLib.SOURCE_REMOVE

        self.worker.submit(work).add_done_callback(complete)

    def poll(self):
        if self.polling or self.busy:
            return GLib.SOURCE_CONTINUE
        self.polling = True
        connected = self.connected

        def finish(value, error):
            self.polling = False
            if self.busy or self.connected != connected:
                return
            if connected:
                if error or not value:
                    self.disconnect("Receiver disconnected. Local edits are retained.")
                return
            if error:
                self.update_devices({})
                message = error.message if isinstance(error, GLib.Error) else str(error)
                self.set_connection_label(f"Bluetooth discovery unavailable · {message}")
                return
            devices, powered = value
            self.update_devices(devices)
            self.set_connection_label("Choose an EQ receiver." if devices else
                                      "Looking for EQ receivers…" if powered else
                                      "Turn on a Bluetooth adapter to discover receivers.")

        self.submit(self.transport.alive if connected else self.transport.discover, finish)
        return GLib.SOURCE_CONTINUE

    def update_devices(self, devices):
        if devices != self.devices:
            selected = self.devices_menu.get_active_id()
            self.devices_menu.remove_all()
            for path, title in sorted(devices.items(), key=lambda item: item[1]):
                self.devices_menu.append(path, title)
            if selected in devices:
                self.devices_menu.set_active_id(selected)
            elif len(devices) == 1:
                self.devices_menu.set_active(0)
            self.devices = devices

    def run(self, work, done=None, *, live=False):
        self.error = ""
        self.busy, self.live = True, live
        self.render()

        def operation():
            value = work()
            return value, self.receiver.status, self.receiver.slots.copy()

        def finish(result, error):
            self.busy, self.live = False, False
            if error:
                self.error = error.message if isinstance(error, GLib.Error) else str(error)
                if self.connected and isinstance(error, OSError):
                    self.disconnect(f"{self.error} Reconnect before retrying.")
                    return
            else:
                value, self.status, self.slots = result
                if done:
                    done(value)
            self.render()
            if self.dirty:
                self.schedule()

        self.submit(operation, finish)

    def connection_clicked(self, _):
        if self.connected:
            self.disconnect("Disconnected. Local edits are retained.")
            return
        path = self.devices_menu.get_active_id()
        if path is None:
            return
        self.stop_pending()
        self.device_name = self.devices[path]
        self.set_connection_label(f"Connecting to {self.device_name}…")

        def connect():
            self.transport.connect(path)
            self.receiver.status, self.receiver.slots, self.receiver.last_ram = None, {}, None
            try:
                return self.receiver.initialize()
            except Exception:
                self.transport.disconnect()
                raise

        def ready(result):
            self.connected = True
            choice, profile = result
            self.install_choice(choice, profile)
            self.rebuild_profiles()

        self.run(connect, ready)

    def disconnect(self, notice):
        self.stop_pending()
        self.connected = False
        self.status, self.slots = None, {}
        self.rebuild_profiles()

        def disconnected(_):
            self.notice = notice
            self.set_connection_label(notice)
            self.update_devices({})

        self.run(self.transport.disconnect, disconnected)

    def install_choice(self, choice, profile):
        self.opaque = None
        self.readback = profile
        self.choice = choice
        self.notice = "Edits apply live. Save writes flash."
        if profile is not None:
            try:
                self.preset = Preset.from_wire(profile)
            except ValueError:
                self.opaque = profile
                self.notice = "This profile is read-only. Choose Custom and import an editable preset."
        else:
            self.preset = Preset("Custom", 0)
        if choice == BYPASS:
            self.notice = "Bypassed. Select a profile to edit."
        self.rebuild_editor()
        self.rebuild_profiles()

    def choose(self, choice):
        if self.busy or (choice == self.choice and choice not in range(8)):
            return
        self.stop_pending()
        if not self.connected:
            self.choice = choice
            self.opaque = None
            self.readback = None
            self.error = ""
            self.notice = "Bypassed. Select Custom to edit." if choice == BYPASS else "Connect a receiver to apply edits live."
            self.rebuild_profiles()
            self.render()
            return

        def select():
            if choice == BYPASS:
                self.receiver.select(BYPASS)
                return None
            if choice == CUSTOM:
                if self.opaque is None:
                    self.receiver.preview(self.preset.wire())
                    return None
                return self.opaque
            profile = self.receiver.slots.get(choice)
            if profile is None:
                preset = Preset(f"Slot {choice + 1}", 0)
                profile = preset.wire()
                self.receiver.preview(profile)
            else:
                self.receiver.load_slot(choice)
                self.receiver.select(RAM)
            return profile

        def selected(profile):
            if choice == CUSTOM and profile is None:
                self.choice, self.readback = choice, None
                self.notice = "Editing Custom live. Save As chooses a slot and name."
                self.rebuild_profiles()
            elif choice == BYPASS:
                self.choice = choice
                self.notice = "Bypassed. Select a profile to edit."
                self.rebuild_profiles()
            else:
                self.install_choice(choice, profile)

        self.run(select, selected)

    def switch_eq(self, _, state):
        if self.connected and not self.busy and self.choice != BYPASS and self.opaque is None:
            if state != self.status["eq_enabled"]:
                self.run(lambda: self.receiver.set_eq(state))
        return True

    def resize_bands(self, widget):
        count = widget.get_value_as_int()
        del self.preset.bands[count:]
        self.preset.bands.extend(Band() for _ in range(count - len(self.preset.bands)))
        self.rebuild_bands()
        self.edited()

    def change_preamp(self, value):
        if self.preset.preamp != value:
            self.preset.preamp = value
            self.edited()

    def change_band(self, band, attribute, value):
        if getattr(band, attribute) != value:
            setattr(band, attribute, value)
            self.edited()

    def remember(self):
        try:
            self.draft_path.parent.mkdir(parents=True, exist_ok=True)
            self.write_file(self.draft_path, self.preset.json())
        except (OSError, GLib.Error) as exc:
            self.error = f"Could not keep the local draft. {exc}"

    def edited(self):
        self.readback = None
        self.error = ""
        profile, _ = self.wire()
        if profile is not None:
            self.remember()
        self.dirty = self.connected
        self.schedule()
        self.render()

    def stop_pending(self):
        if self.debounce:
            GLib.source_remove(self.debounce)
            self.debounce = 0
        self.dirty = False

    def schedule(self):
        if self.debounce:
            GLib.source_remove(self.debounce)
            self.debounce = 0
        if self.connected and self.choice != BYPASS and self.opaque is None:
            self.debounce = GLib.timeout_add(180, self.apply_edits)

    def apply_edits(self):
        self.debounce = 0
        if not self.busy and not self.dialog_open and self.dirty and self.connected:
            profile, _ = self.wire()
            if profile is not None:
                self.dirty = False
                self.run(lambda: self.receiver.preview(profile), live=True)
        return GLib.SOURCE_REMOVE

    def save_clicked(self, _):
        if self.choice != CUSTOM:
            self.save(self.choice, self.preset.name)
            return
        dialog = Gtk.Dialog(title="Save Preset As", transient_for=self, modal=True)
        dialog.get_style_context().add_class("peq-compact")
        dialog.add_button("Cancel", Gtk.ResponseType.CANCEL)
        save = dialog.add_button("Save", Gtk.ResponseType.OK)
        dialog.set_default_response(Gtk.ResponseType.OK)
        area = dialog.get_content_area()
        area.set_spacing(10)
        area.set_border_width(14)
        slots = Gtk.ComboBoxText()
        for slot in range(8):
            slots.append_text(self.slot_title(slot))
        slots.set_active(next((slot for slot in range(8) if slot not in self.slots), 0))
        name = Gtk.Entry(text=self.preset.name, activates_default=True)
        save.set_sensitive(bool(name.get_text().strip()))
        name.connect("changed", lambda entry: save.set_sensitive(
            bool(entry.get_text().strip()) and len(entry.get_text().encode()) <= 15))
        for widget in (self.label("Destination slot"), slots, self.label("Name"), name,
                       self.label("Use up to 15 UTF-8 bytes. Saving replaces the slot\nand makes it the startup profile.")):
            area.pack_start(widget, False, False, 0)
        dialog.show_all()
        accepted = self.run_dialog(dialog)
        slot, value = slots.get_active(), name.get_text()
        dialog.destroy()
        if accepted and self.connected:
            self.save(slot, value)

    def save(self, slot, name):
        value = replace(self.preset, name=name)
        try:
            profile = value.wire()
        except ValueError as exc:
            self.error = str(exc)
            self.render()
            return
        self.stop_pending()

        def saved(_):
            self.preset = value
            self.readback = profile
            self.choice = slot
            self.notice = f"Saved and verified slot {slot + 1}. Edits continue live."
            self.remember()
            self.rebuild_profiles()

        self.run(lambda: self.receiver.save(slot, profile), saved)

    def run_dialog(self, dialog):
        self.dialog_open = True
        response = dialog.run()
        self.dialog_open = False
        if self.dirty:
            self.schedule()
        return response in (Gtk.ResponseType.ACCEPT, Gtk.ResponseType.OK)

    @staticmethod
    def write_file(path, data):
        Gio.File.new_for_path(str(path)).replace_contents(
            data.encode(), None, False, Gio.FileCreateFlags.PRIVATE, None)

    def choose_file(self, extension=None):
        action = Gtk.FileChooserAction.SAVE if extension else Gtk.FileChooserAction.OPEN
        dialog = Gtk.FileChooserNative.new("Export Preset" if extension else "Import Preset",
                                           self, action, "Export" if extension else "Import", "Cancel")
        available = (extension,) if extension else ("json", "txt")
        for suffix in available:
            file_filter = Gtk.FileFilter()
            file_filter.set_name("Editable preset" if suffix == "json" else "Equalizer APO text")
            file_filter.add_pattern("*." + "".join(f"[{char}{char.upper()}]" for char in suffix))
            dialog.add_filter(file_filter)
        if extension:
            name = self.preset.name.replace("/", "_") or "Preset"
            dialog.set_current_name(f"{name}.{extension}")
            dialog.set_do_overwrite_confirmation(True)
        if not self.run_dialog(dialog):
            dialog.destroy()
            return
        path = dialog.get_filename()
        dialog.destroy()
        if not path:
            return
        try:
            if extension:
                self.write_file(path, self.preset.json() if extension == "json" else self.preset.text())
                self.notice = f"Exported {Path(path).name}."
                self.error = ""
            else:
                preset = Preset.load(path)
                self.stop_pending()
                self.preset, self.choice = preset, CUSTOM
                self.opaque = None
                self.notice = f"Imported {preset.name}. Save As chooses a slot and name."
                self.rebuild_editor()
                self.rebuild_profiles()
                self.edited()
        except (OSError, ValueError, GLib.Error) as exc:
            self.error = str(exc)
        self.render()

    def close(self, _):
        self.closed = True
        self.stop_pending()
        GLib.source_remove(self.poll_timer)

        def cleanup():
            self.transport.disconnect()
            self.transport.stop_discovery()

        self.worker.submit(cleanup)
        self.worker.shutdown(wait=False)


def main():
    app = Gtk.Application(application_id="org.esp32_a2dp_peq.Remote")

    def activate(application):
        window = application.get_active_window() or EditorWindow(application)
        window.present()

    app.connect("activate", activate)
    return app.run(None)


if __name__ == "__main__":
    raise SystemExit(main())
