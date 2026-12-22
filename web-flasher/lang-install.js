// Installs UI language files and their keyboard maps on a running badge over
// Web Serial, with the serial shell commands of `tools/upload.py --lang-overlay`.
// The only lines sent are AUTH, VFAT CD /, VFAT MKDIR system,
// VFAT MKDIR system/i18n, VFAT RECEIVE system/i18n/lang_<code>.json and
// system/i18n/kbd_<code>.json <size> <crc32> each followed by the file bytes,
// and LANG RELOAD. Nothing else on the badge is read or changed.

const BAUD_RATE = 115200;
const CHUNK_BYTES = 256;
const QUIET_MS = 300;
const ACK_TIMEOUT_MS = 5000;
// The badge ends an upload after 15 s without a byte (ICommandRegistry::BYTE_MODE_IDLE_LIMIT_MS).
const END_TIMEOUT_MS = 20000;
// Badge PIN rule (PinManager::BADGE_PIN_MIN/MAX, digits only).
const PIN_RE = /^[0-9]{4,8}$/;
// Language code rule (isValidLanguageCode in components/cdc_ui/src/I18n.cpp).
const CODE_RE = /^[a-z]{2,8}$/;
const I18N_DIR = "system/i18n";

export class ShellError extends Error {}

export function isValidPin(pin) {
  return PIN_RE.test(pin);
}

export function isValidCode(code) {
  return CODE_RE.test(code);
}

const CRC_TABLE = Array.from({ length: 256 }, (_, n) => {
  let c = n;
  for (let k = 0; k < 8; k++) c = c & 1 ? 0xedb88320 ^ (c >>> 1) : c >>> 1;
  return c >>> 0;
});

/** CRC-32 (IEEE 802.3) of a Uint8Array, as the badge checks it. */
export function crc32(bytes) {
  let c = 0xffffffff;
  for (const b of bytes) c = CRC_TABLE[(c ^ b) & 0xff] ^ (c >>> 8);
  return (c ^ 0xffffffff) >>> 0;
}

/** Lowercase hex of a byte array. */
function hex(bytes) {
  return Array.from(bytes, (b) => b.toString(16).padStart(2, "0")).join("");
}

/**
 * Downloads `url` and checks it against its catalog entry before anything
 * reaches the badge.
 * @param url File URL of languages.json.
 * @param size Expected size in bytes.
 * @param sha256 Expected SHA-256, lowercase hex.
 * @returns {Promise<Uint8Array>} The file bytes.
 */
export async function downloadVerified(url, size, sha256) {
  const resp = await fetch(url);
  if (!resp.ok) throw new ShellError(`Could not download ${url}.`);
  const data = new Uint8Array(await resp.arrayBuffer());
  if (data.length !== size) {
    throw new ShellError(`${url} has ${data.length} bytes, the language list says ${size}. Nothing was written.`);
  }
  const digest = hex(new Uint8Array(await crypto.subtle.digest("SHA-256", data)));
  if (digest !== sha256) throw new ShellError(`${url} does not match its checksum. Nothing was written.`);
  return data;
}

/** Text for the user for an error line of the badge. */
export function describeError(line) {
  if (/Unknown (command|\w+ subcommand)/i.test(line)) {
    return "The firmware on this badge cannot install languages over USB. Install the current firmware first.";
  }
  if (/has no PIN/i.test(line)) return "This badge has no PIN yet. Leave the PIN field empty.";
  if (/Wrong PIN/i.test(line)) return `Wrong PIN. The badge says: ${line}`;
  if (/blocked|locked|PIN data lost|Secure element error/i.test(line)) {
    return `The badge refuses PIN entry right now. The badge says: ${line}`;
  }
  if (/Not authenticated|Authentication required/i.test(line)) return "The badge did not accept the PIN.";
  if (/msc_active|usb storage active/i.test(line)) {
    return "The badge storage is mounted as a USB drive. Eject it on the computer or the badge and try again.";
  }
  if (/no_space/i.test(line)) return "Not enough free space on the badge.";
  return `The badge reported an error: ${line}`;
}

/** Line-based access to the serial shell of a running badge. */
class BadgeShell {
  constructor(port) {
    this.port = port;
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
    try {
      await this.reader.cancel();
      await this.pump;
      this.reader.releaseLock();
      this.writer.releaseLock();
      await this.port.close();
    } catch {
      // The port is already gone.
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
      // A lost port ends the loop; waiting replies run into their timeout.
    }
  }

  wake() {
    if (this.waiter) { this.waiter(); this.waiter = null; }
  }

  async nextLine(deadline) {
    while (this.lines.length === 0) {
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
      if (/^ERR/i.test(line)) throw new ShellError(describeError(line));
    }
  }
}

const startsWithOk = (line) => /^OK\b/i.test(line);

/**
 * The files to write for the languages `files`: each language file and,
 * when given, its keyboard map, as [{path, data}] below system/i18n/.
 */
export function languageUploads(files) {
  return files.flatMap((f) => [
    { path: `${I18N_DIR}/lang_${f.code}.json`, data: f.data },
    ...(f.kbd ? [{ path: `${I18N_DIR}/kbd_${f.code}.json`, data: f.kbd }] : []),
  ]);
}

/**
 * Writes the language files and keyboard maps to system/i18n/ on the badge
 * behind `port` and reloads the languages.
 * @param port A SerialPort (not open).
 * @param pin The badge PIN, used for AUTH only; empty for a badge without a PIN.
 * @param files [{code, data: Uint8Array, kbd: Uint8Array or null}] to install.
 * @param onProgress Called with the fraction of bytes sent.
 * @returns {Promise<{deferred: boolean}>} deferred: the badge applies the
 *   languages once its open confirmation closes.
 */
export async function installLanguages(port, pin, files, onProgress = () => {}) {
  if (pin && !isValidPin(pin)) throw new ShellError("The badge PIN has 4 to 8 digits.");
  for (const f of files) {
    if (!isValidCode(f.code)) throw new ShellError(`Invalid language code: ${f.code}`);
  }
  const uploads = languageUploads(files);
  for (const u of uploads) {
    if (!u.data.length) throw new ShellError(`Empty file: ${u.path}`);
  }
  const shell = new BadgeShell(port);
  try {
    await shell.open();
  } catch (e) {
    throw new ShellError(`Could not open the serial port (${e.message}). Close other programs or tabs that use it.`);
  }
  try {
    await shell.drain();
    // A build without secure serial has no AUTH command and needs none.
    // A bare AUTH answers with its usage once the badge has a PIN.
    await shell.command(pin ? `AUTH ${pin}` : "AUTH", (l) => {
      if (/^Usage/i.test(l)) throw new ShellError("This badge has a PIN. Enter it.");
      return startsWithOk(l) || /Unknown command/i.test(l);
    });
    await shell.command("VFAT CD /", (l) => l.startsWith("/"));
    for (const dir of ["system", I18N_DIR]) {
      await shell.command(`VFAT MKDIR ${dir}`, (l) => startsWithOk(l) || /already exists/i.test(l));
    }
    const total = uploads.reduce((n, u) => n + u.data.length, 0);
    let sent = 0;
    for (const u of uploads) {
      const crc = crc32(u.data).toString(16).padStart(8, "0");
      await shell.command(`VFAT RECEIVE ${u.path} ${u.data.length} ${crc}`, (l) => l.startsWith("READY"));
      for (let i = 0; i < u.data.length; i += CHUNK_BYTES) {
        const chunk = u.data.subarray(i, i + CHUNK_BYTES);
        await shell.write(chunk);
        sent += chunk.length;
        onProgress(sent / total);
      }
      await shell.reply(startsWithOk, END_TIMEOUT_MS);
    }
    const reload = await shell.command("LANG RELOAD", startsWithOk);
    return { deferred: /deferred/i.test(reload) };
  } finally {
    await shell.close();
  }
}
