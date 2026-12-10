"""mac-eq/Equalizer APO text presets -> 44.1 kHz device profile.

Syntax and RBJ formulas follow /mac-eq/eq.c. This module has no BLE dependency.
"""
import math
import re
import struct
from pathlib import Path
import json

SAMPLE_RATE = 44100
MAX_BANDS = 20
IDENTITY = [1 << 30, 0, 0, 0, 0]
_TYPES = {
    "PK": "PK", "PEAKING": "PK", "LP": "LP", "LOW_PASS": "LP",
    "HP": "HP", "HIGH_PASS": "HP", "LS": "LS", "LSC": "LS", "LOW_SHELF": "LS",
    "HS": "HS", "HSC": "HS", "HIGH_SHELF": "HS",
}
_NUMBER = re.compile(r"^[+-]?(?:\d+(?:\.\d*)?|\.\d+)(?:[eE][+-]?\d+)?")


def _float32(value):
    # mac-eq stores gain/Q/preamp in C float fields before coefficient design.
    return struct.unpack("f", struct.pack("f", value))[0]


def _number(token):
    match = _NUMBER.match(token)
    if not match:
        raise ValueError(f"expected a number, got {token!r}")
    value = _float32(float(match.group()))
    if not math.isfinite(value):
        raise ValueError("values must be finite")
    return value


def _parse_band(params):
    tokens = params.split()
    if not tokens:
        raise ValueError("missing filter parameters")
    enabled = tokens[0].upper() != "OFF"
    if tokens[0].upper() in ("ON", "OFF"):
        tokens.pop(0)
    if not tokens or tokens[0].upper() not in _TYPES:
        raise ValueError("supported types: PK, LP, HP, LS/LSC, HS/HSC and their long names")
    kind = _TYPES[tokens.pop(0).upper()]

    def skip(word):
        if tokens and tokens[0].upper() == word.upper():
            tokens.pop(0)

    skip("Fc")
    if not tokens:
        raise ValueError("missing center/cutoff frequency")
    match = re.match(r"^\+?\d+", tokens.pop(0))
    if not match:
        raise ValueError("frequency must be positive")
    frequency = int(match.group())
    if not 0 < frequency <= 384000:
        raise ValueError("frequency must be in 1..384000 Hz")
    skip("Hz")
    gain, q = 0.0, math.sqrt(0.5)
    if kind in ("PK", "LS", "HS"):
        skip("Gain")
        if not tokens:
            raise ValueError("missing filter gain")
        gain = _number(tokens.pop(0))
        if abs(gain) > 120:
            raise ValueError("filter gain must be within -120..120 dB")
        skip("dB")
        skip("Q")
        try:
            # Unlike sscanf gain/frequency, mac-eq requires the whole Q token.
            if not tokens or not _NUMBER.fullmatch(tokens[0]):
                raise ValueError("missing or invalid Q")
            q = _number(tokens.pop(0))
            if not 0.001 <= q <= 1000:
                raise ValueError("Q must be in 0.001..1000")
        except ValueError:
            if enabled:
                raise
            q = _float32(1.41)
    else:
        # mac-eq ignores extra LP/HP parameters and uses Butterworth Q.
        q = _float32(math.sqrt(0.5))
    return kind, min(frequency, SAMPLE_RATE // 2 - 1), gain, q, enabled


def _design(kind, frequency, gain, q):
    a = 10 ** _float32(gain / 40.0)
    omega = 2 * math.pi * frequency / SAMPLE_RATE
    sn, cs = math.sin(omega), math.cos(omega)
    alpha = sn / (2 * q)
    beta = 2 * math.sqrt(a) * alpha
    if kind == "LP":
        b = [(1 - cs) / 2, 1 - cs, (1 - cs) / 2]
        den = [1 + alpha, -2 * cs, 1 - alpha]
    elif kind == "HP":
        b = [(1 + cs) / 2, -(1 + cs), (1 + cs) / 2]
        den = [1 + alpha, -2 * cs, 1 - alpha]
    elif kind == "PK":
        b = [1 + alpha * a, -2 * cs, 1 - alpha * a]
        den = [1 + alpha / a, -2 * cs, 1 - alpha / a]
    elif kind == "LS":
        b = [a * ((a + 1) - (a - 1) * cs + beta),
             2 * a * ((a - 1) - (a + 1) * cs),
             a * ((a + 1) - (a - 1) * cs - beta)]
        den = [(a + 1) + (a - 1) * cs + beta,
               -2 * ((a - 1) + (a + 1) * cs),
               (a + 1) + (a - 1) * cs - beta]
    elif kind == "HS":
        b = [a * ((a + 1) + (a - 1) * cs + beta),
             -2 * a * ((a - 1) + (a + 1) * cs),
             a * ((a + 1) + (a - 1) * cs - beta)]
        den = [(a + 1) - (a - 1) * cs + beta,
               2 * ((a - 1) - (a + 1) * cs),
               (a + 1) - (a - 1) * cs - beta]
    else:
        raise ValueError(f"unknown filter type {kind}")
    coefficients = [n / den[0] for n in (*b, den[1], den[2])]
    quantized = []
    for label, value in zip(("b0", "b1", "b2", "a1", "a2"), coefficients):
        if not math.isfinite(value) or not -2 <= value < 2:
            raise ValueError(f"{label}={value:.8g} does not fit Q2.30")
        integer = round(value * (1 << 30))
        if not -(1 << 31) <= integer < (1 << 31):
            raise ValueError(f"{label} rounds outside Q2.30 range")
        quantized.append(integer)
    # Jury conditions on the quantized denominator, with the device's sign convention.
    a1, a2 = quantized[3:]
    if not ((1 << 30) + a1 + a2 > 0 and (1 << 30) - a1 + a2 > 0 and a2 < (1 << 30)):
        raise ValueError("filter is not stable after Q2.30 quantization")
    return quantized


def parse_preset(text, name="Preset", max_bands=MAX_BANDS):
    preamp, bands, found = 0.0, [], False
    for number, line in enumerate(text.lstrip("\ufeff").splitlines(), 1):
        command, colon, params = line.partition(":")
        words = command.split()
        if not words or words[0].lower() not in ("preamp", "filter"):
            continue  # mac-eq ignores comments, headers and unknown directives.
        try:
            if not colon:
                raise ValueError("missing ':'")
            found = True
            # mac-eq consumes only the field immediately following the first colon.
            params = params.split(":", 1)[0]
            if words[0].lower() == "preamp":
                if not params.split():
                    raise ValueError("missing preamp gain")
                preamp = _number(params.split()[0])
                if not -120 <= preamp <= 0:
                    raise ValueError("device preamp supports attenuation only (-120..0 dB)")
            else:
                if max_bands is not None and len(bands) >= max_bands:
                    raise ValueError(f"device supports at most {max_bands} filters, including OFF bands")
                kind, frequency, gain, q, enabled = _parse_band(params)
                bands.append(_design(kind, frequency, gain, q) if enabled else IDENTITY.copy())
        except (ValueError, OverflowError) as exc:
            raise ValueError(f"line {number}: {exc}") from exc
    if not found:
        raise ValueError("no Preamp: or Filter: directives found")
    return dict(name=name, preamp=min(65535, round(65536 * 10 ** (preamp / 20))), bands=bands)


def load_profile(path, name=None, *, max_bands=MAX_BANDS):
    path = Path(path)
    text = path.read_text(encoding="utf-8-sig")
    if text.lstrip().startswith("{"):
        profile = json.loads(text)
        if name is not None:
            profile["name"] = name
        return profile
    # Names reserve one NUL byte in the 16-byte device field. Truncate only an
    # automatically derived filename; explicit names are checked by the encoder.
    derived_name = path.stem.encode("utf-8")[:15].decode("utf-8", errors="ignore")
    return parse_preset(text, derived_name if name is None else name, max_bands)


def load_editable_profile(path, name=None, *, max_bands=MAX_BANDS):
    """Load wire coefficients plus seven-byte editable band records.

    Q and gain are quantized to Q8.8 before coefficient design, so metadata can
    reproduce the exact coefficients. Raw JSON may omit parameters (unknown).
    """
    path = Path(path)
    text = path.read_text(encoding="utf-8-sig")
    if text.lstrip().startswith("{"):
        return load_profile(path, name, max_bands=max_bands)
    profile = load_profile(path, name, max_bands=max_bands)
    parameters, bands = [], []
    type_ids = {"LS": 1, "PK": 2, "HS": 3, "LP": 4, "HP": 5}
    for line in text.splitlines():
        command, colon, params = line.partition(":")
        words = command.split()
        if not words or words[0].lower() != "filter":
            continue
        kind, fc, gain, q, enabled = _parse_band(params.split(":", 1)[0])
        q8, gain8 = round(q * 256), round(gain * 256)
        if not 1 <= q8 <= 65535:
            raise ValueError("editable Q must fit unsigned Q8.8 (1/256..65535/256)")
        parameters.append(list(struct.pack("<HHhB", fc, q8, gain8,
                                           type_ids[kind] | (128 if enabled else 0))))
        design_q = q if kind in ("LP", "HP") else q8 / 256
        bands.append(_design(kind, fc, gain8 / 256, design_q) if enabled else IDENTITY.copy())
    return dict(profile, bands=bands, parameters=parameters)
