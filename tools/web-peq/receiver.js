"use strict";

const PeqTransport = (() => {
  const {decoder, encoder, MAX_BANDS} = PeqModel;

  const uuid = n => `910678a${n}-b346-4d19-a96c-bbec6ea6433d`;
  const SERVICE = uuid(0);
  const RAM = 254, BYPASS = 255, CUSTOM = "custom";
  const CONTROL = uuid(1), STATUS = uuid(3), COEFFICIENTS = uuid(4);
  const same = (left, right) => JSON.stringify(left) === JSON.stringify(right);

  class BrowserDevice {
    constructor(raw) {
      this.raw = raw;
      this.name = raw.name;
      this.characteristics = new Map();
    }

    async connect() {
      const gatt = await this.raw.gatt.connect();
      const service = await gatt.getPrimaryService(SERVICE);
      for (const id of [CONTROL, STATUS, COEFFICIENTS]) {
        this.characteristics.set(id, await service.getCharacteristic(id));
      }
      if (!gatt.connected) throw new Error("Receiver disconnected during setup.");
    }

    disconnect() {
      this.raw.gatt.disconnect();
    }

    onDisconnect(listener) {
      this.raw.addEventListener("gattserverdisconnected", listener, {once: true});
    }

    read(id) {
      return this.characteristics.get(id).readValue();
    }

    write(id, bytes) {
      return this.characteristics.get(id).writeValueWithResponse(bytes);
    }
  }

  class Receiver {
    constructor(device) {
      this.device = device;
      this.slots = new Map();
      this.status = null;
    }

    async refresh() {
      const data = await this.device.read(STATUS);
      if (data.byteLength !== 20 || data.getUint8(0) !== 4) {
        throw new Error("Protocol 4 firmware is required.");
      }
      const selected = data.getUint8(3), flags = data.getUint8(6);
      if (selected > 7 && selected !== RAM && selected !== BYPASS) throw new Error("Invalid receiver profile selection.");
      this.status = {
        selected, enabled: Boolean(flags & 2), ramLoaded: Boolean(flags & 4),
        occupied: Array.from({length: 8}, (_, i) => i).filter(i => data.getUint8(7) & (1 << i)),
        sampleRate: data.getUint32(8, true),
        pending: data.getUint32(12, true) !== data.getUint32(16, true),
      };
      return this.status;
    }

    async command(...data) {
      if (!this.status) throw new Error("Read the receiver status before writing.");
      await this.device.write(CONTROL, Uint8Array.from(data));
    }

    async readProfile(slot) {
      await this.command(7, slot);
      const data = await this.device.read(CONTROL);
      if (data.byteLength !== 420 || data.getUint8(0) !== 4 || data.getUint8(1) !== slot || data.getUint8(2) > 20) {
        throw new Error("Invalid coefficient snapshot.");
      }
      const count = data.getUint8(2);
      const name = decoder.decode(new Uint8Array(data.buffer, data.byteOffset + 5, 15)).split("\0")[0];
      const preamp = data.getUint16(3, true);
      const bands = Array.from({length: count}, (_, i) =>
        Array.from({length: 5}, (_, j) => data.getInt32(20 + i*20 + j*4, true)));
      await this.command(8, slot);
      const params = await this.device.read(CONTROL);
      if (params.byteLength !== 143 || params.getUint8(0) !== 4 || params.getUint8(1) !== slot || params.getUint8(2) !== count) {
        throw new Error("Invalid parameter snapshot.");
      }
      const parameters = Array.from({length: count}, (_, i) =>
        Array.from(new Uint8Array(params.buffer, params.byteOffset + 3 + i*7, 7)));
      return {name, preamp, bands, parameters};
    }

    async initialize() {
      const status = await this.refresh();
      for (const slot of status.occupied) this.slots.set(slot, await this.readProfile(slot));
      if (this.slots.has(status.selected)) {
        // Keep startup playback intact until the user makes an edit or chooses a slot.
        return {choice: status.selected, profile: this.slots.get(status.selected)};
      }
      if (status.selected !== RAM && status.selected !== BYPASS) throw new Error("The active slot is missing.");
      const profile = status.ramLoaded ? await this.readProfile(RAM) : null;
      if (status.selected === BYPASS) return {choice: BYPASS, profile};
      if (!profile) throw new Error("The active RAM profile is missing.");
      const matches = [...this.slots].filter(([, saved]) => profile.bands.length <= MAX_BANDS &&
        saved.name === profile.name && same(saved.parameters, profile.parameters));
      return {choice: matches.length === 1 ? matches[0][0] : CUSTOM, profile};
    }

    async select(slot) {
      await this.command(5, slot);
      await this.refresh();
    }

    async load(slot) {
      await this.command(1, slot);
      this.lastRAM = null;
      await this.select(RAM);
    }

    async update(profile) {
      let previous = this.lastRAM;
      try {
        await this.command(11);
        if (!this.status.ramLoaded) {
          await this.command(1, BYPASS);
          previous = null;
        }
        if (!previous || previous.name !== profile.name || previous.preamp !== profile.preamp
            || previous.bands.length !== profile.bands.length) {
          await this.command(2, profile.bands.length, profile.preamp & 255, profile.preamp >> 8, ...encoder.encode(profile.name));
        }
        for (const [index, values] of profile.bands.entries()) {
          const params = profile.parameters[index];
          if (same(previous?.bands[index], values) && same(previous?.parameters[index], params)) continue;
          const section = new DataView(new ArrayBuffer(20));
          values.forEach((value, j) => section.setInt32(j*4, value, true));
          await this.command(3, index, ...params);
          await this.device.write(COEFFICIENTS, section);
        }
        await this.command(12);
        this.lastRAM = profile;
      } catch (error) {
        this.lastRAM = null;
        try { await this.command(9); } catch { /* Disconnect also clears upload staging. */ }
        throw error;
      }
    }

    async preview(profile) {
      await this.update(profile);
      if (this.status.selected !== RAM) await this.select(RAM);
      else await this.refresh();
    }

    async setEQ(enabled) {
      await this.command(6, Number(enabled));
      await this.refresh();
    }

    async saveBypass() {
      await this.command(4, BYPASS);
    }

    async save(slot, profile) {
      await this.preview(profile);
      await this.command(4, slot);
      const saved = await this.readProfile(slot);
      if (!same(profile, saved)) throw new Error("Saved profile did not match readback.");
      this.slots.set(slot, saved);
      await this.refresh();
    }
  }

  return {SERVICE, RAM, BYPASS, CUSTOM, BrowserDevice, Receiver};
})();
