#!/usr/bin/env python3
"""
CDC Badge OS - unified upload tool.

One tool, several modes selected by the parameters you pass; all share the
USB-CDC serial port and the AUTH PIN (FEATURE_SECURE_SERIAL). The PIN comes
from $BADGE_PIN, else from a prompt; an empty answer skips AUTH. --pin exists,
but a value given there shows up in the process list and the shell history.

Modes:
    Plugin   --wasm <f> --meta <f> [--lang <f>]   install/update a plugin
             --list | --info <id> | --delete <id> | --start <id> | --stop
    Overlay  --lang-overlay <lang_<code>.json>     write a UI language file and
                                                   the kbd_<code>.json beside it
                                                   to system/i18n/ + reload it
    File     --put <local> [--dir <vfat-dir>] [--name <n>]
                                                   stream a file into the
                                                   plugins partition via
                                                   VFAT RECEIVE

Examples:
    python tools/upload.py --wasm hello.wasm --meta hello.meta.json
    python tools/upload.py --lang-overlay assets/i18n/lang_de.json
    python tools/upload.py --put notes.txt --dir data
    python tools/upload.py --list

Required: pyserial (`pip install pyserial`).
"""

import argparse
import binascii
import getpass
import glob
import json
import os
import re
import sys
import time
from pathlib import Path

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import kbd_maps  # noqa: E402
from badge_check import require_badge  # noqa: E402
from terminal_text import printable  # noqa: E402

DEFAULT_CHUNK = 256
SERIAL_BAUD   = 115200
ACK_TIMEOUT_S = 5
# The badge ends an upload after UPLOAD_IDLE_S without a byte (ICommandRegistry::
# BYTE_MODE_IDLE_LIMIT_MS). Waiting longer than that for the final reply means
# the port carries commands again when it times out, so PLUGIN ABORT is never
# taken as payload.
UPLOAD_IDLE_S = 15
END_TIMEOUT_S = UPLOAD_IDLE_S + 5
# The firmware's plugin id rule (components/plugin_manager/include/plugin_manager/PluginId.h).
PLUGIN_ID_RE = re.compile(r"[a-z][a-z0-9_]{1,31}")
# Whitespace or a control character ends or splits a shell command line.
SHELL_BREAK_RE = re.compile(r"[\s\x00-\x1f\x7f]")


def detect_port():
    for pattern in ("/dev/cu.usbmodem*", "/dev/ttyUSB*", "/dev/ttyACM*", "COM*"):
        ports = glob.glob(pattern)
        if ports:
            return ports[0]
    return None


def check_plugin_id(plugin_id):
    """Return plugin_id if it follows the firmware's id rule, else exit."""
    if not isinstance(plugin_id, str) or not PLUGIN_ID_RE.fullmatch(plugin_id):
        sys.exit(f"ERROR: invalid plugin id {plugin_id!r} (expected [a-z][a-z0-9_]{{1,31}})")
    return plugin_id


def check_shell_word(value, what):
    """Return value if it fits into one word of a shell command line, else exit."""
    if not value or SHELL_BREAK_RE.search(value):
        sys.exit(f"ERROR: {what} {value!r} must not be empty or contain whitespace or control characters")
    return value


def require_port(args):
    port = args.port or detect_port()
    if not port:
        sys.exit("ERROR: no USB serial port detected, use --port")
    return port


def open_port(port):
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
    return printable(p.readline().decode("utf-8", errors="replace").rstrip("\r\n"), keep="\t")


def drain(p, quiet=0.3):
    """Discard pending input until the port stays quiet for `quiet` seconds.

    Each serial command echoes a `[D][SERIAL] Executing: ...` debug line plus
    its own reply, so a fire-and-forget setup command (CD/MKDIR) leaves more
    than one line behind. Draining keeps those out of the next command's
    response window.
    """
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


def authenticate(p, pin):
    """AUTH <pin>; required when FEATURE_SECURE_SERIAL is enabled."""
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
    """Read lines until one starts with any prefix, skipping echoes/prompts."""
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


# --- File receive protocol (raw binary stream, whole-file CRC) -------------
# One mechanism for every file the badge accepts: a command arms a byte
# interceptor and replies READY, then `size` raw bytes follow whose CRC32 is
# verified. Plugin install uses "PLUGIN UPLOAD*", everything else "VFAT RECEIVE".

_KIND_CMD = {"wasm": "UPLOAD", "aot": "UPLOAD_AOT", "meta": "UPLOAD_META", "lang": "UPLOAD_LANG"}


def stream_payload(p, command, data, progress=None):
    """Send `command` (arms the receiver), then stream `data` and wait for OK.

    `command` is the subcommand without the trailing "<size> <crc>", e.g.
    "PLUGIN UPLOAD hello" or "VFAT RECEIVE data/notes.txt".
    """
    total = len(data)
    # Drop any leftover output from preceding setup commands so the READY
    # handshake is matched against this command's reply only, not a stale
    # "ERR: already exists" from an earlier MKDIR.
    p.reset_input_buffer()
    send_line(p, f"{command} {total} {crc32(data):08x}")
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


def upload_plugin_file(p, plugin_id, path, kind, progress=None):
    return stream_payload(p, f"PLUGIN {_KIND_CMD[kind]} {plugin_id}",
                          Path(path).read_bytes(), progress)


def vfat_receive(p, relpath, data, progress=None):
    """Stream a file into the plugins partition via the VFAT serial shell."""
    return stream_payload(p, f"VFAT RECEIVE {relpath}", data, progress)


def safe_abort(p):
    try:
        send_line(p, "PLUGIN ABORT")
        readline(p, timeout=1)
    except Exception:
        pass


# --- Commands --------------------------------------------------------------

def cmd_plugin(args):
    plugin_id = check_plugin_id(args.id or json.loads(Path(args.meta).read_text()).get("id"))
    p = open_port(require_port(args))
    authenticate(p, args.pin)
    try:
        print(f"Uploading meta -> {args.meta}")
        upload_plugin_file(p, plugin_id, args.meta, "meta",
                           lambda f: print(f"  meta {f*100:5.1f} %", end="\r"))
        print()
        kind = "aot" if args.wasm.lower().endswith(".aot") else "wasm"
        print(f"Uploading {kind} -> {args.wasm}")
        upload_plugin_file(p, plugin_id, args.wasm, kind,
                           lambda f: print(f"  {kind} {f*100:5.1f} %", end="\r"))
        print()
        if args.lang:
            print(f"Uploading lang -> {args.lang}")
            upload_plugin_file(p, plugin_id, args.lang, "lang",
                               lambda f: print(f"  lang {f*100:5.1f} %", end="\r"))
            print()
        print(f"Installed {plugin_id}.")
    except Exception:
        safe_abort(p)
        raise


def cmd_lang(args):
    path = Path(args.lang_overlay)
    if not path.is_file():
        sys.exit(f"ERROR: file not found: {path}")
    name = check_shell_word(path.name, "file name")
    if not (name.startswith("lang_") and name.endswith(".json")):
        sys.exit(f"ERROR: expected a lang_<code>.json file, got: {name}")
    p = open_port(require_port(args))
    authenticate(p, args.pin)
    send_line(p, "VFAT CD /")
    drain(p)
    send_line(p, "VFAT MKDIR system")
    drain(p)
    send_line(p, "VFAT MKDIR system/i18n")
    drain(p)
    kbd = kbd_maps.map_path(path)
    for file in [path] + ([kbd] if kbd.is_file() else []):
        print(f"Uploading overlay -> /plugins/system/i18n/{file.name} ({file})")
        vfat_receive(p, f"system/i18n/{file.name}", file.read_bytes(),
                     lambda f: print(f"  {f * 100:5.1f} %", end="\r"))
        print()
    send_line(p, "LANG RELOAD")
    print(f"Reload: {wait_for(p, ['OK', 'ERR'], timeout=5) or '(no response)'}")


def cmd_put(args):
    """Stream a file into the plugins partition via VFAT RECEIVE (binary)."""
    path = Path(args.put)
    if not path.is_file():
        sys.exit(f"ERROR: file not found: {path}")
    name = check_shell_word(args.name or path.name, "file name")
    if args.dir is not None:
        check_shell_word(args.dir, "--dir")
    relpath = f"{args.dir}/{name}" if args.dir else name

    p = open_port(require_port(args))
    authenticate(p, args.pin)
    send_line(p, "VFAT CD /")
    drain(p)
    if args.dir:
        send_line(p, f"VFAT MKDIR {args.dir}")
        drain(p)
    print(f"Uploading file -> /{relpath} ({path})")
    vfat_receive(p, relpath, path.read_bytes(),
                 lambda f: print(f"  {f * 100:5.1f} %", end="\r"))
    print()


def _simple(args, command, timeout=5):
    p = open_port(require_port(args))
    authenticate(p, args.pin)
    send_line(p, command)
    return p


def cmd_list(args):
    p = _simple(args, "PLUGIN LIST")
    out, end_time = [], time.time() + 5
    while time.time() < end_time:
        line = readline(p, timeout=1)
        if not line:
            continue
        out.append(line)
        if line.strip().endswith("]"):
            break
    print("\n".join(out))


def cmd_info(args):
    p = _simple(args, f"PLUGIN INFO {check_plugin_id(args.info)}")
    deadline = time.time() + 5
    while time.time() < deadline:
        line = readline(p, timeout=1)
        if not line:
            continue
        print(line)
        if line.startswith("ERR") or line.startswith("prereqs:"):
            break


# What the user has to do after a refusal, by the start of the badge's reply.
REFUSAL_HINTS = {
    "ERR start 13 ": "unlock the badge first",
    "ERR unconfirmed": "open the plugin on the badge once and confirm its permissions",
    "ERR disabled": "enable the plugin on the badge first",
}


def run_command(p, command, timeout=10):
    """Send a command, print its OK reply; a refusal or no reply is an error."""
    drain(p)
    send_line(p, command)
    reply = wait_for(p, ["OK", "ERR"], timeout)
    if reply is None:
        raise RuntimeError(f"no reply to {command}")
    if reply.startswith("ERR"):
        hint = next((text for start, text in REFUSAL_HINTS.items() if reply.startswith(start)), None)
        raise RuntimeError(f"{reply} ({hint})" if hint else reply)
    print(reply)


def _command(args, command):
    p = open_port(require_port(args))
    authenticate(p, args.pin)
    run_command(p, command)


def cmd_delete(args):
    _command(args, f"PLUGIN DELETE {check_plugin_id(args.delete)}")


def cmd_start(args):
    _command(args, f"PLUGIN START {check_plugin_id(args.start)}")


def cmd_stop(args):
    _command(args, "PLUGIN STOP")


def main():
    ap = argparse.ArgumentParser(description=__doc__,
                                 formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--port", help="Serial port (auto-detected if omitted)")
    ap.add_argument("--pin",  help="Badge PIN for AUTH (default: BADGE_PIN env, else a prompt)")
    ap.add_argument("--id",   help="Plugin id (overrides meta.json#id)")
    grp = ap.add_mutually_exclusive_group(required=True)
    grp.add_argument("--wasm", help="Plugin .wasm/.aot (with --meta)")
    grp.add_argument("--lang-overlay", dest="lang_overlay", metavar="LANG_CODE_JSON",
                     help="Upload a UI language file (lang_<code>.json) and its keyboard map "
                          "(kbd_<code>.json beside it, if present) to system/i18n/")
    grp.add_argument("--put", metavar="LOCAL", help="Upload a file via VFAT RECEIVE")
    grp.add_argument("--list", action="store_true")
    grp.add_argument("--info", metavar="ID")
    grp.add_argument("--delete", metavar="ID")
    grp.add_argument("--start",  metavar="ID")
    grp.add_argument("--stop",   action="store_true")
    ap.add_argument("--meta", help="Plugin meta.json (required with --wasm)")
    ap.add_argument("--lang", help="Plugin <id>.lang.json (optional, with --wasm)")
    ap.add_argument("--dir",  help="Target directory for --put (default: root)")
    ap.add_argument("--name", help="Stored file name for --put (default: source name)")
    args = ap.parse_args()

    if args.wasm:
        if not args.meta:
            ap.error("--meta is required with --wasm")
        cmd_plugin(args)
    elif args.lang_overlay: cmd_lang(args)
    elif args.put:          cmd_put(args)
    elif args.list:         cmd_list(args)
    elif args.info:         cmd_info(args)
    elif args.delete:       cmd_delete(args)
    elif args.start:        cmd_start(args)
    elif args.stop:         cmd_stop(args)


if __name__ == "__main__":
    try:
        main()
    except RuntimeError as e:
        sys.exit(f"ERROR: {e}")
