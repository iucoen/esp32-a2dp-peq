"""Exercise the ALSA module through aplay and a raw file slave."""
import ctypes as C
import os
from pathlib import Path
import struct
import subprocess
import tempfile


class Coefficients(C.Structure):
    _fields_ = [(name, C.c_int32) for name in ("b0", "b1", "b2", "a1", "a2")]


class Config(C.Structure):
    _fields_ = [("preamp", C.c_uint16), ("bands", C.c_uint8),
                ("coeff", Coefficients * 20)]


publisher = C.CDLL(str(Path(__file__).resolve().with_name("libpeq_shmem_test.so")))
publisher.peq_shmem_open_writer.argtypes = [C.c_char_p, C.POINTER(C.c_void_p)]
publisher.peq_shmem_publish.argtypes = [C.c_void_p, C.POINTER(Config), C.c_bool, C.c_bool]
publisher.peq_shmem_close.argtypes = [C.c_void_p]


def publish(path, preamp, b0=None):
    mapping = C.c_void_p()
    fd = publisher.peq_shmem_open_writer(os.fsencode(path), C.byref(mapping))
    assert fd >= 0
    snapshot = Config(preamp=preamp)
    if b0 is not None:
        snapshot.bands = 1
        snapshot.coeff[0].b0 = b0
    publisher.peq_shmem_publish(mapping, C.byref(snapshot), True, True)
    return fd, mapping, snapshot


with tempfile.TemporaryDirectory() as directory:
    root = Path(directory)
    live_path = root / "peq-v1.live"
    source = root / "input.raw"
    capture = root / "output.raw"
    config = root / "alsa.conf"
    frames = [(0x12345679, -0x12345679), (0x2468ACE1, -0x2468ACE1),
              (0, 0), (0x7FFFFFFF, -0x80000000)]
    source.write_bytes(b"".join(struct.pack("<ii", *frame) for frame in frames))
    env = dict(os.environ, ALSA_PLUGIN_DIR=str(Path(__file__).resolve().parent),
               ALSA_CONFIG_PATH=str(config))

    for fmt in ("S32_LE", "S24_LE"):
        config.write_text(f'''
pcm.capture {{
    type file
    slave.pcm {{ type null }}
    file "{capture}"
    format "raw"
}}
pcm.test {{
    type btpeq
    live "{live_path}"
    slave.pcm "capture"
    slave_format "{fmt}"
}}
''')
        for case in ("bypass", "active"):
            if case == "bypass":
                live_path.unlink(missing_ok=True)
            else:
                fd, mapping, _ = publish(live_path, 32768, 1 << 29)
            subprocess.run(["aplay", "-q", "-D", "test", "-t", "raw", "-f", "S32_LE",
                            "-c", "2", "-r", "44100", str(source)], env=env, check=True)
            if case == "active":
                publisher.peq_shmem_close(mapping)
                os.close(fd)
            actual = struct.unpack("<8I", capture.read_bytes()[:32])
            expected = []
            for frame in frames:
                for sample in frame:
                    if case != "bypass":
                        sample >>= 1
                    if case == "active":
                        sample = (sample >> 2) << 1
                    expected.append((sample & 0xFFFFFFFF) >> (8 if fmt == "S24_LE" else 0))
            assert actual == tuple(expected), (fmt, case, actual, expected)
            print(f"{fmt} {case} passed")

        result = subprocess.run(["aplay", "-q", "-D", "test", "-t", "raw", "-f", "S32_LE",
                                 "-c", "2", "-r", "48000", str(source)], env=env,
                                capture_output=True, text=True)
        assert result.returncode != 0 and "requires 44100 Hz" in result.stderr, result
        print(f"{fmt} rejected 48000 Hz")

    # Change the live generation between writes on the same open PCM.
    config.write_text(config.read_text().replace('"S24_LE"', '"S32_LE"'))
    os.environ.update(ALSA_PLUGIN_DIR=env["ALSA_PLUGIN_DIR"],
                      ALSA_CONFIG_PATH=env["ALSA_CONFIG_PATH"])
    fd, mapping, snapshot = publish(live_path, 32768)

    alsa = C.CDLL("libasound.so.2")
    alsa.snd_pcm_open.argtypes = [C.POINTER(C.c_void_p), C.c_char_p, C.c_int, C.c_int]
    alsa.snd_pcm_set_params.argtypes = [C.c_void_p] + [C.c_int] * 6
    alsa.snd_pcm_format_value.argtypes = [C.c_char_p]
    alsa.snd_pcm_writei.argtypes = [C.c_void_p, C.c_void_p, C.c_ulong]
    alsa.snd_pcm_writei.restype = C.c_long
    alsa.snd_pcm_drain.argtypes = [C.c_void_p]
    alsa.snd_pcm_close.argtypes = [C.c_void_p]
    pcm = C.c_void_p()
    assert alsa.snd_pcm_open(C.byref(pcm), b"test", 0, 0) == 0
    assert alsa.snd_pcm_set_params(pcm, alsa.snd_pcm_format_value(b"S32_LE"),
                                   3, 2, 44100, 0, 100000) == 0
    data = (C.c_int32 * 2)(0x12345679, -0x12345679)
    assert alsa.snd_pcm_writei(pcm, data, 1) == 1
    snapshot.preamp = 16384
    publisher.peq_shmem_publish(mapping, C.byref(snapshot), True, True)
    assert alsa.snd_pcm_writei(pcm, data, 1) == 1
    assert alsa.snd_pcm_drain(pcm) == 0
    assert alsa.snd_pcm_close(pcm) == 0
    publisher.peq_shmem_close(mapping)
    os.close(fd)
    assert struct.unpack("<4i", capture.read_bytes()[:16]) == (
        data[0] >> 1, data[1] >> 1, data[0] >> 2, data[1] >> 2
    )
    print("Live generation change applied between writes on the same PCM")
