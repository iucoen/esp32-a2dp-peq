"""Tests for PEQ Remote's Linux BLE transport."""
from errno import EBUSY
from importlib.util import find_spec
from pathlib import Path
import sys
import unittest
from unittest.mock import Mock, patch

ROOT = Path(__file__).resolve().parents[1]
sys.path[:0] = [str(ROOT / "tools/web-peq/linux"), str(ROOT / "tools")]

from att import GattConnection
from peq import COEFFICIENTS, CONTROL, SERVICE, STATUS


class LinuxBLETests(unittest.TestCase):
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

    @unittest.skipUnless(find_spec("gi"), "PyGObject is required for BlueZ D-Bus tests")
    def test_reuses_bluez_gatt_when_att_socket_is_busy(self):
        from bluez import ADAPTER, DEVICE, GATT_CHAR, GATT_SERVICE, BlueZ

        adapter = "/org/bluez/hci0"
        device = adapter + "/dev_00_11_22_33_44_55"
        service = device + "/service0028"
        chars = {uuid: f"{service}/char{index:04x}"
                 for index, uuid in enumerate((CONTROL, STATUS, COEFFICIENTS))}
        pending = {adapter: {ADAPTER: {"Powered": True}},
                   device: {DEVICE: {"Adapter": adapter, "Connected": True, "ServicesResolved": False}}}
        resolved = {**pending,
                    device: {DEVICE: {**pending[device][DEVICE], "ServicesResolved": True}},
                    service: {GATT_SERVICE: {"Device": device, "UUID": SERVICE}}}
        for uuid, path in chars.items():
            resolved[path] = {GATT_CHAR: {"Service": service, "UUID": uuid}}

        connection = BlueZ()
        connection.objects = Mock(side_effect=[pending, pending, resolved, resolved])
        connection.call = Mock(side_effect=[([4] + [0] * 19,), ()])
        with patch("bluez.open_channel", side_effect=OSError(EBUSY, "busy")), patch("bluez.time.sleep"):
            connection.connect(device)
        self.assertTrue(connection.alive())
        self.assertEqual(connection.read(STATUS), b"\x04" + bytes(19))
        connection.write(CONTROL, b"\x07\x00")
        connection.disconnect()
        self.assertFalse(connection.alive())
        read, write = [call.args for call in connection.call.call_args_list]
        self.assertEqual(read[:3], (chars[STATUS], GATT_CHAR, "ReadValue"))
        self.assertEqual(write[:3], (chars[CONTROL], GATT_CHAR, "WriteValue"))
        self.assertEqual(write[3].unpack(), ([7, 0], {"type": "request"}))


if __name__ == "__main__":
    unittest.main()
