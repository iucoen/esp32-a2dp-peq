"""Exercise the Linux editor protocol against the same C code as the firmware."""
import ctypes as ct
from pathlib import Path
import subprocess
import sys
import tempfile
import unittest
from unittest.mock import Mock

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT / "tools/linux-peq"))

from model import Band, Preset, response_samples
from peq_config import load_editable_profile
from receiver import BYPASS, COEFFICIENTS, CONTROL, CUSTOM, RAM, STATUS, Receiver
from att import GattConnection


class Firmware:
    def __init__(self, filename):
        self.lib = ct.CDLL(str(filename))
        self.lib.test_reset()
        self.lib.audio_eq_snapshot.argtypes = (ct.POINTER(ct.c_size_t),)
        self.lib.audio_eq_snapshot.restype = ct.POINTER(ct.c_uint8)
        for operation in (self.lib.audio_eq_control, self.lib.audio_eq_coefficients):
            operation.argtypes = (ct.c_char_p, ct.c_size_t)
            operation.restype = ct.c_uint8
        self.fail_band = False

    def read(self, characteristic):
        if characteristic == STATUS:
            status = (ct.c_uint8 * 20)()
            self.lib.audio_eq_status(status)
            return bytes(status)
        if characteristic == CONTROL:
            length = ct.c_size_t()
            result = self.lib.audio_eq_snapshot(ct.byref(length))
            return ct.string_at(result, length.value)
        raise AssertionError(f"Unexpected read {characteristic}")

    def write(self, characteristic, data):
        if characteristic == COEFFICIENTS:
            if self.fail_band:
                raise OSError("Interrupted coefficient write")
            operation = self.lib.audio_eq_coefficients
        elif characteristic == CONTROL:
            operation = self.lib.audio_eq_control
        else:
            raise AssertionError(f"Unexpected write {characteristic}")
        if result := operation(data, ct.c_size_t(len(data))):
            raise ValueError(f"Firmware error {result} for {data!r}")


class LinuxEditorTests(unittest.TestCase):
    def setUp(self):
        directory = tempfile.TemporaryDirectory()
        self.addCleanup(directory.cleanup)
        self.path = Path(directory.name)

    def test_presets_and_quantized_response(self):
        preset = Preset("Mixed", -6.25, [
            Band(True, "PK", 1000, 5, 1.2), Band(True, "LS", 50, -4.25, 0.8),
            Band(False, "HS", 12345, -2, 1), Band(True, "LP", 13000),
            Band(True, "HP", 30),
        ])
        self.assertEqual(Preset.from_json(preset.json()), preset)
        path = self.path / "Mixed.txt"
        path.write_text(preset.text())
        wire = preset.wire()
        self.assertEqual(Preset.load(path).wire()["bands"], wire["bands"])
        cli = load_editable_profile(path)
        self.assertEqual(cli["bands"], wire["bands"])
        # APO text uses Butterworth Q for pass filters irrespective of its Q field.
        self.assertEqual(cli["parameters"][:3], wire["parameters"][:3])
        self.assertTrue(all(db == 0 for _, db in response_samples(wire, False)))
        self.assertTrue(any(db > 4 for _, db in response_samples(wire, True)))
        with self.assertRaisesRegex(ValueError, "at most 10"):
            Preset("Too many", 0, [Band() for _ in range(11)]).wire()

    def test_receiver_workflow(self):
        bridge = self.path / "bridge.c"
        bridge.write_text('#include "audio_dsp.c"\n#include "audio_dsp_profiles.c"\n'
                          '#include "audio_eq_host.h"\n'
                          'void test_reset(void) { audio_eq_init(&mock_storage, NULL); }\n'
                          'unsigned test_saves(void) { return flash_writes; }\n')
        library = self.path / "firmware.so"
        subprocess.run(["cc", "-std=c11", "-shared", "-fPIC", "-I", str(ROOT / "tests"),
                        "-I", str(ROOT / "components/audio_dsp"), str(bridge),
                        "-o", str(library)], check=True)
        firmware = Firmware(library)
        receiver = Receiver(firmware)
        self.assertEqual(receiver.initialize(), (BYPASS, None))
        preset = Preset("Custom", -7, [Band(enabled=True, gain=3)])
        original = preset.wire()
        receiver.preview(original)
        self.assertEqual(receiver.status["selected"], RAM)
        self.assertEqual(receiver.read_profile(RAM), original)
        self.assertEqual(firmware.lib.test_saves(), 0)

        preset.bands[0].gain = 5
        firmware.fail_band = True
        with self.assertRaises(OSError):
            receiver.preview(preset.wire())
        firmware.fail_band = False
        self.assertFalse(receiver.refresh()["bulk_update"])
        self.assertEqual(receiver.read_profile(RAM), original)

        receiver.save(2, original)
        self.assertEqual(firmware.lib.test_saves(), 1)
        self.assertEqual(receiver.read_profile(2), original)
        preset.bands[0].gain = 3
        preset.preamp = -8
        edited = preset.wire()
        receiver.preview(edited)
        self.assertEqual(Receiver(firmware).initialize(), (2, edited))
        receiver.command(4, 4)
        self.assertEqual(Receiver(firmware).initialize(), (CUSTOM, edited))
        receiver.set_eq(False)
        self.assertFalse(receiver.status["eq_enabled"])
        receiver.select(BYPASS)
        self.assertEqual(Receiver(firmware).initialize(), (BYPASS, edited))

        firmware.lib.test_reset()
        restarted = Receiver(firmware)
        self.assertEqual(restarted.initialize(), (4, edited))
        self.assertEqual(restarted.status["selected"], RAM)
        self.assertEqual(firmware.lib.test_saves(), 2)

    def test_att_long_read_at_default_mtu(self):
        channel = Mock()
        channel.send.side_effect = len
        data = bytes(range(143))
        responses = [bytes([0x0b if offset == 0 else 0x0d]) + data[offset:offset + 22]
                     for offset in range(0, len(data), 22)]
        channel.recvmsg.side_effect = [(response, [], 0, None) for response in responses]
        connection = GattConnection(channel)
        connection.handles[CONTROL] = 0x2a
        self.assertEqual(connection.read(CONTROL), data)
        self.assertEqual([call.args[0] for call in channel.send.call_args_list],
                         [b"\x0a\x2a\x00"] + [bytes([0x0c, 0x2a, 0, offset, 0])
                                                for offset in range(22, len(data), 22)])


if __name__ == "__main__":
    unittest.main()
