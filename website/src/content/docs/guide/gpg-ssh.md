---
title: GPG / OpenPGP & SSH
description: Use the badge as an OpenPGP smartcard over USB for signing, decryption and SSH authentication, generate keys on-device, and cross-sign other badges' keys.
sidebar:
  order: 9
---

The badge presents itself to a host computer as an **OpenPGP smartcard** over
USB. GnuPG and `gpg-agent` talk to it the same way they talk to a YubiKey or an
OpenPGP card: signing, decryption and authentication keys never leave the
device. The authentication key doubles as an SSH key.

The GPG module is reached from the badge main menu under **GPG**.

## What the badge is

When plugged in, the GPG module registers a USB CCID (chip-card) interface named
`OpenPGP SmartCard`. The card application follows the OpenPGP Smart Card
Application 3.4.1 specification. On the host, `gpg --card-status` enumerates it
like any other OpenPGP card.

Ed25519 and P-256 keys for signing and authentication are held in the TROPIC01
secure element. All other keys are software keys, stored encrypted. None of them
can be read out over the interface.

For the wire-level protocol, see
[OpenPGP smartcard (CCID)](/dev/proto/openpgp-ccid/).

### Sharing the card with ykman and pkcs11-tool

Once gpg has used the card, `scdaemon` holds the reader exclusively, and
`ykman` or `pkcs11-tool` fail with `Reader in use by another application`.
Stop it with `gpgconf --kill scdaemon` before using them (see also
[Using ykman](/guide/ykman/)), or let `scdaemon`
open the card in shared PC/SC mode:

```sh
echo pcsc-shared >> ~/.gnupg/scdaemon.conf
gpgconf --kill scdaemon
```

On Linux, `scdaemon` may use its own CCID driver instead of pcscd. Add a
`disable-ccid` line as well, so it goes through pcscd and the shared mode
applies. `scdaemon` caches card data: after another tool changes keys or PINs
on the card, run `gpgconf --kill scdaemon` once.

## Key roles

An OpenPGP card carries three keys, each with a fixed job:

| Role | Purpose | Where the private key lives |
| --- | --- | --- |
| Signature (SIG) | Sign data / certify keys | TROPIC01 ECC slot (Ed25519, P-256) |
| Decryption (DEC) | Decrypt messages (ECDH) | Encrypted in R-Memory (P-256) |
| Authentication (AUT) | Client authentication, including **SSH** | TROPIC01 ECC slot (Ed25519, P-256) |

RSA keys of any role lie encrypted in R-Memory. P-384 and X25519 keys lie
encrypted in the flash partition `keystore`, as does the
[attestation key](#attestation-and-certificates).

The authentication key is exposed for SSH: `gpg-agent` (with SSH support
enabled) uses the badge's AUT key to answer SSH authentication challenges. The
host signs each challenge through the card's INTERNAL AUTHENTICATE operation,
which requires the User PIN.

## Curves and algorithms

Elliptic-curve keys are the default and preferred choice. RSA is available as a
software fallback that is slower and weaker (see below).

| Role | Curve(s) | Algorithm |
| --- | --- | --- |
| Signature | Ed25519 (default), NIST P-256 or P-384 | EdDSA / ECDSA / RSA |
| Authentication | Ed25519 (default), NIST P-256 or P-384 | EdDSA / ECDSA / RSA |
| Decryption | NIST P-256 (default), P-384 or X25519 | ECDH / RSA |

The signature and authentication roles default to **Ed25519** and can be set to
**P-256**, both in the secure element, or to **P-384** in software. The decryption
role uses **P-256 ECDH**, or **X25519** (`cv25519`) or **P-384**; the secure
element has no native ECDH primitive, so the firmware performs that operation
in software with a separately protected key. Choose them with
`gpg --card-edit` → `key-attr`. Keys on P-384 and X25519 work with a computer
only: **Export Public**, **Send Key** and, for a P-384 signature key,
**Cross-Sign** on the badge refuse them.

Any role can be switched to **RSA** (2048 / 3072 / 4096) from the host with
`gpg --card-edit` → `key-attr`. RSA keys are software keys: the secure element
cannot perform RSA, so the private key is held as an encrypted blob and used in
RAM. RSA is therefore slower and less protected than the secure-element ECC keys;
prefer Ed25519 or P-256 unless a peer specifically requires RSA. Whenever a
computer imports an RSA, P-384 or X25519 key (`keytocard`) or generates one on the
card, the badge shows the warning **Key stored in software on the ESP32, not in
the secure element**. It needs no answer and `gpg` does not wait for it.

Public-key fingerprints follow the OpenPGP v4 format (SHA-1, 20 bytes).

## Generating keys on the device

The fastest path is the on-device wizard. From **GPG**, choose
**Generate Keys**. The wizard asks for:

1. A **Name**.
2. An optional **Email** (combined into a `Name <email>` user-id of at most 63
   bytes of printable text; a longer one is refused, not shortened).
3. The **Curve** (<kbd>Ed25519</kbd> or <kbd>P-256</kbd>).

One run generates all three keys (SIG, DEC, AUT) and records their
fingerprints, generation time and user-id. The user-id belongs to the key (it is
in every export and key exchange); the card's cardholder name gets a copy of its
first 39 bytes for `gpg --card-status`, and changing the cardholder name from the
host does not change the key's user-id. The signature and
authentication keys are created with the chosen curve; the wizard always creates
the decryption key on P-256.

:::note
Keys can also be generated from the host with `gpg --card-edit` then `generate`.
That path goes through the card interface and requires the Admin PIN. The
on-device wizard does not. `gpg` keeps the user-id of such a key on the computer
and never writes it to the card, so the badge uses the cardholder name as the
key's user-id: `Doe<<John` shows as `John Doe` in **Status**, the QR export and
**Send Key**. Set it with `gpg --card-edit` → `admin` → `name`. Without a
cardholder name the key has no user-id on the badge and **Send Key** refuses to
send it.
:::

## Exporting the public key

From **GPG**, choose **Export Public** once keys exist. The badge shows the key
as a **QR code** on the display, labelled with the user-id and a short word
fingerprint: an ASCII-armored OpenPGP public key (`BEGIN PGP PUBLIC KEY BLOCK`)
with the signature primary key and the encryption subkey. The QR code leaves out
the certifications collected under **My Certifications**, so it always fits.

`GPG EXPORT` over serial prints the same key with every collected certification
attached. Nothing is printed to the console from the menu. The export signs
with the signature key: with a [touch policy](#touch-confirmation-uif) on that
key, `GPG EXPORT` first asks for a confirmation on the badge and prints the key
once you press <kbd>Y</kbd> within 15 seconds.

Import it on a computer with `gpg --import`, then run `gpg --card-status` to link
the imported key to the card. The imported key has both a signing `[S]` and an
encryption `[E]` subkey, so peers can encrypt to it and the badge decrypts. See
[GPG on your computer](/guide/gpg-getting-started/) for the full walkthrough.

## User PIN and Admin PIN

The OpenPGP card uses two PINs, matching standard smartcard semantics:

| PIN | OpenPGP name | Guards | Minimum length | Default |
| --- | --- | --- | --- | --- |
| User PIN | PW1 | Signing, decryption, SSH authentication | 6 | `123456` |
| Admin PIN | PW3 | Key generation, card data changes, PIN reset | 8 | `12345678` |

Change either PIN from **GPG ▸ Settings**, choosing **User PIN** or **Admin
PIN**. Each entry shows its remaining attempts in parentheses, for example
**User PIN (3)**, or **[Locked]** once the counter has reached zero. PINs can
also be changed from the host with `gpg --change-pin`. A PIN has at most 16
characters. Changing a PIN, on the badge or from the host, ends the PIN
verification the computer holds: the card needs the PIN again before the next
signature, decryption or SSH login.

:::caution
Change the default PINs before relying on the card. The defaults are public.
While the badge is locked, the card refuses a default PIN (`6985`): unlock the
badge to use or change it.
:::

### Lockout behaviour

Each PIN allows **3 attempts**; `ykman --reader "CDC BadgeV1" openpgp access
set-retries` changes that to 1 to 99. A failed attempt is counted and persisted
*before* the check runs, so a power cycle cannot reset the counter. When the
counter reaches zero the PIN is **blocked**, and the card returns the
"authentication method blocked" status to the host. There is no timed recovery
for the OpenPGP PINs.

Recovery from a blocked PIN:

- A blocked **User PIN** can be reset by the host using the **Admin PIN**
  (`gpg --admin` then `unblock`), or with a configured **Resetting Code**.
- If both PINs are blocked, the card can be terminated and re-activated from the
  host, which factory-resets it (`TERMINATE` then `ACTIVATE FILE`). The badge
  asks for <kbd>Y</kbd> before it terminates the card.

You can also wipe all GPG keys and PINs from the device with **GPG ▸ Reset**, or
over serial with the two-step `GPG RESET` command. Every reset of the card keeps
the attestation key and its certificate, but turns the touch policy of that key
off.

## Touch confirmation (UIF)

Each key can require a key press on the badge before the card uses it: the
user interaction flag (UIF) of the OpenPGP card. With it set, a signature,
decryption or SSH login shows a prompt such as **Sign with the OpenPGP key?**,
also on the lock screen. <kbd>Y</kbd> runs the operation; <kbd>N</kbd> or 15
seconds without an answer refuse it, and `gpg` reports an error. Malware that
learned the User PIN, or a `gpg-agent` that cached it, then still cannot use
the key without you.

| Policy | Effect |
| --- | --- |
| Off | No prompt (default) |
| On | A prompt for every operation |
| Cached | One confirmation covers this key's operations for 15 seconds |
| On (permanent), Cached (permanent) | As On or Cached, and no longer changeable; only a card reset clears it |

Set it per key on the badge under **GPG ▸ Settings ▸ Touch policy** (Sign,
Decrypt, Auth, Attest). Choosing a policy that asks less often, or a permanent one,
asks for a confirmation first. From the computer, with the Admin PIN:

```sh
gpg --card-edit
gpg/card> admin
gpg/card> uif 1 on        # 1 = sign, 2 = decrypt, 3 = auth; on, off or permanent
```

A policy that asks less often (for example `uif 1 off`) also needs a
confirmation on the badge: the card shows **Ask less often before using the
OpenPGP Sign key?** and refuses the change without <kbd>Y</kbd>. A permanent
policy refuses every change; **GPG ▸ Reset**, `GPG RESET` or a card reset from
the host turns it off together with the keys. Every change shows a "policy
changed" message on the badge.

`ykman --reader "CDC BadgeV1" openpgp keys set-touch` sets the same policies for
`sig`, `dec`, `aut` and `att`, with the same confirmations.

## Attestation and certificates

The badge can certify that a key was generated on it:

```sh
ykman --reader "CDC BadgeV1" openpgp keys attest sig statement.pem
ykman --reader "CDC BadgeV1" openpgp certificates export att ca.pem
```

The first command needs the User PIN. It writes the certificate into the
certificate slot of the key and replaces what is there. Imported keys are
refused. The badge makes its own attestation key and CA certificate at first
need; there is no chain to Yubico. Whoever checks a statement has to get the CA
certificate of this badge in a trusted way.

Each of the three keys has one certificate slot of up to 2048 bytes
(`ykman openpgp certificates import`, `export` and `delete`). See
[OpenPGP smartcard](/dev/proto/openpgp-ccid/#attestation) for the details.

## Badge-to-badge cross-signing

Two badges can exchange and cross-sign each other's keys directly, without a
computer. Open **GPG ▸ Send Key** to push your public key to a nearby badge over
the Bluetooth [message-transfer framework](/guide/bluetooth/) (the same beacon,
peer picker and numeric-comparison pairing as the vCard exchange). The receiving
badge stores it under **GPG ▸ Received Keys**, where each entry offers:

- **Cross-Sign** the key (optional: the badge shows the key's fingerprint, and
  after you confirm that it matches the one under **GPG ▸ Status** on the owner's
  badge it produces an RFC 4880 certification signature with its own signature
  key, for the web of trust; the clock must be set; an RSA signature key signs in
  software on the ESP32, which can take a few seconds with 4096 bits),
- **Export** the key as an ASCII-armored OpenPGP block to `gpg --import` on a
  computer; always available, carries the encryption subkey, and includes your
  certification once the key is cross-signed,
- **Send Signature** to push your certification back to the key's owner over
  Bluetooth (available once cross-signed),
- **Forward** the key on to another nearby badge,
- **Show QR** to display the public key as a QR code, and
- **Delete** the entry.

Cross-signatures belong to the own key that made them. After you generate a new
own key or reset GPG, every entry shows as unsigned again and **Send
Signature** is unavailable until you cross-sign it with the new key. The
certifications other badges made on your key belong to that key too: a new own
key or a GPG reset removes them from **My Certifications** and from the export.

A key that arrives again while its entry is cross-signed counts as received:
the entry and its cross-signature stay as they are. An unsigned entry takes the
new copy.

**Send Key** sends Ed25519 and P-256 keys only. With an RSA signature key you can
still cross-sign the keys of others and send the signature back: your public key
travels with it. The other badge needs a firmware newer than 0.9.3 for that; an
older one refuses the signature.

**Send Key** needs a user ID: a key generated without a name cannot be sent,
because the receiving badge would refuse it. Generate a key with a name first.

The incoming transfer prompt names a key as **OpenPGP key**.

When a peer sends a certification back, it is collected under
**GPG ▸ My Certifications**, provided the peer's own key is under **Received
Keys** (an RSA key comes with the certification) and the certification checks out
against it. **GPG ▸ Export Public** (and `GPG EXPORT`) then emit
your OpenPGP public key with every collected certification attached, so a single
`gpg --import` rebuilds the web of trust.

The name of an RSA certification is what its signer states: the badge never
compared that key with anyone. Anyone can send you such a certification under any
name. **My Certifications** therefore puts **[unverified]** in front of the name,
or **[no name]** in front of the key id if the signer states none, and the details
start with **RSA, name not verified** or **RSA, no name stated**. Trust the entry
only after comparing the full fingerprint in the details with the one the signer's
badge shows under **GPG ▸ Status**. An entry without such a mark belongs to a key
that is or was under **Received Keys**.

What leaves the badge: **Send Key** gives the chosen badge your name, email
(the user-id) and public keys; **Send Signature** tells the chosen badge whose
key you certified; **Forward** passes another person's name, email and key on
without their involvement. Over USB the OpenPGP card shows its fingerprints,
cardholder name and serial number without a PIN, as smartcards do. Logs never
contain the user-ids of other badges.

The listing, cross-sign, export and delete actions are also available over
serial (`GPG RECV_LIST`, `GPG RECV_INFO`, `GPG RECV_CROSS_SIGN`, `GPG RECV_EXPORT`,
`GPG MYCERT_LIST`, `GPG RECV_DELETE`). Sending the cross-signature back to a peer
is a Bluetooth-only action (**GPG ▸ Received Keys ▸ Send Signature**).

For the exchange protocol and signature construction, see
[GPG key cross-signing](/dev/proto/gpg-cross-signing/).

## Serial commands

The `GPG` serial command groups the card operations:

| Command | Action |
| --- | --- |
| `GPG STATUS` | Show user-id, curve or RSA size, creation time, signature count |
| `GPG GENERATE <curve> <user_id>` | Generate keys (`1` = Ed25519, `2` = P-256); replaces existing keys, a failure keeps the previous keys |
| `GPG EXPORT` | Print the own public key (armored, with certifications); with a touch policy on the signature key after a confirmation on the badge |
| `GPG RESET [token]` | Two-step destructive reset of all GPG keys |
| `GPG RECV_LIST` | List public keys received from peers (with their list index) |
| `GPG RECV_INFO <index>` | Show a received peer key's details |
| `GPG RECV_IMPORT` | Import a peer public-key wire payload (paste hex, end with `---` or `ABORT`) |
| `GPG RECV_CROSS_SIGN <index> [fingerprint]` | Cross-sign a received peer key with our signature key, after <kbd>Y</kbd> on the badge, which shows user ID and fingerprint. Refused if the key at the index has another fingerprint (the first 16 hex digits are enough); with a touch policy on the signature key only the badge menu cross-signs |
| `GPG RECV_EXPORT <index>` | Export a received peer key (armored, encryptable; adds our cross-signature if present) |
| `GPG MYCERT_LIST` | List third-party certifications collected on the own key |
| `GPG MYCERT_DELETE <index>` | Delete a stored certification on the own key |
| `GPG MYCERT_IMPORT` | Import a certification-return payload onto the own key (paste hex, end with `---` or `ABORT`) |
| `GPG RECV_DELETE <index> [fingerprint]` | Delete a received peer key; the fingerprint works as for `RECV_CROSS_SIGN` |
| `GPG RSA_SELFTEST [bits]` | Agent debug build only: run the software-RSA self-test (gen/sign/verify/decrypt), default 2048 |
