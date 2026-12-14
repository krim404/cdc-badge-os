"""Host-side tests for the host-client catalog of the on-device harness and
its serial helpers (no badge, no pyserial, no smart card).

Covers the PLUGIN CMD reply parser and reader, the shell reply collector,
secret redaction, the
confirmation prompt matcher and the Approver thread, the badge reader pick
from `ykman list --readers` and `pkcs11-tool -L`, and the parsing of
`gpg --card-status`.

Run:  pytest tools/tests/
"""

import os
import threading

import pytest

_TOOLS = os.path.join(os.path.dirname(os.path.abspath(__file__)), "..")


@pytest.fixture
def mods(monkeypatch):
    monkeypatch.syspath_prepend(_TOOLS)
    from ondevice import catalog_client, link
    return catalog_client, link


class ScriptedSerial:
    """serial.Serial stand-in: answers a written line with prepared lines."""

    def __init__(self, replies):
        self.replies = dict(replies)
        self.pending = []
        self.sent = []
        self.timeout = None

    def write(self, data):
        line = data.decode().rstrip("\n")
        self.sent.append(line)
        self.pending.extend(self.replies.get(line, []))

    def readline(self):
        return (self.pending.pop(0) + "\r\n").encode() if self.pending else b""

    def flush(self):
        pass

    def reset_input_buffer(self):
        pass


# --- PLUGIN CMD ---------------------------------------------------------------

def test_plugin_reply_lines_and_status(mods):
    _, link = mods
    r = link.parse_plugin_reply(["PLUGIN CMD hello_world words a b", "| alpha", "|",
                                 "I (12) PLG: log line", "| beta", "OK", "| after"])
    assert r == {"lines": ["alpha", "", "beta"], "status": "OK", "ok": True, "truncated": False}


@pytest.mark.parametrize("status,ok,truncated", [
    ("ERR handler -4", False, False),
    ("OK truncated", True, True),
    ("ERR handler 3 truncated", False, True),
    ("ERR no_handler", False, False),
    ("ERROR: Not authenticated. Use AUTH <pin> to login.", False, False),
])
def test_plugin_reply_status_forms(mods, status, ok, truncated):
    _, link = mods
    r = link.parse_plugin_reply(["| usage", status])
    assert (r["status"], r["ok"], r["truncated"]) == (status, ok, truncated)


def test_plugin_reply_without_status(mods):
    _, link = mods
    r = link.parse_plugin_reply(["| half"])
    assert r["status"] is None and not r["ok"] and r["lines"] == ["half"]


def test_reply_line_starting_with_ok_text_is_not_status(mods):
    _, link = mods
    assert not link.is_plugin_status("| OK")
    assert not link.is_plugin_status("OKAY")
    assert link.is_plugin_status("OK")


def test_plugin_cmd_reads_until_status(mods):
    _, link = mods
    badge = link.BadgeSerial()
    badge._ser = ScriptedSerial({"PLUGIN CMD hello_world words alpha beta":
                                 ["> PLUGIN CMD hello_world words alpha beta",
                                  "| alpha", "| beta", "OK", "> "]})
    r = badge.plugin_cmd("hello_world", "words alpha beta", timeout=2)
    assert r["ok"] and r["lines"] == ["alpha", "beta"]
    assert badge._ser.sent == ["PLUGIN CMD hello_world words alpha beta"]


class ChunkSerial:
    """serial.Serial stand-in that returns raw chunks as readline() would: a
    full line, a partial line at a read timeout, or b"" for None (a pause)."""

    def __init__(self, chunks):
        self.chunks = list(chunks)
        self.timeout = None

    def write(self, data):
        pass

    def flush(self):
        pass

    def reset_input_buffer(self):
        pass

    def readline(self):
        return (self.chunks.pop(0) or b"") if self.chunks else b""


def test_collect_waits_for_the_prompt_across_pauses_and_blank_lines(mods, monkeypatch):
    _, link = mods
    monkeypatch.setattr(link, "PROMPT_SETTLE_S", 0.05)
    badge = link.BadgeSerial()
    badge._ser = ChunkSerial([b"> ", b"MEMINFO\r\n", b"-- heap --\r\n", b"\r\n", None, None,
                              b"-- PSRAM --\r\n", b"free 7937940\r\n", b"> "])
    assert badge.command("MEMINFO", timeout=2) == ["MEMINFO", "-- heap --", "-- PSRAM --",
                                                   "free 7937940"]


def test_collect_reads_a_split_line_and_a_line_after_a_blank_line(mods, monkeypatch):
    _, link = mods
    monkeypatch.setattr(link, "PROMPT_SETTLE_S", 0.05)
    badge = link.BadgeSerial()
    badge._ser = ChunkSerial([b"> NVS CLEAR\r\n", b"WARNING: erases\r\n", b"\r\n",
                              b"To proceed, ty", None, b"pe: NVS CLEAR 1A2B\r\n", b"> "])
    assert badge.command("NVS CLEAR", timeout=2) == ["NVS CLEAR", "WARNING: erases",
                                                     "To proceed, type: NVS CLEAR 1A2B"]


def test_command_until_keeps_the_armor_blank_line(mods):
    _, link = mods
    badge = link.BadgeSerial()
    badge._ser = ChunkSerial([b"> GPG EXPORT\r\n", b"-----BEGIN PGP PUBLIC KEY BLOCK-----\r\n",
                              b"\r\n", b"mDMEZ", None, b"abc\r\n", b"=AbCd\r\n",
                              b"-----END PGP PUBLIC KEY BLOCK-----\r\n", b"> "])
    assert badge.command_until("GPG EXPORT", "END PGP", timeout=2) == [
        "GPG EXPORT", "-----BEGIN PGP PUBLIC KEY BLOCK-----", "", "mDMEZabc", "=AbCd",
        "-----END PGP PUBLIC KEY BLOCK-----"]


class PromptSerial(ChunkSerial):
    """ChunkSerial that answers a written line with its prepared chunks."""

    def __init__(self, replies):
        super().__init__([])
        self.replies = replies
        self.sent = []

    def write(self, data):
        line = data.decode().rstrip("\n")
        self.sent.append(line)
        self.chunks.extend(self.replies.get(line, []))


@pytest.mark.parametrize("probe,relogin", [
    ([b"> PIN STATUS\r\n", b"ERROR: Not authenticated. Use AUTH <pin> to login.\r\n", b"> "], True),
    ([b"> PIN STATUS\r\n", b"Retries: 8\r\n", b"> "], False),
])
def test_ensure_session_logs_in_only_after_a_session_end(mods, monkeypatch, probe, relogin):
    _, link = mods
    monkeypatch.setattr(link, "PROMPT_SETTLE_S", 0.05)
    badge = link.BadgeSerial(pin="1234")
    badge._ser = PromptSerial({"PIN STATUS": probe,
                               "AUTH 1234": [b"> AUTH ****\r\n", b"OK: Authenticated\r\n", b"> "]})
    assert badge.ensure_session() is relogin
    assert badge._ser.sent == (["PIN STATUS", "AUTH 1234"] if relogin else ["PIN STATUS"])


def test_redact_hides_every_secret(mods):
    _, link = mods
    text = "WIFI CONNECT qa-net s3cret\nSSID: qa-net"
    assert link.redact(text, ("qa-net", "s3cret", None, "")) == "WIFI CONNECT *** ***\nSSID: ***"


# --- prompts and the Approver -------------------------------------------------

def test_is_prompt(mods):
    cc, _ = mods
    prompt = {"name": "ConfirmView", "message": "Sign in\n\nqa.example.com\nqa.user"}
    assert cc.is_prompt(prompt, "qa.example.com")
    assert cc.is_prompt(prompt, None)
    assert not cc.is_prompt(prompt, "other.example")
    assert not cc.is_prompt({"name": "ListView", "title": "qa.example.com"}, "qa.example.com")
    webauthn = {"name": "InfoView", "title": "WebAuthn",
                "text": "Register key\n\nqa.example.com\nqa.user\n\nY: approve  N: deny"}
    assert cc.is_prompt(webauthn, "qa.example.com")
    assert not cc.is_prompt(webauthn, None)
    assert not cc.is_prompt(webauthn, "other.example")


class FakeAgent:
    """Shows a prompt for `polls` view requests, closed by the first Y."""

    def __init__(self, polls_before_prompt=2):
        self.polls = 0
        self.prompt_at = polls_before_prompt
        self.open = False
        self.pressed = []
        self.lock = threading.Lock()

    def view(self):
        with self.lock:
            self.polls += 1
            if self.polls == self.prompt_at:
                self.open = True
            top = ({"name": "ConfirmView", "message": "Register\n\nqa.example.com"}
                   if self.open else {"name": "ListView"})
            return {"top": top}

    def press(self, spec):
        with self.lock:
            self.pressed.append(spec)
            self.open = False


def test_approver_presses_y_once_per_prompt(mods):
    cc, _ = mods
    agent = FakeAgent()
    with cc.Approver(agent, "qa.example.com", poll_s=0.01) as approver:
        threading.Event().wait(0.2)
    assert agent.pressed == ["Y"] and approver.approvals == 1


def test_approver_ignores_other_prompts(mods):
    cc, _ = mods
    agent = FakeAgent()
    with cc.Approver(agent, "another.example", poll_s=0.01):
        threading.Event().wait(0.1)
    assert agent.pressed == []


def test_approver_reraises_thread_error(mods):
    cc, _ = mods

    class Broken(FakeAgent):
        def view(self):
            raise OSError("port gone")

    with pytest.raises(OSError):
        with cc.Approver(Broken(), None, poll_s=0.01):
            threading.Event().wait(0.05)


# --- ykman and gpg output -----------------------------------------------------

def test_pick_reader(mods):
    cc, _ = mods
    assert cc.pick_reader("Yubico YubiKey OTP+FIDO+CCID\nCDC BadgeV1\n") == "CDC BadgeV1"
    assert cc.pick_reader("Yubico YubiKey OTP+FIDO+CCID\n") is None


CARD_STATUS = """Reader ...........: CDC BadgeV1
Application ID ...: D276000124010304BA75501000000000
Application type .: OpenPGP
Signature key ....: A88F A2BB B450 CB1E 3A20  A170 ABC0 15BA 827C 44E0
      created ....: 2026-12-01 10:00:00
Encryption key....: E487 CB0B B44C 6708 857A  2CCF 38F1 4AB4 9DCE F583
Authentication key: [none]
"""


def test_card_status_parsing(mods):
    cc, _ = mods
    assert cc.card_reader(CARD_STATUS) == "CDC BadgeV1"
    assert cc.card_fingerprints(CARD_STATUS) == {
        "sig": "A88FA2BBB450CB1E3A20A170ABC015BA827C44E0",
        "dec": "E487CB0BB44C6708857A2CCF38F14AB49DCEF583",
    }
    assert cc.card_reader("no card") is None


PKCS11_LIST = """Available slots:
Slot 0 (0x0): Yubico YubiKey OTP+FIDO+CCID 00 00
  token label        : YubiKey PIV #123
Slot 1 (0x4): CDC BadgeV1 01 00
  token state:   uninitialized
  token label        : PIV_II
Slot 2 (0x8): CDC BadgeV1 02 00
  (empty)
"""


def test_pkcs11_badge_slot(mods):
    cc, _ = mods
    assert cc.pkcs11_badge_slot(PKCS11_LIST) == {"id": "0x4", "token": True}
    assert cc.pkcs11_badge_slot("Slot 0 (0x0): CDC BadgeV1\n  (empty)\n") == {"id": "0x0",
                                                                             "token": False}
    assert cc.pkcs11_badge_slot("Available slots:\nNo slots.\n") is None


def test_missing_patterns(mods):
    cc, _ = mods
    lines = ["=== USB Services (5) ===", "cdc    on   IN:1 OUT:1", "Endpoints: IN 4/6 OUT 3/6"]
    assert cc.missing_patterns(lines, [r"^cdc\s+on\b", r"^Endpoints: IN"]) == []
    assert cc.missing_patterns(lines, [r"^fido2\s+on\b"]) == [r"^fido2\s+on\b"]


def test_shell_checks_are_safe(mods):
    """The sweep never sends a confirmation token or a restart."""
    cc, _ = mods
    for cmd, patterns in cc.SHELL_CHECKS:
        assert not {"CONFIRM", "YES", "FORGET", "REBOOT", "BOOTLOADER"} & set(cmd.split())
        assert patterns


def test_hmac_sha1_vector(mods):
    cc, _ = mods
    # RFC 2202 test case 2 key "Jefe" in base32.
    assert cc._hmac_sha1("JJSWMZI", b"what do ya want for nothing?") == \
        "effcdf6ae5eb2fa2d27416d5f184df9c259a7c79"
