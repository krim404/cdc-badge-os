// Switches a running badge to its bootloader (ROM download mode) over the
// serial shell and tells the two USB devices of the badge apart. The only
// lines sent are VERSION, AUTH and BOOTLOADER.

import { isValidPin, ShellError, withShell } from "./badge-shell.js";

// The badge asks for 30 s (BADGE_CONFIRM_TIMEOUT_MS in components/serial_cmd).
const CONFIRM_TIMEOUT_MS = 40000;
// The badge redraws its display before it restarts.
const RESTART_TIMEOUT_MS = 20000;
// First firmware with the 6 MB volume for plugins and files.
const LARGE_VOLUME_VERSION = [0, 9, 5];
const UNSUPPORTED =
  "The firmware on this badge is too old to switch to the bootloader over USB. Use the FLASH and RESET keys, see \"New or not responding badge\".";

// USB vendor and product IDs of a running badge (components/usb_badge/usb_descriptors.h).
const BADGE_IDS = [[0x303a, 0xbade], [0x08e6, 0x4433], [0x1d50, 0x60fc]];
// The chip in its bootloader is "ESP32_S3" after a switch by the firmware and
// "USB JTAG/serial debug unit" after the FLASH and RESET keys.
const ESPRESSIF_VENDOR_ID = 0x303a;

export function isBadgePort(port) {
  const { usbVendorId, usbProductId } = port.getInfo();
  return BADGE_IDS.some(([vid, pid]) => vid === usbVendorId && pid === usbProductId);
}

/** Every Espressif device that is no running badge counts as a bootloader. */
export const isBootloaderPort = (port) => port.getInfo().usbVendorId === ESPRESSIF_VENDOR_ID && !isBadgePort(port);

/** Lets the user choose among Espressif devices and the other identities of a badge. */
export const requestBadgePort = () => navigator.serial.requestPort({
  filters: [
    { usbVendorId: ESPRESSIF_VENDOR_ID },
    ...BADGE_IDS.filter(([vid]) => vid !== ESPRESSIF_VENDOR_ID)
      .map(([usbVendorId, usbProductId]) => ({ usbVendorId, usbProductId })),
  ],
});

/**
 * The connected port the user allowed before that `isWanted` accepts, or null
 * when there is none or more than one.
 */
export async function grantedPort(isWanted) {
  const ports = (await navigator.serial.getPorts()).filter((p) => p.connected !== false && isWanted(p));
  return ports.length === 1 ? ports[0] : null;
}

/**
 * Whether an update from `version` starts with an empty volume for plugins
 * and files. True for an unknown version.
 * @param version "x.y.z" or null.
 */
export function losesFiles(version) {
  const parts = version?.match(/^(\d+)\.(\d+)\.(\d+)/)?.slice(1).map(Number);
  if (!parts) return true;
  const i = parts.findIndex((n, k) => n !== LARGE_VOLUME_VERSION[k]);
  return i >= 0 && parts[i] < LARGE_VOLUME_VERSION[i];
}

/** Firmware version of the badge, or null when it does not tell. */
async function readVersion(shell) {
  const line = await shell.command("VERSION", (l) => /^Firmware:|^ERROR: Unknown command|Not authenticated/i.test(l));
  return line.match(/^Firmware:\s*(\S+)/i)?.[1] ?? null;
}

/**
 * Restarts the badge behind `port` into its bootloader.
 * @param port A SerialPort (not open) of a running badge.
 * @param pin The badge PIN; empty for a badge without a PIN.
 * @param onVersion Called with the firmware version or null before the PIN is
 *   sent; resolves to false to stop.
 * @param onQuestion Called when the badge asks for the Y key.
 * @returns {Promise<boolean>} false when onVersion stopped it.
 */
export async function enterBootloader(port, pin, { onVersion, onQuestion }) {
  if (pin && !isValidPin(pin)) throw new ShellError("The badge PIN has 4 to 8 digits.");
  return withShell(port, UNSUPPORTED, async (shell) => {
    if (!await onVersion(await readVersion(shell))) return false;
    await shell.auth(pin);
    await shell.command("BOOTLOADER", (l) => {
      if (/^Confirm on the badge/i.test(l)) onQuestion();
      return /^Rebooting/i.test(l);
    }, CONFIRM_TIMEOUT_MS);
    if (!await shell.waitLost(RESTART_TIMEOUT_MS)) {
      throw new ShellError("The badge did not restart. Press RESET on the badge and try again.");
    }
    return true;
  });
}
