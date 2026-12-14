"use strict";

const PeqModel = (() => {
  const MAX_BANDS = 10;
  const SAMPLE_RATE = 44100;
  const FILTERS = {PK: "Peaking", LS: "Low shelf", HS: "High shelf", LP: "Low pass", HP: "High pass"};
  const types = ["", "LS", "PK", "HS", "LP", "HP"];
  const aliases = {PEAKING: "PK", LSC: "LS", HSC: "HS", LOW_SHELF: "LS", HIGH_SHELF: "HS", LOW_PASS: "LP", HIGH_PASS: "HP"};
  const ONE = 2 ** 30;
  const encoder = new TextEncoder();
  const decoder = new TextDecoder();

  const pass = kind => kind === "LP" || kind === "HP";
  const band = (frequency = 1000) => ({enabled: false, kind: "PK", frequency, gain: 0, q: 1.41});
  const flat = (name = "Custom") => ({
    name, preamp: 0, bands: [31, 62, 125, 250, 500, 1000, 2000, 4000, 8000, 16000].map(band),
  });

  function roundEven(value) {
    const low = Math.floor(value);
    return value - low === 0.5 ? low + (low & 1) : Math.round(value);
  }

  function range(value, low, high, label) {
    if (!Number.isFinite(value) || value < low || value > high) {
      throw new Error(`${label} must be between ${low} and ${high}.`);
    }
  }

  function design(kind, frequency, gain, q) {
    const a = 10 ** Math.fround(gain / 40);
    const w = 2 * Math.PI * frequency / SAMPLE_RATE;
    const s = Math.sin(w), c = Math.cos(w), alpha = s / (2 * q), beta = 2 * Math.sqrt(a) * alpha;
    let b, d;
    switch (kind) {
      case "PK":
        b = [1 + alpha*a, -2*c, 1 - alpha*a];
        d = [1 + alpha/a, -2*c, 1 - alpha/a];
        break;
      case "LS":
        b = [a*((a+1)-(a-1)*c+beta), 2*a*((a-1)-(a+1)*c), a*((a+1)-(a-1)*c-beta)];
        d = [(a+1)+(a-1)*c+beta, -2*((a-1)+(a+1)*c), (a+1)+(a-1)*c-beta];
        break;
      case "HS":
        b = [a*((a+1)+(a-1)*c+beta), -2*a*((a-1)+(a+1)*c), a*((a+1)+(a-1)*c-beta)];
        d = [(a+1)-(a-1)*c+beta, 2*((a-1)-(a+1)*c), (a+1)-(a-1)*c-beta];
        break;
      case "LP":
        b = [(1-c)/2, 1-c, (1-c)/2];
        d = [1+alpha, -2*c, 1-alpha];
        break;
      case "HP":
        b = [(1+c)/2, -(1+c), (1+c)/2];
        d = [1+alpha, -2*c, 1-alpha];
        break;
    }
    const section = [...b, d[1], d[2]].map(value => {
      const coefficient = value / d[0];
      const quantized = roundEven(coefficient * ONE);
      if (!Number.isFinite(coefficient) || coefficient < -2 || quantized >= 2 * ONE) {
        throw new Error("A coefficient exceeds the Q2.30 range.");
      }
      return quantized;
    });
    const [, , , a1, a2] = section;
    if (a1 === -2 * ONE || a2 === -2 * ONE || ONE + a1 + a2 <= 0 || ONE - a1 + a2 <= 0 || a2 >= ONE) {
      throw new Error("Filter is unstable or unsupported after Q2.30 quantization.");
    }
    return section;
  }

  function wire(preset) {
    if (typeof preset?.name !== "string" || encoder.encode(preset.name).length > 15 || preset.name.includes("\0")) {
      throw new Error("Use a profile name of up to 15 UTF-8 bytes.");
    }
    range(preset.preamp, -120, 0, "Preamp (dB)");
    if (!Array.isArray(preset.bands) || preset.bands.length > MAX_BANDS) {
      throw new Error("The editor supports up to 10 bands.");
    }
    const result = {
      name: preset.name, preamp: Math.min(65535, roundEven(65536 * 10 ** (Math.fround(preset.preamp) / 20))),
      bands: [], parameters: [],
    };
    for (const [index, row] of preset.bands.entries()) {
      try {
        if (!row || !types.slice(1).includes(row.kind) || typeof row.enabled !== "boolean") throw new Error("Invalid filter.");
        range(row.frequency, 1, 22049, "Frequency (Hz)");
        range(row.gain, -120, 120, "Gain (dB)");
        range(row.q, 1/256, 65535/256, "Q");
        const fc = Math.trunc(row.frequency), q = roundEven(row.q * 256), gain = roundEven(row.gain * 256);
        result.bands.push(row.enabled ? design(row.kind, fc, gain/256, pass(row.kind) ? Math.fround(Math.SQRT1_2) : q/256)
          : [ONE, 0, 0, 0, 0]);
        result.parameters.push([fc & 255, fc >> 8, q & 255, q >> 8, gain & 255, (gain >> 8) & 255,
          types.indexOf(row.kind) | (row.enabled ? 128 : 0)]);
      } catch (error) {
        throw new Error(`Band ${index + 1} — ${error.message}`);
      }
    }
    return result;
  }

  const preampDB = profile => 20 * Math.log10(Math.max(1e-30, profile.preamp / 65536));

  function editable(profile) {
    const preset = {
      name: profile.name,
      preamp: Math.max(-120, preampDB(profile)),
      bands: profile.parameters.map(([flo, fhi, qlo, qhi, glo, ghi, flags]) => ({
        enabled: Boolean(flags & 128), kind: types[flags & 127], frequency: flo | fhi << 8,
        q: (qlo | qhi << 8) / 256, gain: ((glo | ghi << 8) << 16 >> 16) / 256,
      })),
    };
    wire(preset);
    return preset;
  }

  function parseText(text, name) {
    while (encoder.encode(name).length > 15) name = [...name].slice(0, -1).join("");
    const result = {name, preamp: 0, bands: []};
    let found = false;
    for (const [index, line] of text.split(/\r?\n/).entries()) {
      const [head, body] = line.trim().split(":");
      const directive = head.split(/\s+/)[0].toLowerCase();
      if (directive !== "preamp" && directive !== "filter") continue;
      found = true;
      try {
        if (!body?.trim()) throw new Error("Missing directive value.");
        const tokens = body.trim().split(/\s+/);
        const skip = token => { if (tokens[0]?.toLowerCase() === token) tokens.shift(); };
        const number = () => {
          const value = Number(tokens.shift());
          if (!Number.isFinite(value)) throw new Error("Expected a number.");
          return value;
        };
        if (directive === "preamp") {
          result.preamp = number();
          continue;
        }
        const enabled = tokens[0].toLowerCase() !== "off";
        skip(enabled ? "on" : "off");
        const type = tokens.shift()?.toUpperCase();
        const kind = aliases[type] || type;
        skip("fc");
        const frequency = Math.min(22049, Math.trunc(number()));
        skip("hz");
        let gain = 0, q = Math.fround(Math.SQRT1_2);
        if (!pass(kind)) {
          skip("gain");
          gain = number();
          skip("db");
          skip("q");
          q = number();
        }
        result.bands.push({enabled, kind, frequency, gain, q});
      } catch (error) {
        throw new Error(`Line ${index + 1} — ${error.message}`);
      }
    }
    if (!found) throw new Error("No Preamp or Filter directives found.");
    wire(result);
    return result;
  }

  function exportText(preset) {
    return [`Preamp: ${preset.preamp} dB`, ...preset.bands.map((row, i) =>
      `Filter ${i + 1}: ${row.enabled ? "ON" : "OFF"} ${row.kind} Fc ${Math.trunc(row.frequency)} Hz Gain ${row.gain} dB Q ${row.q}`
    )].join("\n") + "\n";
  }

  function response(profile, enabled) {
    const hz = Array.from({length: 481}, (_, i) => 20 * 1000 ** (i / 480));
    for (const [lo, hi] of profile.parameters) {
      const frequency = lo | hi << 8;
      if (frequency >= 20 && frequency <= 20000) hz.push(frequency);
    }
    hz.sort((a, b) => a - b);
    const sections = profile.bands.map(band => band.map(value => value / ONE));
    return hz.map(frequency => {
      let db = 0;
      if (enabled) {
        const w = 2 * Math.PI * frequency / SAMPLE_RATE;
        const c = Math.cos(w), s = Math.sin(w), cc = Math.cos(2*w), ss = Math.sin(2*w);
        for (const [b0, b1, b2, a1, a2] of sections) {
          const num = Math.hypot(b0 + b1*c + b2*cc, b1*s + b2*ss);
          const den = Math.hypot(1 + a1*c + a2*cc, a1*s + a2*ss);
          db += 20 * Math.log10(Math.max(1e-30, num) / Math.max(1e-30, den));
        }
      }
      return [frequency, db];
    });
  }

  return {MAX_BANDS, FILTERS, encoder, decoder, pass, band, flat, wire, preampDB, editable, parseText, exportText, response};
})();
