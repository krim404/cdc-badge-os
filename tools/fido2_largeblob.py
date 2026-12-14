#!/usr/bin/env python3
"""On-device FIDO2 authenticatorLargeBlobs (0x0C) round-trip test over USB-HID.

Drives the badge's CTAPHID interface with python-fido2: confirms the feature is
advertised in getInfo and reads the stored large-blob array. With --mutating it
then writes a recognisable large-blob array, reads it back through device NVS,
asserts a byte-exact round-trip and writes the original array back, also when
the run is interrupted; a failed restore is a FAIL. No button press is
required: a largeBlob write is gated by a pinUvAuth token (largeBlobWrite
permission), not user presence, so the run is fully unattended.

Usage:
    python tools/fido2_largeblob.py              # read-only checks
    python tools/fido2_largeblob.py --mutating   # write/read round-trip

When a ClientPIN is set, the PIN comes from $BADGE_PIN, else from a prompt.
--pin exists, but a value given there shows up in the process list and the
shell history.

Required: fido2 (`pip install fido2`).
"""

import argparse
import getpass
import os
import sys

try:
    from fido2.hid import CtapHidDevice
    from fido2.ctap2 import Ctap2, ClientPin
    from fido2.ctap2.blob import LargeBlobs
    from fido2.ctap2.pin import PinProtocolV1, PinProtocolV2
except ImportError:
    sys.exit("ERROR: install python-fido2 -> pip install fido2")

AAGUID_PREFIX = bytes.fromhex("cdcbad6e")  # CDC Badge AAGUID prefix


def find_badge() -> Ctap2:
    """Return a Ctap2 for the first CDC Badge CTAPHID device, else exit."""
    for dev in CtapHidDevice.list_devices():
        product = (dev.descriptor.product_name or "")
        try:
            ctap = Ctap2(dev)
        except Exception:
            continue
        if "badge" in product.lower() or bytes(ctap.info.aaguid).startswith(AAGUID_PREFIX):
            return ctap
    sys.exit("ERROR: no CDC Badge CTAPHID device found (is the badge plugged in?)")


def main() -> int:
    ap = argparse.ArgumentParser(description=__doc__,
                                 formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--pin", help="FIDO2 ClientPIN (default: BADGE_PIN env, else a prompt)")
    ap.add_argument("--mutating", action="store_true",
                    help="Overwrite the large-blob array for the round-trip, then restore it")
    args = ap.parse_args()

    ctap = find_badge()
    info = ctap.info

    if not info.options.get("largeBlobs"):
        print("FAIL: getInfo does not advertise largeBlobs")
        return 1
    max_arr = info.max_large_blob or 0
    print(f"largeBlobs advertised, maxSerializedLargeBlobArray={max_arr}")
    if max_arr < 64:
        print("FAIL: maxSerializedLargeBlobArray too small to be usable")
        return 1

    baseline = LargeBlobs(ctap).read_blob_array()
    print(f"baseline array: {len(baseline)} entry/entries")
    if not args.mutating:
        print("PASS: largeBlobs advertised and readable (write round-trip needs --mutating)")
        return 0

    # A write needs a pinUvAuth token only when a ClientPIN is set.
    pin_set = info.options.get("clientPin") is True
    proto = token = None
    if pin_set:
        proto = PinProtocolV2() if 2 in (info.pin_uv_protocols or []) else PinProtocolV1()
        cp = ClientPin(ctap, proto)
        pin = args.pin or os.environ.get("BADGE_PIN") or getpass.getpass("FIDO2 PIN: ")
        if not pin:
            print("FAIL: a ClientPIN is set; give it in BADGE_PIN or at the prompt")
            return 1
        try:
            token = cp.get_pin_token(pin, ClientPin.PERMISSION.LARGE_BLOB_WRITE)
        except Exception as exc:
            print(f"FAIL: could not obtain largeBlobWrite token: {exc}")
            return 1
        print("obtained pinUvAuth token with largeBlobWrite permission")
    else:
        print("no ClientPIN set; writing without a token")

    lb = LargeBlobs(ctap, proto, token)

    # A structurally valid large-blob array entry: ciphertext(1), nonce(2, 12 B),
    # origSize(3). The values are synthetic; we only assert exact persistence.
    marker = b"CDC-LARGEBLOB-HARNESS-" + os.urandom(8)
    entry = {1: marker, 2: bytes(range(12)), 3: len(marker)}
    restored = False
    try:
        try:
            lb.write_blob_array([entry])
        except Exception as exc:
            print(f"FAIL: write_blob_array rejected: {exc}")
            return 1

        read_back = lb.read_blob_array()
        ok = (len(read_back) == 1 and read_back[0].get(1) == marker
              and read_back[0].get(2) == bytes(range(12))
              and read_back[0].get(3) == len(marker))
    finally:
        try:
            lb.write_blob_array(list(baseline))
            restored = True
        except Exception as exc:
            print(f"FAIL: could not restore the original array of {len(baseline)} "
                  f"entry/entries: {exc}")
    if not restored:
        return 1

    if not ok:
        print(f"FAIL: round-trip mismatch; read back: {read_back}")
        return 1
    print(f"PASS: wrote {len(marker)}-byte blob entry and read it back byte-exact "
          f"through device NVS (digest verified by host)")
    return 0


if __name__ == "__main__":
    sys.exit(main())
