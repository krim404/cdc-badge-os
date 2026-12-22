"""Serial link and test plumbing for the on-device harness.

Mirrors the serial conventions of the other tools (tools/upload.py,
tools/backup.py, tools/2fa.py): pyserial @ 115200, bare-LF line terminator,
the AUTH PIN gate, and the wait_for/collect response patterns. Adds a small
class wrapper plus operator-prompt primitives for the semi-automatic catalog.

Required: pyserial (`pip install pyserial`).
"""

import glob
import re
import sys
import time
from dataclasses import dataclass, field
from typing import Callable, List, Optional, Tuple

SERIAL_BAUD = 115200
ACK_TIMEOUT_S = 5
END_TIMEOUT_S = 15
# The shell ends every command with the prompt "> " and no line end. A reply
# is complete once that prompt stands alone for PROMPT_SETTLE_S.
SHELL_PROMPT = ">"
# Start of every speech output line (A11Y live output or A11Y ON USB/BLE):
# carriage return and ANSI "erase to end of line". Such lines are no reply.
ANNOUNCE_MARK = "\x1b[K"
PROMPT_POLL_S = 0.1
PROMPT_SETTLE_S = 0.3
# "Data level: stored=<n> min=<n>" or "Data level: stored=none (<err>) min=<n>".
DATA_LEVEL_RE = re.compile(r"^Data level: stored=(\d+|none)\b.* min=(\d+)$")


class SkipTest(Exception):
    """Raised by a test that cannot run (missing prerequisite, feature off)."""


class CheckError(AssertionError):
    """Raised when an assertion inside a test fails."""


# USB product string of the badge application firmware (usb_hid.cpp).
BADGE_PRODUCT = "BadgeV1"


def detect_port() -> Optional[str]:
    """Return the serial port of a badge running the application firmware,
    found by its USB product string, else the first port matching the usual
    serial device names."""
    try:
        from serial.tools import list_ports
        for port in list_ports.comports():
            if port.product == BADGE_PRODUCT:
                return port.device
    except ImportError:
        pass
    for pattern in ("/dev/cu.usbmodem*", "/dev/ttyUSB*", "/dev/ttyACM*", "COM*"):
        ports = glob.glob(pattern)
        if ports:
            return ports[0]
    return None


def require(condition: bool, message: str) -> None:
    """Assert `condition`, raising CheckError(message) on failure."""
    if not condition:
        raise CheckError(message)


def joined(lines: List[str]) -> str:
    return "\n".join(lines)


def find_line(lines: List[str], needle: str) -> Optional[str]:
    """Return the first line containing `needle`, or None."""
    for line in lines:
        if needle in line:
            return line
    return None


def parse_version(lines: List[str]) -> dict:
    """Parse the reply lines of VERSION, which the shell serves without AUTH.

    Returns "firmware" and "profile" (the text after "Firmware:" and
    "Profile:"), "data_level" ({"stored": int or None, "min": int}) and
    "wipe_complete". The badge stores its data level only at the end of a
    completed full wipe, so "wipe_complete" is True when the stored level
    reaches the minimum: no full wipe is pending. A missing line gives None."""
    info = {"firmware": None, "profile": None, "data_level": None, "wipe_complete": None}
    for line in lines:
        for key, prefix in (("firmware", "Firmware:"), ("profile", "Profile:")):
            if line.startswith(prefix):
                info[key] = line[len(prefix):].strip()
        level = DATA_LEVEL_RE.match(line)
        if level:
            stored = None if level.group(1) == "none" else int(level.group(1))
            minimum = int(level.group(2))
            info["data_level"] = {"stored": stored, "min": minimum}
            info["wipe_complete"] = stored is not None and stored >= minimum
    return info


def is_announcement(line) -> bool:
    """True for a speech output line (str or bytes), which belongs to no reply."""
    mark = ANNOUNCE_MARK.encode() if isinstance(line, bytes) else ANNOUNCE_MARK
    return mark in line


def is_plugin_status(line: str) -> bool:
    """True for the line that ends a PLUGIN CMD reply: its status line (OK or
    ERR ...) or a shell error printed instead (ERROR: ...)."""
    return line in ("OK", "ERR") or line.startswith(("OK ", "ERR ", "ERROR"))


def parse_plugin_reply(lines: List[str]) -> dict:
    """Parse the console lines of `PLUGIN CMD <id> <args>`.

    Reply lines carry the prefix "| " ("|" alone for an empty line once the
    reader stripped the trailing blank); the first line that is OK or starts
    with "ERR " is the status line and ends the reply. Other lines (echo, log
    output) are not part of the reply. Returns "lines" (the reply text, prefix
    removed), "status" (None without a status line), "ok" and "truncated"."""
    reply: List[str] = []
    for line in lines:
        if line == "|" or line.startswith("| "):
            reply.append(line[2:])
        elif is_plugin_status(line):
            return {"lines": reply, "status": line, "ok": line.split(" ")[0] == "OK",
                    "truncated": line.endswith(" truncated")}
    return {"lines": reply, "status": None, "ok": False, "truncated": False}


def redact(text: str, secrets) -> str:
    """Replace every non-empty secret in `text` by "***"."""
    for secret in secrets:
        if secret:
            text = text.replace(secret, "***")
    return text


def match_line(lines: List[str], pattern: str) -> Optional["re.Match"]:
    """Return the first regex match against any line, or None."""
    rx = re.compile(pattern)
    for line in lines:
        m = rx.search(line)
        if m:
            return m
    return None


class BadgeSerial:
    """Thin USB-CDC serial client for the badge console."""

    def __init__(self, port: Optional[str] = None, pin: Optional[str] = None):
        self.port = port
        self.pin = pin
        self._ser = None
        self.secure_serial = True  # flipped to False if AUTH is unknown

    def connect(self) -> "BadgeSerial":
        port = self.port or detect_port()
        if not port:
            raise RuntimeError("no USB serial port detected, use --port")
        try:
            import serial
        except ImportError:
            sys.exit("ERROR: install pyserial -> pip install pyserial")
        self._ser = serial.Serial(port, SERIAL_BAUD, timeout=ACK_TIMEOUT_S)
        self.port = port
        time.sleep(0.2)
        self._ser.reset_input_buffer()
        return self

    def close(self) -> None:
        if self._ser:
            try:
                self._ser.close()
            finally:
                self._ser = None

    # --- low-level I/O -----------------------------------------------------

    def _readline(self, timeout: float = ACK_TIMEOUT_S) -> str:
        """One line, "" on timeout and for a speech output line."""
        self._ser.timeout = timeout
        line = self._ser.readline().decode("utf-8", errors="replace").rstrip("\r\n")
        return "" if is_announcement(line) else line

    def send(self, line: str) -> None:
        # Bare LF: the badge executes on \r and would swallow a trailing \n as
        # the first byte of a streamed upload.
        self._ser.write((line + "\n").encode("utf-8"))
        self._ser.flush()

    def drain(self, quiet: float = 0.3) -> None:
        old = self._ser.timeout
        self._ser.timeout = quiet
        while self._ser.readline():
            pass
        self._ser.timeout = old

    @staticmethod
    def _strip_prompt(s: str) -> str:
        s = s.strip()
        while s.startswith(">"):
            s = s[1:].lstrip()
        return s

    def collect(self, timeout: float = ACK_TIMEOUT_S) -> List[str]:
        """Read one command's reply until the shell prompt follows it.

        The reply ends when, after at least one line, the prompt stands alone
        (no line end) for PROMPT_SETTLE_S; pauses and blank lines inside the
        reply do not end it. `timeout` bounds the whole read. Returns the
        prompt-stripped non-empty lines."""
        lines: List[str] = []
        partial = ""
        last_rx = time.time()
        deadline = last_rx + timeout
        self._ser.timeout = PROMPT_POLL_S
        while time.time() < deadline:
            chunk = self._ser.readline()
            now = time.time()
            if chunk:
                last_rx = now
                partial += chunk.decode("utf-8", errors="replace")
                if partial.endswith("\n"):
                    s = "" if is_announcement(partial) else self._strip_prompt(partial)
                    partial = ""
                    if s:
                        lines.append(s)
                continue
            if lines and partial.strip() == SHELL_PROMPT and now - last_rx >= PROMPT_SETTLE_S:
                break
        return lines

    def command(self, cmd: str, timeout: float = ACK_TIMEOUT_S) -> List[str]:
        """Send one command and return its reply lines (see collect)."""
        self._ser.reset_input_buffer()
        self.send(cmd)
        return self.collect(timeout=timeout)

    def command_until(self, cmd: str, terminator: str,
                      timeout: float = ACK_TIMEOUT_S) -> List[str]:
        """Send a command and read lines until one contains `terminator`.

        Keeps blank lines, so it captures a multi-line block with embedded
        blanks such as an ASCII-armored OpenPGP key (header line, blank line,
        base64 body, CRC, END)."""
        self._ser.reset_input_buffer()
        self.send(cmd)
        lines: List[str] = []
        partial = b""
        deadline = time.time() + timeout
        self._ser.timeout = 1
        while time.time() < deadline:
            partial += self._ser.readline()
            if not partial.endswith(b"\n"):
                continue
            raw = partial.decode("utf-8", errors="replace").rstrip("\r\n")
            partial = b""
            if is_announcement(raw):
                continue
            lines.append(self._strip_prompt(raw))
            if terminator in raw:
                break
        return lines

    def command_until_line(self, cmd: str, done: Callable[[str], bool],
                           timeout: float = ACK_TIMEOUT_S) -> List[str]:
        """Send a command and read prompt-stripped lines until `done(line)`
        is true for one of them (included) or the timeout passes. A line
        that arrives in parts across a pause is read whole."""
        self._ser.reset_input_buffer()
        self.send(cmd)
        lines: List[str] = []
        partial = b""
        deadline = time.time() + timeout
        self._ser.timeout = 1
        while time.time() < deadline:
            partial += self._ser.readline()
            if not partial.endswith(b"\n"):
                continue
            text = partial.decode("utf-8", errors="replace")
            partial = b""
            s = "" if is_announcement(text) else self._strip_prompt(text)
            if not s:
                continue
            lines.append(s)
            if done(s):
                break
        return lines

    def plugin_cmd(self, plugin_id: str, args: str, timeout: float = END_TIMEOUT_S) -> dict:
        """Run `PLUGIN CMD <plugin_id> <args>` and return parse_plugin_reply().

        Reads until the status line, so `timeout` must cover the plugin
        handler (a network request takes far longer than END_TIMEOUT_S)."""
        return parse_plugin_reply(self.command_until_line(
            f"PLUGIN CMD {plugin_id} {args}".rstrip(), is_plugin_status, timeout))

    def wait_for(self, prefixes, timeout: float = ACK_TIMEOUT_S) -> Optional[str]:
        deadline = time.time() + timeout
        while time.time() < deadline:
            resp = self._readline(timeout=1)
            if not resp:
                continue
            s = self._strip_prompt(resp)
            for pref in prefixes:
                if s.startswith(pref):
                    return s
        return None

    def paste(self, cmd: str, body: List[str], terminator: str = "---",
              timeout: float = ACK_TIMEOUT_S) -> List[str]:
        """Run a multiline-paste command (VCARD SET, ATTEST IMPORT, GPG RECV_IMPORT)."""
        self._ser.reset_input_buffer()
        self.send(cmd)
        time.sleep(0.2)
        for line in body:
            self.send(line)
        self.send(terminator)
        return self.collect(timeout=timeout)

    # --- auth --------------------------------------------------------------

    def authenticate(self) -> None:
        """AUTH <pin>; tolerates a build without FEATURE_SECURE_SERIAL."""
        if not self.pin:
            return
        self._ser.reset_input_buffer()
        self.send(f"AUTH {self.pin}")
        deadline = time.time() + 5
        while time.time() < deadline:
            resp = self._readline(timeout=1)
            if not resp:
                continue
            u = self._strip_prompt(resp).upper()
            if "AUTHENTICATED" in u or u.startswith("OK"):
                return
            if "UNKNOWN COMMAND" in u:
                self.secure_serial = False
                return
            if "WRONG" in u or "LOCKED" in u or u.startswith("ERROR"):
                raise RuntimeError(f"AUTH failed: {resp}")
        raise RuntimeError("AUTH timed out (no OK response)")

    def ensure_session(self) -> bool:
        """Log in again if the shell session has ended (locking the badge ends
        it). Probes with `PIN STATUS`, which needs a login and changes nothing.
        \return True if it logged in again."""
        if not self.pin or not self.secure_serial:
            return False
        if not find_line(self.command("PIN STATUS"), "Not authenticated"):
            return False
        self.authenticate()
        return True

    # --- operator prompts (semi-automatic catalog) -------------------------

    @staticmethod
    def note(message: str) -> None:
        print(f"    | {message}")

    @staticmethod
    def prompt(message: str) -> None:
        """Show an instruction and wait for the operator to press Enter."""
        input(f"    > {message}  [Enter to continue] ")

    @staticmethod
    def confirm(message: str) -> bool:
        """Ask the operator a yes/no question; return True on yes."""
        while True:
            ans = input(f"    ? {message}  [y/n] ").strip().lower()
            if ans in ("y", "yes"):
                return True
            if ans in ("n", "no"):
                return False


@dataclass
class Test:
    """One on-device test."""
    id: str
    feature: str
    fn: Callable[[BadgeSerial], None]
    category: str = "auto"           # auto | semi
    frs: str = "-"
    interaction: str = "serial"      # serial|button|host-ctap2|host-ccid|second-badge|visual
    flags: Tuple[str, ...] = field(default_factory=tuple)  # mutating | slow
