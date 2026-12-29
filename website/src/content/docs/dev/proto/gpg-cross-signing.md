---
title: GPG key cross-signing
description: The badge-to-badge protocol for exchanging public keys and certifications over BLE, producing RFC 4880 certification signatures, collecting third-party certifications on the own key, and the serial commands and armored export format.
sidebar:
  order: 12
---

This page documents the cross-signing feature as implemented in
`components/mod_gpg/`: how two badges exchange OpenPGP public keys over Bluetooth,
how each badge certifies the other's key, how a certification travels back to the
key's owner, and how the own public key is exported with the collected
certifications for `gpg --import`.

The feature has these pieces:

1. A **transport** carrying compact records over the generic Bluetooth
   message-transfer framework (`cdc_msg`): a public-key record and a
   certification-return record, (de)serialised by `GpgKeyPayload.cpp` and
   `GpgCertPayload.cpp`.
2. A **received-key store** that persists incoming peer keys in NVS
   (`GpgRecvStore`).
3. A **signer / armorer** that builds the RFC 4880 certification signature and
   the ASCII-armored exports (`openpgp/xsig.cpp`).
4. A **self-cert store** that persists third-party certifications on the own key
   in NVS (`GpgSelfCertStore`), re-emitted on every own-key export.

## Transport

Transfers ride on the shared badge-to-badge message-transfer framework
(`cdc_msg`): the same beacon, peer picker, numeric-comparison pairing and
encrypted link used by the vCard exchange. GPG registers two MIME-typed handlers:

| MIME type | Direction | Payload |
| --- | --- | --- |
| `application/pgp-keys` | public key | a peer's public key record |
| `application/pgp-signature` | certification return | a certification over the recipient's own key |

The framework owns chunking, consent, encryption and progress; the GPG layer only
(de)serialises the records below.

### Public-key payload

The transferred record is the public key plus identity, not a full OpenPGP
packet stream:

| Field | Size | Notes |
| --- | --- | --- |
| curve | 1 | `0` = Ed25519, `1` = P-256 (signature primary key) |
| pubkey_len | 1 | 32 for Ed25519, 64 for P-256 |
| pubkey | 32 or 64 | raw signature key bytes (P-256 is X\|\|Y, no `0x04` prefix) |
| created_at | 4 | key creation time (big-endian), reproduces the fingerprint |
| fingerprint_v4 | 20 | sender's OpenPGP v4 (SHA-1) fingerprint |
| user_id_len | 1 | 1 to 63 |
| user_id | 1 to 63 | printable single-line UTF-8 user-id |
| created_at_dec | 4 | DEC subkey creation time (big-endian) |
| pubkey_dec | 64 | DEC encryption subkey, raw P-256 point X\|\|Y |
| owner_self_sig | 64 | sender's UID self-signature, R\|\|S |
| dec_binding_sig | 64 | sender's DEC subkey-binding signature, R\|\|S |

Maximum payload is ~350 bytes (P-256, 63-byte user-id). On receipt the badge
recomputes the v4 fingerprint from `(curve, pubkey, created_at)` and rejects the
record unless it matches the transmitted `fingerprint_v4`, so a later
certification binds to the peer's real OpenPGP key. It also rejects a record with
bytes after `dec_binding_sig`, a user-id with a control character (C0, DEL, C1)
or malformed UTF-8, and a `pubkey_dec` that is not a P-256 point. It verifies
`owner_self_sig` and `dec_binding_sig` with the transmitted key (ECDSA for
P-256, Ed25519 through libsodium). The receiver records the receive timestamp.
The exchanged key is a version 4 key, so it has no v5 fingerprint. A locked badge refuses both records.

The badge creates, exchanges and exports version 4 keys only: the OpenPGP card
fingerprint DOs (C5, C7 to C9) hold 20-byte v4 fingerprints, and the key payload
carries `fingerprint_v4`. RFC 9580 defines fingerprints for version 4 and
version 6 keys (section 5.5.4); a version 5 key is the LibrePGP format, and GnuPG
shows its SHA-256 v5 fingerprint only for a key packet of version 5. A v5
fingerprint computed over a version 4 key would match nothing GnuPG shows, so
`fingerprint_v5` stays zero and `GPG RECV_INFO` prints the v5 line only for a
record whose field is set. `calculateFingerprintV5` (`fingerprint.cpp`) computes
the fingerprint of a version 5 key as GnuPG does; no firmware path calls it.

The DEC encryption subkey travels with the two signatures the sender made over
it (its UID self-signature and the subkey-binding signature); the receiver
cannot forge these. They are re-emitted verbatim when the received key is
exported, so an exchanged key imports into GnuPG as a full sign + encrypt key.

**Send Key** serialises `gpg_get_status()`, the signature key read from the
signature ECC slot, and the DEC encryption-subkey material; **Forward**
serialises a stored received key.

### Certification-return payload

After cross-signing a received key, **Send Signature** transmits the
certification back to that key's owner over `application/pgp-signature`:

| Field | Size | Notes |
| --- | --- | --- |
| target_fp_v4 | 20 | v4 fingerprint of the certified key (the recipient's own key) |
| issuer_fp_v4 | 20 | signer's v4 fingerprint |
| issuer_uid_len | 1 | 0 to 63 |
| issuer_uid | 0 to 63 | signer's user-id; not signed, the receiver stores the user-id of the verified issuer key instead |
| sig_pkt_len | 2 | signature-packet length (big-endian) |
| sig_pkt | 1 to 640 | the verbatim OpenPGP Signature Packet body (Tag 2) |
| issuer_key_len | 2 | only for an RSA certification: length of the issuer key (big-endian) |
| issuer_key | up to 530 | only for an RSA certification: v4 Public-Key Packet body of the issuer |

An RSA certification is one whose packet names public-key algorithm 1. It carries
the issuer's public key, because the public-key payload and the received-key
store hold Ed25519 and P-256 keys only, so an RSA key cannot be sent with
**Send Key**. The largest payload has 1278 bytes. A badge with firmware 0.9.3 or
older takes packets of at most 160 bytes and refuses an RSA certification as
malformed; the payload of an ECC certification is the same in all versions.

The receiver stores the record in the self-cert store only if all of these hold
(`GPG MYCERT_IMPORT` names the failed one):

- `target_fp_v4` equals its own signature key's fingerprint;
- for an ECC certification the issuer's key, found by the full `issuer_fp_v4`, is
  in the received-key store (the issuer sent its own key first); for an RSA
  certification `issuer_key` is an RSA key of 2048, 3072 or 4096 bits with the
  fingerprint `issuer_fp_v4`;
- `sig_pkt` is a v4 Signature Packet body of type `0x10` to `0x13` with SHA-256,
  the public-key algorithm of the issuer's key, well-formed subpacket areas, an
  issuer key id and issuer fingerprint (if present) matching the issuer, two MPIs
  of at most 32 bytes (RSA: one MPI of at most the modulus size) and nothing
  after them;
- its left-16 hash bits match the receiver's own key and user-id;
- the signature verifies with the issuer's key (ECDSA for P-256, Ed25519
  through libsodium, PKCS#1 v1.5 for RSA).

The stored issuer name of an RSA certification is the Signer's User ID from the
signed area of the packet, or the issuer key id in hex if the packet names none.
It was compared with nothing, so every list and detail view marks it as not
verified (`gpgIssuerName()`, from the public-key algorithm in the stored packet).
The mark stands in front of the name, and a stated name that looks like the id of
another key keeps the mark of a stated name.

## Received-key store

Each received key is persisted as a single NVS blob in a numbered slot
(`pk_<slot>`) and is identified by its full v4 fingerprint. A received key
replaces the stored entry with the same full fingerprint, unless that entry
already carries the owner's cross-signature: a cross-signed entry is never
overwritten and the delivery is refused. A replaced entry keeps its receive
timestamp and with it its list position. A key with any other fingerprint gets
a new entry. The store is a singleton with a hard ceiling of **128**
keys. The stored record (`gpg_recv_key_t`) carries the curve, user-id, raw
signature public key, key creation time, both fingerprints, the DEC encryption
subkey (point, creation time, the owner's self-signature and subkey-binding
signature), the receive timestamp, and - once cross-signed - the 64-byte
signature, its length, the signature creation time and a `verified` flag. The
Signature Packet body of a cross-signature made with an RSA key is a blob of its
own (`sg_<slot>`, at most 628 bytes); the record then has the length value `0xFF`
(`kGpgRecvSigPacket`) and no signature bytes. The
flag is set when the owner cross-signs on the badge, where the prompt shows the
user-id and the fingerprint, after confirming that the key's fingerprint matches the one the key owner's badge shows under **GPG ▸
Status**; `GPG RECV_CROSS_SIGN` shows the same prompt on the badge and signs after <kbd>Y</kbd> without setting it.

Because NVS iteration order is unspecified, callers build a sorted (oldest-first)
list snapshot, reading every entry once. A list position (the UI selection, the
`<index>` of the serial commands) is resolved once to the full fingerprint, and
signing and deleting address the key by that fingerprint. Storing a
cross-signature also requires the stored user-id to equal the one that was
signed.

## Self-cert store

Third-party certifications received over `application/pgp-signature` are
persisted as single NVS blobs in numbered slots (`ct_<slot>`) of
`GpgSelfCertStore`, identified by the issuer's full v4 fingerprint (a new
certification from the same issuer replaces the old one), with a hard ceiling of
**16** certifications. Each record holds the issuer fingerprint and user-id, the
receive timestamp, and the verbatim Signature Packet body (up to 640 bytes; the
blob ends with it), checked on receipt as described above. They are re-emitted unchanged when the own public key is
exported so a GPG keyring builds the web of trust; the export buffer holds the own
key with all 16 at their maximum size (`kGpgOwnKeyArmoredMax`).

## Certification signature

`gpgCrossSign()` builds an RFC 4880 certification over the *target* key and signs
it with **this** badge's signature key: Ed25519 and P-256 in the secure element,
RSA (2048, 3072 or 4096 bits) in software on the ESP32. A P-384 signature key
is refused; `gpg` on the computer certifies with it. The signature
creation time passed in is stored alongside the signature and reused at export so
the signed bytes match the exported packet.

The hashed input is the standard OpenPGP certification preimage:

```
SHA-256 over:
  0x99 || pk_body_len(2) || Public-Key-Packet-body
  0xB4 || uid_len(4)     || user-id bytes
  sig_data_header        (0x04, sig type, pubkey algo, hash algo,
                          hashed-subpacket length)
  hashed_subpackets      (signature creation time; key flags on a self-signature)
  trailer                (0x04 0xFF + 4-byte hashed-data length)
```

Details:

- Signature type is **0x10** (generic certification of a user-id).
- Hash algorithm is **SHA-256** (`0x08`).
- The public-key-packet body is reconstructed from the stored key: version
  `0x04`, the 4-byte key creation time, the public-key algorithm (`EdDSA` = 22 or
  `ECDSA` = 19) selected from the curve of that key, the curve OID, and the
  MPI-encoded point.
- The hashed subpacket area contains the signature creation time (type `0x02`).
  The owner's UID self-signature adds the key flags certify + sign (type `0x1B`,
  value `0x03`); the subkey binding carries the encryption key flags (`0x0C`).
- A certification is made only while the clock is set (`IRtc::isTimeSet()`) and
  not before the creation time of the target key and of the own key; otherwise
  **Cross-Sign** and `GPG RECV_CROSS_SIGN` refuse. `GPG RECV_CROSS_SIGN` also
  refuses while the touch policy of the signature key is not Off.
- With an ECC signature key the result is signed by the badge's signature ECC slot
  via TROPIC01, producing 64 bytes of `R || S`: Ed25519 signs the SHA-256 value as
  the message (`eddsaSign`), P-256 signs it as the ECDSA digest
  (`ecdsaSignDigest`).
- With an RSA signature key (public-key algorithm 1) the signing path of the card
  signs the SHA-256 DigestInfo with PKCS#1 v1.5 (`openpgp_rsa_sig_sign()`) and
  counts in the signature counter like a signature for a computer. The hashed area
  then also holds the issuer fingerprint (type `0x21`) and, if the own key has a
  user-id, the Signer's User ID (type `0x1C`). The key must have the fingerprint
  the card stores for it; otherwise the badge refuses to sign. A `gpg` request
  that arrives while the badge signs gets the status `6F00`.

`buildCertSigPacket()` returns the Signature Packet body, assembled for an ECC key
and read from the store for an RSA key. The armored export and the
certification-return payload share it, so both carry identical bytes.

## Armored exports

All armored builders pack RFC 4880 packets into one ASCII-armored block, base64
encoded, wrapped at 64 characters, finished with a CRC-24 checksum line between
`BEGIN PGP PUBLIC KEY BLOCK` / `END PGP PUBLIC KEY BLOCK` delimiters, using
new-format headers with the 5-byte length form.

- `gpgBuildOwnSignedKeyArmored()` builds the **own** public key: Public-Key
  Packet (Tag 6) + User ID Packet (Tag 13) + the UID self-signature + one
  Signature Packet (Tag 2) per stored self-cert + the DEC encryption subkey
  (Tag 14) with its binding signature. `GPG EXPORT` uses it, so importing the own key merges every
  collected third-party certification. **Export Public** shows the same key
  without the third-party certifications as a QR code
  (`gpgBuildOwnKeyArmored()`).
- `gpgBuildReceivedKeyArmored()` builds a **received** key: Public-Key (Tag 6) +
  User ID (Tag 13) + the owner's UID self-signature + the DEC encryption subkey
  (Tag 14) with the owner's binding signature, so it imports as a usable sign +
  encrypt key. This badge's own cross-certification is appended only when the
  entry has been cross-signed (`sig_len` is not 0); the export works either way. The
  **Export** action and `GPG RECV_EXPORT` use it.
- `gpgBuildPublicKeyArmored()` builds the same received key **without** this
  badge's cross-certification (owner's signatures and the encryption subkey are
  still included). The **Show QR** action uses it.

## Menus

The GPG menu offers **Export Public**, **Send Key**, **Received Keys** and
**My Certifications**. A received key's detail view offers **Cross-Sign**,
**Export**, **Send Signature**, **Forward**, **Show QR** and **Delete**;
**Export** is always available, while **Send Signature** is disabled until the
key is cross-signed. **My Certifications** lists the third-party certifications on
the own key with a **Delete** action.

## Serial commands

The full workflow is driveable over serial:

| Command | Action |
| --- | --- |
| `GPG EXPORT` | Print the own OpenPGP public key (armored, with certifications); with a touch policy on the signature key after a confirmation on the badge |
| `GPG RECV_LIST` | List received keys with short fingerprint and signed state |
| `GPG RECV_INFO <index>` | Show curve, full v4 fingerprint (and the v5 fingerprint of a version 5 key), receive time, signature |
| `GPG RECV_IMPORT` | Import a peer public-key wire payload into the received store (paste hex, end with `---` or `ABORT`) |
| `GPG RECV_CROSS_SIGN <index> [fingerprint]` | Produce and store the certification signature after a confirmation on the badge |
| `GPG RECV_EXPORT <index>` | Print the received peer key (armored, encryptable; adds our cross-signature once cross-signed) |
| `GPG MYCERT_LIST` | List third-party certifications on the own key |
| `GPG MYCERT_DELETE <index>` | Delete a stored certification on the own key |
| `GPG MYCERT_IMPORT` | Import a certification-return payload onto the own key (paste hex, end with `---` or `ABORT`) |
| `GPG RECV_DELETE <index> [fingerprint]` | Delete a received key |

`<index>` is the position in the sorted (oldest-first) snapshot, the same
ordering shown by `RECV_LIST` / `MYCERT_LIST`. `[fingerprint]` is the v4
fingerprint or at least its first 16 hex digits; the command refuses when the key
at the index has another one.
