---
title: YubiHSM Auth applet
description: Credentials for a YubiHSM 2 on the CCID interface, their commands, retry counters, storage and the session keys the badge calculates.
sidebar:
  order: 13
---

A YubiHSM 2 opens a session only for a host that knows an authentication key.
The YubiHSM Auth application (AID `A0 00 00 05 27 21 07 01`) keeps such keys on
the badge and gives the host only the session keys of one session. The module is
`mod_hsmauth`, the applet `components/mod_hsmauth/src/HsmAuthApplet.cpp`.

```sh
ykman --reader "CDC BadgeV1" hsmauth credentials generate --touch hsm-admin
ykman --reader "CDC BadgeV1" hsmauth credentials export hsm-admin public.pem
```

## Commands

Every command has class `00`. Data is a list of TLVs in the order given here;
anything else answers `6A80` and uses up no attempt.

| INS | Command | Data | Answer |
| --- | --- | --- | --- |
| `A4` | `SELECT` | AID | `79` { `05 07 04` } |
| `01` | PUT credential | `7B` management key, `71` label, `74` algorithm, then `75` K-ENC and `76` K-MAC, or `7D` private key (empty: the badge generates one), `73` password, `7A` touch `00` or `01` | |
| `02` | DELETE | `7B`, `71` | |
| `03` | CALCULATE | `71`, `77` context, [`7C` public key of the HSM], [`78` card cryptogram or receipt], `73` | S-ENC, S-MAC, S-RMAC, 48 bytes |
| `04` | GET CHALLENGE | `71`, [`73`] | 8 random bytes, or the ephemeral public key of a P-256 credential |
| `05` | LIST | none | `72` { algorithm, touch, label, attempts left } for each |
| `06` | RESET, P1-P2 `DE AD` | none | |
| `07` | GET VERSION | none | `05 07 04` |
| `08` | PUT MANAGEMENT KEY | `7B` old, `7B` new | |
| `09` | GET MANAGEMENT KEY RETRIES | none | 1 byte |
| `0A` | GET PUBLIC KEY | `71` | point `04` X Y |
| `0B` | CHANGE PASSWORD, P1 `00` | `71`, `73` old, `73` new | |
| `0B` | CHANGE PASSWORD, P1 `01` | `71`, `7B`, `73` new | |

Algorithm `26` (38) is a pair of AES-128 keys, `27` (39) a P-256 key. A label has
1 to 64 bytes and no zero byte, a password and the management key have 16 bytes.
The badge holds 32 credentials. Commands longer than 255 bytes come as a command
chain, long answers with `61xx`.

| Status word | Meaning |
| --- | --- |
| `63Cx` | wrong management key or password, x attempts left |
| `6982` | the touch prompt was declined or not answered |
| `6983` | the label exists, or the credential has no public key |
| `6985` | badge locked, last attempt on the locked badge, password change with the factory management key, RESET declined, or no ephemeral key for this credential |
| `6A80` | malformed data, or a card cryptogram or receipt that does not match |
| `6A82` | no credential with this label |
| `6A84`, `6581` | storage full, storage error or no badge PIN set |

## Attempts

The management key and every password have 8 attempts. The badge stores the used
attempt before it compares, and gives all 8 back after a correct value. When the
attempt cannot be stored, there is no comparison.

- After the last wrong password the credential is **deleted**, as on a YubiKey.
- After the last wrong management key no credential can be added or deleted until
  RESET. Existing credentials keep working.
- The locked badge keeps the last attempt: it answers `6985` instead of comparing,
  so a computer cannot delete a credential or block the management key while the
  badge is locked.

The factory management key is 16 zero bytes. It is public, so the locked badge
refuses every command that takes it until you change it. Changing a credential
password with the management key is refused as well while that is the factory key.

## Session keys

**AES-128**: the context is the challenge of the host and the one of the HSM. The
session keys are those of SCP03 (CMAC with the constants `04`, `06`, `07`). A card
cryptogram in the request is checked.

**P-256**: GET CHALLENGE makes an ephemeral key, which stays in RAM until the next
CALCULATE, `SELECT` or card reset. The context is this key and the ephemeral key of
the HSM. The badge derives 64 bytes with the X9.63 KDF (SHA-256, shared info
`3C 88 10`) from both agreements, checks the receipt of the HSM (CMAC over the
ephemeral key of the HSM, then its own) and answers the last 48 bytes. Without a
valid receipt there are no session keys.

A credential with the touch flag asks **Use HSM key ...?** on the badge after the
password was correct.

## Storage

Credentials and the management key are sealed records in the
[key store](/dev/build-system/#flash-and-partition-layout), namespace `hsm`: the
keys are software keys, used in the RAM of the ESP32. They need a badge PIN. No
command reads a key out, and the backup leaves them out.

## Password change in ykman

`ykman hsmauth credentials change-password` needs version 5.8.0 in both `ykman`
5.9.2 and 6. The badge answers the command, but reports 5.7.4, so `ykman` refuses
before it sends anything. Delete the credential and add it again instead.
