#!/usr/bin/env python3
"""On-device test runner for CDC Badge OS.

Runs the fully-automatic catalog first (serial-only, unattended); with
--clients it then runs the host-client catalog (python-fido2, gpg, ykman,
plugin commands; confirmations on the badge come from DBG, so it needs the
agent firmware for those); with --semi it appends the semi-automatic catalog
last (operator-assisted). Both are optional:
this is a developer/QA tool, never a CI gate. The release under test is flashed
once; no test or alternate-profile firmware is ever flashed.

Usage:
    python tools/ondevice/run.py --list
    python tools/ondevice/run.py
    python tools/ondevice/run.py --mutating --slow
    python tools/ondevice/run.py --clients --mutating
    python tools/ondevice/run.py --semi
    python tools/ondevice/run.py --only A-PWD,A-2FA

The PIN comes from $BADGE_PIN, else from a prompt; an empty answer skips AUTH.
The host-client catalog also reads BADGE_PW1 (OpenPGP user PIN, default
123456), BADGE_WIFI_SSID and BADGE_WIFI_PASS; none of them is printed.
--pin exists, but a value given there shows up in the process list and the
shell history.

Required: pyserial (`pip install pyserial`); for --clients also fido2, gpg and
ykman (a missing one skips its tests).
"""

import argparse
import getpass
import os
import sys
import time

sys.path.insert(0, os.path.dirname(os.path.dirname(os.path.abspath(__file__))))

from ondevice.catalog_auto import AUTO_TESTS                      # noqa: E402
from ondevice.catalog_client import CLIENT_TESTS                  # noqa: E402
from ondevice.catalog_semi import SEMI_TESTS                      # noqa: E402
from ondevice.link import BadgeSerial, SkipTest                   # noqa: E402

ALL_TESTS = AUTO_TESTS + CLIENT_TESTS + SEMI_TESTS


def print_catalog() -> None:
    print(f"{'ID':<14}{'CAT':<8}{'FLAGS':<11}{'INTERACTION':<15}FEATURE  [FRs]")
    for t in ALL_TESTS:
        flags = ",".join(t.flags) or "-"
        print(f"{t.id:<14}{t.category:<8}{flags:<11}{t.interaction:<15}"
              f"{t.feature}  [{t.frs}]")
    print(f"\n{len(AUTO_TESTS)} automatic, {len(CLIENT_TESTS)} host-client, "
          f"{len(SEMI_TESTS)} semi-automatic. All optional; semi runs last.")


def select_tests(args) -> list:
    only = {s.strip() for s in args.only.split(",")} if args.only else None
    if only:
        known = {t.id for t in ALL_TESTS}
        for unknown in sorted(only - known):
            print(f"WARNING: unknown test id '{unknown}'", file=sys.stderr)
        # Explicit selection: run exactly these, ignoring flag/semi gating.
        return [t for t in ALL_TESTS if t.id in only]

    chosen = []
    for t in ALL_TESTS:
        if t.category == "semi" and not args.semi:
            continue
        if t.category == "client" and not args.clients:
            continue
        if "mutating" in t.flags and not args.mutating:
            continue
        if "slow" in t.flags and not args.slow:
            continue
        chosen.append(t)
    return chosen


def main() -> int:
    ap = argparse.ArgumentParser(description=__doc__,
                                 formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--port", help="Serial port (auto-detected if omitted)")
    ap.add_argument("--pin", help="Badge PIN for AUTH (default: BADGE_PIN env, else a prompt)")
    ap.add_argument("--clients", action="store_true",
                    help="Also run the host-client catalog (FIDO2, gpg, ykman, PLUGIN CMD)")
    ap.add_argument("--semi", action="store_true",
                    help="Also run the semi-automatic catalog, after the automatic one")
    ap.add_argument("--mutating", action="store_true",
                    help="Include state-mutating tests (PIN change, GPG, backup)")
    ap.add_argument("--slow", action="store_true",
                    help="Include slow tests (L-DEEPSLEEP of the host-client catalog)")
    ap.add_argument("--only", metavar="IDS",
                    help="Comma-separated test ids to run exactly (ignores gating)")
    ap.add_argument("--list", action="store_true", help="List the catalog and exit")
    args = ap.parse_args()

    if args.list:
        print_catalog()
        return 0

    tests = select_tests(args)
    if not tests:
        print("No tests selected.")
        return 0

    pin = args.pin or os.environ.get("BADGE_PIN") or getpass.getpass("Badge PIN (empty: no AUTH): ")

    badge = BadgeSerial(port=args.port, pin=pin)
    try:
        badge.connect()
    except Exception as exc:
        sys.exit(f"ERROR: {exc}")
    print(f"Connected to {badge.port}. Testing the installed release as-is.\n")
    try:
        badge.authenticate()
    except Exception as exc:
        badge.close()
        sys.exit(f"ERROR: {exc}")

    results = []
    try:
        for t in tests:
            print(f"[{t.id}] {t.feature}")
            badge.drain()
            if badge.ensure_session():
                print("    | the shell session had ended, logged in again")
            start = time.time()
            try:
                t.fn(badge)
                status, detail = "PASS", ""
            except SkipTest as exc:
                status, detail = "SKIP", str(exc)
            except Exception as exc:  # CheckError or any device/IO failure
                status, detail = "FAIL", str(exc)
            elapsed = time.time() - start
            tail = f" - {detail}" if detail else ""
            print(f"    => {status} ({elapsed:.1f}s){tail}\n")
            results.append((t.id, status, detail))
    finally:
        badge.close()

    npass = sum(1 for _, s, _ in results if s == "PASS")
    nfail = sum(1 for _, s, _ in results if s == "FAIL")
    nskip = sum(1 for _, s, _ in results if s == "SKIP")
    print("=" * 60)
    for tid, status, detail in results:
        tail = f" - {detail}" if detail and status != "PASS" else ""
        print(f"  {status:<5} {tid}{tail}")
    print("=" * 60)
    print(f"{npass} passed, {nfail} failed, {nskip} skipped")
    return 1 if nfail else 0


if __name__ == "__main__":
    sys.exit(main())
