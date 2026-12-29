"""Fully automatic on-device tests.

Every test here is driven entirely over the serial console with no human
interaction, performs a round-trip, and cleans up after itself. State-mutating
or slow tests carry a flag so the default run stays fast and non-destructive;
they run only with --mutating / --slow.

All tests verify the installed release as-is. No firmware is flashed.
"""

import base64
import hashlib
import hmac
import re
import struct
import time
from dataclasses import dataclass
from typing import Optional, Tuple

from .agent import Agent, AgentError
from .link import (BadgeSerial, SkipTest, Test, find_line,
                   joined, match_line, require)

# Time a prompt is on the panel before it takes Y (ConfirmView::PROMPT_MIN_SHOWN_MS).
PROMPT_MIN_SHOWN_S = 1.2

_B64 = frozenset(b"ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/=")


def _totp(secret_b32: str, when: int, digits: int = 8, period: int = 30,
          algo: str = "sha1") -> str:
    """RFC 6238 TOTP, computed on the host to compare against the badge."""
    pad = "=" * (-len(secret_b32) % 8)
    key = base64.b32decode(secret_b32 + pad, casefold=True)
    msg = struct.pack(">Q", when // period)
    digest = hmac.new(key, msg, getattr(hashlib, algo)).digest()
    off = digest[-1] & 0x0F
    code = (struct.unpack(">I", digest[off:off + 4])[0] & 0x7FFFFFFF) % (10 ** digits)
    return str(code).zfill(digits)


def _download_b64(b: BadgeSerial, fname: str) -> str:
    """Fetch a base64 text file from the plugins partition via VFAT GET.

    Retries once: a preceding flash-heavy command (e.g. a GPG reset) can leave
    the device briefly busy so the first GET returns before the body arrives."""
    b.command("VFAT CD /")
    for _ in range(2):
        lines = b.command(f"VFAT GET {fname}", timeout=10)
        out = [line for line in lines
               if len(line) >= 24 and all(c in _B64 for c in line.encode("utf-8"))]
        if out:
            return "".join(out)
        b.drain()
    return ""


# OpenPGP key material encoded exactly as the firmware does.
_OID_ED25519 = bytes([0x09, 0x2B, 0x06, 0x01, 0x04, 0x01, 0xDA, 0x47, 0x0F, 0x01])
_OID_P256 = bytes([0x08, 0x2A, 0x86, 0x48, 0xCE, 0x3D, 0x03, 0x01, 0x07])
_ALGO_ECDH, _ALGO_EDDSA, _HASH_SHA256 = 18, 22, 8
_SIG_UID_CERT, _SIG_SUBKEY_BINDING = 0x10, 0x18
_SUBPKT_SIG_CREATED, _SUBPKT_KEY_FLAGS = 0x02, 0x1B
_KEY_FLAGS_CERTIFY_SIGN, _KEY_FLAGS_ENCRYPT = 0x03, 0x0C
_P256_MPI_BITS = 515                      # 0x04 || X || Y
_ECDH_KDF = bytes([0x03, 0x01, 0x08, 0x07])  # SHA-256, AES-128 (RFC 6637)


def _ed25519_pk_body(pubkey: bytes, created: int) -> bytes:
    """V4 Public-Key packet body of an Ed25519 key in OpenPGP native format."""
    mpi = bytes([0x01, 0x07, 0x40]) + pubkey
    return bytes([0x04]) + struct.pack(">I", created) + bytes([_ALGO_EDDSA]) + _OID_ED25519 + mpi


def _ecdh_p256_body(xy: bytes, created: int) -> bytes:
    """V4 Public-Subkey packet body of an RFC 6637 ECDH P-256 key."""
    mpi = struct.pack(">H", _P256_MPI_BITS) + b"\x04" + xy
    return (bytes([0x04]) + struct.pack(">I", created) + bytes([_ALGO_ECDH]) + _OID_P256
            + mpi + _ECDH_KDF)


def _sig_hash(prefix: bytes, sig_type: int, hashed_subs: bytes) -> bytes:
    """SHA-256 over an RFC 4880 5.2.4 v4 signature input: the key/uid prefix,
    the signature data header with its hashed subpackets, and the trailer."""
    data = bytes([0x04, sig_type, _ALGO_EDDSA, _HASH_SHA256]) + struct.pack(">H", len(hashed_subs))
    data += hashed_subs
    return hashlib.sha256(prefix + data + b"\x04\xff" + struct.pack(">I", len(data))).digest()


def _subpackets(created: int, key_flags: int) -> bytes:
    """Hashed area: signature creation time and key flags."""
    return (bytes([5, _SUBPKT_SIG_CREATED]) + struct.pack(">I", created)
            + bytes([2, _SUBPKT_KEY_FLAGS, key_flags]))


def _ed25519_fp_v4(pubkey: bytes, created: int) -> bytes:
    """Reproduce the badge's V4 fingerprint for an Ed25519 public point.

    The point is encoded as the OpenPGP native-format MPI: 0x40 prefix + 32-byte
    point = 263 bits (RFC 9580)."""
    body = _ed25519_pk_body(pubkey, created)
    return hashlib.sha1(b"\x99" + struct.pack(">H", len(body)) + body).digest()


def _gpg_key_payload(uid: bytes, created: int) -> bytes:
    """Build a GpgKeyPayload wire blob (curve Ed25519=0) of a fresh key pair.

    The fresh Ed25519 primary key signs the UID self-signature (type 0x10,
    key flags certify + sign) and the binding of a fresh P-256 ECDH subkey
    (type 0x18, key flags encrypt), both SHA-256 with the key creation time
    as signature time, as the badge verifies them on import."""
    from cryptography.hazmat.primitives import serialization
    from cryptography.hazmat.primitives.asymmetric import ec, ed25519

    primary = ed25519.Ed25519PrivateKey.generate()
    pub = primary.public_key().public_bytes(serialization.Encoding.Raw,
                                            serialization.PublicFormat.Raw)
    dec_point = ec.generate_private_key(ec.SECP256R1()).public_key().public_bytes(
        serialization.Encoding.X962, serialization.PublicFormat.UncompressedPoint)
    dec_xy = dec_point[1:]

    pk_body = _ed25519_pk_body(pub, created)
    pk_prefix = b"\x99" + struct.pack(">H", len(pk_body)) + pk_body
    uid_prefix = b"\xb4" + struct.pack(">I", len(uid)) + uid
    self_sig = primary.sign(_sig_hash(pk_prefix + uid_prefix, _SIG_UID_CERT,
                                      _subpackets(created, _KEY_FLAGS_CERTIFY_SIGN)))
    dec_body = _ecdh_p256_body(dec_xy, created)
    dec_prefix = b"\x99" + struct.pack(">H", len(dec_body)) + dec_body
    binding_sig = primary.sign(_sig_hash(pk_prefix + dec_prefix, _SIG_SUBKEY_BINDING,
                                         _subpackets(created, _KEY_FLAGS_ENCRYPT)))
    return (bytes([0, len(pub)]) + pub + struct.pack(">I", created) + _ed25519_fp_v4(pub, created)
            + bytes([len(uid)]) + uid
            + struct.pack(">I", created) + dec_xy + self_sig + binding_sig)


def _hex_lines(data: bytes, width: int = 64) -> list:
    h = data.hex()
    return [h[i:i + width] for i in range(0, len(h), width)]


def _dearmor(text: str) -> bytes:
    """Strip an ASCII-armored OpenPGP block down to its binary packets."""
    out, inblk = [], False
    for line in text.splitlines():
        line = line.strip()
        if line.startswith("-----BEGIN"):
            inblk = True
            continue
        if line.startswith("-----END"):
            break
        if not inblk or not line or ":" in line or line.startswith("="):
            continue
        out.append(line)
    return base64.b64decode("".join(out)) if out else b""


def _packet_tags(data: bytes) -> list:
    """Return the OpenPGP packet tags in a binary blob (best-effort walk)."""
    tags, i, n = [], 0, len(data)
    while i < n:
        ctb = data[i]
        if not (ctb & 0x80):
            break
        if ctb & 0x40:  # new format
            tag = ctb & 0x3F
            i += 1
            if i >= n:
                break
            b0 = data[i]
            if b0 < 192:
                plen, i = b0, i + 1
            elif b0 < 224:
                plen, i = ((b0 - 192) << 8) + data[i + 1] + 192, i + 2
            elif b0 == 255:
                plen, i = struct.unpack(">I", data[i + 1:i + 5])[0], i + 5
            else:
                break
        else:  # old format
            tag, lt = (ctb >> 2) & 0x0F, ctb & 0x03
            i += 1
            if lt == 0:
                plen, i = data[i], i + 1
            elif lt == 1:
                plen, i = struct.unpack(">H", data[i:i + 2])[0], i + 2
            elif lt == 2:
                plen, i = struct.unpack(">I", data[i:i + 4])[0], i + 4
            else:
                break
        tags.append(tag)
        i += plen
    return tags


# --- tests -----------------------------------------------------------------

def test_sys(b: BadgeSerial) -> None:
    require(find_line(b.command("PING"), "PONG"), "PING did not return PONG")
    require(find_line(b.command("STATUS"), "Uptime"), "STATUS missing uptime")
    require(b.command("MEM"), "MEM returned nothing")
    require(find_line(b.command("CPU", timeout=6), "CPU"), "CPU load not reported")
    ml = b.command("MODULE LIST", timeout=8)
    require(ml and not find_line(ml, "Unknown command"), f"MODULE LIST: {joined(ml)}")


def test_pin(b: BadgeSerial) -> None:
    st = b.command("PIN STATUS")
    line = find_line(st, "retries=")
    require(line, f"PIN STATUS failed: {joined(st)}")
    require("set=yes" in line, "no badge PIN set; cannot test PIN change")
    cur = b.pin
    require(cur, "PIN change test needs --pin")
    temp = "47318" if cur != "47318" else "47319"
    c1 = b.command(f"PIN CHANGE {cur} {temp}")
    require(find_line(c1, "OK: PIN changed"), f"PIN CHANGE failed: {joined(c1)}")
    try:
        a = b.command(f"AUTH {temp}")
        require(find_line(a, "Authenticated") or find_line(a, "OK"),
                f"new PIN did not authenticate: {joined(a)}")
    finally:
        c2 = b.command(f"PIN CHANGE {temp} {cur}")
        require(find_line(c2, "OK: PIN changed"),
                f"PIN restore failed: {joined(c2)} -- PIN may still be {temp}")
        b.command(f"AUTH {cur}")


REMOTE_PIN_RETRIES = 3


def test_lockout(b: BadgeSerial) -> None:
    # An exhausted remote counter has no timer: only the keypad PIN restores
    # it, and no shell command runs until then. The test stops one attempt short.
    require(b.pin, "lockout test needs --pin")
    b.command("LOGOUT")
    for left in range(REMOTE_PIN_RETRIES - 1, 0, -1):
        r = b.command("AUTH 99999999")
        require(find_line(r, f"{left} retries remaining"),
                f"wrong PIN did not count down to {left}: {joined(r)}")
    r = b.command(f"AUTH {b.pin}")
    require(find_line(r, "OK: Authenticated"), f"correct PIN refused: {joined(r)}")
    s = b.command("PIN STATUS")
    require(find_line(s, f"remote_retries={REMOTE_PIN_RETRIES}"),
            f"correct PIN did not restore the remote counter: {joined(s)}")


def test_2fa(b: BadgeSerial) -> None:
    secret, name = "JBSWY3DPEHPK3PXP", "HRNStest"
    host_now = int(time.time())
    r = b.command(f"SET_DATE {host_now}")
    require(find_line(r, "OK: Time set"), f"SET_DATE failed: {joined(r)}")
    a = b.command(f'TOTP ADD totp {name} {secret} "" 8 30 sha1')
    require(find_line(a, "OK"), f"TOTP ADD failed: {joined(a)}")
    lst = b.command("TOTP LIST")
    m = match_line(lst, rf"^(\d+):\s*{re.escape(name)}\b")
    require(m, f"added entry not listed: {joined(lst)}")
    idx = m.group(1)
    try:
        g = b.command(f"TOTP GET {idx}")
        cm = match_line(g, r"\b(\d{8})\b")
        require(cm, f"no 8-digit code in: {joined(g)}")
        code = cm.group(1)
        now = int(time.time())
        accepted = {_totp(secret, now + d) for d in (-30, 0, 30)}
        accepted |= {_totp(secret, host_now + d) for d in (-30, 0, 30)}
        require(code in accepted,
                f"TOTP mismatch: device={code} not in {sorted(accepted)}")
    finally:
        b.command(f"TOTP DEL {idx}")


def test_password(b: BadgeSerial) -> None:
    r = b.command("PASSWORD ADD x HRNStitle --user hrnsuser --password hrnspass")
    m = match_line(r, r"OK \(slot (\d+)\)")
    require(m, f"PASSWORD ADD failed: {joined(r)}")
    slot = m.group(1)
    try:
        g = b.command(f"PASSWORD GET {slot}")
        require(find_line(g, "Title: HRNStitle"), f"title round-trip: {joined(g)}")
        require(find_line(g, "Username: hrnsuser"), f"user round-trip: {joined(g)}")
        require(find_line(g, "Password: hrnspass"), f"password round-trip: {joined(g)}")
        e = b.command(f"PASSWORD EDIT {slot} username hrnsuser2")
        require(find_line(e, "OK"), f"PASSWORD EDIT failed: {joined(e)}")
        g2 = b.command(f"PASSWORD GET {slot}")
        require(find_line(g2, "Username: hrnsuser2"), f"edit not applied: {joined(g2)}")
    finally:
        b.command(f"PASSWORD DEL {slot}")


def vcard_block(lines: list) -> list:
    """Return the lines from BEGIN:VCARD to END:VCARD, or [] without a complete card."""
    stripped = [line.strip() for line in lines]
    try:
        start = stripped.index("BEGIN:VCARD")
        end = stripped.index("END:VCARD", start)
    except ValueError:
        return []
    return stripped[start:end + 1]


def test_vcard(b: BadgeSerial) -> None:
    orig = vcard_block(b.command("VCARD GET"))
    had_own = bool(orig)
    body = ["BEGIN:VCARD", "VERSION:4.0", "FN:HRNS Test", "ORG:Harness", "END:VCARD"]
    r = b.paste("VCARD SET", body)
    require(find_line(r, "OK"), f"VCARD SET failed: {joined(r)}")
    try:
        g = b.command("VCARD GET")
        require(find_line(g, "FN:HRNS Test"), f"vCard round-trip failed: {joined(g)}")
    finally:
        if had_own:
            b.paste("VCARD SET", orig)
        else:
            b.command("VCARD DELETE")


def _gpg_reset(b: BadgeSerial) -> None:
    """Two-step destructive GPG reset: capture the random token and confirm it."""
    r = b.command("GPG RESET", timeout=8)
    m = match_line(r, r"GPG RESET ([0-9A-Fa-f]{4,8})")
    if m:
        b.command(f"GPG RESET {m.group(1)}", timeout=8)


def test_gpg(b: BadgeSerial) -> None:
    s = b.command("GPG STATUS", timeout=8)
    if find_line(s, "User-ID:"):
        raise SkipTest("a GPG key is already present; refusing to overwrite an identity")
    try:
        b.command("GPG GENERATE 1 harness@test", timeout=30)
        s2 = b.command("GPG STATUS", timeout=8)
        require(find_line(s2, "User-ID:"), f"no key after GENERATE: {joined(s2)}")
        e = b.command_until("GPG EXPORT", "END PGP", timeout=10)
        require(find_line(e, "BEGIN PGP PUBLIC KEY"), f"no armored key in EXPORT: {joined(e)}")
        require(find_line(e, "END PGP"), f"EXPORT armored block truncated: {joined(e)}")
    finally:
        _gpg_reset(b)


def _backup_cmd(b: BadgeSerial, cmd: str, timeout: float = 40) -> str:
    """Run a backup command whose PBKDF2 (200k iters, ~18 s) takes long; wait
    for the terminating OK/ERROR line."""
    b.drain()
    b.send(cmd)
    line = b.wait_for(["OK", "ERROR", "FAIL"], timeout=timeout)
    require(line is not None, f"{cmd}: no OK/ERROR within {timeout:.0f}s")
    return line


def test_backup(b: BadgeSerial) -> None:
    b.command("VFAT CD /")
    if match_line(b.command("VFAT LIST", timeout=6), r"\sbackup\.cdcbak$"):
        raise SkipTest("a backup file is already on the badge; refusing to overwrite it")
    passphrase = "HarnessBackupPass123"
    e = _backup_cmd(b, f"BACKUP EXPORT {passphrase}")
    require(e.startswith("OK"), f"BACKUP EXPORT failed: {e}")
    try:
        payload = _download_b64(b, "backup.cdcbak")
        require(payload, "no backup payload downloaded over VFAT")
        raw = base64.b64decode(payload)
        require(raw[:6] == b"CDCBAK", f"bad container magic: {raw[:6]!r}")
        require(raw[6] == 1, f"unexpected container version {raw[6]}")
        require(len(raw) >= 6 + 1 + 4 + 16 + 12 + 16, "container shorter than header+tag")
        w = _backup_cmd(b, f"BACKUP IMPORT WRONG{passphrase}")
        require(not w.startswith("OK"), f"wrong passphrase not rejected: {w}")
        i = _backup_cmd(b, f"BACKUP IMPORT {passphrase}")
        require(i.startswith("OK"), f"BACKUP IMPORT failed: {i}")
    finally:
        _backup_cmd(b, "BACKUP DELETE")


def test_lang(b: BadgeSerial) -> None:
    info = b.command("LANG INFO", timeout=6)
    require(info and not find_line(info, "Unknown command"), f"LANG INFO failed: {joined(info)}")
    r = b.command("LANG RELOAD", timeout=8)
    require(find_line(r, "OK"), f"LANG RELOAD failed: {joined(r)}")


def test_settings(b: BadgeSerial) -> None:
    t = b.command("GET_TIME")
    require(match_line(t, r"\b\d{2}:\d{2}:\d{2}\b"), f"GET_TIME format: {joined(t)}")
    s = b.command("SET_TIME 12:34:56")
    require(find_line(s, "OK: Time set"), f"SET_TIME failed: {joined(s)}")
    t2 = b.command("GET_TIME")
    require(match_line(t2, r"\b12:34:\d{2}\b"), f"time not reflected: {joined(t2)}")
    n = b.command("NVS LIST", timeout=8)
    require(n and not find_line(n, "Unknown command"), f"NVS LIST failed: {joined(n)}")
    # Leave a sane wall clock.
    b.command(f"SET_DATE {int(time.time())}")


def test_wifi(b: BadgeSerial) -> None:
    st = b.command("WIFI STATUS", timeout=6)
    require(st and not find_line(st, "Unknown command"), f"WIFI STATUS failed: {joined(st)}")
    was_off = bool(find_line(st, "off")) or bool(find_line(st, "OFF"))
    on = b.command("WIFI ON", timeout=8)
    require(find_line(on, "OK"), f"WIFI ON failed: {joined(on)}")
    sc = b.command("WIFI SCAN", timeout=15)
    require(sc and not find_line(sc, "ERROR"), f"WIFI SCAN failed: {joined(sc)}")
    if was_off:
        b.command("WIFI OFF")


def test_tr01(b: BadgeSerial) -> None:
    s = b.command("TR01 STATUS", timeout=8)
    require(find_line(s, "Session:"), f"TR01 STATUS failed: {joined(s)}")
    if not find_line(s, "active"):
        b.note("TR01 session reported inactive")
    # TR01 SLOTS prints an ECC section, a blank line, then an R-Memory section;
    # read past the blank line until the R-Memory header rather than stopping.
    sl = b.command_until("TR01 SLOTS", "R-Memory Slots", timeout=8)
    require(find_line(sl, "ECC Key Slots"), f"TR01 SLOTS missing ECC section: {joined(sl)}")
    require(find_line(sl, "R-Memory Slots"), f"TR01 SLOTS missing R-Mem section: {joined(sl)}")


def test_attest(b: BadgeSerial) -> None:
    try:
        import datetime

        from cryptography import x509
        from cryptography.hazmat.primitives import hashes, serialization
        from cryptography.hazmat.primitives.asymmetric import ec
        from cryptography.x509.oid import NameOID
    except ImportError:
        raise SkipTest("python-cryptography not installed")

    r = b.command("ATTEST EXPORT", timeout=6)
    m = match_line(r, r"\b([0-9A-Fa-f]{130})\b")
    require(m, f"ATTEST EXPORT gave no 65-byte pubkey: {joined(r)}")
    badge_pub = ec.EllipticCurvePublicKey.from_encoded_point(
        ec.SECP256R1(), bytes.fromhex(m.group(1)))

    def make_cert(subject_pub) -> bytes:
        ca = ec.generate_private_key(ec.SECP256R1())
        name = x509.Name([x509.NameAttribute(NameOID.COMMON_NAME, u"CDC Harness CA")])
        return (x509.CertificateBuilder()
                .subject_name(name).issuer_name(name)
                .public_key(subject_pub).serial_number(1)
                .not_valid_before(datetime.datetime(2020, 1, 1))
                .not_valid_after(datetime.datetime(2040, 1, 1))
                .sign(ca, hashes.SHA256())
                .public_bytes(serialization.Encoding.DER))

    # Negative: a cert whose subject key is NOT the badge's must be rejected
    # (proves the firmware verifies the cert binds to slot-0, not blind-stores).
    other_pub = ec.generate_private_key(ec.SECP256R1()).public_key()
    neg = b.paste("ATTEST IMPORT", _hex_lines(make_cert(other_pub)), timeout=8)
    require(not find_line(neg, "imported"),
            f"mismatched attestation cert was accepted: {joined(neg)}")

    # Positive: a cert over the badge's own attestation key is accepted.
    try:
        pos = b.paste("ATTEST IMPORT", _hex_lines(make_cert(badge_pub)), timeout=8)
        require(find_line(pos, "imported") or find_line(pos, "OK"),
                f"valid attestation cert rejected: {joined(pos)}")
    finally:
        b.command("ATTEST CLEAR", timeout=6)


def _confirmed_command(b: BadgeSerial, cmd: str, needle: str) -> list:
    """Run a shell command that asks on the badge and answer its prompt, whose
    text contains `needle`, with DBG KEY Y; returns the lines after the key.
    SkipTest without the agent firmware."""
    agent = Agent(link=b, pin=b.pin)
    try:
        agent.wait_feedback()
    except AgentError as exc:
        raise SkipTest(f"needs the agent firmware for the confirmation on the badge ({exc})")
    b.send(cmd)
    require(b.wait_for(("Confirm on the badge",), timeout=8), f"{cmd.split()[1]} did not ask on the badge")
    top = agent.view()["top"]
    require(top["name"] == "ConfirmView" and needle in top.get("text", ""), f"unexpected prompt: {top}")
    time.sleep(PROMPT_MIN_SHOWN_S)
    agent.press("Y")
    return b.collect(timeout=30)


def test_gpg_xsign(b: BadgeSerial) -> None:
    """Import, cross-sign and export a peer key with the own signature key,
    Ed25519, P-256 or RSA; without an own key an Ed25519 key is generated."""
    s = b.command("GPG STATUS", timeout=8)
    generated = False
    if not find_line(s, "User-ID:"):
        b.command("GPG GENERATE 1 xsign@harness", timeout=30)
        s = b.command("GPG STATUS", timeout=8)
        require(find_line(s, "User-ID:"), f"no own key after GENERATE: {joined(s)}")
        generated = True

    payload = _gpg_key_payload(b"PeerHarnessXSIG", 1700000000)
    imported = False
    try:
        # Negative: a payload whose fingerprint does not reproduce is rejected.
        bad = bytearray(payload)
        bad[38] ^= 0xFF  # flip first fingerprint byte (offset 1+1+32+4)
        neg = b.paste("GPG RECV_IMPORT", _hex_lines(bytes(bad)), timeout=8)
        require(not find_line(neg, "OK"),
                f"corrupted-fingerprint key was accepted: {joined(neg)}")

        # Positive: the firmware re-derives the V4 fingerprint and accepts it.
        pos = b.paste("GPG RECV_IMPORT", _hex_lines(payload), timeout=8)
        require(find_line(pos, "OK"),
                f"valid peer key rejected (V4 fp replication?): {joined(pos)}")
        imported = True

        lst = b.command("GPG RECV_LIST", timeout=8)
        mi = match_line(lst, r"\[(\d+)\]\s*PeerHarnessXSIG")
        require(mi, f"imported peer key not listed: {joined(lst)}")
        idx = mi.group(1)

        # A received key exports without cross-signing, carrying the DEC
        # encryption subkey so a peer can encrypt to it.
        ex0 = b.command_until(f"GPG RECV_EXPORT {idx}", "END PGP", timeout=10)
        require(find_line(ex0, "BEGIN PGP PUBLIC KEY"),
                f"RECV_EXPORT produced no armored block: {joined(ex0)}")
        tags0 = _packet_tags(_dearmor(joined(ex0)))
        require(14 in tags0,
                f"no encryption subkey (tag 14) in unsigned export: {tags0}")

        info = match_line(b.command(f"GPG RECV_INFO {idx}", timeout=8),
                          r"^Fingerprint V4: ([0-9A-F]{40})$")
        require(info, "RECV_INFO printed no fingerprint")
        fpr = info.group(1)
        other = ("0" if fpr[0] != "0" else "1") + fpr[1:]
        for sub in ("RECV_CROSS_SIGN", "RECV_DELETE"):
            r = b.command(f"GPG {sub} {idx} {other}", timeout=8)
            require(match_line(r, r"^ERROR: fingerprint does not match"),
                    f"{sub} took another fingerprint: {joined(r)}")

        cs = _confirmed_command(b, f"GPG RECV_CROSS_SIGN {idx} {fpr}", "PeerHarnessXSIG")
        require(find_line(cs, "OK"), f"RECV_CROSS_SIGN failed: {joined(cs)}")

        ex = b.command_until(f"GPG RECV_EXPORT {idx}", "END PGP", timeout=10)
        require(find_line(ex, "BEGIN PGP PUBLIC KEY"),
                f"RECV_EXPORT produced no armored block: {joined(ex)}")
        require(find_line(ex, "END PGP"),
                f"RECV_EXPORT armored block was truncated (no END): {joined(ex)}")
        tags = _packet_tags(_dearmor(joined(ex)))
        require(6 in tags, f"no public-key packet (tag 6) in export: {tags}")
        require(13 in tags, f"no user-id packet (tag 13) in export: {tags}")
        require(tags.count(2) == tags0.count(2) + 1,
                f"no certification signature packet (tag 2): {tags}")
        require(14 in tags, f"no encryption subkey (tag 14) in export: {tags}")
    finally:
        if imported:
            md = match_line(b.command("GPG RECV_LIST", timeout=8),
                            r"\[(\d+)\]\s*PeerHarnessXSIG")
            if md:
                b.command(f"GPG RECV_DELETE {md.group(1)}", timeout=8)
        if generated:
            _gpg_reset(b)


def received_vcards(lines: list) -> dict:
    """Map id to display name from the lines of VCARD LIST (`<id>  <name>`)."""
    out = {}
    for line in lines:
        m = re.match(r"^(\d+)\s+(.*)$", line.strip())
        if m:
            out[m.group(1)] = m.group(2)
    return out


def test_vcard_add(b: BadgeSerial) -> None:
    """VCARD ADD stores a received card under a new id; a paste that is no
    vCard and an aborted paste store nothing. The new card is deleted."""
    before = received_vcards(b.command("VCARD LIST"))
    body = ["BEGIN:VCARD", "VERSION:4.0", "FN:HRNS Added", "ORG:Harness", "END:VCARD"]
    added = set()
    try:
        r = b.paste("VCARD ADD", body)
        require(find_line(r, "OK: vCard added"), f"VCARD ADD failed: {joined(r)}")
        after = received_vcards(b.command("VCARD LIST"))
        added = set(after) - set(before)
        require(len(added) == 1, f"VCARD ADD gave {len(added)} new ids: {after}")
        new_id = next(iter(added))
        require("HRNS Added" in after[new_id], f"listed as '{after[new_id]}'")
        g = b.command(f"VCARD GET {new_id}")
        require(find_line(g, "FN:HRNS Added") and find_line(g, "ORG:Harness"),
                f"received card round-trip failed: {joined(g)}")
        bad = b.paste("VCARD ADD", ["HRNS no card"])
        require(match_line(bad, r"^ERROR: "), f"a paste without a vCard was accepted: {joined(bad)}")
        aborted = b.paste("VCARD ADD", body, terminator="ABORT")
        require(find_line(aborted, "ABORTED"), f"ABORT not confirmed: {joined(aborted)}")
        now = received_vcards(b.command("VCARD LIST"))
        require(now == after, f"a refused or aborted paste changed the list: {now}")
    finally:
        for card_id in added:
            b.command(f"VCARD DELETE {card_id}")
    require(received_vcards(b.command("VCARD LIST")) == before, "received cards not restored")


@dataclass(frozen=True)
class SettingCheck:
    """One setting of the shell: the command reading it, the regex whose
    group 1 is the value, two valid values (the test takes the one that
    differs from the current value) and an argument the command refuses."""
    cmd: str
    value: str
    choices: Tuple[str, str]
    invalid: str
    refused: str
    ok: str


# Settings with a shell command (website dev/proto/serial-commands.md). A row
# whose command is not registered (module not started) is skipped.
SETTING_CHECKS = [
    SettingCheck("TZ", r"^([+-]\d+)$", ("+3", "+4"), "15",
                 r"^ERROR: Invalid offset\. Use -12 to \+14 hours$", r"^OK: Timezone set to [+-]\d+$"),
    SettingCheck("TZ DST", r"^(on|off)$", ("on", "off"), "MAYBE",
                 r"^Usage: TZ DST \[ON\|OFF\]$", r"^OK: Daylight saving time (on|off)$"),
    SettingCheck("BRIGHTNESS", r"^(\d+)%$", ("40", "60"), "101",
                 r"^Usage: BRIGHTNESS \[0-100\]$", r"^OK: Brightness set to \d+%$"),
    SettingCheck("AUTOSLEEP", r"^(\d+) min$", ("7", "8"), "61",
                 r"^Usage: AUTOSLEEP \[0-60\]$", r"^OK: Auto sleep set to \d+ min$"),
    SettingCheck("USBSVC UNLOCK_LIMIT", r"^(\d+) min$", ("45", "46"), "481",
                 r"^Usage: USBSVC UNLOCK_LIMIT \[0-480\]$", r"^OK: USB unlock limit set to \d+ min$"),
    SettingCheck("USBHID UNICODE", r"^(ASCII|WINDOWS|LINUX|MACOS)$", ("LINUX", "MACOS"), "KLINGON",
                 r"^Usage: USBHID UNICODE \[", r"^OK: Unicode method (LINUX|MACOS|ASCII|WINDOWS)$"),
    SettingCheck("BLEHID UNICODE", r"^(ASCII|WINDOWS|LINUX|MACOS)$", ("LINUX", "MACOS"), "KLINGON",
                 r"^Usage: BLEHID UNICODE \[", r"^OK: Unicode method (LINUX|MACOS|ASCII|WINDOWS)$"),
    SettingCheck("BLEKBD LAYOUT", r"^([A-Z]+) -> ", ("US", "DE"), "QQ",
                 r"^Usage: BLEKBD LAYOUT \[AUTO\|US", r"^OK: keyboard layout (US|DE) -> "),
]


def other_choice(check: SettingCheck, current: str) -> str:
    """The value of `check.choices` that differs from `current`."""
    return check.choices[1] if current == check.choices[0] else check.choices[0]


def _read_setting(b: BadgeSerial, check: SettingCheck) -> Optional[str]:
    """Current value of a setting; None if its command is not registered."""
    lines = b.command(check.cmd)
    if find_line(lines, "Unknown command"):
        return None
    m = match_line(lines, check.value)
    require(m, f"{check.cmd}: no value in {joined(lines)}")
    return m.group(1)


def test_setting_commands(b: BadgeSerial) -> None:
    """Every row of SETTING_CHECKS: read, set the other value, read it back,
    refuse an invalid argument without a change, restore the value read."""
    failures, skipped = [], []
    for check in SETTING_CHECKS:
        orig = _read_setting(b, check)
        if orig is None:
            skipped.append(check.cmd)
            continue
        new = other_choice(check, orig)
        try:
            r = b.command(f"{check.cmd} {new}")
            if not match_line(r, check.ok):
                failures.append(f"{check.cmd} {new}: {joined(r)}")
                continue
            if _read_setting(b, check) != new:
                failures.append(f"{check.cmd} did not read back {new}")
            r = b.command(f"{check.cmd} {check.invalid}")
            if not match_line(r, check.refused):
                failures.append(f"{check.cmd} {check.invalid} not refused: {joined(r)}")
            if _read_setting(b, check) != new:
                failures.append(f"{check.cmd} {check.invalid} changed the value")
        finally:
            b.command(f"{check.cmd} {orig}")
        if _read_setting(b, check) != orig:
            failures.append(f"{check.cmd} not restored to {orig}")
    if skipped:
        b.note("not registered (module not started), skipped: " + ", ".join(skipped))
    require(not failures, "; ".join(failures))


def _status_fields(lines: list) -> dict:
    """`Key: value` lines of BLE STATUS and BEACON STATUS as a dict."""
    out = {}
    for line in lines:
        m = re.match(r"^(\w+):\s+(.*)$", line.strip())
        if m:
            out[m.group(1)] = m.group(2)
    return out


def _switch(b: BadgeSerial, cmd: str, on: bool, ok: str) -> None:
    r = b.command(f"{cmd} {'ON' if on else 'OFF'}", timeout=10)
    require(match_line(r, ok), f"{cmd} {'ON' if on else 'OFF'}: {joined(r)}")


BEACON_NAME_MAX = 31
BEACON_TEST_NAME = "QA-Beacon"


def test_ble_beacon(b: BadgeSerial) -> None:
    """BLE ON/OFF and the BEACON switches and name: each change shows in the
    status; a too long name and a bad SEARCH argument are refused. Radio,
    switches and name are restored, a default name as the default."""
    ble = _status_fields(b.command("BLE STATUS"))
    if "Enabled" not in ble:
        raise SkipTest("BLE STATUS gave no radio state (no Bluetooth or command missing)")
    beacon = _status_fields(b.command("BEACON STATUS"))
    require({"Send", "Search", "Name"} <= set(beacon), f"BEACON STATUS: {beacon}")
    ble_on = ble["Enabled"] == "yes"
    send_on, search_on = beacon["Send"] == "on", beacon["Search"] == "on"
    default_name = None
    try:
        _switch(b, "BLE", not ble_on, r"^OK: Bluetooth (on|off)$")
        now = _status_fields(b.command("BLE STATUS"))
        require(now.get("Enabled") == ("no" if ble_on else "yes"), f"BLE switch not applied: {now}")
        _switch(b, "BLE", not ble_on, r"^OK: already (on|off)$")

        _switch(b, "BEACON SEARCH", not search_on, r"^OK: Beacon search (on|off)$")
        r = b.command("BEACON SEARCH MAYBE")
        require(match_line(r, r"^Usage: BEACON SEARCH ON\|OFF$"), f"bad SEARCH argument: {joined(r)}")
        _switch(b, "BEACON", not send_on, r"^OK: Beacon (on|off)$")
        now = _status_fields(b.command("BEACON STATUS"))
        require(now.get("Search") == ("off" if search_on else "on")
                and now.get("Send") == ("off" if send_on else "on"), f"beacon switches: {now}")

        m = match_line(b.command("BEACON NAME"), r'^OK: Beacon name set to "(.*)"$')
        require(m, "BEACON NAME without a name did not set the default name")
        default_name = m.group(1)
        r = b.command(f"BEACON NAME {BEACON_TEST_NAME}")
        require(find_line(r, f'"{BEACON_TEST_NAME}"'), f"BEACON NAME: {joined(r)}")
        r = b.command("BEACON NAME " + "x" * (BEACON_NAME_MAX + 1))
        require(match_line(r, r"^ERROR: Name too long"), f"too long name accepted: {joined(r)}")
        now = _status_fields(b.command("BEACON STATUS"))
        require(now.get("Name") == BEACON_TEST_NAME, f"beacon name: {now}")
    finally:
        if default_name is not None:
            restore = "" if beacon["Name"] == default_name else f" {beacon['Name']}"
            b.command("BEACON NAME" + restore)
        b.command(f"BEACON SEARCH {'ON' if search_on else 'OFF'}")
        b.command(f"BEACON {'ON' if send_on else 'OFF'}", timeout=10)
        b.command(f"BLE {'ON' if ble_on else 'OFF'}", timeout=10)
    now = _status_fields(b.command("BEACON STATUS"))
    require((now.get("Send"), now.get("Search"), now.get("Name"))
            == (beacon["Send"], beacon["Search"], beacon["Name"]), f"beacon not restored: {now}")
    require(_status_fields(b.command("BLE STATUS")).get("Enabled") == ble["Enabled"],
            "Bluetooth not restored")


GPG_UIF_FIXED = ("CACHED_FIXED", "FIXED")
PIV_SPARE_KEYS = ("9A", "9C", "9D", "9E")


def _uif_modes(lines: list) -> dict:
    """Key to mode from the lines of GPG UIF (`SIG CACHED`)."""
    return dict(m.groups() for m in (re.match(r"^(SIG|DEC|AUT|ATT) (OFF|CACHED|ON|CACHED_FIXED|FIXED)$",
                                              line.strip()) for line in lines) if m)


def _piv_policies(lines: list) -> dict:
    """Key reference to policy from the lines of PIV TOUCH (`9A ALWAYS`)."""
    return dict(m.groups() for m in (re.match(r"^([0-9A-F]{2}) (OFF|CACHED|ALWAYS)$", line.strip())
                                     for line in lines) if m)


def test_touch_policies(b: BadgeSerial) -> None:
    """GPG UIF and PIV TOUCH list the policies and refuse every change the
    shell may not make: a lower policy, a permanent one without CONFIRM, a
    bad argument, a missing key. Read-only: nothing is stored."""
    uif = b.command("GPG UIF")
    require(not find_line(uif, "Unknown command"), "GPG UIF not registered")
    modes = _uif_modes(uif)
    require(set(modes) == {"SIG", "DEC", "AUT", "ATT"} and find_line(uif, "OK"), f"GPG UIF: {joined(uif)}")
    r = b.command("GPG UIF SIG BOGUS")
    require(match_line(r, r"^Usage: GPG UIF "), f"bad mode not refused: {joined(r)}")
    for key, mode in modes.items():
        if mode in GPG_UIF_FIXED:
            cmd, refused = f"GPG UIF {key} ON", rf"^ERROR: {key} is permanent until GPG RESET$"
        elif mode == "OFF":
            cmd, refused = f"GPG UIF {key} FIXED", r"^ERROR: FIXED stays until GPG RESET, repeat with CONFIRM$"
        else:
            cmd, refused = f"GPG UIF {key} OFF", r"^ERROR: A mode that asks less often needs the badge"
        r = b.command(cmd)
        require(match_line(r, refused), f"{cmd}: {joined(r)}")
    require(_uif_modes(b.command("GPG UIF")) == modes, "GPG UIF changed by a refused command")

    touch = b.command("PIV TOUCH")
    if find_line(touch, "Unknown command"):
        b.note("PIV TOUCH not registered (mod_piv not started), PIV part skipped")
        return
    keys = _piv_policies(touch)
    require(find_line(touch, "OK"), f"PIV TOUCH: {joined(touch)}")
    r = b.command("PIV TOUCH 9A BOGUS")
    require(match_line(r, r"^Usage: PIV TOUCH "), f"bad policy not refused: {joined(r)}")
    for key in keys:
        r = b.command(f"PIV TOUCH {key} OFF")
        require(match_line(r, rf"^ERROR: Key {key} is \w+; only a stricter policy can be set$"),
                f"PIV TOUCH {key} OFF: {joined(r)}")
    spare = next((k for k in PIV_SPARE_KEYS if k not in keys), None)
    if spare:
        r = b.command(f"PIV TOUCH {spare} ALWAYS")
        require(match_line(r, rf"^ERROR: No PIV key {spare}$"), f"PIV TOUCH on a missing key: {joined(r)}")
    require(_piv_policies(b.command("PIV TOUCH")) == keys, "PIV TOUCH changed by a refused command")


AUTO_TESTS = [
    Test("A-SYS", "System smoke", test_sys, frs="-", interaction="serial"),
    Test("A-PIN", "PIN change round-trip", test_pin, frs="FR-001/007",
         interaction="serial", flags=("mutating",)),
    Test("A-LOCK", "Serial-AUTH retry countdown + restore by correct PIN", test_lockout,
         frs="FR-002/003", interaction="serial", flags=("mutating",)),
    Test("A-2FA", "TOTP code round-trip", test_2fa, frs="FR-020/023",
         interaction="serial", flags=("mutating",)),
    Test("A-PWD", "Password vault CRUD", test_password, frs="FR-030/032",
         interaction="serial", flags=("mutating",)),
    Test("A-VCARD", "vCard storage round-trip", test_vcard, frs="FR-054",
         interaction="serial", flags=("mutating",)),
    Test("A-GPG", "GPG key generate/export", test_gpg, frs="FR-040/044",
         interaction="serial", flags=("mutating",)),
    Test("A-BACKUP", "Backup export/import round-trip", test_backup, frs="FR-060/063",
         interaction="serial", flags=("mutating",)),
    Test("A-LANG", "i18n overlay reload", test_lang, frs="FR-100", interaction="serial"),
    Test("A-SET", "Settings / time / NVS", test_settings, frs="FR-091/094",
         interaction="serial", flags=("mutating",)),
    Test("A-WIFI", "WiFi control", test_wifi, frs="FR-090", interaction="serial"),
    Test("A-TR01", "Secure-element health", test_tr01, frs="slot map", interaction="serial"),
    Test("A-ATTEST", "FIDO2 attestation cert import + key-match reject", test_attest,
         frs="FR-010/017", interaction="serial", flags=("mutating",)),
    Test("A-GPG-XSIGN", "GPG cross-sign received key (+fingerprint reject)", test_gpg_xsign,
         frs="FR-044", interaction="serial", flags=("mutating",)),
    Test("A-VCARD-ADD", "VCARD ADD received card (+invalid and aborted paste)", test_vcard_add,
         frs="FR-054", interaction="serial", flags=("mutating",)),
    Test("A-SETCMD", "Setting commands: read, set, read back, refuse, restore", test_setting_commands,
         frs="FR-091/094", interaction="serial", flags=("mutating",)),
    Test("A-BLE", "BLE and BEACON switches and name", test_ble_beacon, frs="FR-050",
         interaction="serial", flags=("mutating",)),
    Test("A-TOUCH", "GPG UIF / PIV TOUCH listing and refusals", test_touch_policies,
         frs="FR-040", interaction="serial"),
]
