# ALSA PEQ PCM

The PEQ playback PCM accepts stereo S32_LE at 44.1 kHz and sends stereo S32_LE or S24_LE
to an ALSA slave. S24_LE uses a four-byte container. The plugin drops the low
eight bits at that output boundary. It uses ALSA's extplug interface and
processes samples as ALSA transfers them to the slave, with no extra PCM queue.
It links the shared sample processor alone. BTstack links the separate profile
manager and publishes the settings the plugin applies.

Build with the ALSA development headers and `pkg-config` installed. On
Raspberry Pi OS or Debian, run these commands from the repository root:

```sh
make -C tools/alsa-peq
sudo install -Dm755 tools/alsa-peq/libasound_module_pcm_btpeq.so \
  "$(pkg-config --variable=libdir alsa)/alsa-lib/libasound_module_pcm_btpeq.so"
```

For local testing, set `ALSA_PLUGIN_DIR` to the absolute path of this directory
in the environment of the program that opens the PCM.
`make -C tools/alsa-peq test` runs file-backed playback tests using `aplay`.

To make PEQ the default output, use [asound.conf.example](asound.conf.example).
It converts input to stereo S32_LE at 44.1 kHz and sends the result to ALSA's
default hardware PCM.

Add this to `~/.asoundrc` for the account running the receiver, or to
`/etc/asound.conf` for a system service:

```alsa
pcm.btpeq {
    type btpeq
    slave.pcm "hw:0,0"
    # Optional. Otherwise ALSA negotiates one of S24_LE and S32_LE.
    slave_format "S32_LE"
}
```

Adjust the hardware PCM and choose a slave format your DAC accepts.
Use `aplay -D btpeq -t raw -f S32_LE -c 2 -r 44100 stereo.raw` for a local check.
For sources that apply their own volume, send their S32_LE output directly to
`btpeq`. To use ALSA software volume, point a `softvol` PCM's slave at `btpeq`
and send the source to that PCM. A receiver already running the shared PEQ in
its own audio path needs to bypass that processing before routing through this
plugin.

BTstack loads the saved profile and publishes the current settings, including
RAM previews, to `/var/run/a2dp-sink/peq-v1.live`. The plugin uses only the
live mapping. Until it sees a valid snapshot, it passes audio through. The
`live` option overrides the mapping path, and `live ""` disables EQ.

Start BTstack before opening the PCM so the mapping exists at prepare time.
BTstack creates `/var/run/a2dp-sink` if it has permission. For an unprivileged
service, provision the runtime directory for its account (for example with
systemd's `RuntimeDirectory=a2dp-sink`). Run both receivers under the same
account or grant the playback account read access to the live file and access
to its parent directory. Keep the file in place while clients are mapped.
BTstack takes a writer lock at startup to prevent a second publisher. The PCM
checks the atomic generation once per transfer and keeps its current DSP
configuration if the publisher is mid-update. Each process can open one PEQ
PCM at a time because the engine owns one set of stereo filter histories.

The output rate is also 44.1 kHz. For sources that send other rates, put a
`plug` PCM upstream and configure its slave to receive 44.1 kHz:

```alsa
pcm.btpeq_resample {
    type plug
    slave {
        pcm "btpeq"
        rate 44100
        format S32_LE
        channels 2
    }
}
```

Leave enough preamp headroom for any boosts because the shared fixed-point
cascade does not saturate.
