#!/usr/bin/env python3
"""
CDC Badge OS - Core Dump Analyzer

Reads and analyzes ESP32 core dumps from flash memory.

Usage:
    python tools/coredump.py [port] [--elf <firmware.elf>]

If port is not specified, it will try to find a USB device automatically.
--elf defaults to the local build; for release firmware pass the
cdc-badge-firmware-<tag>.elf asset of the same release.

Requirements:
    pip install esp-coredump esptool

The script will:
1. Read the core dump from flash (partition at 0xFF0000) into a private
   temporary file (mode 0600; the dump holds every task stack)
2. Analyze it using espcoredump with GDB
3. Delete the dump file
"""

import argparse
import subprocess
import sys
import os
import glob
import tempfile

# Configuration
COREDUMP_OFFSET = 0xFF0000
COREDUMP_SIZE = 0x10000
FIRMWARE_ELF = ".pio/build/cdc_badge_usb/firmware.elf"

# PlatformIO paths
PLATFORMIO_DIR = os.path.expanduser("~/.platformio")
ESPCOREDUMP = os.path.join(PLATFORMIO_DIR, "packages/framework-espidf/components/espcoredump/espcoredump.py")
GDB = os.path.join(PLATFORMIO_DIR, "packages/tool-xtensa-esp-elf-gdb/bin/xtensa-esp32s3-elf-gdb")
PIO_PYTHON = os.path.join(PLATFORMIO_DIR, "penv/bin/python")


def find_port():
    """Find USB serial port."""
    patterns = ["/dev/cu.usbmodem*", "/dev/ttyUSB*", "/dev/ttyACM*"]
    for pattern in patterns:
        ports = glob.glob(pattern)
        if ports:
            return ports[0]
    return None


def run_command(cmd, description):
    """Run a command and handle errors."""
    print(f"\n>>> {description}")
    print(f"    Command: {' '.join(cmd)}")
    result = subprocess.run(cmd, capture_output=False)
    if result.returncode != 0:
        print(f"    FAILED with exit code {result.returncode}")
        return False
    return True


def analyze(port, elf, dump_file):
    """Read the dump into dump_file and run it through espcoredump."""
    # Step 1: Read core dump from flash
    print("\n" + "="*60)
    print("STEP 1: Reading core dump from flash")
    print("="*60)

    cmd = [
        os.path.expanduser("~/.platformio/penv/bin/pio"),
        "pkg", "exec", "--",
        "esptool.py",
        "--port", port,
        "read_flash",
        hex(COREDUMP_OFFSET),
        hex(COREDUMP_SIZE),
        dump_file
    ]

    if not run_command(cmd, "Reading core dump from flash"):
        print("\nTip: Put device in download mode (hold BOOT while pressing RESET)")
        sys.exit(1)

    # Step 2: Analyze core dump
    print("\n" + "="*60)
    print("STEP 2: Analyzing core dump")
    print("="*60)

    cmd = [
        PIO_PYTHON,
        ESPCOREDUMP,
        "info_corefile",
        "-t", "raw",
        "-c", dump_file,
        elf,
        "--gdb", GDB
    ]

    if not run_command(cmd, "Analyzing core dump"):
        print("\nTip: Make sure esp-coredump is installed:")
        print("     ~/.platformio/penv/bin/pip install esp-coredump")
        sys.exit(1)


def main():
    ap = argparse.ArgumentParser(description="Read and analyze the core dump of a CDC Badge.")
    ap.add_argument("port", nargs="?", help="Serial port (auto-detected if omitted)")
    ap.add_argument("--elf", default=FIRMWARE_ELF,
                    help=f"ELF of the flashed firmware (default: {FIRMWARE_ELF})")
    args = ap.parse_args()

    port = args.port or find_port()
    if not port:
        print("ERROR: No USB port found. Please specify port as argument.")
        print("Usage: python tools/coredump.py /dev/cu.usbmodem1101")
        sys.exit(1)

    print(f"Using port: {port}")

    if not os.path.exists(args.elf):
        print(f"ERROR: {args.elf} not found. Build the firmware or pass the release ELF with --elf.")
        sys.exit(1)

    fd, dump_file = tempfile.mkstemp(prefix="coredump-", suffix=".bin")
    os.close(fd)
    try:
        analyze(port, args.elf, dump_file)
    finally:
        os.remove(dump_file)

    print("\n" + "="*60)
    print("DONE")
    print("="*60)


if __name__ == "__main__":
    main()
