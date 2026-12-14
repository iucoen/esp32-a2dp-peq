# PEQ Remote for Linux

GTK 3 port of [PEQ Remote for macOS](../macos-peq/README.md) for this project's
ESP32 BLE EQ receiver. It uses BlueZ through the system D-Bus for discovery and
opens a dedicated Bluetooth LE ATT socket for the EQ session. Connect and
Disconnect operate on that LE socket so any Classic A2DP connection stays
independent. The receiver requires protocol 4 firmware.

On Debian or Ubuntu, install the desktop and Bluetooth dependencies:

```sh
sudo apt install bluez python3-gi python3-gi-cairo gir1.2-gtk-3.0
```

Launch from the repository root with the system Python (3.9 or newer):

```sh
/usr/bin/python3 -B tools/linux-peq/peq_remote.py
```

## Receiver and presets

1. Turn on Bluetooth. Receivers advertising the EQ service appear automatically.
   Choose one and click **Connect**. The app reads the receiver before enabling
   live edits.
2. Choose **Bypass**, a saved slot, or **Custom** from **Profile**. Selecting a
   slot reloads its saved settings into RAM, even if that slot is already selected.
   An empty slot starts with ten disabled bands. A profile with more than ten bands
   or missing filter metadata is displayed read-only. Choose **Custom** and import
   an editable preset to replace it.
3. Change the preamp, band count, or filters. Edits apply to RAM after a 180 ms
   pause. **EQ** switches the filters off while retaining preamp attenuation.
   **Bypass** removes both. The graph shows the quantized 44.1 kHz filter response
   from 20 Hz to 20 kHz, with a dotted line for preamp headroom.
4. **Save** writes the current slot. **Save As…** selects a slot and name for
   Custom. Both verify the stored profile by readback and set the startup slot.
   Profile names can use up to 15 UTF-8 bytes.

**Import** accepts editable PEQ Remote JSON shared with the macOS app and
Equalizer APO / `mac-eq` text. Imported presets become Custom and apply live
when connected. **Export** writes either format. The last valid local draft
is stored in `${XDG_CONFIG_HOME:-~/.config}/peq-remote/draft.json`.
Receiver settings take precedence when connecting.

At playback rates other than 44.1 kHz, the firmware keeps the preamp and
bypasses the filters. The status also shows whether the latest settings are
pending or applied at an audio-block boundary. It updates on connection and
after app commands.

## Checks

```sh
python3 -B tests/test_linux_peq.py
python3 -B tests/test_peq_client.py
```

The Linux tests use the host-buildable firmware protocol to exercise RAM
preview, interrupted updates, saved slots, and readback. They also check preset
interchange and coefficient parity with the CLI.
