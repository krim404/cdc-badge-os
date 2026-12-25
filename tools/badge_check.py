"""Check that a serial port is a CDC Badge before a PIN goes to it."""

import os
import sys
import time

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from terminal_text import printable  # noqa: E402

# Field of the "Profile:" line of the VERSION reply, which needs no AUTH.
VERSION_MARK = "secure_serial="
REPLY_TIMEOUT_S = 5
QUIET_S = 0.3


def require_badge(p, timeout=REPLY_TIMEOUT_S):
    """Return once port `p` answered VERSION like a badge and is quiet, else exit."""
    p.write(b"VERSION\n")
    p.flush()
    p.timeout = QUIET_S
    deadline = time.time() + timeout
    found = False
    last = "none"
    while time.time() < deadline:
        line = p.readline().decode("utf-8", errors="replace").strip()
        if VERSION_MARK in line:
            found = True
        elif found and not line:
            return
        last = line or last
    if not found:
        sys.exit(f"ERROR: {p.port} does not answer VERSION like a CDC Badge (last reply: {printable(last)}), "
                 "PIN not sent; choose the port with --port")
