---
title: Duress PIN / self-destruct
description: The optional duress PIN that wipes the badge when entered, how to set it up, and exactly what the self-destruct erases.
sidebar:
  order: 5
---

The badge supports an **optional duress PIN**. When armed, entering it at the
unlock screen or as `AUTH` on the serial console does not unlock the device: it
runs a **full wipe** at once and reboots when the wipe has finished.

The entry is not disguised. The PIN screen stays up noticeably longer than for
any other attempt while the wipe runs, and the badge then reboots into the
first-PIN setup of a fresh device.

The duress PIN is **off by default**. Nothing happens until you deliberately set
one.

## How it behaves at unlock

On every unlock attempt on the keypad the firmware checks the entered PIN against the duress
PIN **before** checking it against the real badge PIN. Because the two are
forced to be different (see below), there is no ambiguity:

- Entered value matches the **duress PIN** -> full wipe, then reboot.
- Entered value matches the **badge PIN** -> normal unlock.
- Anything else -> failed attempt (counts against the badge-PIN
  [rate limit](/security/pin-lockout/)).

While the recovery timer of the badge PIN runs, the PIN entry still takes
digits and <kbd>Y</kbd>. The badge PIN is refused until the timer ends; the
duress PIN wipes the badge as always. An entry made then uses no attempt.

The serial console (`AUTH`, over USB and Bluetooth) checks the duress PIN in the
same way: the wipe starts without an answer and the connection ends with the
reboot. It accepts the duress PIN only while
[remote attempts](/security/pin-lockout/#keypad-and-remote-attempts) are left.
A program on the computer can therefore try three PINs until the next unlock on
the badge; a duress PIN of 6 to 8 digits makes a hit by guessing unlikely.

PIV and the browser's FIDO2 PIN never start the wipe: programs send stored PINs
there without the user, and FIDO2 sends only a hash. The duress PIN is an
ordinary wrong remote attempt there.

The self-destruct call does not return. Nothing else on the badge reacts to the
entry before the wipe is done: the screen does not change and the reboot comes
only after the last erase.

## Setting up a duress PIN

The duress PIN is configured from the Expert menu:

**Settings** -> **Expert** -> **Set duress PIN**

The setup reuses the PIN-change wizard:

1. **Re-authenticate** with your current badge PIN.
2. **Enter** the new duress PIN.
3. **Confirm** it.

Rules enforced by the firmware:

| Rule | Detail |
| --- | --- |
| Length | 4-8 digits, digits only (same as the badge PIN) |
| Must differ | The duress PIN must not equal the current badge PIN |
| Symmetric check | You also cannot later set a *badge* PIN equal to the duress PIN |

The badge menu has no entry to disarm it. To disarm it, log in on the
[serial console](/power/serial-console/) with `AUTH <badge PIN>`, then run
`PIN DURESS_CLEAR`. This removes the stored duress verifier and salt and
answers `OK: Duress PIN cleared`.

:::caution[Test it deliberately, not by accident]
A correct duress-PIN entry wipes the badge irrecoverably. Pick a value you will
not type by mistake.
:::

## What the self-destruct actually wipes

`selfDestruct()` runs the same full wipe as the boot path, on the running
badge and before the reboot, in this order:

- **The build-profile marker and the data level** are removed from NVS. From
  here on an interrupted wipe repeats at boot.
- **Every TROPIC01 ECC slot (0-31)** is deleted.
- **Every TROPIC01 R-Memory slot (0-511)** is erased, then a new attestation
  key is generated in ECC slot 0 (`wipeTropic`).
- **Plugins and the work for USB hosts stop.** Every plugin is unloaded without
  running any of its code. OpenPGP, PIV and OATH finish the APDU in progress
  and take no further one, FIDO2 finishes the request in progress, and USB
  storage finishes the write in progress and refuses later ones.
- **The TROPIC01 slots are erased a second time**, which covers anything such a
  last request stored.
- **NVS partition** is erased and re-initialised (`wipeNvs`).
- **Key store partition** (`keystore`: sealed keys and certificates) is erased.
  Its key went with the device secret in the secure element.
- **FAT partition** (`vfat`: plugins, language overlays, user files and
  `backup.cdcbak`) is erased.
- **Core-dump partition** is erased.

The secure element comes first because it holds the keys and secrets: no plugin
and no USB host can delay its first erase, for example with a long RSA key
generation. The flash partitions take about 20 seconds. After the wipe completes, the
build-profile marker and the data level are stored and the badge reboots as a
fresh device. The secure element and the flash partitions are each wiped even
when the other fails. The wipe that the boot path runs (layout guard, repeat of
an interrupted wipe) erases the flash partitions first, because the secure
element is not reachable that early.

In scope of the wipe (everything that lives in NVS, the data partitions or the
secure element):

| Wiped | Where it lives |
| --- | --- |
| FIDO2 / U2F credential keys | TROPIC01 ECC + R-Memory |
| GPG / OpenPGP keys | TROPIC01 ECC + R-Memory, key store partition |
| PIV keys | TROPIC01 ECC + R-Memory, key store partition |
| TOTP seeds | TROPIC01 R-Memory |
| Password-vault entries | TROPIC01 R-Memory |
| Badge PIN, OpenPGP PINs, duress PIN, own PIV PIN and PUK | NVS partition (PIN records) and TROPIC01 R-Memory slot 0 (device secret) |
| Attestation key (ECC slot 0) | TROPIC01 ECC |
| OS settings and module state in NVS | NVS partition |
| PIV and OpenPGP software keys, PIV certificates and objects, YubiHSM Auth credentials, SCP keys, the `ykman config` lock code | Key store partition |
| Plugins, plugin files, language overlays, user files | FAT partition |
| Backup file `backup.cdcbak` | FAT partition |
| Core dump of the last crash (task stacks) | Core-dump partition |
| Critical messages not shown yet | RTC memory |

:::note[Interrupted wipe is safe]
The wipe erases every slot without first checking whether it holds data. The
markers are removed first; they are stored again only after every
partition and slot erase has succeeded. If an erase or storing the markers
fails, or power is lost mid-wipe, the markers are still absent on the next
boot, so the boot path runs the wipe again before the device comes up. If it
fails there too, the badge halts in a system lockdown before anything stores
data. It cannot leave a half-wiped device that looks provisioned.
:::

:::caution[Scope limits]
The self-destruct erases NVS, the key store, FAT and core-dump partitions and the secure
element. It does not reflash or
erase the firmware application image itself, and anything you exported off the
badge (backups, recovery codes) is naturally untouched.
:::

## What is verifiable here

| Property | Status |
| --- | --- |
| Duress PIN default | Off (opt-in) |
| Length | 4-8 digits |
| Must differ from badge PIN | Enforced both directions |
| Check order | Duress checked before badge verify |
| On match | `selfDestruct()`, no return, full wipe, then reboot |
| Wipe scope | Full NVS, key store, FAT and core-dump partitions + all TROPIC01 ECC (0-31) and R-Memory (0-511) |
| Wipe timing | Wipe runs before the reboot; the entry visibly takes longer |
| Crash-safety | Markers stored only after every partition and slot erase succeeds |
