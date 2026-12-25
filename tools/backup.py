#!/usr/bin/env python3
"""
CDC Badge OS - backup tool.

Drives the on-device BACKUP serial command, transfers the single encrypted
backup file over the VFAT serial shell, and can decrypt/encrypt the container
off-device with just the passphrase (same format the firmware uses).

Binary container format (BackupManager.cpp <-> here, byte-identical):

    magic[6]      "CDCBAK"
    version       1 byte   (== 1)
    kdf_iters     uint32   little-endian (== 200000)
    salt          16 bytes
    nonce         12 bytes
    ciphertext    N bytes  (AES-256-GCM of the JSON document)
    gcm_tag       16 bytes

    key = PBKDF2-HMAC-SHA256(passphrase, salt, kdf_iters) -> 32 bytes
          (passphrase as NFC-normalised UTF-8 bytes, as the badge keys it)
    AES-256-GCM AAD = the header bytes (magic..nonce, i.e. everything before
    the ciphertext). Decrypting yields the plaintext JSON backup document.

    The binary container is stored base64-encoded on vFAT for text-safe serial
    transfer. --download / --upload / --decrypt / --encrypt all work with the
    base64-encoded form at the file boundary.

Modes:
    On-device trigger (serial, AUTH-gated):
        --export [<pass>]   BACKUP EXPORT  (badge writes /backup.cdcbak)
        --import [<pass>]   BACKUP IMPORT  (badge restores from /backup.cdcbak)
        --delete            BACKUP DELETE

    Transfer (VFAT serial shell):
        --download <out>    fetch /backup.cdcbak from the badge (base64 text,
                            checked against the size and CRC32 of VFAT GET)
        --upload <in>       stream a container to /backup.cdcbak (VFAT RECEIVE)

    Off-device crypto (no badge needed):
        --decrypt <in> --out <out.json>
        --encrypt <in.json> --out <out.cdcbak>

Secrets: the passphrase is asked for at a prompt (twice for --export and
--encrypt). The badge PIN comes from $BADGE_PIN, else from a prompt; an empty
answer skips AUTH. A passphrase after --export/--import or --pass, and a PIN
after --pin, are accepted too, but show up in the process list and the shell
history.

Examples:
    python tools/backup.py --export
    python tools/backup.py --download backup.cdcbak
    python tools/backup.py --decrypt backup.cdcbak --out backup.json
    python tools/backup.py --upload backup.cdcbak
    python tools/backup.py --import

Required: pyserial (only for badge modes), cryptography (for crypto modes).
"""

import argparse
import binascii
import getpass
import glob
import hashlib
import os
import re
import struct
import sys
import time
import unicodedata
from pathlib import Path

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from badge_check import require_badge  # noqa: E402

SERIAL_BAUD = 115200
ACK_TIMEOUT_S = 5
END_TIMEOUT_S = 15
# BACKUP EXPORT and IMPORT derive the key on the badge, which takes about 20 s.
BACKUP_TIMEOUT_S = 60
DEFAULT_CHUNK = 256

MAGIC = b"CDCBAK"
VERSION = 1
SALT_SIZE = 16
NONCE_SIZE = 12
TAG_SIZE = 16
KEY_SIZE = 32
KDF_ITERATIONS = 200000
HEADER_SIZE = len(MAGIC) + 1 + 4 + SALT_SIZE + NONCE_SIZE

DEVICE_FILE = "backup.cdcbak"


# --- Container crypto (no badge needed) ------------------------------------

def derive_key(passphrase, salt, iterations):
    return hashlib.pbkdf2_hmac("sha256", passphrase.encode("utf-8"), salt,
                               iterations, dklen=KEY_SIZE)


def encrypt_container(plaintext, passphrase):
    """Build a CDCBAK container from a plaintext JSON document."""
    try:
        from cryptography.hazmat.primitives.ciphers.aead import AESGCM
    except ImportError:
        sys.exit("ERROR: install cryptography -> pip install cryptography")
    import os
    salt = os.urandom(SALT_SIZE)
    nonce = os.urandom(NONCE_SIZE)
    header = MAGIC + bytes([VERSION]) + struct.pack("<I", KDF_ITERATIONS) + salt + nonce
    key = derive_key(passphrase, salt, KDF_ITERATIONS)
    # AESGCM appends the 16-byte tag to the ciphertext, matching the firmware
    # layout (ciphertext || tag).
    ct_and_tag = AESGCM(key).encrypt(nonce, plaintext, header)
    return header + ct_and_tag


def decrypt_container(container, passphrase):
    """Recover the plaintext JSON document from a CDCBAK container."""
    try:
        from cryptography.hazmat.primitives.ciphers.aead import AESGCM
    except ImportError:
        sys.exit("ERROR: install cryptography -> pip install cryptography")
    if len(container) < HEADER_SIZE + TAG_SIZE:
        raise ValueError("container too short")
    if container[:len(MAGIC)] != MAGIC:
        raise ValueError("bad magic (not a CDCBAK container)")
    version = container[len(MAGIC)]
    if version != VERSION:
        raise ValueError(f"unsupported container version {version}")
    off = len(MAGIC) + 1
    iterations = struct.unpack_from("<I", container, off)[0]
    if iterations != KDF_ITERATIONS:
        raise ValueError(f"unsupported kdf_iters {iterations}")
    off += 4
    salt = container[off:off + SALT_SIZE]
    off += SALT_SIZE
    nonce = container[off:off + NONCE_SIZE]
    off += NONCE_SIZE
    header = container[:HEADER_SIZE]
    ct_and_tag = container[HEADER_SIZE:]
    key = derive_key(passphrase, salt, KDF_ITERATIONS)
    return AESGCM(key).decrypt(nonce, ct_and_tag, header)


# --- Serial helpers (mirrors tools/upload.py) ------------------------------

def detect_port():
    for pattern in ("/dev/cu.usbmodem*", "/dev/ttyUSB*", "/dev/ttyACM*", "COM*"):
        ports = glob.glob(pattern)
        if ports:
            return ports[0]
    return None


def open_port(args):
    port = args.port or detect_port()
    if not port:
        sys.exit("ERROR: no USB serial port detected, use --port")
    try:
        import serial
    except ImportError:
        sys.exit("ERROR: install pyserial -> pip install pyserial")
    p = serial.Serial(port, SERIAL_BAUD, timeout=ACK_TIMEOUT_S)
    time.sleep(0.2)
    p.reset_input_buffer()
    return p


def readline(p, timeout=ACK_TIMEOUT_S):
    p.timeout = timeout
    return p.readline().decode("utf-8", errors="replace").rstrip("\r\n")


def drain(p, quiet=0.3):
    old = p.timeout
    p.timeout = quiet
    while p.readline():
        pass
    p.timeout = old


def send_line(p, line):
    # Bare LF terminator: with CRLF the badge executes on \r and the trailing
    # \n is swallowed as the first payload byte of a streamed upload.
    p.write((line + "\n").encode("utf-8"))
    p.flush()


def crc32(data):
    return binascii.crc32(data) & 0xFFFFFFFF


B64_ALPHABET = frozenset(b"ABCDEFGHIJKLMNOPQRSTUVWXYZ"
                         b"abcdefghijklmnopqrstuvwxyz0123456789+/=")


def is_b64_line(s):
    """True if `s` (bytes) is non-empty and contains only base64 characters."""
    return bool(s) and all(c in B64_ALPHABET for c in s)


# Last line of a VFAT GET reply: "OK <size> <crc32_hex>".
GET_END_LINE = re.compile(rb"OK (\d+) ([0-9a-fA-F]{8})")


def authenticate(p, pin):
    pin = pin or os.environ.get("BADGE_PIN") or getpass.getpass("Badge PIN (empty: no AUTH): ")
    if not pin:
        return
    require_badge(p)
    send_line(p, f"AUTH {pin}")
    deadline = time.time() + 5
    while time.time() < deadline:
        resp = readline(p, timeout=1)
        if not resp:
            continue
        u = resp.upper()
        if "AUTHENTICATED" in u or u.startswith("OK"):
            return
        if "UNKNOWN COMMAND" in u:  # build without FEATURE_SECURE_SERIAL
            return
        if "WRONG" in u or "LOCKED" in u or u.startswith("ERROR"):
            raise RuntimeError(f"AUTH failed: {resp}")
    raise RuntimeError("AUTH timed out (no OK response)")


def wait_for(p, prefixes, timeout=5):
    deadline = time.time() + timeout
    while time.time() < deadline:
        resp = readline(p, timeout=1)
        if not resp:
            continue
        s = resp.strip()
        while s.startswith(">"):
            s = s[1:].lstrip()
        for pref in prefixes:
            if s.startswith(pref):
                return s
    return None


def vfat_receive(p, relpath, data, progress=None):
    """Stream a file into the plugins partition via the VFAT serial shell."""
    total = len(data)
    p.reset_input_buffer()
    send_line(p, f"VFAT RECEIVE {relpath} {total} {crc32(data):08x}")
    ready = wait_for(p, ["READY", "ERR"], timeout=5)
    if ready is None:
        raise RuntimeError("no READY response from badge")
    if ready.startswith("ERR"):
        raise RuntimeError(f"badge refused upload: {ready}")
    sent = 0
    while sent < total:
        end = min(sent + DEFAULT_CHUNK, total)
        p.write(data[sent:end])
        p.flush()
        sent = end
        if progress:
            progress(sent / total)
    final = wait_for(p, ["OK", "ERR"], timeout=END_TIMEOUT_S)
    if not final or not final.startswith("OK"):
        raise RuntimeError(f"upload not finalised: {final!r}")
    return final


def read_passphrase(given, confirm=False):
    """Backup passphrase from --pass, else a prompt (asked twice with `confirm`).

    Returned in Unicode NFC, the precomposed form the badge produces.
    """
    if given:
        return unicodedata.normalize("NFC", given)
    value = getpass.getpass("Backup passphrase: ")
    if not value:
        sys.exit("ERROR: empty passphrase")
    if confirm and getpass.getpass("Repeat passphrase: ") != value:
        sys.exit("ERROR: passphrases differ")
    return unicodedata.normalize("NFC", value)


# --- Commands --------------------------------------------------------------

def cmd_trigger(args, sub, passphrase=None):
    p = open_port(args)
    authenticate(p, args.pin)
    line = f"BACKUP {sub}" + (f" {passphrase}" if passphrase else "")
    p.reset_input_buffer()
    send_line(p, line)
    resp = wait_for(p, ["OK", "ERROR"], timeout=BACKUP_TIMEOUT_S)
    print(resp or "(no response)")
    if not resp or not resp.startswith("OK"):
        sys.exit(1)


def cmd_upload(args):
    import base64
    path = Path(args.upload)
    if not path.is_file():
        sys.exit(f"ERROR: file not found: {path}")
    raw = path.read_bytes().strip()
    # The on-disk format is base64; decode to check the magic then re-encode
    # for upload (the badge expects the base64 text on vFAT).
    try:
        binary = base64.b64decode(raw)
    except Exception:
        sys.exit("ERROR: file is not valid base64 (not a .cdcbak file?)")
    if binary[:len(MAGIC)] != MAGIC:
        print("WARNING: decoded container does not start with the CDCBAK magic",
              file=sys.stderr)
    p = open_port(args)
    authenticate(p, args.pin)
    send_line(p, "VFAT CD /")
    drain(p)
    # Upload the base64 text (what the badge stores on vFAT).
    data = base64.b64encode(binary)
    print(f"Uploading -> /{DEVICE_FILE} ({path})")
    vfat_receive(p, DEVICE_FILE, data,
                 lambda f: print(f"  {f * 100:5.1f} %", end="\r"))
    print()


def vfat_get_b64(p, relpath):
    """Fetch a base64 text file via VFAT GET, checked against its end line.

    The reply shares the CDC channel with the command echo, debug log lines
    and the shell prompt; the payload itself is pure base64, so only base64
    lines count. The badge ends the file with "OK <size> <crc32_hex>"; the
    collected payload must match both.
    """
    p.reset_input_buffer()
    send_line(p, f"VFAT GET {relpath}")
    payload = b""
    p.timeout = END_TIMEOUT_S
    while True:
        line = p.readline()
        if not line:
            raise RuntimeError("transfer stalled before the end line")
        s = line.strip()
        while s.startswith(b">"):
            s = s[1:].lstrip()
        if is_b64_line(s):
            payload += s
            continue
        end = GET_END_LINE.fullmatch(s)
        if end:
            break
        if s.startswith(b"ERR"):
            raise RuntimeError(s.decode("utf-8", "replace"))
    size, crc = int(end[1]), int(end[2], 16)
    if len(payload) != size or crc32(payload) != crc:
        raise RuntimeError(f"incomplete or corrupt transfer: received {len(payload)} of {size} bytes "
                           f"(crc32 {crc32(payload):08x}, expected {crc:08x})")
    return payload


def cmd_download(args):
    import base64
    p = open_port(args)
    authenticate(p, args.pin)
    send_line(p, "VFAT CD /")
    drain(p)
    try:
        payload = vfat_get_b64(p, DEVICE_FILE)
    except RuntimeError as e:
        sys.exit(f"ERROR: {e}")
    try:
        container = base64.b64decode(payload, validate=True)
    except binascii.Error:
        container = b""
    if container[:len(MAGIC)] != MAGIC or len(container) < HEADER_SIZE + TAG_SIZE:
        sys.exit(f"ERROR: /{DEVICE_FILE} is not a CDCBAK container")
    Path(args.download).write_bytes(payload)
    print(f"Wrote {len(payload)} bytes to {args.download}")


def cmd_decrypt(args):
    import base64
    raw = Path(args.decrypt).read_bytes().strip()
    try:
        container = base64.b64decode(raw)
    except Exception:
        sys.exit("ERROR: input is not valid base64 (not a .cdcbak file?)")
    try:
        from cryptography.exceptions import InvalidTag
    except ImportError:
        sys.exit("ERROR: install cryptography -> pip install cryptography")
    try:
        plaintext = decrypt_container(container, args.passphrase)
    except ValueError as e:
        sys.exit(f"ERROR: {e}")
    except InvalidTag:
        sys.exit("ERROR: wrong passphrase or damaged container")
    # The plaintext holds every secret of the backup: owner-only, never over an existing file.
    try:
        fd = os.open(args.out, os.O_WRONLY | os.O_CREAT | os.O_EXCL, 0o600)
    except FileExistsError:
        sys.exit(f"ERROR: {args.out} exists; choose another --out")
    with os.fdopen(fd, "wb") as f:
        f.write(plaintext)
    print(f"Decrypted {len(plaintext)} bytes -> {args.out} (mode 0600)")


def cmd_encrypt(args):
    import base64
    plaintext = Path(args.encrypt).read_bytes()
    container = encrypt_container(plaintext, args.passphrase)
    encoded = base64.b64encode(container)
    Path(args.out).write_bytes(encoded)
    print(f"Encrypted -> {args.out} ({len(encoded)} bytes base64)")


def main():
    ap = argparse.ArgumentParser(description=__doc__,
                                 formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--port", help="Serial port (auto-detected if omitted)")
    ap.add_argument("--pin", help="Badge PIN for AUTH (default: BADGE_PIN env, else a prompt)")
    ap.add_argument("--pass", dest="passphrase", help="Backup passphrase (default: a prompt)")
    grp = ap.add_mutually_exclusive_group(required=True)
    grp.add_argument("--export", nargs="?", const="", metavar="PASS",
                     help="Trigger BACKUP EXPORT on the badge (passphrase: PASS, --pass or a prompt)")
    grp.add_argument("--import", dest="import_", nargs="?", const="", metavar="PASS",
                     help="Trigger BACKUP IMPORT on the badge (passphrase: PASS, --pass or a prompt)")
    grp.add_argument("--delete", action="store_true", help="Trigger BACKUP DELETE")
    grp.add_argument("--upload", metavar="FILE", help="Upload a container to the badge")
    grp.add_argument("--download", metavar="OUT", help="Download the badge container")
    grp.add_argument("--decrypt", metavar="FILE", help="Decrypt a container off-device")
    grp.add_argument("--encrypt", metavar="JSON", help="Encrypt a JSON file off-device")
    ap.add_argument("--out", help="Output path (for --decrypt / --encrypt)")
    args = ap.parse_args()

    if args.export is not None:
        cmd_trigger(args, "EXPORT", read_passphrase(args.export or args.passphrase, confirm=True))
    elif args.import_ is not None:
        cmd_trigger(args, "IMPORT", read_passphrase(args.import_ or args.passphrase))
    elif args.delete:
        cmd_trigger(args, "DELETE")
    elif args.upload:
        cmd_upload(args)
    elif args.download:
        cmd_download(args)
    elif args.decrypt:
        if not args.out:
            ap.error("--decrypt requires --out")
        args.passphrase = read_passphrase(args.passphrase)
        cmd_decrypt(args)
    elif args.encrypt:
        if not args.out:
            ap.error("--encrypt requires --out")
        args.passphrase = read_passphrase(args.passphrase, confirm=True)
        cmd_encrypt(args)


if __name__ == "__main__":
    main()
