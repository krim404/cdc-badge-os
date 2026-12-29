"""On-device tests with real host clients (QA layer 1).

Drives the badge the way host programs do: python-fido2 over the CTAPHID
interface, GnuPG and ykman over PC/SC (CCID), the serial shell and plugin
commands. A user presence prompt on the badge is answered with DBG KEY Y and a
locked badge is unlocked with the keypad, so these tests run without a person
at the badge on the agent firmware (cdc_badge_agent). On a firmware without
DBG, a test that needs a confirmation on the badge is skipped.

Secrets come from the environment only and are never printed: the badge PIN
from BADGE_PIN (it is also the FIDO2 ClientPIN and the PIV PIN), the OpenPGP
user PIN from BADGE_PW1 (else the documented default 123456), the WiFi network
from BADGE_WIFI_SSID and BADGE_WIFI_PASS.

Host programs: python-fido2 (pip), gpg 2.2+, ykman 5, pkcs11-tool (OpenSC). A
missing program skips its tests.
"""

import base64
import hashlib
import hmac
import json
import os
import re
import shutil
import subprocess
import threading
import time
from typing import List, Optional

from .agent import Agent, AgentError, decode_event, events_since
from .catalog_auto import _gpg_reset, _totp, _uif_modes
from .link import (BadgeSerial, CheckError, SkipTest, Test, find_line, is_plugin_status, joined,
                   match_line, redact, require)

# Relying party of the FIDO2 tests; the credential is deleted afterwards.
QA_ORIGIN = "https://qa.example.com"
QA_RP_ID = "qa.example.com"
QA_USER_NAME = "qa.user"
AAGUID_PREFIX = bytes.fromhex("cdcbad6e")
# Default OpenPGP user PIN (website guide/gpg-getting-started.md).
OPENPGP_PW1_DEFAULT = "123456"
# Factory PIV management key (website dev/proto/piv.md#management-key); public.
PIV_DEFAULT_MGMT_KEY = "010203040506070801020304050607080102030405060708"
PIV_TEST_SLOT = "9e"
OATH_ISSUER = "QA"
OATH_NAME = "qa-totp"
OATH_RENAMED = "qa-renamed"
OATH_TOUCH = "qa-touch"
OATH_TOUCH_RENAMED = "qa-touch-renamed"
OATH_PASSWORD = "qa-password"
OATH_SECRET = "JBSWY3DPEHPK3PXP"
APPROVE_POLL_S = 0.3
APPROVE_GONE_TIMEOUT_S = 5.0
# A prompt takes Y only after ConfirmView::PROMPT_MIN_SHOWN_MS.
PROMPT_MIN_SHOWN_S = 1.5
CLIENT_TIMEOUT_S = 60
WIFI_CONNECT_TIMEOUT_S = 40
WIFI_POLL_S = 2.0
PLUGIN_WITH_CMD = "hello_world"
WIFI_ADDRESS_RE = r"\b\d{1,3}\.\d{1,3}\.\d{1,3}\.\d{1,3}\b"


# --- pure helpers (host-tested in tools/tests/test_catalog_client.py) -------

def is_prompt(top: dict, needle: Optional[str]) -> bool:
    """True when the DBG VIEW top entry is a prompt that Y answers and whose
    text contains `needle`: a ConfirmView (any one for needle None) or an
    InfoView with Yes/No callbacks such as the FIDO2 "WebAuthn" prompt,
    which only matches with a needle."""
    if top.get("name") == "ConfirmView":
        return needle is None or needle in top.get("text", "")
    if top.get("name") == "InfoView":
        return needle is not None and needle in top.get("text", "")
    return False


def pick_reader(readers_text: str) -> Optional[str]:
    """Return the badge reader from `ykman list --readers` output, else None."""
    for line in readers_text.splitlines():
        if "badge" in line.lower():
            return line.strip()
    return None


def card_fingerprints(card_status: str) -> dict:
    """Return the SIG/DEC/AUT fingerprints (upper hex, no blanks) from the
    human-readable `gpg --card-status` output; a missing key is absent."""
    keys = {"Signature key": "sig", "Encryption key": "dec", "Authentication key": "aut"}
    out = {}
    for line in card_status.splitlines():
        label, _, value = line.partition(":")
        role = keys.get(label.strip(" ."))
        fpr = re.sub(r"\s", "", value).upper()
        if role and re.fullmatch(r"[0-9A-F]{40}", fpr):
            out[role] = fpr
    return out


def card_reader(card_status: str) -> Optional[str]:
    """Return the value of the Reader line of `gpg --card-status`."""
    for line in card_status.splitlines():
        label, _, value = line.partition(":")
        if label.strip(" .") == "Reader":
            return value.strip()
    return None


class Approver:
    """Context manager that answers confirmation prompts on the badge.

    While active, a thread polls DBG VIEW and presses Y once per prompt that
    matches `needle` (see is_prompt), then waits until the prompt is gone.
    `approvals` counts the presses; an unexpected error of the thread is
    raised again when the block ends."""

    def __init__(self, agent, needle: Optional[str], poll_s: float = APPROVE_POLL_S):
        self._agent = agent
        self._needle = needle
        self._poll_s = poll_s
        self._stop = threading.Event()
        self._thread = threading.Thread(target=self._run, daemon=True)
        self._error: Optional[BaseException] = None
        self.approvals = 0

    def __enter__(self) -> "Approver":
        self._thread.start()
        return self

    def __exit__(self, *exc) -> None:
        self._stop.set()
        self._thread.join()
        if self._error is not None and exc[0] is None:
            raise self._error

    def _top(self) -> Optional[dict]:
        try:
            return self._agent.view()["top"]
        except AgentError:
            return None  # viewstack_busy and similar: try again at the next poll

    def _run(self) -> None:
        try:
            while not self._stop.is_set():
                top = self._top()
                if top is not None and is_prompt(top, self._needle):
                    self._stop.wait(PROMPT_MIN_SHOWN_S)
                    self._agent.press("Y")
                    self.approvals += 1
                    deadline = time.time() + APPROVE_GONE_TIMEOUT_S
                    while time.time() < deadline and not self._stop.is_set():
                        top = self._top()
                        if top is not None and not is_prompt(top, self._needle):
                            break
                        self._stop.wait(self._poll_s)
                self._stop.wait(self._poll_s)
        except BaseException as exc:  # reported by __exit__
            self._error = exc


# --- badge side helpers ----------------------------------------------------

def _agent(b: BadgeSerial) -> Agent:
    """Agent on the open link, the badge unlocked in its main menu (rescue
    chord, then the PIN), so no other prompt is open; SkipTest without DBG."""
    agent = Agent(link=b, pin=b.pin)
    try:
        agent.state()
    except AgentError as exc:
        raise SkipTest(f"needs the agent firmware for confirmations on the badge ({exc})")
    agent.home()
    return agent


def _run(cmd: List[str]) -> subprocess.CompletedProcess:
    return subprocess.run(cmd, capture_output=True, text=True, timeout=CLIENT_TIMEOUT_S)


def _require_tool(name: str) -> None:
    if shutil.which(name) is None:
        raise SkipTest(f"host program '{name}' not installed")


def _release_card() -> None:
    """Stop the scdaemon of the default GnuPG home; it holds the card exclusively."""
    if shutil.which("gpgconf"):
        _run(["gpgconf", "--kill", "scdaemon"])


# --- FIDO2 (python-fido2 over USB HID) -------------------------------------

def _ctap_device():
    try:
        from fido2.ctap2 import Ctap2
        from fido2.hid import CtapHidDevice
    except ImportError:
        raise SkipTest("python-fido2 not installed (pip install fido2)")
    for dev in CtapHidDevice.list_devices():
        product = (dev.descriptor.product_name or "").lower()
        if "badge" in product or bytes(Ctap2(dev).info.aaguid).startswith(AAGUID_PREFIX):
            return dev
    raise CheckError("no CTAPHID device of the badge found")


def test_fido2_info(b: BadgeSerial) -> None:
    from fido2.ctap2 import Ctap2
    info = Ctap2(_ctap_device()).info
    require("FIDO_2_1" in info.versions, f"versions: {info.versions}")
    require(bytes(info.aaguid).startswith(AAGUID_PREFIX), f"AAGUID {bytes(info.aaguid).hex()}")
    for option in ("rk", "clientPin", "credMgmt", "largeBlobs"):
        require(option in info.options, f"getInfo option {option} missing: {info.options}")
    require(info.options["clientPin"] is True, "no ClientPIN set (the badge PIN is the ClientPIN)")
    require("largeBlobKey" in info.extensions, f"extensions: {info.extensions}")
    require(info.pin_uv_protocols, "no pinUvAuthProtocols")


def _pin_interaction(pin: str):
    """python-fido2 UserInteraction that answers PIN requests with `pin`."""
    from fido2.client import UserInteraction

    class PinInteraction(UserInteraction):
        def request_pin(self, permissions, rp_id):
            return pin

    return PinInteraction()


def _credman(dev, pin: str):
    from fido2.ctap2 import ClientPin, Ctap2, CredentialManagement
    ctap = Ctap2(dev)
    client_pin = ClientPin(ctap)
    token = client_pin.get_pin_token(pin, ClientPin.PERMISSION.CREDENTIAL_MGMT)
    return CredentialManagement(ctap, client_pin.protocol, token)


def _qa_credential_ids(credman) -> list:
    """Credential ids the badge stores for the QA relying party."""
    from fido2.ctap2 import CredentialManagement
    result = CredentialManagement.RESULT
    rp_hash = hashlib.sha256(QA_RP_ID.encode()).digest()
    if not any(rp.get(result.RP_ID_HASH) == rp_hash for rp in credman.enumerate_rps()):
        return []
    return [c[result.CREDENTIAL_ID]["id"] for c in credman.enumerate_creds(rp_hash)]


def test_fido2_flow(b: BadgeSerial) -> None:
    """Register a discoverable credential with PIN (UV), sign in three times
    (plain, largeBlob write, largeBlob read) with a rising signCount, find and
    delete it with credential management."""
    from fido2.client import DefaultClientDataCollector, Fido2Client
    from fido2.server import Fido2Server
    from fido2.webauthn import (PublicKeyCredentialRpEntity, PublicKeyCredentialUserEntity,
                                ResidentKeyRequirement, UserVerificationRequirement)

    require(b.pin, "needs BADGE_PIN")
    agent = _agent(b)
    dev = _ctap_device()
    client = Fido2Client(dev, DefaultClientDataCollector(QA_ORIGIN), _pin_interaction(b.pin))
    server = Fido2Server(PublicKeyCredentialRpEntity(id=QA_RP_ID, name="CDC QA"))
    user = PublicKeyCredentialUserEntity(id=os.urandom(16), name=QA_USER_NAME,
                                         display_name="QA User")
    uv = UserVerificationRequirement.REQUIRED
    cred_id = None
    try:
        options, state = server.register_begin(
            user, resident_key_requirement=ResidentKeyRequirement.REQUIRED,
            user_verification=uv, extensions={"largeBlob": {"support": "required"}})
        with Approver(agent, QA_RP_ID) as approver:
            reg = client.make_credential(options.public_key)
        require(approver.approvals == 1, f"{approver.approvals} confirmations for one registration")
        cred = server.register_complete(state, reg).credential_data
        cred_id = cred.credential_id
        require(reg.client_extension_results.large_blob.supported,
                "largeBlob not supported for the new credential")

        counters = []
        blob = b"cdc-qa-largeblob-" + os.urandom(8)
        for ext in (None, {"largeBlob": {"write": blob}}, {"largeBlob": {"read": True}}):
            options, state = server.authenticate_begin([cred], user_verification=uv,
                                                       extensions=ext)
            with Approver(agent, QA_RP_ID):
                resp = client.get_assertion(options.public_key).get_response(0)
            server.authenticate_complete(state, [cred], resp)
            counters.append(resp.response.authenticator_data.counter)
            large_blob = resp.client_extension_results.large_blob
            if ext and "write" in ext["largeBlob"]:
                require(large_blob and large_blob.written, "largeBlob write not confirmed")
            if ext and "read" in ext["largeBlob"]:
                require(large_blob and large_blob.blob == blob, "largeBlob read back differs")
        require(counters == sorted(counters) and counters[0] < counters[-1],
                f"signCount did not increase: {counters}")

        ids = _qa_credential_ids(_credman(dev, b.pin))
        require(cred_id in ids,
                f"credential management does not list the new credential ({len(ids)} for the RP)")
    finally:
        if cred_id is not None:
            credman = _credman(dev, b.pin)
            credman.delete_cred({"type": "public-key", "id": cred_id})
            require(cred_id not in _qa_credential_ids(credman),
                    "credential still listed after deleteCredential")


# --- OpenPGP card (GnuPG over PC/SC) ---------------------------------------

def _gpg_export(b: BadgeSerial) -> str:
    """Output of GPG EXPORT; with a touch policy on the signature key the
    export is confirmed on the badge first."""
    if _uif_modes(b.command("GPG UIF")).get("SIG") == "OFF":
        return joined(b.command_until("GPG EXPORT", "END PGP", timeout=10))
    asked = b.command_until("GPG EXPORT", "Confirm the export", timeout=10)
    require(find_line(asked, "Confirm the export"), f"GPG EXPORT did not ask: {joined(asked)}")
    time.sleep(PROMPT_MIN_SHOWN_S)
    return joined(b.command_until("DBG KEY Y", "END PGP", timeout=10))


def test_gpg_card(b: BadgeSerial) -> None:
    """gpg --card-status finds the badge; sign/verify and encrypt/decrypt
    with the card keys and PW1. Generates a key first when none exists and
    resets GPG afterwards in that case."""
    _require_tool("gpg")
    from gpg_card_test import CardTest  # tools/ is on sys.path (run.py, agent.py)

    agent = _agent(b)
    generated = False
    if not find_line(b.command("GPG STATUS", timeout=8), "User-ID:"):
        b.command("GPG GENERATE 1 qa@cdc-badge.test", timeout=30)
        generated = True
    pw1 = os.environ.get("BADGE_PW1") or OPENPGP_PW1_DEFAULT
    _release_card()
    card = CardTest()
    try:
        exported = _gpg_export(b)
        require("BEGIN PGP PUBLIC KEY BLOCK" in exported, "GPG EXPORT gave no armored key")
        armored = exported[exported.index("-----BEGIN"):] + "\n"
        imp = card.gpg("--import", input_bytes=armored.encode())
        require(imp.returncode == 0, f"gpg --import failed: {imp.stderr.decode()[-200:]}")
        status = card.gpg("--card-status")
        text = status.stdout.decode(errors="replace")
        require(status.returncode == 0 and "OpenPGP" in text, "gpg --card-status found no card")
        reader = card_reader(text) or ""
        require("badge" in reader.lower(), f"card reader is not the badge: {reader}")
        fprs = card_fingerprints(text)
        require(set(fprs) == {"sig", "dec", "aut"}, f"card keys: {sorted(fprs)}")
        listed = card.gpg("--list-keys", "--with-colons").stdout.decode(errors="replace")
        require(fprs["sig"] in listed, "card signature key does not match GPG EXPORT")

        msg = b"cdc-badge qa layer 1\n"
        with Approver(agent, None):
            sig = card.gpg("--armor", "-u", fprs["sig"], "--detach-sign", pw=pw1, input_bytes=msg)
        require(sig.returncode == 0, f"signing failed: {sig.stderr.decode()[-200:]}")
        sig_path = os.path.join(card.home, "m.sig")
        with open(sig_path, "wb") as fh:
            fh.write(sig.stdout)
        ver = card.gpg("--verify", sig_path, "-", input_bytes=msg)
        require(b"Good signature" in ver.stderr, "signature does not verify")
        ct = card.gpg("--armor", "--trust-model", "always", "--encrypt",
                      "--recipient", fprs["sig"], input_bytes=msg)
        require(ct.returncode == 0, f"encryption failed: {ct.stderr.decode()[-200:]}")
        with Approver(agent, None):
            pt = card.gpg("--decrypt", pw=pw1, input_bytes=ct.stdout)
        require(pt.stdout == msg, f"decryption failed: {pt.stderr.decode()[-200:]}")
    finally:
        card.cleanup()
        if generated:
            _gpg_reset(b)


# --- OATH and PIV (ykman over PC/SC) ---------------------------------------

def _ykman_reader() -> str:
    _require_tool("ykman")
    _release_card()
    out = _run(["ykman", "list", "--readers"])
    reader = pick_reader(out.stdout)
    if reader is None:
        raise CheckError(f"no badge reader in `ykman list --readers`: {out.stdout.strip()}")
    return reader


def _ykman(reader: str, *args: str) -> str:
    """Run ykman on the badge reader; raise CheckError on a non-zero exit."""
    r = _run(["ykman", "--reader", reader, *args])
    if r.returncode != 0:
        output = (r.stderr or r.stdout).strip()[-300:]
        raise CheckError(f"ykman {' '.join(args[:3])} failed: {output}")
    return r.stdout


def test_ykman_oath(b: BadgeSerial) -> None:
    """Add a TOTP account over CCID, compare its code with the host, replace,
    rename and delete it. Every change of a stored account and setting the
    first access key wait for a confirmation on the badge."""
    agent = _agent(b)
    reader = _ykman_reader()
    info = _ykman(reader, "oath", "info")
    if re.search(r"Password protection:\s*enabled", info):
        raise SkipTest("the OATH applet has an access key; ykman would ask for it")
    full, renamed = f"{OATH_ISSUER}:{OATH_NAME}", f"{OATH_ISSUER}:{OATH_RENAMED}"
    touch, touch_renamed = f"{OATH_ISSUER}:{OATH_TOUCH}", f"{OATH_ISSUER}:{OATH_TOUCH_RENAMED}"
    password_set = False
    try:
        _ykman(reader, "oath", "accounts", "add", "-f", "-i", OATH_ISSUER,
               OATH_NAME, OATH_SECRET)
        require(full in _ykman(reader, "oath", "accounts", "list"), "added account not listed")
        before = int(time.time())
        code = _ykman(reader, "oath", "accounts", "code", "-s", full).strip()
        after = int(time.time())
        accepted = {_totp(OATH_SECRET, t, digits=6) for t in (before, after)}
        require(code in accepted, f"TOTP mismatch: badge {code}, host {sorted(accepted)}")
        with Approver(agent, full) as approver:
            _ykman(reader, "oath", "accounts", "add", "-f", "-i", OATH_ISSUER,
                   OATH_NAME, OATH_SECRET)
        require(approver.approvals > 0, "an account was replaced without a confirmation")
        with Approver(agent, renamed) as approver:
            _ykman(reader, "oath", "accounts", "rename", "-f", full, renamed)
        require(approver.approvals > 0, "an account was renamed without a confirmation")
        listed = _ykman(reader, "oath", "accounts", "list")
        require(renamed in listed and full not in listed, f"rename not applied: {listed.strip()}")

        _ykman(reader, "oath", "accounts", "add", "-f", "-t", "-i", OATH_ISSUER,
               OATH_TOUCH, OATH_SECRET)
        with Approver(agent, OATH_TOUCH_RENAMED) as approver:
            _ykman(reader, "oath", "accounts", "rename", "-f", touch, touch_renamed)
        require(approver.approvals > 0, "a touch account was renamed without a confirmation")
        with Approver(agent, None) as approver:
            _ykman(reader, "oath", "access", "change", "-n", OATH_PASSWORD)
        password_set = True
        require(approver.approvals > 0, "the first access key was set without a confirmation")
    finally:
        if password_set:
            _run(["ykman", "--reader", reader, "oath", "access", "change", "-c", "-p", OATH_PASSWORD])
        with Approver(agent, None):
            for name in (renamed, full, touch_renamed, touch):
                _run(["ykman", "--reader", reader, "oath", "accounts", "delete", "-f", name])
    require(OATH_ISSUER + ":" not in _ykman(reader, "oath", "accounts", "list"),
            "QA account still listed after delete")


def test_ykman_otp(b: BadgeSerial) -> None:
    """Program an empty OTP slot with an HMAC-SHA1 key, compare the answers to
    a challenge with the host, once with a confirmation on the badge, and empty
    the slot. Overwriting and emptying the slot wait for a confirmation too."""
    agent = _agent(b)
    reader = _ykman_reader()
    info = _ykman(reader, "otp", "info")
    empty = re.findall(r"Slot (\d):\s*empty", info)
    if not empty:
        raise SkipTest("both OTP slots are in use")
    slot, key, challenge = empty[-1], os.urandom(20), os.urandom(32)
    expected = hmac.new(key, challenge, hashlib.sha1).hexdigest()
    try:
        for options in ((), ("--touch",)):
            with Approver(agent, None) as approver:
                _ykman(reader, "otp", "chalresp", "-f", *options, slot, key.hex())
            require((approver.approvals > 0) == bool(options), "only the second write overwrites the slot")
            with Approver(agent, None) as approver:
                answer = _ykman(reader, "otp", "calculate", slot, challenge.hex()).strip()
            require(answer == expected, f"HMAC mismatch: badge {answer}, host {expected}")
            require((approver.approvals > 0) == bool(options), "touch flag not respected")
    finally:
        with Approver(agent, None):
            _run(["ykman", "--reader", reader, "otp", "delete", "-f", slot])
    require(_ykman(reader, "otp", "info") == info, "OTP slots differ after the test")


def test_ykman_piv(b: BadgeSerial) -> None:
    """ykman piv info; generate a P-256 key in slot 9e with the factory
    management key and read the same public key back. A changed management
    key (age-plugin-yubikey protects it) skips the key part."""
    _agent(b)
    reader = _ykman_reader()
    info = _ykman(reader, "piv", "info")
    require(re.search(r"PIV version:\s*5\.7\.4", info), f"piv info: {info.strip()[:300]}")
    if re.search(r"protected by PIN", info, re.I):
        raise SkipTest("the PIV management key is protected; slot key test needs the default")
    generated = _ykman(reader, "piv", "keys", "generate", "-a", "ECCP256",
                       "-m", PIV_DEFAULT_MGMT_KEY, PIV_TEST_SLOT, "-")
    require("BEGIN PUBLIC KEY" in generated, "piv keys generate printed no public key")
    exported = _ykman(reader, "piv", "keys", "export", PIV_TEST_SLOT, "-")
    require(exported.strip() == generated.strip(), "exported public key differs from generated")


def pkcs11_badge_slot(listing: str) -> Optional[dict]:
    """Return {"id": "0x..", "token": bool} for the badge slot in the output of
    `pkcs11-tool -L`, else None."""
    slot = None
    for line in listing.splitlines():
        header = re.match(r"Slot \d+ \((0x[0-9a-fA-F]+)\):\s*(.*)", line)
        if header:
            if slot is not None:
                break
            if "badge" in header.group(2).lower():
                slot = {"id": header.group(1), "token": False}
        elif slot is not None and line.strip().startswith("token label"):
            slot["token"] = True
    return slot


def test_pkcs11(b: BadgeSerial) -> None:
    """OpenSC finds the PIV token of the badge and lists its public objects."""
    _require_tool("pkcs11-tool")
    _agent(b)
    _release_card()
    slot = pkcs11_badge_slot(_run(["pkcs11-tool", "-L"]).stdout)
    require(slot is not None, "pkcs11-tool -L lists no badge slot")
    require(slot["token"], "the badge slot has no token (PIV applet not seen by OpenSC)")
    r = _run(["pkcs11-tool", "--slot", slot["id"], "--list-objects"])
    require(r.returncode == 0, f"--list-objects failed: {r.stderr.strip()[-200:]}")


# --- serial shell and plugins ----------------------------------------------

# Read-only and rejected commands: (command, regexes that must each match a
# reply line). Lines are prompt-stripped and trimmed. None of these changes
# stored data: the destructive commands appear only without their
# confirmation token, which makes them print the warning.
SHELL_CHECKS = [
    ("NOSUCHCMD", [r"^ERROR: Unknown command 'NOSUCHCMD'$"]),
    ("PING " + "x" * 300, [r"^ERROR: line too long"]),
    ("MEMINFO", [r"^=== Detailed Memory Info ===$"]),
    ("ERROR_LOG", [r"^Error log(: \(empty\)| \(\d+ entries\):)$"]),
    ("GET_DATE", [r"^\d{2}\.\d{2}\.\d{4}$"]),
    ("SET_DATE 31.02.2030", [r"^ERROR: "]),
    ("SET_DATE 01.13.2030", [r"^ERROR: Invalid date values$"]),
    ("SET_DATE abc", [r"^ERROR: Invalid format"]),
    ("SET_DATE 9999999999", [r"^ERROR: Timestamp out of range"]),
    ("SET_TIME 25:00:00", [r"^ERROR: Invalid time values$"]),
    ("SET_TIME noon", [r"^ERROR: Invalid format\. Use HH:MM:SS$"]),
    ("PIN CHANGE 12a4 5678", [r"^ERROR: PIN must be digits only$"]),
    ("PIN CHANGE 1234", [r"^Usage: PIN CHANGE <currentPin> <newPin>$"]),
    ("PIN DURESS 1234", [r"^Usage: PIN DURESS <currentPin> <duressPin>$"]),
    ("NVS READ nosuchns key", [r"^ERROR: Cannot open namespace 'nosuchns'"]),
    ("NVS DEL boot_profile", [r"^ERROR: 'boot_profile' holds security state"]),
    ("NVS CLEAR", [r"^To proceed, type: NVS CLEAR YES$"]),
    ("TR01 INFO", [r"^Chip ID: [0-9A-F]{16}$", r"^RISC-V FW: v\d+\.\d+\.\d+"]),
    ("TR01 RMEM_READ 512", [r"^Usage: TR01 RMEM_READ <slot>$"]),
    ("TR01 ECC_DEL 32", [r"^Usage: TR01 ECC_DEL <slot>$"]),
    ("TR01 WIPE", [r"^To proceed, type: TR01 WIPE CONFIRM$"]),
    ("WIFI TIMEOUT", [r"^\d+ ms$"]),
    ("WIFI TIMEOUT 2999", [r"^Usage: WIFI TIMEOUT \[3000-60000\]$"]),
    ("WIFI ON bogus", [r"^Usage: WIFI ON \[sta\|ap\|sta_ap\]$"]),
    ("WIFI CONNECT " + "s" * 33 + " pw", [r"^ERROR: SSID too long \(max 32\)$"]),
    ("MODULE ENABLE nosuch", [r"^ERROR: Module 'nosuch' not found$"]),
    ("USBSVC LIST", [r"^=== USB Services \(\d+\) ===$", r"^cdc\s+on\b", r"^Endpoints: IN \d+/\d+ OUT"]),
    ("USBSVC ENABLE nosuch", [r"^ERROR: Service 'nosuch' not found"]),
    ("PLUGIN LIST", [r"^\[$", r"^\]$"]),
    ("PLUGIN INFO no_such", [r"^ERR not_found$"]),
    ("PLUGIN START no_such", [r"^ERR start \d+ no_such$"]),
    ("PLUGIN CMD Bad x", [r"^ERR invalid_id$"]),
    ("PLUGIN ABORT", [r"^OK no_upload$"]),
    ("GPIO LIST", [r"^pin lvl ie oe od pu pd func\s+plugin$"]),
    ("GPIO READ 1", [r"^ERR pin_not_allowed$"]),
    ("ADC READ 14", [r"^ERR pin_no_adc1$"]),
    ("I2C SCAN 0", [r"^ERR bus0_reserved$"]),
    ("GPG MYCERT_LIST", [r"^OK: \d+ certifications$"]),
    ("GPG RECV_INFO 250", [r"^ERROR: index not found$"]),
    ("TOTP DEL 999", [r"^ERROR: index not found$"]),
    ("TOTP ADD xotp n JBSWY3DPEHPK3PXP", [r"^ERROR: invalid argument$"]),
    ("PASSWORD GET 99999", [r"^ERROR: slot out of range$"]),
    ("VCARD GET 99", [r"^ERROR: no vCard at id 99$"]),
    ("BACKUP EXPORT", [r"^Usage: BACKUP EXPORT <passphrase>$"]),
    ("VFAT FREE", [r"^Total: \d+ KB, Used: \d+ KB, Free: \d+ KB$"]),
    ("TZ 15", [r"^ERROR: Invalid offset\. Use -12 to \+14 hours$"]),
    ("TZ DST MAYBE", [r"^Usage: TZ DST \[ON\|OFF\]$"]),
    ("BRIGHTNESS 101", [r"^Usage: BRIGHTNESS \[0-100\]$"]),
    ("AUTOSLEEP 61", [r"^Usage: AUTOSLEEP \[0-60\]$"]),
    ("USBSVC UNLOCK_LIMIT 481", [r"^Usage: USBSVC UNLOCK_LIMIT \[0-480\]$"]),
    ("WIFI IP BOGUS", [r"^Usage: WIFI IP \[DHCP \| STATIC <ip> <gateway> <netmask>\]$"]),
    ("WIFI SECURITY BOGUS", [r"^Usage: WIFI SECURITY \[OPEN\|WEP\|WPA\|WPA2\|WPA3\]$"]),
    ("BLE STATUS", [r"^Enabled:\s+(yes|no)$", r"^Connected:\s+(yes|no)$"]),
    ("BEACON STATUS", [r"^Send:\s+(on|off)$", r"^Search:\s+(on|off)$", r"^Name:"]),
    ("BEACON SEARCH MAYBE", [r"^Usage: BEACON SEARCH ON\|OFF$"]),
    ("FAV LIST", [r"^1 ", r"^4 ", r"^OK$"]),
    ("FAV SET 0 main.settings", [r"^ERROR: Slot must be 1-4$"]),
    ("FAV SET 1 qa.no_such_action", [r"^ERROR: No menu action 'qa\.no_such_action'$"]),
    ("FAV ICON 1 qa_no_icon", [r"^ERROR: Unknown icon 'qa_no_icon'$"]),
    ("FAV MOVE 1 UP", [r"^Usage: FAV MOVE <slot> LEFT\|RIGHT$"]),
    ("GPG UIF", [r"^SIG (OFF|CACHED|ON|CACHED_FIXED|FIXED)$", r"^AUT ", r"^OK$"]),
    ("GPG UIF SIG BOGUS", [r"^Usage: GPG UIF "]),
    ("LANG SET qq", [r"^ERR unknown_language$"]),
    ("LANG DOWNLOAD", [r"^ERR missing_code$"]),
    ("LANG SOURCE", [r"^source:\s+https://\S+", r"^catalog:\s+https://\S+/catalog\.json$"]),
    ("LANG SOURCE http://example.com", [r"^ERR invalid_source$"]),
    ("PLUGIN SHOP_SOURCE", [r"^source:\s+https://\S+", r"^catalog:\s+https://\S+/catalog\.json$"]),
    ("PLUGIN SHOP_SOURCE http://example.com", [r"^ERR invalid_source$"]),
    ("PLUGIN SHOP_INSTALL Bad", [r"^ERR invalid_id$"]),
    ("HELP", [r"^TZ\s+Show or set the timezone offset in hours and daylight saving time",
              r"^BRIGHTNESS\s+Show or set the backlight in percent",
              r"^AUTOSLEEP\s+Show or set the lock-screen sleep interval",
              r"^USBSVC\s+USB services: LIST/ENABLE/DISABLE/UNLOCK_LIMIT$",
              r"^UNLOCK_LIMIT \[minutes\]\s+Show or set the USB keep-unlocked limit",
              r"^WIFI\s+WiFi control: .*/IP/SECURITY/",
              r"^IP \[DHCP\|STATIC <ip> <gw> <mask>\]\s+Get or set the IP settings",
              r"^SECURITY \[OPEN\|WEP\|WPA\|WPA2\|WPA3\]\s+Get or set the security",
              r"^BLE\s+Bluetooth: STATUS/ON/OFF$",
              r"^BEACON\s+Beacon: STATUS/ON/OFF/SEARCH/NAME$",
              r"^FAV\s+Favorites of the unlocked screen: LIST/IDS/SET/ICON/MOVE/DEL$",
              r"^IDS\s+List the action ids: id, icon, name$",
              r"^ADD\s+Add a received vCard",
              r"^UIF \[<key> <mode> \[CONFIRM\]\]\s+List or raise the touch policy",
              r"^SHOP_SOURCE \[<https_url>\|default\]\s+Show, set or reset the plugin shop source$",
              r"^SHOP_LIST\s+Load the shop catalog",
              r"^SHOP_INSTALL <id>\s+Install or update a plugin from the shop$",
              r"^SET <code>\s+Switch the UI language",
              r"^SOURCE \[<https_url>\|default\]\s+Show, set or reset the language catalog source$",
              r"^CATALOG\s+Load the language catalog",
              r"^DOWNLOAD <code>\s+Install a language from the catalog"]),
]


def missing_patterns(lines: List[str], patterns: List[str]) -> List[str]:
    """Return the patterns of `patterns` that match no line of `lines`."""
    return [p for p in patterns if not match_line(lines, p)]


def test_shell_sweep(b: BadgeSerial) -> None:
    """Every row of SHELL_CHECKS answers as the code prints it. The wall
    clock is set to the host time afterwards, in case a rejected date was
    taken."""
    failures = []
    try:
        for cmd, patterns in SHELL_CHECKS:
            lines = b.command(cmd, timeout=8)
            missing = missing_patterns(lines, patterns)
            if missing:
                failures.append(f"{cmd[:40]}: no line matches {missing} in {lines[:4]}")
    finally:
        b.command(f"SET_DATE {int(time.time())}")
    require(not failures, "; ".join(failures))


def _hmac_sha1(secret_b32: str, challenge: bytes) -> str:
    key = base64.b32decode(secret_b32 + "=" * (-len(secret_b32) % 8), casefold=True)
    return hmac.new(key, challenge, hashlib.sha1).hexdigest()


def _oath_index(b: BadgeSerial, name: str) -> Optional[str]:
    m = match_line(b.command("TOTP LIST"), rf"^(\d+):\s*{re.escape(name)}\b")
    return m.group(1) if m else None


def test_hotp_chalresp(b: BadgeSerial) -> None:
    """HOTP codes and counters and a challenge-response entry over the shell,
    compared with RFC 4226 and HMAC-SHA1 on the host."""
    hotp, cr = "qa_hotp", "qa_cr"
    try:
        r = b.command(f"TOTP ADD hotp {hotp} {OATH_SECRET} QA 6 30 sha1 5")
        require(find_line(r, "OK"), f"TOTP ADD hotp: {joined(r)}")
        idx = _oath_index(b, hotp)
        require(idx, "HOTP entry not listed")
        for counter in (5, 6):
            g = b.command(f"TOTP GET {idx}")
            m = match_line(g, r"^(\d{6}) \(counter (\d+)\)")
            require(m and int(m.group(2)) == counter, f"HOTP counter {counter}: {joined(g)}")
            expected = _totp(OATH_SECRET, counter * 30, digits=6)
            require(m.group(1) == expected, f"HOTP({counter}) {m.group(1)} != host {expected}")
        r = b.command(f"TOTP ADD cr {cr} {OATH_SECRET}")
        require(find_line(r, "OK"), f"TOTP ADD cr: {joined(r)}")
        challenge = bytes.fromhex("00112233")
        r = b.command(f"CHALRESP {cr} {challenge.hex()}")
        expected = _hmac_sha1(OATH_SECRET, challenge)
        require(find_line(r, expected), f"CHALRESP: {joined(r)} != host {expected}")
    finally:
        for name in (hotp, cr):
            idx = _oath_index(b, name)
            if idx:
                b.command(f"TOTP DEL {idx}")


def test_plugin_cmd(b: BadgeSerial) -> None:
    """PLUGIN CMD reply framing against the hello_world plugin, run from the
    unlocked main menu (a plugin loads only on an unlocked badge). Every call
    must leave the shell session logged in and the view stack unchanged; a
    broken row is recorded and the session restored so the next row runs."""
    agent = _agent(b)
    if not find_line(b.command("PLUGIN LIST", timeout=8), PLUGIN_WITH_CMD):
        raise SkipTest(f"plugin {PLUGIN_WITH_CMD} not installed")
    stack_before = agent.state()["stack"]
    replies, broken = {}, []
    for plugin_id, args in ((PLUGIN_WITH_CMD, "words alpha beta"),
                            (PLUGIN_WITH_CMD, "echo hello qa"),
                            (PLUGIN_WITH_CMD, "nope"),
                            ("no_such_qa_plugin", "x")):
        replies[args] = b.plugin_cmd(plugin_id, args)
        if (replies[args]["status"] or "").startswith("ERR unconfirmed"):
            raise SkipTest(f"confirm the permission page of {PLUGIN_WITH_CMD} on the badge first")
        if find_line(b.command("PLUGIN LIST", timeout=8), "Not authenticated"):
            broken.append(f"{args}: shell session ended")
            b.authenticate()
            agent.home()
            continue
        stack = agent.state()["stack"]
        if stack != stack_before:
            broken.append(f"{args}: view stack {stack_before} became {stack}")
            agent.home()
    r = replies["words alpha beta"]
    require(r["ok"] and r["lines"] == ["alpha", "beta"], f"words: {r}")
    r = replies["echo hello qa"]
    require(r["ok"] and r["lines"] == ["hello qa"], f"echo: {r}")
    r = replies["nope"]
    require(not r["ok"] and r["status"].startswith("ERR handler") and r["lines"],
            f"unknown subcommand: {r}")
    r = replies["x"]
    require(r["status"] is not None and not r["ok"], f"missing plugin: {r}")
    require(not broken, "PLUGIN CMD changed the badge state: " + "; ".join(broken))


def test_wifi_connect(b: BadgeSerial) -> None:
    """Join the QA network from BADGE_WIFI_SSID/BADGE_WIFI_PASS and wait for
    an address. The credentials stay saved for the later network tests."""
    _join_wifi(b)


def _join_wifi(b: BadgeSerial) -> None:
    """WIFI CONNECT with BADGE_WIFI_SSID/BADGE_WIFI_PASS, then wait for an
    address; SkipTest without the variables."""
    ssid, password = os.environ.get("BADGE_WIFI_SSID"), os.environ.get("BADGE_WIFI_PASS")
    if not (ssid and password):
        raise SkipTest("BADGE_WIFI_SSID and BADGE_WIFI_PASS not set")
    if " " in ssid or " " in password:
        raise SkipTest("WIFI CONNECT takes blank-separated arguments; use the WiFi menu")
    secrets = (ssid, password)
    r = b.command(f"WIFI CONNECT {ssid} {password}", timeout=10)
    require(find_line(r, "OK"), "WIFI CONNECT failed: " + redact(joined(r), secrets))
    deadline = time.time() + WIFI_CONNECT_TIMEOUT_S
    status: List[str] = []
    while time.time() < deadline:
        status = b.command("WIFI STATUS", timeout=6)
        if match_line(status, WIFI_ADDRESS_RE):
            return
        time.sleep(WIFI_POLL_S)
    raise CheckError("no address within the timeout: " + redact(joined(status), secrets))


def _wifi_up(b: BadgeSerial) -> bool:
    """Join the QA network unless WiFi has an address already.
    Returns True if this call connected, so the caller turns WiFi off again."""
    if match_line(b.command("WIFI STATUS", timeout=6), WIFI_ADDRESS_RE):
        return False
    _join_wifi(b)
    return True


# --- WiFi settings of the saved network (WIFI IP, WIFI SECURITY) -----------

# TEST-NET-1 (RFC 5737): a static address no network hands out.
WIFI_TEST_STATIC = "STATIC 192.0.2.10 192.0.2.1 255.255.255.0"
# Settable security types and the one the test switches to; a type the shell
# prints but cannot set (WPA/WPA2, WPA2-E, ...) and OPEN are only read.
WIFI_SECURITY_SWAP = {"WEP": "WPA2", "WPA": "WPA2", "WPA2": "WPA", "WPA3": "WPA2"}
WIFI_CHANGE_REPLY = r"^(OK|ERROR: Connection failed)"


def _wifi_setting(b: BadgeSerial, cmd: str, pattern: str) -> str:
    m = match_line(b.command(cmd), pattern)
    require(m, f"{cmd} printed no value")
    return m.group(1)


def _wifi_ip(b: BadgeSerial) -> str:
    return _wifi_setting(b, "WIFI IP", r"^(DHCP|STATIC \S+ \S+ \S+)$")


def _wifi_security(b: BadgeSerial) -> str:
    return _wifi_setting(b, "WIFI SECURITY", r"^([A-Z0-9/-]+)$")


def test_wifi_settings(b: BadgeSerial) -> None:
    """WIFI IP and WIFI SECURITY of the saved network: read, change, read
    back, refuse bad input, restore. A change reconnects; the address comes
    back afterwards, or WiFi is switched off when it was not connected."""
    if find_line(b.command("WIFI IP"), "No saved WiFi configuration"):
        raise SkipTest("no saved network; run L-WIFI first")
    orig_ip, orig_sec = _wifi_ip(b), _wifi_security(b)
    was_connected = bool(match_line(b.command("WIFI STATUS", timeout=6), WIFI_ADDRESS_RE))
    for cmd, refused in (("WIFI IP BOGUS", r"^Usage: WIFI IP "),
                         ("WIFI IP STATIC 1.2.3 1.2.3.4 255.255.255.0", r"^ERROR: Invalid address"),
                         ("WIFI SECURITY BOGUS", r"^Usage: WIFI SECURITY ")):
        r = b.command(cmd)
        require(match_line(r, refused), f"{cmd} not refused: {joined(r)}")
    require(_wifi_ip(b) == orig_ip, "a refused WIFI IP changed the setting")
    if orig_sec == "OPEN":
        r = b.command("WIFI SECURITY WPA2")
        require(match_line(r, r"^ERROR: WPA2 needs a password"), f"WPA2 without password: {joined(r)}")
    new_ip = "DHCP" if orig_ip != "DHCP" else WIFI_TEST_STATIC
    new_sec = WIFI_SECURITY_SWAP.get(orig_sec)
    try:
        r = b.command(f"WIFI IP {new_ip}", timeout=10)
        require(match_line(r, WIFI_CHANGE_REPLY), f"WIFI IP {new_ip}: {joined(r)}")
        require(_wifi_ip(b) == new_ip, f"WIFI IP did not read back {new_ip}")
        if new_sec:
            r = b.command(f"WIFI SECURITY {new_sec}", timeout=10)
            require(match_line(r, WIFI_CHANGE_REPLY), f"WIFI SECURITY {new_sec}: {joined(r)}")
            require(_wifi_security(b) == new_sec, f"WIFI SECURITY did not read back {new_sec}")
        else:
            b.note(f"security {orig_sec} cannot be set back from the shell; only read")
    finally:
        b.command(f"WIFI IP {orig_ip}", timeout=10)
        if new_sec:
            b.command(f"WIFI SECURITY {orig_sec}", timeout=10)
    require((_wifi_ip(b), _wifi_security(b)) == (orig_ip, orig_sec), "WiFi settings not restored")
    if not was_connected:
        b.command("WIFI OFF")
        return
    deadline = time.time() + WIFI_CONNECT_TIMEOUT_S
    while not match_line(b.command("WIFI STATUS", timeout=6), WIFI_ADDRESS_RE):
        require(time.time() < deadline, "no address after restoring the WiFi settings")
        time.sleep(WIFI_POLL_S)


# --- favorites of the unlocked screen (FAV) --------------------------------

FAV_SLOTS = 4
# Pixel rows of the tile row of the unlocked screen: TILE_Y to TILE_Y + TILE_H
# in components/cdc_os_ui/src/views/UnlockedView.cpp.
FAV_TILE_ROWS = range(64, 106)
FAV_REFRESH_TIMEOUT_S = 5.0
FAV_POLL_S = 0.3
FAV_ICON_OWN = "own"
FAV_ICON_NONE = "-"
FAV_TEST_ICON = "heart"
FAV_PICK_ICON = "star"


def parse_fav_list(lines: List[str]) -> Optional[list]:
    """Slots of FAV LIST, slot 1 first: (id, icon) or None for an empty slot;
    None without every slot or without the closing OK."""
    slots = {}
    for line in lines:
        m = re.match(r"^(\d) (\S+)(?: (\S+))?$", line.strip())
        if m:
            empty = m.group(2) == FAV_ICON_NONE and m.group(3) is None
            slots[int(m.group(1))] = None if empty else (m.group(2), m.group(3))
    if sorted(slots) != list(range(1, FAV_SLOTS + 1)) or "OK" not in (l.strip() for l in lines):
        return None
    return [slots[i] for i in range(1, FAV_SLOTS + 1)]


def parse_fav_ids(lines: List[str]) -> Optional[dict]:
    """Action id to (icon, name) from FAV IDS; None without the closing OK."""
    ids = {}
    for line in lines:
        m = re.match(r"^([\w-]+[.:][\w.:-]+) (\S+)(?: (.*))?$", line.strip())
        if m:
            ids[m.group(1)] = (m.group(2), m.group(3) or "")
    return ids if "OK" in (l.strip() for l in lines) else None


def tile_rows(frame) -> bytes:
    """Bytes of the tile row of an unlocked-screen frame."""
    return b"".join(frame.data[y * frame.stride:(y + 1) * frame.stride]
                    for y in FAV_TILE_ROWS if y < frame.height)


def _fav_ok(b: BadgeSerial, cmd: str) -> None:
    r = b.command(cmd)
    require("OK" in (l.strip() for l in r), f"{cmd}: {joined(r)}")


def _fav_refused(b: BadgeSerial, cmd: str, pattern: str) -> None:
    r = b.command(cmd)
    require(match_line(r, pattern), f"{cmd} not refused as expected: {joined(r)}")


def _check_favorites(b: BadgeSerial, agent: Agent, expected: list) -> None:
    """FAV LIST and the favorites of the unlocked screen, which must still
    be on top, equal `expected`."""
    listed = parse_fav_list(b.command("FAV LIST"))
    require(listed == expected, f"FAV LIST {listed}, expected {expected}")
    top = agent.view()["top"]
    require(top["name"] == "UnlockedView", f"the unlocked screen was left for {top['name']}")
    shown = [slot[0] if slot else "" for slot in expected]
    favorites = top.get("favorites", "").split(",")
    require(favorites == shown, f"unlocked screen favorites {favorites}, expected {shown}")


def _await_tile_change(agent: Agent, before: bytes) -> None:
    """Wait until the panel shows other tiles than `before` (live refresh)."""
    deadline = time.time() + FAV_REFRESH_TIMEOUT_S
    while tile_rows(agent.screen()) == before:
        require(time.time() < deadline,
                f"the tiles were not redrawn within {FAV_REFRESH_TIMEOUT_S} s of the change")
        time.sleep(FAV_POLL_S)


def _restore_favorites(b: BadgeSerial, slots: list) -> None:
    for number, slot in enumerate(slots, start=1):
        if slot is None:
            b.command(f"FAV DEL {number}")
        else:
            icon = "" if slot[1] == FAV_ICON_NONE else f" {slot[1]}"
            b.command(f"FAV SET {number} {slot[0]}{icon}")


def test_favorites(b: BadgeSerial) -> None:
    """FAV IDS/LIST/SET/ICON/MOVE/DEL on the unlocked screen: each change
    shows in FAV LIST and in the favorites of DBG VIEW while the unlocked
    screen stays on top, the first one also on the panel; unknown actions and
    icons, an action without an icon, a bad slot and an edge move are
    refused. The slots are restored."""
    agent = _agent(b)
    agent.tap("N")
    require(agent.view()["top"]["name"] == "UnlockedView", "N did not lead to the unlocked screen")
    orig = parse_fav_list(b.command("FAV LIST"))
    require(orig is not None, "FAV LIST did not list every slot")
    ids = parse_fav_ids(b.command("FAV IDS", timeout=8))
    require(ids, "FAV IDS listed no action")
    lost = [slot[0] for slot in orig if slot and slot[0] not in ids]
    if lost:
        raise SkipTest(f"slots hold actions this badge lacks ({lost}); they could not be restored")
    plugins = [i for i in ids if i.startswith("plugin:")]
    require(all(ids[i][0] == FAV_ICON_OWN for i in plugins), "a plugin action has no icon 'own'")
    first = orig[0][0] if orig[0] else None
    builtin = next((i for i, (icon, _) in ids.items() if ":" not in i and i != first
                    and icon not in (FAV_ICON_NONE, FAV_ICON_OWN)), None)
    require(builtin, "FAV IDS lists no built-in action with an icon of its own")
    second = plugins[0] if plugins else builtin
    if not plugins:
        b.note("no plugin installed, plugin:<id> not checked")
    no_icon = next((i for i, (icon, _) in ids.items() if icon == FAV_ICON_NONE), None)
    state = list(orig)
    try:
        before = tile_rows(agent.screen())
        _fav_ok(b, f"FAV SET 1 {builtin}")
        state[0] = (builtin, FAV_ICON_NONE)
        _check_favorites(b, agent, state)
        _await_tile_change(agent, before)
        _fav_ok(b, f"FAV SET 2 {second}")
        state[1] = (second, FAV_ICON_NONE)
        _check_favorites(b, agent, state)

        _fav_refused(b, "FAV SET 3 qa.no_such_action", r"^ERROR: No menu action 'qa\.no_such_action'$")
        _fav_refused(b, f"FAV SET {FAV_SLOTS + 1} {builtin}", rf"^ERROR: Slot must be 1-{FAV_SLOTS}$")
        _fav_refused(b, "FAV ICON 1 qa_no_icon", r"^ERROR: Unknown icon 'qa_no_icon'$")
        if no_icon:
            _fav_refused(b, f"FAV SET 3 {no_icon}", r"^ERROR: '.+' has no icon of its own, give one$")
            _fav_ok(b, f"FAV SET 3 {no_icon} {FAV_PICK_ICON}")
            state[2] = (no_icon, FAV_PICK_ICON)
        else:
            b.note("every action has an icon of its own, SET without icon not refused-checked")
        _check_favorites(b, agent, state)

        _fav_ok(b, f"FAV ICON 1 {FAV_TEST_ICON}")
        state[0] = (builtin, FAV_TEST_ICON)
        _check_favorites(b, agent, state)
        _fav_ok(b, "FAV MOVE 1 RIGHT")
        state[0], state[1] = state[1], state[0]
        _check_favorites(b, agent, state)
        _fav_refused(b, "FAV MOVE 1 LEFT", r"^ERROR: Slot 1 is empty or at the edge$")
        _fav_refused(b, "FAV MOVE 1 UP", r"^Usage: FAV MOVE <slot> LEFT\|RIGHT$")
        _fav_ok(b, "FAV MOVE 2 LEFT")
        state[0], state[1] = state[1], state[0]
        _fav_ok(b, "FAV DEL 1")
        state[0] = None
        _check_favorites(b, agent, state)
        _fav_refused(b, f"FAV ICON 1 {FAV_TEST_ICON}", r"^ERROR: Slot 1 is empty$")
    finally:
        _restore_favorites(b, orig)
    _check_favorites(b, agent, orig)


# --- deep sleep (DBG DEEPSLEEP) --------------------------------------------

DEEPSLEEP_CYCLES = 3
DEEPSLEEP_TIMER_S = 10
# Ring events that mark a defect at or after a wakeup.
DEEPSLEEP_BAD_EVENTS = ("MAIN_WATCHDOG", "LOCKDOWN")
CRASH_FIELDS = ("present", "check", "dump_elf_sha", "task", "pc")


def crash_key(crash: dict) -> tuple:
    """The DBG CRASH fields that change with a new core dump."""
    return tuple(crash.get(field) for field in CRASH_FIELDS)


def test_deep_sleep(b: BadgeSerial) -> None:
    """DBG DEEPSLEEP is refused outside the lock screen; then several deep
    sleeps with a timer wakeup: each comes back as the next boot with reset
    reason DEEPSLEEP, one BOOT event and no watchdog or lockdown event, the
    shell answers, and no new core dump appears."""
    agent = _agent(b)
    try:
        agent.deep_sleep(DEEPSLEEP_TIMER_S)
    except AgentError as exc:
        require(exc.code == "not_lockscreen", f"DBG DEEPSLEEP in the main menu: {exc}")
    else:
        raise CheckError("DBG DEEPSLEEP was accepted outside the lock screen")
    crash_before = crash_key(agent.crash())
    for cycle in range(1, DEEPSLEEP_CYCLES + 1):
        agent.home(unlock=False)
        total = agent.events()["total"]
        boot = agent.hello().get("boot")
        hello = agent.deep_sleep(DEEPSLEEP_TIMER_S)
        step = f"cycle {cycle}"
        if boot is not None and hello.get("boot") is not None:
            require(hello["boot"] == boot + 1, f"{step}: boot {boot} became {hello['boot']}")
        reset = agent.state().get("reset")
        require(reset == "DEEPSLEEP", f"{step}: reset reason {reset}")
        fresh = [decode_event(e) for e in events_since(agent.events(), total)]
        boots = [e for e in fresh if e["type"] == "BOOT"]
        require(len(boots) == 1 and boots[0]["reset"] == "DEEPSLEEP", f"{step}: BOOT events {boots}")
        bad = [e for e in fresh if e["type"] in DEEPSLEEP_BAD_EVENTS]
        require(not bad, f"{step}: {bad}")
        require(find_line(b.command("PING"), "PONG"), f"{step}: no PONG after the wakeup")
    require(crash_key(agent.crash()) == crash_before, f"a new core dump: {agent.crash_report()}")


# --- languages and plugin shop (LANG, PLUGIN SHOP_*) -----------------------

LANG_TARGET = "it"
NET_JOB_TIMEOUT_S = 120
SHOP_JOB_TIMEOUT_S = 180
PLUGIN_META_TIMEOUT_S = 15
# Leading characters of a plugin description compared with the permission
# page, whose text buffer can cut a long description.
DESC_PREFIX_CHARS = 40
SOURCE_PATTERNS = [r"^source:\s+https://\S+", r"^catalog:\s+https://\S+/catalog\.json$"]


def parse_lang_info(lines: List[str]) -> dict:
    """{"lang": active code or None, "avail": listed codes} from LANG INFO."""
    info = {"lang": None, "avail": []}
    for line in lines:
        s = line.strip()
        m = re.match(r"^lang:\s+(\S+)$", s)
        if m:
            info["lang"] = m.group(1)
        m = re.match(r"^- (\S+)$", s)
        if m:
            info["avail"].append(m.group(1))
    return info


def json_lines(lines: List[str]) -> List[dict]:
    """Objects of a reply that prints a JSON array one entry per line
    (PLUGIN SHOP_LIST, LANG CATALOG)."""
    return [json.loads(line.strip().rstrip(",")) for line in lines if line.strip().startswith("{")]


def meta_text(manifest: dict, field: str, lang: str, overlay: Optional[dict] = None) -> Optional[str]:
    """Text of `<field>` the badge shows in UI language `lang`: `meta.<field>`
    of the plugin's translation file `overlay` for a language other than
    English, else `i18n.meta.<field>` of the manifest in that language, else
    English, else the default language, else the first language by code;
    None without the field."""
    own = ((overlay or {}).get("translations") or {}).get(lang) or {}
    if lang != "en" and isinstance(own.get(f"meta.{field}"), str):
        return own[f"meta.{field}"]
    i18n = manifest.get("i18n") or {}
    by_lang = (i18n.get("meta") or {}).get(field) or {}
    if not by_lang:
        return None
    for code in (lang, "en", i18n.get("default_language", "en")):
        if code in by_lang:
            return by_lang[code]
    return by_lang[sorted(by_lang)[0]]


def squash(text: str) -> str:
    """`text` without whitespace, to compare with word-wrapped view text."""
    return re.sub(r"\s", "", text)


def _job(b: BadgeSerial, cmd: str, timeout: float) -> List[str]:
    """Run a blocking network command; read until its OK or ERR line."""
    return b.command_until_line(cmd, is_plugin_status, timeout=timeout)


def _json_list(b: BadgeSerial, cmd: str) -> List[dict]:
    """Run PLUGIN SHOP_LIST or LANG CATALOG and return its entries."""
    lines = b.command_until_line(cmd, lambda s: s == "]" or is_plugin_status(s),
                                 timeout=NET_JOB_TIMEOUT_S)
    require(lines and lines[-1] == "]", f"{cmd}: {joined(lines[-3:])}")
    return json_lines(lines)


def _installed_plugins(b: BadgeSerial) -> List[str]:
    return re.findall(r'\{"id":"([^"]+)"', joined(b.command("PLUGIN LIST", timeout=8)))


def _plugin_unconfirmed(b: BadgeSerial, plugin_id: str) -> bool:
    """True for an enabled plugin whose permission page is not confirmed:
    starting it opens the page instead of the plugin."""
    info = b.command(f"PLUGIN INFO {plugin_id}")
    return bool(match_line(info, r"^confirmed:\s+no$") and match_line(info, r"^disabled:\s+no$"))


def _plugin_file_json(b: BadgeSerial, plugin_id: str, ext: str) -> Optional[dict]:
    """JSON file `system/<plugin_id>.<ext>` read with VFAT GET; None when the
    badge does not have it."""
    b.command("VFAT CD /")
    lines = b.command_until_line(f"VFAT GET system/{plugin_id}.{ext}",
                                 lambda s: bool(re.match(r"^(OK \d+ [0-9a-f]{8}$|ERR)", s)),
                                 timeout=PLUGIN_META_TIMEOUT_S)
    if not lines or not lines[-1].startswith("OK "):
        return None
    body = lines[:-1]
    start = next((i for i, line in enumerate(body) if line.startswith("{")), None)
    require(start is not None, f"system/{plugin_id}.{ext} is no JSON object")
    return json.loads("\n".join(body[start:]))


def _plugin_manifest(b: BadgeSerial, plugin_id: str) -> dict:
    """The manifest of an installed plugin."""
    manifest = _plugin_file_json(b, plugin_id, "meta")
    require(manifest is not None, f"VFAT GET of the manifest of {plugin_id} failed")
    return manifest


def _select_entry(agent: Agent, action_id: str) -> None:
    """Move the selection of the list on top to the entry `action_id`."""
    top = agent.view()["top"]
    for _ in range(top.get("count", 0) + 1):
        items, cur = top.get("items", []), top.get("sel", 0) - top.get("scroll", 0)
        if 0 <= cur < len(items) and items[cur].get("id") == action_id:
            return
        agent.tap("8")
        top = agent.view()["top"]
    raise CheckError(f"no entry {action_id} in {top.get('name')} '{top.get('title')}'")


def _permission_page(agent: Agent, plugin_id: str) -> dict:
    """Open the permission page of an unconfirmed plugin from the plugin
    list, return its view description and close it again with N."""
    agent.home()
    _select_entry(agent, "main.plugins")
    agent.tap("Y")
    require(agent.view()["top"]["name"] == "PluginListView", "main.plugins did not open the plugin list")
    _select_entry(agent, f"plugin:{plugin_id}")
    agent.tap("Y")
    top = agent.view()["top"]
    if top["name"] == "InfoView":
        agent.tap("N")
    agent.home()
    require(top["name"] == "InfoView", f"starting {plugin_id} showed {top['name']}, not its permission page")
    return top


def _check_plugin_texts(b: BadgeSerial, agent: Agent, plugin_id: str) -> None:
    """The permission page of an unconfirmed plugin shows the name and
    description in the UI language, else in English (meta_text)."""
    lang = parse_lang_info(b.command("LANG INFO"))["lang"]
    manifest = _plugin_manifest(b, plugin_id)
    overlay = _plugin_file_json(b, plugin_id, "lang")
    name = meta_text(manifest, "name", lang, overlay) or plugin_id
    desc = meta_text(manifest, "description", lang, overlay)
    text = squash(_permission_page(agent, plugin_id).get("text", ""))
    require(squash(name) in text, f"permission page of {plugin_id} in '{lang}' lacks the name {name!r}")
    if desc:
        require(squash(desc)[:DESC_PREFIX_CHARS] in text,
                f"permission page of {plugin_id} in '{lang}' lacks the description {desc[:40]!r}")


def _shop_install(b: BadgeSerial, plugin_id: str) -> List[str]:
    return _job(b, f"PLUGIN SHOP_INSTALL {plugin_id}", SHOP_JOB_TIMEOUT_S)


def _new_shop_entry(b: BadgeSerial) -> Optional[dict]:
    """The first catalog entry that is not installed, None if there is none."""
    return next((e for e in _json_list(b, "PLUGIN SHOP_LIST") if e.get("state") == "new"), None)


def test_plugin_shop(b: BadgeSerial) -> None:
    """PLUGIN SHOP_SOURCE/SHOP_LIST/SHOP_INSTALL over WiFi: the catalog is
    consistent, an unknown id is refused, a plugin that is not installed
    installs with progress and caps lines, lists as installed and
    unconfirmed, and its permission page shows its manifest texts. The
    plugin is deleted and WiFi restored."""
    agent = _agent(b)
    src = b.command("PLUGIN SHOP_SOURCE")
    require(not missing_patterns(src, SOURCE_PATTERNS), f"SHOP_SOURCE: {joined(src)}")
    wifi_started = _wifi_up(b)
    installed = None
    try:
        entries = _json_list(b, "PLUGIN SHOP_LIST")
        require(entries, "the shop catalog is empty")
        for e in entries:
            require(e.get("state") in ("new", "installed", "update")
                    and (e.get("installed") is None) == (e.get("state") == "new"), f"catalog entry {e}")
        r = _shop_install(b, "qa_no_such_plugin")
        require(r and r[-1].startswith("ERR not_in_catalog"), f"unknown id: {r[-1:]}")
        new = next((e for e in entries if e["state"] == "new"), None)
        if new is None:
            raise SkipTest("every plugin of the shop is installed; none to install and remove")
        installed = new["id"]
        r = _shop_install(b, installed)
        require(r and r[-1] == f"OK installed {installed} {new['version']}", f"install: {r[-3:]}")
        require(match_line(r, r"^caps: \S"), "no caps line")
        require(match_line(r, r"^PROGRESS meta \d+/\d+$") and match_line(r, r"^PROGRESS wasm \d+/\d+$"),
                "no PROGRESS lines for meta and wasm")
        info = b.command(f"PLUGIN INFO {installed}")
        require(match_line(info, rf"^version:\s+{re.escape(new['version'])}$"), f"PLUGIN INFO: {joined(info)}")
        require(_plugin_unconfirmed(b, installed), "a shop install must leave the permissions unconfirmed")
        states = {e["id"]: e["state"] for e in _json_list(b, "PLUGIN SHOP_LIST")}
        require(states.get(installed) == "installed", f"SHOP_LIST state {states.get(installed)}")
        _check_plugin_texts(b, agent, installed)
    finally:
        if installed:
            b.command(f"PLUGIN DELETE {installed}", timeout=10)
        if wifi_started:
            b.command("WIFI OFF")
    if installed:
        require(installed not in _installed_plugins(b), f"{installed} still installed after PLUGIN DELETE")


def _lang_ok(lines: List[str], code: str) -> bool:
    return bool(lines) and lines[-1] in ("OK", f"OK {code}")


def _restore_language(b: BadgeSerial, orig: str, orig_avail: List[str]) -> None:
    """Switch back to `orig`; download it again when the download of the
    target removed its file; delete a target file that was not there before."""
    if orig == "en" or orig in parse_lang_info(b.command("LANG INFO"))["avail"]:
        r = b.command_until_line(f"LANG SET {orig}", is_plugin_status, timeout=10)
    else:
        r = _job(b, f"LANG DOWNLOAD {orig}", NET_JOB_TIMEOUT_S)
    require(_lang_ok(r, orig), f"language {orig} not restored: {r[-1:]}")
    if LANG_TARGET not in orig_avail and LANG_TARGET in parse_lang_info(b.command("LANG INFO"))["avail"]:
        b.command("VFAT CD /")
        b.command(f"VFAT DELETE system/i18n/lang_{LANG_TARGET}.json")
        b.command("LANG RELOAD", timeout=8)


def test_language(b: BadgeSerial) -> None:
    """LANG INFO/SOURCE/CATALOG/DOWNLOAD/SET: switch the UI to Italian,
    downloading it over WiFi when the badge lacks it, then check on the
    permission page of an unconfirmed plugin (an installed one, else one
    installed from the shop for the test) that the manifest texts fall back
    to English. Language, language files, plugins and WiFi are restored."""
    agent = _agent(b)
    info = parse_lang_info(b.command("LANG INFO"))
    orig, orig_avail = info["lang"], sorted(info["avail"])
    require(orig, "LANG INFO printed no language")
    if orig == LANG_TARGET:
        raise SkipTest(f"the UI language is {LANG_TARGET} already")
    src = b.command("LANG SOURCE")
    require(not missing_patterns(src, SOURCE_PATTERNS), f"LANG SOURCE: {joined(src)}")
    have_wifi = bool(os.environ.get("BADGE_WIFI_SSID") and os.environ.get("BADGE_WIFI_PASS"))
    if LANG_TARGET not in orig_avail and not have_wifi:
        raise SkipTest(f"{LANG_TARGET} is not on the badge and BADGE_WIFI_SSID/PASS are not set")
    wifi_started, temp_plugin = False, None
    try:
        if LANG_TARGET in orig_avail:
            r = b.command_until_line(f"LANG SET {LANG_TARGET}", is_plugin_status, timeout=10)
        else:
            wifi_started = _wifi_up(b)
            catalog = {e["code"]: e for e in _json_list(b, "LANG CATALOG")}
            require(LANG_TARGET in catalog, f"the language catalog lacks {LANG_TARGET}: {sorted(catalog)}")
            wrong = [c for c in orig_avail if c in catalog and not catalog[c]["installed"]]
            require(not wrong, f"catalog marks languages on the badge as not installed: {wrong}")
            r = _job(b, f"LANG DOWNLOAD {LANG_TARGET}", NET_JOB_TIMEOUT_S)
            require(match_line(r, r"^PROGRESS lang \d+/\d+$"), "no PROGRESS line")
        require(_lang_ok(r, LANG_TARGET), f"switch to {LANG_TARGET}: {r[-1:]}")
        require(parse_lang_info(b.command("LANG INFO"))["lang"] == LANG_TARGET, "LANG INFO did not change")

        plugin = next((p for p in _installed_plugins(b) if _plugin_unconfirmed(b, p)), None)
        if plugin is None and have_wifi:
            wifi_started = _wifi_up(b) or wifi_started
            new = _new_shop_entry(b)
            if new:
                temp_plugin = plugin = new["id"]
                r = _shop_install(b, plugin)
                require(r and r[-1].startswith("OK installed"), f"shop install of {plugin}: {r[-1:]}")
        if plugin:
            _check_plugin_texts(b, agent, plugin)
        else:
            b.note("no unconfirmed plugin and none to install: plugin text fallback not checked")
    finally:
        agent.home()
        _restore_language(b, orig, orig_avail)
        if temp_plugin:
            b.command(f"PLUGIN DELETE {temp_plugin}", timeout=10)
        if wifi_started:
            b.command("WIFI OFF")
    final = parse_lang_info(b.command("LANG INFO"))
    require(final["lang"] == orig and sorted(final["avail"]) == orig_avail,
            f"language state not restored: {final}, was {orig} {orig_avail}")


CLIENT_TESTS = [
    Test("L-GETINFO", "FIDO2 getInfo (python-fido2)", test_fido2_info, category="client",
         frs="FR-010", interaction="host-ctap2"),
    Test("L-FIDO2", "FIDO2 register/sign in/largeBlob/credMgmt (python-fido2)", test_fido2_flow,
         category="client", frs="FR-010..017", interaction="host-ctap2", flags=("mutating",)),
    Test("L-GPG-CARD", "OpenPGP card status, sign, decrypt (gpg)", test_gpg_card,
         category="client", frs="FR-040..043", interaction="host-ccid", flags=("mutating",)),
    Test("L-YK-OATH", "OATH add/code/rename/delete (ykman)", test_ykman_oath,
         category="client", frs="FR-020", interaction="host-ccid", flags=("mutating",)),
    Test("L-YK-OTP", "OTP slot challenge-response (ykman)", test_ykman_otp,
         category="client", frs="-", interaction="host-ccid", flags=("mutating",)),
    Test("L-YK-PIV", "PIV info and slot 9e key (ykman)", test_ykman_piv,
         category="client", frs="-", interaction="host-ccid", flags=("mutating",)),
    Test("L-PKCS11", "PIV token via OpenSC (pkcs11-tool)", test_pkcs11,
         category="client", frs="-", interaction="host-ccid"),
    Test("L-SHELL", "Shell answers and rejections (read-only sweep)", test_shell_sweep,
         category="client", frs="-", interaction="serial"),
    Test("L-HOTP-CR", "HOTP counter and CHALRESP against the host", test_hotp_chalresp,
         category="client", frs="FR-020", interaction="serial", flags=("mutating",)),
    Test("L-PLUGIN-CMD", "PLUGIN CMD reply framing (hello_world)", test_plugin_cmd,
         category="client", frs="FR-072", interaction="serial"),
    Test("L-WIFI", "WiFi join with the QA network", test_wifi_connect,
         category="client", frs="FR-090", interaction="serial", flags=("mutating",)),
    Test("L-WIFI-CFG", "WIFI IP / WIFI SECURITY of the saved network", test_wifi_settings,
         category="client", frs="FR-090", interaction="serial", flags=("mutating",)),
    Test("L-FAV", "FAV commands with live unlocked-screen refresh", test_favorites,
         category="client", frs="-", interaction="serial", flags=("mutating",)),
    Test("L-SHOP", "Plugin shop install over WiFi (SHOP_*)", test_plugin_shop,
         category="client", frs="FR-072", interaction="serial", flags=("mutating",)),
    Test("L-LANG", "Language download/switch, plugin texts fall back to English", test_language,
         category="client", frs="FR-100", interaction="serial", flags=("mutating",)),
    Test("L-DEEPSLEEP", "DBG DEEPSLEEP timer-wake cycles, boot events, no crash", test_deep_sleep,
         category="client", frs="-", interaction="serial", flags=("slow",)),
]
