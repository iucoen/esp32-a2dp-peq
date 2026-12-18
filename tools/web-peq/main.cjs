"use strict";

const {app, BrowserWindow, ipcMain, Menu} = require("electron/main");
const {join} = require("node:path");
const {pathToFileURL} = require("node:url");
const LinuxBLE = require("./linux-ble.cjs");

const page = join(__dirname, "index.html");
const pageURL = pathToFileURL(page).href;
const linux = process.platform === "linux" ? new LinuxBLE() : null;
let window, bluetoothPicker, bluetoothDevices = [];

function finishPicker(id = "") {
  const select = bluetoothPicker;
  bluetoothPicker = undefined;
  bluetoothDevices = [];
  select?.(id);
}

function createWindow() {
  const main = new BrowserWindow({
    width: 800, height: 690, minWidth: 440, minHeight: 480,
    title: "PEQ Remote", backgroundColor: "#171e21",
    webPreferences: {
      preload: join(__dirname, "preload.cjs"),
      contextIsolation: true, sandbox: true, nodeIntegration: false,
    },
  });
  window = main;
  main.webContents.setWindowOpenHandler(() => ({action: "deny"}));
  main.webContents.on("will-navigate", event => event.preventDefault());
  main.webContents.on("select-bluetooth-device", (event, devices, select) => {
    event.preventDefault();
    if (linux || main.webContents.getURL() !== pageURL) {
      select("");
      return;
    }
    bluetoothPicker = select;
    bluetoothDevices = devices.map(({deviceId, deviceName}) => ({id: deviceId, name: deviceName}));
  });
  main.on("closed", () => {
    finishPicker();
    linux?.close();
    window = undefined;
  });
  main.loadFile(page).catch(error => { console.error(error); app.exit(1); });
}

function handle(channel, operation) {
  ipcMain.handle(`peq:${channel}`, (event, ...args) => {
    if (event.sender !== window?.webContents || event.senderFrame !== event.sender.mainFrame
        || event.senderFrame.url !== pageURL) throw new Error("Unexpected PEQ Remote window.");
    return operation(...args);
  });
}

handle("scan", () => linux ? linux.request("scan") : {devices: bluetoothDevices, powered: true});
handle("cancel-scan", () => linux ? linux.request("stopScan") : finishPicker());
handle("choose", id => {
  if (linux) return linux.request("connect", id);
  if (!bluetoothDevices.some(device => device.id === id)) throw new Error("Receiver is unavailable.");
  finishPicker(id);
});
for (const method of ["read", "write", "alive", "disconnect"]) {
  handle(method, (...args) => {
    if (!linux) throw new Error("This operation requires the Linux Bluetooth transport.");
    return linux.request(method, ...args);
  });
}

app.whenReady().then(() => {
  if (process.platform !== "darwin") Menu.setApplicationMenu(null);
  createWindow();
  app.on("activate", () => { if (!window) createWindow(); });
});
app.on("window-all-closed", () => { if (process.platform !== "darwin") app.quit(); });
