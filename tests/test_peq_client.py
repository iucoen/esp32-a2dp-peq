import importlib.util
from pathlib import Path
import struct
import unittest

spec = importlib.util.spec_from_file_location("peq_client", Path(__file__).parents[1] / "tools/peq.py")
peq = importlib.util.module_from_spec(spec)
spec.loader.exec_module(peq)
from peq_config import parse_preset


class WireFormat(unittest.TestCase):
    def test_resize_bands(self):
        profile = dict(name="Test", preamp=32768, bands=[[1 << 29, 0, 0, 0, 0]])
        padded = peq.resize_bands(profile, 20)
        self.assertEqual(padded["name"], profile["name"])
        self.assertEqual(padded["preamp"], profile["preamp"])
        self.assertEqual(padded["bands"][0], profile["bands"][0])
        self.assertEqual(padded["bands"][1:], [[1 << 30, 0, 0, 0, 0]] * 19)
        self.assertEqual(peq.resize_bands(padded, 1), profile)
        self.assertEqual(peq.resize_bands(padded, 0)["bands"], [])
        self.assertEqual(len(profile["bands"]), 1)

    def test_band_count_cli(self):
        import json
        import subprocess
        import sys
        import tempfile
        with tempfile.TemporaryDirectory() as folder:
            file = Path(folder) / "Flat.txt"
            file.write_text("Preamp: 0 dB")
            command = [sys.executable, "-B", str(Path(peq.__file__)), "upload", "0", str(file), "--dry-run", "--bands"]
            result = subprocess.run(command + ["20"], capture_output=True, text=True, check=True)
            self.assertEqual(json.loads(result.stdout)["bands"], [[1 << 30, 0, 0, 0, 0]] * 20)
            file.write_text("Filter 1: OFF PK 1000 0 1\n" * 25)
            result = subprocess.run(command + ["3"], capture_output=True, text=True, check=True)
            self.assertEqual(json.loads(result.stdout)["bands"], [[1 << 30, 0, 0, 0, 0]] * 3)
            result = subprocess.run(command + ["21"], capture_output=True, text=True)
            self.assertNotEqual(result.returncode, 0)
            self.assertIn("invalid choice", result.stderr)

    def test_rejects_unnegatable_feedback(self):
        for index in (3, 4):
            band = [1 << 30, 0, 0, 0, 0]
            band[index] = -(1 << 31)
            with self.assertRaisesRegex(ValueError, "feedback"):
                peq.encode_profile(dict(name="Raw", bands=[band]), 0)
            band[index] += 1
            peq.encode_profile(dict(name="Raw", bands=[band]), 0)
        # Feedforward coefficients do not need negation.
        peq.encode_profile(dict(name="Raw", bands=[[-(1 << 31),0,0,0,0]]), 0)

    def test_identity_upload_and_readback(self):
        profile = dict(name="Identity", preamp=32768, bands=[[1 << 30, 0, 0, 0, 0]])
        begin, bands = peq.encode_profile(profile, 2)
        self.assertEqual(begin[:4], bytes([2, 1, 0, 128]))
        self.assertEqual(len(bands[0]), 20)
        snapshot = bytearray(peq.PROFILE_BYTES)
        snapshot[:5] = bytes([4, 2, 1, 0, 128])
        snapshot[5:13] = b"Identity"
        snapshot[20:40] = bands[0]
        self.assertEqual(peq.decode_profile(snapshot), dict(slot=2, **profile))

    def test_full_upload(self):
        begin, bands = peq.encode_profile(dict(name="012345678901234", preamp=65535,
                                              bands=[[1 << 30, 0, 0, 0, 0]] * 20), 7)
        self.assertEqual(len(begin), 19)
        self.assertEqual(len(bands), 20)
        self.assertTrue(all(len(b) == 20 for b in bands))
        snapshot = bytes([4, 7]) + begin[1:4] + begin[4:] + b"".join(bands)
        decoded = peq.decode_profile(snapshot)
        self.assertEqual(decoded["name"], "012345678901234")
        self.assertEqual(len(decoded["bands"]), 20)
        self.assertEqual(decoded["bands"][-1], [1 << 30, 0, 0, 0, 0])

    def test_preamp_only_upload(self):
        begin, sections = peq.encode_profile(dict(name="Preamp", preamp=32768, bands=[]), 0)
        self.assertEqual(begin[:4], bytes([2, 0, 0, 128]))
        self.assertEqual(sections, [])

    def test_invalid_wire_values(self):
        for bad in (-1, 65536, 0.5):
            with self.assertRaises(ValueError):
                peq.encode_profile(dict(name="x", preamp=bad, bands=[]), 0)
        for bands in ( [[0] * 4], [[1 << 31, 0, 0, 0, 0]], [[0] * 5] * 21):
            with self.assertRaises(ValueError):
                peq.encode_profile(dict(name="x", bands=bands), 0)
        with self.assertRaises(ValueError):
            peq.encode_profile(dict(name="é" * 8, bands=[[1 << 30, 0, 0, 0, 0]]), 0)

    def test_status(self):
        data = bytes([4, 8, 20, 255, 1, 3, 0, 0x81]) + struct.pack("<III", 48000, 9, 8)
        decoded = peq.decode_status(data)
        self.assertIsNone(decoded["selected"])
        self.assertEqual(decoded["occupied_slots"], [0, 7])
        self.assertEqual(decoded["sample_rate"], 48000)
        self.assertFalse(decoded["eq_eligible"])
        self.assertFalse(decoded["eq_active"])
        for flags, eligible, enabled, active in ((0, False, False, False),
                                                (1, True, False, False),
                                                (2, False, True, False),
                                                (3, True, True, True)):
            changed = bytearray(data)
            changed[6] = flags
            state = peq.decode_status(changed)
            self.assertEqual(state["eq_eligible"], eligible)
            self.assertEqual(state["eq_enabled"], enabled)
            self.assertEqual(state["eq_active"], active)

    def test_ram_status_and_parameter_validation(self):
        data = bytes([4, 8, 20, 254, 0, 0, 7, 1]) + struct.pack("<III", 44100, 3, 3)
        decoded = peq.decode_status(data)
        self.assertEqual(decoded["selected"], 254)
        self.assertTrue(decoded["ram_loaded"])
        self.assertTrue(decoded["eq_active"])
        for params in ([[0]*6], [[0]*8], [[256]*7], [[0]*7, [0]*7], [[1,0,0,0,0,0,130]]):
            with self.assertRaises(ValueError):
                peq.encode_profile(dict(name="x", bands=[[1<<30,0,0,0,0]], parameters=params), 0)

    def test_protocol4_upload_sequence(self):
        import asyncio
        import json
        import sys
        import tempfile
        import types
        from unittest.mock import patch
        writes = []
        fail_opcode = None
        version = 4
        class Client:
            def __init__(self, device): pass
            async def __aenter__(self): return self
            async def __aexit__(self, *args): pass
            async def write_gatt_char(self, characteristic, data, response):
                assert response is True
                writes.append((characteristic, bytes(data)))
                if characteristic == peq.CONTROL and data[0] == fail_opcode:
                    raise OSError("simulated write failure")
            async def read_gatt_char(self, characteristic):
                return bytes([version,8,20,254,0,0,7,1]) + struct.pack("<III",44100,1,1)
        with tempfile.TemporaryDirectory() as folder:
            path = Path(folder)/"preset.txt"
            path.write_text("Preamp: -6 dB\nFilter 1: ON PK Fc 1000 Hz Gain -3 dB Q 1.2")
            args = types.SimpleNamespace(command="upload", file=str(path), profile_name="Test", bands=None,
                                         slot=2, dry_run=False, device="fake", select=True)
            with patch.dict(sys.modules, {"bleak": types.SimpleNamespace(BleakClient=Client, BleakScanner=None)}):
                with patch("builtins.print"):
                    asyncio.run(peq.run(args))
            self.assertEqual([data[0] for char, data in writes if char == peq.CONTROL], [11,1,2,3,12,4,5])
            self.assertEqual(writes[0][1], bytes([11]))
            self.assertEqual(len(writes[3][1]), 9)
            self.assertEqual(writes[4][0], peq.COEFFICIENTS)
            self.assertEqual(len(writes[4][1]), 20)
            self.assertEqual(writes[-2][1], bytes([4,2]))
            self.assertEqual(writes[-1][1], bytes([5,2]))
            for fail_opcode in (1, 2, 3, 12):
                writes.clear()
                with patch.dict(sys.modules, {"bleak": types.SimpleNamespace(BleakClient=Client, BleakScanner=None)}):
                    with self.assertRaises(OSError):
                        asyncio.run(peq.run(args))
                self.assertEqual(writes[-1], (peq.CONTROL, bytes([9])))
                self.assertFalse(any(char == peq.CONTROL and data[0] == 4 for char, data in writes))
            writes.clear()
            fail_opcode = None
            version = 3
            with patch.dict(sys.modules, {"bleak": types.SimpleNamespace(BleakClient=Client, BleakScanner=None)}):
                with self.assertRaisesRegex(ValueError, "protocol 4"):
                    asyncio.run(peq.run(args))
            self.assertEqual(writes, [])


class TextPresets(unittest.TestCase):
    def parse(self, text):
        return parse_preset(text)

    def test_matches_mac_eq_reference(self):
        # Generated by compiling mac-eq/eq.c and quantizing its output at 44.1 kHz.
        text = """Preamp: -6 dB
Filter 1: ON PK Fc 1800 Hz Gain 4.25 dB Q 1.2
Filter 2: ON LP Fc 1000 Hz
Filter 3: ON HP Fc 1000 Hz
Filter 4: ON LS Fc 180 Hz Gain -4 dB Q 0.71
Filter 5: ON HS Fc 9000 Hz Gain 2 dB Q 0.8
"""
        p = self.parse(text)
        self.assertEqual(p["preamp"], 32846)
        self.assertEqual(p["bands"], [
            [1125538330, -1918489942, 857817536, -1918489942, 909614043],
            [4943506, 9887011, 4943506, -1931765057, 877797256],
            [970826034, -1941652069, 970826034, -1931765057, 877797256],
            [1069275900, -2104127144, 1035401005, -2103966368, 1031095857],
            [1229679681, -520998701, 318501973, -308212710, 261653839],
        ])

    def test_aliases_units_case_and_off(self):
        for alias, canonical in [("PEAKING", "PK"), ("LSC", "LS"), ("HSC", "HS"),
                                 ("LOW_SHELF", "LS"), ("HIGH_SHELF", "HS")]:
            self.assertEqual(self.parse(f"Filter 3: {alias} 1000 -3 1")["bands"],
                             self.parse(f"filter 1: on {canonical.lower()} fc 1000 hz gain -3 db q 1")["bands"])
        for alias, canonical in [("LOW_PASS", "LP"), ("HIGH_PASS", "HP")]:
            self.assertEqual(self.parse(f"Filter 1: {alias} 1000")["bands"],
                             self.parse(f"Filter 99: ON {canonical} Fc 1000 Hz Q 123")["bands"])
        p = self.parse("Filter 1: OFF PK Fc 1000 Hz Gain 100 dB Q nan")
        self.assertEqual(p["bands"], [[1 << 30, 0, 0, 0, 0]])

    def test_headers_bom_and_preamp_only(self):
        p = self.parse("\ufeffEqualizer APO export\n# Comment\nUnknown: ignored\nPreamp: -6.020599913 dB")
        self.assertEqual(p["preamp"], 32768)
        self.assertEqual(p["bands"], [])
        self.assertEqual(self.parse("Preamp: 0 dB")["preamp"], 65535)

    def test_invalid_text_reports_line(self):
        for bad in ("Filter 1: ON PK Fc 1000 Hz Gain -3 dB", "Filter 1: ON PK 1000 -3 0",
                    "Filter 1: ON PK 0 -3 1", "Filter 1: ON NOTCH 1000", "Preamp: 1 dB",
                    "Preamp: nan", "Filter 1 ON PK 1000 -3 1"):
            with self.assertRaisesRegex(ValueError, "line 1"):
                self.parse(bad)
        with self.assertRaisesRegex(ValueError, "no Preamp"):
            self.parse("# empty")
        with self.assertRaisesRegex(ValueError, "at most 20"):
            self.parse("Filter 1: OFF PK 1000 0 1\n" * 21)

    def test_rejects_unrepresentable_or_unstable_quantization(self):
        with self.assertRaisesRegex(ValueError, "Q2.30"):
            self.parse("Filter 1: ON HS Fc 1000 Hz Gain 20 dB Q 0.7")
        with self.assertRaisesRegex(ValueError, "stable"):
            self.parse("Filter 1: ON PK Fc 1 Hz Gain -120 dB Q 0.001")

    def test_load_text_and_raw_json(self):
        import tempfile
        with tempfile.TemporaryDirectory() as folder:
            file = Path(folder) / "A long headphone preset.txt"
            file.write_text("Preamp: -3 dB\nFilter 1: OFF PK 1000 0 1")
            self.assertLessEqual(len(peq.load_profile(file)["name"].encode()), 15)
            self.assertEqual(peq.load_profile(file, "Custom")["name"], "Custom")
            file.write_text('{"name":"Raw","preamp":32768,"bands":[[1073741824,0,0,0,0]]}')
            self.assertEqual(peq.load_profile(file)["preamp"], 32768)
            self.assertEqual(peq.load_profile(file, "Override")["name"], "Override")


if __name__ == "__main__":
    unittest.main()
