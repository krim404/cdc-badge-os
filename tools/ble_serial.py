#!/usr/bin/env python3
from __future__ import annotations
"""
BLE Serial Console for CDC Badge OS

Connects to the CDC Badge via Bluetooth Low Energy (Nordic UART Service)
and provides an interactive serial console, similar to 'pio device monitor'.

Usage:
    python3 tools/ble_serial.py              # Scan for CDC Badges, connect to the remembered one
    python3 tools/ble_serial.py --address XX:XX:XX:XX:XX:XX  # Connect to specific device
    python3 tools/ble_serial.py --scan       # Scan only, don't connect

The tool never connects by name alone. On the first run it lists the badges it
finds and connects only to the one you pick. Before it takes any input it asks
you to confirm the pairing code. After the first successful AUTH it remembers the
address in ~/.config/cdc-badge/ble_badge and connects to it without asking while
it is in range. The connection is paired and encrypted: on Linux and Windows the tool
pairs before it subscribes, on macOS the system asks to pair on the first
encrypted access. Writes wait for the badge's acknowledgement.

Requirements:
    pip install bleak
"""

import argparse
import asyncio
import os
import sys
from pathlib import Path

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from terminal_text import ConsoleFilter, printable  # noqa: E402

try:
    from bleak import BleakClient, BleakScanner
except ImportError:
    print("Error: 'bleak' package required. Install with: pip install bleak")
    sys.exit(1)

# Nordic UART Service UUIDs
NUS_SERVICE_UUID = "6e400001-b5a3-f393-e0a9-e50e24dcca9e"
NUS_RX_UUID = "6e400002-b5a3-f393-e0a9-e50e24dcca9e"  # Write to device
NUS_TX_UUID = "6e400003-b5a3-f393-e0a9-e50e24dcca9e"  # Notify from device

DEFAULT_DEVICE_NAME = "CDC Badge"
SCAN_TIMEOUT = 8.0
KNOWN_BADGE_FILE = Path.home() / ".config" / "cdc-badge" / "ble_badge"
FIRST_CONNECTION_WARNING = (
    "First connection to this device. A badge that is not paired yet shows a pairing\n"
    "code that must match the code on this computer. If no code appeared and this\n"
    "computer never paired with your badge, answer no: the device may be an impostor\n"
    "that reads the PIN you type.\n"
)
CONFIRM_PROMPT = "Did the codes match, or is your badge already paired with this computer? [yes/no]: "
AUTH_OK = "OK: Authenticated"  # reply of the badge shell to an accepted AUTH
WRITE_CHUNK = 20  # bytes per GATT write, fits the default ATT MTU
NAME_WIDTH = 32  # characters of an advertised name shown in the lists

console_filter = ConsoleFilter()


def shown_name(device) -> str:
    """Advertised name of a device as the lists show it; anyone can choose it."""
    return printable(device.name or "?")[:NAME_WIDTH]


async def scan_devices(name_filter: str | None = None) -> list:
    """Scan for BLE devices, optionally filtering by name."""
    print(f"Scanning for BLE devices ({SCAN_TIMEOUT}s)...")
    devices = await BleakScanner.discover(
        timeout=SCAN_TIMEOUT,
        service_uuids=[NUS_SERVICE_UUID],
    )

    results = []
    for d in devices:
        if name_filter and name_filter.lower() not in (d.name or "").lower():
            continue
        results.append(d)

    return results


def load_known_address(path: Path = KNOWN_BADGE_FILE) -> str | None:
    """Return the remembered badge address, or None."""
    try:
        return path.read_text().strip() or None
    except FileNotFoundError:
        return None


def remember_address(address: str, path: Path = KNOWN_BADGE_FILE) -> None:
    path.parent.mkdir(parents=True, exist_ok=True)
    path.write_text(address + "\n")


def choose_device(devices: list, known: str | None, ask=input) -> str | None:
    """Return the address to connect to.

    The remembered badge is taken without a question when it is among
    `devices`. Otherwise the user picks one by its number; there is no default.
    """
    for d in devices:
        if known and d.address.lower() == known.lower():
            print(f"Found remembered badge: {shown_name(d)} ({d.address})")
            return d.address
    if known:
        print(f"The remembered badge {known} is not in range.")
    print("Badges in range. Check the address before you pick one:")
    for i, d in enumerate(devices):
        rssi = d.rssi if hasattr(d, "rssi") else "?"
        print(f"  [{i}] {d.address}  RSSI: {rssi}  {shown_name(d)}")
    try:
        return devices[int(ask("Select device number (empty: cancel): "))].address
    except (ValueError, IndexError):
        print("No device selected.")
        return None


def pairing_confirmed(ask=input) -> bool:
    """Whether the user confirms, with a full "yes", that the peer is the badge."""
    print(FIRST_CONNECTION_WARNING)
    return ask(CONFIRM_PROMPT).strip().lower() == "yes"


class AuthWatch:
    """Finds the reply to an accepted AUTH in a shell stream that arrives in pieces."""

    def __init__(self):
        self.tail = ""

    def feed(self, text: str) -> bool:
        text = self.tail + text
        self.tail = text[-(len(AUTH_OK) - 1):]
        return AUTH_OK in text


async def find_badge(name_filter: str) -> str | None:
    """Scan and return the address of the remembered or the picked badge."""
    devices = await scan_devices(name_filter)
    if not devices:
        print(f"No device matching '{name_filter}' with NUS service found.")
        return None
    return choose_device(devices, load_known_address())


async def run_scan():
    """Scan and list all NUS-capable BLE devices."""
    devices = await scan_devices()
    if not devices:
        print("No BLE devices with NUS service found.")
        return

    print(f"\nFound {len(devices)} device(s) with NUS service:\n")
    print(f"  {'Address':<36} {'RSSI':<6} {'Name'}")
    print(f"  {'-'*36} {'-'*6} {'-'*NAME_WIDTH}")
    for d in devices:
        rssi = d.rssi if hasattr(d, "rssi") else "?"
        print(f"  {d.address:<36} {rssi:<6} {shown_name(d)}")


def show_output(data: bytearray):
    """Print incoming data from the badge."""
    try:
        text = data.decode("utf-8", errors="replace")
        sys.stdout.write(console_filter.feed(text))
        sys.stdout.flush()
    except Exception:
        pass


async def input_loop(client: BleakClient):
    """Read user input and send to device."""
    loop = asyncio.get_event_loop()
    while client.is_connected:
        try:
            line = await loop.run_in_executor(None, sys.stdin.readline)
            if not line:
                break
            # Send with \r\n as the serial command parser expects
            payload = line.rstrip("\n") + "\r\n"
            data = payload.encode("utf-8")
            for i in range(0, len(data), WRITE_CHUNK):
                chunk = data[i : i + WRITE_CHUNK]
                await client.write_gatt_char(NUS_RX_UUID, chunk, response=True)
        except asyncio.CancelledError:
            break
        except Exception as e:
            print(f"\n[TX Error: {e}]")
            break


async def run_console(address: str, first_connection: bool = False):
    """Connect to device and run interactive console.

    On a first connection the user confirms the pairing before any input is
    taken, and the address is remembered once the badge accepted AUTH.
    """
    print(f"Connecting to {address}...")

    disconnected = asyncio.Event()

    def on_disconnect(_client):
        print("\n[Disconnected]")
        disconnected.set()

    watch = AuthWatch() if first_connection else None

    def on_notify(_sender, data: bytearray):
        nonlocal watch
        show_output(data)
        if watch and watch.feed(data.decode("utf-8", errors="replace")):
            watch = None
            remember_address(address)
            print(f"\nRemembered {address} in {KNOWN_BADGE_FILE}.")

    async with BleakClient(address, disconnected_callback=on_disconnect, pair=True) as client:
        print(f"Connected. MTU: {client.mtu_size}")

        # Subscribe to TX notifications; macOS pairs on this first encrypted access
        await client.start_notify(NUS_TX_UUID, on_notify)
        if first_connection and not await asyncio.get_running_loop().run_in_executor(None, pairing_confirmed):
            print("Pairing not confirmed, nothing was sent. Remove the pairing in the system settings.")
            return
        print("Type commands and press Enter. Ctrl+C to exit.\n")

        # Run input loop until disconnect or Ctrl+C
        input_task = asyncio.create_task(input_loop(client))
        disconnect_task = asyncio.create_task(disconnected.wait())

        try:
            done, pending = await asyncio.wait(
                [input_task, disconnect_task],
                return_when=asyncio.FIRST_COMPLETED,
            )
            for task in pending:
                task.cancel()
        except asyncio.CancelledError:
            pass


async def main():
    parser = argparse.ArgumentParser(
        description="BLE Serial Console for CDC Badge OS",
    )
    parser.add_argument(
        "--address", "-a",
        help="BLE device address (skip scanning)",
    )
    parser.add_argument(
        "--name", "-n",
        default=DEFAULT_DEVICE_NAME,
        help=f"Device name filter for scanning (default: '{DEFAULT_DEVICE_NAME}')",
    )
    parser.add_argument(
        "--scan", "-s",
        action="store_true",
        help="Scan for devices and exit",
    )
    args = parser.parse_args()

    if args.scan:
        await run_scan()
        return

    known = load_known_address()
    address = args.address
    if not address:
        address = await find_badge(args.name)
        if not address:
            sys.exit(1)

    await run_console(address, first_connection=address.lower() != (known or "").lower())


if __name__ == "__main__":
    try:
        asyncio.run(main())
    except KeyboardInterrupt:
        print("\n[Exit]")
