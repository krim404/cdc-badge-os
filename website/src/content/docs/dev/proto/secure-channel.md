---
title: Secure channel and Security Domain
description: SCP03 and SCP11 on the CCID interface, how the dispatcher protects every application with them, and the Security Domain that holds the keys.
sidebar:
  order: 13
---

Every smart card application of the badge can be used inside a secure channel: the
host and the badge encrypt and authenticate each command and response. This helps
when something between them is not trusted, for example a remote desktop or a
network that forwards the smart card. Over a USB cable to your own computer it adds
little, because a program on that computer can open a channel of its own.

```sh
ykman --reader "CDC BadgeV1" --scp-sd 0x13 1 piv info
ykman --reader "CDC BadgeV1" sd info
```

| Protocol | The host knows | The badge proves itself | Authorizes key changes |
| --- | --- | --- | --- |
| SCP03 | the three AES-128 keys of a set | with the same keys | yes, with a confirmation |
| SCP11a | a P-256 key with a certificate of a stored CA | with its P-256 key | yes, with a confirmation |
| SCP11b | nothing | with its P-256 key | no |
| SCP11c | as SCP11a | with its P-256 key | no |

The code is in `components/cdc_scard/src/`: `scp.cpp` (channel), `scp_keys.cpp`
(keys), `sd.cpp` (Security Domain applet), `scard.cpp` (dispatcher).

:::caution[The factory SCP03 keys are public]
Every badge starts with the key set `FF`, whose three keys are `40 41 .. 4F`, as on
a YubiKey. A channel opened with them protects nothing: whoever listens can derive
the session keys. Use SCP11b, or import a key set of your own. The factory set is
deleted when another one is stored.
:::

## Channel

The handshake goes to the selected application, with class `80`:

| Command | Purpose |
| --- | --- |
| `80 50 <KVN> 00` | SCP03 INITIALIZE UPDATE. KVN `00` takes the first key set |
| `84 82 <level> 00` | SCP03 EXTERNAL AUTHENTICATE. Levels `01`, `03`, `11`, `13` and `33`; `ykman` uses `33`, encryption and MAC in both directions |
| `80 2A <KVN> <KID>` | a certificate of the host for SCP11a and c; KID with bit `80` while more follow. KVN and KID `00`: the badge looks for the CA that signed it |
| `80 88 <KVN> 13` | SCP11b key agreement |
| `80 82 <KVN> 11` or `15` | SCP11a or c key agreement |

SCP11 always gives level `33`. The badge draws its challenges and ephemeral keys from
the TROPIC01 and fails without it.

Secured commands have class bit `04`. The badge verifies the MAC over the previous
MAC and the whole command, decrypts it, and hands the plain command to the
application. It collects the complete response, encrypts it and adds a MAC for
`9000`, `62xx`, `63xx` and every response with data. An error without data comes as
the bare status word. Command chains are put together before the MAC check; the rest
of a long response is fetched with an unprotected GET RESPONSE, for OATH with `A5`.
A command holds up to 4096 bytes of plain data.

These rules hold for every application:

- While a channel is open, a command without protection answers `6982` and does not
  reach the application. The channel stays open.
- A wrong MAC, padding, order or length ends the channel with `6982`. This covers
  changed, cut, repeated and swapped commands.
- `SELECT`, a card reset, a lock of the badge, and an application that is switched off
  end it too. What the host verified inside the channel, a PIN for example, ends with it.
- A PIN verified before the handshake does not count inside the channel, and neither
  does a command chain that was open.
- The PIN, touch and lock rules of the application are the same as without a channel.
- `SELECT` inside the channel answers `6985`.

Session keys are wiped when the channel ends. All MACs and cryptograms are compared
in constant time.

### Certificates of the host

For SCP11a and c the host sends its chain, the certificate signed by the stored CA first.
The badge checks the ECDSA P-256 signatures with SHA-256, `CA:TRUE` and the path
length of every certificate above the last one, the key usage, and the allow list of
the CA key. **It does not check validity periods or revocation**: the badge has no
trusted clock. Use the allow list to withdraw a certificate.

`ykman` 5.9.2 and 6 send the files after the private key in the order you name them,
so name the intermediate certificate first and leave the CA out:

```sh
ykman --reader "CDC BadgeV1" --scp key.pem --scp intermediate.pem --scp host.pem \
  --scp-sd 0x11 3 --scp-oce 0x10 3 piv info
```

## Security Domain

AID `A0 00 00 01 51 00 00 00`. It answers whenever a smart card module runs, is not an
application `ykman config` can switch, and needs a badge PIN.

| Command | Answer |
| --- | --- |
| `00 CA 00 E0` | key information: `C0` { KID, KVN, type, length } for each key |
| `00 CA 00 66` | card recognition data, `73` { .. } |
| `00 CA FF 33`, `FF 34` | CA identifiers of the host CAs and of the badge keys: `42` { identifier }, `83` { KID, KVN } |
| `00 CA BF 21`, data `A6` { `83` { KID, KVN } } | certificates, leaf last |
| `00 E2 90 00` STORE DATA | certificates, allow list or CA identifier of a key |
| `80 D8 <replaced KVN> <KID>` PUT KEY | KVN and key check values |
| `80 F1 <replaced KVN> <KID>` GENERATE KEY | `B0` { point } |
| `80 E4 00 00` DELETE KEY | by `D0` { KID }, `D2` { KVN } or both |

| KID | Key |
| --- | --- |
| `01` to `03` | an SCP03 set, always changed as a whole |
| `11`, `13`, `15` | P-256 key of the badge for SCP11a, b, c |
| `10`, `20` to `2F` | public key of a CA for host certificates |

The badge holds 16 keys, a set counting as one, with up to 4096 bytes of certificates
and 1024 bytes of allow list each. A KVN is `01` to `7F`. Other curves than P-256 are
refused with `6A80`.

The factory state is the public SCP03 set and an SCP11b key `13/01` with a self-signed
certificate, made at the first use. There is no Yubico certificate: export the
certificate once over a connection you trust, and pin it:

```sh
ykman --reader "CDC BadgeV1" sd keys export 0x13 1 badge.pem
ykman --reader "CDC BadgeV1" --scp-ca badge.pem piv info
```

A generated key has no certificate until you store one, and `ykman` cannot use it before.

### Changes need the badge

PUT KEY, GENERATE KEY, DELETE KEY and STORE DATA need a channel in which the host proved
a key (SCP03 or SCP11a), otherwise `6982`. As the factory keys prove nothing, the first
change in a channel also asks **Let the computer change the SCP keys of the USB
applications?** on the unlocked badge. A no answers `6985`.

DELETE KEY refuses to delete the last key (`6985`).

### Reset

The protocol has no reset command and no authentication for one. `ykman sd reset` sends up
to 65 failed handshakes for each key; when every key is blocked, the factory keys return.
On the badge:

- Failed handshakes are counted only while the Security Domain is selected, and forgotten
  afterwards. A key therefore never stays blocked, and no program can lock you out. The
  keys have 128 bits, so a lasting counter would not make guessing harder.
- After 64 failures of the first key the unlocked badge asks **The computer wants to reset
  the SCP keys**. A no, no answer or a locked badge answers `6985`, `ykman` stops, and
  nothing has changed.
- After a yes the other keys follow without a question, and the last one erases all keys and
  makes the factory keys with a new SCP11b key.

`ykman config reset` leaves the SCP keys alone.

### Storage

All keys lie sealed in the [key store](/dev/build-system/#flash-and-partition-layout),
namespace `sd`. They are software keys.
