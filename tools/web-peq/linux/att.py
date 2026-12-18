"""GATT client over Linux's LE ATT fixed channel."""
import ctypes
import errno
import os
import select
import socket
import struct
from uuid import UUID

from peq import COEFFICIENTS, CONTROL, SERVICE, STATUS

ATT_CID = 4
DEFAULT_MTU = 23
REQUESTED_MTU = 247
MAX_ATTRIBUTE_SIZE = 512

# CPython's L2CAP address tuple only exposes the PSM on supported distro versions.
# Use the Linux sockaddr_l2 fields for the fixed CID and LE address type.
_libc = ctypes.CDLL(None, use_errno=True)
for _method in (_libc.bind, _libc.connect):
    _method.argtypes = (ctypes.c_int, ctypes.c_char_p, ctypes.c_uint)
    _method.restype = ctypes.c_int


def le_address(address, address_type):
    if address_type not in ("public", "random"):
        raise ValueError(f"Unknown Bluetooth LE address type {address_type}.")
    mac = bytes.fromhex(address.replace(":", ""))
    if len(mac) != 6:
        raise ValueError("Invalid Bluetooth adapter or receiver address.")
    return struct.pack("=H", socket.AF_BLUETOOTH) + struct.pack(
        "<H6sHBx", 0, mac[::-1], ATT_CID, 1 if address_type == "public" else 2)


def open_channel(adapter, device):
    source = le_address(adapter["Address"], adapter["AddressType"])
    target = le_address(device["Address"], device["AddressType"])
    channel = socket.socket(socket.AF_BLUETOOTH, socket.SOCK_SEQPACKET, socket.BTPROTO_L2CAP)
    try:
        channel.setblocking(False)
        if _libc.bind(channel.fileno(), source, len(source)):
            error = ctypes.get_errno()
            raise OSError(error, f"Bluetooth LE bind failed: {os.strerror(error)}")
        if _libc.connect(channel.fileno(), target, len(target)):
            error = ctypes.get_errno()
            if error != errno.EINPROGRESS:
                raise OSError(error, f"Bluetooth LE connect failed: {os.strerror(error)}")
            if not select.select([], [channel], [], 10)[1]:
                raise TimeoutError("Bluetooth LE connection timed out.")
            error = channel.getsockopt(socket.SOL_SOCKET, socket.SO_ERROR)
            if error:
                raise OSError(error, f"Bluetooth LE connect failed: {os.strerror(error)}")
        channel.settimeout(8)
        return channel
    except BaseException:
        channel.close()
        raise


class ATTError(ValueError):
    def __init__(self, opcode, code):
        self.code = code
        super().__init__(f"Receiver rejected Bluetooth ATT request 0x{opcode:02x} (error 0x{code:02x}).")


class GattConnection:
    def __init__(self, channel):
        self.channel = channel
        self.mtu = DEFAULT_MTU
        self.handles = {}

    def exchange(self, opcode, payload=b""):
        packet = bytes([opcode]) + payload
        if len(packet) > self.mtu:
            raise ValueError("Bluetooth ATT request exceeds the negotiated MTU.")
        if self.channel.send(packet) != len(packet):
            raise ConnectionError("Bluetooth LE request was interrupted.")
        response, _, flags, _ = self.channel.recvmsg(self.mtu)
        if not response:
            raise ConnectionError("Bluetooth LE receiver disconnected.")
        if flags & socket.MSG_TRUNC:
            raise ConnectionError("Bluetooth ATT response exceeded the negotiated MTU.")
        if len(response) == 5 and response[0] == 1 and response[1] == opcode:
            raise ATTError(opcode, response[4])
        if response[0] != opcode + 1:
            raise ConnectionError("Unexpected Bluetooth ATT response.")
        return response[1:]

    def discover(self):
        try:
            mtu = self.exchange(2, struct.pack("<H", REQUESTED_MTU))
        except ATTError as exc:
            if exc.code != 0x06:  # Request Not Supported leaves the default MTU in use.
                raise
        else:
            if len(mtu) != 2 or int.from_bytes(mtu, "little") < DEFAULT_MTU:
                raise ConnectionError("Invalid Bluetooth ATT MTU response.")
            self.mtu = min(REQUESTED_MTU, int.from_bytes(mtu, "little"))

        try:
            groups = self.exchange(6, struct.pack("<HHH", 1, 0xffff, 0x2800) + UUID(SERVICE).bytes[::-1])
        except ATTError as exc:
            if exc.code == 0x0a:
                raise ValueError("EQ service was not found on the BLE receiver.") from exc
            raise
        if not groups or len(groups) % 4:
            raise ConnectionError("Invalid EQ service discovery response.")
        start, end = struct.unpack_from("<HH", groups)
        if not 1 <= start <= end:
            raise ConnectionError("Invalid EQ service handle range.")
        expected = {UUID(value).bytes[::-1]: value for value in (CONTROL, STATUS, COEFFICIENTS)}
        while start < end and len(self.handles) < len(expected):
            try:
                declarations = self.exchange(8, struct.pack("<HHH", start, end, 0x2803))
            except ATTError as exc:
                if exc.code == 0x0a:
                    break
                raise
            if len(declarations) < 2:
                raise ConnectionError("Empty GATT characteristic discovery response.")
            size, records = declarations[0], declarations[1:]
            if size not in (7, 21) or len(records) % size:
                raise ConnectionError("Invalid GATT characteristic discovery response.")
            for offset in range(0, len(records), size):
                record = records[offset:offset + size]
                declaration, properties, handle = struct.unpack_from("<HBH", record)
                if not start <= declaration < handle <= end:
                    raise ConnectionError("Invalid EQ characteristic handle.")
                if uuid := expected.get(record[5:]):
                    required = {CONTROL: 0x0a, STATUS: 0x02, COEFFICIENTS: 0x08}[uuid]
                    if properties & required != required:
                        raise ValueError("An EQ characteristic lacks the required access flags.")
                    self.handles[uuid] = handle
                start = declaration + 1
        if len(self.handles) != len(expected):
            raise ValueError("Receiver is missing EQ GATT characteristics.")

    def read(self, uuid):
        handle = struct.pack("<H", self.handles[uuid])
        chunk = value = self.exchange(0x0a, handle)
        while len(chunk) == self.mtu - 1 and len(value) < MAX_ATTRIBUTE_SIZE:
            chunk = self.exchange(0x0c, handle + struct.pack("<H", len(value)))
            value += chunk
        if len(value) > MAX_ATTRIBUTE_SIZE:
            raise ConnectionError("EQ GATT value exceeds the maximum ATT attribute size.")
        return value

    def write(self, uuid, data):
        if self.exchange(0x12, struct.pack("<H", self.handles[uuid]) + data):
            raise ConnectionError("Invalid Bluetooth ATT write acknowledgement.")

    def alive(self):
        poller = select.poll()
        poller.register(self.channel, select.POLLERR | select.POLLHUP)
        return not poller.poll(0)

    def close(self):
        self.channel.close()
