// Dialogue of the web flasher with the serial shell of the badge.
// Run:  node --test tools/tests/web_flasher/web_flasher.test.mjs

import assert from "node:assert/strict";
import { existsSync, readFileSync } from "node:fs";
import { test } from "node:test";
import { crc32, installLanguages } from "../../../web-flasher/lang-install.js";
import { leaveBootloader } from "../../../web-flasher/rom-reset.js";
import { enterBootloader, grantedPort, isBootloaderPort, losesFiles, requestBadgePort } from "../../../web-flasher/bootloader.js";
import { FakeBadge } from "./fake_badge.mjs";

const FLASHER = new URL("../../../web-flasher/", import.meta.url);

function start(badge, pin, goOn = true) {
  const seen = { versions: [], questions: 0 };
  const done = enterBootloader(badge, {
    onVersion: async (v) => { seen.versions.push(v); return goOn ? pin : null; },
    onQuestion: () => { seen.questions++; },
  });
  return { done, seen };
}

const authCount = (badge) => badge.received.filter((l) => l.startsWith("AUTH")).length;

test("asks on the badge and ends when the port is gone", async () => {
  const badge = new FakeBadge({ version: "0.9.4" });
  const { done, seen } = start(badge, "1234");
  assert.equal(await done, true);
  assert.deepEqual(badge.received, ["VERSION", "AUTH 1234", "BOOTLOADER"]);
  assert.deepEqual(seen, { versions: ["0.9.4"], questions: 1 });
  assert.equal(badge.isOpen, false);
});

test("a firmware that restarts without a question works", async () => {
  const { done, seen } = start(new FakeBadge({ question: "none" }), "1234");
  assert.equal(await done, true);
  assert.equal(seen.questions, 0);
});

test("stopping after the version sends no PIN", async () => {
  const badge = new FakeBadge();
  assert.equal(await start(badge, "1234", false).done, false);
  assert.deepEqual(badge.received, ["VERSION"]);
  assert.equal(badge.isOpen, false);
});

test("a badge without a PIN takes a bare AUTH", async () => {
  const badge = new FakeBadge({ pin: "" });
  assert.equal(await start(badge, "").done, true);
  assert.equal(badge.received[1], "AUTH");
});

for (const [name, options, pin, message] of [
  ["wrong PIN", {}, "9999", /Wrong PIN\. Attempts left: 2\./],
  ["last wrong PIN", { retries: 1 }, "9999", /Wrong PIN\. No PIN attempts are left over USB\./],
  ["USB PIN entry blocked", { retries: 0 }, "1234", /^Error: No PIN attempts are left over USB\./],
  ["PIN missing", {}, "", /has a PIN/],
  ["PIN on a badge without one", { pin: "" }, "1234", /no PIN yet/],
  ["too old firmware", { question: "unknown" }, "1234", /too old/],
  ["question declined", { question: "no" }, "1234", /declined or not answered/],
  ["badge busy", { question: "busy" }, "1234", /another question/],
  ["cable pulled during the question", { question: "unplug" }, "1234", /connection to the badge was lost/],
]) {
  test(`${name}: plain text, one AUTH, port closed`, async () => {
    const badge = new FakeBadge(options);
    await assert.rejects(start(badge, pin).done, message);
    assert.equal(authCount(badge), 1);
    assert.equal(badge.isOpen, false);
  });
}

test("a locked badge gets no AUTH", async () => {
  const badge = new FakeBadge({ locked: true });
  await assert.rejects(start(badge, "1234").done, /Wait 42 seconds/);
  assert.equal(authCount(badge), 0);
});

test("a used port is named as such", async () => {
  const badge = new FakeBadge();
  badge.busy = true;
  await assert.rejects(start(badge, "1234").done, /Another program or browser tab/);
});

test("a malformed PIN never reaches the badge", async () => {
  const badge = new FakeBadge();
  await assert.rejects(start(badge, "12\nPIN").done, /4 to 8 digits/);
  assert.deepEqual(badge.received, ["VERSION"]);
});

test("versions before 0.9.5 and unknown ones lose the files", () => {
  for (const v of ["0.9.4", "0.8.12", "0.9.4-dev", null, "dev"]) assert.equal(losesFiles(v), true, `${v}`);
  for (const v of ["0.9.5", "0.9.10", "0.10.0", "1.0.0"]) assert.equal(losesFiles(v), false, v);
});

test("only a single allowed bootloader port is used without asking", async () => {
  const port = (usbProductId, connected = true) => ({ connected, getInfo: () => ({ usbVendorId: 0x303a, usbProductId }) });
  for (const id of [0x0009, 0x1001]) assert.ok(isBootloaderPort(port(id)));
  assert.ok(!isBootloaderPort(port(0xbade)));
  const rom = port(0x0009);
  let ports = [port(0xbade), port(0x1001, false), rom];
  Object.defineProperty(globalThis, "navigator", { configurable: true, value: { serial: { getPorts: async () => ports } } });
  assert.equal(await grantedPort(isBootloaderPort), rom);
  ports = [rom, port(0x1001)];
  assert.equal(await grantedPort(isBootloaderPort), null);
});

test("the port list shows Espressif devices and badges only", async () => {
  let options;
  Object.defineProperty(globalThis, "navigator", { configurable: true, value: { serial: { requestPort: async (o) => { options = o; } } } });
  await requestBadgePort();
  assert.deepEqual(options.filters.filter((f) => !f.usbProductId), [{ usbVendorId: 0x303a }]);
  assert.equal(options.filters.length, 3);
});

test("languages are written over the same shell", async () => {
  const badge = new FakeBadge();
  const data = new TextEncoder().encode("{}\n");
  const replies = { CD: "/", MKDIR: "OK", RECEIVE: "READY" };
  const run = badge.run.bind(badge);
  badge.run = (line) => {
    const [cmd, sub] = line.split(" ");
    if (line === "{}") return badge.say("OK");
    if (cmd !== "VFAT" && cmd !== "LANG") return run(line);
    badge.received.push(line);
    return badge.say(cmd === "LANG" ? "OK deferred" : replies[sub]);
  };
  assert.deepEqual(await installLanguages(badge, "1234", [{ code: "fr", data, kbd: null }]), { deferred: true });
  assert.ok(badge.received.includes(
    `VFAT RECEIVE system/i18n/lang_fr.json 3 ${crc32(data).toString(16).padStart(8, "0")}`));
  assert.equal(authCount(badge), 1);
});

test("the page finds its files and elements", () => {
  const html = readFileSync(new URL("index.html", FLASHER), "utf8");
  const script = readFileSync(new URL("page.js", FLASHER), "utf8");
  const files = [...(html + script).matchAll(/"(?:\.\/)?(vendor\/[^"]+|[\w-]+\.(?:js|css))"/g)].map((m) => m[1]);
  assert.equal(files.length, 8);
  for (const [, id] of script.matchAll(/\$\("([\w-]+)"\)/g)) assert.ok(html.includes(`id="${id}"`), id);
  for (const f of files) assert.ok(existsSync(new URL(f, FLASHER)), f);
});

/** Plays the ROM of a chip: answers SYNC, SECURITY_INFO and WRITE_REG. */
class FakeRom {
  constructor(chipId) { this.chipId = chipId; this.writes = []; }

  async open() {
    this.readable = new ReadableStream({ start: (c) => { this.out = c; } });
    this.writable = new WritableStream({ write: (bytes) => this.run([...bytes].slice(1, -1)) });
  }

  async close() { this.closed = true; }

  run(escaped) {
    const raw = [];
    for (let i = 0; i < escaped.length; i++) raw.push(escaped[i] === 0xdb ? (escaped[++i] === 0xdc ? 0xc0 : 0xdb) : escaped[i]);
    const op = raw[1];
    let data = [0, 0, 0, 0];
    if (op === 0x14) data = [...new Array(12).fill(0), this.chipId, ...new Array(11).fill(0)];
    if (op === 0x09) {
      const words = new Uint32Array(new Uint8Array(raw.slice(8)).buffer);
      this.writes.push([...words].slice(0, 3));
    }
    this.out.enqueue(new Uint8Array([0xc0, 1, op, data.length, 0, 0, 0, 0, 0, ...data, 0xc0]));
  }
}

test("leaving the bootloader clears the flag first and starts the watchdog last", async () => {
  const rom = new FakeRom(9);
  await leaveBootloader(rom);
  assert.deepEqual(rom.writes.map(([a, v, m]) => [a, v, m].map((n) => n.toString(16))), [
    ["6000812c", "0", "1"], ["600080b0", "50d83aa1", "ffffffff"],
    ["6000809c", "7d0", "ffffffff"], ["60008098", "d0000102", "ffffffff"]]);
  assert.ok(rom.closed);
});

test("another chip stays untouched", async () => {
  const rom = new FakeRom(5);
  await assert.rejects(leaveBootloader(rom), /no CDC Badge/);
  assert.deepEqual(rom.writes, []);
  assert.ok(rom.closed);
});
