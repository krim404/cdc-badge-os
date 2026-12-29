---
title: FIDO2 attestation key & AAGUID
description: What the badge attests, its AAGUID, the self-signed per-device attestation certificate, importing a CA-signed certificate, and where the attestation key lives.
sidebar:
  order: 2
---

When the badge registers a new FIDO2 credential it includes an **attestation
statement**: a signature over the new credential and the relying party's
challenge, plus a certificate, that lets a verifier reason about what kind of
authenticator produced the key. This page describes exactly what the badge
attests, based on the firmware source.

## AAGUID

The AAGUID (Authenticator Attestation GUID) identifies the authenticator model.
The badge reports a fixed 16-byte AAGUID, both in `authenticatorGetInfo` and in
the attested credential data of every registration:

```
CD CB AD 6E 39 C3 00 01 BA D6 E0 01 00 00 00 01
```

The same constant is used everywhere; there is no per-device randomisation of
the AAGUID.

## Attestation format: packed, basic, self-signed

The badge produces **packed attestation** with a certificate (`x5c`):

- `fmt` is `packed`.
- `attStmt` contains `alg` = ES256 and `sig`, plus an `x5c` array holding one
  certificate.
- The signature is ECDSA over the P-256 curve, computed over
  `authenticatorData || clientDataHash`.

The certificate in `x5c` is **self-signed by default**: its issuer equals its
subject, and it is signed by the very same attestation key whose public key it
carries. No CA chain or batch certificate is embedded in the firmware.

A **CA-signed certificate can be imported per device** (see below). When present
it replaces the self-signed certificate in `x5c`, so the attestation chains to
your own CA while the attestation key stays in the secure element.

:::caution[Self-signed and per-device by default]
Unless a CA-signed certificate is imported, each badge generates its own
attestation key on first use and the certificate is unique per device and
self-signed. This is **not** privacy-preserving batch attestation (where many
devices share one key and certificate to avoid being individually trackable). A
relying party that records the attestation certificate can distinguish one badge
from another, and a party that demands a known vendor CA root cannot
chain-validate a self-signed certificate. An imported certificate is just as
unique.

The certificate is the same for every site and is sent with every FIDO2 and U2F
registration, whether enterprise attestation is on or off. Sites that compare
the certificates they received can tell that two accounts belong to the same
badge.
:::

## Enterprise attestation

The badge supports vendor-facilitated enterprise attestation (CTAP 2.1 section
7.1). It is off by default and works only for the sites you name:

1. Name the RP IDs with `ATTEST RPID` on the serial console.
2. Switch it on, for example with `ykman fido config enable-ep-attestation`. A
   FIDO2 reset and every change of the list switch it off again.
3. A site on the list that asks for an enterprise attestation gets it. The prompt
   on the badge says that the site can identify it.

It does **not** give the site more identifying data: the certificate and the
signing key are the ones every registration carries. What it adds:

- the response is marked as an enterprise attestation (`epAtt`). A browser removes
  or replaces the attestation of an ordinary registration unless the site asks
  for it, and may ask you first; a managed browser passes a marked one on to the
  sites its administrator allows;
- the badge confirms that you approved this site for the purpose.

Leaving it off therefore does not hide the certificate from other sites.

### Certificate contents

The self-signed certificate is built in firmware with these fixed fields:

| Field | Value |
| --- | --- |
| Subject / Issuer | `C=DE, O=CDC, OU=Authenticator Attestation, CN=CDC Badge FIDO2` |
| Public key | The attestation key (P-256, uncompressed point) |
| Signature algorithm | ecdsa-with-SHA256 |
| basicConstraints | critical, `CA:FALSE` |
| keyUsage | digitalSignature |
| Validity | 2024-01-01 to 2049-12-31 |
| Serial number | Random (8 bytes from the secure element TRNG) |

The certificate is built once and stored in NVS (namespace `attest`, key
`self`); later starts load it, so its bytes stay the same until a wipe or a new
attestation key. A stored certificate whose public key no longer matches slot 0
is ignored and built again.

## Importing a CA-signed certificate

The attestation key stays in the secure element; to make attestation CA-backed
you sign the device's attestation public key with your own CA and import the
resulting certificate. The PIN-gated `ATTEST` serial command group drives this:

| Command | Action |
| --- | --- |
| `ATTEST EXPORT` | Print the attestation public key (P-256, uncompressed, hex) so your CA can issue a certificate for it. |
| `ATTEST IMPORT` | Paste the CA-signed certificate as hex (DER), ending with `---` on a new line (or `ABORT`). |
| `ATTEST CLEAR` | Remove the imported certificate and revert to the self-signed one. |
| `ATTEST RPID` | Show the RP IDs that may get an enterprise attestation; with RP IDs as arguments replace the list, with `NONE` remove it. |

On import the badge parses the DER certificate and verifies that the input is
exactly one certificate (no bytes after it) and that its public key matches the
attestation key in slot 0; anything else is rejected. The validated
certificate is stored in NVS (namespace `attest`) and used in `x5c` for every
later registration. `ATTEST CLEAR` reports an error when the imported
certificate could not be erased. A full wipe (also `TR01 WIPE CONFIRM`) erases
the certificate together with the key.

## Where the attestation key lives

The attestation private key is a **chip-bound key in TROPIC01 ECC slot 0**. It
is generated inside the secure element and is never exported: signing is done by
asking the secure element to sign, so the private key never appears in firmware
memory.

Key lifecycle:

1. The full wipe (first start, build-profile change, higher data level, duress
   PIN, `TR01 WIPE CONFIRM`) erases every slot and then generates a fresh
   **P-256** key on-chip in ECC slot 0 (`eccGenerate`). This is what makes the
   key per-device, and it is the only place the key is generated.
2. On every boot the attestation key service reads the public key of slot 0.
   An empty slot or a key of another curve is reported as unreadable in the
   log and left as it is: attestation signatures and the signature of the
   stored OpenPGP state fail until the next wipe. The badge never replaces the
   key silently.

Because the key is generated by the wipe, a freshly flashed or wiped badge
produces a brand-new attestation identity. There is no factory-installed key or
vendor attestation root.

:::note[Reset / re-flash implications]
Wiping the secure element produces a new attestation key
and therefore a new attestation certificate. Existing credentials are
independent of the attestation key, but any prior record a relying party kept of
the old attestation certificate no longer matches.
:::

## Legacy U2F

For CTAP1 / U2F (`U2F_V2`) registrations the badge returns the **same**
attestation certificate as for FIDO2 (the imported one when present) and a DER
ES256 attestation signature by the slot-0 key, so U2F registrations carry the
same per-device attestation identity.

## PIV and OpenPGP attestation

This page is about FIDO2 and U2F. PIV and the OpenPGP card certify their own keys
with two separate software keys, each with its own self-signed CA certificate. See
[PIV attestation](/dev/proto/piv/#attestation) and
[OpenPGP attestation](/dev/proto/openpgp-ccid/#attestation).

## What is verifiable here

| Property | Status |
| --- | --- |
| AAGUID | Fixed, value quoted above (from source) |
| Attestation format | `packed` with `x5c` (basic attestation), the same certificate for every site |
| Certificate trust | Self-signed per-device, or CA-signed when a certificate is imported |
| CA / batch chain | None by default; per-device CA certificate import supported |
| Key storage | TROPIC01 ECC slot 0, generated on-chip, non-exportable |
| Key curve | P-256 |
| Signature | ECDSA-SHA256 over authData \|\| clientDataHash |
