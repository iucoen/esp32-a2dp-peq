"use strict";

const {contextBridge, ipcRenderer} = require("electron/renderer");

contextBridge.exposeInMainWorld("peqDesktop", {
  linux: process.platform === "linux",
  scan: () => ipcRenderer.invoke("peq:scan"),
  cancelScan: () => ipcRenderer.invoke("peq:cancel-scan"),
  choose: id => ipcRenderer.invoke("peq:choose", id),
  read: uuid => ipcRenderer.invoke("peq:read", uuid),
  write: (uuid, bytes) => ipcRenderer.invoke("peq:write", uuid, bytes),
  alive: () => ipcRenderer.invoke("peq:alive"),
  disconnect: () => ipcRenderer.invoke("peq:disconnect"),
});
