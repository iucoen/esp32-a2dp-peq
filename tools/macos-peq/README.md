# PEQ Remote for macOS

Native SwiftUI/CoreBluetooth editor for this project's BLE EQ receiver. Requires
macOS 14 or newer and Xcode command-line tools with Swift 6 or newer. No Python,
Bleak, Xcode project, or package dependencies are needed for the app.

```sh
make -C tools/macos-peq
open "tools/macos-peq/build/PEQ Remote.app"
```

Builds an ad-hoc signed `.app`. To build for the other Mac architecture, change
Makefile's `-target` to `arm64-apple-macosx14.0` or `x86_64-apple-macosx14.0`.

## Receiver setup

Build and flash this repository's updated firmware before connecting the app.
The app and updated CLI require protocol 4. The flash format remains `PEQ3`,
so existing `PEQ3` profiles survive this update; earlier formats are discarded.
The firmware retains
20-band capacity; this editor deliberately limits all edits/imports to **10**.

1. EQ receivers appear automatically in the background as soon as Bluetooth is
   ready. Choose one and click **Connect**; there is no Scan/Refresh button or
   fixed discovery wait. Only advertisements for this project's EQ service are
   requested, and no settings are read until you connect to a chosen receiver.
   Discovery stops during connection and resumes after disconnect or failure.
   Allow the normal macOS Bluetooth permission when prompted. The app reads the
   receiver’s settings before enabling live editing; the old local draft is never
   uploaded automatically on connection.
2. The **Profile** dropdown lists Bypass, slots 1–8 (with saved names), and Custom.
   Selecting a saved slot always reloads its last-saved settings into RAM, even
   when it is already selected, and selects RAM for playback. An empty
   slot starts a flat ten-band profile. Edits apply automatically after a 180 ms
   pause, with no separate preview step or live-update checkbox.
3. **Save** commits RAM back to the selected slot and verifies coefficients and
   parameters by readback. It also makes that slot the startup profile.
4. Importing a preset selects **Custom** and applies it live. **Save As…** prompts
   for a destination slot and name, then selects that slot after saving. Selecting
   Custom from a slot keeps its current edits, allowing a copy to be saved elsewhere.
5. **Bypass** is part of the Profile dropdown. It removes filters and preamp and
   disables editing, import/export, saving, and the EQ switch. Select a slot or
   Custom to resume. The preamp slider and **EQ** switch share their own row;
   switching EQ off bypasses only the filters while retaining preamp.

On connection, an active saved slot is loaded into RAM and shown in the dropdown.
An already-active RAM profile is read as-is and compared with the occupied slots
already loaded from the receiver. A unique match of name, band count, and all
seven parameter bytes for every band selects that slot. Preamp and coefficients
are excluded from matching. No match or multiple matches show Custom. Starting in bypass preserves bypass. Uneditable profiles
(more than ten bands or missing metadata) are preserved and graphed; select
Custom and import an editable preset to replace them explicitly.

Every live update is staged separately and applied as one complete profile at an
audio-block boundary. Cancellation or disconnect retains the previous RAM profile,
including its preamp. Editing, selecting, bypassing, and toggling EQ do not write
flash. Only Save/Save As persists the profile. No firmware changes are required
for this UI workflow.

All filters are designed for **44.1 kHz**. The receiver bypasses only the filters
at other playback rates; the selected profile's preamp remains active. The status shows the last processed sample rate
and whether the audio writer has applied the latest generation; paused playback
can leave a change pending until the next audio block.
Status refreshes after connecting and app commands; there is no periodic poll.
Playback-rate and applied-generation changes appear at the next refresh.

## Presets and response

The graph uses the exact Q2.30 coefficients sent to the receiver, on a logarithmic
20 Hz–20 kHz axis and a ±12 dB scale like `mac-eq`. The dotted line shows available
headroom from the quantized preamp; it turns red if the sampled total response
exceeds that headroom. The curve is filter gain relative to the preamp, so it
stays fixed when preamp changes. The displayed draft is a design preview, not a
measurement of audio output.

Supported filters: peaking, low/high shelf, low/high pass. Pass filters use
Butterworth Q, matching the command-line tool. Name length is 15 UTF-8 bytes.
Preamp allows −120…0 dB; gain allows −120…120 dB subject to coefficient range and
stability checks. On the wire, frequency is integer Hz, Q is unsigned Q8.8, gain
is signed Q8.8, and the type byte includes an enabled bit. Q and gain are rounded
to 1/256 before design, allowing the saved metadata to reproduce the coefficients.
Disabled bands retain their parameters and send identity coefficients. Updating
any coefficient clears both channels' cascade state at the next audio-block
boundary. No crossfade is performed.

The firmware uses Q2.30 samples inside the biquad cascade for approximately 6 dB
of intermediate headroom, then restores Q1.31 before S/PDIF encoding. The final
cascade output still must fit full scale; values are not saturated.

**Import** accepts editable app JSON or Equalizer APO / `mac-eq` text. **Export**
saves either format. Editable JSON preserves the original UI values; device
readback reflects wire precision. The last valid local draft is restored before
connection, then replaced by receiver settings. Imports select Custom and apply
live while connected.

Raw coefficient-only CLI JSON cannot reliably be converted back into filter
parameters. Device profiles uploaded without metadata can be graphed, but cannot be loaded
into the parameter editor. Presets
with more than 10 bands are rejected by the editor without truncation.

## Checks

```sh
make -C tools/macos-peq test
python3 -B tests/test_macos_peq.py
python3 -B tests/test_peq_client.py
cc -std=c11 -Wall -Wextra -Werror -fsanitize=undefined \
  -Itests -Icomponents/a2dp_utils/a2dp_sink_int_codec_utils \
  tests/audio_eq_control_test.c \
  components/a2dp_utils/a2dp_sink_int_codec_utils/peq.c -o /tmp/peq-control-test
/tmp/peq-control-test
```

Host tests exercise RAM updates, cancelled/incomplete writes, state resets,
flash-free editing/selection, commit/readback, and flash errors. Native tests
cover filter response, metadata, import/export, limits, parity with Python, safe
connection loading, default live editing, slot saving, Save As, and bypass.
Physical BLE transport, firmware build/flash, reboot persistence, and audible
behavior must be checked on the receiver.
