"""BlueZ discovery and BLE sessions for the app's Bluetooth worker."""
from gi.repository import Gio, GLib

from att import GattConnection, open_channel
from peq import SERVICE

ADAPTER = "org.bluez.Adapter1"
DEVICE = "org.bluez.Device1"


class BlueZ:
    def __init__(self):
        self.bus = None
        self.scanning = set()
        self.owner = None
        self.connection = None

    def call(self, path, interface, method, args=None, timeout=8000, destination="org.bluez"):
        if self.bus is None or self.bus.is_closed():
            self.bus = Gio.bus_get_sync(Gio.BusType.SYSTEM, None)
            self.scanning.clear()
        return self.bus.call_sync(destination, path, interface, method, args, None,
                                  Gio.DBusCallFlags.NO_AUTO_START, timeout, None).unpack()

    def objects(self):
        return self.call("/", "org.freedesktop.DBus.ObjectManager", "GetManagedObjects")[0]

    def discover(self):
        owner = self.call("/org/freedesktop/DBus", "org.freedesktop.DBus", "GetNameOwner",
                          GLib.Variant("(s)", ("org.bluez",)),
                          destination="org.freedesktop.DBus")[0]
        if owner != self.owner:
            self.scanning.clear()
            self.owner = owner
        objects = self.objects()
        adapters = {path for path, interfaces in objects.items()
                    if interfaces.get(ADAPTER, {}).get("Powered")}
        self.scanning.intersection_update(adapters)
        scan_error = None
        for path in sorted(adapters - self.scanning):
            selection = {"UUIDs": GLib.Variant("as", [SERVICE]), "Transport": GLib.Variant("s", "le")}
            try:
                self.call(path, ADAPTER, "SetDiscoveryFilter", GLib.Variant("(a{sv})", (selection,)))
                self.call(path, ADAPTER, "StartDiscovery")
            except GLib.Error as exc:
                scan_error = exc
            else:
                self.scanning.add(path)
        devices = {}
        for path, interfaces in objects.items():
            device = interfaces.get(DEVICE, {})
            visible = "RSSI" in device or (device.get("Connected") and device.get("ServicesResolved"))
            if visible and device.get("Adapter") in adapters and SERVICE in device.get("UUIDs", ()):
                address = device.get("Address", path)
                name = device.get("Alias") or device.get("Name") or address
                devices[path] = name if name == address else f"{name} · {address}"
        if scan_error and not self.scanning and not devices:
            raise scan_error
        return devices, bool(adapters)

    def stop_discovery(self):
        for path in self.scanning:
            try:
                self.call(path, ADAPTER, "StopDiscovery", timeout=2000)
            except GLib.Error:
                continue
        self.scanning.clear()

    def connect(self, path):
        objects = self.objects()
        device = objects.get(path, {}).get(DEVICE)
        if device is None:
            raise ValueError("The receiver is no longer available.")
        adapter = objects.get(device["Adapter"], {}).get(ADAPTER)
        if not adapter or not adapter.get("Powered"):
            raise ValueError("The receiver's Bluetooth adapter is unavailable.")
        try:
            # Keep the LE scan active through the connection attempt. BlueZ may
            # discard an unpaired device object when the scan ends.
            self.connection = GattConnection(open_channel(adapter, device))
            self.connection.discover()
        except BaseException:
            self.disconnect()
            raise
        finally:
            self.stop_discovery()

    def alive(self):
        return self.connection is not None and self.connection.alive()

    def disconnect(self):
        if self.connection is not None:
            self.connection.close()
            self.connection = None

    def read(self, uuid):
        return self.connection.read(uuid)

    def write(self, uuid, data):
        self.connection.write(uuid, data)
