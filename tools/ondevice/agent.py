#!/usr/bin/env python3
"""Agent debug client for a badge running the cdc_badge_agent firmware.

Drives the badge over USB CDC through the DBG serial command: reads the screen
as a bitmap, reads the structured view description, presses keys, plays key
sequences with badge-side timing, types text into a T9 entry, returns to the
unlocked main menu and waits until the UI has settled. Reads reset, crash,
log, task, heap, timing, charger, BLE, secure element, USB and plugin state,
reports main loop stalls, runs a bounded light sleep followed by a reboot and
reconnects when the port vanishes. Usable as a command line tool and as a
module. The charger is only read.

Usage:
    python tools/ondevice/agent.py screenshot -o screen.png --scale 3
    python tools/ondevice/agent.py press 8 8 Y -o after.png
    python tools/ondevice/agent.py snap out/step1
    python tools/ondevice/agent.py view
    python tools/ondevice/agent.py state
    python tools/ondevice/agent.py selftest
    python tools/ondevice/agent.py unlock
    python tools/ondevice/agent.py version
    python tools/ondevice/agent.py setup-pin
    python tools/ondevice/agent.py bootfail PANIC
    python tools/ondevice/agent.py watch -o live.png --scale 3
    python tools/ondevice/agent.py record out/run1 8 8 Y
    python tools/ondevice/agent.py keys 4 4 3 3 ~2300 3
    python tools/ondevice/agent.py type "Hello 42"
    python tools/ondevice/agent.py home [--no-unlock]
    python tools/ondevice/agent.py spans
    python tools/ondevice/agent.py ble
    python tools/ondevice/agent.py se [--first 0 --count 32 | --all]
    python tools/ondevice/agent.py usb
    python tools/ondevice/agent.py plugins
    python tools/ondevice/agent.py events
    python tools/ondevice/agent.py crash --elf .pio/build/cdc_badge_agent/firmware.elf
    python tools/ondevice/agent.py log -n 10
    python tools/ondevice/agent.py charger [--fault] [--watch 10] [--hold 60]
    python tools/ondevice/agent.py sleep 60 [--no-reboot] [--force]
    python tools/ondevice/agent.py tasks
    python tools/ondevice/agent.py mem
    python tools/ondevice/agent.py reboot

Module:
    from ondevice.agent import Agent
    with Agent() as badge:
        badge.press("8")
        badge.wait_settled()
        print(badge.view()["top"])

The PIN is read from $BADGE_PIN, else asked for interactively. It is used for
AUTH and, in unlock and selftest, typed on the keypad to unlock; setup-pin types
it as the first PIN of a badge without one. AUTH is sent only to a device that
answered VERSION like a badge, and only when the shell rejects DBG: a badge
without a PIN serves DBG without AUTH.

Key specification: "0".."9", "Y", "N"; long press "5:L"; explicit hold in ms
"5:1500" (50 to 10000); chord "N+Y" (rescue chord: back to the lock screen).
A key sequence (keys) is key specifications and waits "~<ms>" (1 to 10000).

While a request waits for its reply, a main_stall event line from the badge
(main loop without a pass for 3 s) is printed to stderr and kept in
Agent.notices.

Required: pyserial (`pip install pyserial`). Images are written with the
standard library only.
"""

import argparse
import base64
import getpass
import json
import os
import shutil
import struct
import subprocess
import sys
import time
import zlib
from dataclasses import dataclass
from typing import Callable, List, Optional

sys.path.insert(0, os.path.dirname(os.path.dirname(os.path.abspath(__file__))))

from ondevice.link import BadgeSerial, parse_version              # noqa: E402

REPLY_PREFIX = '{"dbg":'
# Last field of every reply line: CRC32 of the text before it, 8 hex digits.
CRC_FIELD = ',"crc":"'
CRC_HEX_DIGITS = 8
REPLY_END = '"}'
# Shell lines that reject a command of a session that is not logged in.
AUTH_REJECTIONS = ("Not authenticated", "Authentication required")
# Field of the "Profile:" line of the VERSION reply that marks a badge.
VERSION_PROFILE_MARK = "secure_serial="
# Line of the VERSION reply after the profile and the data level.
VERSION_LAST_NEEDED = "Data level:"
# Length limits of the badge PIN (PinManager::BADGE_PIN_MIN/MAX).
BADGE_PIN_MIN = 4
BADGE_PIN_MAX = 8
IDENTIFY_TIMEOUT_S = 3.0
# Fast charge current limit in mA that the firmware holds in the charger.
FIRMWARE_ICHG_MA = 1024
# Characters per key of the T9 entry, a copy of t9_chars[] in
# components/cdc_views/src/T9InputView.cpp (tools/tests/test_agent.py compares).
T9_KEYS = (
    " 0",
    ".@?!,;:'\"()-_#$%&*+=/\\<>[]{}|^~`1¢£¥¿¡«»½¼±°²µ÷",
    "abcABC2äáâàåæÄÅÆçÇ",
    "defDEF3éèêëÉ",
    "ghiGHI4íìîï",
    "jklJKL5",
    "mnoMNO6óòôöÖñÑ",
    "pqrsPQRS7ß",
    "tuvTUV8üÜúùû",
    "wxyzWXYZ9ÿ",
)
# Multi-tap commit timeout of the T9 entry (T9InputView::TIMEOUT_MS) and the
# wait before a character on the same key as the previous one.
T9_COMMIT_MS = 2000
T9_COMMIT_WAIT_MS = T9_COMMIT_MS + 300
T9_VIEWS = ("T9InputView", "PasswordT9View")
DIGITS = "0123456789"
# Limits of one DBG KEYS request: steps (kMaxKeySteps) and characters, so the
# request line stays within the 255 characters of a shell line.
KEYS_MAX_STEPS = 64
KEYS_MAX_CHARS = 200
# Time one key step of a sequence takes at most: hold, gap and scan.
KEYS_STEP_S = 0.3
# R-Memory slots of the secure element and the most DBG SE reads per request.
SE_RMEM_SLOTS = 512
SE_SLOTS_PER_REQUEST = 32
# Lock bits of a MAIN_STALL ring event.
STALL_HOLDERS = ((1, "viewstack"), (2, "plugin_call"), (4, "panel"))
# Delay between two frames of the animation written by record.
APNG_DELAY_MS = 500
REPLY_TIMEOUT_S = 5.0
SETTLE_TIMEOUT_S = 10.0
SETTLE_POLL_S = 0.05
SELFTEST_SETTLE_S = 5.0
# A feedback report waits for its burst window, an exclusive prompt and the
# reports before it, then shows for about 2.5 s; a key pressed meanwhile is lost.
FEEDBACK_TIMEOUT_S = 60.0
FEEDBACK_POLL_S = 0.3
FEEDBACK_PENDING = ("queued", "taken", "drawn", "refreshed")
# DBG KEY and KEYS answer "busy" without running while an injection still runs.
INJECT_REQUESTS = ("KEY", "KEYS")
KEY_BUSY_RETRIES = 5
KEY_BUSY_BACKOFF_S = 0.2
# A plugin canvas redraws after the plugin processed a key, which can be
# seconds after DBG SYNC first reports settled.
CANVAS_VIEW = "CanvasView"
CANVAS_QUIET_S = 3.0
CANVAS_QUIET_TIMEOUT_S = 15.0
REQUIRED_CAPS = ("screen", "view", "key", "sync", "state")
PNG_SIGNATURE = b"\x89PNG\r\n\x1a\n"
RECONNECT_TIMEOUT_S = 30.0
RECONNECT_POLL_S = 0.5
SLEEP_POLL_S = 1.0
WATCH_POLL_S = 0.2
REPO_ROOT = os.path.dirname(os.path.dirname(os.path.dirname(os.path.abspath(__file__))))
DEFAULT_ELF = os.path.join(REPO_ROOT, ".pio", "build", "cdc_badge_agent", "firmware.elf")
ADDR2LINE = "xtensa-esp32s3-elf-addr2line"
# esp_reset_reason_t and esp_sleep_wakeup_cause_t values stored in ring events.
RESET_REASONS = ("UNKNOWN", "POWERON", "EXT", "SW", "PANIC", "INT_WDT", "TASK_WDT", "WDT",
                 "DEEPSLEEP", "BROWNOUT", "SDIO", "USB", "JTAG", "EFUSE", "PWR_GLITCH",
                 "CPU_LOCKUP")
WAKE_CAUSES = ("UNDEFINED", "ALL", "EXT0", "EXT1", "TIMER", "TOUCHPAD", "ULP", "GPIO", "UART")
CHARGER_PHASES = ("watch", "before_sleep", "after_wake")
ERROR_HINTS = {
    "no_frame": "no frame yet: the panel has not completed a refresh since boot",
    "not_lockscreen": "not on the lock screen: lock the badge first (press N+Y)",
    "charger_io": "charger register read failed (I2C)",
    "no_session": "the secure element has no active session",
    "input_not_limited": "the charger input current limit (iinlim_ma) is above the 500 mA "
                         "the firmware holds: its charger configuration is lost, report it; "
                         "--force is for a supervised bench test only",
}


class AgentError(RuntimeError):
    """The badge refused or cannot serve a request."""

    def __init__(self, message: str, code: Optional[str] = None):
        super().__init__(message)
        self.code = code


class ReplyError(AgentError):
    """A reply was missing or damaged in transit; the request may be repeated."""


class NotAuthenticated(AgentError):
    """The shell rejected the command before running it: no logged-in session."""


@dataclass
class Frame:
    """One screen image: row-major, 1 bit per pixel, MSB = left pixel, 1 = white."""
    width: int
    height: int
    stride: int
    data: bytes
    seq: int

    def pixel(self, x: int, y: int) -> int:
        """Return 1 for a white pixel, 0 for a black one."""
        return (self.data[y * self.stride + x // 8] >> (7 - x % 8)) & 1


def parse_reply(line: str) -> Optional[dict]:
    """Decode one console line; None if it is not a DBG reply line."""
    line = BadgeSerial._strip_prompt(line)
    if not line.startswith(REPLY_PREFIX):
        return None
    body, _, crc = line.rpartition(CRC_FIELD)
    try:
        intact = (crc[CRC_HEX_DIGITS:] == REPLY_END
                  and zlib.crc32(body.encode("utf-8")) == int(crc[:CRC_HEX_DIGITS], 16))
    except ValueError:
        intact = False
    if not intact:
        raise ReplyError("damaged reply line: checksum missing or wrong")
    try:
        reply = json.loads(line)
    except ValueError as exc:
        raise ReplyError(f"damaged reply line: {exc}") from None
    if not isinstance(reply, dict):
        raise ReplyError("damaged reply line: not an object")
    return reply


def decode_frame(reply: dict) -> Frame:
    """Build a Frame from a DBG SCREEN reply, verifying length and CRC32."""
    try:
        data = base64.b64decode(reply["data"], validate=True)
        width, height, stride = reply["w"], reply["h"], reply["stride"]
        if len(data) != reply["len"] or len(data) != stride * height or width > stride * 8:
            raise ReplyError("frame size mismatch")
        if zlib.crc32(data) != int(reply["crc32"], 16):
            raise ReplyError("frame CRC mismatch")
        return Frame(width, height, stride, data, reply["frame"])
    except (KeyError, TypeError, ValueError) as exc:
        raise ReplyError(f"damaged frame reply: {exc!r}") from None


def _name(names, value: int) -> str:
    return names[value] if 0 <= value < len(names) else str(value)


def decode_event(event: dict) -> dict:
    """Turn one raw DBG EVENTS entry into named fields.

    The charger fields of a CHARGER event are the ones the firmware decoded."""
    kind, a8, a, b = event["type"], event["a8"], event["a"], event["b"]
    out = {"t_ms": event["t"], "boot": event["boot"], "type": kind}
    if kind == "BOOT":
        out.update(reset=_name(RESET_REASONS, a8), prev_last_loop_ms=a, prev_loop_max_ms=b)
    elif kind == "SLEEP":
        out.update(requested=bool(a8), timer_s=a)
    elif kind == "WAKE":
        out.update(cause=_name(WAKE_CAUSES, a8), slept_ms=a)
    elif kind == "CHARGER":
        out.update(phase=_name(CHARGER_PHASES, a8), a=a, b=b, ichg_ma=event["ichg_ma"],
                   iinlim_ma=event["iinlim_ma"], en_ilim=event["en_ilim"])
    elif kind == "MAIN_STALL":
        out.update(stalled_ms=a, holders=[name for bit, name in STALL_HOLDERS if a8 & bit])
    elif kind == "MAIN_WATCHDOG":
        out.update(stalled_ms=a)
    else:
        out.update(a8=a8, a=a, b=b)
    return out


def events_since(reply: dict, total_before: int) -> List[dict]:
    """Return the raw events of a DBG EVENTS reply appended after `total_before`."""
    fresh = reply["total"] - total_before
    return reply["events"][-fresh:] if fresh > 0 else []


def resolve_addresses(addresses: List[int], elf: str,
                      addr2line: Optional[str] = None) -> Optional[List[str]]:
    """Resolve code addresses with addr2line; None if the tool or ELF is missing."""
    tool = addr2line or shutil.which(ADDR2LINE)
    if not tool:
        core = os.environ.get("PLATFORMIO_CORE_DIR", os.path.expanduser("~/.platformio"))
        tool = os.path.join(core, "packages", "toolchain-xtensa-esp32s3", "bin", ADDR2LINE)
    if not addresses or not os.path.exists(tool) or not os.path.exists(elf):
        return None
    result = subprocess.run([tool, "-pfiaC", "-e", elf] + [hex(a) for a in addresses],
                            capture_output=True, text=True, check=False)
    return result.stdout.splitlines() if result.returncode == 0 else None


def format_crash(crash: dict, symbols: Optional[List[str]] = None) -> str:
    """Render a DBG CRASH reply as text; `symbols` are addr2line lines for pc + bt."""
    dump = "none" if not crash["present"] else "valid" if crash["check"] == "ESP_OK" else "corrupt"
    lines = [f"reset: {crash['reset']} (boot {crash['boot']})",
             f"core dump: {dump}, check {crash['check']}"]
    if not crash.get("summary"):
        return "\n".join(lines)
    lines.append(f"task: {crash['task']}  pc: {crash['pc']:#010x}  "
                 f"cause: {crash['exc_cause']}  vaddr: {crash['exc_vaddr']:#010x}")
    if crash.get("reason"):
        lines.append(f"reason: {crash['reason']}")
    match = crash["dump_elf_sha"] == crash["fw_elf_sha"]
    lines.append(f"ELF sha: dump {crash['dump_elf_sha']}, running firmware {crash['fw_elf_sha']}"
                 + ("" if match else " (MISMATCH: the dump is from another build)"))
    lines.append("backtrace" + (" (corrupted):" if crash["bt_corrupted"] else ":"))
    addresses = [crash["pc"]] + crash["bt"]
    if symbols and len(symbols) >= len(addresses):
        lines += [f"  {line}" for line in symbols]
    else:
        lines += [f"  {address:#010x}" for address in addresses]
    return "\n".join(lines)


def _png_chunk(tag: bytes, payload: bytes) -> bytes:
    return (struct.pack(">I", len(payload)) + tag + payload
            + struct.pack(">I", zlib.crc32(tag + payload)))


def _png_rows(frame: Frame, scale: int) -> bytes:
    """Filtered PNG scanlines of a Frame enlarged by an integer factor, compressed."""
    if scale < 1:
        raise ValueError("scale must be >= 1")
    out_stride = (frame.width * scale + 7) // 8
    raw = bytearray()
    for y in range(frame.height):
        row = frame.data[y * frame.stride:(y + 1) * frame.stride]
        if scale > 1:
            bits = bin(int.from_bytes(row, "big"))[2:].zfill(frame.stride * 8)[:frame.width]
            wide = "".join(bit * scale for bit in bits).ljust(out_stride * 8, "0")
            row = int(wide, 2).to_bytes(out_stride, "big")
        raw += (b"\x00" + row) * scale
    return zlib.compress(bytes(raw))


def _png_header(frame: Frame, scale: int) -> bytes:
    """Signature and IHDR of a 1-bit grayscale PNG of the enlarged Frame."""
    header = struct.pack(">IIBBBBB", frame.width * scale, frame.height * scale, 1, 0, 0, 0, 0)
    return PNG_SIGNATURE + _png_chunk(b"IHDR", header)


def png_bytes(frame: Frame, scale: int = 1) -> bytes:
    """Encode a Frame as a 1-bit grayscale PNG, enlarged by an integer factor."""
    return (_png_header(frame, scale) + _png_chunk(b"IDAT", _png_rows(frame, scale))
            + _png_chunk(b"IEND", b""))


def apng_bytes(frames: List[Frame], scale: int = 1, delay_ms: int = APNG_DELAY_MS) -> bytes:
    """Encode Frames of one size as an animated PNG that shows each for
    `delay_ms` and loops; viewers without APNG show the first frame."""
    if not frames:
        raise ValueError("no frames")
    first = frames[0]
    width, height = first.width * scale, first.height * scale
    out = _png_header(first, scale) + _png_chunk(b"acTL", struct.pack(">II", len(frames), 0))
    seq = 0
    for index, frame in enumerate(frames):
        if (frame.width, frame.height) != (first.width, first.height):
            raise ValueError("frames differ in size")
        out += _png_chunk(b"fcTL", struct.pack(">IIIIIHHBB", seq, width, height, 0, 0,
                                               delay_ms, 1000, 0, 0))
        seq += 1
        rows = _png_rows(frame, scale)
        if index == 0:
            out += _png_chunk(b"IDAT", rows)
        else:
            out += _png_chunk(b"fdAT", struct.pack(">I", seq) + rows)
            seq += 1
    return out + _png_chunk(b"IEND", b"")


def t9_groups(text: str) -> List[List[str]]:
    """Key steps that type `text` into a T9 entry, one list per character.

    A letter or symbol takes one press per position in its key's character
    list; a digit takes a long press of its key. A character on the same key
    as the previous one starts with a wait for the multi-tap commit."""
    groups: List[List[str]] = []
    previous = None
    for char in text:
        key = next((k for k, chars in enumerate(T9_KEYS) if char in chars), None)
        if key is None:
            raise ValueError(f"no T9 key types {char!r}")
        steps = [f"~{T9_COMMIT_WAIT_MS}"] if key == previous else []
        if char in DIGITS:
            steps.append(f"{key}:L")
        else:
            steps += [str(key)] * (T9_KEYS[key].index(char) + 1)
        groups.append(steps)
        previous = key
    return groups


def key_chunks(groups: List[List[str]]) -> List[List[str]]:
    """Pack step groups into DBG KEYS requests without splitting a group, so
    a pause between two requests falls between characters."""
    chunks: List[List[str]] = []
    chunk: List[str] = []
    for group in groups:
        if len(group) > KEYS_MAX_STEPS or len(" ".join(group)) > KEYS_MAX_CHARS:
            raise ValueError(f"key group too long for one request: {group}")
        if (len(chunk) + len(group) > KEYS_MAX_STEPS
                or len(" ".join(chunk + group)) > KEYS_MAX_CHARS):
            chunks.append(chunk)
            chunk = []
        chunk += group
    if chunk:
        chunks.append(chunk)
    return chunks


def write_png(path: str, frame: Frame, scale: int = 1) -> None:
    with open(path, "wb") as fh:
        fh.write(png_bytes(frame, scale))


class Agent:
    """Client for the DBG command of the agent firmware."""

    def __init__(self, port: Optional[str] = None, pin: Optional[str] = None,
                 link: Optional[BadgeSerial] = None):
        """Connect and authenticate, or use an already connected `link`."""
        self._pin = pin
        self._next_id = 0
        self._auto_port = link is None and port is None
        self._last_hello: Optional[dict] = None
        # Set by each AUTH: its feedback report takes the keys while it shows.
        self._auth_feedback = False
        self.reconnects: List[dict] = []
        self.notices: List[dict] = []
        if link is not None:
            self._link = link
            return
        if self._pin is None:
            self._pin = os.environ.get("BADGE_PIN") or getpass.getpass("Badge PIN: ")
        self._link = BadgeSerial(port=port, pin=self._pin).connect()
        self._login()

    def __enter__(self) -> "Agent":
        return self

    def __exit__(self, *exc) -> None:
        self.close()

    def close(self) -> None:
        """End the authenticated session and release the port."""
        try:
            self._link.send("LOGOUT")
        except OSError:
            pass
        finally:
            self._link.close()

    # --- protocol ----------------------------------------------------------

    def _login(self) -> None:
        """Identify the badge by VERSION, then send AUTH if the shell rejects DBG.

        A badge without a PIN serves DBG without AUTH and gets no AUTH."""
        info = self.version()
        if info["profile"] is None or VERSION_PROFILE_MARK not in info["profile"]:
            raise ReplyError(f"{self._link.port} did not answer VERSION like a badge "
                             "(a badge with a blocked PIN does not either); AUTH not sent")
        try:
            self._exchange("STATE", "")
        except NotAuthenticated:
            self._authenticate()

    def _authenticate(self) -> None:
        """Send AUTH; the next key injection first waits for its feedback report."""
        self._link.authenticate()
        self._auth_feedback = True

    def _exchange(self, sub: str, arg: str) -> dict:
        self._next_id += 1
        request_id = self._next_id
        notices_before = len(self.notices)
        self._link.send(" ".join(filter(None, ("DBG", sub, arg, f"#{request_id}"))))
        deadline = time.time() + REPLY_TIMEOUT_S
        while time.time() < deadline:
            line = self._link.wait_for((REPLY_PREFIX, "ERROR"),
                                       timeout=max(deadline - time.time(), 0.1))
            if line is None:
                break
            if line.startswith("ERROR"):
                if "Unknown command" in line:
                    raise AgentError(
                        "firmware built without agent debug (use env cdc_badge_agent)")
                if any(mark in line for mark in AUTH_REJECTIONS):
                    raise NotAuthenticated(line)
                raise AgentError(line)
            reply = parse_reply(line)
            if reply is not None and "evt" in reply:
                self.notices.append(reply)
                print(f"WARNING: badge event {json.dumps(reply)}", file=sys.stderr)
                continue
            if reply is None or reply.get("id") != request_id:
                continue
            if not reply.get("ok"):
                code = reply.get("err", "unknown")
                raise AgentError(f"DBG {sub} failed: {ERROR_HINTS.get(code, code)}", code=code)
            return reply
        stalls = [n for n in self.notices[notices_before:] if n.get("evt") == "main_stall"]
        raise ReplyError(f"no reply to DBG {sub}"
                         + (f" (main loop stalled, locks held: {stalls[-1]['holders']})"
                            if stalls else ""))

    def _request(self, sub: str, arg: str = "", retry: bool = True,
                 decode: Callable[[dict], object] = lambda reply: reply):
        """Run one request; a lost or damaged reply is retried once.

        A request the shell rejected for a missing login was not run: AUTH is
        sent again and the request repeated once, also with retry=False; a key
        injection only after the feedback report of that AUTH.
        If the port vanished, reconnect first; a request with retry=False is
        then reported as AgentError with code "port_lost" instead of repeated."""
        try:
            return decode(self._exchange(sub, arg))
        except NotAuthenticated:
            self._authenticate()
            if sub in INJECT_REQUESTS:
                self.wait_feedback()
        except ReplyError:
            if not retry:
                raise
        except OSError as exc:
            hello = self.reconnect()
            if not retry:
                raise AgentError(f"port lost during DBG {sub} ({exc}); reconnected, "
                                 f"rebooted={hello['rebooted']}", code="port_lost") from None
        return decode(self._exchange(sub, arg))

    def reconnect(self, timeout_s: float = RECONNECT_TIMEOUT_S) -> dict:
        """Reopen the port after it vanished, identify the badge and log in again.

        Returns the new HELLO reply with "rebooted": True if the boot counter
        changed or the uptime went back since the last HELLO, None if there
        was no earlier HELLO. The reply is also appended to `reconnects`.
        A refused PIN is never retried."""
        before = self._last_hello
        deadline = time.time() + timeout_s
        while True:
            try:
                try:
                    self._link.close()
                except OSError:
                    pass
                if self._auto_port:
                    self._link.port = None
                self._link.connect()
                self._login()
                hello = self._exchange("HELLO", "")
                break
            except (OSError, RuntimeError) as exc:
                refused = "AUTH failed" in str(exc)
                if refused or (isinstance(exc, AgentError) and not isinstance(exc, ReplyError)):
                    raise
                if time.time() >= deadline:
                    raise AgentError(
                        f"badge did not come back within {timeout_s} s: {exc}") from None
                time.sleep(RECONNECT_POLL_S)
        hello["rebooted"] = None if before is None else (
            hello.get("boot") != before.get("boot") or hello["uptime_ms"] < before["uptime_ms"])
        self._last_hello = hello
        self.reconnects.append(hello)
        return hello

    # --- commands ----------------------------------------------------------

    def version(self) -> dict:
        """Send VERSION (no AUTH needed) and return it parsed: firmware,
        profile, data level and whether the full wipe is complete."""
        return parse_version(self._link.command_until("VERSION", VERSION_LAST_NEEDED,
                                                      timeout=IDENTIFY_TIMEOUT_S))

    def hello(self) -> dict:
        self._last_hello = self._request("HELLO")
        return self._last_hello

    def reboot(self, timeout_s: float = RECONNECT_TIMEOUT_S) -> dict:
        """Restart the badge with the REBOOT shell command and wait until it
        answers with a new boot; returns the new HELLO reply."""
        self.hello()
        self._link.send("REBOOT")
        return self._await_new_boot(timeout_s)

    def deep_sleep(self, seconds: int, timeout_s: float = RECONNECT_TIMEOUT_S) -> dict:
        """Enter deep sleep with DBG DEEPSLEEP (lock screen only) and a timer
        wakeup after `seconds`, then wait until the badge answers with a new
        boot; returns the new HELLO reply. A lost reply to the request is
        not an error: the new boot decides."""
        if seconds < 1:
            raise AgentError("deep sleep needs a timer of at least 1 s, or the badge stays asleep")
        self.hello()
        try:
            self._request("DEEPSLEEP", str(seconds), retry=False)
        except ReplyError:
            pass
        return self._await_new_boot(seconds + timeout_s)

    def _await_new_boot(self, timeout_s: float) -> dict:
        """Reconnect until HELLO reports a boot other than the last HELLO."""
        deadline = time.time() + timeout_s
        while True:
            time.sleep(RECONNECT_POLL_S)
            hello = self.reconnect(max(deadline - time.time(), RECONNECT_POLL_S))
            if hello["rebooted"]:
                return hello
            if time.time() >= deadline:
                raise AgentError(f"badge did not come back with a new boot within {timeout_s} s")

    def screen(self) -> Frame:
        """Return the last frame sent to the panel, CRC verified."""
        return self._request("SCREEN", decode=decode_frame)

    def view(self) -> dict:
        return self._request("VIEW")

    def state(self) -> dict:
        return self._request("STATE")

    def press(self, spec: str) -> dict:
        """Inject one key press; returns immediately. Never repeated on error
        except "busy" (see _inject)."""
        return self._inject("KEY", spec)

    def _inject(self, sub: str, arg: str) -> dict:
        """Run DBG KEY or KEYS. The first one after an AUTH waits for the
        feedback report of that AUTH. A "busy" reply (not run) is repeated up
        to KEY_BUSY_RETRIES times with a growing pause; other errors never."""
        attempt = 0
        while True:
            if self._auth_feedback:
                self.wait_feedback()
            try:
                return self._request(sub, arg, retry=False)
            except AgentError as exc:
                if exc.code != "busy" or attempt == KEY_BUSY_RETRIES:
                    raise
            attempt += 1
            time.sleep(KEY_BUSY_BACKOFF_S * attempt)

    def wait_quiet(self, quiet_s: float = CANVAS_QUIET_S,
                   timeout_s: float = CANVAS_QUIET_TIMEOUT_S) -> dict:
        """Poll DBG SYNC until the UI is settled and no new frame came for
        `quiet_s`; return the last reply. After `timeout_s` (a continuous
        animation) it returns the last reply as well."""
        deadline = time.time() + timeout_s
        sync = self._request("SYNC")
        frame, since = sync["frame"], time.time()
        while time.time() < deadline:
            if not sync["settled"] or sync["frame"] != frame:
                frame, since = sync["frame"], time.time()
            elif time.time() - since >= quiet_s:
                break
            time.sleep(WATCH_POLL_S)
            sync = self._request("SYNC")
        return sync

    def wait_settled(self, timeout_s: float = SETTLE_TIMEOUT_S) -> dict:
        """Poll DBG SYNC until the UI has settled; return the last reply."""
        deadline = time.time() + timeout_s
        while True:
            sync = self._request("SYNC")
            if sync["settled"]:
                return sync
            if time.time() >= deadline:
                raise AgentError(f"UI did not settle within {timeout_s} s: {sync}")
            time.sleep(SETTLE_POLL_S)

    def wait_feedback(self, timeout_s: float = FEEDBACK_TIMEOUT_S) -> dict:
        """Wait until no feedback report waits or is on screen; return the
        last DBG VIEW reply.

        A feedback toast takes no key, so a key pressed while one waits or
        shows would be lost. Returns at once while an exclusive prompt holds
        the stack: the reports wait for it, and the prompt takes keys."""
        deadline = time.time() + timeout_s
        while True:
            view = self.view()
            top = view["top"]
            showing = top["name"] == "ToastView" and not top.get("dismissible", True)
            if view["exclusive"] or (
                    not showing and not any(t["state"] in FEEDBACK_PENDING
                                            for t in self._request("TOASTS")["toasts"])):
                self._auth_feedback = False
                return view
            if time.time() >= deadline:
                raise AgentError(f"feedback reports still pending after {timeout_s} s")
            time.sleep(FEEDBACK_POLL_S)

    def tap(self, spec: str, timeout_s: float = SETTLE_TIMEOUT_S) -> dict:
        """Wait for pending feedback reports, press a key and wait until the
        UI has settled; on a plugin canvas also until no new frame came for
        CANVAS_QUIET_S (wait_quiet)."""
        top = self.wait_feedback()["top"]
        self.press(spec)
        sync = self.wait_settled(timeout_s)
        return self.wait_quiet() if top["name"] == CANVAS_VIEW else sync

    def keys(self, steps: List[str]) -> dict:
        """Start a key sequence with badge-side timing (DBG KEYS); returns at
        once, DBG SYNC reports it until the last key is released. Never
        repeated on error except "busy" (see _inject)."""
        return self._inject("KEYS", " ".join(steps))

    def play(self, steps: List[str]) -> dict:
        """Play a key sequence and wait until the UI has settled."""
        self.keys(steps)
        waits_s = sum(int(step[1:]) for step in steps if step.startswith("~")) / 1000
        return self.wait_settled(SETTLE_TIMEOUT_S + waits_s + KEYS_STEP_S * len(steps))

    def type_text(self, text: str) -> dict:
        """Type `text` into the T9 text or password entry on top, like a
        person with multi-tap (see t9_groups); returns the top view after it.

        Raises unless the entry grew by exactly the text (and, where the view
        shows its text, ends with it)."""
        top = self.view()["top"]
        if top["name"] not in T9_VIEWS:
            raise AgentError(f"type_text needs a T9 entry on top, not {top['name']}")
        expected = top["len"] + len(text.encode("utf-8"))
        for chunk in key_chunks(t9_groups(text)):
            self.play(chunk)
        top = self.view()["top"]
        shown = top.get("value") if top["name"] == "T9InputView" else top.get("spelled")
        if top["len"] != expected or (shown is not None and not shown.endswith(text)):
            raise AgentError(f"type_text failed: entry holds {top['len']} bytes, "
                             f"expected {expected}")
        return top

    def home(self, unlock: bool = True) -> dict:
        """Go to a known start: N+Y (rescue chord: unloads plugins, closes
        modals and views and locks), then unlock with the PIN and open the
        main menu with Y unless unlock=False. Returns the top view."""
        self.tap("N+Y")
        self._expect_top("home", "N+Y leads to the lock screen", "LockScreenView")
        if unlock:
            self.unlock()
            self.tap("Y", SELFTEST_SETTLE_S)
            self._expect_top("home", "Y opens the main menu", "ListView")
        return self.view()["top"]

    def snap(self, basename: str, scale: int = 1) -> Frame:
        """Write basename.png and basename.json (frame number, view, state);
        returns the frame."""
        frame = self.screen()
        write_png(basename + ".png", frame, scale)
        with open(basename + ".json", "w", encoding="utf-8") as fh:
            json.dump({"frame": frame.seq, "view": self.view(), "state": self.state()},
                      fh, ensure_ascii=False, indent=2)
            fh.write("\n")
        return frame

    def record(self, directory: str, specs: List[str], scale: int = 1) -> None:
        """Write NNNN.png and NNNN.json into `directory`: 0000 first, then one
        pair after each key of `specs`; animation.png shows all frames."""
        os.makedirs(directory, exist_ok=True)
        frames = [self.snap(os.path.join(directory, "0000"), scale)]
        for index, spec in enumerate(specs, start=1):
            self.tap(spec)
            frames.append(self.snap(os.path.join(directory, f"{index:04d}"), scale))
        with open(os.path.join(directory, "animation.png"), "wb") as fh:
            fh.write(apng_bytes(frames, scale))

    def watch(self, path: str, scale: int = 1, frames: Optional[int] = None) -> int:
        """Replace the PNG at `path` whenever the panel shows a new frame.

        Runs until `frames` images were written; None runs until interrupted."""
        last, written = 0, 0
        while frames is None or written < frames:
            if self._request("SYNC")["frame"] == last:
                time.sleep(WATCH_POLL_S)
                continue
            frame = self.screen()
            write_png(path + ".tmp", frame, scale)
            os.replace(path + ".tmp", path)
            last, written = frame.seq, written + 1
        return written

    def events(self) -> dict:
        """Return DBG EVENTS: boot counter, total and the raw ring events."""
        return self._request("EVENTS")

    def crash(self) -> dict:
        return self._request("CRASH")

    def crash_report(self, elf: str = DEFAULT_ELF, addr2line: Optional[str] = None) -> str:
        """Return the reset reason and core dump summary as text, with the
        backtrace resolved against `elf` when addr2line is available."""
        crash = self.crash()
        symbols = None
        if crash.get("summary"):
            symbols = resolve_addresses([crash["pc"]] + crash["bt"], elf, addr2line)
        return format_crash(crash, symbols)

    def log(self, count: Optional[int] = None) -> dict:
        """Return the newest entries of the warning and error log."""
        return self._request("LOG", "" if count is None else str(count))

    def charger(self, fault: bool = False) -> dict:
        """Return the charger registers, raw and decoded. Read-only.

        fault=True also reads REG0C, which clears the latched faults in the
        chip; leave it off while an experiment depends on them."""
        return self._request("CHARGER", "FAULT" if fault else "", retry=not fault)

    def charger_watch(self, seconds: int) -> dict:
        """Sample the charger every `seconds` into the event ring on change; 0 stops."""
        return self._request("CHARGER", f"WATCH {seconds}")

    def charger_hold(self, seconds: int) -> dict:
        """Pause the periodic charger configuration service for `seconds`
        (at most 120, 0 resumes), so DBG CHARGER shows the chip without the
        firmware restoring it. A register reset in the chip stays in effect
        for the pause: battery under supervision only."""
        return self._request("CHARGER", f"HOLDCFG {seconds}")

    def spans(self) -> dict:
        """Return the timing probes: count, last and longest duration in us."""
        return self._request("SPANS")

    def ble(self) -> dict:
        """Return the BLE radio state and per connection role, MTU, link
        security, key size and CCCD subscriptions."""
        return self._request("BLE")

    def se(self, first: int = 0, count: int = SE_SLOTS_PER_REQUEST) -> dict:
        """Return the used R-Memory slots of a range with their length and
        the used ECC slots; never slot content."""
        return self._request("SE", f"{first} {count}")

    def se_all(self) -> dict:
        """Return every used R-Memory slot with its length and the used ECC slots."""
        rmem: List[dict] = []
        reply: dict = {}
        for first in range(0, SE_RMEM_SLOTS, SE_SLOTS_PER_REQUEST):
            reply = self.se(first, SE_SLOTS_PER_REQUEST)
            rmem += reply["rmem"]
        return {"slot_size": reply["slot_size"], "rmem": rmem, "ecc": reply["ecc"]}

    def usb(self) -> dict:
        """Return the USB services, endpoint usage and the replug state."""
        return self._request("USB")

    def plugins(self) -> dict:
        """Return the installed plugins with run state and the foreground plugin."""
        return self._request("PLUGINS")

    def tasks(self) -> dict:
        return self._request("TASKS")

    def mem(self) -> dict:
        return self._request("MEM")

    def _await_wake(self, seconds: int, total_before: int) -> List[dict]:
        """Poll DBG EVENTS until a WAKE event appears; return the decoded
        events recorded after `total_before`. Reconnects and logs in again
        as needed."""
        deadline = time.time() + seconds + RECONNECT_TIMEOUT_S
        while True:
            time.sleep(SLEEP_POLL_S)
            try:
                fresh = events_since(self._exchange("EVENTS", ""), total_before)
                kinds = [event["type"] for event in fresh]
                if "BOOT" in kinds:
                    raise AgentError("badge rebooted during the debug sleep")
                if "WAKE" in kinds:
                    return [decode_event(event) for event in fresh]
            except NotAuthenticated:
                self._authenticate()
            except ReplyError:
                pass
            except OSError:
                self.reconnect(max(deadline - time.time(), RECONNECT_POLL_S))
            if time.time() >= deadline:
                raise AgentError(f"no wake event within {seconds} s "
                                 f"plus {RECONNECT_TIMEOUT_S} s")

    def sleep(self, seconds: int, force: bool = False, reboot: bool = True) -> dict:
        """Light-sleep for at most `seconds` (lock screen only), wait for the
        wake, read the charger and reboot the badge.

        The firmware keeps the charger configuration across the sleep and
        the reboot. Unless the firmware refused the sleep, the badge is
        rebooted, also when the reply was lost or a later step fails;
        reboot=False leaves it as it woke up.
        force=True sends FORCE, which makes the firmware skip its check of
        the input current limit: for a supervised bench test only.

        Returns {"events": decoded ring events since the request,
        "charger": DBG CHARGER replies "before", "after_wake" and, after a
        reboot, "after_reboot", "hello": last HELLO, "warnings": texts}.
        Each warning is also printed to stderr when it arises."""
        warnings: List[str] = []

        def read_charger(moment: str) -> dict:
            reply = self.charger()
            self._check_ichg(moment, reply["ichg_ma"], warnings)
            return reply

        charger = {"before": read_charger("before the sleep")}
        total_before = self.events()["total"]
        hello = None
        refused = False
        try:
            try:
                self._request("SLEEP", f"{seconds} FORCE" if force else str(seconds),
                              retry=False)
            except AgentError as exc:
                refused = not isinstance(exc, ReplyError) and exc.code != "port_lost"
                raise
            events = self._await_wake(seconds, total_before)
            for event in events:
                if event["type"] == "CHARGER":
                    self._check_ichg(f"in the ring event {event['phase']}",
                                     event["ichg_ma"], warnings)
            charger["after_wake"] = read_charger("after the wake")
        finally:
            if reboot and not refused:
                hello = self.reboot()
        if reboot:
            charger["after_reboot"] = read_charger("after the reboot")
        return {"events": events, "charger": charger, "hello": hello or self.hello(),
                "warnings": warnings}

    @staticmethod
    def _check_ichg(moment: str, ichg_ma: int, warnings: List[str]) -> None:
        """Record and print a warning if ICHG is above the firmware setting."""
        if ichg_ma > FIRMWARE_ICHG_MA:
            warnings.append(f"charge current limit ICHG reads {ichg_ma} mA {moment}, above the "
                            f"{FIRMWARE_ICHG_MA} mA the firmware holds; its configuration "
                            "service restores it within 10 s, a lasting value is a defect")
            print(f"WARNING: {warnings[-1]}", file=sys.stderr)

    def _expect_top(self, flow: str, step: str, name: str) -> dict:
        """Wait for pending feedback reports, then return the top view
        description; raise unless it is the view `name`."""
        self.wait_feedback()
        top = self.view()["top"]
        if top["name"] != name:
            raise AgentError(f"{flow} failed at: {step} (top view {top['name']})")
        return top

    def unlock(self) -> None:
        """Unlock at the lock screen like a person: Y, the PIN digits, Y.
        Ends on the unlocked screen.

        Y is pressed after the digits only if the PIN entry counted all of
        them. A refused PIN is reported, never retried."""
        if not self._pin:
            raise AgentError("unlock needs the PIN")
        self._expect_top("unlock", "start on the lock screen", "LockScreenView")
        self.tap("Y", SELFTEST_SETTLE_S)
        self._expect_top("unlock", "Y opens the PIN entry", "PinEntryView")
        for digit in self._pin:
            self.tap(digit, SELFTEST_SETTLE_S)
        if self._expect_top("unlock", "PIN digits", "PinEntryView")["digits"] != len(self._pin):
            raise AgentError("unlock failed at: PIN entry did not count every digit; "
                             "Y not pressed")
        self.tap("Y", SELFTEST_SETTLE_S)
        self._expect_top("unlock", "PIN unlocks to the unlocked screen", "UnlockedView")

    def setup_pin(self) -> None:
        """Set the first PIN of a badge without one like a person: Y on the
        lock screen opens the setup wizard, then the PIN digits, Y, the digits
        again, Y. The badge stores the PIN and shows the unlocked screen.

        From then on the shell requires AUTH again; the client sends it with
        the same PIN at the next rejected request."""
        if not (self._pin and self._pin.isdigit()
                and BADGE_PIN_MIN <= len(self._pin) <= BADGE_PIN_MAX):
            raise AgentError(f"PIN setup needs a PIN of {BADGE_PIN_MIN} to {BADGE_PIN_MAX} digits")
        if self.state()["pin"]["set"]:
            raise AgentError("PIN setup refused: the badge already has a PIN")
        self._expect_top("PIN setup", "start on the lock screen", "LockScreenView")
        self.tap("Y", SELFTEST_SETTLE_S)
        self._expect_top("PIN setup", "Y opens the PIN setup", "PinChangeView")
        for _ in ("new PIN", "confirmation"):
            for digit in self._pin:
                self.tap(digit, SELFTEST_SETTLE_S)
            self.tap("Y", SELFTEST_SETTLE_S)
        if not self.state()["pin"]["set"]:
            raise AgentError("PIN setup failed at: the badge did not store the PIN")
        deadline = time.time() + SETTLE_TIMEOUT_S
        # The onboarding opens on top of the unlocked screen.
        while "UnlockedView" not in self.state()["stack"]:
            if time.time() >= deadline:
                raise AgentError("PIN setup failed at: the PIN is set, but the unlocked "
                                 f"screen did not open within {SETTLE_TIMEOUT_S} s")
            time.sleep(SETTLE_POLL_S)

    def boot_fail(self, mode: str) -> dict:
        """Arm DBG BOOTFAIL PANIC or HANG and send REBOOT, or disarm with OFF.

        While armed, every boot fails before the main loop until the
        crash-loop escape restarts the badge into the ROM download mode; the
        app port does not come back before a flash."""
        reply = self._request("BOOTFAIL", mode.upper())
        if reply["armed"] != "OFF":
            self._link.send("REBOOT")
        return reply

    def selftest(self) -> None:
        """Smoke run: lock, unlock with the PIN, open and move the menu, back
        to the unlocked screen, rescue chord."""
        def expect(step: str, condition: bool) -> None:
            if not condition:
                raise AgentError(f"selftest failed at: {step}")
            print(f"  ok  {step}")

        def top() -> dict:
            return self.view()["top"]

        if not self._pin:
            raise AgentError("selftest needs the PIN to unlock")
        hello = self.hello()
        expect("HELLO lists the required capabilities",
               all(cap in hello["caps"] for cap in REQUIRED_CAPS))
        frame = self.screen()
        expect("SCREEN returns a CRC-checked frame",
               (frame.width, frame.height) == (hello["fb"]["w"], hello["fb"]["h"]))
        for _ in range(3):
            self.tap("N", SELFTEST_SETTLE_S)
        expect("N N N leads to the lock screen", top()["name"] == "LockScreenView")
        self.unlock()
        print("  ok  Y, the PIN and Y unlock to the unlocked screen")
        self.tap("Y", SELFTEST_SETTLE_S)
        expect("Y opens the main menu", top()["name"] == "ListView")
        self.tap("8", SELFTEST_SETTLE_S)
        expect("8 moves the selection down", top()["sel"] == 1)
        self.tap("5:L", SELFTEST_SETTLE_S)
        expect("long press 5 is survived", self.hello()["proto"] == hello["proto"])
        self.tap("N", SELFTEST_SETTLE_S)
        expect("N leaves the main menu to the unlocked screen", top()["name"] == "UnlockedView")
        self.tap("N+Y", SELFTEST_SETTLE_S)
        expect("N+Y returns to the lock screen", top()["name"] == "LockScreenView")


def main() -> int:
    ap = argparse.ArgumentParser(description=__doc__,
                                 formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--port", help="Serial port (auto-detected if omitted)")
    sub = ap.add_subparsers(dest="command", required=True)

    shot = sub.add_parser("screenshot", help="Write the current screen as PNG")
    shot.add_argument("-o", "--output", default="screen.png")
    shot.add_argument("--scale", type=int, default=1)

    press = sub.add_parser("press", help="Press keys, waiting for the UI after each")
    press.add_argument("spec", nargs="+", help='Key spec, e.g. 8, 5:L, 5:1500, N+Y')
    press.add_argument("-o", "--output", help="Write the screen as PNG afterwards")
    press.add_argument("--scale", type=int, default=1)

    snap = sub.add_parser("snap", help="Write <basename>.png and <basename>.json")
    snap.add_argument("basename")
    snap.add_argument("--scale", type=int, default=1)

    sub.add_parser("state", help="Print DBG STATE as JSON")
    sub.add_parser("view", help="Print DBG VIEW as JSON")
    sub.add_parser("selftest", help="Smoke run: lock, unlock, menu, rescue chord")
    sub.add_parser("unlock", help="Unlock at the lock screen: Y, the PIN from BADGE_PIN, Y")
    sub.add_parser("version", help="Print VERSION as JSON: firmware, profile, data level, "
                                   "wipe_complete")
    sub.add_parser("setup-pin", help="Set the PIN from BADGE_PIN as the first PIN of a badge "
                                     "without one, on the keypad")
    bootfail = sub.add_parser("bootfail", help="Fail every boot before the main loop until the "
                                               "crash-loop escape enters the ROM download mode")
    bootfail.add_argument("mode", choices=("PANIC", "HANG", "OFF"), type=str.upper,
                          help="PANIC and HANG also send REBOOT")

    watch = sub.add_parser("watch", help="Rewrite a PNG at every new frame until Ctrl-C")
    watch.add_argument("-o", "--output", default="screen.png")
    watch.add_argument("--scale", type=int, default=1)

    keys = sub.add_parser("keys", help="Play a key sequence with badge-side timing")
    keys.add_argument("step", nargs="+", help="Key spec or wait ~<ms>")
    type_text = sub.add_parser("type", help="Type text into the T9 entry on top")
    type_text.add_argument("text")
    home = sub.add_parser("home", help="N+Y, then unlock to the main menu")
    home.add_argument("--no-unlock", action="store_true", help="Stay on the lock screen")
    sub.add_parser("spans", help="Print the timing probes as JSON")
    sub.add_parser("ble", help="Print BLE state and connections as JSON")
    se = sub.add_parser("se", help="Print used secure element slots (length only)")
    se.add_argument("--first", type=int, default=0)
    se.add_argument("--count", type=int, default=SE_SLOTS_PER_REQUEST)
    se.add_argument("--all", action="store_true", help=f"All {SE_RMEM_SLOTS} R-Memory slots")
    sub.add_parser("usb", help="Print USB services and endpoint usage as JSON")
    sub.add_parser("plugins", help="Print installed plugins and run state as JSON")

    record = sub.add_parser("record", help="Press keys, writing NNNN.png/.json after each "
                                           "and animation.png")
    record.add_argument("directory")
    record.add_argument("spec", nargs="*", help="Key specs")
    record.add_argument("--scale", type=int, default=1)

    sub.add_parser("events", help="Print the decoded event ring (boot, sleep, charger)")
    crash = sub.add_parser("crash", help="Print reset reason and core dump summary")
    crash.add_argument("--elf", default=DEFAULT_ELF, help="ELF of the crashed firmware")
    crash.add_argument("--addr2line", help=f"Path to {ADDR2LINE}")
    log = sub.add_parser("log", help="Print the newest warning and error log entries")
    log.add_argument("-n", "--count", type=int)
    charger = sub.add_parser("charger", help="Print the charger registers (read-only)")
    charger.add_argument("--fault", action="store_true",
                         help="Also read REG0C; this clears latched faults in the chip")
    charger.add_argument("--watch", type=int, metavar="SECONDS",
                         help="Sample into the event ring on change; 0 stops")
    charger.add_argument("--hold", type=int, metavar="SECONDS",
                         help="Pause the charger configuration service (max 120, 0 resumes); "
                              "battery under supervision only")
    sleep = sub.add_parser("sleep", help="Light sleep on the lock screen, wait for the wake, "
                                         "report the charger and reboot")
    sleep.add_argument("seconds", type=int)
    sleep.add_argument("--no-reboot", action="store_true",
                       help="Leave the badge as it woke up")
    sleep.add_argument("--force", action="store_true",
                       help="Skip the firmware check of the input current limit; "
                            "supervised bench test only")
    sub.add_parser("tasks", help="Print DBG TASKS as JSON")
    sub.add_parser("mem", help="Print DBG MEM as JSON")
    sub.add_parser("reboot", help="REBOOT, wait for the badge, print the new HELLO")
    args = ap.parse_args()

    def dump(value) -> None:
        print(json.dumps(value, ensure_ascii=False, indent=2))

    try:
        with Agent(port=args.port) as badge:
            if args.command == "screenshot":
                write_png(args.output, badge.screen(), args.scale)
            elif args.command == "press":
                for spec in args.spec:
                    badge.tap(spec)
                if args.output:
                    write_png(args.output, badge.screen(), args.scale)
            elif args.command == "snap":
                badge.snap(args.basename, args.scale)
            elif args.command == "state":
                print(json.dumps(badge.state(), ensure_ascii=False, indent=2))
            elif args.command == "view":
                print(json.dumps(badge.view(), ensure_ascii=False, indent=2))
            elif args.command == "selftest":
                badge.selftest()
            elif args.command == "unlock":
                badge.unlock()
            elif args.command == "version":
                dump(badge.version())
            elif args.command == "setup-pin":
                badge.setup_pin()
            elif args.command == "bootfail":
                dump(badge.boot_fail(args.mode))
            elif args.command == "watch":
                badge.watch(args.output, args.scale)
            elif args.command == "record":
                badge.record(args.directory, args.spec, args.scale)
            elif args.command == "keys":
                dump(badge.play(args.step))
            elif args.command == "type":
                dump(badge.type_text(args.text))
            elif args.command == "home":
                dump(badge.home(unlock=not args.no_unlock))
            elif args.command == "spans":
                dump(badge.spans())
            elif args.command == "ble":
                dump(badge.ble())
            elif args.command == "se":
                dump(badge.se_all() if args.all else badge.se(args.first, args.count))
            elif args.command == "usb":
                dump(badge.usb())
            elif args.command == "plugins":
                dump(badge.plugins())
            elif args.command == "events":
                reply = badge.events()
                dump({"boot": reply["boot"], "total": reply["total"],
                      "events": [decode_event(event) for event in reply["events"]]})
            elif args.command == "crash":
                print(badge.crash_report(args.elf, args.addr2line))
            elif args.command == "log":
                dump(badge.log(args.count))
            elif args.command == "charger":
                if args.hold is not None:
                    dump(badge.charger_hold(args.hold))
                elif args.watch is not None:
                    dump(badge.charger_watch(args.watch))
                else:
                    dump(badge.charger(args.fault))
            elif args.command == "sleep":
                dump(badge.sleep(args.seconds, force=args.force, reboot=not args.no_reboot))
            elif args.command == "tasks":
                dump(badge.tasks())
            elif args.command == "mem":
                dump(badge.mem())
            elif args.command == "reboot":
                dump(badge.reboot())
    except KeyboardInterrupt:
        return 0
    except (AgentError, RuntimeError, OSError) as exc:
        print(f"ERROR: {exc}", file=sys.stderr)
        return 1
    return 0


if __name__ == "__main__":
    sys.exit(main())
