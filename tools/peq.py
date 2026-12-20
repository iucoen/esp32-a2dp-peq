#!/usr/bin/env python3
"""BLE client for mac-eq/Equalizer APO text and raw Q2.30 JSON profiles.
Requires: pip install bleak.

JSON: {"name":"Example", "preamp":32768, "bands":[[1073741824,0,0,0,0]]}
Coefficients must already be validated for 44.1 kHz, in b0,b1,b2,a1,a2 order.
"""
import argparse
import asyncio
import json
import struct
from pathlib import Path
import sys

# Also allow importlib-based host tests without installing tools as a package.
if __package__:
    from .peq_config import load_editable_profile as load_profile
else:
    sys.path.insert(0, str(Path(__file__).resolve().parent))
    from peq_config import load_editable_profile as load_profile

SERVICE = "910678a0-b346-4d19-a96c-bbec6ea6433d"
CONTROL = "910678a1-b346-4d19-a96c-bbec6ea6433d"
STATUS = "910678a3-b346-4d19-a96c-bbec6ea6433d"
COEFFICIENTS = "910678a4-b346-4d19-a96c-bbec6ea6433d"
MAX_BANDS = 20
NAME_BYTES = 15
PROFILE_BYTES = 5 + NAME_BYTES + MAX_BANDS * 20
MAX_PROFILES = 8


def resize_bands(profile, count):
    """Keep the first count sections, padding with Q2.30 identity sections."""
    bands = profile["bands"][:count]
    bands.extend([1 << 30, 0, 0, 0, 0] for _ in range(count - len(bands)))
    result = dict(profile, bands=bands)
    if "parameters" in profile:
        parameters = profile["parameters"][:count]
        parameters.extend([232, 3, 0, 1, 0, 0, 2] for _ in range(count-len(parameters)))
        result["parameters"] = parameters
    return result


def encode_profile(profile, slot):
    """Validate wire ranges only. Filter design/stability belongs to the caller."""
    if type(slot) is not int or not 0 <= slot < MAX_PROFILES:
        raise ValueError("slot must be 0..7")
    name = profile["name"].encode("utf-8")
    if len(name) > NAME_BYTES or b"\0" in name:
        raise ValueError("name must be at most 15 UTF-8 bytes, with no NUL")
    preamp = profile.get("preamp", 65535)
    if type(preamp) is not int or not 0 <= preamp <= 65535:
        raise ValueError("preamp must be an integer in 0..65535")
    bands = profile["bands"]
    if not isinstance(bands, list) or len(bands) > MAX_BANDS:
        raise ValueError("bands must be a list of at most 20 coefficient sections")
    sections = []
    for band in bands:
        if not isinstance(band, list) or len(band) != 5:
            raise ValueError("each section must have b0,b1,b2,a1,a2")
        if any(type(c) is not int or not -(1 << 31) <= c < (1 << 31) for c in band):
            raise ValueError("coefficients must be signed 32-bit Q2.30 integers")
        if band[3] == -(1 << 31) or band[4] == -(1 << 31):
            raise ValueError("feedback coefficients a1/a2 must be greater than -2.0")
        sections.append(struct.pack("<5i", *band))
    # Unknown metadata is all-zero for raw coefficient-only profiles.
    parameters = profile.get("parameters", [[0] * 7 for _ in bands])
    if not isinstance(parameters, list) or len(parameters) != len(bands):
        raise ValueError("parameters must have one seven-byte record per band")
    for param in parameters:
        if not isinstance(param, list) or len(param) != 7 or any(type(n) is not int or not 0 <= n <= 255 for n in param):
            raise ValueError("each parameter record must contain seven bytes")
        if any(param):
            fc, q, gain, kind = struct.unpack("<HHhB", bytes(param))
            if not 1 <= fc <= 22049 or not q or not 1 <= kind & 127 <= 5:
                raise ValueError("invalid editable band parameters")
    return struct.pack("<BBH", 2, len(sections), preamp) + name, sections


def decode_status(data):
    if len(data) != 20 or data[0] != 4:
        raise ValueError("unsupported status response; protocol 4 firmware is required")
    rate, desired, applied = struct.unpack_from("<III", data, 8)
    return dict(version=data[0], profiles=data[1], max_bands=data[2],
                selected=None if data[3] == 255 else data[3],
                uploading=bool(data[4]), ram_loaded=bool(data[6] & 4),
                bulk_update=bool(data[6] & 8),
                eq_eligible=bool(data[6] & 1), eq_enabled=bool(data[6] & 2),
                eq_active=(data[6] & 3) == 3, occupied_slots=[i for i in range(8) if data[7] & (1 << i)],
                sample_rate=rate, desired_generation=desired, applied_generation=applied)


def decode_profile(data):
    if len(data) != PROFILE_BYTES or data[0] != 4 or data[2] > MAX_BANDS:
        raise ValueError("unsupported profile response")
    return dict(slot=data[1], name=bytes(data[5:5 + NAME_BYTES]).split(b"\0", 1)[0].decode("utf-8"),
                preamp=struct.unpack_from("<H", data, 3)[0],
                bands=[list(struct.unpack_from("<5i", data, 5 + NAME_BYTES + i * 20)) for i in range(data[2])])


def decode_parameters(data, slot, count):
    if len(data) != 143 or data[0] != 4 or data[1] != slot or data[2] != count:
        raise ValueError("unsupported parameter response")
    return [list(data[3 + i * 7:10 + i * 7]) for i in range(count)]


async def run(args):
    # Parse/design/validate before connecting or modifying upload staging.
    profile = None
    if args.command in ("upload", "preview"):
        profile = load_profile(args.file, args.profile_name,
                               max_bands=MAX_BANDS if args.bands is None else None)
    if profile is not None and args.bands is not None:
        profile = resize_bands(profile, args.bands)
    upload = encode_profile(profile, args.slot if args.command == "upload" else 0) if profile is not None else None
    if upload is not None and args.dry_run:
        print(json.dumps(profile, indent=2))
        return
    from bleak import BleakClient, BleakScanner
    # macOS uses CoreBluetooth UUID identifiers, not Classic Bluetooth MACs.
    if args.device:
        device = args.device
    else:
        devices = await BleakScanner.discover(timeout=8, return_adv=True)
        matches = [d for d, adv in devices.values()
                   if SERVICE in [u.lower() for u in adv.service_uuids]
                   and (not args.name or adv.local_name == args.name)]
        if len(matches) != 1:
            raise RuntimeError(f"found {len(matches)} EQ devices; use --device or --name")
        device = matches[0]
    async with BleakClient(device) as client:
        # Version gate before issuing any command that could change the receiver.
        status = decode_status(await client.read_gatt_char(STATUS))
        if args.command in ("upload", "preview"):
            config, sections = upload
            await client.write_gatt_char(CONTROL, bytes([11]), response=True)
            try:
                await client.write_gatt_char(CONTROL, bytes([1, 255]), response=True)
                await client.write_gatt_char(CONTROL, config, response=True)
                parameters = profile.get("parameters", [[0] * 7 for _ in sections])
                for index, (section, param) in enumerate(zip(sections, parameters)):
                    await client.write_gatt_char(CONTROL, bytes([3, index] + param), response=True)
                    await client.write_gatt_char(COEFFICIENTS, section, response=True)
                await client.write_gatt_char(CONTROL, bytes([12]), response=True)
            except BaseException:
                try:
                    await client.write_gatt_char(CONTROL, bytes([9]), response=True)
                except Exception:
                    pass
                raise
            if args.command == "upload":
                await client.write_gatt_char(CONTROL, bytes([4, args.slot]), response=True)
                if args.select:
                    await client.write_gatt_char(CONTROL, bytes([5, args.slot]), response=True)
            else:
                await client.write_gatt_char(CONTROL, bytes([5, 254]), response=True)
        elif args.command == "load-ram":
            await client.write_gatt_char(CONTROL, bytes([1, args.slot]), response=True)
        elif args.command == "commit":
            await client.write_gatt_char(CONTROL, bytes([4, args.slot]), response=True)
        elif args.command == "eq":
            await client.write_gatt_char(CONTROL, bytes([6, args.state == "on"]), response=True)
        elif args.command == "select":
            await client.write_gatt_char(CONTROL, bytes([5, args.slot]), response=True)
        elif args.command == "bypass":
            await client.write_gatt_char(CONTROL, bytes([5, 255]), response=True)
            if args.save:
                await client.write_gatt_char(CONTROL, bytes([4, 255]), response=True)
        elif args.command == "delete":
            await client.write_gatt_char(CONTROL, bytes([10, args.slot]), response=True)
        status = decode_status(await client.read_gatt_char(STATUS))
        if args.command in ("list", "get"):
            slots = status["occupied_slots"] if args.command == "list" else [args.slot]
            profiles = []
            for slot in slots:
                await client.write_gatt_char(CONTROL, bytes([7, slot]), response=True)
                profile = decode_profile(await client.read_gatt_char(CONTROL))
                await client.write_gatt_char(CONTROL, bytes([8, slot]), response=True)
                profile["parameters"] = decode_parameters(await client.read_gatt_char(CONTROL), slot, len(profile["bands"]))
                profiles.append(profile)
            print(json.dumps(profiles, indent=2))
        else:
            print(json.dumps(status, indent=2))


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--device", help="BLE device address or CoreBluetooth identifier")
    parser.add_argument("--name", help="advertised name to match during discovery")
    sub = parser.add_subparsers(dest="command", required=True)
    for command in ("status", "list"):
        sub.add_parser(command)
    sub.add_parser("bypass").add_argument("--save", action="store_true", help="start in bypass after reboot")
    sub.add_parser("eq", help="toggle filters while retaining profile preamp").add_argument("state", choices=("on", "off"))
    for command in ("get", "select", "delete", "upload", "load-ram", "commit", "preview"):
        p = sub.add_parser(command)
        if command != "preview":
            p.add_argument("slot", type=int, choices=list(range(MAX_PROFILES)) + ([254] if command in ("select", "get") else []))
        if command in ("upload", "preview"):
            p.add_argument("file")
            p.add_argument("--bands", type=int, choices=range(MAX_BANDS + 1), metavar="N",
                           help="set band count (0..20), padding with identity filters or truncating")
            if command == "upload":
                p.add_argument("--select", action="store_true")
            p.add_argument("--dry-run", action="store_true", help="parse and print the wire profile without Bluetooth")
            p.add_argument("--profile-name", help="override stored profile name (at most 15 UTF-8 bytes)")
    try:
        asyncio.run(run(parser.parse_args()))
    except (ValueError, OSError) as exc:
        parser.error(str(exc))


if __name__ == "__main__":
    main()
