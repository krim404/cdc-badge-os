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
import os
import re
import shutil
import subprocess
import threading
import time
from typing import List, Optional

from .agent import Agent, AgentError
from .catalog_auto import _gpg_reset, _totp
from .link import (BadgeSerial, CheckError, SkipTest, Test, find_line, joined,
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
OATH_SECRET = "JBSWY3DPEHPK3PXP"
APPROVE_POLL_S = 0.3
APPROVE_GONE_TIMEOUT_S = 5.0
CLIENT_TIMEOUT_S = 60
WIFI_CONNECT_TIMEOUT_S = 40
WIFI_POLL_S = 2.0
PLUGIN_WITH_CMD = "hello_world"


# --- pure helpers (host-tested in tools/tests/test_catalog_client.py) -------

def is_prompt(top: dict, needle: Optional[str]) -> bool:
    """True when the DBG VIEW top entry is a prompt that Y answers and whose
    text contains `needle`: a ConfirmView (any one for needle None) or an
    InfoView with Yes/No callbacks such as the FIDO2 "WebAuthn" prompt,
    which only matches with a needle."""
    if top.get("name") == "ConfirmView":
        return needle is None or needle in top.get("message", "")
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

def test_gpg_card(b: BadgeSerial) -> None:
    """gpg --card-status finds the badge; sign/verify and encrypt/decrypt
    with the card keys and PW1. Generates a key first when none exists and
    resets GPG afterwards in that case."""
    _require_tool("gpg")
    from gpg_card_test import CardTest  # tools/ is on sys.path (run.py, agent.py)

    _agent(b)
    generated = False
    if not find_line(b.command("GPG STATUS", timeout=8), "User-ID:"):
        b.command("GPG GENERATE 1 qa@cdc-badge.test", timeout=30)
        generated = True
    pw1 = os.environ.get("BADGE_PW1") or OPENPGP_PW1_DEFAULT
    _release_card()
    card = CardTest()
    try:
        exported = joined(b.command_until("GPG EXPORT", "END PGP", timeout=10))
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
    """Add a TOTP account over CCID, compare its code with the host, rename
    and delete it."""
    _agent(b)
    reader = _ykman_reader()
    info = _ykman(reader, "oath", "info")
    if re.search(r"Password protection:\s*enabled", info):
        raise SkipTest("the OATH applet has an access key; ykman would ask for it")
    full, renamed = f"{OATH_ISSUER}:{OATH_NAME}", f"{OATH_ISSUER}:{OATH_RENAMED}"
    try:
        _ykman(reader, "oath", "accounts", "add", "-f", "-i", OATH_ISSUER,
               OATH_NAME, OATH_SECRET)
        require(full in _ykman(reader, "oath", "accounts", "list"), "added account not listed")
        before = int(time.time())
        code = _ykman(reader, "oath", "accounts", "code", "-s", full).strip()
        after = int(time.time())
        accepted = {_totp(OATH_SECRET, t, digits=6) for t in (before, after)}
        require(code in accepted, f"TOTP mismatch: badge {code}, host {sorted(accepted)}")
        _ykman(reader, "oath", "accounts", "rename", "-f", full, renamed)
        listed = _ykman(reader, "oath", "accounts", "list")
        require(renamed in listed and full not in listed, f"rename not applied: {listed.strip()}")
    finally:
        for name in (renamed, full):
            _run(["ykman", "--reader", reader, "oath", "accounts", "delete", "-f", name])
    require(OATH_ISSUER + ":" not in _ykman(reader, "oath", "accounts", "list"),
            "QA account still listed after delete")


def test_ykman_piv(b: BadgeSerial) -> None:
    """ykman piv info; generate a P-256 key in slot 9e with the factory
    management key and read the same public key back. A changed management
    key (age-plugin-yubikey protects it) skips the key part."""
    _agent(b)
    reader = _ykman_reader()
    info = _ykman(reader, "piv", "info")
    require(re.search(r"PIV version:\s*5\.4\.3", info), f"piv info: {info.strip()[:300]}")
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
    ("PIN DURESS 123456789", [r"^ERROR: PIN length must be 4-8 digits$"]),
    ("NVS READ nosuchns key", [r"^ERROR: Cannot open namespace 'nosuchns'"]),
    ("NVS DEL boot_profile", [r"^ERROR: 'boot_profile' holds the wipe markers"]),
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
    ("GPIO LIST", [r"^pin\s+status$"]),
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
        if match_line(status, r"\b\d{1,3}\.\d{1,3}\.\d{1,3}\.\d{1,3}\b"):
            return
        time.sleep(WIFI_POLL_S)
    raise CheckError("no address within the timeout: " + redact(joined(status), secrets))


CLIENT_TESTS = [
    Test("L-GETINFO", "FIDO2 getInfo (python-fido2)", test_fido2_info, category="client",
         frs="FR-010", interaction="host-ctap2"),
    Test("L-FIDO2", "FIDO2 register/sign in/largeBlob/credMgmt (python-fido2)", test_fido2_flow,
         category="client", frs="FR-010..017", interaction="host-ctap2", flags=("mutating",)),
    Test("L-GPG-CARD", "OpenPGP card status, sign, decrypt (gpg)", test_gpg_card,
         category="client", frs="FR-040..043", interaction="host-ccid", flags=("mutating",)),
    Test("L-YK-OATH", "OATH add/code/rename/delete (ykman)", test_ykman_oath,
         category="client", frs="FR-020", interaction="host-ccid", flags=("mutating",)),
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
]
