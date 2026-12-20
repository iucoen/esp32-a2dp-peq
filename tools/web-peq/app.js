"use strict";

const {band, editable, encoder, exportText, FILTERS, flat, MAX_BANDS, parseText, pass, wire} = PeqModel;
const {BYPASS, CUSTOM, RAM, Receiver} = PeqTransport;
const {draw} = PeqGraph;

const ui = Object.fromEntries([...document.querySelectorAll("[id]")].map(node => [node.id, node]));
const draftKey = "peq-remote.draft";
const bluetooth = PeqDesktop;
const dbFormat = new Intl.NumberFormat("en-US", {maximumFractionDigits: 1, useGrouping: false});
const qFormat = new Intl.NumberFormat("en-US", {maximumFractionDigits: 2, useGrouping: false});
const displayNumber = (value, format) => Number(format.format(value));
let receiver = null, choice = CUSTOM, preset = flat(), readback = null, opaque = false;
let busy = false, live = false, dirty = false, timer, failure = "", notice = "Connect a receiver to apply edits live.";
let plotted = null, plottedEQ = true;

try {
  const saved = JSON.parse(localStorage.getItem(draftKey));
  if (saved) { wire(saved); preset = saved; }
} catch { /* Start with a flat preset if the draft is unavailable. */ }

function option(label, value) {
  return new Option(label, value);
}
function slotTitle(slot) {
  const profile = receiver?.slots.get(slot);
  return `${slot + 1} · ${profile ? profile.name || "Unnamed" : "Empty"}`;
}
function renderChoices() {
  ui.profile.replaceChildren(option("Bypass", BYPASS));
  for (let slot = 0; slot < 8; slot++) {
    const item = option(slotTitle(slot), slot);
    item.disabled = !receiver;
    ui.profile.add(item);
  }
  ui.profile.add(option("Custom", CUSTOM));
  ui.profile.value = choice;
}

const canEdit = () => choice !== BYPASS && !opaque && (!busy || live);

function redraw() {
  draw(ui.graph, ui.headroom, plotted, plottedEQ);
}

function render() {
  let profile = readback, validation = "";
  if (choice === BYPASS) profile = {preamp: 65535, bands: [], parameters: []};
  else if (!profile && !opaque) {
    try { profile = wire(preset); } catch (error) { validation = error.message; }
  }
  const status = receiver?.status;
  const editable = canEdit();
  ui.connect.disabled = busy || !bluetooth.available;
  ui.connect.textContent = receiver ? "Disconnect" : "Connect";
  ui.profile.disabled = busy;
  ui.reload.hidden = !receiver || choice === CUSTOM || choice === BYPASS;
  ui.reload.disabled = busy;
  ui.import.disabled = busy || choice === BYPASS;
  ui["export-json"].disabled = ui["export-text"].disabled = !editable || Boolean(validation);
  ui.save.disabled = busy || !receiver || (choice !== BYPASS && (!editable || Boolean(validation)));
  ui.save.textContent = choice === CUSTOM ? "Save As…" : "Save";
  ui.eq.checked = status?.enabled ?? true;
  ui.eq.disabled = !editable || !receiver || busy;
  for (const input of [ui.preamp, ui["preamp-slider"], ui.count, ...ui.bands.querySelectorAll("input,select")]) {
    input.disabled = !editable || input.dataset.pass === "true";
  }
  ui.notice.textContent = failure || validation || notice;
  ui.notice.classList.toggle("error", Boolean(failure || validation));
  if (status) {
    const selection = status.selected === BYPASS ? "Bypass" : status.selected === RAM ? "RAM preview" : slotTitle(status.selected);
    const rate = status.sampleRate;
    ui.connection.textContent = [receiver.device.name, selection, rate ? `${rate} Hz` : "No playback yet",
      status.pending ? "Pending" : "Applied", rate && rate !== 44100 ? "Filters bypassed at this rate" : ""].filter(Boolean).join(" · ");
  } else {
    ui.connection.textContent = busy ? "Connecting…" : "Disconnected";
  }
  plotted = profile;
  plottedEQ = status?.enabled ?? true;
  redraw();
}

function numeric(value, min, max, label) {
  const input = document.createElement("input");
  input.type = "number";
  input.step = "any";
  input.min = min;
  input.max = max;
  input.value = value;
  input.setAttribute("aria-label", label);
  return input;
}

function formatOnBlur(input, readValue, format) {
  input.addEventListener("blur", () => {
    const value = readValue();
    if (Number.isFinite(value) && value >= Number(input.min) && value <= Number(input.max)) {
      input.value = displayNumber(value, format);
    }
  });
}

function drawBands() {
  ui.bands.replaceChildren();
  ui.count.value = preset.bands.length;
  for (const [index, row] of preset.bands.entries()) {
    const prefix = `Band ${index+1}`;
    const toggle = document.createElement("input"), label = document.createElement("label");
    toggle.type = "checkbox";
    toggle.checked = row.enabled;
    toggle.setAttribute("aria-label", `${prefix} enabled`);
    label.append(toggle, index + 1);
    const kind = document.createElement("select");
    kind.setAttribute("aria-label", `${prefix} filter type`);
    for (const [value, title] of Object.entries(FILTERS)) kind.add(option(title, value));
    kind.value = row.kind;
    const frequency = numeric(Math.trunc(row.frequency), 1, 22049, `${prefix} frequency (Hz)`);
    const gain = numeric(displayNumber(row.gain, dbFormat), -120, 120, `${prefix} gain (dB)`);
    const q = numeric(displayNumber(row.q, qFormat), 1/256, 65535/256, `${prefix} Q`);
    formatOnBlur(gain, () => row.gain, dbFormat);
    formatOnBlur(q, () => row.q, qFormat);
    const slider = document.createElement("input");
    slider.type = "range";
    slider.step = "0.25";
    slider.setAttribute("aria-label", `${prefix} gain slider`);
    const refreshGain = () => {
      const value = Number.isFinite(row.gain) ? row.gain : 0;
      slider.min = Math.min(-24, value);
      slider.max = Math.max(24, value);
      slider.value = value;
      for (const widget of [slider, gain, q]) widget.dataset.pass = pass(row.kind);
    };
    refreshGain();
    kind.onchange = () => { row.kind = kind.value; refreshGain(); edit(); };
    toggle.oninput = () => { row.enabled = toggle.checked; edit(); };
    frequency.oninput = () => { row.frequency = frequency.valueAsNumber; edit(); };
    q.oninput = () => { row.q = q.valueAsNumber; edit(); };
    gain.oninput = () => { row.gain = gain.valueAsNumber; refreshGain(); edit(); };
    slider.oninput = () => {
      row.gain = slider.valueAsNumber;
      gain.value = displayNumber(row.gain, dbFormat);
      edit();
    };
    const tr = ui.bands.insertRow();
    for (const widget of [label, kind, frequency, slider, gain, q]) tr.insertCell().append(widget);
  }
}

function refreshPreampSlider() {
  const value = Number.isFinite(preset.preamp) ? preset.preamp : 0;
  ui["preamp-slider"].min = Math.min(-24, value);
  ui["preamp-slider"].value = value;
}

function install(nextChoice, profile) {
  choice = nextChoice;
  readback = profile;
  opaque = false;
  if (profile) {
    try { preset = editable(profile); } catch { opaque = true; }
  } else {
    preset = flat();
  }
  notice = choice === BYPASS ? "Bypassed. Save to start in bypass after reboot." : opaque ?
    "Read-only profile. Choose Custom and import an editable preset to replace it." :
    "Edits apply live. Save writes flash.";
  ui.preamp.value = displayNumber(preset.preamp, dbFormat);
  refreshPreampSlider();
  drawBands();
  renderChoices();
}

function stopPending() {
  clearTimeout(timer);
  dirty = false;
}

function remember() {
  try { localStorage.setItem(draftKey, JSON.stringify(preset)); } catch { /* Storage may be unavailable. */ }
}

function schedule() {
  clearTimeout(timer);
  if (dirty && receiver && !busy && !ui["save-dialog"].open) {
    timer = setTimeout(() => {
      if (!dirty || !canEdit() || busy || !receiver || ui["save-dialog"].open) return;
      let profile;
      try { profile = wire(preset); } catch { return; }
      dirty = false;
      run(() => receiver.preview(profile), true);
    }, 180);
  }
}

function edit() {
  readback = null;
  failure = "";
  try { wire(preset); remember(); } catch { /* Keep invalid values local for correction. */ }
  dirty = Boolean(receiver);
  schedule();
  render();
}

async function run(action, updating = false) {
  if (busy) return;
  failure = "";
  busy = true;
  live = updating;
  render();
  try { await action(); } catch (error) { failure = error.message; }
  finally {
    busy = live = false;
    render();
    schedule();
  }
}

function disconnected(session) {
  if (receiver !== session) return;
  receiver = null;
  stopPending();
  choice = CUSTOM;
  notice = "Disconnected. Local draft retained.";
  renderChoices();
  render();
}

ui.connect.onclick = () => run(async () => {
  if (receiver) {
    const session = receiver;
    try {
      await session.device.disconnect();
    } finally {
      disconnected(session);
    }
    return;
  }
  stopPending();
  let device;
  try { device = await bluetooth.requestDevice(); }
  catch (error) {
    if (error.name === "NotFoundError") return;
    throw error;
  }
  if (!device) return;
  const session = new Receiver(device);
  try {
    await device.connect();
    const {choice, profile} = await session.initialize();
    receiver = session;
    device.onDisconnect(() => disconnected(session));
    install(choice, profile);
  } catch (error) {
    try { await device.disconnect(); } catch { /* Preserve the original error. */ }
    throw new Error(`Could not open the EQ service on ${device.name || "the receiver"}. ${error.message}`);
  }
});

function choose(nextChoice) {
  stopPending();
  run(async () => {
    if (!receiver) {
      choice = nextChoice;
      if (choice === BYPASS) notice = "Bypassed. Select Custom to edit.";
      else notice = "Connect a receiver to apply edits live.";
      return;
    }
    if (nextChoice === BYPASS) {
      await receiver.select(BYPASS);
      choice = BYPASS;
      notice = "Bypassed. Save to start in bypass after reboot.";
    } else if (nextChoice === CUSTOM) {
      if (!opaque) await receiver.preview(readback || wire(preset));
      choice = CUSTOM;
      notice = opaque ? "Import an editable preset to replace this read-only profile." : "Editing Custom live.";
    } else {
      const profile = receiver.slots.get(nextChoice);
      if (profile) {
        await receiver.load(nextChoice);
        install(nextChoice, profile);
      } else {
        const fresh = flat(`Slot ${nextChoice + 1}`);
        const wireProfile = wire(fresh);
        await receiver.preview(wireProfile);
        install(nextChoice, wireProfile);
      }
    }
  }).then(renderChoices);
}

ui.profile.onchange = () => choose(ui.profile.value === CUSTOM ? CUSTOM : Number(ui.profile.value));
ui.reload.onclick = () => choose(choice);
ui.eq.onchange = event => {
  const enabled = event.target.checked;
  run(() => receiver.setEQ(enabled));
};
ui.preamp.oninput = () => { preset.preamp = ui.preamp.valueAsNumber; refreshPreampSlider(); edit(); };
formatOnBlur(ui.preamp, () => preset.preamp, dbFormat);
ui["preamp-slider"].oninput = () => {
  preset.preamp = ui["preamp-slider"].valueAsNumber;
  ui.preamp.value = displayNumber(preset.preamp, dbFormat);
  edit();
};
ui.count.onchange = () => {
  if (ui.count.validity.valid && Number.isInteger(ui.count.valueAsNumber)) {
    preset.bands = preset.bands.slice(0, ui.count.valueAsNumber);
    while (preset.bands.length < ui.count.valueAsNumber) preset.bands.push(band());
  }
  drawBands();
  edit();
};

ui.import.onclick = () => ui.file.click();
ui.file.onchange = async () => {
  const [file] = ui.file.files;
  ui.file.value = "";
  if (!file) return;
  try {
    const data = await file.text();
    const value = /\.json$/i.test(file.name) ? JSON.parse(data) : parseText(data, file.name.replace(/\.[^.]+$/, ""));
    wire(value);
    if (busy) throw new Error("Wait for the receiver operation to finish and import again.");
    stopPending();
    preset = value;
    choice = CUSTOM;
    opaque = false;
    notice = `Imported ${preset.name}.`;
    ui.preamp.value = displayNumber(preset.preamp, dbFormat);
    refreshPreampSlider();
    drawBands();
    renderChoices();
    edit();
  } catch (error) { failure = error.message; render(); }
};

function exportPreset(extension, data) {
  const url = URL.createObjectURL(new Blob([data], {type: "text/plain"}));
  const link = document.createElement("a");
  link.href = url;
  link.download = `${preset.name.replace(/[\\/:*?"<>|]/g, "_") || "Preset"}.${extension}`;
  link.click();
  setTimeout(() => URL.revokeObjectURL(url), 1000);
}
ui["export-json"].onclick = () => exportPreset("json", JSON.stringify(preset, null, 2));
ui["export-text"].onclick = () => exportPreset("txt", exportText(preset));

function save(slot, name) {
  stopPending();
  run(async () => {
    const profile = wire({...preset, name});
    await receiver.save(slot, profile);
    choice = slot;
    preset.name = name;
    readback = profile;
    remember();
    renderChoices();
    notice = `Saved and verified slot ${slot + 1}.`;
  });
}

ui.save.onclick = () => {
  if (choice === BYPASS) {
    return run(async () => {
      await receiver.saveBypass();
      notice = "Saved bypass as the startup setting.";
    });
  }
  if (choice !== CUSTOM) { save(choice, preset.name); return; }
  clearTimeout(timer);
  ui.destination.replaceChildren(...Array.from({length: 8}, (_, slot) => option(slotTitle(slot), slot)));
  ui.destination.value = Array.from({length: 8}, (_, slot) => slot).find(slot => !receiver.slots.has(slot)) ?? 0;
  ui.name.value = preset.name;
  ui["save-dialog"].showModal();
};
ui["save-form"].onsubmit = event => {
  event.preventDefault();
  const name = ui.name.value.trim();
  ui.name.setCustomValidity(name && encoder.encode(name).length <= 15 ? "" : "Enter a name of 1–15 UTF-8 bytes.");
  if (!ui.name.reportValidity() || !receiver) return;
  ui["save-dialog"].close();
  save(Number(ui.destination.value), name);
};
ui.name.oninput = () => ui.name.setCustomValidity("");
ui.cancel.onclick = () => ui["save-dialog"].close();
ui["save-dialog"].onclose = schedule;

ui.preamp.value = displayNumber(preset.preamp, dbFormat);
refreshPreampSlider();
if (!bluetooth.available) notice = "Web Bluetooth is unavailable. Open this page in Chromium with Web Bluetooth enabled.";
renderChoices();
drawBands();
render();
new ResizeObserver(redraw).observe(ui.graph);
