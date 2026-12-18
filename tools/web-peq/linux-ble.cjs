"use strict";

const {spawn} = require("node:child_process");
const {join} = require("node:path");
const {createInterface} = require("node:readline");

class LinuxBLE {
  #child;
  #pending = new Map();
  #id = 0;

  #start() {
    const child = spawn("/usr/bin/python3", ["-B", join(__dirname, "linux", "ble.py")],
      {stdio: ["pipe", "pipe", "pipe"]});
    this.#child = child;
    let diagnostic = "";
    child.stderr.on("data", chunk => { diagnostic = (diagnostic + chunk).slice(-2000); });
    const lines = createInterface({input: child.stdout});
    const fail = error => {
      if (this.#child !== child) return;
      this.#child = undefined;
      for (const pending of this.#pending.values()) {
        clearTimeout(pending.timeout);
        pending.reject(error);
      }
      this.#pending.clear();
      child.kill();
    };
    lines.on("line", line => {
      let reply;
      try {
        reply = JSON.parse(line);
      } catch {
        fail(new Error("Invalid response from the Bluetooth helper."));
        return;
      }
      const {id, result, error} = reply;
      const pending = this.#pending.get(id);
      if (!pending) return;
      this.#pending.delete(id);
      clearTimeout(pending.timeout);
      if (error) pending.reject(new Error(error));
      else pending.resolve(result);
    });
    child.once("error", fail);
    child.stdin.on("error", fail);
    child.once("close", () => fail(new Error(diagnostic.trim() || "The Bluetooth helper stopped.")));
    return child;
  }

  request(operation, ...args) {
    if (operation === "alive" && !this.#child) return Promise.resolve(false);
    const child = this.#child ?? this.#start();
    const id = ++this.#id;
    return new Promise((resolve, reject) => {
      const timeout = setTimeout(() => {
        this.#pending.delete(id);
        reject(new Error("The Bluetooth helper timed out."));
        child.kill();
      }, 30000);
      this.#pending.set(id, {resolve, reject, timeout});
      child.stdin.write(JSON.stringify({id, operation, args}) + "\n");
    });
  }

  close() {
    this.#child?.stdin.end();
  }
}

module.exports = LinuxBLE;
