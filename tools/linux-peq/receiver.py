"""PEQ protocol 4 editor operations, independent of the desktop and transport."""
from model import MAX_BANDS
from peq import (COEFFICIENTS, CONTROL, STATUS, decode_parameters, decode_profile,
                 decode_status, encode_profile)

RAM, BYPASS, CUSTOM = 254, 255, 254


class Receiver:
    def __init__(self, transport):
        self.transport = transport
        self.status = None
        self.slots = {}
        self.last_ram = None

    def refresh(self):
        data = self.transport.read(STATUS)
        status = decode_status(data)
        if status["selected"] not in (None, RAM, *range(8)):
            raise ValueError("Invalid receiver profile selection.")
        self.status = status
        return status

    def command(self, *data):
        if self.status is None:
            raise ValueError("Read protocol 4 receiver status before writing.")
        self.transport.write(CONTROL, bytes(data))

    def read_profile(self, slot):
        self.command(7, slot)
        profile = decode_profile(self.transport.read(CONTROL))
        if profile.pop("slot") != slot:
            raise ValueError("Receiver returned the wrong profile snapshot.")
        self.command(8, slot)
        profile["parameters"] = decode_parameters(self.transport.read(CONTROL), slot, len(profile["bands"]))
        return profile

    def load_slot(self, slot):
        self.last_ram = None
        self.command(1, slot)
        self.refresh()

    def update_ram(self, profile):
        header, sections = encode_profile(profile, 0)
        previous = self.last_ram
        try:
            self.command(11)
            if not self.status["ram_loaded"]:
                self.command(1, BYPASS)
                previous = None
            if (previous is None or previous["name"] != profile["name"]
                    or previous["preamp"] != profile["preamp"]
                    or len(previous["bands"]) != len(sections)):
                self.command(*header)
            for index, section in enumerate(sections):
                param = profile["parameters"][index]
                if (previous is not None and index < len(previous["bands"])
                        and previous["bands"][index] == profile["bands"][index]
                        and previous["parameters"][index] == param):
                    continue
                self.command(3, index, *param)
                self.transport.write(COEFFICIENTS, section)
            self.command(12)
        except Exception:
            self.last_ram = None
            try:
                self.command(9)
            except Exception:
                pass  # Disconnect also discards staging.
            raise
        self.last_ram = profile

    def initialize(self):
        status = self.refresh()
        self.slots = {slot: self.read_profile(slot) for slot in status["occupied_slots"]}
        selected = status["selected"]
        if selected in self.slots:
            self.load_slot(selected)
            self.select(RAM)
            return selected, self.slots[selected]
        if selected not in (None, RAM):
            raise ValueError("The selected slot is missing from the receiver.")
        profile = self.read_profile(RAM) if status["ram_loaded"] else None
        if selected is None:
            return BYPASS, profile
        if profile is None:
            raise ValueError("The active RAM profile is missing from the receiver.")
        matches = [slot for slot, saved in self.slots.items()
                   if len(profile["bands"]) <= MAX_BANDS
                   and saved["name"] == profile["name"]
                   and saved["parameters"] == profile["parameters"]]
        return (matches[0] if len(matches) == 1 else CUSTOM), profile

    def select(self, slot):
        self.command(5, slot)
        self.refresh()

    def preview(self, profile):
        self.update_ram(profile)
        if self.status["selected"] != RAM:
            self.command(5, RAM)
        self.refresh()

    def set_eq(self, enabled):
        self.command(6, int(enabled))
        self.refresh()

    def save(self, slot, profile):
        self.update_ram(profile)
        self.command(4, slot)
        saved = self.read_profile(slot)
        if saved != profile:
            raise ValueError("Saved profile did not match coefficient and parameter readback.")
        self.slots[slot] = saved
        self.refresh()
