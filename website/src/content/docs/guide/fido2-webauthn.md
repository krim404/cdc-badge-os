---
title: Passkeys / WebAuthn (FIDO2)
description: Registering passkeys, signing in, on-device confirmation, and managing FIDO2 credentials on the badge.
sidebar:
  order: 7
---

The badge is a FIDO2 / WebAuthn security key. It registers passkeys for websites
and apps, signs you in, and confirms every operation with a button press on the
device. Private keys are generated inside the TROPIC01 secure element and never
leave the chip.

## How the badge connects

The badge speaks FIDO over USB. It presents itself as a CTAPHID HID device using
the FIDO Alliance usage page, the same transport a USB security key uses, so
browsers and operating systems recognise it without a driver.

- Transport: USB HID (CTAPHID), 64-byte reports.
- Reported versions: `FIDO_2_0`, `FIDO_2_1`, and `U2F_V2` (U2F is switched off while `alwaysUv` is on).

There is no BLE or NFC FIDO transport: the authenticator reports only `usb`.

The badge also serves FIDO2 and U2F on its USB smart card interface, for tools
such as `ykman fido` that reach a key through a smart card reader. It is the same
authenticator with the same passkeys, PIN and prompts. Fingerprint commands are
refused: the badge has no sensor. See [Using ykman](/guide/ykman/).

## Registering a passkey

When a site offers to create a passkey (or "register a security key"), pick the
badge as the authenticator. The badge then asks you to confirm:

1. The website triggers registration.
2. The badge wakes its display and shows a **Register Key** prompt with the
   site (relying party) name and the account name the site sends. A site name
   too long for the prompt keeps its end and starts with `...`, so the part
   that names the actual domain stays visible.
3. Approve with <kbd>Y</kbd> or deny with <kbd>N</kbd>.
4. On approval the badge generates a new key pair in the secure element and
   returns the new credential.

If a passkey for the same site and user account already exists, the prompt
changes to **OVERWRITE KEY!** and asks you to confirm replacing it; one
<kbd>Y</kbd> confirms. The old key is discarded only after the new one is
stored. When all FIDO2 slots are in use the registration fails and the old
passkey stays.

You have 30 seconds to respond. If you do not, the request times out and the
site reports a failure. The prompt also appears on the lock screen: the key
press on the badge is what authorizes a request, whether the badge is locked
or not. The badge then shows the result (see
[Feedback on the badge](/guide/lock-and-pin/#feedback-on-the-badge)).

### Key types

The badge supports two credential algorithms and offers whichever the site
requests:

| Algorithm | Curve |
| --- | --- |
| ES256 (ECDSA) | NIST P-256 |
| EdDSA | Ed25519 |

Most websites use ES256 / P-256.

## Signing in

When a site asks you to sign in with your passkey:

1. The site triggers authentication.
2. The badge shows a **Sign In** prompt with the site name.
3. Approve with <kbd>Y</kbd> or deny with <kbd>N</kbd>.

The badge signs the challenge with the matching key and returns the assertion.
Each credential carries its own signature counter that increases on every
sign-in, which lets servers detect a cloned key.

## User presence and the PIN

Every register and sign-in needs **user presence**: a physical <kbd>Y</kbd>
press on the badge. A website or program can check silently whether the badge
holds a credential it names. A silent query for all passkeys of a site is
answered only while the badge is unlocked or with the PIN.

The prompt counts only keys pressed after it is fully drawn: a key pressed
before it appeared is discarded, and a key still held counts only after you
release it. A request that arrives while a PIN entry is open on the badge is
denied without a prompt; retry it in the browser.

User verification (proving it is *you*, not just that the device is present) is
done with a PIN. The badge uses the **WebAuthn ClientPIN protocol (version 2)**:

- The PIN is the badge PIN: one PIN for the keypad and the browser.
- On a fresh badge (no PIN yet) the browser's security key settings can set
  the PIN, for example "Manage security keys" in Chrome. This is the same as
  setting the first PIN on the device.
- Later the browser can change the PIN: it asks for the current PIN and the new
  one. The new PIN applies to the keypad as well.
- A management tool can raise the minimum PIN length or force a PIN change
  (CTAP 2.1 setMinPINLength). Until the PIN is changed, in the browser or on
  the badge keypad, the browser cannot sign in with the PIN; while a change is
  forced the new PIN must differ from the old one.
- The PIN must have 4 to 8 digits. A browser also accepts letters, but the
  badge refuses such a PIN and the browser reports an error.
- When a site requires user verification, the platform asks for the PIN, runs
  the ClientPIN exchange, and the badge checks it against its stored PIN.
- Creating a passkey (a discoverable credential) always asks for the PIN in the
  browser once the badge has a PIN. A plain security-key registration without
  a passkey needs only the touch.
- A wrong PIN in the browser uses one of the 3 remote attempts, which the
  browser shares with the serial console and PIV; the keypad attempts stay
  untouched. With no remote attempt left the browser typically asks you to
  remove and reinsert the key. Unlock the badge with the PIN on its keypad,
  which restores the remote attempts, then reconnect the badge and try again.
  The same applies while the badge itself is in a keypad lockout (see
  [Wrong PIN and lockout](/guide/lock-and-pin/#wrong-pin-and-lockout)): wait
  until it has expired. You do not need to reset the key.
- After three wrong PINs in a row in the browser, the badge also refuses
  further browser PIN attempts until you unplug and reconnect it.

See [Lock screen & PIN](/guide/lock-and-pin/) for the PIN on the device.

## PRF and password managers

The badge supports the CTAP `hmac-secret` extension, the base of the WebAuthn
`prf` extension. A site or a password manager (for example a vault unlock with
a passkey) can derive a stable secret key from a credential on the badge:

- The same credential and input always give the same key, also after a
  restart, so a vault encrypted with it opens again.
- Different inputs or different credentials give different keys.
- A request with the PIN (user verification) gives a different key than one
  without. A site that unlocks with the PIN must always ask for it.
- The browser can ask for the key already while creating the passkey
  (`hmac-secret-mc`); it matches the one later sign-ins return.
- Every sign-in with PRF still needs the <kbd>Y</kbd> press on the badge.

Deleting the credential or resetting FIDO2 destroys its secrets; data
encrypted only with that key cannot be recovered.

## Passkeys vs non-discoverable credentials

WebAuthn distinguishes two credential kinds, and the badge supports both:

| Kind | What it means |
| --- | --- |
| Resident / discoverable (passkey) | The credential is stored on the badge and can be listed and used without the site providing a credential ID first. These appear in the on-device list. |
| Non-resident (server-side) | The credential is tied to an ID the server stores; the server presents that ID at sign-in. |

On this badge both kinds occupy one secure-element key slot per credential,
because every credential's private key is generated and kept inside the secure
element. There is no "unlimited server-side keys" mode.

## Managing credentials on the badge

Open the **WebAuthn** entry in the main menu to see your stored passkeys.

- The list shows each stored credential.
- Press <kbd>3</kbd> on a selected entry to open its menu:
  - **Details** shows the site, whether it is a resident key, and the curve.
  - **Delete** asks once to confirm, naming the passkey; <kbd>Y</kbd> removes
    the credential and wipes its key slot in the secure element.
  - **Allow reset by PC** lets the computer reset FIDO2 without unplugging the
    badge (see below).

The list follows every change of the stored credentials, also a registration
or deletion done by the computer while the list is open.

Some platforms can also enumerate and delete credentials over USB
(credential management). The badge requires a verified PIN before it will list
or delete credentials that way.

### Resetting all credentials

A platform "reset authenticator" request erases **all** FIDO2 credentials. The
badge accepts it only within **10 seconds** after it was plugged into USB (or
after boot); unplug and reconnect the badge when the platform asks you to. The
badge then shows a "RESET FIDO2" prompt that you confirm with <kbd>Y</kbd>,
also on the lock screen.

Without unplugging: choose **Allow reset by PC** in the menu (<kbd>3</kbd>) of the
**WebAuthn** list. The smart card disappears from the computer for 5 seconds, as
if you had taken a key off a reader; for 10 seconds after it is back the
badge accepts the request. This is the step `ykman fido reset` waits for when it
asks you to remove the key.

The reset keeps the badge PIN, which is also the FIDO2 PIN.

## Capacity

Credential storage is bounded by the secure element's key slots assigned to
FIDO2.

| Limit | Value |
| --- | --- |
| FIDO2 secure-element key slots | 22 (slots 9 through 30) |
| Maximum stored credentials | 22 (one key slot each) |
| Credential ID length | 64 bytes |

Once all FIDO2 slots are in use, new registrations fail until you delete a
credential. The exact slot allocation is defined in `main/tropic_slot_map.h`.

:::note
The maximum is the number of FIDO2 key slots in the secure element. Resident and
non-resident credentials both consume one slot, so the limit applies to all
credentials together.
:::
