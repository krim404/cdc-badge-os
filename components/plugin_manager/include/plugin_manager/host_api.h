/**
 * \file host_api.h
 * \brief CDC Badge OS plugin host API - canonical C ABI contract.
 *
 * Mirrored from cdc-badge-os/components/plugin_manager/include/plugin_manager/host_api.h.
 * A CI job in both repositories detects drift between the two copies.
 *
 * All host functions are imported by the WASM plugin from the `cdc` module.
 * Plugin lifecycle exports (plugin_init, plugin_on_enter, ...) are declared
 * in plugin_lifecycle.h.
 */

#ifndef CDC_BADGE_HOST_API_H
#define CDC_BADGE_HOST_API_H

#include <stdint.h>
#include <stddef.h>
#include <stdbool.h>

#ifdef __cplusplus
extern "C" {
#endif

#if defined(__wasm__)
/* Every function declared below is imported from the WASM module "cdc". */
#pragma clang attribute push(__attribute__((import_module("cdc"))), apply_to = function)
#endif

/* ------------------------------------------------------------------------- */
/* Calling convention                                                        */
/* ------------------------------------------------------------------------- */

/*
 * The firmware implements every function with the native prototype below.
 * The WASM imports under module "cdc" have the same name, parameters and
 * return value except for functions with a `size_t*` in/out length parameter
 * that is not accompanied by a separate capacity parameter
 * (host_rmem_read_named, host_http_read_chunk, host_nvs_get_blob,
 * host_fs_read, host_fs_size, host_fs_list): their import takes the capacity
 * by value and returns the byte count (>= 0) or a negative HOST_ERR_* code.
 * host_gpio_read writes its level as an `int32_t` in the import. This header
 * declares these forms and the import module "cdc" when compiled for a wasm32
 * target (`__wasm__`), so a C plugin can include it directly and link with
 * `--allow-undefined`.
 *
 * A NULL pointer passed from WASM is address 0 of the plugin's linear memory,
 * an ordinary address. A parameter documented as skippable is skipped by its
 * zero size argument; a pointer outside the plugin's memory traps the call
 * and unloads the plugin.
 *
 * A pointer to a value or struct wider than one byte (`uint16_t*`,
 * `uint32_t*`, `struct host_tm*`, `ui_item_t*`, ...) must be aligned for its
 * type; a misaligned one is refused with HOST_ERR_INVALID_ARG.
 */

/* ------------------------------------------------------------------------- */
/* API Level                                                                 */
/* ------------------------------------------------------------------------- */

#define HOST_API_LEVEL_MAJOR  0
#define HOST_API_LEVEL_MINOR  9
#define HOST_API_LEVEL_PATCH  6
#define HOST_API_LEVEL_STR    "0.9.6"

/* ------------------------------------------------------------------------- */
/* Return Codes                                                              */
/* ------------------------------------------------------------------------- */

#define HOST_OK                  0
#define HOST_ERR_GENERIC        -1
#define HOST_ERR_INVALID_ARG    -2
#define HOST_ERR_NO_CAPABILITY  -3
#define HOST_ERR_NOT_FOUND      -4
#define HOST_ERR_TIMEOUT        -5
#define HOST_ERR_NO_MEMORY      -6
#define HOST_ERR_BUSY           -7
#define HOST_ERR_NOT_SUPPORTED  -8
#define HOST_ERR_RMEM_FULL      -9
#define HOST_ERR_COOLDOWN      -10

/**
 * \defgroup logging Logging
 * \brief Write structured log lines to the badge serial console.
 *
 * Output is routed through the firmware's cdc_log facility so it shows up
 * on the USB-CDC serial monitor. Use these instead of any platform-native
 * logging primitive.
 * \{
 */

#define LOG_LEVEL_ERROR   0
#define LOG_LEVEL_WARN    1
#define LOG_LEVEL_INFO    2
#define LOG_LEVEL_DEBUG   3
#define LOG_LEVEL_VERBOSE 4

/// \brief Write a single log line at the given level. The line carries the
///        log tag `plg:<plugin id>` and starts with `tag`; control
///        characters print as `?`.
void host_log    (uint8_t level, const char* tag, const char* msg);

/// \brief Write a labelled hex dump of a binary buffer at info level, tagged
///        like host_log. At most the first 256 bytes are printed.
void host_log_hex(const char* tag, const char* label, const uint8_t* data, size_t len);

/** \} */

/**
 * \defgroup time Time / RTC
 * \brief Access monotonic uptime and the badge real-time clock.
 *
 * Use \ref host_uptime_ms for elapsed-time measurements; use the wall-clock
 * helpers (\ref host_unix_time, \ref host_local_time) only after checking
 * \ref host_is_time_set.
 * \{
 */

struct host_tm {
    uint16_t year;        /* 1900-3000 */
    uint8_t  month;       /* 1-12 */
    uint8_t  day;         /* 1-31 */
    uint8_t  hour;        /* 0-23 */
    uint8_t  minute;      /* 0-59 */
    uint8_t  second;      /* 0-59 */
    uint8_t  weekday;     /* 0=Sunday */
};

/// \brief Monotonic milliseconds since boot.
uint64_t host_uptime_ms        (void);

/// \brief Current Unix timestamp in seconds, or 0 if RTC not set.
int64_t  host_unix_time        (void);

/// \brief Fill `out` with the current local time broken into fields.
int      host_local_time       (struct host_tm* out);

/// \brief Current offset of local time from UTC in seconds, daylight saving included.
int32_t  host_timezone_offset  (void);

/// \brief True when the clock is set: it was not before the firmware build
///        date at boot, or a date was set by hand or over NTP since.
bool     host_is_time_set      (void);

/** \} */

/**
 * \defgroup alarm Alarms
 * \brief Time-based alarms of the plugin, rung by the firmware.
 *
 * Requires manifest capability "alarm". The firmware stores the alarms and
 * rings them whether the plugin is loaded or not: the frontlight blinks and an
 * alarm view shows the time and the label, also on the locked badge. The user
 * stops the alarm with Y or a long press of N and snoozes it with N; the
 * plugin is not notified. While the clock is not set (\ref host_is_time_set)
 * no alarm rings and none can be added. A one-shot alarm is deleted once it
 * has rung. The user can disable and delete plugin alarms in the Alarms menu;
 * uninstalling the plugin deletes them. The user and all plugins share one
 * pool of HOST_ALARM_MAX alarms. A plugin sees and changes only its own
 * alarms.
 * \{
 */

#define HOST_ALARM_LABEL_MAX   32  /**< Label characters kept (CP437, control characters dropped) */
#define HOST_ALARM_LABEL_BYTES 97  /**< Label buffer: HOST_ALARM_LABEL_MAX characters of up to 3 UTF-8 bytes and the NUL */
#define HOST_ALARM_MAX         64  /**< Alarms of the user and all plugins together */
#define HOST_ALARM_DAY_SUN     0x01
#define HOST_ALARM_DAY_MON     0x02
#define HOST_ALARM_DAY_TUE     0x04
#define HOST_ALARM_DAY_WED     0x08
#define HOST_ALARM_DAY_THU     0x10
#define HOST_ALARM_DAY_FRI     0x20
#define HOST_ALARM_DAY_SAT     0x40
#define HOST_ALARM_DAYS_ALL    0x7F

typedef struct {
    int64_t  unix_time;  /**< One-shot: ring time, Unix seconds; repeating: 0 */
    uint32_t id;
    uint8_t  hour;       /**< Local ring time */
    uint8_t  minute;
    uint8_t  day_mask;   /**< HOST_ALARM_DAY_* bits; 0 for a one-shot alarm */
    uint8_t  enabled;    /**< 0 after the user disabled it */
    char     label[HOST_ALARM_LABEL_BYTES];  /**< UTF-8 */
} host_alarm_t;

/// \brief Add a one-shot alarm at `unix_time` (Unix seconds, after now).
/// \param label UTF-8 label shown when it rings; cut to HOST_ALARM_LABEL_MAX
///        characters, control characters and characters without a CP437
///        glyph dropped. NULL for none.
/// \return Alarm id (> 0), HOST_ERR_BUSY while the clock is not set,
///         HOST_ERR_INVALID_ARG for a time not after now, HOST_ERR_NO_MEMORY
///         when all HOST_ALARM_MAX alarms of the pool exist.
int32_t host_alarm_add_once  (int64_t unix_time, const char* label);

/// \brief Add an alarm that rings at local `hour`:`minute` on the days in
///        `day_mask` (HOST_ALARM_DAY_* bits, at least one).
/// \param label As for \ref host_alarm_add_once.
/// \return Alarm id (> 0), HOST_ERR_BUSY while the clock is not set,
///         HOST_ERR_INVALID_ARG for hour > 23, minute > 59 or an empty or
///         invalid day mask, HOST_ERR_NO_MEMORY when all HOST_ALARM_MAX alarms
///         of the pool exist.
int32_t host_alarm_add_repeat(uint8_t hour, uint8_t minute, uint8_t day_mask, const char* label);

/// \brief Delete alarm `id` of this plugin.
/// \return HOST_OK, HOST_ERR_NOT_FOUND if this plugin has no alarm `id`.
int     host_alarm_remove    (uint32_t id);

/// \brief Delete every alarm of this plugin.
int     host_alarm_clear     (void);

/// \brief Copy the alarms of this plugin.
/// \param out Array of `*count` entries.
/// \param count In: capacity of `out`; out: number of entries written.
int     host_alarm_list      (host_alarm_t* out, size_t* count);

/** \} */

/**
 * \defgroup power Power
 * \brief Battery state, USB connection and charger status.
 * \{
 */

#define POWER_SRC_UNKNOWN  0
#define POWER_SRC_BATTERY  1
#define POWER_SRC_USB      2

#define CHARGE_NOT_CHARGING 0
#define CHARGE_PRE_CHARGE   1
#define CHARGE_FAST         2
#define CHARGE_DONE         3
#define CHARGE_FAULT        4

/// \brief Battery voltage in millivolts.
uint16_t host_battery_mv         (void);

/// \brief Battery state of charge as 0..100 percent.
uint8_t  host_battery_pct        (void);

/// \brief True when USB VBUS is detected.
bool     host_is_usb_connected   (void);

/// \brief Active power source - one of POWER_SRC_*.
uint8_t  host_power_source       (void);

/// \brief Charger state machine value - one of CHARGE_*.
uint8_t  host_charge_status      (void);

/// \brief True when battery has crossed the low-warning threshold.
bool     host_is_battery_low     (void);

/// \brief True when battery has crossed the critical-shutdown threshold.
bool     host_is_battery_critical(void);

/// \brief Hold or release a light-sleep inhibitor for the calling plugin.
///        While any inhibitor is held the badge does not enter light sleep,
///        so a background plugin keeps ticking. Requires the manifest
///        capability `prevent_sleep` (ignored without it); such a plugin holds
///        the inhibitor from load on and can release and take it again here.
///        Keyed by the plugin id and released automatically when the plugin
///        is unloaded.
/// \param on Non-zero to hold the inhibitor, zero to release it.
void     host_set_sleep_inhibit  (uint32_t on);

/** \} */

/**
 * \defgroup crypto Crypto
 * \brief Software crypto primitives and binary-to-text codecs.
 *
 * Hashing, AEAD and RNG. Asymmetric key operations live in the
 * \ref secure_element group instead (they live in TROPIC01).
 * \{
 */

/// \brief Fill `buf` with hardware-RNG bytes; may fall back to PRNG.
int host_random        (uint8_t* buf, size_t len);

/// \brief Fill `buf` with hardware-RNG bytes only; fails without TRNG.
///        `len` is at most 65535 (HOST_ERR_INVALID_ARG above).
int host_random_strict (uint8_t* buf, size_t len);

/// \brief SHA-256 hash of `data` into the 32-byte `out`.
int host_sha256        (const uint8_t* data, size_t len, uint8_t out[32]);

/// \brief HMAC-SHA-256 of `data` under `key` into the 32-byte `out`.
int host_hmac_sha256   (const uint8_t* key, size_t klen,
                        const uint8_t* data, size_t dlen, uint8_t out[32]);

/**
 * \brief AES-256-GCM encrypt.
 * \param key 32-byte key.
 * \param iv 12-byte nonce.
 * \param aad Additional authenticated data (may be NULL when aad_len == 0).
 * \param pt Plaintext input of pt_len bytes.
 * \param ct Ciphertext output buffer of at least pt_len bytes.
 * \param tag 16-byte authentication tag output.
 */
int host_aes_gcm_encrypt(const uint8_t* key, const uint8_t* iv,
                         const uint8_t* aad, size_t aad_len,
                         const uint8_t* pt, size_t pt_len,
                         uint8_t* ct, uint8_t tag[16]);

/**
 * \brief AES-256-GCM decrypt and verify.
 * \param key 32-byte key.
 * \param iv 12-byte nonce.
 * \param aad Additional authenticated data (may be NULL when aad_len == 0).
 * \param ct Ciphertext input of ct_len bytes.
 * \param tag 16-byte tag to verify.
 * \param pt Plaintext output buffer of at least ct_len bytes.
 */
int host_aes_gcm_decrypt(const uint8_t* key, const uint8_t* iv,
                         const uint8_t* aad, size_t aad_len,
                         const uint8_t* ct, size_t ct_len,
                         const uint8_t tag[16], uint8_t* pt);

/// \brief Base32-encode `in` into NUL-terminated `out`.
int host_base32_encode(const uint8_t* in, size_t in_len, char* out, size_t out_size);

/// \brief Base32-decode `in` into raw bytes in `out`.
int host_base32_decode(const char* in, size_t in_len, uint8_t* out, size_t out_size);

/// \brief Base64-encode `in` into NUL-terminated `out`, without `=` padding.
int host_base64_encode(const uint8_t* in, size_t in_len, char* out, size_t out_size);

/// \brief Base64-decode `in` into raw bytes in `out`.
int host_base64_decode(const char* in, size_t in_len, uint8_t* out, size_t out_size);

/// \brief Hex-encode `in` (upper case) into NUL-terminated `out`.
int host_hex_encode   (const uint8_t* in, size_t in_len, char* out, size_t out_size);

/// \brief Hex-decode `in` (case-insensitive) into raw bytes in `out`.
int host_hex_decode   (const char* in, size_t in_len, uint8_t* out, size_t out_size);

/** \} */

/**
 * \defgroup secure_element SecureElement / TROPIC01
 * \brief ECC key slots and retained-memory storage on the TROPIC01.
 *
 * ECC slots hold private keys that never leave the chip. Retained-memory
 * (rmem) slots offer persistent named storage that survives reboots and
 * plugin updates; declare names in the plugin manifest under
 * `capabilities.rmem`. Every slot belongs to the plugin id that created it.
 * \{
 */

#define ECC_CURVE_P256    0
#define ECC_CURVE_ED25519 1

/*
 * Retained memory (rmem) is allocated by name from a shared plugin pool.
 * A slot belongs to the plugin id that wrote it: names are scoped per plugin,
 * two plugins declaring the same name get separate slots. Slots persist
 * across reboot and plugin update; uninstalling the plugin erases them.
 *
 * Name length: max 15 bytes excluding the trailing NUL.
 */

#define HOST_RMEM_NAME_MAX 15

#if defined(__wasm__)
/**
 * \brief Read a named retained-memory slot.
 * \param name NUL-terminated name, max HOST_RMEM_NAME_MAX bytes.
 * \param buf Output buffer.
 * \param buf_size Capacity of buf.
 * \return Bytes read (>= 0), or a negative HOST_ERR_* code.
 */
int      host_rmem_read_named  (const char* name, uint8_t* buf, size_t buf_size);
#else
/**
 * \brief Read a named retained-memory slot.
 * \param name NUL-terminated name, max HOST_RMEM_NAME_MAX bytes.
 * \param buf Output buffer.
 * \param len In: capacity of buf; out: bytes actually read.
 */
int      host_rmem_read_named  (const char* name, uint8_t* buf, size_t* len);
#endif

/// \brief Write up to host_rmem_slot_size() bytes into a named rmem slot.
int      host_rmem_write_named (const char* name, const uint8_t* buf, size_t len);

/// \brief Erase the contents of a named rmem slot.
int      host_rmem_erase_named (const char* name);

/// \brief True if the named rmem slot currently holds data.
bool     host_rmem_name_used   (const char* name);

/// \brief Maximum payload bytes per rmem slot (slot size minus the record
///        header and the owner id).
uint16_t host_rmem_slot_size   (void);

/*
 * ECC keys are addressed by name, not by physical slot. The host maps each
 * declared name (manifest `capabilities.ecc`) of a plugin to a slot in a
 * reserved plugin ECC pool and persists the mapping with the owning plugin id
 * in NVS, so a key keeps its slot across reboot and plugin update. Names are
 * scoped per plugin; uninstalling the plugin deletes its keys. The pool is small (ECC slots are scarce and reserved
 * for firmware features such as attestation and WebAuthn); growing it is a
 * firmware change.
 *
 * Name length: max HOST_ECC_NAME_MAX bytes excluding the trailing NUL.
 */
#define HOST_ECC_NAME_MAX 15

/// \brief Generate a fresh ECC key for the named slot.
int      host_ecc_generate (const char* name, uint8_t curve);

/// \brief Import an externally-generated 32-byte private key (P-256 scalar or
///        Ed25519 seed) for the named slot. `curve` is ECC_CURVE_P256 or
///        ECC_CURVE_ED25519 (HOST_ERR_INVALID_ARG otherwise).
int      host_ecc_import   (const char* name, const uint8_t* priv, uint8_t curve);

/// \brief Export the public key for the named slot: 64 bytes (X||Y) for
///        ECC_CURVE_P256, 32 bytes for ECC_CURVE_ED25519. HOST_ERR_INVALID_ARG
///        when the slot holds a key of the other curve.
int      host_ecc_pubkey   (const char* name, uint8_t* pub, uint8_t curve);

/// \brief Erase the named ECC key and free its pool slot.
int      host_ecc_delete   (const char* name);

/// \brief True when the named ECC key currently holds a key.
bool     host_ecc_exists   (const char* name);

/// \brief ECDSA-sign `msg` with the P-256 named key; writes 64-byte raw sig.
int      host_ecdsa_sign   (const char* name, const uint8_t* msg, size_t len, uint8_t sig[64]);

/// \brief Ed25519-sign `msg` with the named key; writes 64-byte signature.
///        `len` is 1-4096 bytes (HOST_ERR_INVALID_ARG otherwise).
int      host_eddsa_sign   (const char* name, const uint8_t* msg, size_t len, uint8_t sig[64]);

/**
 * \brief Read the TROPIC01 chip serial number (16 bytes).
 * \param serial Output buffer.
 * \param len In: capacity, at least 8; out: bytes written (at most 16).
 */
int      host_se_chip_id   (uint8_t* serial, size_t* len);

/// \brief Read TROPIC01 firmware versions for the RISC-V CPU and SPECT core.
int      host_se_fw_version(uint8_t* riscv, uint8_t* spect);

/** \} */

/**
 * \defgroup key_access Key access
 * \brief Use the badge's secrets in the secure element on the user's behalf:
 *        each operation needs the user's consent on firmware screens.
 *
 * Requires the manifest capability `key_access: true`; without it every call
 * returns HOST_ERR_NO_CAPABILITY. Because the capability reaches the secure
 * element, a plugin requesting it gets a second warning before its first
 * start. Firmware 0.9.2 and newer; a plugin that imports these functions does
 * not load on older firmware.
 *
 * What a plugin can do, and nothing else:
 * - list the public keys usable for an SSH login (\ref host_key_list);
 * - have an SSH publickey login signed with one of them
 *   (\ref host_key_sign, \ref host_key_sign_result);
 * - add a TOTP entry to the 2FA store (\ref host_key_totp_add), and list,
 *   change and delete the entries it added (\ref host_key_totp_list,
 *   \ref host_key_totp_edit, \ref host_key_totp_delete).
 * It cannot create, import, export, change or delete a key, reach a 2FA
 * entry it did not add, or read a 2FA secret or code, and it never sees a PIN.
 *
 * Consent flow, common to every request (host_key_sign, host_key_totp_add,
 * host_key_totp_edit, host_key_totp_delete):
 * - Only the foreground plugin of the unlocked badge may start a request,
 *   with its own view on top (HOST_ERR_BUSY otherwise).
 * - The call only queues the request. The firmware asks the user on its own
 *   screen once no modal is open, with a full panel refresh, and takes Y from
 *   the badge keypad only after the panel shows it. The screen names what is
 *   asked and the plugin (name and id). After Y it asks for the PIN where the
 *   operation needs one; the PIN goes to a firmware PIN view only.
 * - One request at a time over all plugins and all operations.
 * - The outcome fires `plugin_on_action(action_id, 0, status)` with a
 *   HOST_KEY_STATUS_* status. A request ends without outcome and without an
 *   action when the plugin leaves the foreground; the badge lock and a USB
 *   FIDO2 or OpenPGP touch request waiting for the user cancel it, and each
 *   screen times out after 90 s.
 * - After an outcome other than OK, requests of a plugin with the same id are
 *   refused with HOST_ERR_COOLDOWN for 10 s, also across a restart.
 *
 * SSH login: the keys are the OpenPGP AUT key when it is an Ed25519 key (the
 * key gpg-agent offers to ssh over the USB card) and the FIDO2 resident
 * credentials whose application (rpId) starts with "ssh:" (made with
 * `ssh-keygen -t ed25519-sk -O resident` or `-t ecdsa-sk -O resident`). The
 * list holds public data only (no credential id, no user handle) and is
 * handed out without asking the user. \ref host_key_sign signs nothing but an
 * SSH publickey userauth request (RFC 4252 section 7) naming the chosen key;
 * any other data returns HOST_ERR_INVALID_ARG and shows nothing. The screen
 * shows the key and "SSH login as" the user; it binds the user and the key,
 * not the server, since the session id is opaque. The PIN is OpenPGP PW1 for
 * the AUT key (its shared retry counter; after a wrong PW1 it asks again
 * within the same request) and the badge PIN for a FIDO2 credential that needs
 * user verification (credProtect userVerificationRequired or alwaysUv). Read
 * the signature once with \ref host_key_sign_result.
 *
 * TOTP entries: the add, edit and delete calls check their input at the call;
 * the screen shows the account and the issuer (the new ones for an edit), and
 * the badge PIN is always asked. The entries go into the same store as entries
 * made in the 2FA menu, the secrets into the secure element. A plugin owns the
 * entries it added until the user changes or deletes one in the 2FA menu or
 * over USB, or uninstalls the plugin; its own edits keep the ownership.
 * \{
 */

#define HOST_KEY_SRC_GPG_AUT  0  /**< OpenPGP authentication key */
#define HOST_KEY_SRC_PIV_9A   1  /**< Reserved: never listed */
#define HOST_KEY_SRC_FIDO2    2  /**< FIDO2 resident credential, application "ssh:..." */

#define HOST_KEY_ALG_ED25519     0  /**< ssh-ed25519 */
#define HOST_KEY_ALG_P256        1  /**< Reserved: never listed */
#define HOST_KEY_ALG_RSA         2  /**< Reserved: never listed */
#define HOST_KEY_ALG_SK_ED25519  3  /**< sk-ssh-ed25519@openssh.com */
#define HOST_KEY_ALG_SK_P256     4  /**< sk-ecdsa-sha2-nistp256@openssh.com */

#define HOST_KEY_PUB_MAX   65  /**< Public key bytes: Ed25519 32, P-256 65 (0x04 || X || Y) */
#define HOST_KEY_APP_MAX   64  /**< Application buffer including the NUL */
#define HOST_KEY_LIST_MAX  33  /**< Most keys host_key_list reports: 1 OpenPGP + 32 FIDO2 */
#define HOST_KEY_MSG_MAX   512 /**< Longest data host_key_sign accepts */

/* Outcome of a request (plugin_on_action user_data, host_key_sign_result). */
#define HOST_KEY_STATUS_OK           0  /**< Done: signed, or the entry stored */
#define HOST_KEY_STATUS_DECLINED     1  /**< The user answered N */
#define HOST_KEY_STATUS_CANCELLED    2  /**< PIN entry cancelled, badge locked, plugin left the foreground */
#define HOST_KEY_STATUS_PIN_BLOCKED  3  /**< No PIN attempt left */
#define HOST_KEY_STATUS_TIMEOUT      4  /**< No answer within 90 s on one screen */
#define HOST_KEY_STATUS_FAILED       5  /**< Key changed or gone, signature failed, or the store refused or failed to write the entry */

typedef struct {
    uint8_t source;   /**< HOST_KEY_SRC_* */
    uint8_t algo;     /**< HOST_KEY_ALG_* */
    uint8_t pub_len;  /**< Bytes of `pubkey`: 32 or 65 */
    uint8_t reserved;
    uint8_t pubkey[HOST_KEY_PUB_MAX];  /**< Ed25519 key, or P-256 point 0x04 || X || Y */
    char    application[HOST_KEY_APP_MAX];  /**< FIDO2: application (rpId), NUL-terminated; OpenPGP: empty */
} host_key_t;

/**
 * \brief List the badge keys usable for an SSH login: the OpenPGP AUT key
 *        first (when it is Ed25519), then the FIDO2 "ssh:" resident
 *        credentials. The order is the index of \ref host_key_sign, which
 *        uses this plugin's last list. Within 1 s of the last call the same
 *        list is returned again.
 * \param out Array of `*count` entries.
 * \param count In: capacity of `out`; out: entries written (at most
 *        HOST_KEY_LIST_MAX).
 * \return HOST_OK, HOST_ERR_NO_CAPABILITY, HOST_ERR_BUSY (not the foreground
 *         plugin, the badge is locked, or a key source is busy with a USB
 *         command), HOST_ERR_INVALID_ARG.
 */
int host_key_list(host_key_t* out, size_t* count);

/**
 * \brief Start an SSH login signature with key `index` of \ref host_key_list.
 *
 * Returns at once. The firmware asks the user and fires
 * `plugin_on_action(action_id, 0, status)` when the request ended.
 * \param source HOST_KEY_SRC_* of that key, checked against the list.
 * \param index Position of the key in the list.
 * \param msg The data the SSH client signs: string session_id, byte 50
 *        (SSH_MSG_USERAUTH_REQUEST), string user, string "ssh-connection",
 *        string "publickey", boolean TRUE, string algorithm name, string
 *        public key blob, nothing after it. The algorithm name and the blob
 *        must be those of the key (see the plugin SDK docs). session_id 1-64
 *        bytes, user 1-32 printable ASCII bytes without space.
 * \param len Length of `msg`, at most HOST_KEY_MSG_MAX.
 * \param action_id Plugin action fired with the HOST_KEY_STATUS_* status.
 * \return HOST_OK (queued; the firmware asks the user once no modal is
 *         open, so a toast that ends by itself only delays the prompt),
 *         HOST_ERR_NO_CAPABILITY,
 *         HOST_ERR_BUSY (transient: not the foreground plugin with its own
 *         view under any toasts, the badge locked, a modal other than a toast
 *         or a toast that waits for a key open, a prompt holding the screen,
 *         a USB FIDO2 or OpenPGP touch request waiting for the user, or
 *         another request running),
 *         HOST_ERR_COOLDOWN (within 10 s after the last request of a plugin
 *         with this id ended without signature),
 *         HOST_ERR_INVALID_ARG (no such key in this plugin's last
 *         \ref host_key_list, or `msg` is not a login request for it).
 */
int host_key_sign(uint8_t source, uint32_t index, const uint8_t* msg, size_t len, uint32_t action_id);

/**
 * \brief Take the outcome of this plugin's finished \ref host_key_sign.
 * \param sig Receives 64 bytes on HOST_KEY_STATUS_OK: the Ed25519 signature, or
 *        for sk-ecdsa r || s (32 bytes each, big endian).
 * \param sk_flags Receives the FIDO2 flags byte (0x01 user present, 0x04 user
 *        verified); 0 for OpenPGP.
 * \param sk_counter Receives the FIDO2 signature counter; 0 for OpenPGP.
 * \return A HOST_KEY_STATUS_* status (>= 0; the outputs are written only for
 *         HOST_KEY_STATUS_OK), HOST_ERR_BUSY while the user is still asked,
 *         HOST_ERR_NOT_FOUND when this plugin has no outcome waiting,
 *         HOST_ERR_NO_CAPABILITY.
 */
int host_key_sign_result(uint8_t sig[64], uint8_t* sk_flags, uint32_t* sk_counter);

#define HOST_KEY_TOTP_SHA1    0
#define HOST_KEY_TOTP_SHA256  1
#define HOST_KEY_TOTP_SHA512  2

#define HOST_KEY_TOTP_NAME_MAX    65   /**< Label buffer including the NUL */
#define HOST_KEY_TOTP_ISSUER_MAX  33   /**< Issuer buffer including the NUL */
#define HOST_KEY_TOTP_LIST_MAX    100  /**< Most entries host_key_totp_list reports */

/** One TOTP entry the plugin owns, without its secret. */
typedef struct {
    uint32_t id;         /**< Handle for host_key_totp_edit and host_key_totp_delete */
    uint32_t period;     /**< Seconds per code */
    uint8_t  digits;
    uint8_t  algorithm;  /**< HOST_KEY_TOTP_SHA* */
    uint8_t  reserved[2];
    char     name[HOST_KEY_TOTP_NAME_MAX];
    char     issuer[HOST_KEY_TOTP_ISSUER_MAX];
} host_key_totp_t;

/**
 * \brief Ask the user to add a TOTP entry, for example from a scanned
 *        otpauth:// QR code. Returns at once (consent flow above).
 *
 * The outcome status is OK when the entry is stored, PIN_BLOCKED for the
 * badge PIN and FAILED when an entry with this label and issuer exists or the
 * store refused or failed to write it; there is no result to take.
 * \param name          Account label, 1-64 bytes UTF-8.
 * \param issuer        Issuer, 0-32 bytes; issuer and label together (with
 *                      "period/" for a period other than 30) fit 64 bytes.
 * \param secret_base32 The shared secret in Base32 (RFC 4648, padding and
 *                      lower case accepted), at most 64 bytes decoded.
 * \param digits        6-8; 0 selects 6.
 * \param period        Seconds per code; 0 selects 30.
 * \param algorithm     One of HOST_KEY_TOTP_SHA*.
 * \param action_id     Plugin action fired with the status.
 * \return HOST_OK (queued), HOST_ERR_NO_CAPABILITY, HOST_ERR_INVALID_ARG (a
 *         field out of range or an invalid secret), HOST_ERR_BUSY and
 *         HOST_ERR_COOLDOWN as for \ref host_key_sign. An entry with this
 *         label and issuer is found only after the user confirmed, and ends
 *         the request with HOST_KEY_STATUS_FAILED, so a plugin cannot probe
 *         which accounts exist.
 */
int host_key_totp_add(const char* name, const char* issuer, const char* secret_base32,
                      uint8_t digits, uint32_t period, uint8_t algorithm, uint32_t action_id);

/**
 * \brief List the TOTP entries this plugin owns, without secrets. Asks nobody.
 * \param out Array of `*count` entries.
 * \param count In: capacity of `out`; out: entries written.
 * \return HOST_OK, HOST_ERR_NO_CAPABILITY, HOST_ERR_BUSY (not the foreground
 *         plugin or the badge is locked), HOST_ERR_INVALID_ARG.
 */
int host_key_totp_list(host_key_totp_t* out, size_t* count);

/**
 * \brief Ask the user to change a TOTP entry this plugin owns. Returns at
 *        once (consent flow above). The fields are those of
 *        \ref host_key_totp_add; an empty `secret_base32` keeps the secret.
 * \param id `id` from \ref host_key_totp_list.
 * \return As host_key_totp_add, and HOST_ERR_NOT_FOUND when the plugin does
 *         not own entry `id`.
 */
int host_key_totp_edit(uint32_t id, const char* name, const char* issuer, const char* secret_base32,
                       uint8_t digits, uint32_t period, uint8_t algorithm, uint32_t action_id);

/**
 * \brief Ask the user to delete a TOTP entry this plugin owns. Returns at
 *        once (consent flow above).
 * \param id `id` from \ref host_key_totp_list.
 * \return HOST_OK (queued), HOST_ERR_NO_CAPABILITY, HOST_ERR_NOT_FOUND when
 *         the plugin does not own entry `id`, HOST_ERR_BUSY and
 *         HOST_ERR_COOLDOWN as for \ref host_key_sign.
 */
int host_key_totp_delete(uint32_t id, uint32_t action_id);

/** \} */


/**
 * \defgroup http HTTP
 * \brief Make outbound HTTP/HTTPS requests and read the buffered response in chunks.
 *
 * Opens a handle, lets you stage headers/body, performs the request, then
 * hands out the response body in chunks; the host buffers the whole body
 * (at most 1 MiB) during perform. Always close the handle when done, even
 * after errors. Requires manifest capability "http". Network descriptors are
 * shared by all plugins (HTTP connections, sockets, the listener and its
 * waiting connections) and capped below the firmware's lwIP limits; when they
 * are used up, opening returns HOST_ERR_NO_MEMORY. A kept-alive connection is
 * reused only for the same plugin and origin and closes after 10 s without a
 * request.
 * \{
 */

#define HTTP_GET    0
#define HTTP_POST   1
#define HTTP_PUT    2
#define HTTP_DELETE 3

/**
 * \brief Open an HTTP request.
 * \param method One of HTTP_GET/POST/PUT/DELETE; other values return
 *        HOST_ERR_INVALID_ARG.
 * \param url Absolute URL including scheme.
 * \param timeout_ms Timeout of each network operation (connect, send,
 *        receive); 0 selects 5 s, values above 30 s are capped at 30 s.
 * \return Handle > 0 on success, negative HostError on failure.
 */
int    host_http_open          (uint8_t method, const char* url, uint32_t timeout_ms);

/**
 * \brief Add or replace a request header before perform().
 * \param key RFC 9110 token characters only.
 * \param value No control characters except horizontal tab.
 * \return HOST_OK; HOST_ERR_INVALID_ARG for a bad name or value;
 *         HOST_ERR_NO_MEMORY beyond 16 distinct header names.
 */
int    host_http_set_header    (int handle, const char* key, const char* value);

/**
 * \brief Stage a request body before perform(). The host copies it and sets
 *        Content-Length.
 * \return HOST_OK; HOST_ERR_INVALID_ARG for a bad handle or pointer;
 *         HOST_ERR_NO_MEMORY for a body over 1 MiB or without free memory.
 */
int    host_http_set_body      (int handle, const uint8_t* body, size_t len);

/**
 * \brief Send the request and read the whole response.
 *
 * Redirects (301, 302, 303, 307, 308) are followed only to the same
 * `scheme://host[:port]`, at most 10 times; 303 continues as GET without a
 * body. Any other redirect is the response: its status and body are returned
 * and host_http_location gives its target. A GET, PUT or DELETE that fails
 * before its response on a kept-alive connection is sent once more on a new
 * connection.
 * \return HOST_OK when a complete response arrived; HOST_ERR_TIMEOUT when an
 *         operation timed out or the request was still running 60 s after
 *         the call started; HOST_ERR_NO_MEMORY when the body exceeds 1 MiB;
 *         HOST_ERR_GENERIC when the connection failed or ended before the end
 *         of the body. After a failure host_http_status still reports a
 *         status when the response headers arrived, and the body read so far
 *         stays readable.
 */
int    host_http_perform       (int handle);

/// \brief HTTP status of the response whose headers the last perform read,
/// 0 when none arrived, or HOST_ERR_INVALID_ARG for an unknown handle.
int    host_http_status        (int handle);

/**
 * \brief Copy the Location header of the last response into `out`
 *        (NUL-terminated).
 * \return Its length (0 when the response had none), HOST_ERR_NO_MEMORY when
 *         it does not fit into `out_size` bytes, HOST_ERR_INVALID_ARG for an
 *         unknown handle.
 */
int    host_http_location      (int handle, char* out, size_t out_size);

#if defined(__wasm__)
/**
 * \brief Copy the next part of the buffered response body into `buf`.
 * \return Bytes read (>= 0, 0 indicates end of response), or a negative HOST_ERR_* code.
 */
int    host_http_read_chunk    (int handle, uint8_t* buf, size_t buf_size);
#else
/**
 * \brief Copy the next part of the buffered response body into `buf`.
 * \param out_len Bytes actually read; 0 indicates end of response.
 */
int    host_http_read_chunk    (int handle, uint8_t* buf, size_t buf_size, size_t* out_len);
#endif

/// \brief Response Content-Length, or 0 when unknown / chunked.
size_t host_http_content_length(int handle);

/// \brief Release a request handle.
int    host_http_close         (int handle);

/** \} */

/**
 * \defgroup socket Socket (TCP / UDP client)
 * \brief Generic outbound byte-stream / datagram transport for plugin protocols.
 *
 * Opens a connection to a single remote endpoint, reads/writes bytes, and
 * closes the handle. Both protocols are connected: UDP fixes the peer at open
 * time, so write/read behave like the TCP path (no per-call address). Requires
 * manifest capability "socket" and an active network connection. The host owns
 * DNS resolution, timeouts, socket limits (the network descriptors shared by all
 * plugins, see \ref http; HOST_ERR_NO_MEMORY when used up), and cleanup of
 * leaked handles when a plugin unloads. Every `timeout_ms` of this group: 0
 * selects 5 s, values above 30 s are capped at 30 s.
 * \{
 */

/** \brief Protocol selector for \ref host_socket_open. */
#define HOST_SOCK_TCP  0
#define HOST_SOCK_UDP  1

/**
 * \brief Open an outbound connection to a single remote endpoint.
 * \param proto HOST_SOCK_TCP or HOST_SOCK_UDP.
 * \param host Hostname or numeric IP address.
 * \param port Remote port.
 * \param timeout_ms Connect timeout (TCP handshake; ignored for UDP).
 * \return Handle > 0 on success, negative HostError on failure.
 */
int host_socket_open(uint8_t proto, const char* host, uint16_t port, uint32_t timeout_ms);

/**
 * \brief Write bytes to the stream / send a datagram to the connected peer.
 * \return Number of bytes written, or negative HostError on failure.
 */
int host_socket_write(int handle, const uint8_t* data, size_t len, uint32_t timeout_ms);

/**
 * \brief Read bytes from the stream / receive a datagram from the connected peer.
 * \return Number of bytes read, 0 on EOF (TCP), or negative HostError on failure.
 */
int host_socket_read(int handle, uint8_t* out, size_t cap, uint32_t timeout_ms);

/// \brief Close a socket handle.
int host_socket_close(int handle);

/** \} */

/**
 * \defgroup net Inbound TCP listener (server)
 * \brief Accept inbound TCP connections on a plugin-chosen port.
 *
 * The client socket API is outbound-only; this adds the server side. The plugin
 * picks the port; the firmware binds and listens in host_net_listen, accepts on
 * the plugin tick and fires `action_id` while connections wait. The handler calls
 * \ref host_net_accept to take the next connection as a socket handle, then
 * drives it with the normal \ref host_socket_read / \ref host_socket_write /
 * \ref host_socket_close (no extra `socket` capability needed for an accepted
 * connection). Requires manifest capability "net_listen". WiFi must be up
 * (host_wifi_request) for clients to reach the badge; the listener itself binds
 * regardless and simply waits. One listener for all plugins: while one plugin
 * listens, host_net_listen of any other returns HOST_ERR_BUSY. A connection not
 * taken with host_net_accept within 5 s is closed. The listen socket is
 * transparently re-opened after a network drop across light sleep.
 * \{
 */

/// \brief Start a TCP listener on `port`; fires `action_id` while clients wait.
/// \return HOST_OK, HOST_ERR_NO_CAPABILITY, HOST_ERR_INVALID_ARG,
///         HOST_ERR_BUSY (another listener runs or the port is in use),
///         HOST_ERR_NO_MEMORY (no network descriptor left), HOST_ERR_GENERIC.
int host_net_listen(uint16_t port, uint32_t action_id);

/// \brief Take the next accepted connection as a socket handle for
///        host_socket_read/write/close.
/// \return Socket handle (>= 1), or HOST_ERR_NOT_FOUND when none is pending.
int host_net_accept(void);

/// \brief Stop the listener (pass 0 or the listening port). Closes pending
///        un-accepted connections.
/// \return HOST_OK or HOST_ERR_NOT_FOUND.
int host_net_close(uint16_t port);

/** \} */

/**
 * \defgroup lifecycle Plugin lifecycle
 * \brief Opt-in background residency.
 *
 * The `background` and `autoload` capabilities only grant permission to stay
 * resident; they do not by themselves keep the plugin loaded. A plugin must
 * call host_set_resident(true) to actually remain in the background (typically
 * in plugin_init for an autoload service, or while running for a background
 * one). Without it, the plugin is torn down when the user leaves it, and an
 * autoload plugin is unloaded right after boot init. Pass false to opt back out:
 * a plugin left in the background for its residency, or kept after a plugin
 * command, is then unloaded by the plugin tick task after its current call.
 * \{
 */

/// \brief Request (true) or drop (false) background residency. Needs the
///        `background` or `autoload` capability to have any effect.
/// \return HOST_OK, or HOST_ERR_GENERIC if called with no active plugin.
int host_set_resident(bool resident);

/** \} */

/**
 * \defgroup wifi WiFi
 * \brief Request WiFi STA mode and inspect connection state.
 *
 * The WiFi radio is shared - acquire it with \ref host_wifi_request before
 * use and release it as early as possible. Requires manifest capability
 * "wifi".
 * \{
 */

typedef struct {
    char    ssid[33];
    uint8_t bssid[6];
    int8_t  rssi;
    uint8_t channel;
    uint8_t auth_mode;
} wifi_scan_result_t;

/// \brief Request the shared WiFi radio and wait up to `timeout_ms` for join
///        (0: the badge's configured connect timeout). A join that does not
///        finish in time is stopped and returns HOST_ERR_TIMEOUT. The
///        "Connecting" toast shows, and the WiFi setup opens without a saved
///        network, only for the foreground plugin of the unlocked badge.
int     host_wifi_request    (uint32_t timeout_ms);

/// \brief Release one hold this plugin took with host_wifi_request.
///        HOST_ERR_NOT_FOUND when the plugin holds none. Unloading the plugin
///        releases its remaining holds.
int     host_wifi_release    (void);

/// \brief True when WiFi STA is associated and has an IP.
bool    host_wifi_is_connected(void);

/// \brief Copy the currently joined SSID into `out`. This and the next two
///        integer queries return HOST_ERR_NO_CAPABILITY without `wifi`.
int     host_wifi_ssid       (char* out, size_t out_size);

/// \brief Copy the current IPv4 address as dotted decimal into `out`.
int     host_wifi_ip         (char* out, size_t out_size);

/// \brief Current AP signal strength in dBm, 0 without `wifi`.
int8_t  host_wifi_rssi       (void);

/// \brief Read the station MAC address.
int     host_wifi_mac        (uint8_t out[6]);

/// \brief Start an asynchronous WiFi scan.
int     host_wifi_start_scan (void);

/// \brief True when the scan started by host_wifi_start_scan has finished.
bool    host_wifi_scan_done  (void);

/**
 * \brief Read results from the last completed scan.
 * \param count In: capacity of `out`; out: number of entries written.
 */
int     host_wifi_scan_results(wifi_scan_result_t* out, size_t* count);

/**
 * \brief Take a hold on the shared WiFi radio without joining a network.
 *
 * Switches the radio on in station mode when it is off; a connection that is
 * up or being made stays. Scans and FTM sessions need the radio on. Release
 * with \ref host_wifi_release like a hold from \ref host_wifi_request;
 * unloading the plugin releases it.
 * \return HOST_OK; HOST_ERR_NO_CAPABILITY without "wifi"; HOST_ERR_GENERIC
 *         if the radio did not start.
 */
int     host_wifi_request_radio(void);

/**
 * \brief Start an asynchronous scan of one channel (0: all channels).
 *
 * Like \ref host_wifi_start_scan; a single 2.4 GHz channel (1..14) ends in a
 * fraction of the time of a full scan. Read the results with
 * \ref host_wifi_scan_results.
 */
int     host_wifi_start_scan_channel(uint8_t channel);

/** \brief FTM session state, see host_ftm_result_t::status. */
#define HOST_FTM_IDLE     0  /**< No session started. */
#define HOST_FTM_PENDING  1  /**< The session runs. */
#define HOST_FTM_OK       2  /**< The responder answered with valid measurements. */
#define HOST_FTM_FAILED   3  /**< No response, rejected or no valid measurement. */

/** \brief Outcome of the last FTM session, see \ref host_wifi_ftm_result. */
typedef struct {
    uint8_t  status;     /**< HOST_FTM_*. */
    int8_t   rssi;       /**< Mean RSSI of the measurement frames in dBm. */
    uint8_t  frames;     /**< Measurement frames received. */
    uint8_t  reserved;
    uint32_t dist_cm;    /**< Estimated one-way distance in cm. Body shadowing
                              and multipath make it read long, never short. */
} host_ftm_result_t;

/**
 * \brief Start a soft-AP that answers WiFi FTM (IEEE 802.11mc) requests.
 *
 * The AP has the visible `ssid`, a random BSSID per start, a password nobody
 * learns and admits no client in practice; FTM needs no association. Needs a
 * radio hold (\ref host_wifi_request_radio or \ref host_wifi_request); with
 * a station link the AP shares its channel. One responder per badge; it stops
 * with \ref host_wifi_ftm_responder_stop or when the plugin unloads.
 * \param ssid Visible SSID, 1..32 bytes.
 * \param bssid_out Receives the BSSID (6 bytes).
 * \param channel_out Receives the primary channel.
 * \return HOST_OK; HOST_ERR_INVALID_ARG; HOST_ERR_NO_CAPABILITY without
 *         "wifi"; HOST_ERR_BUSY if a responder runs; HOST_ERR_GENERIC if the
 *         radio is off or the driver refused.
 */
int     host_wifi_ftm_responder_start(const char* ssid, uint8_t* bssid_out, uint8_t* channel_out);

/// \brief Stop the responder this plugin started. HOST_ERR_NOT_FOUND if none.
int     host_wifi_ftm_responder_stop(void);

/**
 * \brief Start one FTM session against a responder; returns at once.
 *
 * Needs the radio on (\ref host_wifi_request_radio). Poll
 * \ref host_wifi_ftm_result until the status leaves HOST_FTM_PENDING; one
 * session takes about one second.
 * \param bssid BSSID of the responder (6 bytes).
 * \param channel Primary channel of the responder.
 * \param frames Measurement frames: 0 (default), 16, 24, 32 or 64.
 * \return HOST_OK; HOST_ERR_INVALID_ARG; HOST_ERR_NO_CAPABILITY without
 *         "wifi"; HOST_ERR_GENERIC if the radio is off or the driver refused.
 */
int     host_wifi_ftm_start(const uint8_t* bssid, uint8_t channel, uint8_t frames);

/// \brief Read the outcome of the last FTM session.
int     host_wifi_ftm_result(host_ftm_result_t* out);

/** \} */

/**
 * \defgroup ble BLE
 * \brief Bluetooth Low Energy peripheral and central operations.
 *
 * Plugins with the `ble` capability can publish a GATT service as a
 * peripheral and scan and talk to remote devices as a central. Plugin
 * characteristics are readable and writable only over an encrypted,
 * authenticated link (the peer pairs with the badge first); notifications
 * and indications reach only subscribers on such a link to a bonded peer.
 * The central role belongs to the plugin that called host_ble_connect until
 * it unloads; the central functions taking a `conn` act only on the link it
 * opened and return HOST_ERR_NOT_FOUND for any other handle.
 * \{
 */

/* GATT characteristic property flags (BLE Core Spec Vol 3, Part G, 3.3.1.1). */
#define BLE_PROP_READ          0x02
#define BLE_PROP_WRITE_NO_RSP  0x04
#define BLE_PROP_WRITE         0x08
#define BLE_PROP_NOTIFY        0x10
#define BLE_PROP_INDICATE      0x20

/** \brief One characteristic of a plugin GATT service (peripheral role). */
typedef struct {
    uint8_t  uuid[16];        /**< 128-bit characteristic UUID. */
    uint8_t  properties;      /**< BLE_PROP_* bitmask. */
    uint8_t  reserved[3];
    uint32_t write_action_id; /**< Action fired on each inbound write (0 = none). */
    uint32_t char_handle;     /**< OUT: handle for notify / indicate / consume_write. */
} ble_char_def_t;

/** \brief A plugin GATT service definition (peripheral role). Always primary. */
typedef struct {
    uint8_t  uuid[16];        /**< 128-bit primary service UUID. */
    uint8_t  num_chars;       /**< Number of entries in the chars array (1..6). */
    uint8_t  reserved[3];
    uint32_t service_handle;  /**< OUT: handle for unregister. */
} ble_service_def_t;

/** \brief One device from a central scan. */
typedef struct {
    uint8_t addr[6];
    uint8_t addr_type;        /**< 0 = public, 1 = random. */
    int8_t  rssi;
    char    name[32];
} ble_scan_result_t;

/** \brief One characteristic discovered on a connected peer (central role). */
typedef struct {
    uint8_t  uuid[16];
    uint16_t value_handle;
    uint8_t  properties;      /**< BLE_PROP_* bitmask. */
    uint8_t  reserved;
} ble_remote_char_t;

/* --- State (read-only) --- */

/// \brief True when the BLE stack is initialised and advertising or connectable.
bool    host_ble_is_enabled       (void);

/// \brief Read the local BLE MAC address, least significant byte first like
///        ble_scan_result_t.addr. HOST_ERR_NO_CAPABILITY without `ble`.
int     host_ble_mac              (uint8_t out[6]);

/// \brief Copy the local BLE device name into `out`. HOST_ERR_NO_CAPABILITY without `ble`.
int     host_ble_device_name      (char* out, size_t out_size);

/// \brief Signal strength of the active BLE link in dBm, or 0 when idle or without `ble`.
int8_t  host_ble_rssi             (void);

/* --- Peripheral (GATT server) --- */

/**
 * \brief Register the plugin's GATT service and its characteristics.
 *
 * Fills `def->service_handle` and each `chars[i].char_handle`. The service UUID
 * must be listed in the manifest's `ble_service_uuids`, must not be a Bluetooth
 * SIG 16-bit UUID or a system service, and a plugin service slot must be free
 * (HOST_ERR_NO_CAPABILITY for a UUID, HOST_ERR_BUSY for the slot).
 * With Bluetooth on, the BLE stack restarts to add the service and every BLE
 * connection drops. A new definition replaces the plugin's registered service;
 * registering that same service again keeps it running and only takes the new
 * `write_action_id` values.
 * \param def       Service definition; `service_handle` is written back.
 * \param chars     Characteristic array; `char_handle` is written back per entry.
 * \param num_chars Number of characteristics (1..6).
 */
int     host_ble_register_service (ble_service_def_t* def,
                                   ble_char_def_t* chars, uint32_t num_chars);

/// \brief Tear down the plugin's registered GATT service. With Bluetooth on,
///        the BLE stack restarts and every BLE connection drops.
int     host_ble_unregister_service(uint32_t service_handle);

/// \brief Notify every subscriber on a secure bonded link of a value on one
///        of the plugin's characteristics. `len` is at most 65535
///        (HOST_ERR_INVALID_ARG above); HOST_ERR_GENERIC when no subscriber
///        received it.
int     host_ble_send_notification(uint32_t char_handle, const uint8_t* data, size_t len);

/// \brief Indicate (acknowledged notify) a value on a plugin characteristic to
///        every subscriber on a secure bonded link that confirmed its previous
///        indication. `len` is at most 65535 (HOST_ERR_INVALID_ARG above);
///        HOST_ERR_GENERIC when no subscriber received it.
int     host_ble_send_indication  (uint32_t char_handle, const uint8_t* data, size_t len);

/**
 * \brief Pull the next queued inbound write for `char_handle`.
 *
 * Call from the characteristic's `write_action_id` handler; the action fires
 * with `idx` set to the characteristic handle and `user_data` to the
 * connection handle.
 * \return Bytes copied (>= 0), or a negative HOST_ERR_* code.
 */
int     host_ble_consume_write    (uint32_t char_handle, uint8_t* buf, size_t buf_size);

/* --- Central (GATT client) --- */

/// \brief Start a central scan for `duration_ms` milliseconds; the badge keeps
///        advertising meanwhile.
int     host_ble_scan_start       (uint32_t duration_ms);

/// \brief True when the scan started by host_ble_scan_start() has finished.
bool    host_ble_scan_done        (void);

/**
 * \brief Read results from the last central scan.
 * \param count In: capacity of `out`; out: entries written.
 */
int     host_ble_scan_results     (ble_scan_result_t* out, size_t* count);

/**
 * \brief Connect to a peer and take the central role. Completion arrives as a
 *        BLE_CONNECTED event; read the resulting handle with
 *        host_ble_conn_handle().
 * \return HOST_OK; HOST_ERR_BUSY when another plugin holds the central role or
 *         the caller's link is still up; HOST_ERR_NO_MEMORY when the BLE
 *         listener tables are full; HOST_ERR_NO_CAPABILITY for a peer the
 *         badge itself is paired with (host, paired device, known badge).
 */
int     host_ble_connect          (const uint8_t addr[6], uint8_t addr_type);

/// \brief Handle of the link the caller opened with host_ble_connect, or 0
///        while it is not up.
uint32_t host_ble_conn_handle     (void);

/**
 * \brief Identity address of the peer on the caller's link `conn`.
 * \param addr_out      Receives the 6-byte address, same byte order as ble_scan_result_t.
 * \param addr_type_out Receives the address type (0 = public, 1 = random).
 * \return HOST_OK, or HOST_ERR_NOT_FOUND when `conn` is not the caller's open link.
 */
int     host_ble_conn_peer        (uint32_t conn, uint8_t addr_out[6], uint8_t* addr_type_out);

/// \brief Disconnect the caller's link (HOST_ERR_NOT_FOUND for any other handle).
int     host_ble_disconnect       (uint32_t conn);

/**
 * \brief Discover the characteristics of one service on a connected peer.
 *        Completion fires `action_id`; read entries with host_ble_consume_discovery().
 */
int     host_ble_discover         (uint32_t conn, const uint8_t uuid[16], uint32_t action_id);

/**
 * \brief Pull discovered characteristics after a discovery action fires.
 * \param count In: capacity of `out`; out: entries written.
 */
int     host_ble_consume_discovery(ble_remote_char_t* out, size_t* count);

/**
 * \brief Start reading a peer characteristic by value handle. Completion fires
 *        `action_id`; read the value with host_ble_consume_read().
 */
int     host_ble_read_char        (uint32_t conn, uint16_t value_handle, uint32_t action_id);

/**
 * \brief Pull the value delivered by the last read action.
 * \return Bytes copied (>= 0), or a negative HOST_ERR_* code.
 */
int     host_ble_consume_read     (uint8_t* buf, size_t buf_size);

/// \brief Write a value to a peer characteristic by value handle.
///        `len` is at most 65535 (HOST_ERR_INVALID_ARG above).
int     host_ble_write_char       (uint32_t conn, uint16_t value_handle,
                                   const uint8_t* data, size_t len, uint8_t with_response);

/**
 * \brief Subscribe to notifications on a peer characteristic (by CCCD handle).
 *        Each notification fires `action_id`; read it with
 *        host_ble_consume_notification(). Low-level variant: the caller must
 *        already know the CCCD handle. Prefer \ref host_ble_subscribe_char,
 *        which resolves the CCCD via descriptor discovery.
 */
int     host_ble_subscribe        (uint32_t conn, uint16_t cccd_handle, uint32_t action_id);

/**
 * \brief Subscribe to notifications on a peer characteristic by VALUE handle.
 *
 * Discovers the characteristic's CCCD descriptor host-side and writes it
 * (falling back to value_handle + 1 when the peer exposes no 0x2902).
 * Call after host_ble_discover() on the same connection - the last discovered
 * service bounds the descriptor search. Each notification fires `action_id`;
 * read it with host_ble_consume_notification().
 */
int     host_ble_subscribe_char   (uint32_t conn, uint16_t value_handle, uint32_t action_id);

/**
 * \brief Pull the next queued inbound notification.
 * \param value_handle_out Receives the source characteristic value handle.
 * \return Bytes copied (>= 0), or a negative HOST_ERR_* code.
 */
int     host_ble_consume_notification(uint16_t* value_handle_out, uint8_t* buf, size_t buf_size);

/**
 * \brief Usable ATT payload of the caller's link (negotiated MTU - 3).
 * \param conn Connection handle from host_ble_conn_handle().
 * \return Payload bytes per write/notification, or 0 when `conn` is not the
 *         caller's open link.
 */
uint16_t host_ble_get_mtu         (uint32_t conn);

/**
 * \brief Register an action fired on every completed central write.
 *
 * Fires `plugin_on_action(action_id, attr_handle, status)` per completed
 * write (both with-response completions and CCCD writes; status 0 = success).
 * Use it to pace chunked transfers instead of writing blind. Pass 0 to
 * unregister. Only the plugin holding the central role may call it
 * (HOST_ERR_NOT_FOUND otherwise).
 */
int     host_ble_on_write_complete(uint32_t action_id);

/**
 * \brief Whether a device of the last central scan is a badge: its
 *        advertising carries the badge-to-badge transfer service (beacon).
 * \param addr 6-byte address from ble_scan_result_t.addr.
 * \return 1 for a badge, 0 for another device; HOST_ERR_INVALID_ARG;
 *         HOST_ERR_NO_CAPABILITY without "ble"; HOST_ERR_NOT_FOUND if the
 *         address is not in the last scan results.
 */
int     host_ble_scan_is_badge(const uint8_t* addr);

/** \brief One advertising packet of the tracked device, see \ref host_ble_track_samples. */
typedef struct {
    int8_t   rssi;        /**< Signal strength in dBm. */
    uint8_t  reserved[3];
    uint32_t age_ms;      /**< Time since the packet arrived. */
} ble_rssi_sample_t;

/**
 * \brief Record the RSSI of every advertising packet from one address.
 *
 * Samples are taken during any scan (\ref host_ble_scan_start, background
 * searches) and also when the scan result list is full. One tracked address
 * per badge; it stops with \ref host_ble_track_stop or when the plugin
 * unloads.
 * \param addr 6-byte address, same byte order as ble_scan_result_t.addr.
 * \return HOST_OK; HOST_ERR_INVALID_ARG; HOST_ERR_NO_CAPABILITY without
 *         "ble"; HOST_ERR_BUSY if another plugin tracks.
 */
int     host_ble_track_start(const uint8_t* addr);

/// \brief Stop tracking. HOST_ERR_NOT_FOUND if this plugin tracks nothing.
int     host_ble_track_stop(void);

/**
 * \brief Take the samples recorded since the last call, oldest first.
 *
 * The badge keeps the newest 32; older ones are dropped.
 * \param count In: capacity of `out`; out: number of entries written.
 * \return HOST_OK; HOST_ERR_INVALID_ARG; HOST_ERR_NO_CAPABILITY;
 *         HOST_ERR_NOT_FOUND if this plugin tracks nothing.
 */
int     host_ble_track_samples(ble_rssi_sample_t* out, size_t* count);

/** \} */

/**
 * \defgroup nvs NVS (plugin-namespaced)
 * \brief Persistent key/value storage scoped to the calling plugin.
 *
 * Keys live in the plugin's NVS namespace: `plg_<id>` (cut to 15 characters),
 * or the manifest's `nvs_namespace`, which must start with that prefix. Two
 * installed plugins with the same namespace do not start. Uninstalling the
 * plugin wipes its namespace.
 * A blob holds at most 64 KiB and a namespace at most 160 KiB of NVS entries
 * (32 bytes each, including entry headers). An overwrite counts the old and
 * the new copy until it completes. Writes past these limits return
 * HOST_ERR_NO_MEMORY.
 * \{
 */

#if defined(__wasm__)
/**
 * \brief Read a binary blob from NVS.
 * \param buf_size Capacity of `buf`.
 * \return Bytes read (>= 0), or a negative HOST_ERR_* code.
 */
int host_nvs_get_blob (const char* key, uint8_t* buf, size_t buf_size);
#else
/**
 * \brief Read a binary blob from NVS.
 * \param len In: capacity of `buf`; out: bytes actually read.
 */
int host_nvs_get_blob (const char* key, uint8_t* buf, size_t* len);
#endif

/// \brief Write a binary blob to NVS.
int host_nvs_set_blob (const char* key, const uint8_t* buf, size_t len);

/// \brief Read a uint32 value.
int host_nvs_get_u32  (const char* key, uint32_t* out);

/// \brief Write a uint32 value.
int host_nvs_set_u32  (const char* key, uint32_t value);

/// \brief Read a NUL-terminated string. \return HOST_OK (not a length) or a
///        negative HOST_ERR_* code.
int host_nvs_get_str  (const char* key, char* buf, size_t buf_size);

/// \brief Write a NUL-terminated string.
int host_nvs_set_str  (const char* key, const char* value);

/// \brief Delete a single key.
int host_nvs_erase    (const char* key);

/// \brief Erase every key in the plugin's namespace.
int host_nvs_erase_all(void);

/**
 * \brief Enumerate the keys in the plugin's namespace.
 *
 * Each key is followed by '\n'. Only keys that fit entirely into `out` are
 * written; the reported length always covers the complete list, so a caller
 * can retry with a larger buffer when it exceeds the capacity.
 * \param out_len In: capacity of `out`; out: bytes the complete list needs.
 */
int host_nvs_list_keys(char* out, size_t* out_len);

/** \} */

/**
 * \defgroup vfat vFAT file storage (plugin-sandboxed)
 * \brief Sandboxed file access on the plugins FAT partition.
 *
 * Each plugin can only touch files in its own private folder; the host builds
 * and confines every path. Requires the `vfat` capability. `name` is a bare
 * filename: characters [A-Za-z0-9._-], no path separators, no leading dot,
 * at most 64 bytes. A file holds at most 128 KiB and the folder at most
 * 512 KiB, each file counted in whole 4 KiB clusters (at least one). Writes
 * past these limits return HOST_ERR_NO_MEMORY.
 * \{
 */

/// \brief Create or overwrite `name` with `len` bytes. \return HOST_OK or HOST_ERR_*.
int host_fs_write (const char* name, const uint8_t* data, size_t len);

#if defined(__wasm__)
/**
 * \brief Read `name` into `buf`.
 * \param buf_size Capacity of `buf`.
 * \return Bytes read (>= 0), HOST_ERR_NOT_FOUND, or another negative HOST_ERR_*.
 */
int host_fs_read  (const char* name, uint8_t* buf, size_t buf_size);
#else
/**
 * \brief Read `name` into `buf`.
 * \param len In: capacity of `buf`; out: bytes actually read.
 * \return HOST_OK, HOST_ERR_NOT_FOUND, or another HOST_ERR_*.
 */
int host_fs_read  (const char* name, uint8_t* buf, size_t* len);
#endif

/// \brief Delete `name`. \return HOST_OK or HOST_ERR_NOT_FOUND.
int host_fs_remove(const char* name);

#if defined(__wasm__)
/// \brief Byte size of `name`. \return Size (>= 0) or HOST_ERR_NOT_FOUND.
int host_fs_size  (const char* name);
#else
/// \brief Write the byte size of `name` to `*out`. \return HOST_OK or HOST_ERR_NOT_FOUND.
int host_fs_size  (const char* name, size_t* out);
#endif

#if defined(__wasm__)
/**
 * \brief Enumerate the plugin's own files.
 *
 * Each name is followed by '\n'. Only names that fit entirely into `out` are
 * written; the returned length always covers the complete list.
 * \param out_size Capacity of `out`.
 * \return Bytes the complete list needs (>= 0), or a negative HOST_ERR_* code.
 */
int host_fs_list  (char* out, size_t out_size);
#else
/**
 * \brief Enumerate the plugin's own files.
 *
 * Each name is followed by '\n'. Only names that fit entirely into `out` are
 * written; the reported length always covers the complete list.
 * \param out_len In: capacity of `out`; out: bytes the complete list needs.
 */
int host_fs_list  (char* out, size_t* out_len);
#endif

/**
 * \brief Open one of the plugin's own files in a scrollable on-screen text
 *        viewer (same as opening the file in the vFAT explorer). Useful for a
 *        bundled readme / help page. \return HOST_OK or a HOST_ERR_* code;
 *        HOST_ERR_BUSY unless the caller is the foreground plugin of an
 *        unlocked badge.
 */
int host_fs_view  (const char* name);

/**
 * \brief Decode and show one of the plugin's own image files (PNG/JPEG) on the
 *        e-paper, dithered and scaled to fit. \return HOST_OK or a HOST_ERR_* code;
 *        HOST_ERR_BUSY as for \ref host_fs_view.
 */
int host_fs_view_image  (const char* name);

/**
 * \brief Render and show one of the plugin's own Markdown files in the
 *        scrollable text viewer. Links follow the rule of
 *        \ref host_ui_view_markdown. \return HOST_OK or a HOST_ERR_* code;
 *        HOST_ERR_BUSY as for \ref host_fs_view.
 */
int host_fs_view_markdown  (const char* name);

/** \} */

/**
 * \defgroup ui_views UI - Views
 * \brief Push prebuilt UI views onto the system view stack.
 *
 * Plugins drive the UI by pushing high-level views (toasts, lists, T9
 * inputs, sliders, ...) and reacting to action callbacks. Input results
 * are read back with \ref host_ui_consume_input_text or
 * \ref host_ui_consume_input_int.
 *
 * Only the foreground plugin of an unlocked badge uses the UI: for any other
 * caller every function of this group returns HOST_ERR_BUSY and changes
 * nothing. The exception is \ref host_ui_push_toast and
 * \ref host_ui_push_message: a background plugin may show them on the
 * unlocked badge, prefixed with its plugin name. On the locked badge nothing
 * shows, and locking the badge closes the plugin UI.
 * \{
 */

typedef struct {
    const char* label;
    uint8_t     icon;
    bool        icon_disabled;
    uint32_t    item_id;
} ui_item_t;

/* CP437 glyph codes routed straight to Adafruit-GFX. cdc_log + plugin SDKs
 * mirror these. UI_ICON_NONE renders a default bullet point. */
#define UI_ICON_NONE            0
#define UI_ICON_SUCCESS         2
#define UI_ICON_ERROR           1
#define UI_ICON_HEART           3    /* favorite                           */
#define UI_ICON_DIAMOND         4
#define UI_ICON_CLUB            5
#define UI_ICON_SPADE           6
#define UI_ICON_BULLET          7
#define UI_ICON_INVERSE_BULLET  8    /* remove / delete                    */
#define UI_ICON_CIRCLE          9    /* info / hollow circle               */
#define UI_ICON_INVERSE_CIRCLE  0x0A
#define UI_ICON_MALE            0x0B
#define UI_ICON_FEMALE          0x0C
#define UI_ICON_MUSIC           0x0D
#define UI_ICON_NOTES           0x0E /* scene / playlist                   */
#define UI_ICON_SUN             0x0F /* brightness / light                 */
#define UI_ICON_PLAY            0x10 /* action / switch / submenu          */
#define UI_ICON_REVERSE_PLAY    0x11 /* back                               */
#define UI_ICON_UPDOWN          0x12 /* cover / vertical adjust            */
#define UI_ICON_ALERT           0x13 /* double exclamation                 */
#define UI_ICON_PARAGRAPH       0x14
#define UI_ICON_SECTION         0x15
#define UI_ICON_BAR             0x16 /* sensor / list / count              */
#define UI_ICON_UPDOWN_BAR      0x17
#define UI_ICON_ARROW_UP        0x18
#define UI_ICON_ARROW_DOWN      0x19
#define UI_ICON_ARROW_RIGHT     0x1A
#define UI_ICON_ARROW_LEFT      0x1B
#define UI_ICON_ANGLE           0x1C
#define UI_ICON_LEFTRIGHT       0x1D
#define UI_ICON_TRIANGLE_UP     0x1E
#define UI_ICON_TRIANGLE_DOWN   0x1F

/* Semantic aliases. Plugins are free to use either the CP437 name or
 * a semantic one - they map to the same byte. */
#define UI_ICON_INFO    UI_ICON_CIRCLE
#define UI_ICON_TASK    UI_ICON_PLAY
#define UI_ICON_REMOVE  UI_ICON_INVERSE_BULLET
#define UI_ICON_LIGHT   UI_ICON_SUN
#define UI_ICON_COVER   UI_ICON_UPDOWN
#define UI_ICON_SENSOR  UI_ICON_BAR
#define UI_ICON_SWITCH  UI_ICON_PLAY
#define UI_ICON_SCENE   UI_ICON_NOTES
#define UI_ICON_BACK    UI_ICON_REVERSE_PLAY

/// \brief Show a transient toast overlay.
///        The text wraps at word boundaries and the box grows up to the panel
///        height; text that does not fit ends with "...".
///        Also from a background plugin while the badge is unlocked; the host
///        then prefixes the text with "<plugin name>: ". HOST_ERR_BUSY on the
///        locked badge and while a firmware confirmation or PIN entry is open
///        (the toast is not shown).
int host_ui_push_toast      (const char* text, uint8_t icon, uint16_t duration_ms);

/// \brief Show a blocking message view that auto-dismisses after `duration_ms`
///        (at most 65535 ms; longer values are capped). Same rules as
///        \ref host_ui_push_toast.
int host_ui_push_message    (const char* text, uint8_t icon, uint32_t duration_ms);

/**
 * \brief Show a Y/N confirmation. Only while one of the plugin's own views or
 *        modals is on top and nobody else holds the view stack exclusively
 *        (HOST_ERR_BUSY otherwise).
 * \param action_id Fired with user_data = 1 on Y, user_data = 0 on N (idx unused).
 */
int host_ui_push_confirm    (const char* text, uint8_t icon, uint32_t action_id);

/// \brief Show a scrollable info screen with title and body. A new info
///        screen replaces the plugin's previous one.
int host_ui_push_info       (const char* title, const char* body);

/**
 * \brief Decode and show an image (PNG/JPEG) from an in-memory buffer, dithered.
 *        No capability required; the buffer is bounds-checked.
 * \param data Encoded image bytes.
 * \param len Byte length (rejected above 512 KB).
 */
int host_ui_view_image      (const uint8_t* data, uint32_t len);

/**
 * \brief Render and show Markdown from an in-memory (UTF-8) buffer.
 *        No capability required; the buffer is bounds-checked. A URL link is
 *        selectable only with the `http` capability, an image link only with
 *        the `vfat` capability and a bare file name of the plugin's own
 *        folder; every other link shows as plain text.
 * \param data Markdown bytes.
 * \param len Byte length (truncated at ~64 KB).
 */
int host_ui_view_markdown   (const uint8_t* data, uint32_t len);

/**
 * \brief Open a URL in the badge browser (enters the browser and loads it).
 *        Requires the `http` capability. \return HOST_OK, HOST_ERR_INVALID_ARG,
 *        HOST_ERR_NO_CAPABILITY, or HOST_ERR_NOT_SUPPORTED when the browser
 *        module is not present.
 * \param url Target URL (UTF-8, NUL-terminated).
 */
int host_browser_open       (const char* url);

/**
 * \brief Show a context menu. At most 8 items (ContextMenuView::MAX_ITEMS); the
 *        menu is scrollable and shows 4 at a time.
 * \param select_action_id Fired on selection with idx = selected item position
 *        (0-based) and user_data = items[i].item_id.
 * \return HOST_OK, HOST_ERR_INVALID_ARG when count is 0 or greater than the
 *         8-item limit (plugins must keep menus within that limit), or
 *         HOST_ERR_BUSY unless one of the plugin's own views or modals is on top
 *         and nobody else holds the view stack exclusively.
 */
int host_ui_push_context_menu(const char* title, const ui_item_t* items, uint16_t count,
                              uint32_t select_action_id);

/**
 * \brief Show a T9-style text entry.
 * \param initial Pre-filled text, or NULL/empty for blank.
 * \param max_len Maximum text length in UTF-8 bytes, at most 320.
 * \param action_id Fired on both outcomes; the view pops itself before it
 *        fires. On confirm: user_data = 1, idx = entered text length, read the
 *        text via host_ui_consume_input_text. On cancel: user_data = 0, idx = 0
 *        and no text is pending (host_ui_consume_input_text returns nothing).
 */
int host_ui_push_t9_input   (const char* title, const char* initial,
                             uint16_t max_len, uint32_t action_id);

/**
 * \brief Show a password entry (masked T9). Characters show as '*' except the
 *        one still cycling; a long press on Y toggles the clear-text view.
 * \param initial Pre-filled text, or NULL/empty for blank.
 * \param max_len Maximum text length in UTF-8 bytes, at most 320.
 * \param action_id Same contract as host_ui_push_t9_input: confirm fires with
 *        user_data = 1 and idx = text length; cancel fires with user_data = 0.
 */
int host_ui_push_password   (const char* title, const char* initial,
                             uint16_t max_len, uint32_t action_id);

/**
 * \brief Show a numeric PIN entry with masked digits. It is not tied to the
 *        badge PIN and its counters: it accepts any entry of at least one
 *        digit and leaves the check to the plugin.
 * \param max_len Number of digit places, at most 8.
 * \param max_attempts Wrong PINs before the entry locks out, 0 for
 *        unlimited. With a limit the view shows the attempts left.
 * \param action_id On confirm fires with user_data = 1 and idx = PIN length
 *        (read the digits with host_ui_consume_input_text); the view stays and
 *        takes no further entry until the plugin answers with
 *        host_ui_pin_entry_result. On cancel the view pops itself and fires
 *        user_data = 0. After the last allowed wrong PIN it pops itself and
 *        fires user_data = 2.
 */
int host_ui_push_pin_entry  (const char* title, uint8_t max_len, uint8_t max_attempts,
                             uint32_t action_id);

/**
 * \brief Answer the last confirmed entry of the PIN entry view.
 * \param correct true pops the view; false shows "Wrong PIN", counts one
 *        attempt and lets the user enter the PIN again, or locks out at the
 *        limit (see host_ui_push_pin_entry).
 * \return HOST_OK, or HOST_ERR_NOT_FOUND when no PIN entry waits for an answer.
 */
int host_ui_pin_entry_result(bool correct);

/* On confirm fires action_id with user_data = 1 (read the value via
 * host_ui_consume_input_int); on cancel fires with user_data = 0 and no value
 * pending. The view pops itself before the action fires. */
/// \brief Show an integer slider.
/// \param min Lowest value, 0 to 65534.
/// \param max Highest value, min + 1 to 65535.
/// \param init Start value, clamped to [min, max].
/// \param step Increment per key press, clamped to [1, max - min].
/// \return HOST_ERR_INVALID_ARG if title is NULL or the range is outside these bounds.
int host_ui_push_slider     (const char* title, int32_t min, int32_t max, int32_t init,
                             int32_t step, const char* unit, uint32_t action_id);

/* RGB color picker. On Y the host fires action_id with idx = packed RGB
 * (0xRRGGBB) and user_data = 1; on N it fires with user_data = 0 and no value
 * pending. The view pops itself first. Read the packed value via
 * host_ui_consume_input_int(). */
/// \brief Show an RGB color picker.
int host_ui_push_color_picker(uint8_t initial_r, uint8_t initial_g, uint8_t initial_b,
                              uint32_t action_id);

/*
 * Built-in icons: one id space, a stable contract. 0x001 to 0x0FF is the CP437
 * glyph of the built-in font with that code, named "glyph:XX" (shown at text
 * size 2, centered in 16x16; 0x00, 0x20 and 0xFF are no icon); 0x100 and up are
 * the 16x16 bitmap icons by name ("sun" = 0x100); 0 is no icon. The id table is
 * in the manifest docs, the same names as the manifest field `icon`.
 */
/// First id of the 16x16 bitmap icons; lower ids are CP437 glyphs.
#define HOST_ICON_BITMAP_BASE 0x100

/**
 * \brief Show the icon picker: the bitmap icons, then the glyphs. Firmware
 *        0.9.1 and newer.
 * \param title Title (UTF-8).
 * \param preselect Icon id selected first; an invalid id selects the first icon.
 * \param action_id On Y fires with idx = the chosen icon id and user_data = 1
 *        (also readable via host_ui_consume_input_int); on N with user_data = 0.
 *        The view pops itself before the action fires.
 * \return HOST_OK, HOST_ERR_INVALID_ARG for a NULL title, HOST_ERR_NO_MEMORY.
 */
int host_ui_push_icon_picker(const char* title, uint16_t preselect, uint32_t action_id);

/**
 * \brief Id of the built-in icon \p name ("sun", "glyph:03"). Firmware 0.9.1 and newer.
 * \return The icon id (greater than 0), or HOST_ERR_NOT_FOUND for an unknown name.
 */
int host_ui_icon_id(const char* name);

/**
 * \brief Set the count the plugin shows: a bubble on its favorite tile of the
 *        unlocked screen and in the plugin list ("99+" above 99). Firmware
 *        0.9.1 and newer.
 *
 * The firmware keeps the last count of each plugin across unloads and
 * restarts and writes it only when it changes; uninstalling the plugin
 * removes it.
 * \param count The count; 0 hides the bubble.
 * \return HOST_OK; HOST_ERR_NOT_FOUND outside a plugin call; HOST_ERR_NO_MEMORY
 *         when the counts of 16 plugins are already stored; HOST_ERR_GENERIC when
 *         the count could not be stored.
 */
int host_ui_set_count(uint16_t count);

/* On confirm fires action_id with user_data = 1 (read via
 * host_ui_consume_input_int); on cancel fires with user_data = 0. Pops first. */
/// \brief Show a date picker.
int host_ui_push_date       (const char* title, uint8_t d, uint8_t m, uint16_t y,
                             uint32_t action_id);

/* On confirm fires action_id with user_data = 1 (read via
 * host_ui_consume_input_int); on cancel fires with user_data = 0. Pops first. */
/// \brief Show a time-of-day picker.
int host_ui_push_time       (const char* title, uint8_t h, uint8_t m, uint32_t action_id);

/**
 * \brief Show a list view.
 * \param select_action_id Fired on item select with idx = selected row index
 *        and user_data = items[i].item_id.
 * \param menu_action_id Fired when the user opens the per-item context menu
 *        (same idx/user_data as select); 0 to disable.
 */
int host_ui_push_list       (const char* title, const ui_item_t* items, uint16_t count,
                             uint32_t select_action_id, uint32_t menu_action_id);

/* Replace the plugin's currently-top list view with a fresh one; that is also
 * an earlier list of the plugin that host_ui_pop revealed. Falls back to a
 * plain push when the plugin has no list on top (e.g. on first call).
 * Use this for "refresh after toggle" patterns so the view stack does not
 * grow on every action. */
/// \brief Replace the plugin's top list view in place; falls back to push when none.
int host_ui_replace_list    (const char* title, const ui_item_t* items, uint16_t count,
                             uint32_t select_action_id, uint32_t menu_action_id);

/* Override the footer hint for the plugin's current top view (list, confirm,
 * T9, pin, slider, date or time). Pass NULL or an empty string to fall back
 * to the view's default hint. The text is copied internally so the caller
 * can free it after the call returns. Returns HOST_ERR_NOT_FOUND if the top
 * view is not owned by the plugin runtime. */
/// \brief Override the footer hint of the plugin's current top view.
int host_ui_set_view_footer (const char* hint);

/// \brief Override the empty-state text shown by an empty list view.
int host_ui_set_view_empty  (const char* text);

/* Wire hide/show callbacks on the plugin's current top view. `hide_action_id`
 * fires via plugin_on_action(hide_action_id, 0, 0) when the view is covered by
 * another view or modal or leaves the view stack (Back, host_ui_pop);
 * `show_action_id` fires when it becomes visible again. Each view keeps its
 * own pair of ids; a list replaced with host_ui_replace_list keeps them. The
 * host queues these actions and delivers them in order on the next plugin
 * tick, never from inside a running plugin call; they end when the plugin
 * stops. Pass 0 for either id to leave that event unhooked. Returns
 * HOST_ERR_NOT_FOUND if the top view is not one of the plugin's own views,
 * HOST_ERR_NO_MEMORY when 8 of the plugin's views on the view stack already
 * carry hooks. */
/// \brief Register hide/show callbacks for the plugin's current top view.
int host_ui_set_view_lifecycle(uint32_t hide_action_id, uint32_t show_action_id);

/* Redraw a single row of the plugin's current top list view in place, without
 * re-pushing or fully re-rendering the list. The label, icon and item_id of
 * the given index are replaced from `item`; the new label is copied
 * internally. Only repaints when the plugin's list is the active top view and
 * the row is on screen (partial refresh). Returns HOST_ERR_NOT_FOUND if the
 * top view is not the plugin's list, HOST_ERR_INVALID_ARG on a bad index. */
/// \brief Update one list row in place (partial redraw).
int host_ui_update_list_item(uint16_t index, const ui_item_t* item);

/* Insert a new row into the plugin's current top list at `index` (later rows
 * shift down), then partial-repaint. The label is copied internally. `index`
 * is clamped to the current item count (append). Returns HOST_ERR_NOT_FOUND if
 * the top view is not the plugin's list. */
/// \brief Insert a list row at `index` (partial redraw).
int host_ui_insert_list_item(uint16_t index, const ui_item_t* item);

/* Remove the row at `index` from the plugin's current top list (later rows
 * shift up), then partial-repaint. Returns HOST_ERR_NOT_FOUND if the top view
 * is not the plugin's list, HOST_ERR_INVALID_ARG on a bad index. */
/// \brief Remove the list row at `index` (partial redraw).
int host_ui_remove_list_item(uint16_t index);

/**
 * \brief Set what speech output says for the icon of row `index` of the
 *        plugin's current top list, e.g. "unread". It replaces the firmware's
 *        text for the icon; "" says nothing for it. host_ui_update_list_item
 *        and host_ui_insert_list_item start a row with the firmware's text, so
 *        set the alt text after them. Pass text already translated
 *        (host_i18n_tr_key). Host API level 0.9.3.
 * \param alt At most HOST_UI_LIST_ALT_MAX bytes.
 * \return HOST_OK; HOST_ERR_NOT_FOUND if the top view is not the plugin's
 *         list; HOST_ERR_INVALID_ARG on a bad index, a NULL or a too long
 *         text; HOST_ERR_NO_MEMORY.
 */
int host_ui_set_list_item_alt(uint16_t index, const char* alt);

/** Longest alt text of a list row in bytes, UTF-8, without the terminator. */
#define HOST_UI_LIST_ALT_MAX 64

/// \brief Close the plugin's top modal, or else pop its top view. A system
///        toast above it (a feedback toast) stays and does not block the pop.
///        Returns HOST_ERR_BUSY when the top layer is not the plugin's (a
///        system prompt, confirmation or view) or the view stack refuses the
///        pop.
int host_ui_pop                (void);

/**
 * \brief Pop back to the plugin's first view.
 *
 * Pops every view the plugin pushed during or after plugin_on_enter, back to
 * its first view (the stack depth recorded at entry). Only the plugin's own
 * views go: a system view above them (a prompt, a PIN entry, a confirmation)
 * stays and the pops stop there. Modals and the views below the plugin are
 * untouched. No-op if the plugin pushed nothing.
 */
int host_ui_pop_to_plugin      (void);

/// \brief Redraw the plugin's top view or modal on the next render pass,
///        also under a system toast. HOST_ERR_NOT_FOUND when the top layer is
///        not the plugin's.
int host_ui_repaint            (void);

/// \brief Read text input committed by the most recent input view. The host
///        overwrites its copy once read.
int host_ui_consume_input_text (char* out, size_t out_size);

/// \brief Read integer input committed by the most recent input view.
int host_ui_consume_input_int  (int32_t* out);

/// \brief Claim exclusive UI ownership: no view is pushed or popped and no
///        modal is shown, the plugin's own included, until it is released.
///        A long press of N, the auto-lock, the N+Y rescue chord, the
///        bootloader mode and a language change release it.
int host_ui_acquire_exclusive  (void);

/// \brief Release a previously acquired exclusive UI lock.
int host_ui_release_exclusive  (void);

/**
 * \brief Arm an inactivity timer for the plugin's current view.
 *        Independent of the system auto-lock timer; fires once per idle
 *        period and re-arms when input resumes.
 * \param action_id Fired when no input arrives within `timeout_ms`.
 */
int host_ui_set_inactivity     (uint32_t timeout_ms, uint32_t action_id);

/*
 * Blink the badge backlight as a visual "look at me" signal. Count is clamped
 * to 1..10, period_ms (each off- and on-phase) to 50..1000. Use 0 for either
 * argument to take the default (2 cycles, 150 ms). Returns at once; the
 * blink runs for `2 * count * period_ms` milliseconds in the background and
 * a new call restarts it. No framebuffer ordering is involved.
 */
/**
 * \brief Blink the backlight as a visual identification signal.
 * \param count Number of on/off cycles, clamped to 1..10 (0 = default 2).
 * \param period_ms Duration of each phase, clamped to 50..1000 (0 = default 150).
 */
int host_ui_wink               (uint8_t count, uint16_t period_ms);

/** \} */

/**
 * \defgroup ui_desc UI - Speech output description
 * \brief Amend what speech output says about the plugin's own view.
 *
 * Speech output describes every plugin view without any call: a standard
 * view by its own description (list entries, input values, info text), a
 * canvas and low-level drawing by the text drawn on it, in reading order.
 * Call these functions only where that default is not enough: a secret or
 * code to read character by character, a graphic without text, a layout the
 * drawn text does not explain.
 *
 * host_ui_desc_begin() records the default description of the plugin's top
 * view or modal; host_ui_desc_get() reads it. host_ui_desc_amend() changes
 * parts of it and host_ui_desc_commit() binds the amendments to that view.
 * They apply each time the view is described, to what it shows then, until
 * the next commit for it or until it leaves the view stack. A body line is
 * addressed by its index among the body lines, counted from 0, so a redraw
 * that keeps the layout keeps the amendments; commit again after a redraw
 * that moves lines. Pass text already translated (host_i18n_tr_key); the
 * firmware words around it follow the UI language.
 *
 * Every call needs the plugin to be in the foreground of the unlocked badge
 * with one of its own views or modals on top, or the image or Markdown
 * viewer it opened (a system notice is looked through); otherwise it returns
 * HOST_ERR_NOT_FOUND. A system view, such as a
 * PIN entry, a confirmation or a firmware prompt, is never read or amended.
 * Secrets go out only spelled: amend them with UI_DESC_SPELL or
 * UI_DESC_SPELL_HEX. Every announcement of a plugin's view and every
 * host_ui_announce() starts with "Plugin <name>:" in the UI language, the
 * plugin's display name; no amendment changes it. Text is UTF-8. Host API level 0.9.3: a plugin that
 * imports these declares "host_api_level_min": "0.9.3".
 * \{
 */

/* Parts of a description */
#define UI_DESC_TITLE      0  /* the title */
#define UI_DESC_VALUE      1  /* the value: entered text, a slider value */
#define UI_DESC_TEXT       2  /* the whole body text */
#define UI_DESC_LINE       3  /* one body line, by index */
#define UI_DESC_ALT        4  /* alt text of a graphic, read after the body, and alone after a key when a commit changes it; amend only */
#define UI_DESC_KEYS       5  /* the footer keys; get only */

/* Amendments */
#define UI_DESC_REPLACE    0  /* the text replaces the part */
#define UI_DESC_DROP       1  /* the part is left out */
#define UI_DESC_SPELL      2  /* read character by character, letters with their case */
#define UI_DESC_SPELL_HEX  3  /* read character by character, as hex digits without case */

/** Longest announcement in bytes, UTF-8, without the terminator. */
#define HOST_UI_ANNOUNCE_MAX          160
/** Longest part host_ui_desc_get() writes, in bytes without the terminator. */
#define HOST_UI_DESC_TEXT_MAX         2047
/** Amendments one description edit holds. */
#define HOST_UI_DESC_AMEND_MAX        12
/** Bytes of the texts and labels of one edit's amendments together, each
 *  converted to the display text and counted with its terminator; one text
 *  or label takes at most HOST_UI_DESC_AMEND_BYTES - 1 bytes, UTF-8. */
#define HOST_UI_DESC_AMEND_BYTES      768
/** Shortest time between two announcements of a plugin, in milliseconds. */
#define HOST_UI_ANNOUNCE_INTERVAL_MS  1000

/**
 * \brief Start a description edit of the plugin's top view or modal from its
 *        default description. Drops an edit not committed.
 * \return Number of body lines (>= 0); HOST_ERR_NOT_FOUND when the top layer
 *         is not the plugin's own; HOST_ERR_BUSY when the screen stays busy.
 */
int host_ui_desc_begin  (void);

/**
 * \brief Read a part of the default description recorded by
 *        host_ui_desc_begin().
 * \param part UI_DESC_TITLE, UI_DESC_VALUE, UI_DESC_TEXT (every body line,
 *        each ending in '\n'), UI_DESC_LINE or UI_DESC_KEYS.
 * \param index Body line for UI_DESC_LINE, counted from 0; else ignored.
 * \return Bytes written without the terminator, at most
 *         HOST_UI_DESC_TEXT_MAX, cut on a character boundary;
 *         HOST_ERR_NOT_FOUND without an edit or when the view has no such part.
 */
int host_ui_desc_get    (uint8_t part, uint16_t index, char* out, uint32_t out_cap);

/**
 * \brief Amend one part of the description in the edit; a later amendment of
 *        the same part and line replaces it.
 * \param part UI_DESC_TITLE, UI_DESC_VALUE, UI_DESC_TEXT, UI_DESC_LINE or
 *        UI_DESC_ALT.
 * \param index Body line for UI_DESC_LINE, counted from 0; else ignored.
 * \param op UI_DESC_REPLACE, UI_DESC_DROP, UI_DESC_SPELL or
 *        UI_DESC_SPELL_HEX. UI_DESC_TEXT and UI_DESC_ALT take REPLACE and
 *        DROP only.
 * \param text REPLACE: the replacement, required for UI_DESC_TEXT and
 *        UI_DESC_ALT. SPELL: the characters to spell, "" for the part as
 *        shown. Ignored for DROP.
 * \param label SPELL: name read before the spelled characters, "" for none.
 * \param group SPELL: characters per group, each group on its own line;
 *        0 for one group.
 * \return HOST_OK; HOST_ERR_NOT_FOUND without an edit; HOST_ERR_INVALID_ARG
 *         for an invalid amendment or a text or label over
 *         HOST_UI_DESC_AMEND_BYTES - 1 bytes; HOST_ERR_NO_MEMORY when the
 *         edit is full (HOST_UI_DESC_AMEND_MAX amendments,
 *         HOST_UI_DESC_AMEND_BYTES of text).
 */
int host_ui_desc_amend  (uint8_t part, uint16_t index, uint8_t op, const char* text,
                         const char* label, uint8_t group);

/**
 * \brief Bind the amendments of the edit to its view, replacing an earlier
 *        commit for that view, and end the edit. A commit without amendments
 *        restores the default description.
 * \return HOST_OK; HOST_ERR_NOT_FOUND without an edit or when the view left
 *         the view stack; HOST_ERR_BUSY when the screen stays busy.
 */
int host_ui_desc_commit (void);

/**
 * \brief Announce an event through speech output without a screen change,
 *        e.g. "Game over", after the prefix "Plugin <name>:". A no-op while
 *        speech output is off.
 * \param text At most HOST_UI_ANNOUNCE_MAX bytes; '\n' separates lines.
 * \return HOST_OK; HOST_ERR_INVALID_ARG for an empty or too long text;
 *         HOST_ERR_NOT_FOUND when the top layer is not the plugin's own;
 *         HOST_ERR_BUSY within HOST_UI_ANNOUNCE_INTERVAL_MS of the previous
 *         announcement.
 */
int host_ui_announce    (const char* text);

/** \} */

/**
 * \defgroup ui_canvas UI - Canvas view
 * \brief Plugin-drawn custom views with inline interactive widgets.
 *
 * Push one canvas, then issue draw commands and add widgets that the host
 * routes key events to. Commit when ready to refresh the display.
 *
 * Only the foreground plugin of an unlocked badge uses the canvas: for any
 * other caller push and footer calls return HOST_ERR_BUSY, and every other
 * canvas, sprite and animation call returns HOST_ERR_NOT_FOUND.
 * \{
 */

/* Canvas widget event subtypes used as the user_data on the widget callback. */
#define CANVAS_WIDGET_CHANGED   1
#define CANVAS_WIDGET_COMMITTED 2
#define CANVAS_WIDGET_CANCELLED 3

/**
 * \brief Push a new canvas view.
 * \param key_action_id Fired on raw key events not consumed by a focused
 *        widget, with idx = focused widget id and user_data = the ASCII key code.
 *        The plugin then handles every such key, N included. 0 = no key action:
 *        N closes the canvas and the other keys stay unused.
 * \param widget_action_id Fired for widget interaction events with idx = widget
 *        id and user_data = the event subtype (see CANVAS_WIDGET_*).
 */
int host_view_canvas_push          (const char* title, uint32_t key_action_id,
                                    uint32_t widget_action_id);

/// \brief Read the drawable body region (excluding header/footer).
int host_view_canvas_get_body_size (uint16_t* w, uint16_t* h);

/// \brief Override the footer hint of the canvas.
int host_view_canvas_set_footer    (const char* hint);

/// \brief Clear all draw state and widgets. Equals host_view_canvas_clear_ex(0).
int host_view_canvas_clear         (void);

/* Flags for host_view_canvas_clear_ex(). */
#define HOST_CANVAS_CLEAR_KEEP_SPRITES 0x01 /**< Sprite assets survive the clear. */

/**
 * \brief Clear with options: like \ref host_view_canvas_clear, but
 *        HOST_CANVAS_CLEAR_KEEP_SPRITES keeps the sprite store intact.
 *
 * Kept sprites retain frames, masks, flags, scale and the current frame
 * index, so a plugin can create its sheets once and rebuild screens around
 * them. Their PLAYBACK is stopped (an orphaned loop such as a marquee's
 * backing sprite would otherwise keep the animation clock and the panel
 * busy with nothing to show) - call \ref host_sprite_play again after
 * re-recording the new screen. Elements, tweens and widgets are dropped
 * either way.
 * \return HOST_OK, HOST_ERR_INVALID_ARG (unknown flag),
 *         HOST_ERR_NOT_FOUND (no canvas).
 */
int host_view_canvas_clear_ex      (uint32_t flags);

/// \brief Set text size multiplier (Adafruit-GFX semantics).
int host_view_canvas_set_text_size (uint8_t size);

#define HOST_FONT_BUILTIN   0  ///< Adafruit-GFX 6x8; CP437 codepoints for umlauts.
#define HOST_FONT_BOLD_9PT  1  ///< FreeMonoBold 9pt; Latin-1 indexed.
#define HOST_FONT_BOLD_12PT 2  ///< FreeMonoBold 12pt; Latin-1 indexed.
#define HOST_FONT_BOLD_18PT 3  ///< FreeMonoBold 18pt; ASCII only.
#define HOST_FONT_BOLD_24PT 4  ///< FreeMonoBold 24pt; ASCII only.
#define HOST_FONT_COUNT     5  ///< Number of defined font ids.

/**
 * \brief Switch the canvas font to one of the canonical HOST_FONT_* ids.
 *
 * Persists across draw calls until the next \ref host_view_canvas_clear or
 * a further set_font call. All text drawing functions take UTF-8; the host
 * renders umlauts correctly for whichever font is active, both the builtin
 * 6x8 font (HOST_FONT_BUILTIN) and the Latin-1-indexed FreeMonoBold fonts.
 *
 * \param font_id One of HOST_FONT_*.
 * \return HOST_OK on success, HOST_ERR_INVALID_ARG for out-of-range ids.
 */
int host_view_canvas_set_font      (uint8_t font_id);

/**
 * \brief Pick the largest HOST_FONT_* whose rendered \p text fits within
 *        \p max_width_px. Candidates are evaluated in array order; sort
 *        them from largest to smallest. Falls back to the last entry when
 *        nothing fits.
 *
 * Pure measurement; does not change canvas state. Pair with
 * \ref host_view_canvas_set_font to apply the picked font.
 *
 * \param text Null-terminated string to measure.
 * \param max_width_px Pixel budget.
 * \param candidates Array of HOST_FONT_* ids.
 * \param count Number of entries in \p candidates.
 * \param out_font_id Receives the chosen font id.
 * \return HOST_OK on success, HOST_ERR_INVALID_ARG for empty input.
 */
int host_text_pick_font_that_fits  (const char* text, int16_t max_width_px,
                                    const uint8_t* candidates, uint32_t count,
                                    uint8_t* out_font_id);

/// \brief Switch between normal and inverted (white on black) text.
int host_view_canvas_set_text_color(bool inverted);

/**
 * \brief Set the fill ink for subsequent filled shapes (rect, circle, triangle).
 *
 * 0 = none (nothing drawn), 255 = solid black (default). Values in between are
 * rendered as an ordered-dither grey approximation (8x8 Bayer, ~64 levels) so a
 * 1-bpp panel can fake greyscale fills. Outlines, lines, text and bitmaps are
 * unaffected and always solid.
 * \param shade Fill ink level, 0 (white) .. 255 (solid black).
 */
int host_view_canvas_set_shade     (uint8_t shade);

/// \brief Draw text at (x, y) using the current text size/colour.
int host_view_canvas_draw_text     (int16_t x, int16_t y, const char* text);

/**
 * \brief Draw text within a horizontal box.
 * \param align 0 = left, 1 = center, 2 = right.
 */
int host_view_canvas_draw_text_aligned(int16_t x, int16_t y, int16_t w,
                                       const char* text, uint8_t align);

/// \brief Draw a rectangle outline or filled rectangle.
int host_view_canvas_draw_rect     (int16_t x, int16_t y, int16_t w, int16_t h, bool filled);

/// \brief Draw a single pixel.
int host_view_canvas_draw_pixel    (int16_t x, int16_t y);

/// \brief Draw a line between two points.
int host_view_canvas_draw_line     (int16_t x0, int16_t y0, int16_t x1, int16_t y1);

/// \brief Draw a circle outline or filled circle of radius r centred at (x, y).
int host_view_canvas_draw_circle   (int16_t x, int16_t y, int16_t r, bool filled);

/// \brief Draw a triangle outline or filled triangle through three points.
int host_view_canvas_draw_triangle (int16_t x0, int16_t y0, int16_t x1, int16_t y1,
                                    int16_t x2, int16_t y2, bool filled);

/// \brief Draw a rounded rectangle outline or filled, corner radius r.
int host_view_canvas_draw_round_rect(int16_t x, int16_t y, int16_t w, int16_t h,
                                    int16_t r, bool filled);

/**
 * \brief Draw a 1-bpp bitmap; set bits render black, unset bits are transparent.
 *
 * Rows are byte-padded (stride = (w + 7) / 8), MSB first per Adafruit-GFX
 * convention. The pixel data is copied into the canvas, so the buffer may be
 * reused after the call.
 * \param data Packed 1-bpp pixel data, length stride * h.
 * \param len Length of \p data in bytes.
 */
int host_view_canvas_draw_bitmap   (int16_t x, int16_t y, int16_t w, int16_t h,
                                    const uint8_t* data, uint32_t len);

/**
 * \brief Draw built-in icon \p icon_id (see \ref host_ui_push_icon_picker),
 *        16x16 with its top left at (x, y); set pixels in the current ink,
 *        the others transparent. Firmware 0.9.1 and newer.
 * \return HOST_OK, HOST_ERR_NOT_FOUND without a canvas, HOST_ERR_INVALID_ARG
 *         for an invalid id.
 */
int host_view_canvas_draw_icon     (int16_t x, int16_t y, uint16_t icon_id);

/// \brief Draw a horizontal line.
int host_view_canvas_hline         (int16_t x, int16_t y, int16_t w);

/// \brief Draw a vertical line.
int host_view_canvas_vline         (int16_t x, int16_t y, int16_t h);

/**
 * \brief Flush draw state to the panel.
 * \param full_refresh true to force a full e-paper refresh, false for partial.
 */
int host_view_canvas_commit        (bool full_refresh);

/**
 * \brief Start recording draw calls under element `elem_id`.
 *
 * Elements group draw commands so they can later be moved, hidden or removed
 * without rebuilding the whole display list. They are the building block for
 * animations: record an element once, then per frame adjust its offset and
 * call \ref host_view_canvas_commit. The element is created on first use;
 * calling begin again with the same id appends further commands to it.
 * Element ids live in their own namespace (unrelated to widget ids); at most
 * 16 elements can exist at once. \ref host_view_canvas_clear drops all
 * elements together with the display list.
 *
 * \param elem_id Non-zero element id chosen by the plugin.
 * \return HOST_OK, HOST_ERR_INVALID_ARG (id 0), HOST_ERR_NO_MEMORY (element
 *         table full), HOST_ERR_NOT_FOUND (no canvas).
 */
int host_view_canvas_elem_begin    (uint32_t elem_id);

/**
 * \brief Stop recording draw calls into an element.
 *
 * Subsequent draw calls are untagged (static background). Ending is implicit
 * when \ref host_view_canvas_elem_begin switches to another element.
 */
int host_view_canvas_elem_end      (void);

/**
 * \brief Set an element's replay offset relative to its recorded coordinates.
 *
 * The offset is applied when the display list is replayed; call
 * \ref host_view_canvas_commit afterwards to show the change. (0, 0) restores
 * the recorded position.
 * \return HOST_OK, HOST_ERR_NOT_FOUND (unknown element or no canvas).
 */
int host_view_canvas_elem_set_offset(uint32_t elem_id, int16_t ox, int16_t oy);

/**
 * \brief Shift an element's replay offset by a delta.
 * \return HOST_OK, HOST_ERR_NOT_FOUND (unknown element or no canvas).
 */
int host_view_canvas_elem_move     (uint32_t elem_id, int16_t dx, int16_t dy);

/**
 * \brief Show or hide an element (hidden elements are skipped on replay).
 *
 * Hiding keeps the element's draw commands recorded, so it can be shown again
 * cheaply (blink patterns). Call \ref host_view_canvas_commit afterwards.
 * \return HOST_OK, HOST_ERR_NOT_FOUND (unknown element or no canvas).
 */
int host_view_canvas_elem_show     (uint32_t elem_id, bool visible);

/**
 * \brief Remove an element and all draw commands recorded under it.
 *
 * Display-list slots and arena bytes are reclaimed, so elements can be
 * removed and re-recorded repeatedly (sprite whose content changes). Call
 * \ref host_view_canvas_commit afterwards.
 * \return HOST_OK, HOST_ERR_NOT_FOUND (unknown element or no canvas).
 */
int host_view_canvas_elem_remove   (uint32_t elem_id);

/**
 * \brief Drop only an element's recorded draw commands, keeping the element.
 *
 * Offset, visibility, z layer and running tweens survive; follow with
 * \ref host_view_canvas_elem_begin plus draw calls to re-record the content
 * in place (live counters, changing labels). Arena bytes are reclaimed.
 * \return HOST_OK, HOST_ERR_NOT_FOUND (unknown element or no canvas).
 */
int host_view_canvas_elem_clear    (uint32_t elem_id);

/**
 * \brief Set an element's replay layer (z-order).
 *
 * Layers draw in ascending order; untagged draw commands and untouched
 * elements live in layer 0. Ties keep recording order, so existing plugins
 * are unaffected until they opt in.
 * \param z Layer, -128..127 (default 0).
 * \return HOST_OK, HOST_ERR_NOT_FOUND (unknown element or no canvas).
 */
int host_view_canvas_elem_set_z    (uint32_t elem_id, int8_t z);

/// \brief Read an element's current replay offset.
int host_view_canvas_elem_get_offset(uint32_t elem_id, int16_t* ox, int16_t* oy);

/**
 * \brief Bounding box of an element's recorded commands, offset applied.
 *
 * Body-local pixels; useful for edge/collision checks while animating.
 * \return HOST_OK, HOST_ERR_NOT_FOUND (unknown/empty element or no canvas).
 */
int host_view_canvas_elem_get_bounds(uint32_t elem_id, int16_t* x, int16_t* y,
                                     uint16_t* w, uint16_t* h);

/* Animation refresh policies for host_view_canvas_set_anim_policy(). */
#define HOST_CANVAS_ANIM_REFRESH_AUTO  0 /* flash-free while running, one FAST
                                            cleanup ~1 s after going idle    */
#define HOST_CANVAS_ANIM_REFRESH_LIGHT 1 /* never clean up automatically;
                                            plugin manages ghosting itself   */

/**
 * \brief Configure host-driven animation pacing for the current canvas.
 *
 * While tweens or sprite playback are active the host advances them, commits
 * the canvas automatically and keeps partial refreshes flash-free (no
 * escalation mid-motion). Under AUTO (default) the panel gets one FAST
 * cleanup refresh about a second after the last animation ends, and endless
 * animations get a rare hygiene FAST to bound ghosting.
 * \param refresh_policy One of HOST_CANVAS_ANIM_REFRESH_*.
 * \param max_fps Animation step-rate cap 1..5 (0 = default 4). The panel's
 *        partial waveform (~250 ms) makes ~5 the physical ceiling; steps are
 *        computed from elapsed time, so slow refreshes drop frames instead of
 *        slowing motion down. Think in tween durations of 500 ms and up.
 * \return HOST_OK, HOST_ERR_INVALID_ARG, HOST_ERR_NOT_FOUND (no canvas).
 */
int host_view_canvas_set_anim_policy(uint8_t refresh_policy, uint8_t max_fps);

/**
 * \brief Record a draw of a sprite's current frame at (x, y).
 *
 * Draw-by-reference: one display-list slot, no pixel copy; frame changes from
 * \ref host_sprite_play or \ref host_sprite_set_frame replay automatically.
 * Record it inside an element to move, hide, layer or tween the sprite.
 * Destroying the sprite later leaves the command recorded but skipped.
 * \return HOST_OK, HOST_ERR_NOT_FOUND (unknown sprite or no canvas),
 *         HOST_ERR_NO_MEMORY (display list full).
 */
int host_view_canvas_draw_sprite   (int16_t x, int16_t y, uint32_t sprite);

/**
 * \brief Draw subsequent shapes in white instead of black.
 *
 * Applies to rects, circles, triangles, round-rects, lines and pixels
 * recorded afterwards - an eraser for wipe transitions and cut-outs over
 * previously drawn content (dither shades erase dithered). Text keeps its
 * own \ref host_view_canvas_set_text_color. Reset by
 * \ref host_view_canvas_clear.
 * \param white 1 = white ink, 0 = black (default).
 */
int host_view_canvas_set_ink       (bool white);

/**
 * \brief Record a host-driven text marquee (ticker).
 *
 * The text is rendered once with the current font/size into an internal
 * sprite; a `window_w`-wide window then scrolls through it seamlessly on the
 * host clock (content + a window-sized gap, wrap-around). No per-frame
 * plugin code and no display-list churn. Record inside an element to move,
 * hide or layer the ticker.
 * \param step_px Pixels advanced per animation beat (pair with the beat
 *        duration `frame_ms`, floored at 50).
 * \return Backing sprite handle >= 1 (pause via host_sprite_stop, remove via
 *         host_sprite_destroy), HOST_ERR_INVALID_ARG, HOST_ERR_NO_MEMORY,
 *         HOST_ERR_NOT_FOUND (no canvas).
 */
int host_view_canvas_marquee       (int16_t x, int16_t y, int16_t window_w,
                                    const char* text, uint16_t step_px,
                                    uint16_t frame_ms);

/**
 * \brief Add an integer slider widget bound to `widget_id`. While focused:
 *        6 and 2 increase by `step`, 4 and 8 decrease, Y commits, N cancels.
 */
int host_view_canvas_add_slider    (uint32_t widget_id, int32_t min, int32_t max,
                                    int32_t initial, int32_t step);

/**
 * \brief Add a T9 text input widget bound to `widget_id`. While focused:
 *        0 to 9 type multi-tap, a long digit inserts the digit itself, Y
 *        commits, N deletes the last character and on empty text cancels.
 */
int host_view_canvas_add_text      (uint32_t widget_id, uint16_t max_len, const char* initial);

/// \brief Add a focusable button widget bound to `widget_id`.
int host_view_canvas_add_button    (uint32_t widget_id);

/// \brief Remove a widget previously added to the canvas.
int host_view_canvas_remove_widget (uint32_t widget_id);

/// \brief Set the integer value of a slider widget.
int host_view_canvas_set_value     (uint32_t widget_id, int32_t value);

/// \brief Read the integer value of a slider widget.
int host_view_canvas_get_value     (uint32_t widget_id, int32_t* out);

/// \brief Set the text of a text-input widget.
int host_view_canvas_set_text      (uint32_t widget_id, const char* text);

/// \brief Read the text of a text-input widget.
int host_view_canvas_get_text      (uint32_t widget_id, char* out, size_t cap);

/// \brief Move keyboard focus to the given widget.
int host_view_canvas_set_focus     (uint32_t widget_id);

/// \brief Read the currently focused widget id, 0 if none.
int host_view_canvas_get_focus     (uint32_t* out);

/**
 * \brief Configure key auto-repeat timing for the canvas. N never repeats:
 *        holding it is the system cancel.
 * \param initial_ms Delay before the first repeat.
 * \param repeat_ms Period between subsequent repeats.
 */
int host_view_canvas_set_key_repeat(uint16_t initial_ms, uint16_t repeat_ms);

/**
 * \brief Set the action id fired on a canvas long-press.
 *
 * Registering a non-zero action opts the canvas into deferred short-press
 * input: a tap fires the key callback on release while a hold (>= long-press
 * threshold) fires this action with idx = 0 and user_data = the ASCII key code,
 * and suppresses the short press. Pass 0 to disable. A long press of N never
 * fires this action: it is the system cancel command and closes the canvas.
 * \param action_id Action fired on long-press, or 0 to disable.
 */
int host_view_canvas_set_long_press_action(uint32_t action_id);

/** \} */

/**
 * \defgroup canvas_anim UI - Canvas animation
 * \brief Host-driven tweens on canvas elements.
 *
 * A tween animates an element's replay offset over time with an easing curve;
 * the host advances it on its own clock, commits the canvas and fires
 * `plugin_on_action(done_action_id, anim_handle, elem_id)` on completion - no
 * per-frame plugin code needed. Sequencing is expressed with `delay_ms`
 * (parallel staggering) and `start_after` (chains); repetition with `repeat`
 * and the YOYO flag. See \ref host_view_canvas_set_anim_policy for pacing and
 * refresh behavior. No capability required.
 * \{
 */

/// Maximum concurrently live tweens per canvas.
#define HOST_ANIM_MAX            16
/// `repeat` value meaning "repeat forever".
#define HOST_ANIM_REPEAT_FOREVER 0xFFFF

/* Easing curves (fixed-point Penner subset). */
#define HOST_EASE_LINEAR        0
#define HOST_EASE_QUAD_IN       1
#define HOST_EASE_QUAD_OUT      2
#define HOST_EASE_QUAD_IN_OUT   3
#define HOST_EASE_CUBIC_IN      4
#define HOST_EASE_CUBIC_OUT     5
#define HOST_EASE_CUBIC_IN_OUT  6
#define HOST_EASE_OVERSHOOT     7  /* back-out: overshoots, then settles  */
#define HOST_EASE_BOUNCE        8  /* bounce-out: ball-drop rebound       */
#define HOST_EASE_STEP          9  /* holds the start, jumps at the end   */
#define HOST_EASE_ELASTIC      10  /* elastic-out: springy overshoot wobble */

/* Tween flags. */
#define HOST_ANIM_FLAG_FROM_CURRENT 0x01 /* ignore from_x/y, start at the
                                            element's live offset          */
#define HOST_ANIM_FLAG_YOYO         0x02 /* each repeat alternates direction */
#define HOST_ANIM_FLAG_HIDE_DONE    0x04 /* hide the element on completion   */
#define HOST_ANIM_FLAG_SHOW_START   0x08 /* show the element when the delay
                                            elapses                        */

/** \brief Tween description for host_anim_start(); zero-init unused fields. */
typedef struct {
    uint32_t elem_id;        /**< Target element (must exist).                */
    int16_t  from_x;         /**< Start offset (see FLAG_FROM_CURRENT).       */
    int16_t  from_y;
    int16_t  to_x;           /**< End offset.                                 */
    int16_t  to_y;
    uint16_t duration_ms;    /**< Active time per run, 1..60000.              */
    uint16_t delay_ms;       /**< Wait before the first run, 0..60000.        */
    uint16_t repeat;         /**< Extra runs: 0 = play once,
                                  HOST_ANIM_REPEAT_FOREVER = endless.         */
    uint8_t  easing;         /**< HOST_EASE_*.                                */
    uint8_t  flags;          /**< HOST_ANIM_FLAG_*.                           */
    uint32_t done_action_id; /**< plugin_on_action(id, handle, elem_id) when a
                                  finite tween completes; 0 = none.           */
    uint32_t start_after;    /**< Live tween handle to chain behind; 0 = start
                                  immediately. Cancelling the predecessor
                                  cancels the whole chain.                    */
} host_anim_t;

/**
 * \brief Start (or queue, when `start_after` != 0) a tween on an element.
 * \return Tween handle >= 1, HOST_ERR_NOT_FOUND (element/predecessor/canvas),
 *         HOST_ERR_INVALID_ARG, HOST_ERR_NO_MEMORY (all slots live).
 */
int host_anim_start(const host_anim_t* cfg);

/**
 * \brief Cancel a tween and its chained successors; handle 0 cancels all of
 *        the canvas's tweens. Elements keep their current offset; no
 *        completion actions fire.
 * \return HOST_OK, HOST_ERR_NOT_FOUND.
 */
int host_anim_cancel(uint32_t handle);

/// \brief Pause (paused != 0) or resume a tween; delay time freezes too.
int host_anim_pause(uint32_t handle, bool paused);

/* Tween states returned by host_anim_state(). */
#define HOST_ANIM_STATE_DELAYED 0
#define HOST_ANIM_STATE_RUNNING 1
#define HOST_ANIM_STATE_PAUSED  2

/**
 * \brief Query a tween's state.
 * \return HOST_ANIM_STATE_*, or HOST_ERR_NOT_FOUND once completed/cancelled
 *         (handles are recycled after completion).
 */
int host_anim_state(uint32_t handle);

/// \brief Number of live tweens plus playing sprites (>= 0).
int host_anim_active_count(void);

/**
 * \brief Convenience: blink an element.
 *
 * Toggles visibility every `period_ms` for `count` on/off cycles
 * (HOST_ANIM_REPEAT_FOREVER = endless), ending visible. Occupies one tween
 * slot; `done_action_id` fires as in \ref host_anim_start.
 * \return Blink handle >= 1 (cancel/pause like a tween), HOST_ERR_NOT_FOUND,
 *         HOST_ERR_INVALID_ARG, HOST_ERR_NO_MEMORY.
 */
int host_anim_blink(uint32_t elem_id, uint16_t period_ms, uint16_t count,
                    uint32_t done_action_id);

/*
 * Frame sequences: a short flip-book of 1-bpp frames in a box of the canvas,
 * paced and refreshed by the firmware like its own lock-screen animations.
 * Every intermediate frame goes out as a flash-free partial refresh that the
 * firmware's ghost escalation does not count. A sequence keeps its total
 * time: frame i is due i * frame_ms after the first, and a frame on the panel
 * stays until the next one is due. A panel slower than frame_ms skips the
 * intermediate frames that are overdue. After the last frame the
 * canvas content is the final frame, always shown, refreshed in the requested
 * HOST_FRAMES_REFRESH_* mode. Any key press, and any view or modal covering
 * the canvas, skips to the final frame; the key then goes its usual way.
 * Toasts wait while a sequence runs. Popping the canvas stops the sequence
 * and frees the frames.
 */

#define HOST_FRAMES_MAX_COUNT        16    /* frames per host_frames_set     */
#define HOST_FRAMES_MIN_FRAME_MS     200   /* frame time range of            */
#define HOST_FRAMES_MAX_FRAME_MS     60000 /* host_frames_play, in ms        */
#define HOST_FRAMES_DEFAULT_FRAME_MS 800   /* about one partial refresh      */

/* Refresh modes of the final frame for host_frames_play(). */
#define HOST_FRAMES_REFRESH_PARTIAL 0 /* partial refresh                    */
#define HOST_FRAMES_REFRESH_FULL    1 /* full refresh, no ghosting          */
#define HOST_FRAMES_REFRESH_SETTLE  2 /* full once enough partials ran since
                                         the last full, else partial        */

/**
 * \brief Copy the frames of the canvas's frame sequences, replacing the
 *        previous ones.
 *
 * Frames are 1-bpp bitmaps (rows byte-padded, MSB first, set bit = black),
 * `count` of them back to back. The host keeps a copy until the next call or
 * until the canvas is popped.
 * \param bitmaps Frame data.
 * \param len Bytes at `bitmaps`; exactly count * ((width + 7) / 8) * height.
 * \param width Frame width, 1 to the canvas body width.
 * \param height Frame height, 1 to the canvas body height.
 * \param count Number of frames, 1 to HOST_FRAMES_MAX_COUNT.
 * \return HOST_OK, HOST_ERR_INVALID_ARG (frames unchanged), HOST_ERR_BUSY
 *         while a sequence plays, HOST_ERR_NO_MEMORY (no frames left),
 *         HOST_ERR_NOT_FOUND (no canvas).
 */
int host_frames_set(const uint8_t* bitmaps, uint32_t len, uint32_t width,
                    uint32_t height, uint32_t count);

/**
 * \brief Play a run of the frames set with \ref host_frames_set.
 *
 * Shows frames `first`, `first + 1`, ... `first + length - 1` (with
 * `backward`: `first`, `first - 1`, ... `first - length + 1`) with their box
 * at body-local (x, y), one every `frame_ms`; frames that are overdue on a
 * slow panel are skipped. The frame replaces its whole box (unset bits are
 * white). Then, `length * frame_ms` after the first frame, the canvas content
 * shows again as the final frame: draw the picture that should stay into the
 * canvas before playing. EVENT_FRAMES_DONE fires when the sequence ends at
 * its final frame. A running sequence is replaced without the event.
 * \param first Index of the first frame.
 * \param length Number of frames, 1 or more; the run stays within the frames.
 * \param backward Step toward frame 0 instead of up.
 * \param frame_ms HOST_FRAMES_MIN_FRAME_MS to HOST_FRAMES_MAX_FRAME_MS.
 * \param x Left edge of the frame box; the box lies inside the body.
 * \param y Top edge of the frame box.
 * \param final_refresh One of HOST_FRAMES_REFRESH_*.
 * \return HOST_OK, HOST_ERR_INVALID_ARG, HOST_ERR_BUSY when the canvas is
 *         covered or the display has failed, HOST_ERR_NOT_FOUND (no canvas).
 */
int host_frames_play(uint32_t first, uint32_t length, bool backward, uint32_t frame_ms,
                     int32_t x, int32_t y, uint32_t final_refresh);

/**
 * \brief Skip a running sequence to its final frame, with its refresh mode
 *        and EVENT_FRAMES_DONE.
 * \return HOST_OK, HOST_ERR_NOT_FOUND when no sequence runs or no canvas.
 */
int host_frames_skip(void);

/**
 * \brief Stop a running sequence without the final frame or the event.
 *
 * Nothing redraws: the panel keeps the last frame until the next commit.
 * \return HOST_OK, HOST_ERR_NOT_FOUND (no canvas).
 */
int host_frames_stop(void);

/**
 * \brief Index of the frame shown by the running sequence.
 * \return Frame index >= 0, HOST_ERR_NOT_FOUND when no sequence runs or no
 *         canvas.
 */
int host_frames_state(void);

/** \} */

/**
 * \defgroup ui_lowlevel UI - Low-Level GFX
 * \brief Direct framebuffer drawing for advanced plugins.
 *
 * Opt-in via the manifest capability "display_lowlevel". Bypasses the view
 * system entirely; call \ref host_display_flush to push pixels to the panel.
 * Only the foreground plugin of an unlocked badge draws, and only while one of
 * its own views or modals is on top and nobody but the plugin holds the view
 * stack exclusively (a firmware prompt, PIN entry or system screen is on top):
 * otherwise the drawing calls return HOST_ERR_NO_CAPABILITY and the queries
 * return 0. A drawing call waits at most 50 ms for the view stack, which a
 * firmware screen may hold while it works, and returns HOST_ERR_BUSY then.
 * \{
 */

/// \brief Display width in pixels.
uint16_t host_display_width    (void);

/// \brief Display height in pixels.
uint16_t host_display_height   (void);

/// \brief Clear the framebuffer to background.
int      host_display_clear    (void);

/// \brief Set a single pixel.
int      host_display_draw_pixel(int16_t x, int16_t y, uint16_t color);

/// \brief Draw a line between two points.
int      host_display_draw_line (int16_t x0, int16_t y0, int16_t x1, int16_t y1,
                                 uint16_t color);

/// \brief Draw a rectangle outline.
int      host_display_draw_rect (int16_t x, int16_t y, int16_t w, int16_t h, uint16_t color);

/// \brief Draw a filled rectangle.
int      host_display_fill_rect (int16_t x, int16_t y, int16_t w, int16_t h, uint16_t color);

/// \brief Draw text using the default GFX font.
int      host_display_draw_text (int16_t x, int16_t y, const char* text, uint8_t size,
                                 uint16_t color);

/// \brief Push the framebuffer to the panel using the given refresh mode.
/// \param refresh_mode 0 = full (multi-flash, cleans all ghosting), 1 = partial
///        (no flash, may ghost), 2 = fast (single flash, clears most ghosting).
///        Unknown values behave like 0.
int      host_display_flush     (uint8_t refresh_mode);

/// \brief True while the panel is processing a previous refresh.
bool     host_display_is_busy   (void);

/// \brief Set the display backlight level (0 = off .. panel maximum, e.g. 1023).
///        Applied live; NOT persisted to NVS and NOT gated on display_lowlevel.
/// \return HOST_OK, HOST_ERR_BUSY unless the caller is the foreground plugin of
///         an unlocked badge, or HOST_ERR_GENERIC if no display is available.
int      host_display_set_backlight(uint16_t level);

/// \brief Current backlight level (0 when no display is available or the caller
///        is not the foreground plugin of an unlocked badge).
uint16_t host_display_get_backlight(void);

/** \} */

/**
 * \defgroup i18n I18n
 * \brief Look up translated strings.
 *
 * Plugins ship per-language tables in their manifest; \ref host_i18n_tr_key
 * resolves keys against the plugin table, and \ref host_i18n_tr_core
 * resolves against the firmware's core string table.
 * \{
 */

#define HOST_LANG_EN 0
#define HOST_LANG_DE 1

/**
 * \brief Translate a plugin-local key into the current language.
 * \param out_cap Capacity of `out`; the result is NUL-terminated.
 */
int      host_i18n_tr_key          (const char* key,   char* out, uint32_t out_cap);

/// \brief Read a metadata field (name, description, ...) from the plugin manifest.
int      host_i18n_tr_meta         (const char* field, char* out, uint32_t out_cap);

/// \brief Translate a `core.*` key from the firmware string table.
int      host_i18n_tr_core         (const char* key,   char* out, uint32_t out_cap);

/// \brief Active language code (HOST_LANG_*).
uint8_t  host_i18n_current_language(void);

/** \} */

/**
 * \defgroup events EventBus
 * \brief Subscribe to system events and publish module events.
 *
 * Subscriptions are dispatched as plugin actions. Background-capable
 * plugins receive events even when not on screen. The action fires with
 * idx = the event-type ordinal and user_data = the event payload. Each
 * EVENT_* flag is defined as (1u << ordinal), where the ordinal is the value
 * of the matching cdc::core::EventType enumerator - that enum is the single
 * source of truth (a static_assert in host_api_event.cpp guards the match).
 * Plugin-facing events sit first in that enum, so these bits are contiguous.
 * For key events user_data is the ASCII key code ('0'..'9', 'Y' = 89, 'N' = 78).
 * EVENT_POWER_CHARGING carries 1 when charging starts and 0 when it stops,
 * EVENT_BLE_CONNECTED and EVENT_BLE_DISCONNECTED the connection handle, and
 * EVENT_TIMER_TICK, published once per second, the uptime in seconds.
 * EVENT_SYSTEM_SLEEP fires before the lock-screen light sleep and before a
 * deep sleep, EVENT_SYSTEM_WAKE when the light sleep ends (a deep sleep ends
 * in a reboot).
 * \{
 */

#define EVENT_KEY_PRESSED       (1u <<  0)
#define EVENT_KEY_RELEASED      (1u <<  1)
#define EVENT_KEY_LONG_PRESS    (1u <<  2)
#define EVENT_POWER_USB_CONN    (1u <<  3)
#define EVENT_POWER_USB_DISCONN (1u <<  4)
#define EVENT_POWER_CHARGING    (1u <<  5)
#define EVENT_POWER_BATT_LOW    (1u <<  6)
#define EVENT_POWER_BATT_CRIT   (1u <<  7)
#define EVENT_SYSTEM_UNLOCK     (1u <<  8)
#define EVENT_SYSTEM_LOCK       (1u <<  9)
#define EVENT_SYSTEM_SLEEP      (1u << 10)
#define EVENT_SYSTEM_WAKE       (1u << 11)
#define EVENT_BLE_CONNECTED     (1u << 12)
#define EVENT_BLE_DISCONNECTED  (1u << 13)
#define EVENT_TIMER_TICK        (1u << 14)
#define EVENT_MODULE_EVENT      (1u << 15)
/// A FAST or FULL e-paper refresh is in progress: user_data = 1 at begin,
/// 0 at end. Subscribe to pause animation/game logic while the panel is
/// unreadable.
#define EVENT_DISPLAY_REFRESH   (1u << 16)
/// A frame sequence of the plugin's canvas (host_frames_play) ended at its
/// final frame: user_data = 1 when it was skipped (a key, a covering view or
/// host_frames_skip), 0 when it played out. Reaches the foreground plugin
/// only.
#define EVENT_FRAMES_DONE       (1u << 17)

/**
 * \brief Subscribe to one or more events.
 * \param event_mask Bitwise OR of EVENT_* flags; other bits are ignored.
 * \param action_id Plugin action invoked when any subscribed event fires.
 * \return Subscription id > 0, HOST_ERR_INVALID_ARG when the mask holds no
 *         EVENT_* flag, or another negative HostError. Unloading the plugin
 *         cancels all its subscriptions.
 */
int host_event_subscribe  (uint32_t event_mask, uint32_t action_id);

/// \brief Cancel a subscription returned by host_event_subscribe to this
///        plugin. HOST_ERR_NOT_FOUND for any other id.
int host_event_unsubscribe(uint32_t subscription_id);

/// \brief Publish an EVENT_MODULE_EVENT. Subscribers receive
///        `user_data = module_event_subtype | (value << 8)`: the sub-type in
///        bits 0-7 and `value` in bits 8-31.
/// \return HOST_OK, HOST_ERR_INVALID_ARG when `module_event_subtype` > 0xFF or
///         `value` > 0xFFFFFF, HOST_ERR_BUSY when the event queue is full.
int host_event_publish    (uint32_t module_event_subtype, uint32_t value);

/** \} */

/**
 * \defgroup keypad Keypad
 * \brief Direct polling of the 12-button keypad.
 * \{
 */

#define KEY_0 0
#define KEY_1 1
#define KEY_2 2
#define KEY_3 3
#define KEY_4 4
#define KEY_5 5
#define KEY_6 6
#define KEY_7 7
#define KEY_8 8
#define KEY_9 9
#define KEY_Y 10
#define KEY_N 11

/// \brief True while `key` is currently held down.
bool host_key_pressed     (uint8_t key);

/**
 * \brief Pop the next queued key press, if any.
 * \param out_key Receives the KEY_* code on success.
 * \return HOST_OK when a key was returned, HOST_ERR_NOT_FOUND when the queue was empty
 *         or its next entry is a long press, which the system dispatches.
 */
int  host_key_consume_next(uint8_t* out_key);

/** \} */

/**
 * \defgroup usb_cdc USB CDC
 * \brief Write raw bytes to the USB CDC serial endpoint.
 * \{
 */

/**
 * \brief Write raw bytes to the USB-CDC TX stream.
 *
 * Writes nothing while no terminal has the port open. A reading host receives
 * any length completely. Once the host has taken no byte for 20 ms, the call
 * drops the rest and returns; the bytes before it are already sent. One call
 * goes out in one piece between console and shell output, never inside it.
 *
 * \return HOST_OK when every byte was sent, HOST_ERR_GENERIC when no terminal
 *         has the port open or bytes were dropped, HOST_ERR_NO_CAPABILITY,
 *         HOST_ERR_INVALID_ARG.
 */
int host_usb_cdc_write(const uint8_t* data, size_t len);

/** \} */

/**
 * \defgroup sysinfo System Info
 * \brief Query firmware identity and feature gating.
 * \{
 */

/// \brief True when the firmware was built with the given feature id enabled:
///        1 USB, 2 WiFi, 3 BLE, 4 FIDO2, 5 TOTP, 6 GPG, 7 debug build; any
///        other id is false.
bool host_feature_enabled       (uint16_t feature_id);

/// \brief Copy the firmware semver string into `out`.
int  host_get_firmware_version  (char* out, size_t out_size);

/// \brief Copy the build profile byte as text ("0x" and two upper-case hex
///        digits) into `out`.
int  host_get_build_profile     (char* out, size_t out_size);

/// \brief Aggregate CPU load across all cores as 0..100 percent.
///        Sampled on demand from FreeRTOS run-time stats and refreshed at most
///        a few times per second; intermediate calls return the cached value.
///        The first call after load returns 0 (no baseline yet).
uint8_t host_cpu_load           (void);

/** \} */

/**
 * \defgroup cmd Plugin command channel
 * \brief Receive a command string pushed to the plugin by the host and
 *        return a reply to the caller.
 *
 * When the host forwards a command (e.g. via the `PLUGIN CMD <id> <args>`
 * serial subcommand) it fires the optional \ref plugin_on_cmd export with the
 * command length. The plugin pulls the bytes into its own buffer with
 * \ref host_cmd_consume, mirroring \ref host_ui_consume_input_text, and
 * returns text to the caller with \ref host_cmd_reply. The return value of
 * \ref plugin_on_cmd is the result the caller sees: HOST_OK is success, a
 * negative HOST_ERR_* code is a failure reported with that code. The reply is
 * delivered in both cases.
 * \{
 */

#define HOST_CMD_REPLY_MAX 4096  /**< Reply bytes of one plugin_on_cmd dispatch */

/// \brief Copy the pending command string into `out`, clearing it.
///        Valid only inside \ref plugin_on_cmd.
/// \param out Caller buffer in plugin linear memory.
/// \param out_size Size of `out`; the result is always null-terminated.
/// \return Number of bytes copied; HOST_ERR_BUSY outside \ref plugin_on_cmd;
///         HOST_ERR_INVALID_ARG for a null `out` or a zero `out_size`.
int host_cmd_consume (char* out, size_t out_size);

/// \brief Append UTF-8 text to the reply of the running command.
///        Valid only inside \ref plugin_on_cmd; may be called repeatedly, LF
///        (`\n`) separates reply lines. Each call must pass whole UTF-8
///        characters. Every invalid byte and every control character other
///        than TAB and LF is replaced by `?`. The reply holds at most
///        \ref HOST_CMD_REPLY_MAX bytes; text beyond is dropped at a
///        character boundary and the caller sees the reply as truncated.
/// \param data Text in plugin linear memory, not null-terminated.
/// \param len Length of `data` in bytes.
/// \return HOST_OK; HOST_ERR_BUSY outside \ref plugin_on_cmd;
///         HOST_ERR_NO_MEMORY when the text did not fit completely (the part
///         that fits is kept).
int host_cmd_reply (const char* data, size_t len);

/** \} */

/**
 * \defgroup msg Message transfer (badge-to-badge)
 * \brief Register typed-payload handlers and push payloads to nearby badges.
 *
 * A plugin registers one or more MIME types it can receive. The firmware's
 * MessageTransfer service auto-declines an incoming BLE OFFER whose MIME type
 * no registered handler and no installed plugin serves. After the local user
 * consents and the encrypted transfer completes, the firmware fires the
 * plugin's `action_id` on the plugin tick task (deferred, like the BLE consume
 * idiom); the handler then pulls the payload with \ref host_msg_consume. An
 * installed plugin that is not running is loaded for the payload first; its
 * `plugin_init` must register the handler. The sending badge reports success
 * only once the payload reached the handler action.
 *
 * To send, a plugin hands a typed payload to \ref host_msg_send_interactive,
 * which opens the firmware-owned peer picker and consent/progress UI and
 * returns immediately.
 *
 * Sending and receiving require the manifest capability "ble", and the MIME
 * type must be listed in the manifest's `message_types`. The firmware-owned
 * types `text/vcard`, `application/pgp-keys` and `application/pgp-signature`
 * are reserved: a plugin can neither send nor receive them.
 *
 * Payload bytes are opaque: the firmware does NOT convert them. For text MIME
 * types the bytes are UTF-8; the plugin renders them through the normal UI
 * functions, which convert UTF-8 to the display codepage. MIME type strings
 * are ASCII.
 * \{
 */

/// Maximum payload a plugin may send or receive in one transfer.
#define HOST_MSG_PAYLOAD_MAX 4096
/// Maximum MIME type string length including the NUL.
#define HOST_MSG_MIME_MAX 64

/**
 * \brief Send flag: remember the peer for this runtime session.
 *
 * The send shows the numeric comparison and the peer's consent prompt. Once
 * the link is encrypted, this badge accepts offers from that peer without its
 * consent prompt while it is unlocked. The peer decides the same only from its
 * own sends with this flag, never from the sender's request. A locked badge
 * never skips its prompt. Every send pairs afresh with the numeric comparison;
 * no pairing key is stored. The trust is held in RAM only: it is dropped on
 * reboot and at clean teardown.
 * Use for repeated traffic in both directions (e.g. a messenger); omit for
 * one-shot sends.
 */
#define HOST_MSG_FLAG_PERSIST 0x01

/**
 * \brief Register that this plugin handles an incoming MIME type.
 *
 * Adds `mime_type` to the firmware MessageTransfer registry so an OFFER of that
 * type is no longer auto-declined. On a completed inbound transfer of this type
 * the firmware fires `plugin_on_action(action_id, 0, len)`; the handler reads
 * the bytes with \ref host_msg_consume. Re-registering the same MIME type
 * replaces the action id.
 * \param mime_type NUL-terminated ASCII MIME type, max HOST_MSG_MIME_MAX-1 bytes.
 * \param action_id Plugin action fired on a completed inbound transfer.
 * \return HOST_OK; HOST_ERR_INVALID_ARG; HOST_ERR_NO_CAPABILITY without "ble"
 *         or if `mime_type` is not declared in `message_types` or is reserved;
 *         HOST_ERR_BUSY if another loaded plugin or a firmware module already
 *         handles `mime_type`; HOST_ERR_NO_MEMORY if the handler table is full.
 */
int host_msg_register_handler(const char* mime_type, uint32_t action_id);

/**
 * \brief Drop a previously registered handler.
 * \param mime_type The MIME type passed to \ref host_msg_register_handler.
 * \return HOST_OK or HOST_ERR_NOT_FOUND.
 */
int host_msg_unregister_handler(const char* mime_type);

/**
 * \brief Pull the payload delivered by the most recent inbound message action.
 *
 * Call from the handler fired by \ref host_msg_register_handler. Copies the
 * received bytes into `buf` and the delivering MIME type into `mime_out`.
 * \param buf Destination for payload bytes.
 * \param buf_size Capacity of `buf`.
 * \param mime_out Destination for the NUL-terminated MIME type; skipped when
 *        `mime_size` is 0.
 * \param mime_size Capacity of `mime_out`.
 * \return Bytes copied into `buf` (>= 0), or a negative HOST_ERR_* code.
 */
int host_msg_consume(uint8_t* buf, size_t buf_size, char* mime_out, size_t mime_size);

/**
 * \brief Send a typed payload via the firmware-owned interactive peer picker.
 *
 * Opens the scan/peer-select UI, then the consent + progress flow, then
 * delivers `data` to the chosen peer's handler for `mime_type`. Returns
 * immediately after the picker is shown; the transfer happens asynchronously.
 * \param mime_type NUL-terminated ASCII MIME type, max HOST_MSG_MIME_MAX-1 bytes.
 * \param data Payload bytes, at most HOST_MSG_PAYLOAD_MAX.
 * \param len Number of payload bytes.
 * \param flags Bitwise OR of HOST_MSG_FLAG_* (0 for the default behaviour).
 * \return HOST_OK once the picker is shown, HOST_ERR_INVALID_ARG,
 *         HOST_ERR_NO_CAPABILITY (also for an undeclared or reserved
 *         `mime_type`), HOST_ERR_BUSY (another send runs, or the caller is not
 *         the foreground plugin of the unlocked badge).
 */
int host_msg_send_interactive(const char* mime_type, const uint8_t* data, size_t len,
                              uint32_t flags);

/**
 * \brief Send a typed payload directly to a known peer address (no picker).
 *
 * The peer's user still consents. Use when the plugin already has an address;
 * most plugins prefer \ref host_msg_send_interactive.
 * \param addr 6-byte BLE address.
 * \param addr_type 0 = public, 1 = random.
 * \param mime_type NUL-terminated ASCII MIME type.
 * \param data Payload bytes, at most HOST_MSG_PAYLOAD_MAX.
 * \param len Number of payload bytes.
 * \param flags Bitwise OR of HOST_MSG_FLAG_* (0 for the default behaviour).
 * \return HOST_OK, HOST_ERR_INVALID_ARG, HOST_ERR_NO_CAPABILITY (also for an
 *         undeclared or reserved `mime_type` and for the address of a computer,
 *         phone or keyboard the badge is paired with), HOST_ERR_BUSY.
 */
int host_msg_send(const uint8_t addr[6], uint8_t addr_type, const char* mime_type,
                  const uint8_t* data, size_t len, uint32_t flags);

/** \brief State of this plugin's most recent send, see \ref host_msg_send_status. */
#define HOST_MSG_SEND_IDLE     0  /**< This plugin started no send, or a later send replaced its record. */
#define HOST_MSG_SEND_PENDING  1  /**< Picking the peer, connecting, waiting for consent or transferring. */
#define HOST_MSG_SEND_DONE     2  /**< The payload reached the receiving plugin's handler action. */
#define HOST_MSG_SEND_FAILED   3  /**< The send ended without delivery; the reason tells why. */

/** \brief Why a send failed, see \ref host_msg_send_status. */
#define HOST_MSG_REASON_NONE          0
#define HOST_MSG_REASON_NO_HANDLER    1   /**< The peer has no handler for the MIME type (plugin missing). */
#define HOST_MSG_REASON_DECLINED      2   /**< The peer's user declined. */
#define HOST_MSG_REASON_TOO_LARGE     3
#define HOST_MSG_REASON_BUSY          4   /**< The peer runs another transfer. */
#define HOST_MSG_REASON_TIMEOUT       5   /**< Consent or transfer timed out. */
#define HOST_MSG_REASON_BAD_FRAME     6
#define HOST_MSG_REASON_CRC           7
#define HOST_MSG_REASON_DISCONNECTED  8   /**< Out of range, or the link dropped. */
#define HOST_MSG_REASON_PAIR_FAILED   9   /**< The numeric comparison failed or was rejected. */
#define HOST_MSG_REASON_REFUSED       10  /**< The receiving handler refused the payload. */
#define HOST_MSG_REASON_UNCONFIRMED   11  /**< The peer never confirmed the receiving plugin's permissions. */
#define HOST_MSG_REASON_CANCELLED     12  /**< The local user cancelled the send. */
#define HOST_MSG_REASON_PEER_SENDING  13  /**< The peer sent to this badge at the same time; retry. */

/**
 * \brief State of the most recent send this plugin started with
 *        \ref host_msg_send or \ref host_msg_send_interactive.
 *
 * Poll it after a send: it stays HOST_MSG_SEND_PENDING until the payload
 * reached the peer's handler action (HOST_MSG_SEND_DONE) or the send ended
 * without it (HOST_MSG_SEND_FAILED with a HOST_MSG_REASON_* in `reason_out`).
 * The record stays until this plugin sends again or unloads.
 * \param reason_out Receives the reason; HOST_MSG_REASON_NONE unless failed.
 *        May be NULL.
 * \return HOST_MSG_SEND_* (>= 0), or HOST_ERR_NO_CAPABILITY without "ble"
 *         and `message_types`.
 */
int host_msg_send_status(uint8_t* reason_out);

/// Size of host_msg_sender_t::name including the NUL.
#define HOST_MSG_SENDER_NAME_MAX 32

/**
 * \brief Sender of an inbound message, see \ref host_msg_sender.
 *
 * The name is the one this badge stored for a known badge at the first
 * transfer with it, else the name the sender put in its offer. Either is
 * chosen by the other badge's owner and proves nothing; only `known` is
 * checked by this badge.
 */
typedef struct {
    char    name[HOST_MSG_SENDER_NAME_MAX];  /**< UTF-8; control characters and invalid bytes read `?`. */
    uint8_t addr[6];    /**< Identity address; all zero if the link reported none. */
    uint8_t addr_type;  /**< 0 = public, 1 = random. */
    uint8_t known;      /**< 1: the link was encrypted with the stored key of a known (paired) badge. */
} host_msg_sender_t;

/**
 * \brief Read the sender of the message delivered by the most recent inbound
 *        message action.
 *
 * Call from the handler fired by \ref host_msg_register_handler, like
 * \ref host_msg_consume.
 * \param out Receives the sender.
 * \return HOST_OK; HOST_ERR_INVALID_ARG for a NULL `out`;
 *         HOST_ERR_NO_CAPABILITY without "ble" and `message_types`;
 *         HOST_ERR_NOT_FOUND outside the handler action.
 */
int host_msg_sender(host_msg_sender_t* out);

/** \} */

/**
 * \defgroup ext_feature External features (inter-plugin)
 * \brief Invoke a named feature provided by another installed plugin.
 *
 * A provider plugin declares `provides: ["thermo_print"]` under manifest
 * capabilities and registers a handler for each declared feature in
 * `plugin_init` via \ref host_ext_feature_register_handler. A caller invokes
 * the feature with \ref host_ext_feature_use: the firmware stashes the payload,
 * switches the provider plugin to the FOREGROUND (like "Open with"), fires the
 * provider's handler action, and the provider pulls the bytes with
 * \ref host_ext_feature_consume. When done, the provider reports the outcome
 * once via \ref host_ext_feature_result, which fires the caller's
 * `status_action_id` with the status code in `user_data`.
 *
 * Lifecycle: HOST_OK from host_ext_feature_use means *job accepted*, not done.
 * The foreground switch unloads a caller without `background: true`
 * (plugin_on_exit + teardown) - its status action is then silently dropped.
 * Callers that need the result must declare `background: true`. Calling a
 * feature requires no capability; providing one requires the manifest
 * `provides` entry. If no installed plugin provides the feature, the firmware
 * shows a "no plugin provides this feature" modal and returns
 * HOST_ERR_NOT_FOUND. Each feature has one provider: the first enabled
 * installed plugin that declares it. Another plugin declaring the same feature
 * does not start, and only the provider's handler receives jobs.
 * \{
 */

/// Maximum external-feature name length including the NUL.
#define HOST_EXT_FEATURE_NAME_MAX 33
/// Maximum payload a caller may hand to a provider in one job.
#define HOST_EXT_FEATURE_PAYLOAD_MAX 32768
/// Provider status: job completed successfully.
#define HOST_EXT_FEATURE_STATUS_DONE 0
/// Provider status: generic failure. Provider-defined codes are >= 1.
#define HOST_EXT_FEATURE_STATUS_ERROR 1

/**
 * \brief Check whether an installed plugin provides `feature`.
 * \param feature NUL-terminated feature name, [a-z][a-z0-9_]*.
 * \return HOST_OK if a provider is installed (and enabled),
 *         HOST_ERR_NOT_FOUND otherwise, HOST_ERR_INVALID_ARG on a bad name.
 */
int host_ext_feature_available(const char* feature);

/**
 * \brief Invoke `feature` with a payload; the provider runs in the foreground.
 *
 * Returns immediately after stashing the job. The provider plugin is switched
 * to the foreground by the main UI loop, receives its registered handler action
 * and consumes the payload. The final outcome arrives later as
 * `plugin_on_action(status_action_id, 0, status)` - only if this caller is
 * still loaded at that time (see group docs for the background requirement).
 * \param feature NUL-terminated feature name.
 * \param data Payload bytes (may be NULL when len == 0).
 * \param len Payload length, at most HOST_EXT_FEATURE_PAYLOAD_MAX.
 * \param status_action_id Caller action fired with the provider's status code
 *        in `user_data` (HOST_EXT_FEATURE_STATUS_*). Pass 0 for fire-and-forget.
 * \return HOST_OK (job accepted), HOST_ERR_INVALID_ARG (bad name/args or
 *         self-call), HOST_ERR_NOT_FOUND (no provider installed - a modal was
 *         shown), HOST_ERR_BUSY (another job is still pending, or the caller
 *         is not the foreground plugin of the unlocked badge),
 *         HOST_ERR_NO_MEMORY.
 */
int host_ext_feature_use(const char* feature, const uint8_t* data, size_t len,
                         uint32_t status_action_id);

/**
 * \brief Register this plugin as the live handler for a feature it provides.
 *
 * Call from `plugin_init` for every manifest `provides` entry. On an incoming
 * job the firmware fires `plugin_on_action(action_id, 0, len)`; the handler
 * pulls the payload with \ref host_ext_feature_consume. The handler firing
 * right after plugin_on_enter is what distinguishes "opened for a job" from
 * "opened by the user".
 * \param feature NUL-terminated feature name; must be declared in `provides`.
 * \param action_id Plugin action fired when a job arrives.
 * \return HOST_OK, HOST_ERR_INVALID_ARG, HOST_ERR_NO_CAPABILITY (feature not
 *         in this plugin's `provides`), HOST_ERR_NO_MEMORY.
 */
int host_ext_feature_register_handler(const char* feature, uint32_t action_id);

/**
 * \brief Pull the payload of the job that fired the current handler action.
 *
 * Valid only for the provider the job was delivered to and only during that
 * action dispatch, mirroring \ref host_msg_consume.
 * \param buf Destination for payload bytes.
 * \param buf_size Capacity of `buf`.
 * \param feature_out Destination for the NUL-terminated feature name; skipped
 *        when `feature_size` is 0.
 * \param feature_size Capacity of `feature_out`.
 * \return Bytes copied into `buf` (>= 0), HOST_ERR_INVALID_ARG, or
 *         HOST_ERR_NOT_FOUND outside such a dispatch, after
 *         \ref host_ext_feature_result, or for any other plugin.
 */
int host_ext_feature_consume(uint8_t* buf, size_t buf_size,
                             char* feature_out, size_t feature_size);

/**
 * \brief Report the outcome of the job this provider is currently handling.
 *
 * Fires the caller's `status_action_id` (if the caller is still loaded) and
 * frees the job slot. Call exactly once per received job.
 * \param status_code HOST_EXT_FEATURE_STATUS_DONE or a provider-defined
 *        error code >= 1.
 * \return HOST_OK, HOST_ERR_NOT_FOUND (no job owned by this plugin).
 */
int host_ext_feature_result(int32_t status_code);

/** \} */

/**
 * \defgroup vcard vCard store
 * \brief Read and manage the badge's own vCard and received vCards.
 *
 * Requires the manifest capability `vcard: true`. All strings are vCard 4.0
 * UTF-8 text as stored; display strings are the parsed formatted names used
 * by the firmware's own contact list. Received cards are addressed by their
 * sorted position (the order the firmware lists them in), 0-based; write
 * operations re-sort, so re-read positions after any mutation.
 * \{
 */

/// Maximum length of a single vCard text including the NUL.
#define HOST_VCARD_MAX_LEN 768

/**
 * \brief Copy the badge's own vCard text into `out`.
 * \param out Caller buffer; the result is NUL-terminated.
 * \param out_size Capacity of `out` (HOST_VCARD_MAX_LEN + 1 always fits).
 * \return Bytes copied (> 0), HOST_ERR_NOT_FOUND when no own card is set,
 *         HOST_ERR_INVALID_ARG, HOST_ERR_NO_CAPABILITY.
 */
int host_vcard_get_own(char* out, size_t out_size);

/**
 * \brief Number of received vCards in the store.
 * \return Count >= 0, or HOST_ERR_NO_CAPABILITY.
 */
int host_vcard_received_count(void);

/**
 * \brief Copy the received vCard at sorted position `index` into `out`.
 * \param index 0-based sorted position, < host_vcard_received_count().
 * \param out Caller buffer; the result is NUL-terminated.
 * \param out_size Capacity of `out`.
 * \return Bytes copied (> 0), HOST_ERR_NOT_FOUND on a bad index,
 *         HOST_ERR_INVALID_ARG, HOST_ERR_NO_CAPABILITY.
 */
int host_vcard_received_get(uint16_t index, char* out, size_t out_size);

/**
 * \brief Copy the display name of the received vCard at sorted position
 *        `index` into `out` (for list rows).
 * \return Bytes copied (> 0), HOST_ERR_NOT_FOUND on a bad index,
 *         HOST_ERR_INVALID_ARG, HOST_ERR_NO_CAPABILITY.
 */
int host_vcard_received_display(uint16_t index, char* out, size_t out_size);

/**
 * \brief Set / replace the badge's own vCard.
 * \param vcard vCard 4.0 UTF-8 text, at most HOST_VCARD_MAX_LEN - 1 bytes.
 * \param len Text length.
 * \return HOST_OK, HOST_ERR_INVALID_ARG (validation failed - see log),
 *         HOST_ERR_NO_MEMORY (storage full), HOST_ERR_NO_CAPABILITY.
 */
int host_vcard_set_own(const char* vcard, size_t len);

/**
 * \brief Store a new received vCard.
 * \param vcard vCard 4.0 UTF-8 text, at most HOST_VCARD_MAX_LEN - 1 bytes.
 * \param len Text length.
 * \return HOST_OK, HOST_ERR_INVALID_ARG (validation failed),
 *         HOST_ERR_BUSY (duplicate already stored), HOST_ERR_NO_MEMORY
 *         (store full), HOST_ERR_NO_CAPABILITY.
 */
int host_vcard_received_add(const char* vcard, size_t len);

/**
 * \brief Overwrite the received vCard at sorted position `index`.
 * \return HOST_OK, HOST_ERR_NOT_FOUND on a bad index, HOST_ERR_INVALID_ARG
 *         (validation failed), HOST_ERR_NO_MEMORY (storage full),
 *         HOST_ERR_NO_CAPABILITY.
 */
int host_vcard_received_update(uint16_t index, const char* vcard, size_t len);

/**
 * \brief Delete the received vCard at sorted position `index`.
 * \return HOST_OK, HOST_ERR_NOT_FOUND on a bad index, HOST_ERR_NO_CAPABILITY.
 */
int host_vcard_received_delete(uint16_t index);

/** \} */

/**
 * \defgroup qr QR encoding
 * \brief Encode text into a 1-bpp packed QR raster (no capability required).
 *
 * Pure compute on caller memory. The output layout matches the surface and
 * image APIs: packed rows, MSB-first, a set bit is black. Blit the result
 * onto a surface with host_surface_draw_bitmap or send it to a printer.
 * \{
 */

/**
 * \brief Measure the QR module count for `data` without rendering.
 * \param data NUL-terminated payload text.
 * \param max_version Maximum QR version 1..20 (0 = 20).
 * \param ecc ECC level 0..3 (LOW, MED, QUART, HIGH).
 * \param out_modules Receives the side length in modules.
 * \return HOST_OK, HOST_ERR_INVALID_ARG, HOST_ERR_GENERIC (data too long).
 */
int host_qr_measure(const char* data, uint8_t max_version, uint8_t ecc,
                    uint16_t* out_modules);

/**
 * \brief Encode `data` into a packed 1-bpp QR raster.
 *
 * Side length is `(modules + 2 * quiet_modules) * scale` pixels, capped at
 * 1024. The quiet zone renders white.
 * \param data NUL-terminated payload text.
 * \param max_version Maximum QR version 1..20 (0 = 20).
 * \param ecc ECC level 0..3.
 * \param scale Pixels per module (0 counts as 1).
 * \param quiet_modules Quiet-zone width in modules per edge.
 * \param out Caller buffer for packed rows.
 * \param out_size Capacity of `out` in bytes.
 * \param out_stride_bytes Receives the row stride in bytes.
 * \param out_height_px Receives the side length in pixels.
 * \return HOST_OK, HOST_ERR_INVALID_ARG (bad args or side > 1024),
 *         HOST_ERR_NO_MEMORY (`out` too small), HOST_ERR_GENERIC.
 */
int host_qr_render_bitmap(const char* data, uint8_t max_version, uint8_t ecc,
                          uint8_t scale, uint8_t quiet_modules,
                          uint8_t* out, size_t out_size,
                          uint16_t* out_stride_bytes, uint16_t* out_height_px);

/** \} */

/**
 * \defgroup image Image decoding
 * \brief Decode PNG/JPEG bytes into a dithered 1-bpp raster (no capability).
 *
 * Pure compute on caller memory. Output layout matches the QR and surface
 * APIs: packed rows, MSB-first, a set bit is black. Decoding uses the same
 * engine as the firmware image viewer (max ~1 megapixel input).
 * \{
 */

/**
 * \brief Decode only the image header to get its dimensions.
 * \param data Encoded PNG or JPEG bytes.
 * \param len Byte length.
 * \param out_w Receives the native width in pixels.
 * \param out_h Receives the native height in pixels.
 * \return HOST_OK, HOST_ERR_INVALID_ARG, HOST_ERR_GENERIC (unsupported or
 *         corrupt image, too many pixels).
 */
int host_image_info(const uint8_t* data, size_t len, uint16_t* out_w, uint16_t* out_h);

/**
 * \brief Decode, scale to `target_w` (aspect preserved) and dither to 1-bpp.
 * \param data Encoded PNG or JPEG bytes.
 * \param len Byte length.
 * \param target_w Output width in pixels, 1..1024 (e.g. 384 for thermal print).
 * \param out Caller buffer for packed rows.
 * \param out_size Capacity of `out` in bytes.
 * \param out_stride_bytes Receives the row stride `(target_w + 7) / 8`.
 * \param out_height_px Receives the scaled height.
 * \return HOST_OK, HOST_ERR_INVALID_ARG, HOST_ERR_NO_MEMORY (`out` too small
 *         or allocation failed), HOST_ERR_GENERIC (decode failure).
 */
int host_image_render(const uint8_t* data, size_t len, uint16_t target_w,
                      uint8_t* out, size_t out_size,
                      uint16_t* out_stride_bytes, uint16_t* out_height_px);

/** \} */

/**
 * \defgroup surface Offscreen surfaces
 * \brief Compose 1-bpp images of arbitrary size with the canvas primitives.
 *
 * A surface is an offscreen render target independent of the view stack -
 * e.g. 384 px wide for a thermal print band while the display is only
 * 296x128. The draw API mirrors the canvas view (same fonts, shades and
 * primitives); coordinates are raw surface pixels with no header offset.
 * Export yields packed rows (MSB-first, set bit = black - the same layout
 * as the QR and image APIs) or an encoded grayscale JPEG.
 *
 * No capability required: pure compute with a hard memory cap. A plugin can
 * hold at most 2 surfaces of up to 64 KiB pixel data each; all surfaces are
 * freed when the plugin unloads.
 * \{
 */

/// Maximum surfaces a plugin may hold at once.
#define HOST_SURFACE_MAX_PER_PLUGIN 2
/// Maximum packed pixel bytes per surface (stride * height).
#define HOST_SURFACE_MAX_BYTES 65536

/**
 * \brief Create a `w x h` surface, cleared to white.
 * \param w Width in pixels, 1..1024.
 * \param h Height in pixels, 1..2048; `((w+7)/8) * h` <= HOST_SURFACE_MAX_BYTES.
 * \return Surface handle >= 1, HOST_ERR_INVALID_ARG, HOST_ERR_NO_MEMORY
 *         (allocation failed or too many surfaces).
 */
int host_surface_create(uint16_t w, uint16_t h);

/// \brief Destroy a surface and free its memory.
int host_surface_destroy(uint32_t surface);

/// \brief Clear a surface to white.
int host_surface_clear(uint32_t surface);

/// \brief Select the font for subsequent text calls (HOST_FONT_* id).
int host_surface_set_font(uint32_t surface, uint8_t font_id);

/// \brief Set the integer text scale (1..4) for subsequent text calls.
int host_surface_set_text_size(uint32_t surface, uint8_t size);

/// \brief Draw text white-on-black (inverted != 0) or black-on-white.
int host_surface_set_text_color(uint32_t surface, uint8_t inverted);

/// \brief Set the fill shade for filled shapes: 0 white .. 255 solid black.
int host_surface_set_shade(uint32_t surface, uint8_t shade);

/// \brief Draw UTF-8 text with the current font/size at (x, y) baseline-top.
int host_surface_draw_text(uint32_t surface, int16_t x, int16_t y, const char* text);

/**
 * \brief Draw UTF-8 text aligned within a `w`-wide box starting at x.
 * \param align 0 = left, 1 = center, 2 = right.
 */
int host_surface_draw_text_aligned(uint32_t surface, int16_t x, int16_t y, int16_t w,
                                   const char* text, uint8_t align);

/**
 * \brief Measure UTF-8 text with the surface's current font/size.
 * \param out_w Receives the rendered width in pixels.
 * \param out_h Receives the rendered height in pixels.
 */
int host_surface_measure_text(uint32_t surface, const char* text,
                              uint16_t* out_w, uint16_t* out_h);

/// \brief Draw a pixel (current shade decides ink: shade > 0 draws black).
int host_surface_draw_pixel(uint32_t surface, int16_t x, int16_t y);

/// \brief Draw a line.
int host_surface_draw_line(uint32_t surface, int16_t x0, int16_t y0, int16_t x1, int16_t y1);

/// \brief Draw a rectangle; filled ones use the current shade.
int host_surface_draw_rect(uint32_t surface, int16_t x, int16_t y, int16_t w, int16_t h,
                           uint8_t filled);

/// \brief Draw a circle centered at (x, y); filled ones use the current shade.
int host_surface_draw_circle(uint32_t surface, int16_t x, int16_t y, int16_t r,
                             uint8_t filled);

/// \brief Draw a triangle; filled ones use the current shade.
int host_surface_draw_triangle(uint32_t surface, int16_t x0, int16_t y0,
                               int16_t x1, int16_t y1, int16_t x2, int16_t y2,
                               uint8_t filled);

/// \brief Draw a rounded rectangle with corner radius r.
int host_surface_draw_round_rect(uint32_t surface, int16_t x, int16_t y,
                                 int16_t w, int16_t h, int16_t r, uint8_t filled);

/// \brief Draw a horizontal line of width w.
int host_surface_hline(uint32_t surface, int16_t x, int16_t y, int16_t w);

/// \brief Draw a vertical line of height h.
int host_surface_vline(uint32_t surface, int16_t x, int16_t y, int16_t h);

/**
 * \brief Blit a packed 1-bpp bitmap (MSB-first, set bit = black) at (x, y).
 * \param len Must be at least `((w + 7) / 8) * h`.
 */
int host_surface_draw_bitmap(uint32_t surface, int16_t x, int16_t y,
                             int16_t w, int16_t h, const uint8_t* data, uint32_t len);

/**
 * \brief Copy the surface's packed pixel rows into `out`.
 * \param out_stride_bytes Receives the row stride `(width + 7) / 8`.
 * \return Bytes copied (> 0), HOST_ERR_NO_MEMORY when `out` is too small,
 *         HOST_ERR_INVALID_ARG, HOST_ERR_NOT_FOUND.
 */
int host_surface_export(uint32_t surface, uint8_t* out, size_t out_size,
                        uint16_t* out_stride_bytes);

/**
 * \brief Encode the surface as a grayscale JPEG.
 * \param quality 1..100 (0 = 85).
 * \param out_len Receives the encoded size; on HOST_ERR_NO_MEMORY it holds
 *        the required buffer size instead.
 * \return HOST_OK, HOST_ERR_NO_MEMORY (`out` too small), HOST_ERR_GENERIC,
 *         HOST_ERR_INVALID_ARG, HOST_ERR_NOT_FOUND.
 */
int host_surface_export_jpg(uint32_t surface, uint8_t quality,
                            uint8_t* out, size_t out_size, uint32_t* out_len);

/**
 * \brief Stamp a sprite's current frame onto a surface at (x, y).
 *
 * Composition helper: honors the sprite's mask and flip flags. Unlike
 * \ref host_view_canvas_draw_sprite this is an immediate pixel copy, not a
 * reference.
 * \return HOST_OK, HOST_ERR_NOT_FOUND (unknown surface/sprite).
 */
int host_surface_draw_sprite(uint32_t surface, int16_t x, int16_t y, uint32_t sprite);

/** \} */

/**
 * \defgroup sprites Sprites
 * \brief Multi-frame 1-bpp resources with host-driven frame playback.
 *
 * A sprite is a frame sheet: `frame_count` frames of `w x h` pixels stacked
 * vertically, packed rows MSB-first, set bit = black - the same layout as the
 * surface, QR and image APIs, so \ref host_image_render output slices
 * straight into frames. Draw it into the canvas by reference with
 * \ref host_view_canvas_draw_sprite (inside an element for movement/z/tweens)
 * and let \ref host_sprite_play advance frames on the host clock.
 *
 * Transparency: by default set bits paint black and unset bits are
 * transparent. HOST_SPRITE_FLAG_OPAQUE paints unset bits white. A mask plane
 * (\ref host_sprite_set_mask) gives per-pixel control: mask bit set = pixel
 * painted (black or white per the data bit), unset = transparent.
 *
 * Sprites live in the canvas: they are freed when the canvas is popped or
 * cleared, and creating them requires an open canvas view. To create sheets
 * once and reuse them across screen rebuilds, clear with
 * \ref host_view_canvas_clear_ex (HOST_CANVAS_CLEAR_KEEP_SPRITES) - assets
 * survive, playback stops. No capability required - pure compute with a
 * hard memory cap.
 * \{
 */

/// Maximum sprites per canvas.
#define HOST_SPRITE_MAX_PER_CANVAS 8
/// Maximum frames per sprite.
#define HOST_SPRITE_MAX_FRAMES     32
/// Shared pixel arena for all sprite data (frames + masks + durations).
#define HOST_SPRITE_ARENA_BYTES    65536

/* Playback modes. */
#define HOST_SPRITE_ONCE      0  /* play to the last frame and hold it     */
#define HOST_SPRITE_LOOP      1  /* wrap around; finite runs hold the last */
#define HOST_SPRITE_PING_PONG 2  /* forward then backward per cycle        */

/* Sprite flags. */
#define HOST_SPRITE_FLAG_OPAQUE 0x01 /* unset data bits paint white         */
#define HOST_SPRITE_FLAG_FLIP_H 0x02 /* mirror horizontally when drawn      */
#define HOST_SPRITE_FLAG_FLIP_V 0x04 /* mirror vertically when drawn        */
#define HOST_SPRITE_FLAG_ROT_90 0x08 /* rotate 90 deg clockwise (before the
                                        flips; combine for 180/270). The
                                        drawn box becomes h x w.            */

/**
 * \brief Create a sprite from a packed 1-bpp frame sheet in plugin memory.
 *
 * The data is copied into the host's sprite arena; the buffer may be reused.
 * \param frame_w Frame width in pixels, 1..32767.
 * \param frame_h Frame height in pixels, 1..32767.
 * \param frame_count 1..HOST_SPRITE_MAX_FRAMES.
 * \param frames Sheet bytes, frames stacked vertically.
 * \param len Must be >= `((frame_w + 7) / 8) * frame_h * frame_count`.
 * \return Sprite handle >= 1, HOST_ERR_INVALID_ARG, HOST_ERR_NO_MEMORY
 *         (slots or arena exhausted), HOST_ERR_NOT_FOUND (no canvas).
 */
int host_sprite_create(uint16_t frame_w, uint16_t frame_h, uint16_t frame_count,
                       const uint8_t* frames, uint32_t len);

/**
 * \brief Create a sprite by slicing a surface into a row-major grid of
 *        `frame_w x frame_h` cells.
 *
 * Compose frames with text, shapes or decoded PNGs on a surface first, then
 * snapshot it. Pixels are copied; the surface may be destroyed afterwards.
 * \param frame_count Cells taken from the grid, left-to-right, top-to-bottom.
 * \return Sprite handle >= 1, HOST_ERR_NOT_FOUND (surface/canvas),
 *         HOST_ERR_INVALID_ARG (grid does not fit), HOST_ERR_NO_MEMORY.
 */
int host_sprite_create_from_surface(uint32_t surface, uint16_t frame_w,
                                    uint16_t frame_h, uint16_t frame_count);

/**
 * \brief Attach a transparency mask plane (same sheet layout and size as the
 *        frame data). Mask bit set = pixel painted; overrides
 *        HOST_SPRITE_FLAG_OPAQUE.
 * \return HOST_OK, HOST_ERR_NOT_FOUND, HOST_ERR_INVALID_ARG (short buffer),
 *         HOST_ERR_NO_MEMORY.
 */
int host_sprite_set_mask(uint32_t sprite, const uint8_t* mask, uint32_t len);

/**
 * \brief Create a sprite straight from an encoded PNG/JPEG.
 *
 * The image is decoded, scaled to `target_w` (aspect preserved), dithered to
 * 1-bpp (the \ref host_image_render pipeline) and sliced vertically into
 * frames of `frame_h` pixels; a partial last frame is dropped. Compose the
 * source as one tall filmstrip.
 * \return Sprite handle >= 1, HOST_ERR_INVALID_ARG, HOST_ERR_GENERIC
 *         (decode failed), HOST_ERR_NO_MEMORY, HOST_ERR_NOT_FOUND (no canvas).
 */
int host_sprite_create_from_image(const uint8_t* data, uint32_t len,
                                  uint16_t target_w, uint16_t frame_h);

/// \brief Replace the sprite's flag set (HOST_SPRITE_FLAG_*).
int host_sprite_set_flags(uint32_t sprite, uint8_t flags);

/**
 * \brief Integer upscale factor applied whenever the sprite is drawn.
 * \param scale 1..4; the drawn box becomes `w*scale x h*scale`. Lossless on
 *        1-bpp - pixels just get fatter.
 */
int host_sprite_set_scale(uint32_t sprite, uint8_t scale);

/// \brief Jump to a frame. A running playback continues from it.
int host_sprite_set_frame(uint32_t sprite, uint16_t frame);

/// \brief Read the currently displayed frame index.
int host_sprite_get_frame(uint32_t sprite, uint16_t* out);

/**
 * \brief Optional per-frame durations in milliseconds.
 * \param count Must equal the sprite's frame count; 0 reverts to the global
 *        `frame_ms` given to \ref host_sprite_play.
 * \return HOST_OK, HOST_ERR_NOT_FOUND, HOST_ERR_INVALID_ARG,
 *         HOST_ERR_NO_MEMORY.
 */
int host_sprite_set_frame_durations(uint32_t sprite, const uint16_t* ms,
                                    uint16_t count);

/**
 * \brief Start host-driven playback from frame 0.
 *
 * The canvas is committed automatically while playback runs (see
 * \ref host_view_canvas_set_anim_policy).
 * \param mode HOST_SPRITE_ONCE / LOOP / PING_PONG.
 * \param frame_ms Per-frame duration, floored at 50 ms (overridden by
 *        \ref host_sprite_set_frame_durations).
 * \param repeat Extra cycles: 0 = one pass, HOST_ANIM_REPEAT_FOREVER =
 *        endless. A PING_PONG cycle is one full there-and-back.
 * \param done_action_id plugin_on_action(id, sprite, final_frame) when a
 *        finite playback completes; 0 = none.
 * \return HOST_OK, HOST_ERR_NOT_FOUND, HOST_ERR_INVALID_ARG.
 */
int host_sprite_play(uint32_t sprite, uint8_t mode, uint16_t frame_ms,
                     uint16_t repeat, uint32_t done_action_id);

/// \brief Stop playback, keeping the current frame on screen.
int host_sprite_stop(uint32_t sprite);

/**
 * \brief Destroy a sprite and reclaim its arena bytes. Recorded draw-sprite
 *        commands referencing it are skipped from then on.
 */
int host_sprite_destroy(uint32_t sprite);

/** \} */

/**
 * \defgroup strings Strings (explicit display normalisation)
 * \brief Optional UTF-8 <-> display-codepage conversion helpers.
 *
 * The whole host API speaks UTF-8: text passed to UI / canvas / display
 * functions is converted to the display codepage internally, and text read
 * back (host_ui_consume_input_text, host_view_canvas_get_text) is returned as
 * UTF-8. Plugins normally never need to convert anything themselves.
 *
 * These two helpers remain for advanced cases, e.g. pre-rendering a string to
 * a specific codepage. Do not feed their output back into the auto-converting
 * UI functions, or the text is encoded twice.
 * \{
 */

/// Target codepage for host_str_to_display().
#define HOST_STR_TARGET_CP437   0  /* GFX builtin glcdfont (default after splash) */
#define HOST_STR_TARGET_LATIN1  1  /* FreeMonoBold*pt8b fonts (Latin-1 indexed)   */

/// \brief Decode HTML entities + UTF-8 in `in` into single-byte display
///        characters in `out`.
///
/// Optional: the UI / canvas / display functions already perform this on the
/// text you pass them. `target` selects the output codepage. Unknown
/// codepoints are dropped. Truncates if the result would exceed `out_size - 1`
/// bytes. Output is always NUL-terminated.
/// \param in       Source string (UTF-8 with optional HTML entities).
/// \param out      Destination buffer.
/// \param out_size Capacity of `out` in bytes (including the NUL).
/// \param target   One of HOST_STR_TARGET_*.
/// \return HOST_OK on success, HOST_ERR_INVALID_ARG when inputs are NULL or `out_size==0`.
int host_str_to_display(const char* in, char* out, size_t out_size, uint32_t target);

/// \brief Convert CP437 display bytes in `in` to a UTF-8 string in `out`.
///
/// Optional: host_ui_consume_input_text and host_view_canvas_get_text already
/// return UTF-8.
/// \param in       Source CP437 string.
/// \param out      Destination buffer (always NUL-terminated, truncated to fit).
/// \param out_size Capacity of `out` in bytes (including the NUL).
/// \return Bytes written (excluding NUL), or a negative HOST_ERR_* code.
int host_str_to_utf8(const char* in, char* out, size_t out_size);

/** \} */

/**
 * \defgroup gpio Hardware: GPIO / PWM / ADC / I2C / SAO
 * \brief Direct access to user-accessible GPIO, ADC, I2C and the SAO EEPROM.
 *
 * Pin usage must be declared in the manifest (`capabilities.gpio_pins`,
 * `pwm_pins`, `adc_pins`). Conflicting claims fail with HOST_ERR_BUSY.
 * HOST_PIN_NONE stands for an unused pin where a call takes optional pins.
 * A pin that the plugin's UART, SPI bus or pixel strip holds answers
 * HOST_ERR_BUSY to every call here except host_gpio_set_pull and
 * host_gpio_read until that peripheral is closed. The same goes for a pin
 * that HOST_I2C_BUS_GROVE holds, until host_gpio_release.
 * \{
 */

#define HOST_PIN_NONE   0xFF

#define GPIO_DIR_IN     0
#define GPIO_DIR_OUT    1
#define GPIO_DIR_OUT_OD 2

#define GPIO_PULL_NONE  0
#define GPIO_PULL_UP    1
#define GPIO_PULL_DOWN  2

/// \brief Configure pin direction (one of GPIO_DIR_*).
int host_gpio_set_direction(uint8_t pin, uint8_t direction);

/// \brief Configure internal pull resistor (one of GPIO_PULL_*).
int host_gpio_set_pull     (uint8_t pin, uint8_t pull);

/// \brief Drive a digital output high/low.
int host_gpio_write        (uint8_t pin, bool level);

#if defined(__wasm__)
/// \brief Sample a digital input; `level` receives 1 (high) or 0 (low).
int host_gpio_read         (uint8_t pin, int32_t* level);
#else
/// \brief Sample a digital input.
int host_gpio_read         (uint8_t pin, bool* level);
#endif

/// \brief Release the pin claim so other plugins can use it. A PWM output on
///        the pin is stopped first and a watch on it ends. HOST_ERR_BUSY
///        while the caller's UART, SPI bus or pixel strip holds the pin. Ends
///        the use of a Grove pin by HOST_I2C_BUS_GROVE.
int host_gpio_release      (uint8_t pin);

#define HOST_GPIO_EDGE_NONE    0
#define HOST_GPIO_EDGE_RISING  1
#define HOST_GPIO_EDGE_FALLING 2
#define HOST_GPIO_EDGE_ANY     3
/// Set in the user_data of a watch action that tells that the pin started the plugin.
#define HOST_GPIO_WATCH_STARTED 0x100

/**
 * \brief Fire an action when `pin` changes level.
 *
 * Claims the pin like the other GPIO calls and enables its input; direction
 * and pull stay as set, so an output pin sees its own writes. After an edge
 * the plugin tick fires `plugin_on_action(action_id, pin, level)` with the
 * pin level at delivery. All edges until that delivery merge into one action,
 * so it reports activity, not a count; the latency is one tick (50 ms) at
 * most. A watch survives host_gpio_set_direction and ends with
 * HOST_GPIO_EDGE_NONE, host_gpio_release or the plugin's unload.
 *
 * With `gpio_trigger` in its capabilities (host API level 0.9.4) a plugin starts by a pin:
 * `{"pin": 3, "edge": "falling", "pull": "up", "debounce_ms": 20}`, where edge
 * is `rising` or `falling`, pull `up`, `down` or `none`, and debounce_ms (0 to
 * 1000, 20 without it) the time the level has to last after the edge. The
 * firmware watches the pin while nobody claims it, also in light sleep, and
 * keeps one event for 2 minutes. It starts the plugin on the unlocked badge,
 * after an event on the locked badge once it is unlocked. When the plugin then
 * watches this pin, with any edge, the next tick fires the action once with the
 * level that started it and HOST_GPIO_WATCH_STARTED:
 * `plugin_on_action(action_id, pin, level | HOST_GPIO_WATCH_STARTED)`.
 * Direction and pull are the plugin's to set as for every pin. Firmware without
 * this feature ignores the entry.
 * \param edge One of HOST_GPIO_EDGE_*.
 * \return HOST_OK; HOST_ERR_NO_CAPABILITY or HOST_ERR_BUSY for the pin claim;
 *         HOST_ERR_INVALID_ARG for an unknown edge; HOST_ERR_GENERIC on a
 *         driver error.
 */
int host_gpio_watch        (uint8_t pin, uint8_t edge, uint32_t action_id);

/**
 * \brief Start LEDC PWM on `pin`, or change frequency and duty of a running one.
 *
 * All plugin PWM outputs share one LEDC timer and therefore one frequency.
 * The frontlight PWM is separate and never affected.
 * \param freq_hz        Frequency in Hz, about 39 Hz to 39 kHz; 0 selects 5000 Hz.
 * \param duty_per_mille Duty cycle in 0..1000 (per-mille resolution).
 * \return HOST_OK; HOST_ERR_NO_CAPABILITY or HOST_ERR_BUSY for the pin claim;
 *         HOST_ERR_BUSY when another PWM output runs at a different
 *         frequency; HOST_ERR_INVALID_ARG for a duty above 1000 or a frequency
 *         the timer cannot produce; HOST_ERR_NO_MEMORY when no channel is free;
 *         HOST_ERR_GENERIC on a driver error.
 */
int host_gpio_pwm_start    (uint8_t pin, uint32_t freq_hz, uint16_t duty_per_mille);

/// \brief Update PWM duty without restarting the timer.
/// \return HOST_OK; HOST_ERR_INVALID_ARG when the duty is above 1000 or the
///         calling plugin runs no PWM on `pin`; HOST_ERR_GENERIC on a driver error.
int host_gpio_pwm_set_duty (uint8_t pin, uint16_t duty_per_mille);

/// \brief Stop PWM (output held low) and release the LEDC channel. The pin
///        stays claimed.
/// \return HOST_OK; HOST_ERR_INVALID_ARG when the calling plugin runs no PWM
///         on `pin`; HOST_ERR_GENERIC on a driver error.
int host_gpio_pwm_stop     (uint8_t pin);

/**
 * \brief Single-shot ADC read.
 * \param raw Receives the raw ADC count.
 * \param millivolt Receives the calibrated voltage in mV.
 */
int host_adc_read          (uint8_t pin, uint16_t* raw, uint16_t* millivolt);

/**
 * \name I2C buses
 * Every host_i2c_* call takes one of these and a 7-bit address, and returns
 * HOST_ERR_INVALID_ARG for another bus, HOST_ERR_NO_CAPABILITY without the
 * capability of the bus, and HOST_ERR_GENERIC when no device acknowledges or
 * the bus does not work.
 *
 * HOST_I2C_BUS_EXPANSION needs 1 in `i2c_bus` of the manifest.
 *
 * HOST_I2C_BUS_GROVE (host API level 0.9.6) needs `grove` in the manifest and no `i2c_bus` entry. SDA
 * is GPIO 3 (GROVE_1), SCL GPIO 2 (GROVE_0). The firmware drives the bus in
 * software at about 90 kHz; the module brings the pull-ups, the internal ones
 * only help on a short wire. The first call claims both pins and returns
 * HOST_ERR_BUSY while a UART, SPI bus, pixel strip, another plugin or the
 * serial shell holds one; it ends a PWM output and a watch of the plugin on
 * them. The pins then stay with I2C until host_gpio_release on both or the
 * plugin's unload. A device may stretch the clock for up to 25 ms, and a call
 * takes at most 250 ms, which is about 2000 bytes; a longer one fails with
 * HOST_ERR_GENERIC after a part of the data. Firmware without this bus returns
 * HOST_ERR_INVALID_ARG.
 * \{
 */
#define HOST_I2C_BUS_EXPANSION 1
#define HOST_I2C_BUS_GROVE     2
/** \} */

/// \brief I2C write transaction; `len` 0 only addresses the device. HOST_ERR_BUSY for the DS3231 while the badge uses it as its clock.
int host_i2c_write         (uint8_t bus, uint8_t addr, const uint8_t* data, size_t len);

/// \brief I2C read transaction.
int host_i2c_read          (uint8_t bus, uint8_t addr, uint8_t* data, size_t len);

/// \brief I2C write-then-read transaction with repeated start. HOST_ERR_BUSY as in host_i2c_write.
int host_i2c_write_read    (uint8_t bus, uint8_t addr,
                            const uint8_t* wr, size_t wr_len,
                            uint8_t* rd, size_t rd_len);

/**
 * \brief Scan the I2C bus for responding addresses.
 * \param count In: capacity of `found_addrs`; out: number of devices found.
 */
int host_i2c_scan          (uint8_t bus, uint8_t* found_addrs, size_t* count);

/**
 * \brief Read from the SAO addon EEPROM at byte `offset`.
 *
 * The firmware detects whether the EEPROM takes an 8-bit (24C01/24C02, 256
 * bytes) or a 16-bit (24C32 and larger) memory address before each access; a
 * blank EEPROM is addressed with 16 bits.
 * \return HOST_ERR_INVALID_ARG if the range leaves the EEPROM's address space.
 */
int host_sao_eeprom_read   (uint16_t offset, uint8_t* buf, size_t len);

/// \brief Write to the SAO addon EEPROM at byte `offset` (addressing and errors as host_sao_eeprom_read).
int host_sao_eeprom_write  (uint16_t offset, const uint8_t* buf, size_t len);

/** \} */

/**
 * \defgroup pixel_strip Addressable pixel strip
 * \brief WS2811/WS2812/WS2813/SK6812 strip via RMT.
 *
 * The host keeps one strip, owned by the plugin whose init succeeded and keyed
 * to its (gpio_pin, num_pixels, format) tuple. Re-init by the owner with the
 * same tuple is a no-op; with a different tuple the strip is replaced. Every
 * other call of a plugin that does not own the strip returns
 * HOST_ERR_NOT_FOUND (length 0, ready false); init while another plugin owns
 * it returns HOST_ERR_BUSY. The data pin goes through the GPIO pin lock: it
 * must be granted by the manifest (`gpio_pins`, or 2/3 with `grove`) and free.
 * Unloading the owner clears and frees the strip. Strips longer than 20 LEDs
 * are dimmed so the whole strip at full white stays within 1.2 A.
 * Requires manifest capability "pixel_strip".
 * \{
 */

#define PIXEL_FORMAT_GRB  0  /* WS2812/WS2813/SK6812 */
#define PIXEL_FORMAT_RGB  1
#define PIXEL_FORMAT_GRBW 2  /* SK6812 RGBW (white byte = 0 for plugin-side use) */
#define PIXEL_FORMAT_RGBW 3

/// \brief Initialise or reconfigure the pixel strip of this plugin.
int      host_pixel_strip_init    (uint8_t gpio_pin, uint16_t num_pixels, uint8_t format);

/// \brief Tear down the global pixel strip.
int      host_pixel_strip_deinit  (void);

/// \brief Set one pixel's RGB colour in the strip buffer.
int      host_pixel_strip_set     (uint16_t index, uint8_t r, uint8_t g, uint8_t b);

/// \brief Fill every pixel with the same RGB colour.
int      host_pixel_strip_fill    (uint8_t r, uint8_t g, uint8_t b);

/// \brief Clear every pixel to off (0, 0, 0).
int      host_pixel_strip_clear   (void);

/// \brief Push the strip buffer out over the RMT bus. A buffer equal to the
///        last one sent goes out only every 250 ms; the call returns HOST_OK.
int      host_pixel_strip_refresh (void);

/// \brief Number of pixels this plugin's strip was initialised with, 0 without one.
uint16_t host_pixel_strip_length  (void);

/// \brief True when this plugin's strip has been successfully initialised.
bool     host_pixel_strip_ready   (void);

/** \} */

/**
 * \defgroup uart UART
 * \brief One hardware UART on granted pins.
 *
 * The host has one UART for plugins. It belongs to the plugin that opened it
 * until that plugin closes it or unloads; an open by another plugin returns
 * HOST_ERR_BUSY. The TX and RX pins go through the GPIO pin lock: each must be
 * granted by the manifest (`gpio_pins`, or the Grove/SAO pins with
 * `grove`/`sao`) and free. TX and RX may be the same pin for a single-wire
 * bus: the pin is then open drain with the internal pull-up, and the plugin
 * reads its own bytes back. Received bytes wait in a
 * buffer of HOST_UART_RX_BUFFER bytes; bytes that arrive while it is full are
 * lost. Requires manifest capability "uart".
 *
 * With `uart_trigger` in its capabilities (host API level 0.9.4) a plugin starts when a device on its
 * RX pin sends a frame: `{"rx": 3, "baud": 9600, "heads": [3, 4]}`, where a
 * frame is one of the bytes `heads`, a 16-bit length (high byte first) and that
 * many data bytes (1 to 7089), 8N1, 9600 to 115200 baud, at most 4 heads. The
 * firmware listens while the plugin UART and the pin are free, also in light
 * sleep, and keeps the newest frame for 2 minutes. It starts the plugin on the
 * unlocked badge, after a scan on the locked badge once it is unlocked. The
 * plugin opens the UART on that RX pin in plugin_on_enter; host_uart_read then
 * returns the waiting frame, header included, before the bytes of the line.
 * Another plugin never gets the frame. Firmware without this feature ignores
 * the entry.
 * \{
 */

#define HOST_UART_PARITY_NONE   0
#define HOST_UART_PARITY_EVEN   1
#define HOST_UART_PARITY_ODD    2
#define HOST_UART_BAUD_MIN      300
#define HOST_UART_BAUD_MAX      5000000
#define HOST_UART_RX_BUFFER     1024
/// Longest wait host_uart_write and host_uart_read accept; longer ones are cut to it.
#define HOST_UART_TIMEOUT_MAX_MS 1000

/**
 * \brief Open the plugin UART, or reconfigure it when the caller already owns it.
 * \param tx_pin       Transmit pin, or HOST_PIN_NONE for receive only.
 * \param rx_pin       Receive pin, or HOST_PIN_NONE for transmit only.
 * \param baud         HOST_UART_BAUD_MIN..HOST_UART_BAUD_MAX.
 * \param data_bits    5..8.
 * \param parity       One of HOST_UART_PARITY_*.
 * \param stop_bits    1 or 2.
 * \param rx_action_id While received bytes wait, every plugin tick fires
 *        `plugin_on_action(rx_action_id, 0, count)` with the waiting byte
 *        count; 0 fires nothing and the plugin polls host_uart_read.
 * \return HOST_OK; HOST_ERR_NO_CAPABILITY without the capability or for a pin
 *         the manifest does not grant; HOST_ERR_BUSY when another plugin owns
 *         the UART or a pin; HOST_ERR_INVALID_ARG for a bad setting or with no
 *         pin; HOST_ERR_GENERIC on a driver error.
 */
int host_uart_open (uint8_t tx_pin, uint8_t rx_pin, uint32_t baud, uint8_t data_bits,
                    uint8_t parity, uint8_t stop_bits, uint32_t rx_action_id);

/**
 * \brief Send bytes, waiting up to `timeout_ms` for the line to take them.
 * \return Number of bytes sent (fewer than `len` when the wait ran out),
 *         HOST_ERR_NOT_FOUND when the caller owns no open UART,
 *         HOST_ERR_NOT_SUPPORTED when it was opened without a TX pin,
 *         HOST_ERR_NO_CAPABILITY.
 */
int host_uart_write(const uint8_t* data, size_t len, uint32_t timeout_ms);

/**
 * \brief Take up to `len` received bytes, waiting up to `timeout_ms` for
 *        `len` bytes; 0 returns at once with what is waiting. Bytes of a frame
 *        that waited for the plugin (`uart_trigger`) come first and at once.
 * \return Number of bytes copied (>= 0), HOST_ERR_NOT_FOUND when the caller
 *         owns no open UART, HOST_ERR_NOT_SUPPORTED when it was opened without
 *         an RX pin, HOST_ERR_NO_CAPABILITY.
 */
int host_uart_read (uint8_t* buf, size_t len, uint32_t timeout_ms);

/// \brief Close the caller's UART and release its pins.
/// \return HOST_OK, HOST_ERR_NOT_FOUND when the caller owns no open UART,
///         HOST_ERR_NO_CAPABILITY.
int host_uart_close(void);

/** \} */

/**
 * \defgroup spi SPI
 * \brief One SPI master bus with one device on granted pins.
 *
 * The host has one SPI bus for plugins, separate from the bus of the display
 * and the secure element. It belongs to the plugin that opened it until that
 * plugin closes it or unloads; an open by another plugin returns
 * HOST_ERR_BUSY. Every pin goes through the GPIO pin lock like the UART pins.
 * With a chip select pin the host drives it around each transfer; with
 * HOST_PIN_NONE the plugin drives its own chip select through host_gpio_write,
 * which also lets one transaction span several transfers. Requires manifest
 * capability "spi".
 * \{
 */

#define HOST_SPI_FREQ_MIN      100000
#define HOST_SPI_FREQ_MAX      20000000
#define HOST_SPI_TRANSFER_MAX  4096

/**
 * \brief Open the plugin SPI bus, or reconfigure it when the caller already owns it.
 * \param sclk_pin Clock pin.
 * \param mosi_pin Data out pin, or HOST_PIN_NONE for a receive-only device.
 * \param miso_pin Data in pin, or HOST_PIN_NONE for a transmit-only device.
 * \param cs_pin   Chip select pin (active low), or HOST_PIN_NONE.
 * \param mode     SPI mode 0..3 (clock polarity and phase).
 * \param freq_hz  HOST_SPI_FREQ_MIN..HOST_SPI_FREQ_MAX.
 * \return HOST_OK; HOST_ERR_NO_CAPABILITY without the capability or for a pin
 *         the manifest does not grant; HOST_ERR_BUSY when another plugin owns
 *         the bus or a pin; HOST_ERR_INVALID_ARG for a bad setting, a pin used
 *         twice or neither data pin; HOST_ERR_GENERIC on a driver error.
 */
int host_spi_open    (uint8_t sclk_pin, uint8_t mosi_pin, uint8_t miso_pin, uint8_t cs_pin,
                      uint8_t mode, uint32_t freq_hz);

/**
 * \brief Run one full-duplex transfer.
 *
 * Clocks max(tx_len, rx_len) bytes: sends `tx` and stores the bytes read at
 * the same time in `rx`. With tx_len 0 MOSI stays idle; with rx_len 0 the
 * read bytes are dropped. When both are non-zero they must be equal.
 * \return HOST_OK; HOST_ERR_NOT_FOUND when the caller owns no open bus;
 *         HOST_ERR_INVALID_ARG for lengths that differ, both 0 or above
 *         HOST_SPI_TRANSFER_MAX, or a direction without its pin;
 *         HOST_ERR_NO_MEMORY; HOST_ERR_GENERIC on a driver error;
 *         HOST_ERR_NO_CAPABILITY.
 */
int host_spi_transfer(const uint8_t* tx, size_t tx_len, uint8_t* rx, size_t rx_len);

/// \brief Close the caller's SPI bus and release its pins.
/// \return HOST_OK, HOST_ERR_NOT_FOUND when the caller owns no open bus,
///         HOST_ERR_NO_CAPABILITY.
int host_spi_close   (void);

/** \} */

/**
 * \defgroup lockscreen Lockscreen quick-action slot
 * \brief Register a single lockscreen quick-action for background plugins.
 *
 * A plugin may register exactly one item that appears in the lockscreen
 * context menu (opened by KEY_MENU). When the user selects it, the plugin's
 * `plugin_on_action(action_id, 0, 0)` fires. The label is an i18n key
 * resolved per-language via \ref host_i18n_tr_key.
 * \{
 */

/// \brief Publish (or replace) the plugin's lockscreen quick-action.
int host_lockscreen_register_action  (const char* label_key, uint32_t action_id);

/// \brief Remove the plugin's lockscreen quick-action.
int host_lockscreen_unregister_action(void);

/// \brief Raise a persistent Y/N alert over whatever is on screen of the
///        unlocked badge, that stays until the user answers or the badge locks.
///
/// Intended for background plugins that need to reach the user while their view
/// is not in front. The alert overlays the current screen as a modal and does
/// not auto-dismiss. Locking the badge closes it and answers N. When the user
/// answers, the originating plugin's
/// `plugin_on_action(action_id, 0, user_data)` fires with `user_data=1` for Y
/// (confirm) or `user_data=0` for N (cancel); the answer is routed to that plugin
/// even while it is running in the background. Only one alert can be pending at a time:
/// a new alert replaces the plugin's own, never one of another plugin. The alert of a
/// plugin that is not in the foreground starts with the plugin's name.
/// \param text      Message to display (UTF-8; HTML entities are decoded).
/// \param icon      One of UI_ICON_* (ERROR/ALERT pick a matching glyph).
/// \param action_id Action id echoed back to the plugin with the answer.
/// \return HOST_OK, HOST_ERR_INVALID_ARG for a NULL text, HOST_ERR_NO_CAPABILITY
///         without an active plugin, or HOST_ERR_BUSY on the locked badge or
///         while a firmware confirmation, a PIN entry or another plugin's alert is open.
int host_lockscreen_alert            (const char* text, uint8_t icon, uint32_t action_id);

/** \} */

#if defined(__wasm__)
#pragma clang attribute pop
#endif

#ifdef __cplusplus
}
#endif

#endif /* CDC_BADGE_HOST_API_H */
