---
title: Duress PIN / self-destruct
description: The optional duress PIN that wipes the badge when entered, how to set it up, and exactly what the self-destruct erases.
sidebar:
  order: 5
---

The badge supports an **optional duress PIN**. When armed, entering it at the
unlock screen does not unlock the device: it runs a **full wipe** at once and
reboots when the wipe has finished.

The entry is not disguised. The PIN screen stays up noticeably longer than for
any other attempt while the wipe runs, and the badge then reboots into the
first-PIN setup of a fresh device.

The duress PIN is **off by default**. Nothing happens until you deliberately set
one.

## How it behaves at unlock

On every unlock attempt the firmware checks the entered PIN against the duress
PIN **before** checking it against the real badge PIN. Because the two are
forced to be different (see below), there is no ambiguity:

- Entered value matches the **duress PIN** -> full wipe, then reboot.
- Entered value matches the **badge PIN** -> normal unlock.
- Anything else -> failed attempt (counts against the badge-PIN
  [rate limit](/security/pin-lockout/)).

Only the lock screen checks the duress PIN. Sent by a computer (serial console
`AUTH`, PIV, the browser's FIDO2 PIN), the duress PIN is an ordinary wrong
[remote attempt](/security/pin-lockout/#keypad-and-remote-attempts) and never
starts the wipe.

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

Before the wipe the badge locks, unloads every plugin and stops the work it
does for USB hosts: OpenPGP, PIV and OATH finish the APDU in progress and
take no further one, FIDO2 finishes the request in progress, and USB storage
finishes the write in progress and refuses later ones.

`selfDestruct()` runs the same full wipe as the boot path, on the running
badge and before the reboot, in this order:

- **NVS partition** is erased and re-initialised (`wipeNvs`). This removes the
  build-profile marker and the data level first.
- **FAT partition** (`vfat`: plugins, language overlays, user files and
  `backup.cdcbak`) is erased.
- **Core-dump partition** is erased.
- **Every TROPIC01 ECC slot (0-31)** is deleted and a new attestation key is
  generated in slot 0.
- **Every TROPIC01 R-Memory slot (0-511)** is erased (`wipeTropic`).

After the wipe completes, the build-profile marker and the data level are
stored and the badge reboots as a fresh device. If a partition erase fails,
the secure element is still wiped before the reboot.

In scope of the wipe (everything that lives in NVS, the data partitions or the
secure element):

| Wiped | Where it lives |
| --- | --- |
| FIDO2 / U2F credential keys | TROPIC01 ECC + R-Memory |
| GPG / OpenPGP keys | TROPIC01 ECC + R-Memory |
| TOTP seeds | TROPIC01 R-Memory |
| Password-vault entries | TROPIC01 R-Memory |
| Badge PIN, OpenPGP PINs, duress PIN | NVS partition (PIN record) and TROPIC01 R-Memory slot 0 (device secret) |
| Attestation key (ECC slot 0) | TROPIC01 ECC |
| OS settings and module state in NVS | NVS partition |
| Plugins, plugin files, language overlays, user files | FAT partition |
| Backup file `backup.cdcbak` | FAT partition |
| Core dump of the last crash (task stacks) | Core-dump partition |

:::note[Interrupted wipe is safe]
The wipe erases every slot without first checking whether it holds data. The
NVS erase removes the markers first; they are stored again only after every
partition and slot erase has succeeded. If an erase or storing the markers
fails, or power is lost mid-wipe, the markers are still absent on the next
boot, so the boot path runs the wipe again before the device comes up. If it
fails there too, the badge halts in a system lockdown before anything stores
data. It cannot leave a half-wiped device that looks provisioned.
:::

:::caution[Scope limits]
The self-destruct erases NVS, the FAT and core-dump partitions and the secure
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
| Wipe scope | Full NVS, FAT and core-dump partitions + all TROPIC01 ECC (0-31) and R-Memory (0-511) |
| Wipe timing | Wipe runs before the reboot; the entry visibly takes longer |
| Crash-safety | Markers stored only after every partition and slot erase succeeds |
