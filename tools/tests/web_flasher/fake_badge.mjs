// SerialPort stand-in that plays the serial shell of a running badge.

/**
 * @param version Reply to VERSION, null for a firmware that refuses the command.
 * @param pin PIN of the badge, "" for a badge without one.
 * @param retries Wrong PINs left.
 * @param question Outcome of the question on the badge: "yes", "no", "busy",
 *   "none" (restarts without asking), "unknown" (no BOOTLOADER command),
 *   "stuck" (does not restart) or "unplug".
 * @param locked Whether the keypad PIN is locked.
 * @param answerMs Time until the question is answered.
 */
export class FakeBadge {
  constructor({ version = "0.9.5", pin = "1234", retries = 3, question = "yes", locked = false, answerMs = 0 } = {}) {
    Object.assign(this, { version, pin, retries, question, locked, answerMs });
    this.received = [];
    this.connected = true;
    this.isOpen = false;
    this.loggedIn = false;
  }

  getInfo() { return { usbVendorId: 0x303a, usbProductId: 0xbade }; }

  async open() {
    if (this.isOpen || this.busy) throw new Error("Failed to open serial port.");
    this.isOpen = true;
    this.readable = new ReadableStream({ start: (c) => { this.out = c; } });
    let line = "";
    this.writable = new WritableStream({
      write: (bytes) => {
        line += new TextDecoder().decode(bytes);
        const parts = line.split("\n");
        line = parts.pop();
        for (const l of parts) this.run(l);
      },
    });
  }

  async close() {
    this.isOpen = false;
    this.loggedIn = false;
  }

  say(...lines) {
    for (const l of lines) this.out.enqueue(new TextEncoder().encode(`${l}\r\n`));
  }

  unplug() {
    this.connected = false;
    this.out.error(new Error("The device has been lost."));
  }

  run(line) {
    this.received.push(line);
    this.say(`> ${line}`);
    const [cmd, arg = ""] = line.split(" ");
    if (this.locked) return this.say("ERROR: PIN locked. Wait 42 seconds.");
    if (cmd === "VERSION") {
      return this.version
        ? this.say(`Firmware: ${this.version}`, "API level: 1.0", "Last lockdown: none")
        : this.say("ERROR: Unknown command 'VERSION'", "Type 'HELP' for available commands.");
    }
    if (cmd === "AUTH") return this.auth(arg);
    if (cmd === "BOOTLOADER") return this.bootloader();
    return this.say(`ERROR: Unknown command '${cmd}'`);
  }

  auth(arg) {
    const blocked = "Remote PIN entry blocked. Enter the PIN on the badge keypad to allow it again.";
    if (this.retries === 0) return this.say(`ERROR: ${blocked}`);
    if (!this.pin) {
      if (arg) return this.say("ERROR: This badge has no PIN. Send AUTH without a PIN over USB.");
      this.loggedIn = true;
      return this.say("OK: Authenticated (badge has no PIN)");
    }
    if (!arg) return this.say("Usage: AUTH <pin>", `Retries: ${this.retries}`);
    if (arg === this.pin) {
      this.loggedIn = true;
      return this.say("OK: Authenticated");
    }
    this.retries--;
    return this.say(this.retries ? `ERROR: Wrong PIN. ${this.retries} retries remaining.` : `ERROR: Wrong PIN. ${blocked}`);
  }

  bootloader() {
    if (this.question === "unknown") return this.say("ERROR: Unknown command 'BOOTLOADER'");
    if (!this.loggedIn) return this.say("ERROR: Not authenticated. Use AUTH <pin> to login.");
    if (this.question === "busy") return this.say("ERROR: Badge busy, close the PIN entry or prompt it shows first");
    if (this.question !== "none") this.say("Confirm on the badge: press Y within 30 s");
    setTimeout(() => {
      if (this.question === "no") return this.say("ERROR: Not confirmed on the badge");
      if (this.question === "unplug") return this.unplug();
      this.say("Rebooting into download mode...");
      if (this.question !== "stuck") setTimeout(() => this.unplug(), 10);
    }, this.answerMs);
  }
}
