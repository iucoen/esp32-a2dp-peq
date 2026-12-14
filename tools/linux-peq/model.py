"""Editable presets, wire quantization, and frequency response."""
from dataclasses import asdict, dataclass, field
from math import cos, hypot, isfinite, log10, pi, sin, sqrt
from pathlib import Path
import json
import struct
import sys

sys.path.insert(0, str(Path(__file__).resolve().parents[1]))
from peq import encode_profile
from peq_config import IDENTITY, SAMPLE_RATE, _TYPES, _design, _float32

MAX_BANDS = 10
TYPE_IDS = {"LS": 1, "PK": 2, "HS": 3, "LP": 4, "HP": 5}
FILTERS = {"PK": "Peaking", "LS": "Low shelf", "HS": "High shelf",
           "LP": "Low pass", "HP": "High pass"}
PASS_Q = _float32(sqrt(0.5))
Q_MIN, Q_MAX = 1 / 256, 65535 / 256


def check_number(value, low, high, label):
    if type(value) not in (int, float) or not low <= value <= high:
        raise ValueError(f"{label} must be in {low:g}…{high:g}.")


@dataclass
class Band:
    enabled: bool = False
    kind: str = "PK"
    frequency: float = 1000
    gain: float = 0
    q: float = 1.41

    def wire(self):
        if not isinstance(self.kind, str) or self.kind not in TYPE_IDS or type(self.enabled) is not bool:
            raise ValueError("Invalid filter type or enable state.")
        check_number(self.frequency, 1, 22049, "Frequency (Hz)")
        check_number(self.gain, -120, 120, "Gain (dB)")
        check_number(self.q, Q_MIN, Q_MAX, "Q")
        frequency, q8, gain8 = int(self.frequency), round(self.q * 256), round(self.gain * 256)
        parameters = struct.pack("<HHhB", frequency, q8, gain8,
                                 TYPE_IDS[self.kind] | (128 if self.enabled else 0))
        design_q = PASS_Q if self.kind in ("LP", "HP") else q8 / 256
        coefficients = (_design(self.kind, frequency, gain8 / 256, design_q)
                        if self.enabled else IDENTITY.copy())
        return coefficients, list(parameters)


@dataclass
class Preset:
    name: str = "Live EQ"
    preamp: float = -6
    bands: list[Band] = field(default_factory=lambda: [
        Band(frequency=hz) for hz in (31, 62, 125, 250, 500, 1000, 2000, 4000, 8000, 16000)
    ])

    def wire(self):
        check_number(self.preamp, -120, 0, "Preamp (dB)")
        if not isinstance(self.name, str):
            raise ValueError("Profile name must be a string.")
        if len(self.bands) > MAX_BANDS:
            raise ValueError(f"The editor supports at most {MAX_BANDS} bands.")
        coefficients, parameters = [], []
        for index, band in enumerate(self.bands, 1):
            try:
                section, param = band.wire()
            except ValueError as exc:
                raise ValueError(f"Band {index} — {exc}") from exc
            coefficients.append(section)
            parameters.append(param)
        profile = dict(name=self.name, preamp=min(65535, round(65536 * 10 ** (_float32(self.preamp) / 20))),
                       bands=coefficients, parameters=parameters)
        encode_profile(profile, 0)
        return profile

    @classmethod
    def from_wire(cls, profile):
        bands = []
        for param in profile["parameters"]:
            frequency, q8, gain8, flags = struct.unpack("<HHhB", bytes(param))
            kind = next((key for key, value in TYPE_IDS.items() if value == flags & 127), None)
            if kind is None:
                raise ValueError("This profile is missing editable filter parameters.")
            bands.append(Band(bool(flags & 128), kind, frequency, gain8 / 256, q8 / 256))
        preset = cls(profile["name"], max(-120, preamp_db(profile)), bands)
        preset.wire()
        return preset

    @classmethod
    def from_json(cls, data):
        try:
            obj = json.loads(data)
            rows = obj["bands"]
            if not isinstance(rows, list):
                raise TypeError("bands must be an array")
            bands = [Band(**{key: row[key] for key in Band.__dataclass_fields__}) for row in rows]
            preset = cls(obj["name"], obj["preamp"], bands)
        except (TypeError, KeyError) as exc:
            raise ValueError("Expected editable PEQ Remote JSON with a name, preamp and filter parameters.") from exc
        preset.wire()
        return preset

    @classmethod
    def from_text(cls, data, name):
        name = name.encode()[:15].decode(errors="ignore")
        preset = cls(name, 0, [])
        found = False
        for line_no, line in enumerate(data.splitlines(), 1):
            head, colon, tail = line.partition(":")
            words = head.lower().split()
            if not words or words[0] not in ("preamp", "filter"):
                continue
            found = True
            tokens = iter(tail.partition(":")[0].split())
            token = next(tokens, "")

            def take():
                nonlocal token
                value, token = token, next(tokens, "")
                return value

            def skip(word):
                if token.lower() == word:
                    take()

            try:
                if not colon:
                    raise ValueError("Missing colon.")
                if words[0] == "preamp":
                    preset.preamp = float(take())
                    check_number(preset.preamp, -120, 0, "Preamp (dB)")
                    continue
                enabled = token.upper() != "OFF"
                skip("on" if enabled else "off")
                kind = _TYPES.get(take().upper())
                if kind is None:
                    raise ValueError("Unsupported filter type.")
                skip("fc")
                frequency = float(take())
                if not isfinite(frequency):
                    raise ValueError("Frequency must be finite.")
                frequency = min(22049, int(frequency))
                skip("hz")
                gain, quality = 0, PASS_Q
                if kind not in ("LP", "HP"):
                    skip("gain")
                    gain = float(take())
                    skip("db")
                    skip("q")
                    quality = float(take())
                preset.bands.append(Band(enabled, kind, frequency, gain, quality))
            except ValueError as exc:
                raise ValueError(f"Line {line_no} — {exc}") from exc
        if not found:
            raise ValueError("No Preamp or Filter directives found.")
        preset.wire()
        return preset

    @classmethod
    def load(cls, path):
        path = Path(path)
        data = path.read_text(encoding="utf-8-sig")
        return cls.from_json(data) if path.suffix.lower() == ".json" else cls.from_text(data, path.stem)

    def json(self):
        return json.dumps(asdict(self), ensure_ascii=False, indent=2) + "\n"

    def text(self):
        lines = [f"Preamp: {self.preamp} dB"]
        for index, band in enumerate(self.bands, 1):
            state = "ON" if band.enabled else "OFF"
            lines.append(f"Filter {index}: {state} {band.kind} Fc {int(band.frequency)} Hz "
                         f"Gain {band.gain} dB Q {band.q}")
        return "\n".join(lines) + "\n"


def preamp_db(profile):
    return 20 * log10(max(1e-30, profile["preamp"] / 65536))


def response_samples(profile, filters):
    frequencies = {20 * 1000 ** (i / 960) for i in range(961)}
    frequencies.update(fc for p in profile["parameters"]
                       if 20 <= (fc := p[0] | p[1] << 8) <= 20000)
    sections = [[value / (1 << 30) for value in band] for band in profile["bands"]]
    for hz in sorted(frequencies):
        db = 0.0
        if filters:
            w = 2 * pi * hz / SAMPLE_RATE
            c1, c2, s1, s2 = cos(w), cos(2 * w), sin(w), sin(2 * w)
            for b0, b1, b2, a1, a2 in sections:
                numerator = hypot(b0 + b1*c1 + b2*c2, b1*s1 + b2*s2)
                denominator = hypot(1 + a1*c1 + a2*c2, a1*s1 + a2*s2)
                db += 20 * log10(max(1e-30, numerator) / max(1e-30, denominator))
        yield hz, db
