# PEQ Remote

The browser and Electron app use the same editor. Both require protocol 4
receiver firmware. Click **Connect**, then choose the receiver. Edits apply to
RAM after a short pause. **Save** and **Save As…** write a receiver slot and
verify it by readback. The editor can import and export editable JSON and
Equalizer APO presets.

## Browser

Open [index.html](index.html) in a browser with Web Bluetooth. On Linux,
Chromium builds may require **Experimental Web Platform features** at
`chrome://flags/#enable-experimental-web-platform-features`. Chromium's Linux
Bluetooth backend can have trouble choosing BLE on receivers that share an
address between BLE and Classic audio.

## Electron

From the repository root, with Node.js 22.12 or later and npm, run:

```sh
npm --prefix tools/web-peq ci
npm --prefix tools/web-peq start
```

If you already have an Electron binary, pass it the app directory:

```sh
~/junk/electron/electron tools/web-peq
```

On Linux, install BlueZ and PyGObject for the system Python
(`sudo apt install bluez python3-gi` on Debian or Ubuntu). The Linux helper
opens a dedicated BLE connection or reuses the existing BlueZ GATT link if
BlueZ already owns the EQ channel. On macOS and Windows, Electron uses the
platform's Web Bluetooth backend.
