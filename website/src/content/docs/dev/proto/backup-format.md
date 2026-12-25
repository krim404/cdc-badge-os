---
title: Backup container format
description: The exact on-disk layout of the .cdcbak encrypted backup container - magic, header, KDF, cipher, AAD - and the structure of the plaintext JSON payload.
sidebar:
  order: 12
---

This page documents the `.cdcbak` backup container produced by the badge and
reproduced byte-identically by `tools/backup.py`. The user-facing flow is
covered in [/guide/backup-restore/](/guide/backup-restore/).

The canonical implementation is `components/cdc_os_ui/src/BackupManager.cpp`. The
off-device tool in `tools/backup.py` is kept byte-for-byte compatible with it.

## On-disk encoding

The binary container is stored **base64-encoded** as the file `backup.cdcbak` on
the badge's `plugins` storage partition, so it is text-safe for transfer over
the serial link. Decode the base64 to obtain the binary container described
below.

## Binary container layout

All multi-byte integers are little-endian.

| Field | Size (bytes) | Value |
| --- | --- | --- |
| `magic` | 6 | ASCII `"CDCBAK"` |
| `version` | 1 | `0x01` |
| `kdf_iters` | 4 | PBKDF2 iteration count, uint32 LE, always `200000` |
| `salt` | 16 | PBKDF2 salt (random per export) |
| `nonce` | 12 | AES-GCM nonce / IV (random per export) |
| `ciphertext` | N | AES-256-GCM ciphertext of the JSON payload |
| `gcm_tag` | 16 | AES-GCM authentication tag |

The **header** is the first `6 + 1 + 4 + 16 + 12 = 39` bytes (everything up to
but excluding the ciphertext). The whole header is fed to AES-GCM as Additional
Authenticated Data (AAD), so magic, version, iteration count, salt and nonce are
all authenticated alongside the ciphertext.

`salt` and `nonce` are filled with hardware randomness at export
(`esp_fill_random`).

## Key derivation

The 32-byte AES key is derived from the user passphrase, taken as its UTF-8 bytes in Unicode
NFC. The badge produces that form on the T9 entry and on the serial `BACKUP` command;
`tools/backup.py` normalises to NFC before it derives the key or sends the passphrase.

```
key = PBKDF2-HMAC-SHA256(passphrase, salt, kdf_iters)  ->  32 bytes
```

| Parameter | Value | Source |
| --- | --- | --- |
| KDF | PBKDF2-HMAC-SHA256 | `BackupManager.cpp` (`mbedtls_pkcs5_pbkdf2_hmac_ext`, `MBEDTLS_MD_SHA256`) |
| Iterations | 200000 | `BackupManager.cpp` (`KDF_ITERATIONS = 200000`) |
| Salt length | 16 bytes | `BackupManager.cpp` |
| Derived key length | 32 bytes | `BackupManager.cpp` |

Import rejects a container whose `kdf_iters` is not exactly 200000 before it
derives any key, and any `version` byte other than `1`. `tools/backup.py
--decrypt` applies the same checks.

## Cipher

| Parameter | Value | Source |
| --- | --- | --- |
| Cipher | AES-256-GCM | `Crypto.h` (`mbedtls_gcm_setkey(..., MBEDTLS_CIPHER_ID_AES, key, 256)`) |
| Key size | 256-bit (32 bytes) | `BackupManager.cpp` |
| Nonce / IV | 12 bytes | `BackupManager.cpp` |
| Tag | 16 bytes | `BackupManager.cpp` |
| AAD | the 39-byte header | `BackupManager.cpp` |

The ciphertext and the 16-byte tag are stored separately in the container
(`ciphertext || gcm_tag`). The shared GCM helpers live in
`components/cdc_core/include/cdc_core/Crypto.h`
(`aesGcm256Seal` / `aesGcm256Open`).

A wrong passphrase or any tampering with the header or ciphertext fails the GCM
tag check, and the container does not decrypt.

## Plaintext payload (JSON)

The decrypted plaintext is a single unformatted JSON document. Top-level shape:

```json
{
  "schema_ver": 1,
  "host_api_level": "0.9",
  "fw_version": "0.9.0",
  "modules": {
    "mod_2fa": { },
    "mod_password": { },
    "mod_vcard": { }
  },
  "system": { }
}
```

- `schema_ver` is the version of the payload layout. On restore the file is
  rejected unless the field is present and equal to the importing firmware's
  value (currently `1`).
- `host_api_level` and `fw_version` are informational (the build's host-API
  level and `APP_VERSION`).
- Each key under `modules` is a module's `getName()`. Only modules that opt in to
  backup emit a section; modules without `exportBackup` are simply absent. As of
  this writing only three modules contribute: `mod_2fa`, `mod_password`,
  `mod_vcard`.
- `system` carries OS-level settings that have no owning module.

Modules serialize **semantic records**, never raw secure-element slots or NVS
blobs, so a backup survives slot-layout and storage-format changes.

### `modules.mod_2fa`

```json
{
  "schema_ver": 1,
  "entries": [
    {
      "name": "...", "issuer": "...",
      "type": 0, "algorithm": 0, "digits": 6, "period": 30,
      "counter": 0, "flags": 0,
      "secret": "<Base32>"
    }
  ]
}
```

The OATH secret is exported as an unpadded Base32 string. `type`, `algorithm`
and `flags` are the module's numeric enums. A restore rejects the section when
`schema_ver` is missing or not 1, and rejects a record whose numbers are not
whole numbers inside their range (`type` 0 to 2, `algorithm` 0 to 2, `flags`
0 to 3 with bit 1, the USB slot 2 designation, only on challenge-response
records). The last restored USB slot 2 designation wins.

### `modules.mod_password`

```json
{
  "schema_ver": 1,
  "entries": [
    {
      "title": "...", "username": "...", "password": "...",
      "url": "...", "notes": "...",
      "totp_slot": 255
    }
  ]
}
```

The password is stored in cleartext **inside the encrypted container**.
`totp_slot` links the entry to a two-factor account (0 to 254, 255 for no
link). A restore rejects the section when `schema_ver` is missing or not 1. It
skips an entry whose text field is not a string or longer than its limit
(title 24, username 64, password 64, URL 96, notes 168 bytes) or whose
`totp_slot` is not a whole number from 0 to 255. An entry replaces the stored
entry with exactly the same title.

### `modules.mod_vcard`

```json
{
  "schema_ver": 1,
  "own": "<vCard text>",
  "received": ["<vCard text>", "..."]
}
```

`own` is omitted when no own card is set; `received` is an array of full vCard
strings (`VcardModule.cpp`).

### `system`

```json
{
  "schema_ver": 1,
  "language": "de",
  "backlight": 0,
  "list_nav": "scroll",
  "sleep_interval": 0,
  "tz_offset": 0,
  "dst": false,
  "usb_unlock_limit": 60,
  "badge_name": "...", "badge_info": "...", "badge_info2": "...",
  "wifi": {
    "ssid": "...", "pass": "...", "sec": 0, "dhcp": true,
    "ip": 0, "gw": 0, "nm": 0
  },
  "wifi_timeout": 0,
  "wifi_enabled": false,
  "modules_enabled": { "mod_2fa": true, "mod_password": true },
  "favorites": [ { "id": "bt.power" }, { "id": "plugin:snake", "icon": "game" }, {}, {} ]
}
```

Optional string fields are present only when non-empty. The static-IP fields
(`ip` / `gw` / `nm`) are packed 32-bit values and are emitted only when
`dhcp` is `false`. `usb_unlock_limit` is the
[USB Unlock Limit](/guide/settings/#usb-unlock-limit) in minutes (0 = no limit,
at most 480); a restore rejects a value outside that range. `sleep_interval` is
the light-sleep timer interval in seconds (0 = no timer wakeup, else 10 to
86400); a restore rejects a value outside that range. `tz_offset` is the
timezone offset in hours (standard time) and `dst` the daylight saving switch,
which adds one hour while `true`. `list_nav` is the list navigation, `scroll`
or `numbers`. `modules_enabled` maps each module's name to its enable state
(`SystemSettingsBackup.cpp`). `favorites` holds the four
[favorite slots](/guide/settings/#favorites) in order: `{}` for an empty slot,
else the menu action `id` and, when one was chosen, the `icon` name
(`sun`, `glyph:03`; `FavoritesJson.cpp`). A restore takes all four slots or,
for a list of another length, a missing id or an unknown icon name, none.

WiFi credentials, including the password, are part of this section. The container
is passphrase-encrypted, so the credentials are present only in encrypted form.

## Per-section schema versions

Each module section and the `system` section carry their own `schema_ver`
(currently `1`). On restore, a section whose `schema_ver` is missing or does not
match the importing build is skipped. There is no migration path: a breaking
change bumps `schema_ver` and the mismatching section is ignored.

## What is excluded

Secure-element private keys are **never** exported. The FIDO2 and GPG modules do
not implement `exportBackup`, so their keys (and any other TROPIC01 ECC-slot key
material) are absent from every backup. The badge UI and the serial `IMPORT`
command both state this explicitly.

## Restore semantics

- Best-effort: each record is restored independently; a per-record failure is
  counted but never aborts the restore (`IModule::BackupResult`).
- Upsert by identity: existing entries with the same identity (2FA type, name and
  issuer, password title, or exact vCard text) are overwritten by the backup.
- Sections for modules absent on the target badge are skipped and counted.
- Aggregate counts (imported / failed / modules / skipped / system) are returned
  to the caller and shown on-device.

## Off-device reproduction

`tools/backup.py` implements the same format with `hashlib.pbkdf2_hmac("sha256",
...)` and the `cryptography` package's `AESGCM`, using the 39-byte header as AAD
(`tools/backup.py:79-124`). `--decrypt` / `--encrypt` operate on the base64 file
form and need only the passphrase.
