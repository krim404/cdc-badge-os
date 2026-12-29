#!/usr/bin/env python3
"""
\file start_webflasher.py
\brief Local CDC Badge web-flasher.

Serves the contents of `web-flasher/` (the page and the vendored
esp-web-tools bundle, so no Internet access is needed) together with the
firmware binaries from the most recent local PlatformIO build, generates a
matching `manifest.json`, publishes the language files of `assets/i18n`
with their list for the "Install languages" section, and opens the default
browser at the resulting URL.
The manifest matches the one the pages pipelines publish: it writes
bootloader, partition table and app, and offers an "Erase device" checkbox,
unchecked by default.

Usage:

    python tools/start_webflasher.py [--port 8000] [--no-browser] [--build]

The Web Serial API used by esp-web-tools accepts plain HTTP on localhost,
so no TLS setup is required.
"""

import argparse
import http.server
import json
import os
import shutil
import socket
import subprocess
import sys
import tempfile
import threading
import webbrowser
from pathlib import Path

from build_lang_catalog import build_catalog
from terminal_text import printable

ROOT = Path(__file__).resolve().parent.parent
WEB_FLASHER = ROOT / "web-flasher"
BUILD_DIR = ROOT / ".pio" / "build" / "cdc_badge_usb"
LANG_DIR = ROOT / "assets" / "i18n"

# Flash offsets must match partitions.csv.
OFFSET_BOOTLOADER = 0x0
OFFSET_PARTITIONS = 0x8000
OFFSET_FIRMWARE = 0x50000


def find_free_port(preferred: int) -> int:
    """Return ``preferred`` if free, else the next free port above it."""
    for port in range(preferred, preferred + 100):
        with socket.socket() as s:
            try:
                s.bind(("127.0.0.1", port))
                return port
            except OSError:
                continue
    raise RuntimeError(f"No free port in [{preferred}, {preferred + 100})")


def require(path: Path) -> Path:
    if not path.is_file():
        sys.exit(f"Missing build artifact: {path}\n"
                 f"Run `pio run` first, or pass --build.")
    return path


def head_commit() -> str:
    try:
        return subprocess.check_output(
            ["git", "rev-parse", "--short", "HEAD"],
            cwd=ROOT, text=True
        ).strip()
    except (subprocess.CalledProcessError, FileNotFoundError):
        return "dev"


def run_pio_build() -> None:
    pio = Path.home() / ".platformio" / "penv" / "bin" / "pio"
    cmd = [str(pio) if pio.is_file() else "pio", "run"]
    print(f"Running: {' '.join(cmd)}")
    subprocess.run(cmd, check=True, cwd=ROOT)


def write_manifest(path: Path, name: str, version: str) -> None:
    """Write an esp-web-tools manifest for bootloader, partition table and app."""
    manifest = {
        "name": name,
        "version": version,
        "new_install_prompt_erase": True,
        "builds": [{
            "chipFamily": "ESP32-S3",
            "parts": [
                {"path": "bootloader.bin", "offset": OFFSET_BOOTLOADER},
                {"path": "partitions.bin", "offset": OFFSET_PARTITIONS},
                {"path": "firmware.bin",   "offset": OFFSET_FIRMWARE},
            ],
        }],
    }
    path.write_text(json.dumps(manifest, indent=2))


def assemble_webroot(workdir: Path, version: str) -> None:
    """Populate ``workdir`` with the page, binaries, manifest and language files."""
    shutil.copy(WEB_FLASHER / "index.html", workdir / "index.html")
    for script in WEB_FLASHER.glob("*.js"):
        shutil.copy(script, workdir / script.name)
    shutil.copy(WEB_FLASHER / "badge.jpg", workdir / "badge.jpg")
    shutil.copytree(WEB_FLASHER / "vendor", workdir / "vendor")
    try:
        build_catalog(LANG_DIR, workdir)
    except (FileNotFoundError, ValueError) as e:
        print(f"warning: no language files for the flasher: {e}", file=sys.stderr)

    shutil.copy(require(BUILD_DIR / "bootloader.bin"), workdir / "bootloader.bin")
    shutil.copy(require(BUILD_DIR / "partitions.bin"), workdir / "partitions.bin")
    shutil.copy(require(BUILD_DIR / "firmware.bin"), workdir / "firmware.bin")

    write_manifest(workdir / "manifest.json",
                   "CDC Badge OS (Local Build)", version)


class QuietHandler(http.server.SimpleHTTPRequestHandler):
    """SimpleHTTPRequestHandler with terse logging that serves only requests
    addressed to this machine by a loopback name."""

    def send_head(self):
        port = self.server.server_address[1]
        if self.headers.get("Host") not in (f"127.0.0.1:{port}", f"localhost:{port}"):
            self.send_error(http.HTTPStatus.FORBIDDEN)
            return None
        return super().send_head()

    def log_message(self, fmt, *args):
        sys.stderr.write(f"  {self.address_string()} - {printable(fmt % args)}\n")


def main() -> int:
    p = argparse.ArgumentParser(
        description="Local CDC Badge web-flasher",
        formatter_class=argparse.RawDescriptionHelpFormatter,
    )
    p.add_argument("--port", type=int, default=8000,
                   help="preferred TCP port (default: 8000)")
    p.add_argument("--no-browser", action="store_true",
                   help="do not open the default browser")
    p.add_argument("--build", action="store_true",
                   help="run `pio run` before serving")
    args = p.parse_args()

    if args.build:
        run_pio_build()

    port = find_free_port(args.port)
    workdir = Path(tempfile.mkdtemp(prefix="cdc-flasher-"))

    try:
        assemble_webroot(workdir, version=head_commit())

        url = f"http://127.0.0.1:{port}/"
        os.chdir(workdir)
        httpd = http.server.ThreadingHTTPServer(("127.0.0.1", port), QuietHandler)

        print()
        print("=" * 62)
        print(f"  CDC Badge local web-flasher: {url}")
        print(f"  Webroot: {workdir}")
        print(f"  Manifest: manifest.json")
        print(f"  Stop with Ctrl-C")
        print("=" * 62)
        print()

        if not args.no_browser:
            threading.Timer(0.3, lambda: webbrowser.open(url)).start()

        try:
            httpd.serve_forever()
        except KeyboardInterrupt:
            print("\nStopping web-flasher...")
            httpd.shutdown()
    finally:
        shutil.rmtree(workdir, ignore_errors=True)
    return 0


if __name__ == "__main__":
    sys.exit(main())
