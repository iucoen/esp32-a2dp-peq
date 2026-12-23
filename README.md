# Bluetooth A2DP to S/PDIF or I²S (AAC/SBC)

| Supported Targets | ESP32 | ESP32-S31 |
| ----------------- | ----- | --------- |

Bluetooth audio receiver with software SBC/AAC-LC decoding, 24-bit stereo
S/PDIF or 32-bit stereo I²S output, AVRCP volume control, and BLE-controlled
parametric EQ.

The Bluedroid external-codec path delivers encoded media through
`esp_a2d_sink_register_audio_data_callback()`. The application decodes it with
[esp_audio_codec](https://components.espressif.com/components/espressif/esp_audio_codec)
and converts it to 44.1 kHz stereo PCM before writing it to the PCM ring. The
output task applies volume and EQ. The ESP32's I²S peripheral transmits the PCM
over three-wire I²S or clocks the encoded S/PDIF waveform out through one GPIO.

Bluedroid callbacks queue control events to the application task in `main`,
which directly opens, starts, stops, and closes the output service. The decoder
task submits 44.1 kHz stereo PCM directly to that service after conversion.
The output component has no Bluetooth dependency or codec-configuration callback
and supports I²S and S/PDIF; the unused internal-DAC and discard backends were
removed. BLE EQ and NVS configuration also live in `main`.

A single five-second ESP timer logs internal heap usage, both cores' idle
percentages on one CPU line, resampler compute usage when active, and new
digital-writer diagnostic snapshots.
Writer snapshots include average/peak compute cost excluding DMA waits, PCM
fill, underflows, overflows, dropped frames, and stack headroom. The writer
tracks these values without logging them itself; no logger task is added.

## Required components

- [bt_app_core_utils](components/bt_app_core_utils)
- [bredr_app_common_utils](components/bredr_app_common_utils)
- [audio_output](components/audio_output), the PCM ring and I2S/S/PDIF writer
- [audio_eq.c](main/audio_eq.c), the Bluedroid BLE/NVS adapter for shared EQ
- ESP-IDF's common `a2dp_sink_common_utils` and `a2dp_sink_ext_codec_utils`
- [espressif/esp_audio_codec](https://components.espressif.com/components/espressif/esp_audio_codec)

Component locations and dependencies are declared in
[main/idf_component.yml](main/idf_component.yml).

## How to use this receiver

### Hardware and S/PDIF wiring

The checked-in configuration outputs **3.3 V logic-level S/PDIF on GPIO23**.
This can feed a TOSLINK transmitter with a compatible 3.3 V logic input, or
a coaxial output circuit. For TOSLINK, connect the signal and ground to the
transmitter and power it according to its module specifications.

For **coaxial S/PDIF**, connect GPIO23 to an RCA output socket through this network:

```text
ESP32 GPIO23 --[ R1: 220 ohm ]--+--[ C1: 100 nF ]---> RCA center (S/PDIF)
                                |         (104)
                         [ R2: 100 ohm ]
                                |
ESP32 GND ----------------------+------------------------> RCA outer shield (GND)
```

- **R1:** 220 ohm, in series with the GPIO.
- **R2:** 100 ohm, from the R1/C1 junction to ESP32 ground.
- **C1:** 100 nF (0.1 microfarad), marked **104**, in series between that junction
  and the RCA center pin.
- Connect the RCA outer shield directly to ESP32 ground.

Use 220 ohm for R1. Values of 270 ohm or 330 ohm may also work, with a lower
signal level.

Connect the RCA socket to the receiving device's coaxial S/PDIF input with a
75-ohm coaxial cable. Only the signal GPIO and ground are connected; LRCK/WS
and BCK pins are unused.

### I²S wiring

Connect the following pins to a DAC that accepts 44.1 kHz stereo with 32-bit
Philips I²S slots. Connect ESP32 ground to DAC ground as well.

| ESP32 GPIO | DAC input |
| --- | --- |
| 21 | BCLK (bit clock) |
| 22 | LRCLK / WS (word select) |
| 23 | DIN (serial data) |

The ESP32 supplies both clocks. MCLK is unused.

### Configure the project

```sh
idf.py menuconfig
```

Under **A2DP Sink Internal Codec Example Configuration**:

- Choose **3.3 V S/PDIF** (the default) or **Three-wire I2S** under
  **A2DP Sink Output**.
- **Audio output data GPIO** defaults to 23 in either mode. The clock GPIO
  settings appear when **Three-wire I2S** is selected.
- **Digital output gain (switch off)** applies after EQ and Bluetooth volume
  in either digital mode. Available settings are **0 dB**, **-3 dB**, **-6 dB**,
  **-9 dB**, **-10 dB**, **-12 dB**, **-15 dB**, **-18 dB**, and **-20 dB**.
  For a DAC with a 2 V RMS full-scale output, **-6 dB** reduces that level to
  about 1 V RMS.
- To switch between two gain settings during playback, set **Digital output
  gain switch GPIO** to a free GPIO with an internal pull-up, such as GPIO32
  on an ESP32 board where that pin is free. Set **Digital output gain (switch
  on)** to the gain to use when the switch is closed. Wire a maintained switch
  or a jumper directly between the configured GPIO and ESP32 GND. Grounded
  selects **switch on**. Open selects **switch off** via the internal pull-up.
  Rebuild and flash to set up the GPIO and presets. Set the GPIO to **-1**
  (default) to use the **switch off** gain for all playback.

Under **A2DP Example Configuration**, configure the Bluetooth device name and
select Headphones, Hi-Fi Audio, or Speakers as the advertised device type.

### Stream Endpoint (SEP) registration

This example registers codec capabilities with `esp_a2d_sink_register_stream_endpoint()` after A2DP sink init and before connecting. A2DP requires **at least one SBC SEP**; using AAC therefore needs `ESP_A2D_MAX_SEPS >= 2`. Capabilities that do not meet A2DP Profile (SNK) fail with `ESP_A2D_SEP_REG_UNSUPPORTED` in `ESP_A2D_SEP_REG_STATE_EVT`. Overwriting the last SBC SEP fails with `ESP_A2D_SEP_REG_SBC_REQUIRED`.

**SBC (SNK)**

| Field | Mandatory |
| :---- | :-------- |
| Sampling frequency | 44.1 kHz and 48 kHz |
| Channel mode | Mono, Dual Channel, Stereo, and Joint Stereo |
| Block length | 4, 8, 12, and 16 |
| Subbands | 4 and 8 |
| Allocation method | SNR and Loudness |
| Bitpool | min = 2; max ≥ 53 (High Quality Joint Stereo 44.1 kHz, A2DP Table 4.7); max ≤ 250 |

**AAC (SNK)**

| Field | Mandatory |
| :---- | :-------- |
| Object type | MPEG-2 AAC LC |
| MPEG-D DRC | Must be 0 if only MPEG-2 AAC LC is advertised |
| Sampling frequency | 44.1 kHz and 48 kHz |
| Channels | 1 and 2 |
| VBR | Supported |

### Build and Flash

Build the project and flash it to the board, then run monitor tool to view serial output.

```
idf.py -p PORT flash monitor
```

(To exit the serial monitor, type ``Ctrl-]``.)

## Example Output

After the program is started, the example starts inquiry scan and page scan, awaiting being discovered and connected. Other Bluetooth devices can discover the receiver under the name configured in menuconfig (`CONFIG_RECEIVER_LOCAL_DEVICE_NAME`). A smartphone or another ESP-IDF example of A2DP source can be used to connect to the local device.

Once A2DP connection is set up, there will be a notification message with the remote device's bluetooth MAC address like the following:

```
I (106427) BT_AV: A2DP connection state: Connected, [64:a2:f9:69:57:a4]
```

If a smartphone is used to connect to local device, starting to play music with an APP will result in the transmission of audio stream. The transmitting of audio stream will be visible in the application log including a count of audio data packets, like this:

```
I (120627) BT_AV: A2DP audio state: Started
I (122697) BT_AV: Undecoded audio package count: 100
I (124697) BT_AV: Undecoded audio package count: 200
I (126697) BT_AV: Undecoded audio package count: 300
I (128697) BT_AV: Undecoded audio package count: 400
```


## Troubleshooting

For any technical queries, please open an [issue](https://github.com/espressif/esp-idf/issues) on GitHub. We will get back to you soon.

## Parametric EQ over BLE

The receiver exposes BLE control alongside Classic A2DP, with eight saved profiles
and one temporary RAM working profile. Firmware supports twenty stereo biquads;
[PEQ Remote](tools/web-peq/README.md) edits up to **10 bands**.
All profiles are designed for **44.1 kHz**. With S/PDIF or I²S output, 48 kHz audio is
resampled to 44.1 kHz so it uses the same preamp, biquads, and AVRCP volume as
native 44.1 kHz audio.

### PEQ Remote

Open [index.html](tools/web-peq/index.html) in a browser with Web Bluetooth or
launch the same editor in [Electron](tools/web-peq/README.md). PEQ Remote
provides a response graph, live RAM editing, saved receiver slots, and preset
import and export.

### RAM workflow and storage

Load a saved slot (or a flat preset) into RAM. Configure the RAM profile's name,
preamp, and band count. Each band update stages seven bytes of metadata, then
one twenty-byte coefficient write applies that band atomically. All other bands
remain unchanged. The writer applies changes at the next audio-block boundary,
clearing the whole cascade's delay state for both channels. No crossfade is used.
An interrupted band write leaves that band's previous coefficients and metadata
intact. Earlier completed band updates remain applied.

RAM contents survive BLE disconnects, but disappear on reboot. Selecting RAM,
a saved slot, or bypass and toggling EQ are temporary. To make the receiver start
in bypass, choose **Bypass** and click **Save**. This changes the startup setting
and keeps all saved profiles. Saving a working profile makes its slot the startup
setting. Explicit deletion also writes flash. Failed saves leave the stored
selection and profiles unchanged in memory.

The on-flash magic is **PEQ3**. Previous formats are discarded without migration;
playback starts in bypass when no valid store exists. A stored profile is 560
bytes: occupied byte, band count, 16-byte NUL-terminated name, preamp u16, twenty
20-byte coefficient records, then twenty 7-byte parameter records. Offsets are
0, 1, 2, 18, 20, and 420 respectively. The saved startup slot is separate from
the current runtime selection.

Parameter record, all little-endian:

| Offset | Size | Value |
|---|---|---|
| 0 | 2 | Integer frequency in Hz |
| 2 | 2 | Unsigned Q8.8 Q |
| 4 | 2 | Signed Q8.8 gain in dB |
| 6 | 1 | Bits 0–6: LS=1, PK=2, HS=3, LP=4, HP=5; bit 7: enabled |

All-zero metadata means unknown parameters (raw coefficient upload). Disabled
bands retain their parameter record and use identity coefficients. Clients round
gain and Q to 1/256 before coefficient design so device parameters reproduce the
same coefficients. LP/HP use Butterworth Q irrespective of their stored Q.

### Audio path and coefficient format

The PCM ringbuffer always stores four-byte stereo frames. The producer duplicates
mono samples before enqueueing, so its capacity is 8192 samples per channel for
both mono and stereo input. The writer reads aligned frames directly.

```
16-bit PCM -> combined preamp/volume gain -> signed 32-bit PCM
           -> Q2.30 biquads -> restore Q1.31 -> 32-bit I²S
                                             -> truncate to 24 bits -> S/PDIF
```

Both gains have denominator 65536. Their product is rounded back to a 16-bit
factor before multiplying the input. Biquads use separate left/right state,
64-bit fixed-point accumulation, and direct 32-bit narrowing after each section.
Samples are shifted from Q1.31 to Q2.30 only inside a nonempty, enabled cascade,
providing approximately 6 dB of intermediate headroom, then restored to Q1.31.
EQ-off and zero-band paths retain the original Q1.31 samples. There is no
saturation: intermediate levels must fit Q2.30 and final output must fit Q1.31.
Processing occurs between output blocks of up to 64 samples.

Each section is five signed little-endian Q2.30 integers in `b0,b1,b2,a1,a2` order:

```
y[n] = b0*x[n] + b1*x[n-1] + b2*x[n-2] - a1*y[n-1] - a2*y[n-2]
```

`a0` is implicitly 1. Identity is `[1073741824,0,0,0,0]`. Values represent −2
through just below +2. Coefficient design/range/stability validation belongs to
the client. Both app and text CLI uploads validate Q2.30 range and quantized
stability before modifying the receiver. Raw JSON coefficients must be validated
by their author. The app graph evaluates the exact quantized coefficients.

### Python client

Requires `python3 -m pip install bleak`. Build/flash the updated firmware first:
the client requires protocol 4. On macOS, `--device` accepts a CoreBluetooth UUID,
not the Classic Bluetooth MAC. Discovery uses the service UUID; `--name` selects
an advertised name if multiple receivers are present.

```text
Preamp: -6 dB
Filter 1: ON PK Fc 1800 Hz Gain 4.25 dB Q 1.2
Filter 2: ON LS Fc 180 Hz Gain -4 dB Q 0.71
Filter 3: OFF PK Fc 1000 Hz Gain 0 dB Q 1
```

PK, LP, HP, LS/LSC, HS/HSC and their long names are supported case-insensitively.
ON is optional, OFF preserves band position and metadata, and unknown directives
are ignored. LP/HP use Butterworth Q. Above-Nyquist frequencies clamp to 22049 Hz.
Preamp is attenuation only (−120…0 dB). Editable Q must fit unsigned Q8.8.

```sh
python3 tools/peq.py preview preset.txt --dry-run
python3 tools/peq.py preview preset.txt       # RAM only; select preview
python3 tools/peq.py commit 0                # save RAM; slot 0 is reboot default
python3 tools/peq.py load-ram 0              # copy saved slot into RAM
python3 tools/peq.py select 254              # play RAM
python3 tools/peq.py upload 0 preset.txt --select
python3 tools/peq.py status
python3 tools/peq.py list
python3 tools/peq.py get 0
python3 tools/peq.py get 254
python3 tools/peq.py select 0
python3 tools/peq.py eq off
python3 tools/peq.py eq on
python3 tools/peq.py bypass
python3 tools/peq.py bypass --save            # bypass now and after reboot
python3 tools/peq.py delete 0
```

CLI slots are 0–7; the app labels them 1–8. `254` denotes RAM. `upload` loads,
updates, and commits RAM in one invocation. `preview` performs no flash writes.
`--bands N` pads/truncates to 0–20 bands. `--profile-name` overrides the stored
name; otherwise the filename stem is truncated to 15 UTF-8 bytes. JSON raw
profiles still use `{ "name":"Flat", "preamp":65535, "bands":[...] }` and may
include a `parameters` array of seven-byte records. `get`/`list` return both.
Raw profiles without metadata remain playable but cannot be parameter-edited.

`eq off` bypasses the filters while retaining the selected profile's preamp
and current volume. `bypass` deselects the profile and removes its preamp as well.

### GATT protocol 4

Service: `910678a0-b346-4d19-a96c-bbec6ea6433d`. All multibyte fields are LE.

| Characteristic suffix | Access | Value |
|---|---|---|
| a1 | Read/write | Commands and selected snapshot |
| a3 | Read | 20-byte status |
| a4 | Write | Exactly 20 coefficient bytes for a pending UPDATE_BAND |

Replace `a0` in the service UUID with the suffix. `a2` remains reserved. Writes
are acknowledged and fit the default ATT MTU; prepared writes are rejected.

| Opcode | Payload | Action |
|---|---|---|
| 01 LOAD_RAM | saved slot u8, or ff for flat | Copy to RAM; selection unchanged |
| 02 CONFIGURE_RAM | count u8, preamp u16, name 0–15 bytes | Update RAM header; preserve bands; new bands are disabled identity |
| 03 UPDATE_BAND | band index u8, seven parameter bytes | Stage one band; next a4 write atomically replaces it |
| 04 COMMIT_RAM | destination slot u8, or ff for startup bypass | Save RAM to slot and set it as startup, or set startup bypass and keep all profiles. Runtime selection unchanged. |
| 05 SELECT | saved slot u8, fe for RAM, ff for bypass | Change runtime selection only |
| 06 EQ_ENABLE | bool u8 | Toggle filters, retaining preamp |
| 07 READ_SLOT | saved slot u8, or fe for RAM | Select coefficient snapshot for control read |
| 08 READ_PARAMS | saved slot u8, or fe for RAM | Select parameter snapshot for control read |
| 09 CANCEL | none | Discard staged band, preserving RAM |
| 0a DELETE | saved slot u8 | Delete saved profile; select bypass if currently playing it |
| 0b BEGIN_UPDATE | none | Copy RAM to a separate upload buffer; keep playback unchanged |
| 0c APPLY_UPDATE | none | Replace RAM with the completed upload and publish once |

LOAD_RAM and CONFIGURE_RAM discard any pending band update. UPDATE_BAND replaces
any prior band staging. Between BEGIN_UPDATE and APPLY_UPDATE, LOAD_RAM,
CONFIGURE_RAM, and band writes edit only the upload buffer. RAM readback,
selection, and playback continue using the previous completed profile.
APPLY_UPDATE rejects a pending coefficient pair. CANCEL or disconnect discards
the entire upload. COMMIT_RAM rejects any pending band or bulk update.
Outside a bulk update, completed per-band changes still apply immediately.
EQ_ENABLE starts on after reboot. Protocol 4 retains the `PEQ3` flash layout.
Selecting an empty slot or uninitialized RAM fails. Zero-band RAM is valid.

READ_SLOT returns 420 bytes: version=4 u8, slot u8, count u8, preamp u16,
15-byte zero-padded name, then twenty 20-byte sections. READ_PARAMS returns 143
bytes: version=4 u8, slot u8, count u8, then twenty 7-byte records. Use the status
bitmap to distinguish empty slots from occupied zero-band profiles. Each snapshot
supports ATT long reads. Updating RAM refreshes its coefficient snapshot.

| Status offset | Size | Meaning |
|---|---|---|
| 0 | 1 | Version=4 |
| 1 | 1 | Saved capacity=8 |
| 2 | 1 | Band capacity=20 |
| 3 | 1 | Current runtime selection: 0–7, fe RAM, ff bypass |
| 4 | 1 | Band or bulk update staged |
| 5 | 1 | Reserved=0 |
| 6 | 1 | Flags: bit 0 selected profile eligible at 44100 Hz; bit 1 EQ on; bit 2 RAM loaded; bit 3 bulk update pending |
| 7 | 1 | Saved slot occupancy bitmap |
| 8 | 4 | Last processed sample rate; 0 before playback |
| 12 | 4 | Published generation |
| 16 | 4 | Applied generation |

Paused playback may leave a generation pending until the next audio block.
BLE supports one connection without pairing. No FIR upload is implemented.

### Shared DSP component

The fixed-point engine and volume curve live in `components/audio_dsp/audio_dsp.c`.
`audio_dsp_profiles.c` handles profile storage, publication, and BLE protocol
commands. The ESP32 adapter supplies NVS and cross-core locking callbacks.
The ALSA plugin links only the DSP engine and applies snapshots from the live
mapping. Both playback paths install settings with `audio_eq_apply_config()`.
At block boundaries, the audio writer calls `audio_eq_profiles_prepare(rate)` and updates
volume with `audio_eq_set_volume(linear_volume)`. Each sample is processed with
`audio_eq_process(input, output)` with `const int16_t input[2]` and
`int32_t output[2]` in left/right order to obtain stereo Q1.31 output. The
frame interface supports either implementation: by default the scalar cascade
runs separately for left and right. Compile with `-DAUDIO_DSP_USE_SIMD=1` to
process both channels together using compiler integer vector types. Both modes
use the same cascade loop: scalar mode has one lane and runs twice, while SIMD
mode has two lanes and runs once.
The SIMD path uses signed 32x32-to-64 products, unsigned wrapping accumulation,
and the same shifts/narrowing as scalar; no saturation or reduced precision.
Feedback coefficients are negated only when copying into the private active DSP
configuration, so the cascade adds all five products. Uploads, readback, and
stored profiles retain the original subtractive a1/a2 convention. Exactly -2.0
is rejected for a1/a2 because its negation does not fit Q2.30.
The sample rate, bypass, preamp, and volume behavior are identical. This flag
is off by default so ESP32 retains its tested scalar implementation. On 32-bit
Arm, enable NEON in the compiler target too (for example `-mcpu=cortex-a7`
and `-mfpu=neon`); AArch64 has 64-bit general-purpose registers as well as NEON.
One private static DSP instance is shared by these calls on each platform.
There are no handles, instance allocation, or create/destroy calls.

### Build and checks

Use `idf.py reconfigure build` and `idf.py flash` to build/flash the firmware and
partition table. Defaults enable dual-mode Classic/BLE and a larger single-app
partition; NVS and application offsets are unchanged.

```sh
cc -std=c11 -Wall -Wextra -Werror -fsanitize=undefined \
  -Icomponents/audio_dsp \
  tests/peq_test.c \
  -o /tmp/peq-test
/tmp/peq-test
cc -std=c11 -Wall -Wextra -Werror -fsanitize=undefined \
  -Itests -Icomponents/audio_dsp \
  tests/audio_eq_control_test.c \
  -o /tmp/peq-control-test
/tmp/peq-control-test
python3 -B tests/test_peq_client.py
python3 -B tests/test_peq_linux_ble.py
```
