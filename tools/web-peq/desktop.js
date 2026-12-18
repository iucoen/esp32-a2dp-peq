"use strict";

const PeqDesktop = (() => {
  const bridge = window.peqDesktop;
  const {BrowserDevice, SERVICE} = PeqTransport;

  class LinuxDevice {
    constructor(device) {
      this.id = device.id;
      this.name = device.name;
    }

    async connect() {
      try {
        await bridge.choose(this.id);
      } catch (error) {
        await bridge.cancelScan().catch(() => {});
        throw error;
      }
    }

    async disconnect() {
      clearTimeout(this.timer);
      this.timer = undefined;
      await bridge.disconnect();
    }

    onDisconnect(listener) {
      this.timer = setTimeout(async () => {
        const alive = await bridge.alive().catch(() => false);
        if (!this.timer) return;
        if (alive) this.onDisconnect(listener);
        else {
          await this.disconnect().catch(() => {});
          listener();
        }
      }, 1000);
    }

    async read(id) {
      return new DataView(Uint8Array.from(await bridge.read(id)).buffer);
    }

    write(id, bytes) {
      const view = new Uint8Array(bytes.buffer, bytes.byteOffset, bytes.byteLength);
      return bridge.write(id, Array.from(view));
    }
  }

  function chooseReceiver() {
    const dialog = document.getElementById("receiver-dialog");
    const status = document.getElementById("receiver-status");
    const select = document.getElementById("receiver-device");
    const connect = document.getElementById("receiver-connect");
    let active = true, timer, devices = [];

    const picked = new Promise(resolve => {
      dialog.onsubmit = event => {
        event.preventDefault();
        const device = devices.find(item => item.id === select.value);
        if (device) {
          resolve(device);
          dialog.close();
        }
      };
      dialog.onclose = () => {
        active = false;
        clearTimeout(timer);
        resolve(null);
      };
      document.getElementById("receiver-cancel").onclick = () => dialog.close();
    });
    status.textContent = "Scanning for EQ receivers…";
    select.replaceChildren();
    connect.disabled = true;
    dialog.showModal();

    async function refresh() {
      if (!dialog.open) return;
      try {
        const update = await bridge.scan();
        if (!active || !dialog.open) return;
        if (JSON.stringify(devices) !== JSON.stringify(update.devices)) {
          const previous = select.value;
          devices = update.devices;
          select.replaceChildren(...devices.map(device => new Option(device.name || "Unnamed receiver", device.id)));
          if (devices.some(device => device.id === previous)) select.value = previous;
          connect.disabled = !devices.length;
        }
        status.textContent = devices.length ? "Choose the receiver to edit." :
          update.powered ? "Scanning for EQ receivers…" : "Turn on Bluetooth to find receivers.";
      } catch (error) {
        if (!active || !dialog.open) return;
        devices = [];
        select.replaceChildren();
        connect.disabled = true;
        status.textContent = error.message;
      }
      timer = setTimeout(refresh, 750);
    }

    refresh();
    return {picked, close: () => { if (dialog.open) dialog.close(); }};
  }

  async function requestDevice() {
    if (!bridge) {
      return new BrowserDevice(await navigator.bluetooth.requestDevice({filters: [{services: [SERVICE]}]}));
    }
    const browserRequest = bridge.linux ? null :
      navigator.bluetooth.requestDevice({filters: [{services: [SERVICE]}]});
    const picker = chooseReceiver();
    try {
      if (bridge.linux) {
        const selected = await picker.picked;
        return selected ? new LinuxDevice(selected) : null;
      }
      const selected = await Promise.race([picker.picked, browserRequest.then(raw => new BrowserDevice(raw))]);
      if (!selected) return null;
      if (selected instanceof BrowserDevice) return selected;
      await bridge.choose(selected.id);
      return new BrowserDevice(await browserRequest);
    } finally {
      picker.close();
      // The Linux scan must stay active until connect opens the LE link.
      if (!bridge.linux || !(await picker.picked)) await bridge.cancelScan();
    }
  }

  return {available: Boolean(bridge?.linux || navigator.bluetooth), requestDevice};
})();
