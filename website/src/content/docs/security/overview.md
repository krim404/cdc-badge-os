---
title: Security overview
description: How the badge protects your secrets, what runs automatically in the background, and where to read the details.
sidebar:
  order: 1
---

This section explains, in plain language, how the CDC Badge protects its
secrets, and it is honest about the limits. Every detailed page is verified
against the firmware source.

## The short version

- Most private keys live in a **separate secure-element chip (TROPIC01)**.
  The keys for FIDO2, the OpenPGP signature and authentication keys, P-256 and
  Ed25519 keys in the PIV slots 9A, 9C and 9E and the device's own identity are **generated inside the
  secure element**; the firmware can ask it to sign and to hand back *public*
  keys, but the operation interface has no call to read such a key out.
- Other secrets are stored as data: in the secure element's **R-Memory**, read
  into the main processor's RAM when they are used, or in the main processor's
  flash (**NVS**). See
  [What is not an on-chip key](#what-is-not-an-on-chip-key).
- The device is gated by a **badge PIN**. Too many wrong tries trigger an escalating,
  self-recovering lockout, not a permanent brick.
- As an OpenPGP smartcard the badge also has the standard **PW1/PW3 card PINs**,
  which follow smartcard rules: their counters are persistent and can lock the
  card.
- An optional **duress PIN** can wipe the device when entered.
- The badge PIN has **no default**; the OpenPGP card PINs start at the public
  card defaults (see
  [OpenPGP card PINs](/security/pin-lockout/#openpgp-card-pins-pw1--pw3)).
  Every stored PIN verifier (badge, OpenPGP, duress) is an HMAC with a random device secret that lives in the secure
  element, so it is useless without the
  chip. A missing or unreadable PIN record, or an unreachable chip, keeps every
  PIN blocked; only a badge without a device secret asks for a new PIN.

:::caution[Beta firmware]
This is pre-1.0 beta. Data on the badge can be wiped by a flash, a breaking
change, or a duress entry, and some features are unfinished. Keep off-badge
backups and read [Beta status & caveats](/security/caveats/).
:::

## What runs automatically in the background

A few security-relevant things happen without you asking:

- **Device identity key on first boot.** An attestation/identity key is
  generated on-chip in secure-element slot 0 the first time it is missing, and
  its public-key hash is recorded to detect later tampering. Details on the
  [attestation page](/security/attestation/).
- **On-chip key generation on demand.** When you register a FIDO2 credential,
  create an ECC signature or authentication key for GPG, or generate PIV key
  9A, 9C or 9E, the key pair is generated inside the secure element rather
  than imported.
- **Check of the PIN data.** The badge loads its PIN record at boot. A missing or
  unreadable record blocks every PIN; it never falls back to a default PIN. The
  OpenPGP card state is signed with the slot-0 key; the card does not trust a
  state whose signature fails and refuses to overwrite it.
- **Layout guard at boot.** A stored data level below the firmware's minimum,
  or a build-profile byte that differs from the running build, triggers a full
  wipe (NVS, key store, FAT and core-dump partitions, secure element) before the device
  comes up. This is the same
  mechanism the duress self-destruct uses. See
  [Beta status & caveats](/security/caveats/).
- **Self-recovering PIN lockout.** A blocked badge PIN restores its attempts
  after a recovery window that doubles with every consecutive lockout (60 s up
  to about 17 hours), automatically. PINs sent by a computer count on a
  separate remote counter and cannot lock out the keypad.

## What is not an on-chip key

| Secret | Where it lives | Protection at rest |
| --- | --- | --- |
| OpenPGP keys on P-384 and X25519, the OpenPGP attestation key | Flash partition `keystore` | AES-256-GCM with a key derived from the device secret in R-Memory |
| OpenPGP decryption key (P-256), all OpenPGP RSA keys, the OpenPGP AES key | R-Memory | AES-256-GCM with a key derived from the chip serial number, which is not secret: this hides the key but does not protect it |
| All other PIV keys, the PIV attestation key | Flash partition `keystore` | AES-256-GCM with a key derived from the device secret in R-Memory |
| P-256 PIV keys of firmware 0.9.4 in 9D, 82 and 83, the PIV management key | R-Memory | None beyond the secure element |
| TOTP/HOTP and challenge-response secrets, password entries, FIDO2 `hmac-secret` and `largeBlobKey` values, the PIN device secret | R-Memory | None beyond the secure element |
| PIV data objects | Flash partition `keystore` | Objects behind the PIN, including a PIN-protected management key (object `5FC109`): as the PIV keys above. Certificates and other public objects: none. Objects of firmware 0.9.4 stay in the NVS without protection until they are written again |
| OpenPGP certificates (public) | NVS | None |
| Names of 2FA accounts and titles of password entries | NVS (index cache) | None |
| YKOATH access key (the 2FA password a computer uses) | NVS | None |
| Slots of `ykman otp`: keys, static passwords, counters and access codes | Flash partition `keystore` | As the PIV keys above |
| YubiHSM Auth credentials with their passwords, and its management key | Flash partition `keystore` | As the PIV keys above |
| SCP keys, CA keys and allow lists of the Security Domain | Flash partition `keystore` | As the PIV keys above. The factory SCP03 set is public |
| Lock code of `ykman config` | Flash partition `keystore` | As the PIV keys above |
| Wi-Fi passphrase | NVS | None |
| Bluetooth pairing keys of paired devices | NVS | None |
| Bluetooth pairing keys and stored names of known badges | NVS | None |
| Data a plugin stores (for example a plugin's login token) | NVS | None |
| PIN verifiers (badge, OpenPGP, duress, own PIV PIN and PUK) | NVS | HMAC with the device secret from R-Memory |
| OpenPGP Resetting Code verifier | NVS | Salted, iterated SHA-256 |

In the shipped build the NVS is **not encrypted**: anyone who has the badge in
hand can read it over USB with the ESP32 download mode. Treat the Wi-Fi
passphrase, the Bluetooth pairing keys (also those of known badges), the
YKOATH access key and plugin data as readable by whoever holds the badge.

The firmware opens its session with the secure element with a pairing key
that is part of the firmware image. In the development build this is the
public default key of the libtropic library.

## Read next

| Page | What it covers |
| --- | --- |
| [Secure element & automatic key generation](/security/secure-element-keys/) | The TROPIC01 chip, slot model, slot allocation, what the chip does, and which keys are generated on-chip |
| [FIDO2 attestation key & AAGUID](/security/attestation/) | The FIDO2 attestation identity in slot 0 (self-signed per-device, or CA-signed when a certificate is imported) |
| [PINs & lockout](/security/pin-lockout/) | The badge PIN's recovery timer versus the OpenPGP PW1/PW3 lockout and reset |
| [Duress PIN / self-destruct](/security/duress/) | The optional wipe-on-entry PIN and exactly what it erases |
| [Beta status & caveats](/security/caveats/) | Data-loss reality, no-migration policy, and the `DEBUG_MODE` flag |

## What we do and do not claim

The pages in this section state only what the source supports. In particular:

- We say the firmware **cannot extract an on-chip generated key through its
  operation interface** and that such keys never leave the chip. Secrets stored
  as data (see the table above) are read by the firmware when it uses them. We do **not**
  claim physical tamper resistance or that lab extraction is impossible; that is
  a property of the TROPIC01 hardware, not of this firmware.
- We give exact lockout counts and durations, slot ranges, and wipe scopes,
  each backed by a source line in the evidence ledger.
