// Serial shell of a running badge over Web Serial. The badge PIN goes to the
// badge with AUTH and nowhere else. Every AUTH with a wrong PIN uses up one of
// the few attempts, so each call of auth() sends exactly one.

const BAUD_RATE = 115200;
const QUIET_MS = 300;
const ACK_TIMEOUT_MS = 5000;
// Badge PIN rule (PinManager::BADGE_PIN_MIN/MAX, digits only).
const PIN_RE = /^[0-9]{4,8}$/;

export const PORT_BUSY =
  "Could not open the serial port. Another program or browser tab uses it. Close it and try again.";

export class ShellError extends Error {}

export function isValidPin(pin) {
  return PIN_RE.test(pin);
}

/**
 * Text for the user for an error line of the badge.
 * @param line The error line.
 * @param unsupported Text for a firmware that does not know the command.
 */
export function describeError(line, unsupported) {
  if (/Unknown (command|\w+ subcommand)/i.test(line)) return unsupported;
  if (/has no PIN/i.test(line)) return "This badge has no PIN yet. Leave the PIN field empty.";
  if (/Remote PIN entry blocked/i.test(line)) {
    return `${/Wrong PIN/i.test(line) ? "Wrong PIN. " : ""}No PIN attempts are left over USB. ` +
      "Unlock the badge with the PIN on its own keypad, then try again.";
  }
  const retries = line.match(/Wrong PIN\. (\d+) retries remaining/i);
  if (retries) {
    return `Wrong PIN. Attempts left: ${retries[1]}. Check the PIN before you try again.`;
  }
  if (/Wrong PIN/i.test(line)) return `Wrong PIN. The badge says: ${line}`;
  const wait = line.match(/PIN locked\. Wait (\d+) seconds/i);
  if (wait) return `The badge is locked after wrong PINs. Wait ${wait[1]} seconds, then try again.`;
  if (/blocked|locked|PIN data lost|Secure element error/i.test(line)) {
    return `The badge refuses PIN entry right now. The badge says: ${line}`;
  }
  if (/Not authenticated|Authentication required/i.test(line)) return "The badge did not accept the PIN.";
  if (/Not confirmed on the badge/i.test(line)) {
    return "The question on the badge was declined or not answered in time. Nothing was changed. Start again and press Y on the badge.";
  }
  if (/Badge busy/i.test(line)) {
    return "The badge shows a PIN entry or another question. Close it on the badge and try again.";
  }
  if (/msc_active|usb storage active/i.test(line)) {
    return "The badge storage is mounted as a USB drive. Eject it on the computer or the badge and try again.";
  }
  if (/no_space/i.test(line)) return "Not enough free space on the badge.";
  return `The badge reported an error: ${line}`;
}

/** Line-based access to the serial shell of a running badge. */
class BadgeShell {
  constructor(port, unsupported) {
    this.port = port;
    this.unsupported = unsupported;
    this.lost = false;
    this.lines = [];
    this.partial = "";
    this.waiter = null;
  }

  async open() {
    await this.port.open({ baudRate: BAUD_RATE });
    this.writer = this.port.writable.getWriter();
    this.reader = this.port.readable.getReader();
    this.pump = this.readLoop();
  }

  async close() {
    for (const step of [
      () => this.reader.cancel(),
      () => this.pump,
      () => this.reader.releaseLock(),
      () => this.writer.releaseLock(),
      () => this.port.close(),
    ]) {
      try {
        await step();
      } catch {
        // The port is already gone; the remaining steps still free it for the next open().
      }
    }
  }

  async readLoop() {
    const decoder = new TextDecoder();
    try {
      for (;;) {
        const { value, done } = await this.reader.read();
        if (done) break;
        this.partial += decoder.decode(value, { stream: true });
        const parts = this.partial.split(/\r?\n|\r/);
        this.partial = parts.pop();
        for (const raw of parts) {
          const line = raw.replace(/^(>\s*)+/, "").trim();
          if (line) this.lines.push(line);
        }
        this.wake();
      }
    } catch {
      // A lost port ends the loop.
    }
    this.lost = true;
    this.wake();
  }

  wake() {
    if (this.waiter) { this.waiter(); this.waiter = null; }
  }

  async nextLine(deadline) {
    while (this.lines.length === 0) {
      if (this.lost) throw new ShellError("The connection to the badge was lost. Check the USB cable and try again.");
      const left = deadline - Date.now();
      if (left <= 0) return null;
      await new Promise((resolve) => {
        const timer = setTimeout(resolve, left);
        this.waiter = () => { clearTimeout(timer); resolve(); };
      });
    }
    return this.lines.shift();
  }

  async drain() {
    while (await this.nextLine(Date.now() + QUIET_MS) !== null) { /* discard */ }
  }

  async write(bytes) {
    await this.writer.write(bytes);
  }

  /**
   * Sends one command line and returns the first reply line `isOk` accepts.
   * An error line of the badge throws a ShellError with its description.
   */
  async command(line, isOk, timeoutMs = ACK_TIMEOUT_MS) {
    this.lines = [];
    await this.write(new TextEncoder().encode(line + "\n"));
    return this.reply(isOk, timeoutMs);
  }

  /**
   * Opens a session with one AUTH.
   * @param pin The badge PIN; empty for a badge without a PIN.
   */
  async auth(pin) {
    // A build without secure serial has no AUTH command and needs none.
    // A bare AUTH answers with its usage once the badge has a PIN.
    await this.command(pin ? `AUTH ${pin}` : "AUTH", (l) => {
      if (/^Usage/i.test(l)) throw new ShellError("This badge has a PIN. Enter it.");
      return startsWithOk(l) || /Unknown command/i.test(l);
    });
  }

  /** Whether the port goes away within `timeoutMs`. */
  async waitLost(timeoutMs) {
    let timer;
    const timeout = new Promise((resolve) => { timer = setTimeout(resolve, timeoutMs); });
    await Promise.race([this.pump, timeout]);
    clearTimeout(timer);
    return this.lost;
  }

  async reply(isOk, timeoutMs) {
    const deadline = Date.now() + timeoutMs;
    for (;;) {
      const line = await this.nextLine(deadline);
      if (line === null) {
        throw new ShellError(
          "No answer from the badge. Check that it runs CDC Badge OS (press RESET after flashing, " +
          "bootloader mode does not work), that you picked the badge's port, and that no other " +
          "program or tab uses the port.");
      }
      if (isOk(line)) return line;
      if (/^ERR/i.test(line)) throw new ShellError(describeError(line, this.unsupported));
    }
  }
}

export const startsWithOk = (line) => /^OK\b/i.test(line);

/**
 * Runs `task` with the open shell of the badge behind `port` and closes the
 * port afterwards.
 * @param port A SerialPort (not open).
 * @param unsupported Text for a firmware that does not know a command of `task`.
 * @param task Called with the BadgeShell.
 */
export async function withShell(port, unsupported, task) {
  const shell = new BadgeShell(port, unsupported);
  try {
    await shell.open();
  } catch {
    throw new ShellError(PORT_BUSY);
  }
  try {
    await shell.drain();
    return await task(shell);
  } finally {
    await shell.close();
  }
}
