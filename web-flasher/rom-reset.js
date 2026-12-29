// Restarts an ESP32-S3 out of its bootloader (ROM download mode) over Web
// Serial, for a badge whose RESET key is out of reach. Speaks the ROM's serial
// protocol and writes volatile RTC registers only.

import { PORT_BUSY, ShellError } from "./badge-shell.js";

const BAUD_RATE = 115200;
const REPLY_TIMEOUT_MS = 500;
const SYNC_TRIES = 8;
const CHIP_ID_ESP32S3 = 9;

const OP_SYNC = 0x08;
const OP_WRITE_REG = 0x09;
const OP_SECURITY_INFO = 0x14;
const SYNC_DATA = [0x07, 0x07, 0x12, 0x20, ...new Array(32).fill(0x55)];

const RTC_CNTL_WDTCONFIG0 = 0x60008098;
const RTC_CNTL_WDTCONFIG1 = 0x6000809c;
const RTC_CNTL_WDTWPROTECT = 0x600080b0;
const RTC_CNTL_OPTION1 = 0x6000812c;
const FORCE_DOWNLOAD_BOOT = 1;
const WDT_KEY = 0x50d83aa1;
const WDT_TICKS = 2000;
// Watchdog on, stage 0 resets the whole chip including the RTC.
const WDT_RESET_CHIP = 0xd0000102;
const WRITE_ALL_BITS = 0xffffffff;

const END = 0xc0;
const ESC = 0xdb;
const ESC_END = 0xdc;
const ESC_ESC = 0xdd;

const u32 = (...values) => [...new Uint8Array(new Uint32Array(values).buffer)];

function packet(op, data) {
  const body = [0x00, op, data.length & 0xff, data.length >> 8, 0, 0, 0, 0, ...data];
  const escaped = body.flatMap((b) => (b === END ? [ESC, ESC_END] : b === ESC ? [ESC, ESC_ESC] : [b]));
  return new Uint8Array([END, ...escaped, END]);
}

class Rom {
  constructor(port) {
    this.reader = port.readable.getReader();
    this.writer = port.writable.getWriter();
    this.frame = null;
    this.replies = [];
    this.wake = () => {};
    this.pump = this.readLoop();
  }

  async readLoop() {
    try {
      for (;;) {
        const { value, done } = await this.reader.read();
        if (done) return;
        value.forEach((b) => this.take(b));
        this.wake();
      }
    } catch { /* The chip restarts and its port goes away. */ }
  }

  take(byte) {
    if (byte === END) {
      if (this.frame?.length) this.replies.push(this.frame);
      this.frame = [];
      this.escaped = false;
    } else if (this.escaped) {
      this.frame.push(byte === ESC_END ? END : ESC);
      this.escaped = false;
    } else if (byte === ESC) {
      this.escaped = true;
    } else {
      this.frame?.push(byte);
    }
  }

  /** Data of the reply to `op`, or null when none came in time. */
  async command(op, data) {
    this.replies = [];
    await this.writer.write(packet(op, data));
    const end = Date.now() + REPLY_TIMEOUT_MS;
    for (;;) {
      const reply = this.replies.find((r) => r[0] === 0x01 && r[1] === op);
      if (reply) return reply.slice(8);
      const left = end - Date.now();
      if (left <= 0) return null;
      await new Promise((resolve) => {
        const timer = setTimeout(resolve, left);
        this.wake = () => { clearTimeout(timer); resolve(); };
      });
    }
  }

  writeReg(address, value, mask = WRITE_ALL_BITS) {
    return this.command(OP_WRITE_REG, u32(address, value, mask, 0));
  }

  async release() {
    await this.reader.cancel().catch(() => {});
    await this.pump;
    this.reader.releaseLock();
    this.writer.releaseLock();
  }
}

/**
 * Starts the installed firmware of the chip behind `port`.
 * @param port A SerialPort (not open) of a chip in its bootloader.
 */
export async function leaveBootloader(port) {
  try {
    await port.open({ baudRate: BAUD_RATE });
  } catch {
    throw new ShellError(PORT_BUSY);
  }
  const rom = new Rom(port);
  try {
    let synced = null;
    for (let i = 0; i < SYNC_TRIES && !synced; i++) synced = await rom.command(OP_SYNC, SYNC_DATA);
    if (!synced) throw new ShellError("The device does not answer like a badge in bootloader mode.");
    const info = await rom.command(OP_SECURITY_INFO, []);
    if (info?.[12] !== CHIP_ID_ESP32S3) throw new ShellError("This device is no CDC Badge. Nothing was changed.");
    // Without this the chip starts its bootloader again.
    await rom.writeReg(RTC_CNTL_OPTION1, 0, FORCE_DOWNLOAD_BOOT);
    await rom.writeReg(RTC_CNTL_WDTWPROTECT, WDT_KEY);
    await rom.writeReg(RTC_CNTL_WDTCONFIG1, WDT_TICKS);
    await rom.writeReg(RTC_CNTL_WDTCONFIG0, WDT_RESET_CHIP);
  } finally {
    await rom.release().catch(() => {});
    await port.close().catch(() => {});
  }
}
