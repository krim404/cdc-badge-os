// Installs UI language files and their keyboard maps on a running badge over
// Web Serial, with the serial shell commands of `tools/upload.py --lang-overlay`.
// The only lines sent are AUTH, VFAT CD /, VFAT MKDIR system,
// VFAT MKDIR system/i18n, VFAT RECEIVE system/i18n/lang_<code>.json and
// system/i18n/kbd_<code>.json <size> <crc32> each followed by the file bytes,
// and LANG RELOAD. Nothing else on the badge is read or changed.

import { isValidPin, ShellError, startsWithOk, withShell } from "./badge-shell.js";

const CHUNK_BYTES = 256;
// The badge ends an upload after 15 s without a byte (ICommandRegistry::BYTE_MODE_IDLE_LIMIT_MS).
const END_TIMEOUT_MS = 20000;
// Language code rule (isValidLanguageCode in components/cdc_ui/src/I18n.cpp).
const CODE_RE = /^[a-z]{2,8}$/;
const I18N_DIR = "system/i18n";
const UNSUPPORTED =
  "The firmware on this badge cannot install languages over USB. Install the current firmware first.";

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
  return withShell(port, UNSUPPORTED, async (shell) => {
    await shell.auth(pin);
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
  });
}
