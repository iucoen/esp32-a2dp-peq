# PEQ Remote in the browser

Use a browser with Web Bluetooth support and protocol 4 receiver firmware.
Open [index.html](index.html) directly in Chromium, click **Connect**, and choose
the ESP32. On Linux, Chromium builds may require **Experimental Web Platform
features** at `chrome://flags/#enable-experimental-web-platform-features`.
The page loads its scripts and stylesheet from the same directory. EQ traffic
goes directly from the browser to the receiver.

The browser reads EQ status and profiles when connecting. Editing applies
changes to RAM after a short pause. **Save** and **Save As…** write a slot and
verify it by readback. Presets can be imported or exported as editable JSON
or Equalizer APO text.

Chromium uses the system Bluetooth backend. On Linux, its BlueZ connection path
can encounter bearer-selection differences for receivers that share an address
between BLE and Classic audio. The native [Linux editor](../linux-peq/README.md)
opens an explicit BLE ATT link.
