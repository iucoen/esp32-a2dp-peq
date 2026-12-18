"""Serve the Electron Linux transport over a private stdin/stdout pipe."""
import json
from pathlib import Path
import sys

sys.path.insert(0, str(Path(__file__).resolve().parents[2]))

from bluez import BlueZ
from peq import COEFFICIENTS, CONTROL, STATUS


def main():
    transport = BlueZ()
    devices = {}

    def dispatch(operation, args):
        nonlocal devices
        if operation == "scan":
            devices, powered = transport.discover()
            return {"devices": [{"id": key, "name": name} for key, name in devices.items()],
                    "powered": powered}
        if operation == "stopScan":
            transport.stop_discovery()
        elif operation == "connect":
            path, = args
            if path not in devices:
                raise ValueError("Choose a receiver from the discovery list.")
            transport.connect(path)
        elif operation == "disconnect":
            transport.disconnect()
        elif operation == "alive":
            return transport.alive()
        elif operation in ("read", "write"):
            if transport.connection is None:
                raise ValueError("The receiver is disconnected.")
            if operation == "read":
                uuid, = args
                if uuid not in (CONTROL, STATUS):
                    raise ValueError("Unsupported EQ read.")
                return list(transport.read(uuid))
            uuid, data = args
            if not isinstance(data, list) or not 1 <= len(data) <= 20:
                raise ValueError("Invalid EQ write length.")
            if uuid != CONTROL and (uuid != COEFFICIENTS or len(data) != 20):
                raise ValueError("Unsupported EQ write.")
            transport.write(uuid, bytes(data))
        else:
            raise ValueError("Unsupported Bluetooth operation.")

    try:
        for line in sys.stdin:
            request = json.loads(line)
            reply = {"id": request["id"]}
            try:
                reply["result"] = dispatch(request["operation"], request["args"])
            except OSError as error:
                transport.disconnect()
                reply["error"] = str(error)
            except Exception as error:
                reply["error"] = str(error)
            print(json.dumps(reply), flush=True)
    finally:
        transport.disconnect()
        transport.stop_discovery()


if __name__ == "__main__":
    main()
