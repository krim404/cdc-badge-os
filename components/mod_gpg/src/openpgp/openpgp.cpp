/**
 * \brief OpenPGP smart-card application implementation for CDC Badge.
 *
 * Based on pico-openpgp (https://github.com/polhenarejos/pico-openpgp),
 * adapted for CDC Badge and TROPIC01 secure element integration.
 * Specification target: OpenPGP Smart Card Application 3.4.1.
 */

#include "mod_gpg/openpgp/openpgp.h"
#include "cdc_scard/apdu.h"
#include "cdc_scard/applet.h"
#include "cdc_scard/ccid.h"
#include "cdc_scard/mgmt.h"
#include "cdc_scard/resp_chain.h"
#include "mod_gpg/openpgp/algo_attr.h"
#include "mod_gpg/openpgp/cardholder.h"
#include "mod_gpg/openpgp/constants.h"
#include "cdc_log.h"
#include "mod_gpg/gpg.h"
#include "mod_gpg/GpgStorage.h"
#include "attestation.h"
#include "ecdh.h"
#include "soft_key.h"
#include "trng.h"
#include "mod_gpg/openpgp/kdf.h"
#include "mod_gpg/openpgp/uif.h"
#include "fingerprint.h"
#include "cdc_core/Rsa.h"
#include "cdc_core/Crypto.h"
#include "cdc_core/NvsSpace.h"
#include "cdc_core/pin_storage_c.h"
#include "cdc_core/PinManager.h"
#include "cdc_core/feedback_report.h"
#include "cdc_core/usb_applet_lock.h"
#include "cdc_core/MainWatchdog.h"
#include "cdc_hal/ISecureElement.h"
#include "cdc_hal/IPowerManager.h"
#include "cdc_views/TouchConfirm.h"
#include <mbedtls/platform_util.h>
#include <esp_attr.h>
#include <esp_timer.h>
#include <algorithm>
#include <atomic>
#include <cstddef>
#include <initializer_list>
#include <mutex>
#include <string.h>
#include <time.h>
#include <esp_mac.h>       // For esp_efuse_mac_get_default()
#include <nvs_flash.h>
#include <nvs.h>
#include <esp_random.h>

static const char *TAG = "OpenPGP";

/**
 * \brief Lock over the card state, the key slots and the APDU buffers.
 *
 * The main task takes it in every public function of this file (StateGuard).
 * The CCID callbacks run under the smartcard dispatcher lock and must not wait
 * for the main task, so they only try it: openpgp_process_apdu answers 6F00
 * while the main task holds it, openpgp_deselect leaves a pending reset that
 * the next APDU applies. A command waiting for a touch on the badge holds it
 * and gives up as soon as the main task waits for it.
 */
static std::recursive_mutex s_lock;
static std::atomic<bool> s_reset_pending{false};

/** \brief Main-task callers waiting for s_lock. */
static std::atomic<int> s_lock_waiters{0};

/**
 * \brief Holds s_lock for a main-task function. The wait pauses the main-task
 *        watchdog: the CCID worker may hold the lock for a long APDU (RSA key
 *        generation).
 */
class StateGuard {
public:
    explicit StateGuard(std::recursive_mutex& lock) : lock_(lock) {
        const cdc::core::MainWatchdogPause pause;
        s_lock_waiters++;
        lock_.lock();
        s_lock_waiters--;
    }
    ~StateGuard() { lock_.unlock(); }
    StateGuard(const StateGuard&) = delete;
    StateGuard& operator=(const StateGuard&) = delete;

private:
    std::recursive_mutex& lock_;
};

/**
 * \brief Holds s_lock only when it is free. Never counts as a waiter, so a
 *        touch wait of the CCID worker is not aborted by it.
 */
class TryStateGuard {
public:
    explicit TryStateGuard(std::recursive_mutex& lock) : lock_(lock), owned_(lock.try_lock()) {}
    ~TryStateGuard() { if (owned_) lock_.unlock(); }
    TryStateGuard(const TryStateGuard&) = delete;
    TryStateGuard& operator=(const TryStateGuard&) = delete;
    bool owned() const { return owned_; }

private:
    std::recursive_mutex& lock_;
    bool owned_;
};

/** \brief Counts every state applied to RAM (openpgp_state_generation()). */
static std::atomic<uint32_t> s_state_generation{0};

/** \brief Current time for the touch confirmation. */
static int64_t touch_now_ms() {
    return esp_timer_get_time() / 1000;
}

/**
 * \brief A command waiting for a touch gives up when another task waits for
 *        the dispatcher lock or the main task waits for s_lock.
 */
static bool touch_abort() {
    return scard_lock_wanted() || s_lock_waiters.load() > 0;
}

/** \brief Touch confirmation of the UIF; GpgModule shows its prompts. */
static cdc::ui::TouchConfirm s_touch(touch_now_ms, touch_abort);

cdc::ui::TouchConfirm& openpgp_touch() {
    return s_touch;
}

/**
 * \brief Returns secure-element instance used by OpenPGP backend.
 * \return Pointer to secure-element abstraction.
 */
static cdc::hal::ISecureElement* get_se() {
    return cdc::hal::getSecureElementInstance();
}

/**
 * \brief Reads ECC public key from secure element and exposes curve metadata.
 * \param slot ECC slot index.
 * \param pubkey Output buffer: P-256 as X||Y (64 bytes), Ed25519 as 32 bytes.
 * \param max_len Capacity of `pubkey`, at least `P256_RAW_PUBKEY_SIZE`.
 * \param curve_out Optional output curve identifier.
 * \return `true` when the slot holds a key.
 */
static bool se_ecc_key_read(uint8_t slot, uint8_t* pubkey, size_t max_len, uint8_t* curve_out) {
    auto* se = get_se();
    if (!se || !pubkey || max_len < P256_RAW_PUBKEY_SIZE) return false;
    cdc::hal::EccCurve curve = cdc::hal::EccCurve::P256;
    auto res = se->eccGetPublicKey(slot, pubkey, &curve);
    if (res != cdc::hal::SeResult::OK) return false;
    if (curve_out) {
        *curve_out = (curve == cdc::hal::EccCurve::ED25519) ? CDC_CURVE_ED25519 : CDC_CURVE_P256;
    }
    return true;
}

/** \brief Maps a `CDC_CURVE_*` identifier to the secure-element curve. */
static cdc::hal::EccCurve se_curve(uint8_t curve) {
    return (curve == CDC_CURVE_ED25519) ? cdc::hal::EccCurve::ED25519 : cdc::hal::EccCurve::P256;
}

/** \brief Erases an ECC slot; an empty slot counts as erased. */
static bool se_ecc_key_delete(uint8_t slot) {
    auto* se = get_se();
    if (!se) return false;
    const cdc::hal::SeResult res = se->eccDelete(slot);
    return res == cdc::hal::SeResult::OK || res == cdc::hal::SeResult::SLOT_EMPTY;
}

/**
 * \brief Puts a new key into an empty ECC slot: generated on the chip, or
 *        imported when `scalar` is given.
 * \param slot ECC slot index.
 * \param curve Curve identifier (`CDC_CURVE_*`).
 * \param scalar 32-byte private scalar to import, or `nullptr` to generate.
 * \return `true` if the slot holds the new key.
 */
static bool se_ecc_key_store(uint8_t slot, uint8_t curve, const uint8_t* scalar) {
    auto* se = get_se();
    if (!se) return false;
    const cdc::hal::SeResult res = scalar ? se->eccImport(slot, scalar, se_curve(curve))
                                          : se->eccGenerate(slot, se_curve(curve));
    if (res != cdc::hal::SeResult::OK) {
        LOG_E(TAG, "ECC slot %u: key not stored (%d)", slot, static_cast<int>(res));
        return false;
    }
    return true;
}

/** \brief Hash lengths accepted for P-256 ECDSA: SHA-1 (20) up to SHA-512 (64). */
static constexpr size_t ECDSA_HASH_MIN = 20;
static constexpr size_t ECDSA_HASH_MAX = 64;

/** \brief Returns `true` for a host hash length the P-256 ECDSA path accepts. */
static bool ecdsa_hash_len_valid(size_t len) {
    return len >= ECDSA_HASH_MIN && len <= ECDSA_HASH_MAX;
}

/**
 * \brief Signs a host-supplied hash with a secure-element P-256 key without
 *        hashing it again. The signed value is the leftmost 256 bits of the
 *        hash; a shorter hash is its integer value (FIPS 186-4 section 6.4).
 * \param slot ECC slot index.
 * \param hash Hash to sign, length checked by ecdsa_hash_len_valid().
 * \param hash_len Hash length.
 * \param sig Output 64-byte signature buffer (R || S).
 * \return `true` if signing succeeded.
 */
static bool se_ecdsa_sign_digest(uint8_t slot, const uint8_t* hash, size_t hash_len,
                                 uint8_t* sig) {
    auto* se = get_se();
    if (!se || !hash || !sig || !ecdsa_hash_len_valid(hash_len)) return false;
    uint8_t digest[SHA256_DIGEST_SIZE] = {};
    if (hash_len >= SHA256_DIGEST_SIZE) {
        memcpy(digest, hash, SHA256_DIGEST_SIZE);
    } else {
        memcpy(digest + SHA256_DIGEST_SIZE - hash_len, hash, hash_len);
    }
    size_t sig_len = 64;
    return se->ecdsaSignDigest(slot, digest, sig, &sig_len) == cdc::hal::SeResult::OK;
}

/**
 * \brief Signs a message using secure-element EdDSA key.
 * \param slot ECC slot index.
 * \param msg Message bytes.
 * \param msg_len Message length.
 * \param sig Output signature buffer.
 * \return `true` if signing succeeded.
 */
static bool se_eddsa_sign(uint8_t slot, const uint8_t* msg, size_t msg_len, uint8_t* sig) {
    auto* se = get_se();
    if (!se || !msg || !sig) return false;
    return se->eddsaSign(slot, msg, msg_len, sig) == cdc::hal::SeResult::OK;
}

/**
 * \brief Fills buffer with secure random bytes, with ESP fallback.
 * \param buf Output buffer.
 * \param len Number of bytes to generate.
 */
static void se_random_fill(uint8_t* buf, size_t len) {
    auto* se = get_se();
    if (se && se->getRandom(buf, static_cast<uint16_t>(len))) {
        return;
    }
    esp_fill_random(buf, len);
}

/**
 * \brief OpenPGP Application ID (RID + PIX), initialized dynamically.
 *
 * `D2 76 00 01 24 01` = OpenPGP RID.
 * Structure: RID(6) + Version(2) + Manufacturer(2) + Serial(4) + RFU(2) = 16 bytes.
 */
static uint8_t s_openpgp_aid[16] = {
    0xD2, 0x76, 0x00, 0x01, 0x24, 0x01,  // RID + Application (OpenPGP)
    0x03, 0x04,                           // Version 3.4
    0x00, 0x00,                           // Manufacturer (set in init)
    0x00, 0x00, 0x00, 0x00,              // Serial number (set in init from MAC)
    0x00, 0x00                            // RFU
};
/** \brief Position of the 4-byte serial number in the AID. */
static constexpr size_t AID_SERIAL_OFFSET = 10;
const uint8_t* OPENPGP_AID = s_openpgp_aid;
const uint8_t OPENPGP_AID_LEN = sizeof(s_openpgp_aid);

/**
 * \brief ATR is defined in `ccid.cpp` and accessed via `ccid_get_atr()`.
 */

static_assert(OPENPGP_PW1_MIN_LEN == cdc::core::PinManager::PW1_MIN, "PW1 minimum differs from the PIN store");
static_assert(OPENPGP_PW3_MIN_LEN == cdc::core::PinManager::PW3_MIN, "PW3 minimum differs from the PIN store");
static_assert(OPENPGP_PIN_MAX_LEN == cdc::core::PinManager::PIN_MAX, "PIN maximum differs from the PIN store");
static_assert(OPENPGP_USER_ID_MAX == GPG_USER_ID_MAX, "user id size differs from the GPG module");

/**
 * \brief Application session/authentication state (access status per
 * OpenPGP 3.4 §7.2.2). PW1 has two independent states: mode 81 opens
 * PSO:CDS, mode 82 opens PSO:DECIPHER and INTERNAL AUTHENTICATE.
 */
static bool app_selected = false;
static bool pw1_cds_verified = false;
static bool pw1_other_verified = false;
static bool pw3_verified = false;

/** \brief Digital signature counter (DO 93, 3 bytes); stays at its maximum. */
static constexpr uint32_t SIG_COUNT_MAX = 0xFFFFFF;
static uint32_t sig_count = 0;

/**
 * \brief Roles of the four keys, the index of every per-role array. ATT is the
 *        attestation key (Yubico), which signs statements about the others.
 */
static constexpr int ROLE_SIG = 0;
static constexpr int ROLE_DEC = 1;
static constexpr int ROLE_AUT = 2;
static constexpr int ROLE_ATT = 3;
static constexpr int ROLE_COUNT = 4;
/** \brief Roles 0.9.4 knows; they have fields of their own in the stored state. */
static constexpr int CARD_ROLES = ROLE_ATT;

/** \brief Key origin per role, the status byte of DO DE (OpenPGP 3.4 §4.4.3.8). */
static constexpr uint8_t KEY_ORIGIN_NONE = 0x00;
static constexpr uint8_t KEY_ORIGIN_GENERATED = 0x01;
static constexpr uint8_t KEY_ORIGIN_IMPORTED = 0x02;
static uint8_t key_origin[ROLE_COUNT] = {};

/** \brief Active storage bank per key role (GpgStorage.h, soft_key.h). */
static bool key_bank_alt[ROLE_COUNT] = {};

/** \brief User interaction flag per key role (uif.h, DOs D6 to D9). */
static uint8_t uif_mode[ROLE_COUNT] = {};

/**
 * \brief PW status byte 1 (DO C4), changeable with PUT DATA C4 under PW3:
 * PW1 in mode 81 stays verified for one or for several PSO:CDS commands.
 */
static constexpr uint8_t PW1_STATUS_SINGLE = 0x00;
static constexpr uint8_t PW1_STATUS_MULTIPLE = 0x01;
static uint8_t pw1_status = PW1_STATUS_MULTIPLE;

/**
 * \brief PinManager::pwChangeCount() when the access status was last
 * checked. A different count means PW1 or PW3 changed since.
 */
static uint32_t s_pw_changes_seen = 0;

/**
 * \brief Resetting Code (RC), optional per OpenPGP 3.4.1 §4.3.2. When set,
 * the host can unblock PW1 with the RC instead of PW3 (RESET RETRY COUNTER
 * with P1=0x00). The signed state blob in NVS holds its iterated salted hash,
 * its length and its retry counter; a try is stored before the comparison.
 */
#define OPENPGP_RC_MIN_LEN 8
static constexpr size_t RC_SALT_SIZE = 16;
static constexpr size_t RC_HASH_SIZE = 32;
/** \brief Longest Resetting Code: a SHA-512 KDF-DO pre-hash, like PW1 and PW3. */
static constexpr size_t RC_REF_MAX = cdc::core::PinManager::PW_REF_MAX;
static constexpr size_t RC_KDF_TOTAL_BYTES = 100000;
static uint8_t s_rc_salt[RC_SALT_SIZE] = {0};
static uint8_t s_rc_hash[RC_HASH_SIZE] = {0};
static uint8_t s_rc_len = 0;
static uint8_t s_rc_retries = 0;

/**
 * \brief Iterated-salted SHA-256 over salt||rc for resetting-code storage.
 *        Same construction as PinManager::computeKdfHash (OpenPGP S2K).
 */
static bool compute_rc_hash(const uint8_t* rc, size_t rc_len,
                            const uint8_t* salt, uint8_t* hash_out) {
    if (!rc || !salt || !hash_out || rc_len == 0 || rc_len > RC_REF_MAX) {
        return false;
    }
    uint8_t buffer[RC_SALT_SIZE + RC_REF_MAX];
    memcpy(buffer, salt, RC_SALT_SIZE);
    memcpy(buffer + RC_SALT_SIZE, rc, rc_len);
    const size_t combined = RC_SALT_SIZE + rc_len;

    cdc::crypto::Hasher hasher(cdc::crypto::Hash::Sha256);
    size_t processed = 0;
    while (processed < RC_KDF_TOTAL_BYTES) {
        const size_t chunk = (RC_KDF_TOTAL_BYTES - processed < combined)
                                 ? (RC_KDF_TOTAL_BYTES - processed)
                                 : combined;
        hasher.update(buffer, chunk);
        processed += chunk;
    }
    mbedtls_platform_zeroize(buffer, sizeof(buffer));
    return hasher.finish(hash_out);
}

/**
 * \brief Algorithm per key role, set with PUT DATA C1, C2, C3 and DA. With
 * `role_is_rsa[r]` the key is RSA with the attributes `role_rsa_*`, otherwise
 * it is an ECC key on `role_curve[r]` (`CDC_CURVE_*`).
 *
 * Where a key is: Ed25519 and P-256 of SIG and AUT in the TROPIC01, P-256 of
 * DEC and RSA of SIG, DEC and AUT sealed in R-Memory (GpgStorage.h), everything
 * else sealed in the key store (soft_key.h, role_in_keystore()).
 */
static constexpr uint8_t DEFAULT_CURVES[ROLE_COUNT] = {CDC_CURVE_ED25519, CDC_CURVE_P256,
                                                       CDC_CURVE_ED25519, CDC_CURVE_P256};
static uint8_t role_curve[ROLE_COUNT] = {CDC_CURVE_ED25519, CDC_CURVE_P256, CDC_CURVE_ED25519, CDC_CURVE_P256};
static bool     role_is_rsa[ROLE_COUNT]     = {};
static uint16_t role_rsa_n_bits[ROLE_COUNT] = {};
static uint16_t role_rsa_e_bits[ROLE_COUNT] = {};
static uint8_t  role_rsa_fmt[ROLE_COUNT]    = {};

/**
 * \brief KDF-DO (tag 0xF9) state. When `kdf_active` the host pre-hashes the
 * PINs before VERIFY / CHANGE REFERENCE DATA / RESET RETRY COUNTER, and every
 * PW1/PW3 value must be exactly `kdf_pin_len` bytes. The raw DO bytes are
 * echoed back on GET DATA 0xF9.
 */
/**
 * \brief Maximum length of the special DOs without a fixed length (login
 *        data, URL, KDF-DO), announced in DO C0.
 */
static constexpr size_t SPECIAL_DO_MAX = 255;

static bool    kdf_active = false;
static uint8_t kdf_pin_len = 0;          // 32 (SHA-256) or 64 (SHA-512)
static uint8_t kdf_do_bytes[SPECIAL_DO_MAX] = {};
static uint8_t kdf_do_len = 0;

/**
 * \brief Card lifecycle state per OpenPGP 3.4.1 §7.2.18.
 *
 * `false` = operational, `true` = terminated. While terminated the dispatcher
 * accepts only SELECT and ACTIVATE FILE; everything else returns
 * SW_FILE_TERMINATED (0x6285). ACTIVATE FILE wipes keys, DOs and PINs back to
 * factory defaults.
 */
static bool card_terminated = false;

/**
 * \brief Response chaining (cdc_scard/resp_chain.h): a response longer than
 * the Le window goes out with 61xx and its rest waits in g_resp_buffer for
 * GET RESPONSE (INS 0xC0, ISO 7816-4 §5.3.4). Any command other than GET
 * RESPONSE drops the rest.
 *
 * The 4 kB buffer holds the largest OpenPGP DOs (Cardholder Certificate,
 * Application Related Data with full key info).
 */
EXT_RAM_BSS_ATTR static uint8_t g_resp_buffer[4096];
static resp_chain_t g_out = {g_resp_buffer, 0, 0};

/**
 * \brief Command-chaining accumulator (ISO 7816-4 §5.1.1).
 *
 * The host sets the CLA chaining bit (0x10) on every intermediate APDU and
 * clears it on the last one. We accumulate the command data here until the
 * final chunk arrives, then dispatch a single synthetic APDU. Triggered by
 * gpg key import (RSA / large ECC), large PUT DATA (e.g. cardholder cert),
 * and PSO:DECIPHER with extended Cipher DOs.
 */
EXT_RAM_BSS_ATTR static uint8_t g_chain_buffer[4096];
static size_t   g_chain_len = 0;
static bool     g_chain_active = false;
static uint8_t  g_chain_ins = 0;
static uint8_t  g_chain_p1 = 0;
static uint8_t  g_chain_p2 = 0;

/**
 * \brief Drops the command chain and wipes the data it collected (key
 *        imports pass through it).
 */
static void chain_reset(void) {
    mbedtls_platform_zeroize(g_chain_buffer, g_chain_len);
    g_chain_len = 0;
    g_chain_active = false;
    g_chain_ins = 0;
    g_chain_p1 = 0;
    g_chain_p2 = 0;
}

/**
 * \brief Drops a pending GET RESPONSE remainder and wipes it.
 */
static void response_reset(void) {
    resp_chain_clear(&g_out);
}

/**
 * \brief Le window for resp_chain_emit: without Le the whole response goes
 *        out at once, as far as resp_max allows.
 */
static uint32_t chain_window(uint32_t le, size_t resp_max) {
    return le ? le : static_cast<uint32_t>(resp_max);
}

/**
 * \brief Sets PW1 in both modes to "not verified".
 */
static void clear_pw1_access(void) {
    pw1_cds_verified = false;
    pw1_other_verified = false;
}

/**
 * \brief Sets PW1 and PW3 to "not verified".
 */
static void clear_access_status(void) {
    clear_pw1_access();
    pw3_verified = false;
}

/**
 * \brief NVS namespace used for OpenPGP persistent data.
 */
#define NVS_NAMESPACE "openpgp"
#define NVS_STATE_KEY "state"

/**
 * \brief Single-blob persistent OpenPGP runtime state.
 *
 * One nvs_set_blob per save keeps NVS page fragmentation bounded: the
 * default 20 KB NVS partition is shared with every other module and the
 * old per-field layout (~21 entries) silently filled up under load.
 */
/** \brief DO 5B holds up to 39 bytes, DO 5F2D up to four language codes. */
static constexpr size_t CARDHOLDER_NAME_SIZE = 40;
static constexpr size_t CARDHOLDER_LANG_SIZE = 9;

/** \brief Attributes of the attestation key; all zero for a card that has none. */
struct __attribute__((packed)) AttestationState {
    uint8_t  is_rsa;
    uint16_t rsa_n_bits;
    uint16_t rsa_e_bits;
    uint8_t  rsa_fmt;
    uint8_t  curve;  ///< stored_curve()
    uint8_t  fingerprint[OPENPGP_FINGERPRINT_SIZE];
    uint8_t  ca_fingerprint[OPENPGP_FINGERPRINT_SIZE];
    uint8_t  gen_time[4];
    uint8_t  origin;
    uint8_t  bank_alt;
    uint8_t  uif;
};

struct __attribute__((packed)) OpenpgpNvsState {
    uint8_t  schema_version;
    uint8_t  card_terminated;
    uint8_t  selected_curve_sig;
    uint8_t  selected_curve_aut;
    uint8_t  rc_len;
    uint8_t  rc_retries;
    uint8_t  rc_salt[RC_SALT_SIZE];
    uint8_t  rc_hash[RC_HASH_SIZE];
    uint32_t sig_count;
    uint8_t  fingerprint_sig[OPENPGP_FINGERPRINT_SIZE];
    uint8_t  fingerprint_dec[OPENPGP_FINGERPRINT_SIZE];
    uint8_t  fingerprint_aut[OPENPGP_FINGERPRINT_SIZE];
    uint8_t  ca_fp_1[OPENPGP_FINGERPRINT_SIZE];
    uint8_t  ca_fp_2[OPENPGP_FINGERPRINT_SIZE];
    uint8_t  ca_fp_3[OPENPGP_FINGERPRINT_SIZE];
    uint8_t  gen_time_sig[4];
    uint8_t  gen_time_dec[4];
    uint8_t  gen_time_aut[4];
    uint8_t  cardholder_sex;
    char     cardholder_name[CARDHOLDER_NAME_SIZE];
    char     cardholder_lang[CARDHOLDER_LANG_SIZE];
    char     cardholder_url[SPECIAL_DO_MAX + 1];
    char     cardholder_login[SPECIAL_DO_MAX + 1];
    uint8_t  role_is_rsa[3];
    uint16_t role_rsa_n_bits[3];
    uint16_t role_rsa_e_bits[3];
    uint8_t  role_rsa_fmt[3];
    uint8_t  kdf_active;
    uint8_t  kdf_pin_len;
    uint8_t  kdf_do_len;
    uint8_t  kdf_do_bytes[SPECIAL_DO_MAX];
    uint8_t  pw1_status;
    char     user_id[OPENPGP_USER_ID_MAX];
    uint8_t  key_origin[3];
    uint8_t  key_bank_alt[3];
    uint8_t  uif[3];
    // Schema 7 ends here. The rest is stored only when it is needed.
    uint8_t  dec_curve;  ///< stored_curve()
    AttestationState att;
};

/**
 * \brief The state is stored in the format of 0.9.4 (schema 7) as long as that
 *        holds it, and with its full length (schema 8) once the DEC or ATT key
 *        needs the additional fields or a key uses P-384.
 */
static constexpr uint8_t OPENPGP_NVS_SCHEMA_BASE = 7;
static constexpr uint8_t OPENPGP_NVS_SCHEMA_FULL = 8;
static constexpr size_t STATE_SIZE_BASE = offsetof(OpenpgpNvsState, dec_curve);
static constexpr size_t STATE_SIZE_FULL = sizeof(OpenpgpNvsState);

/** \brief Curve of DEC and ATT in the stored state and back: 0 is their default, P-256. */
static constexpr uint8_t stored_curve(uint8_t curve) { return curve ^ CDC_CURVE_P256; }

/**
 * \brief Data object storage buffers (fingerprints and related metadata).
 */
static uint8_t fingerprint_sig[OPENPGP_FINGERPRINT_SIZE] = {0};
static uint8_t fingerprint_dec[OPENPGP_FINGERPRINT_SIZE] = {0};
static uint8_t fingerprint_aut[OPENPGP_FINGERPRINT_SIZE] = {0};
static uint8_t fingerprint_att[OPENPGP_FINGERPRINT_SIZE] = {0};

/**
 * \brief Key-generation timestamps (4-byte big-endian Unix time each).
 */
static uint8_t gen_time_sig[4] = {0};
static uint8_t gen_time_dec[4] = {0};
static uint8_t gen_time_aut[4] = {0};
static uint8_t gen_time_att[4] = {0};

/**
 * \brief Optional CA fingerprints for trust-chain metadata.
 */
static uint8_t ca_fp_1[OPENPGP_FINGERPRINT_SIZE] = {0};
static uint8_t ca_fp_2[OPENPGP_FINGERPRINT_SIZE] = {0};
static uint8_t ca_fp_3[OPENPGP_FINGERPRINT_SIZE] = {0};
static uint8_t ca_fp_4[OPENPGP_FINGERPRINT_SIZE] = {0};

/**
 * \brief Cardholder profile data stored in NVS.
 */
static char cardholder_name[CARDHOLDER_NAME_SIZE] = {0};    // "Surname<<Firstname"
static char cardholder_lang[CARDHOLDER_LANG_SIZE] = "en";   // ISO 639-1 codes
static uint8_t cardholder_sex = 0x39;      // '9' = not applicable
static char cardholder_url[SPECIAL_DO_MAX + 1] = {0};      // URL for public key retrieval
static char cardholder_login[SPECIAL_DO_MAX + 1] = {0};    // Login data
static char own_user_id[OPENPGP_USER_ID_MAX] = {0};  // user id of the own OpenPGP key

/**
 * \brief DO 5F52: the historical bytes of the ATR.
 */
static const uint8_t HIST_BYTES[] = {CCID_HISTORICAL_BYTES};

/**
 * \brief Content of DO 7F74 "General feature management" (OpenPGP 3.4.1
 *        §4.1.3.2): tag 81 with one feature byte. The badge announces its
 *        display (b8) and the button (b6) that confirms operations under a
 *        user interaction flag (DOs D6 to D8).
 */
static constexpr uint8_t GEN_FEATURE_TAG     = 0x81;
static constexpr uint8_t GEN_FEATURE_DISPLAY = 0x80;
static const uint8_t GEN_FEATURE_MGMT[] = {GEN_FEATURE_TAG, 0x01,
                                           GEN_FEATURE_DISPLAY | UIF_FEATURE_BUTTON};

/** \brief Universal tag and length of a 2-byte unsigned integer in DO 7F66. */
static constexpr uint8_t EXT_LENGTH_INT_TAG = 0x02;
static constexpr uint8_t EXT_LENGTH_INT_LEN = 0x02;
/** \brief Content length of DO 7F66: two integers, each with tag and length. */
static constexpr size_t EXT_LENGTH_LEN = 2 * (2 + EXT_LENGTH_INT_LEN);
/** \brief DO 7F66 with its tag (2 bytes) and length (1 byte). */
static constexpr size_t EXT_LENGTH_DO_LEN = 3 + EXT_LENGTH_LEN;

/** \brief Largest challenge GET CHALLENGE returns. */
static constexpr size_t CHALLENGE_MAX = 255;

/**
 * \brief Extended capabilities (DO C0, OpenPGP 3.4.1 §4.4.3.7). Byte 1:
 * GET CHALLENGE, key import, PW status changeable (PUT DATA C4), algorithm
 * attributes changeable, PSO:DEC/ENC with AES, KDF-DO. No secure messaging,
 * no private use DOs.
 */
static constexpr uint8_t EXT_CAPABILITIES[] = {
    0x77,
    0x00,       // SM Algorithm: none
    0x00, CHALLENGE_MAX,    // Max GET CHALLENGE length
    0x08, 0x00, // Max Cardholder Certificate length: 2048 bytes
    0x00, SPECIAL_DO_MAX,   // Max special DO length
    0x00,       // PIN block 2 format not supported
    0x00,       // MSE for key numbers 2 and 3 not supported
};

/**
 * \brief TLV builder helper functions.
 */

/**
 * \brief Writes a TLV tag using one or two bytes.
 * \param buf Output buffer receiving the tag bytes.
 * \param tag TLV tag value.
 * \return Number of bytes written to `buf`.
 */
static size_t tlv_write_tag(uint8_t *buf, uint16_t tag) {
    if (tag > 0xFF) {
        buf[0] = (tag >> 8) & 0xFF;
        buf[1] = tag & 0xFF;
        return 2;
    }
    buf[0] = tag & 0xFF;
    return 1;
}

/**
 * \brief Writes a TLV length field using DER length encoding.
 * \param buf Output buffer receiving the encoded length.
 * \param len Length value to encode.
 * \return Number of bytes written to `buf`.
 */
static size_t tlv_write_len(uint8_t *buf, size_t len) {
    if (len < 128) {
        buf[0] = len;
        return 1;
    } else if (len < 256) {
        buf[0] = 0x81;
        buf[1] = len;
        return 2;
    } else {
        buf[0] = 0x82;
        buf[1] = (len >> 8) & 0xFF;
        buf[2] = len & 0xFF;
        return 3;
    }
}

/**
 * \brief Builds complete TLV object and returns total encoded length.
 * \param buf Output buffer.
 * \param buf_max Maximum size of `buf`.
 * \param tag TLV tag.
 * \param value Optional value bytes.
 * \param value_len Value length.
 * \return Total bytes written to `buf`.
 */
static size_t tlv_build(uint8_t *buf, size_t buf_max, uint16_t tag,
                        const uint8_t *value, size_t value_len) {
    size_t pos = 0;
    pos += tlv_write_tag(buf + pos, tag);
    pos += tlv_write_len(buf + pos, value_len);
    if (value && value_len > 0) {
        memcpy(buf + pos, value, value_len);
        pos += value_len;
    }
    return pos;
}

/**
 * \brief Builders for OpenPGP application-related data objects.
 */

/**
 * \brief Key role discriminator used for algorithm-attribute selection.
 */
typedef enum {
    KEY_TYPE_SIG = 0,  // Signature (ECDSA/EdDSA)
    KEY_TYPE_DEC = 1,  // Decryption (ECDH)
    KEY_TYPE_AUT = 2,  // Authentication (ECDSA/EdDSA)
    KEY_TYPE_ATT = 3   // Attestation (ECDSA)
} key_type_t;

/** \brief RSA exponent length announced in the algorithm attributes: that of 65537. */
static constexpr uint16_t RSA_ATTR_E_BITS = 17;

/** \brief RSA import format "standard" (OpenPGP 3.4.1 §4.4.3.10). */
static constexpr uint8_t RSA_IMPORT_FMT_STANDARD = 0x00;

/** \brief Largest algorithm-attribute value: algorithm id, curve OID, import format. */
static constexpr size_t ALGO_ATTR_MAX = 16;

/** \brief ECC algorithm attributes of role `r` on `curve`, without the import-format byte. */
static algo_attr_t ecc_algo_attr(int r, uint8_t curve) {
    algo_attr_t attr = {};
    attr.algo_id = r == ROLE_DEC               ? ALGO_ATTR_ID_ECDH
                   : curve == CDC_CURVE_ED25519 ? ALGO_ATTR_ID_EDDSA
                                                : ALGO_ATTR_ID_ECDSA;
    switch (curve) {
        case CDC_CURVE_ED25519: attr.curve = ALGO_ATTR_CURVE_ED25519; break;
        case CDC_CURVE_P384:    attr.curve = ALGO_ATTR_CURVE_P384; break;
        case CDC_CURVE_X25519:  attr.curve = ALGO_ATTR_CURVE_X25519; break;
        default:                attr.curve = ALGO_ATTR_CURVE_P256; break;
    }
    return attr;
}

/** \brief `CDC_CURVE_*` of parsed algorithm attributes. */
static uint8_t attr_curve(const algo_attr_t &attr) {
    switch (attr.curve) {
        case ALGO_ATTR_CURVE_ED25519: return CDC_CURVE_ED25519;
        case ALGO_ATTR_CURVE_P384:    return CDC_CURVE_P384;
        case ALGO_ATTR_CURVE_X25519:  return CDC_CURVE_X25519;
        default:                      return CDC_CURVE_P256;
    }
}

/** \brief RSA algorithm attributes. */
static algo_attr_t rsa_algo_attr(uint16_t n_bits, uint16_t e_bits, uint8_t import_fmt) {
    algo_attr_t attr = {};
    attr.algo_id = ALGO_ATTR_ID_RSA;
    attr.is_rsa = true;
    attr.rsa_n_bits = n_bits;
    attr.rsa_e_bits = e_bits;
    attr.rsa_import_fmt = import_fmt;
    return attr;
}

/**
 * \brief Encodes the algorithm attributes of a key role (DO C1, C2, C3 or DA)
 *        from its stored key type.
 * \param key_type Key role.
 * \param out Output, ALGO_ATTR_MAX bytes.
 * \return Encoded length, 0 if the stored role state does not encode.
 */
static size_t get_algo_attr(key_type_t key_type, uint8_t out[ALGO_ATTR_MAX]) {
    const int r = static_cast<int>(key_type);
    algo_attr_t attr;
    if (role_is_rsa[r]) {
        attr = rsa_algo_attr(role_rsa_n_bits[r],
                             role_rsa_e_bits[r] ? role_rsa_e_bits[r] : RSA_ATTR_E_BITS,
                             role_rsa_fmt[r]);
    } else {
        attr = ecc_algo_attr(r, role_curve[r]);
    }
    size_t len = 0;
    return algo_attr_build(&attr, out, ALGO_ATTR_MAX, &len) == ALGO_ATTR_OK ? len : 0;
}

/** \brief Length of DO C4 (PW Status Bytes). */
static constexpr size_t PW_STATUS_SIZE = 7;

/**
 * \brief Builds DO C4: PW1 status byte, maximum lengths of PW1, RC and PW3
 *        (with KDF active the length of the hash), remaining tries of PW1, RC
 *        and PW3.
 * \param out Output, PW_STATUS_SIZE bytes.
 */
static void build_pw_status(uint8_t out[PW_STATUS_SIZE]) {
    out[0] = pw1_status;
    memset(out + 1, kdf_active ? kdf_pin_len : OPENPGP_PIN_MAX_LEN, 3);
    out[4] = pin_storage_openpgp_pw1_retries();
    out[5] = s_rc_len > 0 ? s_rc_retries : static_cast<uint8_t>(0);
    out[6] = pin_storage_openpgp_pw3_retries();
}

/**
 * \brief Builds DO 7F66 "Extended length information" (OpenPGP 3.4.1
 *        §4.1.3.1), tag included: the maximum number of bytes in a command
 *        APDU and in a response APDU, the CCID message limits. Longer
 *        commands go by command chaining, longer responses by 61xx and
 *        GET RESPONSE.
 * \param out Output buffer of EXT_LENGTH_DO_LEN bytes.
 * \return EXT_LENGTH_DO_LEN.
 */
static size_t build_ext_length_info(uint8_t out[EXT_LENGTH_DO_LEN]) {
    const size_t cmd = ccid_max_apdu_length();
    const size_t rsp = ccid_max_response_apdu_length();
    const uint8_t content[EXT_LENGTH_LEN] = {
        EXT_LENGTH_INT_TAG, EXT_LENGTH_INT_LEN, static_cast<uint8_t>(cmd >> 8), static_cast<uint8_t>(cmd),
        EXT_LENGTH_INT_TAG, EXT_LENGTH_INT_LEN, static_cast<uint8_t>(rsp >> 8), static_cast<uint8_t>(rsp)};
    return tlv_build(out, EXT_LENGTH_DO_LEN, DO_EXT_LENGTH, content, sizeof(content));
}

static bool role_key_present(int r);

/** \brief Length of the Key Information DO `0xDE`: reference and status per key. */
static constexpr size_t KEY_INFO_LEN = 2 * ROLE_COUNT;

/**
 * \brief Builds the value of DO `0xDE` (Key Information, OpenPGP 3.4 §4.4.3.8):
 *        key reference and status (00 not present, 01 generated by the card,
 *        02 imported) for SIG, DEC, AUT and the attestation key (reference 81).
 * \param out Output buffer of KEY_INFO_LEN bytes.
 */
static void build_key_info(uint8_t out[KEY_INFO_LEN]) {
    for (int r = 0; r < ROLE_COUNT; ++r) {
        out[2 * r] = r == ROLE_ATT ? KEY_ATT : static_cast<uint8_t>(r + 1);
        out[2 * r + 1] = role_key_present(r) ? key_origin[r] : KEY_ORIGIN_NONE;
    }
}

/**
 * \brief Builds OpenPGP DO `0x6E` (Application Related Data).
 * \param buf Output buffer for the encoded TLV object.
 * \param buf_max Maximum size of `buf`.
 * \return Encoded length on success, or a negative error code.
 */
static int build_do_app_related(uint8_t *buf, size_t buf_max) {
    uint8_t inner[512];
    size_t inner_len = 0;

    // 4F: AID
    inner_len += tlv_build(inner + inner_len, sizeof(inner) - inner_len,
                           DO_AID, OPENPGP_AID, OPENPGP_AID_LEN);

    // 5F52: Historical bytes
    inner_len += tlv_build(inner + inner_len, sizeof(inner) - inner_len,
                           DO_HIST_BYTES, HIST_BYTES, sizeof(HIST_BYTES));

    // 7F66: Extended length information
    inner_len += build_ext_length_info(inner + inner_len);

    // 7F74: General feature management
    inner_len += tlv_build(inner + inner_len, sizeof(inner) - inner_len,
                           DO_GEN_FEATURE, GEN_FEATURE_MGMT, sizeof(GEN_FEATURE_MGMT));

    // 73: Discretionary data objects (nested)
    uint8_t discret[384];
    size_t discret_len = 0;

    // C0: Extended capabilities
    discret_len += tlv_build(discret + discret_len, sizeof(discret) - discret_len,
                             DO_EXT_CAP, EXT_CAPABILITIES, sizeof(EXT_CAPABILITIES));

    // C1, C2, C3, DA: Algorithm attributes (index order of key_type_t)
    const uint16_t algo_tags[] = {DO_ALGO_SIG, DO_ALGO_DEC, DO_ALGO_AUT, DO_ALGO_ATT};
    for (size_t r = 0; r < sizeof(algo_tags) / sizeof(algo_tags[0]); ++r) {
        uint8_t algo[ALGO_ATTR_MAX];
        const size_t algo_len = get_algo_attr(static_cast<key_type_t>(r), algo);
        if (algo_len == 0) return -1;
        discret_len += tlv_build(discret + discret_len, sizeof(discret) - discret_len,
                                 algo_tags[r], algo, algo_len);
    }

    // C4: PW Status Bytes
    uint8_t pw_status[PW_STATUS_SIZE];
    build_pw_status(pw_status);
    discret_len += tlv_build(discret + discret_len, sizeof(discret) - discret_len,
                             DO_PW_STATUS, pw_status, sizeof(pw_status));

    // C5: Fingerprints (SIG + DEC + AUT + ATT)
    uint8_t fps[ROLE_COUNT * OPENPGP_FINGERPRINT_SIZE];
    memcpy(fps + 0 * OPENPGP_FINGERPRINT_SIZE, fingerprint_sig, OPENPGP_FINGERPRINT_SIZE);
    memcpy(fps + 1 * OPENPGP_FINGERPRINT_SIZE, fingerprint_dec, OPENPGP_FINGERPRINT_SIZE);
    memcpy(fps + 2 * OPENPGP_FINGERPRINT_SIZE, fingerprint_aut, OPENPGP_FINGERPRINT_SIZE);
    memcpy(fps + 3 * OPENPGP_FINGERPRINT_SIZE, fingerprint_att, OPENPGP_FINGERPRINT_SIZE);
    discret_len += tlv_build(discret + discret_len, sizeof(discret) - discret_len,
                             0xC5, fps, sizeof(fps));  // 0xC5 = combined fingerprints (no separate constant)

    // C6: CA Fingerprints
    uint8_t ca_fps[ROLE_COUNT * OPENPGP_FINGERPRINT_SIZE];
    memcpy(ca_fps + 0 * OPENPGP_FINGERPRINT_SIZE, ca_fp_1, OPENPGP_FINGERPRINT_SIZE);
    memcpy(ca_fps + 1 * OPENPGP_FINGERPRINT_SIZE, ca_fp_2, OPENPGP_FINGERPRINT_SIZE);
    memcpy(ca_fps + 2 * OPENPGP_FINGERPRINT_SIZE, ca_fp_3, OPENPGP_FINGERPRINT_SIZE);
    memcpy(ca_fps + 3 * OPENPGP_FINGERPRINT_SIZE, ca_fp_4, OPENPGP_FINGERPRINT_SIZE);
    discret_len += tlv_build(discret + discret_len, sizeof(discret) - discret_len,
                             0xC6, ca_fps, sizeof(ca_fps));

    // CD: Generation dates (SIG + DEC + AUT + ATT)
    uint8_t gen_times[ROLE_COUNT * 4];
    memcpy(gen_times, gen_time_sig, 4);
    memcpy(gen_times + 4, gen_time_dec, 4);
    memcpy(gen_times + 8, gen_time_aut, 4);
    memcpy(gen_times + 12, gen_time_att, 4);
    discret_len += tlv_build(discret + discret_len, sizeof(discret) - discret_len,
                             0xCD, gen_times, sizeof(gen_times));

    // DE: Key information
    uint8_t key_info[KEY_INFO_LEN];
    build_key_info(key_info);
    discret_len += tlv_build(discret + discret_len, sizeof(discret) - discret_len,
                             DO_KEY_INFO, key_info, sizeof(key_info));

    // D6 to D9: User interaction flags
    const uint16_t uif_tags[] = {DO_UIF_SIG, DO_UIF_DEC, DO_UIF_AUT, DO_UIF_ATT};
    for (size_t r = 0; r < sizeof(uif_tags) / sizeof(uif_tags[0]); ++r) {
        uint8_t uif[UIF_DO_LEN];
        uif_build_do(uif_mode[r], uif);
        discret_len += tlv_build(discret + discret_len, sizeof(discret) - discret_len,
                                 uif_tags[r], uif, sizeof(uif));
    }

    // Add discretionary DOs to inner
    inner_len += tlv_build(inner + inner_len, sizeof(inner) - inner_len,
                           0x73, discret, discret_len);

    // Build final 6E response
    size_t total = 0;
    total += tlv_write_tag(buf + total, 0x6E);
    total += tlv_write_len(buf + total, inner_len);
    memcpy(buf + total, inner, inner_len);
    total += inner_len;

    return total;
}

/**
 * \brief Builds OpenPGP DO `0x65` (Cardholder Related Data).
 * \param buf Output buffer for the encoded TLV object.
 * \param buf_max Maximum size of `buf`.
 * \return Encoded length on success, or a negative error code.
 */
static int build_do_cardholder(uint8_t *buf, size_t buf_max) {
    uint8_t inner[128];
    size_t inner_len = 0;

    // 5B: Name
    size_t name_len = strlen(cardholder_name);
    inner_len += tlv_build(inner + inner_len, sizeof(inner) - inner_len,
                           DO_NAME, (const uint8_t *)cardholder_name, name_len);

    // 5F2D: Language preference
    size_t lang_len = strlen(cardholder_lang);
    inner_len += tlv_build(inner + inner_len, sizeof(inner) - inner_len,
                           DO_LANG_PREF, (const uint8_t *)cardholder_lang, lang_len);

    // 5F35: Sex
    inner_len += tlv_build(inner + inner_len, sizeof(inner) - inner_len,
                           DO_SEX, &cardholder_sex, 1);

    // Build final 65 response
    size_t total = 0;
    total += tlv_write_tag(buf + total, DO_CARDHOLDER);
    total += tlv_write_len(buf + total, inner_len);
    memcpy(buf + total, inner, inner_len);
    total += inner_len;

    return total;
}

static constexpr uint8_t ATTESTATION_ECC_SLOT = 0;
static constexpr size_t OPENPGP_STATE_SIG_SIZE = 64;

/**
 * \brief The stored state blob could not be read or verified at load, or it is
 *        missing although the card holds keys. While set, saves are refused so
 *        a blob stays intact, and every key asks for a touch; a card reset
 *        clears it.
 */
static bool s_state_unverified = false;

/** \brief NVS holds a state blob. The card stores one before its first key. */
static bool s_state_stored = false;

/**
 * \brief Verifies the P-256 ECDSA attestation signature over an OpenPGP state
 *        payload. Same construction as PinManager.
 */
static bool verify_state_signature(cdc::hal::ISecureElement* se,
                                   const uint8_t* payload, size_t payload_len,
                                   const uint8_t* sig, size_t sig_len) {
    if (!se || sig_len != OPENPGP_STATE_SIG_SIZE) return false;
    uint8_t pub_raw[64];
    cdc::hal::EccCurve curve = cdc::hal::EccCurve::P256;
    if (se->eccGetPublicKey(ATTESTATION_ECC_SLOT, pub_raw, &curve) != cdc::hal::SeResult::OK) {
        return false;
    }
    if (curve != cdc::hal::EccCurve::P256) return false;

    uint8_t pub_sec1[65];
    pub_sec1[0] = 0x04;
    memcpy(pub_sec1 + 1, pub_raw, 64);

    uint8_t hash[cdc::crypto::SHA256_LEN];
    return cdc::crypto::sha256(payload, payload_len, hash) &&
           cdc::crypto::p256Verify(pub_sec1, hash, sizeof(hash), sig);
}

/** \brief Signed state blob: the state in its stored size followed by its P-256 signature. */
static constexpr size_t STATE_BLOB_MAX = STATE_SIZE_FULL + OPENPGP_STATE_SIG_SIZE;
EXT_RAM_BSS_ATTR static uint8_t s_state_blob[STATE_BLOB_MAX];

/** \brief State a mutator builds before state_commit() (see state_edit()). */
EXT_RAM_BSS_ATTR static OpenpgpNvsState s_next_state;

/** \brief Copies the RAM state into `st`. */
static void capture_state(OpenpgpNvsState* st) {
    memset(st, 0, sizeof(*st));
    st->card_terminated    = card_terminated ? 1 : 0;
    st->selected_curve_sig = role_curve[ROLE_SIG];
    st->selected_curve_aut = role_curve[ROLE_AUT];
    st->dec_curve          = stored_curve(role_curve[ROLE_DEC]);
    st->rc_len             = s_rc_len;
    st->rc_retries         = s_rc_retries;
    memcpy(st->rc_salt, s_rc_salt, RC_SALT_SIZE);
    memcpy(st->rc_hash, s_rc_hash, RC_HASH_SIZE);
    st->sig_count = sig_count;
    memcpy(st->fingerprint_sig, fingerprint_sig, OPENPGP_FINGERPRINT_SIZE);
    memcpy(st->fingerprint_dec, fingerprint_dec, OPENPGP_FINGERPRINT_SIZE);
    memcpy(st->fingerprint_aut, fingerprint_aut, OPENPGP_FINGERPRINT_SIZE);
    memcpy(st->ca_fp_1, ca_fp_1, OPENPGP_FINGERPRINT_SIZE);
    memcpy(st->ca_fp_2, ca_fp_2, OPENPGP_FINGERPRINT_SIZE);
    memcpy(st->ca_fp_3, ca_fp_3, OPENPGP_FINGERPRINT_SIZE);
    memcpy(st->gen_time_sig, gen_time_sig, 4);
    memcpy(st->gen_time_dec, gen_time_dec, 4);
    memcpy(st->gen_time_aut, gen_time_aut, 4);
    st->cardholder_sex = cardholder_sex;
    memcpy(st->cardholder_name,  cardholder_name,  sizeof(st->cardholder_name));
    memcpy(st->cardholder_lang,  cardholder_lang,  sizeof(st->cardholder_lang));
    memcpy(st->cardholder_url,   cardholder_url,   sizeof(st->cardholder_url));
    memcpy(st->cardholder_login, cardholder_login, sizeof(st->cardholder_login));
    for (int r = 0; r < CARD_ROLES; ++r) {
        st->role_is_rsa[r]     = role_is_rsa[r] ? 1 : 0;
        st->role_rsa_n_bits[r] = role_rsa_n_bits[r];
        st->role_rsa_e_bits[r] = role_rsa_e_bits[r];
        st->role_rsa_fmt[r]    = role_rsa_fmt[r];
        st->key_origin[r]      = key_origin[r];
        st->key_bank_alt[r]    = key_bank_alt[r] ? 1 : 0;
        st->uif[r]             = uif_mode[r];
    }
    AttestationState& att = st->att;
    att.is_rsa     = role_is_rsa[ROLE_ATT] ? 1 : 0;
    att.rsa_n_bits = role_rsa_n_bits[ROLE_ATT];
    att.rsa_e_bits = role_rsa_e_bits[ROLE_ATT];
    att.rsa_fmt    = role_rsa_fmt[ROLE_ATT];
    att.curve      = stored_curve(role_curve[ROLE_ATT]);
    memcpy(att.fingerprint, fingerprint_att, sizeof(att.fingerprint));
    memcpy(att.ca_fingerprint, ca_fp_4, sizeof(att.ca_fingerprint));
    memcpy(att.gen_time, gen_time_att, sizeof(att.gen_time));
    att.origin     = key_origin[ROLE_ATT];
    att.bank_alt   = key_bank_alt[ROLE_ATT] ? 1 : 0;
    att.uif        = uif_mode[ROLE_ATT];
    st->kdf_active  = kdf_active ? 1 : 0;
    st->kdf_pin_len = kdf_pin_len;
    st->kdf_do_len  = kdf_do_len;
    memcpy(st->kdf_do_bytes, kdf_do_bytes, sizeof(st->kdf_do_bytes));
    st->pw1_status  = pw1_status;
    memcpy(st->user_id, own_user_id, sizeof(st->user_id));
}

/** \brief An unknown stored flag asks for a touch. */
static uint8_t applied_uif(uint8_t mode) {
    return uif_valid(mode) ? mode : static_cast<uint8_t>(UIF_ON);
}

/** \brief Copies `st` into the RAM state and selects its storage banks. */
static void apply_state(const OpenpgpNvsState* st) {
    s_state_generation.fetch_add(1);
    card_terminated = st->card_terminated != 0;
    role_curve[ROLE_SIG] = st->selected_curve_sig;
    role_curve[ROLE_AUT] = st->selected_curve_aut;
    role_curve[ROLE_DEC] = stored_curve(st->dec_curve);
    s_rc_len = (st->rc_len <= RC_REF_MAX) ? st->rc_len : 0;
    memcpy(s_rc_salt, st->rc_salt, RC_SALT_SIZE);
    memcpy(s_rc_hash, st->rc_hash, RC_HASH_SIZE);
    s_rc_retries = std::min(st->rc_retries, pin_storage_openpgp_rc_retry_limit());
    sig_count = (st->sig_count <= SIG_COUNT_MAX) ? st->sig_count : SIG_COUNT_MAX;
    memcpy(fingerprint_sig, st->fingerprint_sig, OPENPGP_FINGERPRINT_SIZE);
    memcpy(fingerprint_dec, st->fingerprint_dec, OPENPGP_FINGERPRINT_SIZE);
    memcpy(fingerprint_aut, st->fingerprint_aut, OPENPGP_FINGERPRINT_SIZE);
    memcpy(ca_fp_1, st->ca_fp_1, OPENPGP_FINGERPRINT_SIZE);
    memcpy(ca_fp_2, st->ca_fp_2, OPENPGP_FINGERPRINT_SIZE);
    memcpy(ca_fp_3, st->ca_fp_3, OPENPGP_FINGERPRINT_SIZE);
    memcpy(gen_time_sig, st->gen_time_sig, 4);
    memcpy(gen_time_dec, st->gen_time_dec, 4);
    memcpy(gen_time_aut, st->gen_time_aut, 4);
    cardholder_sex = st->cardholder_sex;
    memcpy(cardholder_name,  st->cardholder_name,  sizeof(cardholder_name));
    memcpy(cardholder_lang,  st->cardholder_lang,  sizeof(cardholder_lang));
    memcpy(cardholder_url,   st->cardholder_url,   sizeof(cardholder_url));
    memcpy(cardholder_login, st->cardholder_login, sizeof(cardholder_login));
    cardholder_name[sizeof(cardholder_name) - 1]   = '\0';
    cardholder_lang[sizeof(cardholder_lang) - 1]   = '\0';
    cardholder_url[sizeof(cardholder_url) - 1]     = '\0';
    cardholder_login[sizeof(cardholder_login) - 1] = '\0';
    for (int r = 0; r < CARD_ROLES; ++r) {
        role_is_rsa[r]     = st->role_is_rsa[r] != 0;
        role_rsa_n_bits[r] = st->role_rsa_n_bits[r];
        role_rsa_e_bits[r] = st->role_rsa_e_bits[r];
        role_rsa_fmt[r]    = st->role_rsa_fmt[r];
        key_origin[r]      = st->key_origin[r];
        key_bank_alt[r]    = st->key_bank_alt[r] != 0;
        uif_mode[r]        = applied_uif(st->uif[r]);
    }
    const AttestationState& att = st->att;
    role_is_rsa[ROLE_ATT]     = att.is_rsa != 0;
    role_rsa_n_bits[ROLE_ATT] = att.rsa_n_bits;
    role_rsa_e_bits[ROLE_ATT] = att.rsa_e_bits;
    role_rsa_fmt[ROLE_ATT]    = att.rsa_fmt;
    role_curve[ROLE_ATT]      = stored_curve(att.curve);
    memcpy(fingerprint_att, att.fingerprint, sizeof(fingerprint_att));
    memcpy(ca_fp_4, att.ca_fingerprint, sizeof(ca_fp_4));
    memcpy(gen_time_att, att.gen_time, sizeof(gen_time_att));
    key_origin[ROLE_ATT]      = att.origin;
    key_bank_alt[ROLE_ATT]    = att.bank_alt != 0;
    uif_mode[ROLE_ATT]        = applied_uif(att.uif);
    kdf_active  = st->kdf_active != 0;
    kdf_pin_len = st->kdf_pin_len;
    static_assert(sizeof(kdf_do_bytes) == UINT8_MAX, "every kdf_do_len fits the KDF-DO buffer");
    kdf_do_len  = st->kdf_do_len;
    memcpy(kdf_do_bytes, st->kdf_do_bytes, sizeof(kdf_do_bytes));
    if (st->pw1_status == PW1_STATUS_SINGLE || st->pw1_status == PW1_STATUS_MULTIPLE) {
        pw1_status = st->pw1_status;
    }
    memcpy(own_user_id, st->user_id, sizeof(own_user_id));
    own_user_id[sizeof(own_user_id) - 1] = '\0';
    gpg_storage_select_banks(key_bank_alt[0], key_bank_alt[1], key_bank_alt[2]);
}

/** \brief Takes a missing state blob as a new card if no key exists. */
static void accept_missing_state(void) {
    if (gpg_storage_any_key() || cdc::mod_gpg::softKeyAny()) {
        LOG_E(TAG, "OpenPGP keys without a state, saves refused");
        return;
    }
    s_state_unverified = false;
    for (uint8_t& mode : uif_mode) mode = UIF_OFF;
}

/**
 * \brief Loads persistent OpenPGP runtime state from NVS.
 *
 * Without a stored blob the defaults stay on a card without keys. A blob that
 * cannot be read or verified, or is missing next to a key, sets
 * `s_state_unverified` and leaves the defaults in RAM, with a touch for every
 * key.
 */
static void load_state_from_nvs(void) {
    s_state_unverified = true;
    for (uint8_t& mode : uif_mode) mode = UIF_ON;
    nvs_handle_t nvs;
    esp_err_t err = nvs_open(NVS_NAMESPACE, NVS_READONLY, &nvs);
    if (err == ESP_ERR_NVS_NOT_FOUND) {
        accept_missing_state();
        return;
    }
    if (err != ESP_OK) {
        LOG_E(TAG, "OpenPGP state not readable (%s), saves refused", esp_err_to_name(err));
        return;
    }

    size_t len = STATE_BLOB_MAX;
    err = nvs_get_blob(nvs, NVS_STATE_KEY, s_state_blob, &len);
    nvs_close(nvs);

    if (err == ESP_ERR_NVS_NOT_FOUND) {
        accept_missing_state();
        return;
    }
    if (err != ESP_OK || (len != STATE_BLOB_MAX && len != STATE_SIZE_BASE + OPENPGP_STATE_SIG_SIZE)) {
        LOG_E(TAG, "OpenPGP state not readable (%s, %u bytes), saves refused",
              esp_err_to_name(err), static_cast<unsigned>(len));
        return;
    }

    const size_t size = len - OPENPGP_STATE_SIG_SIZE;
    memset(&s_next_state, 0, sizeof(s_next_state));
    memcpy(&s_next_state, s_state_blob, size);
    if (s_next_state.schema_version != (size == STATE_SIZE_FULL ? OPENPGP_NVS_SCHEMA_FULL : OPENPGP_NVS_SCHEMA_BASE) ||
        !verify_state_signature(get_se(), s_state_blob, size, s_state_blob + size, OPENPGP_STATE_SIG_SIZE)) {
        LOG_E(TAG, "OpenPGP state not verifiable, saves refused");
        return;
    }
    s_state_unverified = false;
    s_state_stored = true;
    apply_state(&s_next_state);
}

/** \brief Whether `st` holds something the format of 0.9.4 cannot. */
static bool state_needs_full_size(const OpenpgpNvsState* st) {
    const uint8_t* bytes = reinterpret_cast<const uint8_t*>(st);
    return st->selected_curve_sig > CDC_CURVE_P256 || st->selected_curve_aut > CDC_CURVE_P256 ||
           std::any_of(bytes + STATE_SIZE_BASE, bytes + STATE_SIZE_FULL, [](uint8_t b) { return b != 0; });
}

/**
 * \brief Signs `st` with the badge's P-256 key in ECC slot 0 and writes it to
 *        NVS, in the format of 0.9.4 when that holds it.
 * \return `true` once NVS holds it.
 */
static bool persist_state(OpenpgpNvsState* st) {
    if (s_state_unverified) {
        LOG_E(TAG, "save_state: stored state not verified, not overwritten");
        return false;
    }
    auto* se = get_se();
    if (!se) {
        LOG_E(TAG, "save_state: no SE");
        return false;
    }
    const bool full = state_needs_full_size(st);
    const size_t size = full ? STATE_SIZE_FULL : STATE_SIZE_BASE;
    st->schema_version = full ? OPENPGP_NVS_SCHEMA_FULL : OPENPGP_NVS_SCHEMA_BASE;
    memcpy(s_state_blob, st, size);
    size_t sig_len = OPENPGP_STATE_SIG_SIZE;
    cdc::hal::SeResult sign_res = se->ecdsaSign(ATTESTATION_ECC_SLOT,
                                                s_state_blob, size,
                                                s_state_blob + size, &sig_len);
    if (sign_res != cdc::hal::SeResult::OK || sig_len != OPENPGP_STATE_SIG_SIZE) {
        LOG_E(TAG, "save_state: attestation sign failed (%d)", static_cast<int>(sign_res));
        return false;
    }

    nvs_handle_t nvs;
    esp_err_t err = nvs_open(NVS_NAMESPACE, NVS_READWRITE, &nvs);
    if (err != ESP_OK) {
        LOG_E(TAG, "save_state: nvs_open %s", esp_err_to_name(err));
        return false;
    }
    err = nvs_set_blob(nvs, NVS_STATE_KEY, s_state_blob, size + OPENPGP_STATE_SIG_SIZE);
    if (err == ESP_OK) {
        err = nvs_commit(nvs);
    }
    nvs_close(nvs);
    if (err != ESP_OK) {
        LOG_E(TAG, "save_state: %s", esp_err_to_name(err));
        return false;
    }
    s_state_stored = true;
    return true;
}

/**
 * \brief Starts a change of the persistent state: returns a copy of the RAM
 *        state for the caller to modify, then state_commit(). Mutators do not
 *        nest; the state lock serializes them.
 */
static OpenpgpNvsState& state_edit(void) {
    capture_state(&s_next_state);
    return s_next_state;
}

/**
 * \brief Stores the state built since state_edit() and, only once it is
 *        stored, applies it to RAM.
 * \return `false` when it could not be stored; RAM keeps the previous state.
 */
static bool state_commit(void) {
    if (!persist_state(&s_next_state)) return false;
    apply_state(&s_next_state);
    return true;
}

/** \brief Makes sure NVS holds a state blob; called before a key is stored. */
static bool ensure_state_stored(void) {
    if (s_state_stored) return true;
    state_edit();
    return state_commit();
}

/**
 * \brief NVS keys holding the (public) cardholder certificates (DO 0x7F21),
 *        index order of key_type_t.
 */
static constexpr const char *NVS_CERT_KEYS[CARD_ROLES] = {"cardcert_sig", "cardcert_dec", "cardcert"};

/** \brief Role whose certificate DO 7F21 addresses; SELECT DATA changes it. */
static int s_cert_role = KEY_TYPE_AUT;

static constexpr size_t CARDHOLDER_CERT_MAX = 2048;
static_assert(((EXT_CAPABILITIES[4] << 8) | EXT_CAPABILITIES[5]) == CARDHOLDER_CERT_MAX,
              "DO C0 announces the cardholder certificate limit");

/**
 * \brief Persists the cardholder certificate of role `r` as a standalone NVS
 *        blob. `len == 0` erases it. Stored unsigned: a certificate is public
 *        data.
 * \return ESP_ERR_NVS_NOT_ENOUGH_SPACE when it does not fit behind the
 *         firmware reserve, another error when it is not stored.
 */
static esp_err_t save_cardholder_cert(int r, const uint8_t* data, size_t len) {
    nvs_handle_t nvs;
    esp_err_t err = nvs_open(NVS_NAMESPACE, NVS_READWRITE, &nvs);
    if (err != ESP_OK) return err;
    if (len == 0) {
        err = nvs_erase_key(nvs, NVS_CERT_KEYS[r]);
        if (err == ESP_ERR_NVS_NOT_FOUND) err = ESP_OK;
    } else {
        err = cdc::core::nvsSetBulkBlob(nvs, NVS_CERT_KEYS[r], data, len);
    }
    if (err == ESP_OK) err = nvs_commit(nvs);
    nvs_close(nvs);
    return err;
}

/**
 * \brief Loads the cardholder certificate of role `r` into `out`.
 * \param len Receives the number of bytes, 0 when there is none.
 * \return `false` when a stored certificate cannot be read.
 */
static bool load_cardholder_cert(int r, uint8_t* out, size_t cap, size_t* len) {
    nvs_handle_t nvs;
    esp_err_t err = nvs_open(NVS_NAMESPACE, NVS_READONLY, &nvs);
    if (err == ESP_OK) {
        *len = cap;
        err = nvs_get_blob(nvs, NVS_CERT_KEYS[r], out, len);
        nvs_close(nvs);
    }
    if (err != ESP_OK) *len = 0;
    return err == ESP_OK || err == ESP_ERR_NVS_NOT_FOUND;
}

/**
 * \brief Applies a KDF-DO payload written via PUT DATA 0xF9.
 *
 * Enabling KDF needs the initial hashes (tags 0x87 / 0x88): they become the
 * PW1/PW3 references. Disabling resets the PINs to the cleartext defaults.
 * The KDF state changes only once both PINs are stored, and neither PIN
 * changes while the state cannot be stored.
 * \return An OpenPGP status word.
 */
static uint16_t apply_kdf_do(const uint8_t* data, size_t len) {
    if (s_state_unverified) {
        return SW_UNKNOWN;
    }
    if (len > sizeof(kdf_do_bytes)) {
        return SW_WRONG_LENGTH;
    }
    kdf_do_t parsed;
    if (kdf_do_parse(data, len, &parsed) != KDF_OK) {
        return SW_WRONG_DATA;
    }
    OpenpgpNvsState& st = state_edit();
    if (parsed.algo == KDF_ALGO_NONE) {
        if (!pin_storage_openpgp_change_pw1(cdc::core::PinManager::DEFAULT_PW1) ||
            !pin_storage_openpgp_change_pw3(cdc::core::PinManager::DEFAULT_PW3)) {
            return SW_UNKNOWN;
        }
        st.kdf_active = 0;
        st.kdf_pin_len = 0;
    } else {
        if (!parsed.has_pw1_initial || !parsed.has_pw3_initial) {
            return SW_WRONG_DATA;
        }
        if (!pin_storage_openpgp_set_pw1_raw(parsed.pw1_initial, parsed.pw1_initial_len) ||
            !pin_storage_openpgp_set_pw3_raw(parsed.pw3_initial, parsed.pw3_initial_len)) {
            return SW_UNKNOWN;
        }
        st.kdf_active = 1;
        st.kdf_pin_len = kdf_do_hash_len(parsed.hash);
    }
    st.kdf_do_len = static_cast<uint8_t>(len);
    memset(st.kdf_do_bytes, 0, sizeof(st.kdf_do_bytes));
    memcpy(st.kdf_do_bytes, data, len);
    if (!state_commit()) {
        return SW_UNKNOWN;
    }
    LOG_I(TAG, "KDF %s", kdf_active ? "enabled" : "disabled, PINs reset to defaults");
    return SW_OK;
}

/**
 * \brief Maps a key reference (KEY_SIG, KEY_DEC, KEY_AUT, KEY_ATT) to its role.
 * \return -1 if unknown.
 */
static int role_index_for_key_ref(uint8_t key_ref) {
    switch (key_ref) {
        case KEY_SIG: return ROLE_SIG;
        case KEY_DEC: return ROLE_DEC;
        case KEY_AUT: return ROLE_AUT;
        case KEY_ATT: return ROLE_ATT;
        default:      return -1;
    }
}

/** \brief Key reference of role `r`. */
static uint8_t role_key_ref(int r) {
    static constexpr uint8_t REFS[ROLE_COUNT] = {KEY_SIG, KEY_DEC, KEY_AUT, KEY_ATT};
    return REFS[r];
}

/** \brief Role of a UIF DO tag (D6 to D9). */
static int uif_role(uint16_t tag) {
    static_assert(DO_UIF_ATT - DO_UIF_SIG == ROLE_ATT, "the UIF tags follow the role order");
    return tag - DO_UIF_SIG;
}

/**
 * \brief Waits for the badge user to confirm an operation with the key of
 *        role `r` when its user interaction flag asks for it.
 * \return `true` when the flag is off or the user confirmed.
 */
static bool uif_confirmed(int r) {
    const uint8_t mode = uif_mode[r];
    if (!uif_requires_touch(mode)) return true;
    return s_touch.confirm(OPENPGP_TOUCH_KEY, role_key_ref(r), uif_cached(mode));
}

/**
 * \brief Stores a new user interaction flag for role `r`; the caller checked
 *        the change with uif_change().
 * \return An OpenPGP status word.
 */
static uint16_t set_uif_locked(int r, uint8_t mode) {
    OpenpgpNvsState& st = state_edit();
    (r == ROLE_ATT ? st.att.uif : st.uif[r]) = mode;
    if (!state_commit()) return SW_UNKNOWN;
    LOG_I(TAG, "UIF of role %d set to %02X", r, mode);
    return SW_OK;
}

/**
 * \brief PUT DATA D6 to D9 (PW3 verified): a permanent flag stays, a
 *        flag that asks less often needs a touch on the badge first.
 */
static int put_data_uif(int r, const apdu_t *apdu, uint8_t *resp) {
    uint8_t mode = UIF_OFF;
    const uint16_t sw = uif_parse_do(apdu->data, apdu->lc, &mode);
    if (sw != SW_OK) {
        return apdu_sw(resp, sw);
    }
    switch (uif_change(uif_mode[r], mode)) {
        case UIF_CHANGE_FIXED:
            return apdu_sw(resp, SW_CONDITIONS_NOT_SATISFIED);
        case UIF_CHANGE_INVALID:
            return apdu_sw(resp, SW_WRONG_DATA);
        case UIF_CHANGE_LOWERS:
            if (!s_touch.confirm(OPENPGP_TOUCH_UIF_LOWER, role_key_ref(r), false)) {
                return apdu_sw(resp, UIF_SW_NOT_CONFIRMED);
            }
            break;
        case UIF_CHANGE_OK:
            break;
    }
    return apdu_sw(resp, set_uif_locked(r, mode));
}

/** \brief Fingerprint of role `r` in `st`. */
static uint8_t* state_fingerprint(OpenpgpNvsState& st, int r) {
    uint8_t* const fps[ROLE_COUNT] = {st.fingerprint_sig, st.fingerprint_dec, st.fingerprint_aut, st.att.fingerprint};
    return fps[r];
}

/** \brief Generation time (4 bytes, big-endian) of role `r` in `st`. */
static uint8_t* state_gen_time(OpenpgpNvsState& st, int r) {
    uint8_t* const times[ROLE_COUNT] = {st.gen_time_sig, st.gen_time_dec, st.gen_time_aut, st.att.gen_time};
    return times[r];
}

/** \brief Key origin of role `r` in `st`. */
static uint8_t& state_origin(OpenpgpNvsState& st, int r) {
    return r == ROLE_ATT ? st.att.origin : st.key_origin[r];
}

/** \brief Switches the storage bank of role `r` in `st`. */
static void state_switch_bank(OpenpgpNvsState& st, int r) {
    uint8_t& alt = r == ROLE_ATT ? st.att.bank_alt : st.key_bank_alt[r];
    alt = alt ? 0 : 1;
}

/** \brief Sets the algorithm of role `r` in `st`. */
static void state_set_algo(OpenpgpNvsState& st, int r, const algo_attr_t& attr) {
    const uint8_t rsa = attr.is_rsa ? 1 : 0;
    if (r == ROLE_ATT) {
        st.att.is_rsa = rsa;
        if (rsa) {
            st.att.rsa_n_bits = attr.rsa_n_bits;
            st.att.rsa_e_bits = attr.rsa_e_bits;
            st.att.rsa_fmt = attr.rsa_import_fmt;
        } else {
            st.att.curve = stored_curve(attr_curve(attr));
        }
        return;
    }
    st.role_is_rsa[r] = rsa;
    if (rsa) {
        st.role_rsa_n_bits[r] = attr.rsa_n_bits;
        st.role_rsa_e_bits[r] = attr.rsa_e_bits;
        st.role_rsa_fmt[r] = attr.rsa_import_fmt;
    } else if (r == ROLE_DEC) {
        st.dec_curve = stored_curve(attr_curve(attr));
    } else {
        (r == ROLE_SIG ? st.selected_curve_sig : st.selected_curve_aut) = attr_curve(attr);
    }
}

/** \brief Writes `v` as 4 bytes big-endian. */
static void put_be32(uint8_t out[4], uint32_t v) {
    out[0] = static_cast<uint8_t>(v >> 24);
    out[1] = static_cast<uint8_t>(v >> 16);
    out[2] = static_cast<uint8_t>(v >> 8);
    out[3] = static_cast<uint8_t>(v);
}

/** \brief Marks role `r` in `st` as holding no key. */
static void state_clear_role(OpenpgpNvsState& st, int r) {
    memset(state_fingerprint(st, r), 0, OPENPGP_FINGERPRINT_SIZE);
    memset(state_gen_time(st, r), 0, 4);
    state_origin(st, r) = KEY_ORIGIN_NONE;
}

/**
 * \brief Records a new key for role `r` in `st`: its origin and generation
 *        time, no fingerprint yet (the host writes it, OpenPGP 3.4 §7.2.14).
 *        A new signature key resets the signature counter (§4.4.3.12, §7.2.14).
 */
static void state_set_new_key(OpenpgpNvsState& st, int r, uint8_t origin, uint32_t created) {
    state_clear_role(st, r);
    put_be32(state_gen_time(st, r), created);
    state_origin(st, r) = origin;
    if (r == ROLE_SIG) {
        st.sig_count = 0;
    }
}

/** \brief Current time as a key generation time. */
static uint32_t now_unix(void) {
    return static_cast<uint32_t>(time(nullptr));
}

/**
 * \brief Initializes the OpenPGP AID serial section from the ESP32 MAC address.
 * \return void
 */
static void init_aid_from_mac(void) {
    uint8_t mac[6];
    if (esp_efuse_mac_get_default(mac) == ESP_OK) {
        // Use last 4 bytes of MAC as serial number (big-endian)
        // MAC format: [0][1][2][3][4][5] - use [2][3][4][5] for better uniqueness
        s_openpgp_aid[10] = mac[2];
        s_openpgp_aid[11] = mac[3];
        s_openpgp_aid[12] = mac[4];
        s_openpgp_aid[13] = mac[5];

        // Set manufacturer: CDC Badge = 0x4344 ("CD" in ASCII)
        s_openpgp_aid[8] = 0x43;   // 'C'
        s_openpgp_aid[9] = 0x44;   // 'D'

        LOG_I(TAG, "AID initialized: Manufacturer=0x%02X%02X Serial=%02X%02X%02X%02X",
                 s_openpgp_aid[8], s_openpgp_aid[9],
                 s_openpgp_aid[10], s_openpgp_aid[11],
                 s_openpgp_aid[12], s_openpgp_aid[13]);
    } else {
        LOG_W(TAG, "Failed to read MAC, using default AID");
        // Keep defaults: FFFE / 00000001
        s_openpgp_aid[8] = 0xFF;
        s_openpgp_aid[9] = 0xFE;
        s_openpgp_aid[10] = 0x00;
        s_openpgp_aid[11] = 0x00;
        s_openpgp_aid[12] = 0x00;
        s_openpgp_aid[13] = 0x01;
    }
}

bool openpgp_init(void) {
    StateGuard guard(s_lock);
    // Initialize AID with device-unique serial number
    init_aid_from_mac();

    // Initialize GPG component (TROPIC01 backend)
    if (!gpg_init()) {
        LOG_E(TAG, "Failed to initialize GPG/TROPIC01");
        return false;
    }

    // Initialize OpenPGP PIN storage (loads PINs from TROPIC01)
    pin_storage_openpgp_init();

    load_state_from_nvs();

    LOG_I(TAG, "OpenPGP application initialized, sig_count=%lu", static_cast<unsigned long>(sig_count));
    return true;
}

bool openpgp_is_selected(void) {
    StateGuard guard(s_lock);
    return app_selected;
}

uint32_t openpgp_get_sig_count(void) {
    StateGuard guard(s_lock);
    return sig_count;
}

bool openpgp_get_fingerprint(uint8_t key_type, uint8_t *fp_out) {
    if (!fp_out) return false;
    StateGuard guard(s_lock);
    switch (key_type) {
        case KEY_SIG: memcpy(fp_out, fingerprint_sig, OPENPGP_FINGERPRINT_SIZE); return true;
        case KEY_DEC: memcpy(fp_out, fingerprint_dec, OPENPGP_FINGERPRINT_SIZE); return true;
        case KEY_AUT: memcpy(fp_out, fingerprint_aut, OPENPGP_FINGERPRINT_SIZE); return true;
        default: return false;
    }
}

static bool fp_is_set(const uint8_t fp[OPENPGP_FINGERPRINT_SIZE]) {
    for (size_t i = 0; i < OPENPGP_FINGERPRINT_SIZE; i++) {
        if (fp[i] != 0) return true;
    }
    return false;
}

bool openpgp_has_any_key(void) {
    StateGuard guard(s_lock);
    return fp_is_set(fingerprint_sig) ||
           fp_is_set(fingerprint_dec) ||
           fp_is_set(fingerprint_aut);
}

size_t openpgp_get_cardholder_name(char *out, size_t out_size) {
    if (!out || out_size == 0) return 0;
    StateGuard guard(s_lock);
    size_t len = strlen(cardholder_name);
    if (len >= out_size) len = out_size - 1;
    memcpy(out, cardholder_name, len);
    out[len] = '\0';
    return len;
}

uint32_t openpgp_get_gen_time(uint8_t key_type) {
    StateGuard guard(s_lock);
    const uint8_t *src = nullptr;
    switch (key_type) {
        case KEY_SIG: src = gen_time_sig; break;
        case KEY_DEC: src = gen_time_dec; break;
        case KEY_AUT: src = gen_time_aut; break;
        default: return 0;
    }
    return (static_cast<uint32_t>(src[0]) << 24) |
           (static_cast<uint32_t>(src[1]) << 16) |
           (static_cast<uint32_t>(src[2]) << 8)  |
            static_cast<uint32_t>(src[3]);
}

size_t openpgp_get_user_id(char *out, size_t out_size) {
    if (!out || out_size == 0) return 0;
    StateGuard guard(s_lock);
    if (own_user_id[0] == '\0') {
        return cardholder_name_to_uid(cardholder_name, out, out_size);
    }
    size_t len = strlen(own_user_id);
    if (len >= out_size) len = out_size - 1;
    memcpy(out, own_user_id, len);
    out[len] = '\0';
    return len;
}

bool openpgp_get_dec_pubkey(uint8_t *pub65) {
    if (!pub65) return false;
    StateGuard guard(s_lock);
    return !role_is_rsa[ROLE_DEC] && role_curve[ROLE_DEC] == CDC_CURVE_P256 &&
           gpg_storage_load_dec_pubkey(pub65);
}

uint8_t openpgp_get_curve(uint8_t key_type) {
    const int r = role_index_for_key_ref(key_type);
    if (r < 0) return CDC_CURVE_P256;
    StateGuard guard(s_lock);
    return role_curve[r];
}

/** \brief SELECT by AID (P1) returning FCI or no data (P2), ISO 7816-4. */
static constexpr uint8_t SELECT_P1_BY_AID = 0x04;
static constexpr uint8_t SELECT_P2_FCI = 0x00;
static constexpr uint8_t SELECT_P2_NO_DATA = 0x0C;

/** \brief Length of the significant AID bytes (RID and application, 7.2.1). */
static constexpr size_t OPENPGP_RID_LEN = 6;

/**
 * \brief Handles APDU `SELECT` (OpenPGP 3.4 §7.2.1): the AID from its
 *        significant 6 bytes up to the full 16-byte AID of this card.
 *        Selects in every life cycle state; a terminated card answers 6285.
 * \param apdu Parsed APDU request.
 * \param resp Output response buffer.
 * \param resp_max Maximum size of `resp`.
 * \return APDU status/response length result.
 */
static int cmd_select(const apdu_t *apdu, uint8_t *resp, size_t resp_max) {
    (void)resp_max;
    if (apdu->p1 != SELECT_P1_BY_AID ||
        (apdu->p2 != SELECT_P2_FCI && apdu->p2 != SELECT_P2_NO_DATA)) {
        return apdu_sw(resp, SW_INCORRECT_P1P2);
    }
    if (apdu->lc < OPENPGP_RID_LEN || apdu->lc > OPENPGP_AID_LEN ||
        memcmp(apdu->data, OPENPGP_AID, apdu->lc) != 0) {
        return apdu_sw(resp, SW_FILE_NOT_FOUND);
    }
    app_selected = true;
    s_cert_role = ROLE_AUT;
    clear_access_status();
    LOG_I(TAG, "OpenPGP application selected");
    return apdu_sw(resp, card_terminated ? SW_FILE_TERMINATED : SW_OK);
}

/**
 * \brief Sends the first g_resp_buffer[0, len) bytes the Le window allows,
 *        with 61xx and the rest left for GET RESPONSE when they do not all fit.
 *
 * For payloads built straight into g_resp_buffer because they can exceed
 * `resp_max`. The dispatcher's trailing `apply_response_chaining` is a no-op
 * afterwards (61xx is not SW_OK).
 */
static int respond_chunked(size_t len, uint32_t le, uint8_t *resp, size_t resp_max) {
    return resp_chain_emit(&g_out, len, chain_window(le, resp_max), resp, resp_max);
}

/** \brief Whether the key of role `r` with its algorithm belongs into the key store. */
static bool role_in_keystore(int r) {
    if (r == ROLE_ATT) return true;
    return !role_is_rsa[r] && (role_curve[r] == CDC_CURVE_P384 || role_curve[r] == CDC_CURVE_X25519);
}

/**
 * \brief Returns `true` if the secure element or the storage holds the key of
 *        role `r`. The state records every key of the key store.
 */
static bool role_key_present(int r) {
    if (role_in_keystore(r)) return key_origin[r] != KEY_ORIGIN_NONE;
    if (role_is_rsa[r]) return gpg_storage_has_rsa_key(static_cast<uint8_t>(r));
    if (r == ROLE_DEC) return gpg_storage_has_dec_privkey();
    uint8_t pubkey[P256_RAW_PUBKEY_SIZE];
    uint8_t curve = 0;
    return se_ecc_key_read(r == ROLE_SIG ? gpg_storage_sig_slot() : gpg_storage_aut_slot(),
                           pubkey, sizeof(pubkey), &curve);
}

/** \brief RSA modulus sizes the card supports for every role. */
static constexpr uint16_t RSA_SUPPORTED_BITS[] = {2048, 3072, 4096};

/** \brief Curves the card supports, per role; the end of a shorter list repeats its first entry. */
static constexpr uint8_t ROLE_CURVES[ROLE_COUNT][3] = {
    {CDC_CURVE_ED25519, CDC_CURVE_P256, CDC_CURVE_P384},
    {CDC_CURVE_P256, CDC_CURVE_X25519, CDC_CURVE_P384},
    {CDC_CURVE_ED25519, CDC_CURVE_P256, CDC_CURVE_P384},
    {CDC_CURVE_P256, CDC_CURVE_P384, CDC_CURVE_P256},
};

/** \brief Room for DO FA. */
static constexpr size_t ALGO_INFO_MAX = 240;

/**
 * \brief Appends one algorithm attribute DO (C1, C2, C3 or DA) to `buf`.
 * \return Bytes appended, 0 if `attr` does not fit `buf_max`.
 */
static size_t append_algo_entry(uint8_t *buf, size_t buf_max, uint8_t tag, const algo_attr_t &attr) {
    size_t attr_len = 0;
    if (buf_max < 2 || algo_attr_build(&attr, buf + 2, buf_max - 2, &attr_len) != ALGO_ATTR_OK) {
        return 0;
    }
    buf[0] = tag;
    buf[1] = static_cast<uint8_t>(attr_len);
    return 2 + attr_len;
}

/**
 * \brief Builds DO FA (Algorithm Information, OpenPGP 3.4 §4.4.3.11): every
 *        algorithm attribute PUT DATA C1, C2, C3 and DA accepts, SIG first.
 * \return Encoded length.
 */
static size_t build_algo_info(uint8_t *out, size_t out_max) {
    uint8_t content[ALGO_INFO_MAX];
    size_t len = 0;
    static constexpr uint8_t ROLE_TAGS[ROLE_COUNT] = {DO_ALGO_SIG & 0xFF, DO_ALGO_DEC & 0xFF, DO_ALGO_AUT & 0xFF,
                                                      DO_ALGO_ATT & 0xFF};
    for (int r = 0; r < ROLE_COUNT; ++r) {
        const uint8_t tag = ROLE_TAGS[r];
        for (size_t i = 0; i < sizeof(ROLE_CURVES[r]); ++i) {
            if (i > 0 && ROLE_CURVES[r][i] == ROLE_CURVES[r][0]) break;
            len += append_algo_entry(content + len, sizeof(content) - len, tag,
                                     ecc_algo_attr(r, ROLE_CURVES[r][i]));
        }
        for (uint16_t bits : RSA_SUPPORTED_BITS) {
            len += append_algo_entry(content + len, sizeof(content) - len, tag,
                                     rsa_algo_attr(bits, RSA_ATTR_E_BITS, RSA_IMPORT_FMT_STANDARD));
        }
    }
    size_t pos = tlv_write_tag(out, DO_ALGO_INFO);
    pos += tlv_write_len(out + pos, len);
    if (pos + len > out_max) return 0;
    memcpy(out + pos, content, len);
    return pos + len;
}

static int get_attestation_cert(const apdu_t *apdu, uint8_t *resp, size_t resp_max);

/**
 * \brief Handles APDU `GET DATA` command processing.
 * \param apdu Parsed APDU request.
 * \param resp Output response buffer.
 * \param resp_max Maximum size of `resp`.
 * \return APDU status/response length result.
 */
static int cmd_get_data(const apdu_t *apdu, uint8_t *resp, size_t resp_max) {
    uint16_t tag = (apdu->p1 << 8) | apdu->p2;

    switch (tag) {
        case DO_AID:  // 0x4F: Full AID
            return apdu_build_response(resp, resp_max, OPENPGP_AID, OPENPGP_AID_LEN, SW_OK);

        case DO_APP_RELATED: {  // 0x6E: Application Related Data
            uint8_t data[512];
            int len = build_do_app_related(data, sizeof(data));
            if (len <= 0) {
                return apdu_sw(resp, SW_UNKNOWN);
            }
            return apdu_build_response(resp, resp_max, data, len, SW_OK);
        }

        case DO_CARDHOLDER: {  // 0x65: Cardholder Related Data
            uint8_t data[128];
            int len = build_do_cardholder(data, sizeof(data));
            if (len <= 0) {
                return apdu_sw(resp, SW_UNKNOWN);
            }
            return apdu_build_response(resp, resp_max, data, len, SW_OK);
        }

        case DO_HIST_BYTES:  // 0x5F52: Historical bytes
            return apdu_build_response(resp, resp_max, HIST_BYTES, sizeof(HIST_BYTES), SW_OK);

        case DO_EXT_LENGTH: {  // 0x7F66: Extended length information, with its tag
            uint8_t data[EXT_LENGTH_DO_LEN];
            const size_t len = build_ext_length_info(data);
            return apdu_build_response(resp, resp_max, data, len, SW_OK);
        }

        case DO_GEN_FEATURE: {  // 0x7F74: General feature management, with its tag
            uint8_t data[sizeof(GEN_FEATURE_MGMT) + 3];
            const size_t len = tlv_build(data, sizeof(data), DO_GEN_FEATURE,
                                         GEN_FEATURE_MGMT, sizeof(GEN_FEATURE_MGMT));
            return apdu_build_response(resp, resp_max, data, len, SW_OK);
        }

        case DO_EXT_CAP:  // 0xC0: Extended Capabilities
            return apdu_build_response(resp, resp_max, EXT_CAPABILITIES, sizeof(EXT_CAPABILITIES), SW_OK);

        case DO_ALGO_SIG:   // 0xC1: Algorithm Attributes - Signature
        case DO_ALGO_DEC:   // 0xC2: Algorithm Attributes - Decryption
        case DO_ALGO_AUT:   // 0xC3: Algorithm Attributes - Authentication
        case DO_ALGO_ATT: { // 0xDA: Algorithm Attributes - Attestation
            const key_type_t role = (tag == DO_ALGO_SIG)   ? KEY_TYPE_SIG
                                    : (tag == DO_ALGO_DEC) ? KEY_TYPE_DEC
                                    : (tag == DO_ALGO_AUT) ? KEY_TYPE_AUT
                                                           : KEY_TYPE_ATT;
            uint8_t algo[ALGO_ATTR_MAX];
            const size_t algo_len = get_algo_attr(role, algo);
            if (algo_len == 0) {
                return apdu_sw(resp, SW_UNKNOWN);
            }
            return apdu_build_response(resp, resp_max, algo, algo_len, SW_OK);
        }

        case DO_PW_STATUS: {  // 0xC4: PW Status Bytes
            uint8_t status[PW_STATUS_SIZE];
            build_pw_status(status);
            return apdu_build_response(resp, resp_max, status, sizeof(status), SW_OK);
        }

        case DO_FP_SIG:  // 0xC7: Fingerprint SIG
            return apdu_build_response(resp, resp_max, fingerprint_sig, OPENPGP_FINGERPRINT_SIZE, SW_OK);

        case DO_FP_DEC:  // 0xC8: Fingerprint DEC
            return apdu_build_response(resp, resp_max, fingerprint_dec, OPENPGP_FINGERPRINT_SIZE, SW_OK);

        case DO_FP_AUT:  // 0xC9: Fingerprint AUT
            return apdu_build_response(resp, resp_max, fingerprint_aut, OPENPGP_FINGERPRINT_SIZE, SW_OK);

        case DO_FP_ATT:  // 0xDB: Fingerprint ATT
            return apdu_build_response(resp, resp_max, fingerprint_att, OPENPGP_FINGERPRINT_SIZE, SW_OK);

        case DO_CA_FP_4:  // 0xDC: CA Fingerprint 4
            return apdu_build_response(resp, resp_max, ca_fp_4, OPENPGP_FINGERPRINT_SIZE, SW_OK);

        case DO_GEN_TIME_ATT:  // 0xDD: Generation time - Attestation
            return apdu_build_response(resp, resp_max, gen_time_att, 4, SW_OK);

        case DO_CA_FP_1:  // 0xCA: CA Fingerprint 1
            return apdu_build_response(resp, resp_max, ca_fp_1, OPENPGP_FINGERPRINT_SIZE, SW_OK);

        case DO_CA_FP_2:  // 0xCB: CA Fingerprint 2
            return apdu_build_response(resp, resp_max, ca_fp_2, OPENPGP_FINGERPRINT_SIZE, SW_OK);

        case DO_CA_FP_3:  // 0xCC: CA Fingerprint 3
            return apdu_build_response(resp, resp_max, ca_fp_3, OPENPGP_FINGERPRINT_SIZE, SW_OK);

        case DO_GEN_TIME_SIG:  // 0xCE: Generation time - Signature
            return apdu_build_response(resp, resp_max, gen_time_sig, 4, SW_OK);

        case DO_GEN_TIME_DEC:  // 0xCF: Generation time - Decryption
            return apdu_build_response(resp, resp_max, gen_time_dec, 4, SW_OK);

        case DO_GEN_TIME_AUT:  // 0xD0: Generation time - Authentication
            return apdu_build_response(resp, resp_max, gen_time_aut, 4, SW_OK);

        case DO_SIG_COUNT: {  // 0x93: Signature counter
            uint8_t count[3] = {
                (uint8_t)((sig_count >> 16) & 0xFF),
                (uint8_t)((sig_count >> 8) & 0xFF),
                (uint8_t)(sig_count & 0xFF)
            };
            return apdu_build_response(resp, resp_max, count, 3, SW_OK);
        }

        // URL for public key retrieval
        case DO_URL: {      // 0x5F50
            size_t len = strlen(cardholder_url);
            return apdu_build_response(resp, resp_max, (const uint8_t*)cardholder_url, len, SW_OK);
        }

        // Login data
        case DO_LOGIN: {    // 0x5E
            size_t len = strlen(cardholder_login);
            return apdu_build_response(resp, resp_max, (const uint8_t*)cardholder_login, len, SW_OK);
        }

        // These are already in build_do_cardholder (0x65), but GPG may query them directly too
        case DO_NAME:       // 0x5B: Cardholder name
            return apdu_build_response(resp, resp_max, (const uint8_t*)cardholder_name, strlen(cardholder_name), SW_OK);

        case DO_LANG_PREF:  // 0x5F2D: Language preference
            return apdu_build_response(resp, resp_max, (const uint8_t*)cardholder_lang, strlen(cardholder_lang), SW_OK);

        case DO_SEX:        // 0x5F35: Sex
            return apdu_build_response(resp, resp_max, &cardholder_sex, 1, SW_OK);

        case DO_KEY_INFO: {
            uint8_t key_info[KEY_INFO_LEN];
            build_key_info(key_info);
            return apdu_build_response(resp, resp_max, key_info, sizeof(key_info), SW_OK);
        }

        // Security Support Template: 7A 05 { 93 03 <signature counter> }
        case DO_SEC_TPL: {
            const uint8_t sec_tpl[] = {
                0x7A, 0x05, 0x93, 0x03,
                static_cast<uint8_t>((sig_count >> 16) & 0xFF),
                static_cast<uint8_t>((sig_count >> 8) & 0xFF),
                static_cast<uint8_t>(sig_count & 0xFF)
            };
            return apdu_build_response(resp, resp_max, sec_tpl, sizeof(sec_tpl), SW_OK);
        }

        case DO_ALGO_INFO: {
            uint8_t info[ALGO_INFO_MAX];
            const size_t len = build_algo_info(info, sizeof(info));
            return apdu_build_response(resp, resp_max, info, len, SW_OK);
        }

        // KDF-DO (Key Derivation Function). Returns the stored DO bytes, or the
        // "disabled" body (81 01 00) when KDF has never been configured.
        case DO_KDF: {
            if (kdf_do_len > 0) {
                return apdu_build_response(resp, resp_max, kdf_do_bytes, kdf_do_len, SW_OK);
            }
            uint8_t disabled[3];
            size_t disabled_len = 0;
            kdf_do_build_disabled(disabled, sizeof(disabled), &disabled_len);
            return apdu_build_response(resp, resp_max, disabled, disabled_len, SW_OK);
        }

        case DO_CARDHOLDER_CERT: {
            static_assert(CARDHOLDER_CERT_MAX <= sizeof(g_resp_buffer), "certificate fits the response buffer");
            size_t cert_len = 0;
            if (!load_cardholder_cert(s_cert_role, g_resp_buffer, CARDHOLDER_CERT_MAX, &cert_len)) {
                return apdu_sw(resp, SW_UNKNOWN);
            }
            return respond_chunked(cert_len, apdu->le, resp, resp_max);
        }

        case DO_ATT_CERT:
            return get_attestation_cert(apdu, resp, resp_max);

        case DO_UIF_SIG:
        case DO_UIF_DEC:
        case DO_UIF_AUT:
        case DO_UIF_ATT: {
            uint8_t uif[UIF_DO_LEN];
            uif_build_do(uif_mode[uif_role(tag)], uif);
            return apdu_build_response(resp, resp_max, uif, sizeof(uif), SW_OK);
        }

        default:
            LOG_W(TAG, "GET DATA: Unknown tag 0x%04X", tag);
            return apdu_sw(resp, SW_REFERENCED_DATA_NOT_FOUND);
    }
}

/** \brief SELECT DATA P2: the data is a tag list `60 { 5C { tag } }`. */
static constexpr uint8_t SELECT_DATA_P2_TAG_LIST = 0x04;

/**
 * \brief Handles APDU `SELECT DATA` (OpenPGP 3.4 §7.2.5) for the cardholder
 *        certificates: P1 0 selects the one of the AUT key, 1 DEC, 2 SIG. The
 *        selection holds until the next SELECT DATA or SELECT. A leading byte
 *        with the length of the data, which YubiKeys up to version 5.4.3
 *        expect, is accepted.
 */
static int cmd_select_data(const apdu_t *apdu, uint8_t *resp) {
    static constexpr uint8_t TAG_LIST[] = {0x60, 0x04, 0x5C, 0x02};
    if (apdu->p2 != SELECT_DATA_P2_TAG_LIST) {
        return apdu_sw(resp, SW_INCORRECT_P1P2);
    }
    const uint8_t *data = apdu->data;
    size_t len = apdu->lc;
    if (len > 0 && data[0] == len - 1) {
        ++data;
        --len;
    }
    if (len != sizeof(TAG_LIST) + 2 || memcmp(data, TAG_LIST, sizeof(TAG_LIST)) != 0) {
        return apdu_sw(resp, SW_WRONG_DATA);
    }
    const uint16_t tag = static_cast<uint16_t>((data[4] << 8) | data[5]);
    if (tag != DO_CARDHOLDER_CERT || apdu->p1 > ROLE_AUT) {
        return apdu_sw(resp, SW_REFERENCED_DATA_NOT_FOUND);
    }
    s_cert_role = ROLE_AUT - apdu->p1;
    return apdu_sw(resp, SW_OK);
}

/**
 * \brief Storage kind for PUT DATA descriptor entries.
 *
 * `BLOB_FIXED` requires `apdu->lc == max_size`; `STRING_BOUNDED` requires
 * `apdu->lc < max_size`, no NUL byte in the value, and stores it NUL-padded.
 */
typedef enum {
    PUT_KIND_BLOB_FIXED = 0,
    PUT_KIND_STRING_BOUNDED = 1,
} put_data_kind_t;

/**
 * \brief Descriptor entry for table-driven PUT DATA processing.
 *
 * Cases that follow the simple "validate length, copy, save" pattern are
 * looked up in this table; cases with custom logic remain handled inline.
 */
typedef struct {
    uint16_t          tag;        /**< OpenPGP DO tag value. */
    size_t            offset;     /**< Field offset in OpenpgpNvsState. */
    size_t            max_size;   /**< Field capacity in bytes. */
    put_data_kind_t   kind;       /**< Storage kind. */
} put_data_desc_t;

#define PUT_FIELD(tag, field, kind) \
    { tag, offsetof(OpenpgpNvsState, field), sizeof(OpenpgpNvsState::field), kind }
#define PUT_ATT_FIELD(tag, field) \
    { tag, offsetof(OpenpgpNvsState, att) + offsetof(AttestationState, field), \
      sizeof(AttestationState::field), PUT_KIND_BLOB_FIXED }

/**
 * \brief Returns descriptor for an OpenPGP PUT DATA tag.
 * \param tag OpenPGP DO tag.
 * \return Pointer to descriptor or NULL if tag is not handled by the table.
 */
static const put_data_desc_t* find_put_data_desc(uint16_t tag) {
    static const put_data_desc_t k_put_data_table[] = {
        // Cardholder profile (string-bounded, stored NUL-padded)
        PUT_FIELD(DO_NAME,         cardholder_name,  PUT_KIND_STRING_BOUNDED),
        PUT_FIELD(DO_LANG_PREF,    cardholder_lang,  PUT_KIND_STRING_BOUNDED),
        PUT_FIELD(DO_URL,          cardholder_url,   PUT_KIND_STRING_BOUNDED),
        PUT_FIELD(DO_LOGIN,        cardholder_login, PUT_KIND_STRING_BOUNDED),

        // Fixed-size fingerprints (SHA-1 size)
        PUT_FIELD(DO_FP_SIG,       fingerprint_sig,  PUT_KIND_BLOB_FIXED),
        PUT_FIELD(DO_FP_DEC,       fingerprint_dec,  PUT_KIND_BLOB_FIXED),
        PUT_FIELD(DO_FP_AUT,       fingerprint_aut,  PUT_KIND_BLOB_FIXED),
        PUT_FIELD(DO_CA_FP_1,      ca_fp_1,          PUT_KIND_BLOB_FIXED),
        PUT_FIELD(DO_CA_FP_2,      ca_fp_2,          PUT_KIND_BLOB_FIXED),
        PUT_FIELD(DO_CA_FP_3,      ca_fp_3,          PUT_KIND_BLOB_FIXED),

        // Fixed-size 4-byte big-endian generation timestamps
        PUT_FIELD(DO_GEN_TIME_SIG, gen_time_sig,     PUT_KIND_BLOB_FIXED),
        PUT_FIELD(DO_GEN_TIME_DEC, gen_time_dec,     PUT_KIND_BLOB_FIXED),
        PUT_FIELD(DO_GEN_TIME_AUT, gen_time_aut,     PUT_KIND_BLOB_FIXED),

        // Attestation key
        PUT_ATT_FIELD(DO_FP_ATT,       fingerprint),
        PUT_ATT_FIELD(DO_CA_FP_4,      ca_fingerprint),
        PUT_ATT_FIELD(DO_GEN_TIME_ATT, gen_time),
    };

    const size_t n = sizeof(k_put_data_table) / sizeof(k_put_data_table[0]);
    for (size_t i = 0; i < n; ++i) {
        if (k_put_data_table[i].tag == tag) {
            return &k_put_data_table[i];
        }
    }
    return NULL;
}

/**
 * \brief Applies a PUT DATA descriptor to the request payload.
 * \param desc Descriptor from `find_put_data_desc`.
 * \param apdu Parsed APDU containing the new value.
 * \param resp Response buffer.
 * \return APDU status/response length result.
 */
static int apply_put_data_desc(const put_data_desc_t *desc, const apdu_t *apdu, uint8_t *resp) {
    if (desc->kind == PUT_KIND_STRING_BOUNDED) {
        if (apdu->lc >= desc->max_size) {
            return apdu_sw(resp, SW_WRONG_LENGTH);
        }
        if (apdu->lc > 0 && memchr(apdu->data, 0, apdu->lc) != nullptr) {
            return apdu_sw(resp, SW_WRONG_DATA);
        }
    } else if (apdu->lc != desc->max_size) {
        return apdu_sw(resp, SW_WRONG_LENGTH);
    }
    OpenpgpNvsState& st = state_edit();
    uint8_t *field = reinterpret_cast<uint8_t *>(&st) + desc->offset;
    memset(field, 0, desc->max_size);
    if (apdu->lc > 0) {
        memcpy(field, apdu->data, apdu->lc);
    }
    return apdu_sw(resp, state_commit() ? SW_OK : SW_UNKNOWN);
}

/**
 * \brief Erases the ECC key (SIG, AUT) or the DEC record in the active or the
 *        spare bank of role `r`.
 * \return `false` when the slot could not be erased.
 */
static bool delete_ecc_bank(int r, bool spare) {
    switch (r) {
        case ROLE_SIG:
            return se_ecc_key_delete(spare ? gpg_storage_sig_spare_slot() : gpg_storage_sig_slot());
        case ROLE_DEC:
            return gpg_storage_delete_dec_key(spare);
        default:
            return se_ecc_key_delete(spare ? gpg_storage_aut_spare_slot() : gpg_storage_aut_slot());
    }
}

/**
 * \brief Erases both banks of role `r` in the key store. An unavailable key
 *        store counts only for a role that keeps its key there.
 */
static bool erase_soft_keys(int r) {
    using cdc::core::KeyStore;
    bool ok = true;
    for (const bool bank : {false, true}) {
        const KeyStore::Result res = cdc::mod_gpg::softKeyErase(r, bank);
        if (res == KeyStore::Result::OK || res == KeyStore::Result::NOT_FOUND) continue;
        LOG_W(TAG, "Key store: bank %d of role %d not erased", bank, r);
        ok = ok && res == KeyStore::Result::UNAVAILABLE && key_origin[r] == KEY_ORIGIN_NONE;
    }
    return ok || !role_in_keystore(r);
}

/**
 * \brief Erases every stored key of role `r` (both banks, ECC and RSA) and
 *        marks the role empty in `st`.
 * \return `false` when a slot could not be erased.
 */
static bool wipe_role_keys(OpenpgpNvsState& st, int r) {
    bool ok = erase_soft_keys(r);
    for (const bool spare : {false, true}) {
        if (r == ROLE_ATT) break;
        ok = gpg_storage_delete_rsa_key(static_cast<uint8_t>(r), spare) && ok;
        ok = delete_ecc_bank(r, spare) && ok;
    }
    state_clear_role(st, r);
    return ok;
}

/**
 * \brief Parses and applies a PUT DATA payload addressed to one of the
 *        algorithm-attribute Data Objects (C1, C2, C3, DA). A change of
 *        algorithm, curve or RSA modulus size erases the key of the role.
 *        Refused before that while the state cannot be stored.
 */
static int put_data_algo_attr(uint16_t tag, const apdu_t *apdu, uint8_t *resp) {
    if (s_state_unverified) {
        return apdu_sw(resp, SW_UNKNOWN);
    }
    algo_attr_t attr;
    if (algo_attr_parse(apdu->data, apdu->lc, &attr) != ALGO_ATTR_OK) {
        return apdu_sw(resp, SW_WRONG_DATA);
    }
    const int r = tag == DO_ALGO_ATT ? ROLE_ATT : tag - DO_ALGO_SIG;
    if (algo_attr_validate_role(&attr, static_cast<algo_attr_role_t>(r)) != ALGO_ATTR_OK ||
        algo_attr_validate_capability(&attr, /*rsa_supported=*/true) != ALGO_ATTR_OK) {
        return apdu_sw(resp, SW_WRONG_DATA);
    }

    const bool same_key_type = attr.is_rsa ? role_is_rsa[r] && role_rsa_n_bits[r] == attr.rsa_n_bits
                                           : !role_is_rsa[r] && role_curve[r] == attr_curve(attr);
    OpenpgpNvsState& st = state_edit();
    state_set_algo(st, r, attr);
    if (!same_key_type && !wipe_role_keys(st, r)) {
        return apdu_sw(resp, SW_UNKNOWN);
    }
    if (!state_commit()) {
        return apdu_sw(resp, SW_UNKNOWN);
    }
    LOG_I(TAG, "Algorithm attributes for role %d set", r);
    return apdu_sw(resp, SW_OK);
}

/** \brief DO 5F35 values (ISO 5218, OpenPGP 3.4 §4.4.3.5). */
static bool sex_value_valid(uint8_t v) {
    return v == 0x30 || v == 0x31 || v == 0x32 || v == 0x39;
}

/** \brief AES key lengths DO D5 accepts (AES-128, AES-256). */
static constexpr size_t AES128_KEY_SIZE = 16;
static constexpr size_t AES256_KEY_SIZE = 32;

static bool pw_length_valid(size_t len, size_t min_len);
static int put_attestation_cert(const apdu_t *apdu, uint8_t *resp);

/**
 * \brief Handles APDU `PUT DATA` command processing.
 * \param apdu Parsed APDU request.
 * \param resp Output response buffer.
 * \param resp_max Maximum size of `resp`.
 * \return APDU status/response length result.
 */
static int cmd_put_data(const apdu_t *apdu, uint8_t *resp, size_t resp_max) {
    (void)resp_max;
    if (!pw3_verified) {
        return apdu_sw(resp, SW_SECURITY_NOT_SATISFIED);
    }

    uint16_t tag = (apdu->p1 << 8) | apdu->p2;

    // Special-case DOs that need custom handling stay inline.
    switch (tag) {
        case DO_SEX: {
            if (apdu->lc != 1) {
                return apdu_sw(resp, SW_WRONG_LENGTH);
            }
            if (!sex_value_valid(apdu->data[0])) {
                return apdu_sw(resp, SW_WRONG_DATA);
            }
            OpenpgpNvsState& st = state_edit();
            st.cardholder_sex = apdu->data[0];
            return apdu_sw(resp, state_commit() ? SW_OK : SW_UNKNOWN);
        }
        case DO_PW_STATUS: {
            // Only the PW1 status byte is writable.
            if (apdu->lc != 1) {
                return apdu_sw(resp, SW_WRONG_LENGTH);
            }
            if (apdu->data[0] != PW1_STATUS_SINGLE && apdu->data[0] != PW1_STATUS_MULTIPLE) {
                return apdu_sw(resp, SW_WRONG_DATA);
            }
            OpenpgpNvsState& st = state_edit();
            st.pw1_status = apdu->data[0];
            return apdu_sw(resp, state_commit() ? SW_OK : SW_UNKNOWN);
        }
        case DO_ALGO_SIG:
        case DO_ALGO_DEC:
        case DO_ALGO_AUT:
        case DO_ALGO_ATT:
            return put_data_algo_attr(tag, apdu, resp);
        case DO_RC: {
            // Set or clear the Resetting Code. Lc==0 clears the RC entirely.
            if (apdu->lc != 0 && !pw_length_valid(apdu->lc, OPENPGP_RC_MIN_LEN)) {
                return apdu_sw(resp, SW_WRONG_LENGTH);
            }
            OpenpgpNvsState& st = state_edit();
            memset(st.rc_salt, 0, sizeof(st.rc_salt));
            memset(st.rc_hash, 0, sizeof(st.rc_hash));
            st.rc_len = static_cast<uint8_t>(apdu->lc);
            st.rc_retries = pin_storage_openpgp_rc_retry_limit();
            if (apdu->lc > 0) {
                se_random_fill(st.rc_salt, RC_SALT_SIZE);
                if (!compute_rc_hash(apdu->data, apdu->lc, st.rc_salt, st.rc_hash)) {
                    mbedtls_platform_zeroize(&st, sizeof(st));
                    return apdu_sw(resp, SW_UNKNOWN);
                }
            }
            const bool stored = state_commit();
            mbedtls_platform_zeroize(&st, sizeof(st));
            if (!stored) {
                return apdu_sw(resp, SW_UNKNOWN);
            }
            LOG_I(TAG, "Resetting Code %s", s_rc_len > 0 ? "configured" : "cleared");
            return apdu_sw(resp, SW_OK);
        }
        case DO_AES_KEY: {
            if (apdu->lc != AES128_KEY_SIZE && apdu->lc != AES256_KEY_SIZE) {
                return apdu_sw(resp, SW_WRONG_LENGTH);
            }
            return apdu_sw(resp, ensure_state_stored() && gpg_storage_save_aes_key(apdu->data, apdu->lc)
                                     ? SW_OK
                                     : SW_UNKNOWN);
        }
        case DO_KDF:
            return apdu_sw(resp, apply_kdf_do(apdu->data, apdu->lc));
        case DO_CARDHOLDER_CERT:
            if (apdu->lc > CARDHOLDER_CERT_MAX) {
                return apdu_sw(resp, SW_WRONG_LENGTH);
            }
            if (const esp_err_t err = save_cardholder_cert(s_cert_role, apdu->data, apdu->lc); err != ESP_OK) {
                return apdu_sw(resp, err == ESP_ERR_NVS_NOT_ENOUGH_SPACE ? SW_NOT_ENOUGH_SPACE : SW_UNKNOWN);
            }
            LOG_I(TAG, "Cardholder certificate of role %d stored (%u bytes)", s_cert_role, apdu->lc);
            return apdu_sw(resp, SW_OK);
        case DO_ATT_CERT:
            return put_attestation_cert(apdu, resp);
        case DO_UIF_SIG:
        case DO_UIF_DEC:
        case DO_UIF_AUT:
        case DO_UIF_ATT:
            return put_data_uif(uif_role(tag), apdu, resp);
        default:
            break;
    }

    // Table-driven simple cases (validate, copy, persist).
    const put_data_desc_t *desc = find_put_data_desc(tag);
    if (desc) {
        return apply_put_data_desc(desc, apdu, resp);
    }

    LOG_W(TAG, "PUT DATA: Unknown tag 0x%04X", tag);
    return apdu_sw(resp, SW_REFERENCED_DATA_NOT_FOUND);
}

/**
 * \brief Returns `true` while the supply carries a key replacement to its end
 *        (IPowerManager::isWriteSafe()) and once a card state is stored.
 *        Checked before a spare bank is erased.
 */
static bool replacement_write_safe(void) {
    if (cdc::hal::getPowerManagerInstance()->isWriteSafe()) return ensure_state_stored();
    LOG_W(TAG, "Battery too low - key not replaced");
    return false;
}

/**
 * \brief Puts a new ECC key into an empty spare slot; the active key stays.
 * \param spare Spare ECC slot of the role.
 * \param curve Curve identifier (`CDC_CURVE_*`).
 * \param scalar 32-byte private scalar to import, or `nullptr` to generate.
 */
static bool stage_ecc_key(uint8_t spare, uint8_t curve, const uint8_t *scalar) {
    if (!se_ecc_key_delete(spare)) return false;
    if (se_ecc_key_store(spare, curve, scalar)) return true;
    if (!se_ecc_key_delete(spare)) LOG_W(TAG, "Spare ECC slot %u not erased", spare);
    return false;
}

/** \brief Puts a new DEC key (P-256 ECDH) into the spare DEC slot. */
static bool stage_dec_key(const uint8_t *privkey, const uint8_t *pubkey65) {
    return gpg_storage_delete_dec_key(true) && gpg_storage_save_dec_key(true, privkey, pubkey65);
}

/**
 * \brief Erases the spare bank of role `r` for the algorithm of the role: the
 *        staged key when the bank switch was not stored, the replaced key once
 *        it was.
 */
static void drop_spare_key(int r) {
    if (role_in_keystore(r)) {
        (void)cdc::mod_gpg::softKeyErase(r, !key_bank_alt[r]);
        return;
    }
    const bool ok = role_is_rsa[r] ? gpg_storage_delete_rsa_key(static_cast<uint8_t>(r), true)
                                   : delete_ecc_bank(r, true);
    if (!ok) LOG_W(TAG, "Spare bank of role %d not erased", r);
}

/** \brief Returns `true` if the spare bank of role `r` holds a readable key. */
static bool staged_key_readable(int r) {
    if (role_in_keystore(r)) return static_cast<bool>(cdc::mod_gpg::softKeyLoad(r, !key_bank_alt[r]));
    if (role_is_rsa[r]) return gpg_storage_check_spare_rsa_key(static_cast<uint8_t>(r));
    if (r == ROLE_DEC) return gpg_storage_check_spare_dec_key();
    uint8_t pubkey[P256_RAW_PUBKEY_SIZE];
    uint8_t curve = 0;
    return se_ecc_key_read(r == ROLE_SIG ? gpg_storage_sig_spare_slot() : gpg_storage_aut_spare_slot(),
                           pubkey, sizeof(pubkey), &curve);
}

/**
 * \brief Activates the key staged in the spare bank of role `r` once it reads
 *        back: one stored state switches the bank and records the new key. The
 *        old key stays usable until then and is erased after.
 * \param origin KEY_ORIGIN_GENERATED or KEY_ORIGIN_IMPORTED.
 * \return An OpenPGP status word.
 */
static uint16_t activate_staged_key(int r, uint8_t origin) {
    if (!staged_key_readable(r)) {
        LOG_E(TAG, "Staged key of role %d not readable", r);
        drop_spare_key(r);
        return SW_UNKNOWN;
    }
    OpenpgpNvsState& st = state_edit();
    state_switch_bank(st, r);
    state_set_new_key(st, r, origin, now_unix());
    const bool committed = state_commit();
    drop_spare_key(r);
    return committed ? SW_OK : SW_UNKNOWN;
}

/**
 * \brief Installs a new SIG key.
 * \param origin KEY_ORIGIN_GENERATED or KEY_ORIGIN_IMPORTED.
 * \param scalar 32-byte private scalar to import, or `nullptr` to generate.
 * \return An OpenPGP status word.
 */
static uint16_t install_sig_key(uint8_t origin, const uint8_t *scalar) {
    if (!replacement_write_safe() ||
        !stage_ecc_key(gpg_storage_sig_spare_slot(), role_curve[ROLE_SIG], scalar)) {
        return SW_UNKNOWN;
    }
    return activate_staged_key(ROLE_SIG, origin);
}

/** \brief Installs a new AUT key, see install_sig_key(). */
static uint16_t install_aut_key(uint8_t origin, const uint8_t *scalar) {
    if (!replacement_write_safe() ||
        !stage_ecc_key(gpg_storage_aut_spare_slot(), role_curve[ROLE_AUT], scalar)) {
        return SW_UNKNOWN;
    }
    return activate_staged_key(ROLE_AUT, origin);
}

/** \brief Installs a new DEC key (P-256 ECDH). */
static uint16_t install_dec_key(uint8_t origin, const uint8_t *privkey, const uint8_t *pubkey65) {
    if (!replacement_write_safe() || !stage_dec_key(privkey, pubkey65)) return SW_UNKNOWN;
    return activate_staged_key(ROLE_DEC, origin);
}

/** \brief The command in progress stored an RSA key or a key in the key store (process_command()). */
static bool s_software_key_stored = false;

/** \brief Algorithm of a key of role `r` in the key store. */
static cdc::mod_gpg::SoftAlg role_soft_alg(int r) {
    using cdc::mod_gpg::SoftAlg;
    if (role_is_rsa[r]) return SoftAlg::Rsa;
    return role_curve[r] == CDC_CURVE_P384     ? SoftAlg::P384
           : role_curve[r] == CDC_CURVE_X25519 ? SoftAlg::X25519
                                               : SoftAlg::P256;
}

/** \brief Loads the key of a role whose key is in the key store; empty without one. */
static cdc::mod_gpg::SoftKeyPtr load_soft_key(int r) {
    if (key_origin[r] == KEY_ORIGIN_NONE) return {};
    auto key = cdc::mod_gpg::softKeyLoad(r, key_bank_alt[r]);
    if (key && key->alg != role_soft_alg(r)) return {};
    return key;
}

/** \brief Status word of a failed key store write. */
static uint16_t keystore_sw(cdc::core::KeyStore::Result res) {
    return res == cdc::core::KeyStore::Result::FULL ? SW_NOT_ENOUGH_SPACE : SW_UNKNOWN;
}

/** \brief Installs a new key of role `r` in the key store. */
static uint16_t install_soft_key(int r, uint8_t origin, const cdc::mod_gpg::SoftKey &key) {
    if (!replacement_write_safe()) return SW_UNKNOWN;
    const auto res = cdc::mod_gpg::softKeySave(r, !key_bank_alt[r], key);
    if (res != cdc::core::KeyStore::Result::OK) {
        LOG_E(TAG, "Key of role %d not stored in the key store (%d)", r, static_cast<int>(res));
        return keystore_sw(res);
    }
    const uint16_t sw = activate_staged_key(r, origin);
    s_software_key_stored = (sw == SW_OK);
    return sw;
}

/** \brief Installs a new RSA key for role `r`. */
static uint16_t install_rsa_key(int r, uint8_t origin, const uint8_t *blob, size_t blob_len) {
    const uint8_t role = static_cast<uint8_t>(r);
    if (!replacement_write_safe() || !gpg_storage_delete_rsa_key(role, true)) return SW_UNKNOWN;
    if (!gpg_storage_save_rsa_key(role, blob, blob_len)) {
        drop_spare_key(r);
        return SW_UNKNOWN;
    }
    const uint16_t sw = activate_staged_key(r, origin);
    s_software_key_stored = (sw == SW_OK);
    return sw;
}

/** \brief Installs a new RSA key for role `r`: ATT in the key store, the others in R-Memory. */
static uint16_t install_rsa_blob(int r, uint8_t origin, const uint8_t *blob, size_t blob_len) {
    if (!role_in_keystore(r)) return install_rsa_key(r, origin, blob, blob_len);
    auto key = cdc::core::wipedPsramAlloc<cdc::mod_gpg::SoftKey>();
    if (!key || blob_len > sizeof(key->secret)) return SW_UNKNOWN;
    key->alg = cdc::mod_gpg::SoftAlg::Rsa;
    memcpy(key->secret, blob, blob_len);
    key->secretLen = blob_len;
    return install_soft_key(r, origin, *key);
}

/**
 * \brief Reads the public part of the RSA key of role `r`; the private key is
 *        unsealed for the call only. Caller holds s_lock.
 * \return An OpenPGP status word.
 */
static uint16_t rsa_role_public(int r, uint8_t *n, size_t n_cap, size_t *n_len,
                                uint8_t e[OPENPGP_RSA_E_MAX], size_t *e_len) {
    if (role_in_keystore(r)) {
        const auto key = load_soft_key(r);
        if (!key) return SW_REFERENCED_DATA_NOT_FOUND;
        return cdc::crypto::rsaPublicKey(key->secret, key->secretLen, n, n_cap, n_len, e, OPENPGP_RSA_E_MAX, e_len)
                   ? SW_OK
                   : SW_UNKNOWN;
    }
    static EXT_RAM_BSS_ATTR uint8_t blob[GPG_RSA_BLOB_MAX];
    size_t blob_len = 0;
    if (!gpg_storage_load_rsa_key(static_cast<uint8_t>(r), blob, sizeof(blob), &blob_len)) {
        return SW_REFERENCED_DATA_NOT_FOUND;
    }
    const bool ok = cdc::crypto::rsaPublicKey(blob, blob_len, n, n_cap, n_len, e, OPENPGP_RSA_E_MAX, e_len);
    mbedtls_platform_zeroize(blob, sizeof(blob));
    return ok ? SW_OK : SW_UNKNOWN;
}

/**
 * \brief Parse one BER-TLV field at \p pos.
 *
 * Supports 1- or 2-byte tags and short-form / 0x81 / 0x82 length encodings,
 * which covers everything the OpenPGP 3.4.1 PUT DATA odd payload uses.
 *
 * \return true on success; \p pos is advanced past the parsed value.
 */
static bool ehl_parse_one(const uint8_t *buf, size_t buf_len, size_t *pos,
                          uint16_t *tag_out, const uint8_t **value_out,
                          size_t *value_len_out) {
    if (!buf || !pos || *pos >= buf_len) return false;
    size_t p = *pos;

    uint16_t tag = buf[p++];
    if ((tag & 0x1F) == 0x1F) {
        if (p >= buf_len) return false;
        tag = (tag << 8) | buf[p++];
    }
    if (p >= buf_len) return false;

    size_t len;
    uint8_t lb = buf[p++];
    if (lb < 0x80) {
        len = lb;
    } else if (lb == 0x81) {
        if (p >= buf_len) return false;
        len = buf[p++];
    } else if (lb == 0x82) {
        if (p + 1 >= buf_len) return false;
        len = (static_cast<size_t>(buf[p]) << 8) | buf[p + 1];
        p += 2;
    } else {
        return false;
    }
    if (p + len > buf_len) return false;

    *tag_out = tag;
    *value_out = buf + p;
    *value_len_out = len;
    *pos = p + len;
    return true;
}

/**
 * \brief Finds one key element in the value concatenation (5F48) through the
 *        lengths declared in the Cardholder Private Key Template (7F48).
 *
 * The template is a sequence of `<tag><length>` pairs with no inline value;
 * the 5F48 concatenation carries the values in the same order, and must end
 * with the last of them.
 * \return `false` for a malformed template or a missing element.
 */
static bool template_find(const uint8_t *tmpl, size_t tmpl_len,
                          const uint8_t *concat, size_t concat_len,
                          uint8_t wanted, const uint8_t **val_out, size_t *len_out) {
    size_t tpos = 0, cpos = 0;
    bool found = false;
    while (tpos < tmpl_len) {
        const uint8_t t = tmpl[tpos++];
        if (tpos >= tmpl_len) return false;
        size_t clen;
        const uint8_t lb = tmpl[tpos++];
        if (lb < 0x80) {
            clen = lb;
        } else if (lb == 0x81) {
            if (tpos >= tmpl_len) return false;
            clen = tmpl[tpos++];
        } else if (lb == 0x82) {
            if (tpos + 1 >= tmpl_len) return false;
            clen = (static_cast<size_t>(tmpl[tpos]) << 8) | tmpl[tpos + 1];
            tpos += 2;
        } else {
            return false;
        }
        if (cpos + clen > concat_len) return false;
        if (t == wanted && !found) {
            *val_out = concat + cpos;
            *len_out = clen;
            found = true;
        }
        cpos += clen;
    }
    return found && cpos == concat_len;
}

/** \brief Private key template tags (OpenPGP 3.4 §4.4.3.12). */
static constexpr uint8_t TMPL_RSA_E = 0x91;
static constexpr uint8_t TMPL_RSA_P = 0x92;
static constexpr uint8_t TMPL_RSA_Q = 0x93;
static constexpr uint8_t TMPL_ECC_PRIVATE = 0x92;

/** \brief Extended format CRT content: 84 01 <key reference 1..3>. */
static constexpr uint8_t CRT_KEY_REF_TAG = 0x84;
static constexpr size_t CRT_EXTENDED_LEN = 3;

/**
 * \brief Maps a Control Reference Template (B6 / B8 / A4, value empty or
 *        `84 01 <ref>`, OpenPGP 3.4 §4.4.3.12 and §7.2.14) to a role index.
 *        The attestation key is `B6 03 84 01 81` (Yubico).
 * \return The role, or -1 for anything else.
 */
static int role_for_crt(uint16_t tag, const uint8_t *val, size_t len) {
    if (tag != KEY_SIG && tag != KEY_DEC && tag != KEY_AUT) return -1;
    const int r = role_index_for_key_ref(static_cast<uint8_t>(tag));
    if (len == 0) return r;
    if (len == CRT_EXTENDED_LEN && tag == KEY_SIG && val[0] == CRT_KEY_REF_TAG && val[1] == 0x01 && val[2] == KEY_ATT) {
        return ROLE_ATT;
    }
    if (len == CRT_EXTENDED_LEN && val[0] == CRT_KEY_REF_TAG && val[1] == 0x01 && val[2] == r + 1) {
        return r;
    }
    return -1;
}

/**
 * \brief Normalizes an imported EC private scalar to `size` bytes: leading
 *        zero bytes beyond them are dropped, a shorter value is zero-padded.
 * \return `false` when the value does not fit.
 */
static bool normalize_scalar(const uint8_t *val, size_t len, uint8_t *out, size_t size) {
    while (len > size && *val == 0) {
        ++val;
        --len;
    }
    if (len == 0 || len > size) return false;
    memset(out, 0, size);
    memcpy(out + size - len, val, len);
    return true;
}

/**
 * \brief Imports a private scalar into a role whose key is in the key store.
 *        An X25519 key arrives as a big-endian number, the reverse of its own
 *        byte order.
 */
static uint16_t import_soft_ecc_key(int r, const uint8_t *val, size_t len) {
    using namespace cdc::mod_gpg;
    const SoftAlg alg = role_soft_alg(r);
    const size_t size = softSecretLen(alg);
    uint8_t scalar[cdc::crypto::P384_SCALAR_LEN];
    if (!normalize_scalar(val, len, scalar, size)) return SW_WRONG_DATA;
    if (alg == SoftAlg::X25519) std::reverse(scalar, scalar + size);
    auto key = cdc::core::wipedPsramAlloc<SoftKey>();
    const uint16_t sw = !key                                       ? SW_UNKNOWN
                        : !softKeyFromSecret(alg, scalar, key.get()) ? SW_WRONG_DATA
                                                                     : install_soft_key(r, KEY_ORIGIN_IMPORTED, *key);
    mbedtls_platform_zeroize(scalar, sizeof(scalar));
    return sw;
}

/**
 * \brief Handles APDU `PUT DATA (odd INS, 0xDB)` for keypair import.
 *
 * Used by `gpg --card-edit` → `keytocard` / off-card backup import: GnuPG ships
 * a key as an OpenPGP 3.4.1 §4.4.3.12 Extended Header List
 *
 *     4D LL
 *        <CRT>          // B6 / B8 / A4, empty or 84 01 <ref>
 *        7F48 LL        // Cardholder Private Key Template (tag list)
 *        5F48 LL        // Concatenation of values
 *
 * ECC keys: the private scalar (template tag 92) goes into the TROPIC01 ECC
 * slot (Ed25519 and P-256 of SIG / AUT), the sealed DEC record (P-256) or the
 * key store (everything else). RSA roles: e / p / q are taken
 * per the template; the key must be a valid key of the configured size with
 * prime factors. A new key replaces the old one of the role.
 */
static int cmd_put_data_odd(const apdu_t *apdu, uint8_t *resp, size_t resp_max) {
    (void)resp_max;
    if (!pw3_verified) {
        return apdu_sw(resp, SW_SECURITY_NOT_SATISFIED);
    }
    if (apdu->p1 != 0x3F || apdu->p2 != 0xFF) {
        return apdu_sw(resp, SW_INCORRECT_P1P2);
    }
    if (apdu->lc == 0 || !apdu->data) {
        return apdu_sw(resp, SW_WRONG_LENGTH);
    }

    size_t pos = 0;
    uint16_t tag = 0;
    const uint8_t *outer_val = nullptr;
    size_t outer_len = 0;
    if (!ehl_parse_one(apdu->data, apdu->lc, &pos, &tag, &outer_val, &outer_len) ||
        tag != 0x4D || pos != apdu->lc) {
        return apdu_sw(resp, SW_WRONG_DATA);
    }

    // First inner element is the CRT identifying the target role.
    size_t inner = 0;
    const uint8_t *crt_val = nullptr;
    size_t crt_len = 0;
    if (!ehl_parse_one(outer_val, outer_len, &inner, &tag, &crt_val, &crt_len)) {
        return apdu_sw(resp, SW_WRONG_DATA);
    }
    const int r = role_for_crt(tag, crt_val, crt_len);
    if (r < 0) {
        return apdu_sw(resp, SW_WRONG_DATA);
    }

    // Collect the private-key template (7F48) and the value concatenation (5F48).
    const uint8_t *tmpl = nullptr;   size_t tmpl_len = 0;
    const uint8_t *concat = nullptr; size_t concat_len = 0;
    while (inner < outer_len) {
        const uint8_t *v = nullptr;
        size_t vlen = 0;
        if (!ehl_parse_one(outer_val, outer_len, &inner, &tag, &v, &vlen)) {
            return apdu_sw(resp, SW_WRONG_DATA);
        }
        if (tag == 0x7F48)      { tmpl = v;   tmpl_len = vlen; }
        else if (tag == 0x5F48) { concat = v; concat_len = vlen; }
    }
    if (!tmpl || !concat || concat_len == 0) {
        return apdu_sw(resp, SW_WRONG_DATA);
    }

    if (role_is_rsa[r]) {
        const uint8_t *e = nullptr, *p = nullptr, *q = nullptr;
        size_t e_len = 0, p_len = 0, q_len = 0;
        if (!template_find(tmpl, tmpl_len, concat, concat_len, TMPL_RSA_E, &e, &e_len) ||
            !template_find(tmpl, tmpl_len, concat, concat_len, TMPL_RSA_P, &p, &p_len) ||
            !template_find(tmpl, tmpl_len, concat, concat_len, TMPL_RSA_Q, &q, &q_len)) {
            return apdu_sw(resp, SW_WRONG_DATA);
        }
        static EXT_RAM_BSS_ATTR uint8_t blob[GPG_RSA_BLOB_MAX];
        size_t blob_len = 0;
        if (!cdc::crypto::rsaBuildKey(role_rsa_n_bits[r], e, e_len, p, p_len, q, q_len,
                                      blob, sizeof(blob), &blob_len)) {
            mbedtls_platform_zeroize(blob, sizeof(blob));
            return apdu_sw(resp, SW_WRONG_DATA);
        }
        const uint16_t sw = install_rsa_blob(r, KEY_ORIGIN_IMPORTED, blob, blob_len);
        mbedtls_platform_zeroize(blob, sizeof(blob));
        LOG_I(TAG, "RSA key import for role %d: %04X", r, sw);
        return apdu_sw(resp, sw);
    }

    const uint8_t *priv = nullptr;
    size_t priv_len = 0;
    uint8_t scalar[P256_PRIVKEY_SIZE];
    if (!template_find(tmpl, tmpl_len, concat, concat_len, TMPL_ECC_PRIVATE, &priv, &priv_len) ||
        (!role_in_keystore(r) && !normalize_scalar(priv, priv_len, scalar, sizeof(scalar)))) {
        return apdu_sw(resp, SW_WRONG_DATA);
    }
    if (role_in_keystore(r)) {
        const uint16_t sw = import_soft_ecc_key(r, priv, priv_len);
        LOG_I(TAG, "Software key import for role %d: %04X", r, sw);
        return apdu_sw(resp, sw);
    }
    uint16_t sw;
    if (r == ROLE_DEC) {
        uint8_t pubkey[P256_PUBKEY_SIZE];
        sw = ecdh_p256_derive_pubkey(scalar, pubkey)
                 ? install_dec_key(KEY_ORIGIN_IMPORTED, scalar, pubkey)
                 : SW_WRONG_DATA;
    } else if (r == ROLE_SIG) {
        sw = install_sig_key(KEY_ORIGIN_IMPORTED, scalar);
    } else {
        sw = install_aut_key(KEY_ORIGIN_IMPORTED, scalar);
    }
    mbedtls_platform_zeroize(scalar, sizeof(scalar));
    LOG_I(TAG, "ECC key import for role %d: %04X", r, sw);
    return apdu_sw(resp, sw);
}

/**
 * \brief PIN slot identifier used by PIN helper routines.
 */
typedef enum {
    PIN_SLOT_PW1 = 0,
    PIN_SLOT_PW3 = 1
} pin_slot_t;

/** \brief VERIFY P1: check a password, or reset its access status (OpenPGP 3.4 §7.2.2). */
static constexpr uint8_t VERIFY_P1_CHECK = 0x00;
static constexpr uint8_t VERIFY_P1_RESET = 0xFF;

/** \brief Minimum cleartext length of a password. */
static size_t pw_min_len(pin_slot_t slot) {
    return slot == PIN_SLOT_PW1 ? OPENPGP_PW1_MIN_LEN : OPENPGP_PW3_MIN_LEN;
}

/** \brief Remaining tries of a password. */
static uint8_t pw_retries(pin_slot_t slot) {
    return slot == PIN_SLOT_PW1 ? pin_storage_openpgp_pw1_retries()
                                : pin_storage_openpgp_pw3_retries();
}

/**
 * \brief Checks the length of a new PW1, PW3 or Resetting Code. With KDF active only the hash
 *        length is accepted; otherwise a cleartext PIN or a KDF pre-hash,
 *        which gpg sends while it sets up KDF.
 */
static bool pw_length_valid(size_t len, size_t min_len) {
    if (kdf_active) {
        return len == kdf_pin_len;
    }
    return (len >= min_len && len <= OPENPGP_PIN_MAX_LEN) ||
           len == kdf_do_hash_len(KDF_HASH_SHA256) || len == kdf_do_hash_len(KDF_HASH_SHA512);
}

/**
 * \brief Checks a new PW1/PW3 value.
 * \return SW_OK, or the status word to answer.
 */
static uint16_t check_new_pw(const uint8_t *value, size_t len, size_t min_len) {
    if (!pw_length_valid(len, min_len)) {
        return SW_WRONG_LENGTH;
    }
    if (len <= OPENPGP_PIN_MAX_LEN && memchr(value, 0, len) != nullptr) {
        return SW_WRONG_DATA;
    }
    return SW_OK;
}

/**
 * \brief Verifies a PW1/PW3 value through the retry counter of the slot.
 */
static bool verify_pw(pin_slot_t slot, const uint8_t *value, size_t len) {
    return slot == PIN_SLOT_PW1 ? pin_storage_openpgp_verify_pw1_raw(value, len)
                                : pin_storage_openpgp_verify_pw3_raw(value, len);
}

/**
 * \brief Whether the badge lock refuses a verified PW1/PW3 value: the factory
 *        PINs are public and authorize nothing while the badge is locked.
 */
static bool factory_pw_refused(pin_slot_t slot, const uint8_t *value, size_t len) {
    using cdc::core::PinManager;
    const bool pw3 = slot == PIN_SLOT_PW3;
    return usb_applets_locked() &&
           kdf_is_factory_pin(kdf_do_bytes, kdf_active ? kdf_do_len : 0,
                              pw3 ? PinManager::DEFAULT_PW3 : PinManager::DEFAULT_PW1, pw3, value, len);
}

/**
 * \brief Stores a new PW1/PW3 value accepted by check_new_pw(): a cleartext
 *        PIN, or a KDF pre-hash when longer than a cleartext PIN can be.
 * \return `true` once stored.
 */
static bool set_pw(pin_slot_t slot, const uint8_t *value, size_t len) {
    if (len > OPENPGP_PIN_MAX_LEN) {
        return slot == PIN_SLOT_PW1 ? pin_storage_openpgp_set_pw1_raw(value, len)
                                    : pin_storage_openpgp_set_pw3_raw(value, len);
    }
    char pin[OPENPGP_PIN_MAX_LEN + 1];
    memcpy(pin, value, len);
    pin[len] = '\0';
    const bool ok = slot == PIN_SLOT_PW1 ? pin_storage_openpgp_change_pw1(pin)
                                         : pin_storage_openpgp_change_pw3(pin);
    mbedtls_platform_zeroize(pin, sizeof(pin));
    return ok;
}

/** \brief Tries left after the failed password check of this command, -1 for none. */
static int s_failed_check_tries = -1;

/**
 * \brief Answers a failed check of a password or Resetting Code with `tries`
 *        left: 6982, or 6983 once it is blocked. DO C4 carries the tries.
 */
static int check_failed_sw(uint8_t tries, uint8_t *resp) {
    s_failed_check_tries = tries;
    return apdu_sw(resp, tries == 0 ? SW_AUTH_METHOD_BLOCKED : SW_SECURITY_NOT_SATISFIED);
}

/**
 * \brief Answers a failed password check: the password is no longer verified.
 */
static int pw_check_failed(pin_slot_t slot, uint8_t *resp) {
    if (slot == PIN_SLOT_PW1) {
        clear_pw1_access();
    } else {
        pw3_verified = false;
    }
    const uint8_t retries = pw_retries(slot);
    LOG_W(TAG, "PIN verification failed, %d retries left", retries);
    return check_failed_sw(retries, resp);
}

/**
 * \brief Handles APDU `VERIFY` (OpenPGP 3.4 §7.2.2).
 *
 * P2 81 (PW1 for PSO:CDS), 82 (PW1 for the other commands) or 83 (PW3).
 * P1=00 with data checks the password, a value of any length uses a try;
 * P1=00 without data reports the access status (9000 when verified, else
 * 63Cx); P1=FF without data resets it.
 * The factory PIN answers 6985 while the badge is locked.
 * \param apdu Parsed APDU request.
 * \param resp Output response buffer.
 * \param resp_max Maximum size of `resp`.
 * \return APDU status/response length result.
 */
static int cmd_verify(const apdu_t *apdu, uint8_t *resp, size_t resp_max) {
    (void)resp_max;
    bool *access = nullptr;
    switch (apdu->p2) {
        case PW1_CODE_1: access = &pw1_cds_verified; break;
        case PW1_CODE_2: access = &pw1_other_verified; break;
        case PW3_CODE:   access = &pw3_verified; break;
        default:         return apdu_sw(resp, SW_INCORRECT_P1P2);
    }
    const pin_slot_t slot = (apdu->p2 == PW3_CODE) ? PIN_SLOT_PW3 : PIN_SLOT_PW1;

    if (apdu->p1 == VERIFY_P1_RESET) {
        if (apdu->lc != 0) {
            return apdu_sw(resp, SW_WRONG_LENGTH);
        }
        *access = false;
        return apdu_sw(resp, SW_OK);
    }
    if (apdu->p1 != VERIFY_P1_CHECK) {
        return apdu_sw(resp, SW_INCORRECT_P1P2);
    }

    if (apdu->lc == 0) {
        const uint8_t retries = pw_retries(slot);
        if (retries == 0) {
            return apdu_sw(resp, SW_AUTH_METHOD_BLOCKED);
        }
        return apdu_sw(resp, *access ? SW_OK : (0x63C0 | retries));
    }

    if (!verify_pw(slot, apdu->data, apdu->lc)) {
        return pw_check_failed(slot, resp);
    }
    if (factory_pw_refused(slot, apdu->data, apdu->lc)) {
        *access = false;
        return apdu_sw(resp, SW_CONDITIONS_NOT_SATISFIED);
    }
    *access = true;
    LOG_I(TAG, "PW %02X verified", apdu->p2);
    return apdu_sw(resp, SW_OK);
}

/**
 * \brief Handles APDU `CHANGE REFERENCE DATA` (OpenPGP 3.4 §7.2.3).
 *
 * The data is old || new without separator. The old value has the length of
 * the stored reference, so one command checks exactly one old value. Before a
 * try is consumed only the public minimum length is checked: data shorter than
 * the stored reference answers like a wrong old value, so the stored length
 * stays secret. The new value is judged once the old one
 * is verified; a correct old value restores the tries even if the new one is
 * refused or cannot be stored. The factory PIN as old value answers 6985 while
 * the badge is locked.
 * \param apdu Parsed APDU request.
 * \param resp Output response buffer.
 * \param resp_max Maximum size of `resp`.
 * \return APDU status/response length result.
 */
static int cmd_change_reference_data(const apdu_t *apdu, uint8_t *resp, size_t resp_max) {
    (void)resp_max;
    pin_slot_t slot;
    size_t old_len;
    if (apdu->p2 == PW1_CODE_1) {
        slot = PIN_SLOT_PW1;
        old_len = pin_storage_openpgp_pw1_length();
    } else if (apdu->p2 == PW3_CODE) {
        slot = PIN_SLOT_PW3;
        old_len = pin_storage_openpgp_pw3_length();
    } else {
        return apdu_sw(resp, SW_INCORRECT_P1P2);
    }

    if (apdu->lc < 2 * pw_min_len(slot)) {
        return apdu_sw(resp, SW_WRONG_LENGTH);
    }
    old_len = std::min<size_t>(old_len, apdu->lc);
    if (!verify_pw(slot, apdu->data, old_len)) {
        return pw_check_failed(slot, resp);
    }
    if (factory_pw_refused(slot, apdu->data, old_len)) {
        return apdu_sw(resp, SW_CONDITIONS_NOT_SATISFIED);
    }
    const uint8_t *new_pw = apdu->data + old_len;
    const size_t new_len = apdu->lc - old_len;
    const uint16_t sw = check_new_pw(new_pw, new_len, pw_min_len(slot));
    if (sw != SW_OK) {
        return apdu_sw(resp, sw);
    }
    if (!set_pw(slot, new_pw, new_len)) {
        return apdu_sw(resp, SW_UNKNOWN);
    }
    LOG_I(TAG, "PW %02X changed", apdu->p2);
    return apdu_sw(resp, SW_OK);
}

/**
 * \brief Counts one PSO:CDS in the signature counter and stores it before
 *        the signature is computed. The counter stays at SIG_COUNT_MAX.
 * \return `false` when the new count could not be stored.
 */
static bool count_signature(void) {
    if (sig_count >= SIG_COUNT_MAX) return true;
    OpenpgpNvsState& st = state_edit();
    st.sig_count = sig_count + 1;
    return state_commit();
}

/**
 * \brief Signs a DigestInfo with the RSA key of role `r` (PKCS#1 v1.5). A SIG
 *        signature is counted first (count_signature()). The private key is
 *        unsealed for the call only. Caller holds s_lock.
 * \return An OpenPGP status word.
 */
static uint16_t rsa_sign_role(int r, const uint8_t *digestinfo, size_t di_len,
                              uint8_t *sig, size_t sig_cap, size_t *sig_len) {
    static EXT_RAM_BSS_ATTR uint8_t blob[GPG_RSA_BLOB_MAX];
    size_t blob_len = 0;
    if (!gpg_storage_load_rsa_key(static_cast<uint8_t>(r), blob, sizeof(blob), &blob_len)) {
        return SW_CONDITIONS_NOT_SATISFIED;
    }
    const bool ok = (r != ROLE_SIG || count_signature()) &&
                    cdc::crypto::rsaSign(blob, blob_len, digestinfo, di_len, sig, sig_cap, sig_len);
    mbedtls_platform_zeroize(blob, sizeof(blob));
    return ok ? SW_OK : SW_UNKNOWN;
}

/**
 * \brief Signs the command data with the key of role SIG or AUT: PKCS#1 v1.5
 *        over a DigestInfo (RSA), a host hash (ECDSA) or the message (EdDSA).
 *        A SIG signature is counted first (count_signature()).
 * \return APDU status/response length result.
 */
static int sign_with_role(int r, const apdu_t *apdu, uint8_t *resp, size_t resp_max) {
    const bool counted = (r == ROLE_SIG);
    if (role_is_rsa[r]) {
        static EXT_RAM_BSS_ATTR uint8_t rsa_sig[cdc::crypto::RSA_MODULUS_MAX];
        size_t rsa_sig_len = 0;
        const uint16_t sw = rsa_sign_role(r, apdu->data, apdu->lc, rsa_sig, sizeof(rsa_sig), &rsa_sig_len);
        if (sw != SW_OK) {
            return apdu_sw(resp, sw);
        }
        return apdu_build_response(resp, resp_max, rsa_sig, rsa_sig_len, SW_OK);
    }

    if (role_in_keystore(r)) {
        if (!ecdsa_hash_len_valid(apdu->lc)) {
            return apdu_sw(resp, SW_WRONG_DATA);
        }
        const auto key = load_soft_key(r);
        if (!key) {
            return apdu_sw(resp, SW_CONDITIONS_NOT_SATISFIED);
        }
        if (counted && !count_signature()) {
            return apdu_sw(resp, SW_UNKNOWN);
        }
        uint8_t sig[cdc::mod_gpg::SOFT_SIG_MAX];
        const size_t sig_len = cdc::mod_gpg::softEcdsaSign(*key, apdu->data, apdu->lc, sig);
        if (sig_len == 0) {
            return apdu_sw(resp, SW_UNKNOWN);
        }
        return apdu_build_response(resp, resp_max, sig, sig_len, SW_OK);
    }

    const uint8_t slot = (r == ROLE_SIG) ? gpg_storage_sig_slot() : gpg_storage_aut_slot();
    uint8_t pubkey[P256_RAW_PUBKEY_SIZE];
    uint8_t curve = CDC_CURVE_ED25519;
    if (!se_ecc_key_read(slot, pubkey, sizeof(pubkey), &curve)) {
        LOG_E(TAG, "No key for role %d", r);
        return apdu_sw(resp, SW_CONDITIONS_NOT_SATISFIED);
    }
    if (curve == CDC_CURVE_P256 && !ecdsa_hash_len_valid(apdu->lc)) {
        return apdu_sw(resp, SW_WRONG_DATA);
    }
    if (counted && !count_signature()) {
        return apdu_sw(resp, SW_UNKNOWN);
    }
    uint8_t signature[64];  // R || S
    const bool ok = (curve == CDC_CURVE_P256)
                        ? se_ecdsa_sign_digest(slot, apdu->data, apdu->lc, signature)
                        : se_eddsa_sign(slot, apdu->data, apdu->lc, signature);
    if (!ok) {
        LOG_E(TAG, "Signature failed (role %d)", r);
        return apdu_sw(resp, SW_UNKNOWN);
    }
    return apdu_build_response(resp, resp_max, signature, sizeof(signature), SW_OK);
}

/**
 * \brief Handles APDU `PSO: COMPUTE DIGITAL SIGNATURE` (OpenPGP 3.4 §7.2.10)
 *        with the SIG key, after PW1 in mode 81. With PW1 status byte 00 the
 *        access status ends with this command.
 * \param apdu Parsed APDU request.
 * \param resp Output response buffer.
 * \param resp_max Maximum size of `resp`.
 * \return APDU status/response length result.
 */
static int cmd_pso_cds(const apdu_t *apdu, uint8_t *resp, size_t resp_max) {
    if (!pw1_cds_verified) {
        return apdu_sw(resp, SW_SECURITY_NOT_SATISFIED);
    }
    if (apdu->lc == 0) {
        return apdu_sw(resp, SW_WRONG_LENGTH);
    }
    if (!uif_confirmed(ROLE_SIG)) {
        return apdu_sw(resp, UIF_SW_NOT_CONFIRMED);
    }
    if (pw1_status == PW1_STATUS_SINGLE) {
        pw1_cds_verified = false;
    }
    return sign_with_role(ROLE_SIG, apdu, resp, resp_max);
}

/** \brief PSO padding indicator bytes (OpenPGP 3.4 §7.2.11, §7.2.12). */
static constexpr uint8_t PSO_PAD_RSA = 0x00;
static constexpr uint8_t PSO_PAD_AES = 0x02;

/** \brief AES block size; PSO data with AES is a multiple of it. */
static constexpr size_t AES_BLOCK_SIZE = 16;

/**
 * \brief AES-CBC with an initial chaining value of zero (OpenPGP 3.4 §7.2.11,
 *        §7.2.12) under the key of DO D5, loaded for this one operation.
 * \param encrypt `true` to encrypt, `false` to decrypt.
 * \return An OpenPGP status word.
 */
static uint16_t aes_cbc_with_stored_key(bool encrypt, const uint8_t *in, size_t len, uint8_t *out) {
    if (len == 0 || len % AES_BLOCK_SIZE != 0) {
        return SW_WRONG_LENGTH;
    }
    uint8_t key[AES256_KEY_SIZE];
    size_t key_len = 0;
    if (!gpg_storage_load_aes_key(key, &key_len)) {
        mbedtls_platform_zeroize(key, sizeof(key));
        return SW_CONDITIONS_NOT_SATISFIED;
    }
    static constexpr uint8_t ZERO_IV[AES_BLOCK_SIZE] = {};
    const bool ok = encrypt ? cdc::crypto::aesCbcEncrypt(key, key_len, ZERO_IV, in, len, out)
                            : cdc::crypto::aesCbcDecrypt(key, key_len, ZERO_IV, in, len, out);
    mbedtls_platform_zeroize(key, sizeof(key));
    if (!ok) {
        mbedtls_platform_zeroize(out, len);
        return SW_UNKNOWN;
    }
    return SW_OK;
}

/**
 * \brief PSO:DECIPHER with AES: `02 || cryptogram`, answers the plain text.
 */
static int cmd_pso_decipher_aes(const apdu_t *apdu, uint8_t *resp, size_t resp_max) {
    const size_t len = apdu->lc - 1;
    if (len + 2 > resp_max) {
        return apdu_sw(resp, SW_WRONG_LENGTH);
    }
    const uint16_t sw = aes_cbc_with_stored_key(false, apdu->data + 1, len, resp);
    if (sw != SW_OK) {
        return apdu_sw(resp, sw);
    }
    resp[len] = 0x90;
    resp[len + 1] = 0x00;
    return static_cast<int>(len + 2);
}

/**
 * \brief Handles APDU `PSO: ENCIPHER` (OpenPGP 3.4 §7.2.12) after PW1 in mode
 *        82: AES-CBC of the plain data, answers `02 || cryptogram`.
 */
static int cmd_pso_encipher(const apdu_t *apdu, uint8_t *resp, size_t resp_max) {
    if (!pw1_other_verified) {
        return apdu_sw(resp, SW_SECURITY_NOT_SATISFIED);
    }
    const size_t len = apdu->lc;
    if (len + 3 > resp_max) {
        return apdu_sw(resp, SW_WRONG_LENGTH);
    }
    const uint16_t sw = aes_cbc_with_stored_key(true, apdu->data, len, resp + 1);
    if (sw != SW_OK) {
        return apdu_sw(resp, sw);
    }
    resp[0] = PSO_PAD_AES;
    resp[len + 1] = 0x90;
    resp[len + 2] = 0x00;
    return static_cast<int>(len + 3);
}

/** \brief Prefix some hosts put in front of a Curve25519 public key. */
static constexpr uint8_t NATIVE_POINT_PREFIX = 0x40;

/**
 * \brief Extracts the external public key from an ECDH Cipher DO
 *        `A6 { 7F49 { 86 <public key> } }`; every length must match its
 *        content. The key is `04 || X || Y`, or for X25519 its 32 bytes, with
 *        or without the prefix 40.
 * \param point_len Length of the public key on the curve of the DEC key.
 * \return Pointer to the public key, or `nullptr`.
 */
static const uint8_t *parse_cipher_do(const uint8_t *data, size_t len, size_t point_len) {
    const uint8_t *a6 = nullptr, *pk_do = nullptr, *point = nullptr;
    size_t a6_len = 0, pk_do_len = 0, found_len = 0, pos = 0;
    uint16_t tag = 0;
    if (!ehl_parse_one(data, len, &pos, &tag, &a6, &a6_len) || tag != 0xA6 || pos != len) return nullptr;
    pos = 0;
    if (!ehl_parse_one(a6, a6_len, &pos, &tag, &pk_do, &pk_do_len) || tag != 0x7F49 || pos != a6_len) return nullptr;
    pos = 0;
    if (!ehl_parse_one(pk_do, pk_do_len, &pos, &tag, &point, &found_len) || tag != 0x86 || pos != pk_do_len) return nullptr;
    if (role_curve[ROLE_DEC] == CDC_CURVE_X25519) {
        if (found_len == point_len + 1 && point[0] == NATIVE_POINT_PREFIX) return point + 1;
        return found_len == point_len ? point : nullptr;
    }
    if (found_len != point_len || point[0] != 0x04) return nullptr;
    return point;
}

/**
 * \brief ECDH with a DEC key in the key store, answers the shared secret.
 */
static int decipher_with_soft_key(const apdu_t *apdu, uint8_t *resp, size_t resp_max) {
    const auto key = load_soft_key(ROLE_DEC);
    if (!key) {
        return apdu_sw(resp, SW_CONDITIONS_NOT_SATISFIED);
    }
    const uint8_t *peer = parse_cipher_do(apdu->data, apdu->lc, key->pubLen);
    if (!peer) {
        return apdu_sw(resp, SW_WRONG_DATA);
    }
    uint8_t shared[cdc::crypto::P384_SCALAR_LEN];
    const size_t len = cdc::mod_gpg::softEcdh(*key, peer, key->pubLen, shared);
    const int n = len != 0 ? apdu_build_response(resp, resp_max, shared, len, SW_OK) : apdu_sw(resp, SW_UNKNOWN);
    mbedtls_platform_zeroize(shared, sizeof(shared));
    return n;
}

/**
 * \brief Handles APDU `PSO: DECIPHER` (OpenPGP 3.4 §7.2.11) after PW1 in mode
 *        82: RSA (`00 || cryptogram`), AES (`02 || cryptogram`) or ECDH
 *        (Cipher DO, answers the shared secret).
 *
 * The TROPIC01 has no ECDH, so an ECC key is a software key: P-256 sealed in
 * R-Memory (GpgStorage), P-384 and X25519 in the key store. It is unsealed for
 * this one operation and wiped afterwards.
 * \param apdu Parsed APDU request.
 * \param resp Output response buffer.
 * \param resp_max Maximum size of `resp`.
 * \return APDU status/response length result.
 */
static int cmd_pso_decipher(const apdu_t *apdu, uint8_t *resp, size_t resp_max) {
    if (!pw1_other_verified) {
        return apdu_sw(resp, SW_SECURITY_NOT_SATISFIED);
    }
    if (apdu->lc < 1) {
        return apdu_sw(resp, SW_WRONG_LENGTH);
    }
    if (!uif_confirmed(ROLE_DEC)) {
        return apdu_sw(resp, UIF_SW_NOT_CONFIRMED);
    }
    if (apdu->data[0] == PSO_PAD_AES) {
        return cmd_pso_decipher_aes(apdu, resp, resp_max);
    }

    if (role_is_rsa[ROLE_DEC]) {
        if (apdu->data[0] != PSO_PAD_RSA || apdu->lc < 2) {
            return apdu_sw(resp, SW_WRONG_DATA);
        }
        static EXT_RAM_BSS_ATTR uint8_t blob[GPG_RSA_BLOB_MAX];
        size_t blob_len = 0;
        if (!gpg_storage_load_rsa_key(ROLE_DEC, blob, sizeof(blob), &blob_len)) {
            return apdu_sw(resp, SW_CONDITIONS_NOT_SATISFIED);
        }
        static EXT_RAM_BSS_ATTR uint8_t pt[cdc::crypto::RSA_MODULUS_MAX];
        size_t pt_len = 0;
        bool ok = cdc::crypto::rsaDecrypt(blob, blob_len, apdu->data + 1, apdu->lc - 1,
                                  pt, sizeof(pt), &pt_len);
        mbedtls_platform_zeroize(blob, sizeof(blob));
        if (!ok) {
            mbedtls_platform_zeroize(pt, sizeof(pt));
            return apdu_sw(resp, SW_UNKNOWN);
        }
        int n = apdu_build_response(resp, resp_max, pt, pt_len, SW_OK);
        mbedtls_platform_zeroize(pt, sizeof(pt));
        return n;
    }

    if (role_in_keystore(ROLE_DEC)) {
        return decipher_with_soft_key(apdu, resp, resp_max);
    }
    const uint8_t *peer_pubkey = parse_cipher_do(apdu->data, apdu->lc, P256_PUBKEY_SIZE);
    if (!peer_pubkey) {
        return apdu_sw(resp, SW_WRONG_DATA);
    }
    uint8_t dec_privkey[P256_PRIVKEY_SIZE];
    if (!gpg_storage_load_dec_privkey(dec_privkey)) {
        mbedtls_platform_zeroize(dec_privkey, sizeof(dec_privkey));
        return apdu_sw(resp, SW_CONDITIONS_NOT_SATISFIED);
    }
    uint8_t shared_secret[P256_ECDH_SECRET_SIZE];
    bool ok = ecdh_p256_compute_shared_secret(dec_privkey, peer_pubkey, shared_secret);
    mbedtls_platform_zeroize(dec_privkey, sizeof(dec_privkey));
    if (!ok) {
        mbedtls_platform_zeroize(shared_secret, sizeof(shared_secret));
        return apdu_sw(resp, SW_UNKNOWN);
    }
    int n = apdu_build_response(resp, resp_max, shared_secret, P256_ECDH_SECRET_SIZE, SW_OK);
    mbedtls_platform_zeroize(shared_secret, sizeof(shared_secret));
    return n;
}

/**
 * \brief Handles APDU MANAGE SECURITY ENVIRONMENT (INS 0x22).
 *
 * Per OpenPGP 3.4.1 §7.2.10: gpg / scd issue MSE before PSO to point the
 * key reference into a different slot. Two combinations matter in
 * practice:
 *   P1=0x41 P2=0xB6 + tag 83 01 01 → use SIG key for DSI (signature)
 *   P1=0x41 P2=0xA4 + tag 83 01 03 → use AUT key for INTERNAL AUTHENTICATE
 *
 * Our key-slot mapping is fixed by role (SIG=B6, DEC=B8, AUT=A4) so MSE is
 * effectively a no-op as long as the requested reference matches the role
 * encoded in P2. We accept the documented combinations and return SW_OK,
 * which is enough for gpg-card / ssh workflows that issue MSE defensively.
 */
static int cmd_manage_security_env(const apdu_t *apdu, uint8_t *resp, size_t resp_max) {
    (void)resp_max;
    if (apdu->p1 != 0x41) {
        return apdu_sw(resp, SW_INCORRECT_P1P2);
    }
    if (apdu->p2 != KEY_SIG && apdu->p2 != KEY_DEC && apdu->p2 != KEY_AUT) {
        return apdu_sw(resp, SW_INCORRECT_P1P2);
    }
    if (apdu->lc == 0 || apdu->data == nullptr) {
        return apdu_sw(resp, SW_WRONG_LENGTH);
    }
    // Parse the Cryptographic Reference Template: expect 83 01 <ref>.
    if (apdu->lc < 3 || apdu->data[0] != 0x83 || apdu->data[1] != 0x01) {
        return apdu_sw(resp, SW_WRONG_DATA);
    }
    const uint8_t ref = apdu->data[2];
    if (ref != 0x01 && ref != 0x02 && ref != 0x03) {
        return apdu_sw(resp, SW_WRONG_DATA);
    }
    // Cross-check: tag-83 reference must agree with P2 role.
    if ((apdu->p2 == KEY_SIG && ref != 0x01) ||
        (apdu->p2 == KEY_DEC && ref != 0x02) ||
        (apdu->p2 == KEY_AUT && ref != 0x03)) {
        return apdu_sw(resp, SW_CONDITIONS_NOT_SATISFIED);
    }
    return apdu_sw(resp, SW_OK);
}

/**
 * \brief Handles APDU INTERNAL AUTHENTICATE (INS 0x88).
 *
 * Signs the supplied authentication input with the AUT key. Used by
 * gpg-agent / ssh for client authentication.
 *
 * Per OpenPGP 3.4.1 §7.2.13:
 *   P1=0x00 P2=0x00, Lc = challenge length, Le = signature length.
 *   PW1 must be verified in mode 82.
 *
 * Signature format matches PSO:CDS: raw R||S for ECDSA, 64-byte EdDSA sig.
 */
static int cmd_internal_authenticate(const apdu_t *apdu, uint8_t *resp, size_t resp_max) {
    if (apdu->p1 != 0x00 || apdu->p2 != 0x00) {
        return apdu_sw(resp, SW_INCORRECT_P1P2);
    }
    if (!pw1_other_verified) {
        return apdu_sw(resp, SW_SECURITY_NOT_SATISFIED);
    }
    if (apdu->lc == 0 || apdu->data == nullptr) {
        return apdu_sw(resp, SW_WRONG_LENGTH);
    }
    if (!uif_confirmed(ROLE_AUT)) {
        return apdu_sw(resp, UIF_SW_NOT_CONFIRMED);
    }
    return sign_with_role(ROLE_AUT, apdu, resp, resp_max);
}

/**
 * \brief Reads the AUT key when it is an Ed25519 key in the secure element
 *        that a keypad PW1 can unlock. Caller holds s_lock.
 */
static bool ssh_aut_pubkey(uint8_t pub[ED25519_PUBKEY_SIZE]) {
    if (card_terminated || kdf_active || role_is_rsa[ROLE_AUT] || role_in_keystore(ROLE_AUT)) return false;
    uint8_t key[P256_RAW_PUBKEY_SIZE];
    uint8_t curve = CDC_CURVE_P256;
    if (!se_ecc_key_read(gpg_storage_aut_slot(), key, sizeof(key), &curve) ||
        curve != CDC_CURVE_ED25519) {
        return false;
    }
    memcpy(pub, key, ED25519_PUBKEY_SIZE);
    return true;
}

bool openpgp_own_key_exportable(void) {
    StateGuard guard(s_lock);
    return !role_is_rsa[ROLE_SIG] && !role_in_keystore(ROLE_SIG) && !role_in_keystore(ROLE_DEC);
}

uint32_t openpgp_state_generation(void) {
    return s_state_generation.load();
}

int openpgp_ssh_aut_key(cdc::core::SshKey *key) {
    if (!key) return 0;
    TryStateGuard guard(s_lock);
    if (!guard.owned()) return -1;
    if (!ssh_aut_pubkey(key->pub)) return 0;
    key->algo = cdc::core::SshKeyAlgo::ED25519;
    key->pubLen = ED25519_PUBKEY_SIZE;
    key->application[0] = '\0';
    key->pinRequired = true;
    return 1;
}

cdc::core::SshSignStatus openpgp_ssh_aut_sign(const uint8_t *pub, const char *pin,
                                              const uint8_t *msg, size_t len, uint8_t sig[64],
                                              uint8_t *retries_left) {
    using cdc::core::SshSignStatus;
    if (!pub || !pin || !msg || len == 0 || !sig || !retries_left) return SshSignStatus::FAILED;
    TryStateGuard guard(s_lock);
    if (!guard.owned()) return SshSignStatus::FAILED;
    uint8_t current[ED25519_PUBKEY_SIZE];
    if (!ssh_aut_pubkey(current) || memcmp(current, pub, sizeof(current)) != 0) {
        return SshSignStatus::FAILED;
    }
    if (pw_retries(PIN_SLOT_PW1) == 0) return SshSignStatus::PIN_BLOCKED;
    const size_t pin_len = strnlen(pin, OPENPGP_PIN_MAX_LEN + 1);
    if (pin_len < OPENPGP_PW1_MIN_LEN || pin_len > OPENPGP_PIN_MAX_LEN) {
        *retries_left = pw_retries(PIN_SLOT_PW1);
        return SshSignStatus::WRONG_PIN;
    }
    if (!verify_pw(PIN_SLOT_PW1, reinterpret_cast<const uint8_t *>(pin), pin_len)) {
        clear_pw1_access();
        *retries_left = pw_retries(PIN_SLOT_PW1);
        feedback_report_verify(FEEDBACK_SVC_GPG, false, *retries_left);
        return *retries_left == 0 ? SshSignStatus::PIN_BLOCKED : SshSignStatus::WRONG_PIN;
    }
    return se_eddsa_sign(gpg_storage_aut_slot(), msg, len, sig) ? SshSignStatus::OK
                                                                : SshSignStatus::FAILED;
}

uint16_t openpgp_rsa_sig_bits(void) {
    StateGuard guard(s_lock);
    return role_is_rsa[ROLE_SIG] ? role_rsa_n_bits[ROLE_SIG] : 0;
}

bool openpgp_rsa_sig_public(uint8_t *n, size_t n_cap, size_t *n_len,
                            uint8_t e[OPENPGP_RSA_E_MAX], size_t *e_len) {
    StateGuard guard(s_lock);
    return !card_terminated && role_is_rsa[ROLE_SIG] &&
           rsa_role_public(ROLE_SIG, n, n_cap, n_len, e, e_len) == SW_OK;
}

bool openpgp_rsa_sig_sign(const uint8_t fp[20], const uint8_t *digestinfo, size_t di_len,
                          uint8_t *sig, size_t sig_cap, size_t *sig_len) {
    StateGuard guard(s_lock);
    if (card_terminated || !role_is_rsa[ROLE_SIG] ||
        memcmp(fp, fingerprint_sig, OPENPGP_FINGERPRINT_SIZE) != 0) {
        LOG_W(TAG, "RSA certification: the signature key changed");
        return false;
    }
    const cdc::core::MainWatchdogPause pause;
    const uint16_t sw = rsa_sign_role(ROLE_SIG, digestinfo, di_len, sig, sig_cap, sig_len);
    if (sw != SW_OK) LOG_W(TAG, "RSA certification: signature failed (%04X)", sw);
    return sw == SW_OK;
}

/**
 * \brief Handles APDU TERMINATE DF (INS 0xE6).
 *
 * Per OpenPGP 3.4.1 §7.2.18: takes the card into the *terminated* lifecycle
 * state. Allowed under PW3 verification, or unconditionally when both PW1
 * and PW3 retry counters have reached zero (last-resort recovery). The badge
 * user confirms it with a key press; without one the answer is 0x6600.
 *
 * After TERMINATE only SELECT and ACTIVATE FILE are accepted; every other
 * command returns SW_FILE_TERMINATED (0x6285).
 */
static int cmd_terminate_df(const apdu_t *apdu, uint8_t *resp, size_t resp_max) {
    (void)resp_max;
    if (apdu->p1 != 0x00 || apdu->p2 != 0x00) {
        return apdu_sw(resp, SW_INCORRECT_P1P2);
    }
    const bool both_blocked = pin_storage_openpgp_pw1_blocked() &&
                              pin_storage_openpgp_pw3_blocked();
    if (!pw3_verified && !both_blocked) {
        return apdu_sw(resp, SW_SECURITY_NOT_SATISFIED);
    }
    if (!s_touch.confirm(OPENPGP_TOUCH_RESET, 0, false)) {
        return apdu_sw(resp, UIF_SW_NOT_CONFIRMED);
    }
    if (s_state_unverified) {
        // Nothing is saved until ACTIVATE FILE; a restart ends this state.
        card_terminated = true;
    } else {
        OpenpgpNvsState& st = state_edit();
        st.card_terminated = 1;
        if (!state_commit()) {
            return apdu_sw(resp, SW_UNKNOWN);
        }
    }
    clear_access_status();
    LOG_W(TAG, "Card moved to TERMINATED state");
    return apdu_sw(resp, SW_OK);
}

static bool factory_reset_locked(void);

/**
 * \brief Handles APDU ACTIVATE FILE (INS 0x44).
 *
 * Per OpenPGP 3.4.1 §7.2.18: in operational state ACTIVATE FILE is a no-op
 * (SW_OK). In terminated state it wipes every persistent OpenPGP artefact
 * (keys, fingerprints, generation times, cardholder data, PINs) and returns
 * the card to operational state.
 */
static int cmd_activate_file(const apdu_t *apdu, uint8_t *resp, size_t resp_max) {
    (void)resp_max;
    if (apdu->p1 != 0x00 || apdu->p2 != 0x00) {
        return apdu_sw(resp, SW_INCORRECT_P1P2);
    }
    if (!card_terminated) {
        return apdu_sw(resp, SW_OK);
    }
    if (!factory_reset_locked()) {
        LOG_E(TAG, "ACTIVATE FILE: card not completely reset");
        return apdu_sw(resp, SW_UNKNOWN);
    }
    LOG_W(TAG, "ACTIVATE FILE: card reset to factory defaults");
    return apdu_sw(resp, SW_OK);
}

/**
 * \brief Factory reset of the card, caller holds the state lock: erases every
 *        key (both banks of SIG and DEC, AUT, RSA blobs, AES key) and the
 *        cardholder certificates, resets the PINs and the state. The
 *        attestation key and its certificate stay, as on a YubiKey, unless
 *        the stored state is not usable. The card is
 *        terminated while an erase or the PIN reset fails, so a key that is
 *        left stays unusable and another reset or ACTIVATE FILE completes it.
 * \return `false` when a key, a certificate or the PINs were not reset or
 *         the state was not stored.
 */
static bool factory_reset_locked(void) {
    OpenpgpNvsState& st = state_edit();
    bool ok = true;
    if (s_state_unverified) {
        ok = wipe_role_keys(st, ROLE_ATT);
        (void)cdc::mod_gpg::softCertErase();
        st.att = {};
    }
    AttestationState att = st.att;
    att.uif = UIF_OFF;
    for (int r = ROLE_SIG; r <= ROLE_AUT; ++r) {
        ok = wipe_role_keys(st, r) && ok;
        ok = save_cardholder_cert(r, nullptr, 0) == ESP_OK && ok;
    }
    ok = gpg_storage_delete_aes_key() && ok;
    ok = pin_storage_openpgp_reset() && ok;

    memset(&st, 0, sizeof(st));
    st.att = att;
    st.card_terminated = ok ? 0 : 1;
    st.selected_curve_sig = DEFAULT_CURVES[ROLE_SIG];
    st.selected_curve_aut = DEFAULT_CURVES[ROLE_AUT];
    st.rc_retries = pin_storage_openpgp_rc_retry_limit();
    snprintf(st.cardholder_lang, sizeof(st.cardholder_lang), "en");
    st.cardholder_sex = 0x39;
    st.pw1_status = PW1_STATUS_MULTIPLE;

    clear_access_status();
    s_state_unverified = false;
    ok = state_commit() && ok;
    feedback_report(FEEDBACK_SVC_GPG, FEEDBACK_OP_RESET, ok ? FEEDBACK_OK : FEEDBACK_FAILED);
    return ok;
}

bool openpgp_factory_reset(void) {
    StateGuard guard(s_lock);
    return factory_reset_locked();
}

bool openpgp_try_factory_reset(void) {
    TryStateGuard guard(s_lock);
    return guard.owned() && factory_reset_locked();
}

uint8_t openpgp_get_uif(uint8_t key_type) {
    const int r = role_index_for_key_ref(key_type);
    if (r < 0) return UIF_OFF;
    StateGuard guard(s_lock);
    return uif_mode[r];
}

bool openpgp_kdf_active(void) {
    StateGuard guard(s_lock);
    return kdf_active;
}

bool openpgp_set_uif(uint8_t key_type, uint8_t mode) {
    const int r = role_index_for_key_ref(key_type);
    bool ok = false;
    if (r >= 0) {
        StateGuard guard(s_lock);
        const uif_change_t change = uif_change(uif_mode[r], mode);
        ok = (change == UIF_CHANGE_OK || change == UIF_CHANGE_LOWERS) &&
             set_uif_locked(r, mode) == SW_OK;
    }
    feedback_report(FEEDBACK_SVC_GPG, FEEDBACK_OP_POLICY, ok ? FEEDBACK_OK : FEEDBACK_FAILED);
    return ok;
}

/**
 * \brief Handles APDU RESET RETRY COUNTER (INS 0x2C).
 *
 * Per OpenPGP 3.4 §7.2.4:
 *   P1=0x02, P2=0x81: reset PW1 with admin authorisation. Data = new PW1.
 *     Requires PW3 verified.
 *   P1=0x00, P2=0x81: reset PW1 using the Resetting Code. Data = RC || new PW1.
 * The try is stored before the code is compared; when it cannot be stored the
 * card answers 6F00 without a comparison. The new PW1 is checked once the code
 * matched, so no answer depends on the length of the stored code.
 */
static int cmd_reset_retry_counter(const apdu_t *apdu, uint8_t *resp, size_t resp_max) {
    (void)resp_max;
    if (apdu->p2 != PW1_CODE_1) {
        return apdu_sw(resp, SW_INCORRECT_P1P2);
    }
    if (apdu->p1 != 0x00 && apdu->p1 != 0x02) {
        return apdu_sw(resp, SW_INCORRECT_P1P2);
    }
    if (apdu->p1 == 0x00) {
        // RC path. Lc = RC || new PW1 (concatenated, no length prefix).
        if (s_rc_len == 0 || s_rc_retries == 0) {
            return apdu_sw(resp, SW_AUTH_METHOD_BLOCKED);
        }
        if (apdu->lc < OPENPGP_RC_MIN_LEN + OPENPGP_PW1_MIN_LEN) {
            return apdu_sw(resp, SW_WRONG_LENGTH);
        }
        const size_t rc_len = std::min<size_t>(s_rc_len, apdu->lc);
        // The try is stored before the comparison, so a reset cannot undo it.
        OpenpgpNvsState& st = state_edit();
        st.rc_retries = static_cast<uint8_t>(s_rc_retries - 1);
        if (!state_commit()) {
            return apdu_sw(resp, SW_UNKNOWN);
        }
        uint8_t input_hash[RC_HASH_SIZE];
        if (!compute_rc_hash(apdu->data, rc_len, s_rc_salt, input_hash)) {
            return apdu_sw(resp, SW_UNKNOWN);
        }
        uint8_t diff = 0;
        for (size_t i = 0; i < RC_HASH_SIZE; ++i) {
            diff |= static_cast<uint8_t>(s_rc_hash[i] ^ input_hash[i]);
        }
        mbedtls_platform_zeroize(input_hash, sizeof(input_hash));
        if (diff != 0) {
            return check_failed_sw(s_rc_retries, resp);
        }

        OpenpgpNvsState& restored = state_edit();
        restored.rc_retries = pin_storage_openpgp_rc_retry_limit();
        if (!state_commit()) {
            return apdu_sw(resp, SW_UNKNOWN);
        }
        const uint8_t *new_pw1 = apdu->data + rc_len;
        const size_t new_pw1_len = apdu->lc - rc_len;
        const uint16_t sw = check_new_pw(new_pw1, new_pw1_len, OPENPGP_PW1_MIN_LEN);
        if (sw != SW_OK) {
            return apdu_sw(resp, sw);
        }
        if (!set_pw(PIN_SLOT_PW1, new_pw1, new_pw1_len)) {
            return apdu_sw(resp, SW_UNKNOWN);
        }
        pin_storage_openpgp_reset_pw1_retries();
        LOG_I(TAG, "RESET RETRY COUNTER: PW1 reset via RC");
        return apdu_sw(resp, SW_OK);
    }
    // P1 == 0x02: admin-driven reset.
    if (!pw3_verified) {
        return apdu_sw(resp, SW_SECURITY_NOT_SATISFIED);
    }
    const uint16_t sw = check_new_pw(apdu->data, apdu->lc, OPENPGP_PW1_MIN_LEN);
    if (sw != SW_OK) {
        return apdu_sw(resp, sw);
    }
    if (!set_pw(PIN_SLOT_PW1, apdu->data, apdu->lc)) {
        return apdu_sw(resp, SW_UNKNOWN);
    }
    pin_storage_openpgp_reset_pw1_retries();
    LOG_I(TAG, "RESET RETRY COUNTER: PW1 reset by admin");
    return apdu_sw(resp, SW_OK);
}

/** \brief GENERATE ASYMMETRIC KEY PAIR P1 values (OpenPGP 3.4 §7.2.14). */
static constexpr uint8_t KEYPAIR_GENERATE = 0x80;
static constexpr uint8_t KEYPAIR_READ_PUBLIC = 0x81;

/**
 * \brief Answers `7F49 { inner }` (public key DO).
 * \return APDU status/response length result.
 */
static int respond_public_key_do(const uint8_t *inner, size_t inner_len, uint8_t *resp, size_t resp_max) {
    static EXT_RAM_BSS_ATTR uint8_t outbuf[cdc::crypto::RSA_MODULUS_MAX + 32];
    size_t pos = tlv_write_tag(outbuf, 0x7F49);
    pos += tlv_write_len(outbuf + pos, inner_len);
    memcpy(outbuf + pos, inner, inner_len);
    pos += inner_len;
    return apdu_build_response(resp, resp_max, outbuf, pos, SW_OK);
}

/**
 * \brief Answers the public key of role `r` (OpenPGP 3.4 §7.2.14):
 *        `7F49 { 81 n 82 e }` for RSA, `7F49 { 86 point }` for ECC (P-256 as
 *        04 || X || Y, Ed25519 as its 32 bytes). The DEC point is read from
 *        its record without unsealing the private key. 6A88 when the role
 *        holds no key.
 *        X25519 answers its 32 bytes.
 * \return APDU status/response length result.
 */
static int respond_public_key(int r, uint8_t *resp, size_t resp_max) {
    static EXT_RAM_BSS_ATTR uint8_t inner[cdc::crypto::RSA_MODULUS_MAX + 16];
    size_t inner_len = 0;
    if (role_is_rsa[r]) {
        static EXT_RAM_BSS_ATTR uint8_t n_buf[cdc::crypto::RSA_MODULUS_MAX];
        uint8_t e_buf[OPENPGP_RSA_E_MAX];
        size_t n_len = 0, e_len = 0;
        const uint16_t sw = rsa_role_public(r, n_buf, sizeof(n_buf), &n_len, e_buf, &e_len);
        if (sw != SW_OK) {
            return apdu_sw(resp, sw);
        }
        inner_len += tlv_build(inner + inner_len, sizeof(inner) - inner_len, 0x81, n_buf, n_len);
        inner_len += tlv_build(inner + inner_len, sizeof(inner) - inner_len, 0x82, e_buf, e_len);
        return respond_public_key_do(inner, inner_len, resp, resp_max);
    }

    uint8_t point[cdc::crypto::P384_POINT_LEN];
    size_t point_len = P256_PUBKEY_SIZE;
    if (role_in_keystore(r)) {
        const auto key = load_soft_key(r);
        if (!key) {
            return apdu_sw(resp, SW_REFERENCED_DATA_NOT_FOUND);
        }
        point_len = key->pubLen;
        memcpy(point, key->pub, point_len);
    } else if (r == ROLE_DEC) {
        if (!gpg_storage_load_dec_pubkey(point)) {
            return apdu_sw(resp, SW_REFERENCED_DATA_NOT_FOUND);
        }
    } else {
        // The chip returns P-256 as X || Y; the card encoding adds the 0x04 prefix.
        uint8_t curve = CDC_CURVE_P256;
        const uint8_t slot = (r == ROLE_SIG) ? gpg_storage_sig_slot() : gpg_storage_aut_slot();
        if (!se_ecc_key_read(slot, point + 1, P256_RAW_PUBKEY_SIZE, &curve)) {
            return apdu_sw(resp, SW_REFERENCED_DATA_NOT_FOUND);
        }
        if (curve == CDC_CURVE_P256) {
            point[0] = 0x04;
        } else {
            memmove(point, point + 1, ED25519_PUBKEY_SIZE);
            point_len = ED25519_PUBKEY_SIZE;
        }
    }
    inner_len = tlv_build(inner, sizeof(inner), 0x86, point, point_len);
    return respond_public_key_do(inner, inner_len, resp, resp_max);
}

/**
 * \brief Generates a new key for role `r` and installs it like an import
 *        (install_sig_key() and the other install functions).
 * \return An OpenPGP status word.
 */
static uint16_t generate_role_key(int r) {
    if (role_in_keystore(r)) {
        auto key = cdc::core::wipedPsramAlloc<cdc::mod_gpg::SoftKey>();
        if (!key || !cdc::mod_gpg::softKeyGenerate(role_soft_alg(r), role_rsa_n_bits[r], key.get())) {
            return SW_UNKNOWN;
        }
        return install_soft_key(r, KEY_ORIGIN_GENERATED, *key);
    }
    if (role_is_rsa[r]) {
        static EXT_RAM_BSS_ATTR uint8_t blob[GPG_RSA_BLOB_MAX];
        size_t blob_len = 0;
        LOG_W(TAG, "Generating RSA-%u key (software, slow) for role %d", role_rsa_n_bits[r], r);
        uint16_t sw = SW_UNKNOWN;
        if (cdc::crypto::rsaGenerateKey(role_rsa_n_bits[r], gpg_trng_random, blob, sizeof(blob), &blob_len)) {
            sw = install_rsa_key(r, KEY_ORIGIN_GENERATED, blob, blob_len);
        }
        mbedtls_platform_zeroize(blob, sizeof(blob));
        return sw;
    }
    if (r == ROLE_SIG) return install_sig_key(KEY_ORIGIN_GENERATED, nullptr);
    if (r == ROLE_AUT) return install_aut_key(KEY_ORIGIN_GENERATED, nullptr);
    uint8_t privkey[P256_PRIVKEY_SIZE];
    uint8_t pubkey[P256_PUBKEY_SIZE];
    uint16_t sw = SW_UNKNOWN;
    if (ecdh_p256_generate_keypair(privkey, pubkey)) {
        sw = install_dec_key(KEY_ORIGIN_GENERATED, privkey, pubkey);
    }
    mbedtls_platform_zeroize(privkey, sizeof(privkey));
    return sw;
}

/**
 * \brief Handles APDU `GENERATE ASYMMETRIC KEY PAIR` (OpenPGP 3.4 §7.2.14).
 *
 * P1 80 generates a key (PW3 required), P1 81 reads the public key; P2 00.
 * The data is exactly one CRT: B6, B8 or A4, empty or `84 01 <ref>`.
 * \param apdu Parsed APDU request.
 * \param resp Output response buffer.
 * \param resp_max Maximum size of `resp`.
 * \return APDU status/response length result.
 */
static int cmd_generate_keypair(const apdu_t *apdu, uint8_t *resp, size_t resp_max) {
    if ((apdu->p1 != KEYPAIR_GENERATE && apdu->p1 != KEYPAIR_READ_PUBLIC) || apdu->p2 != 0x00) {
        return apdu_sw(resp, SW_INCORRECT_P1P2);
    }
    size_t pos = 0;
    uint16_t tag = 0;
    const uint8_t *crt = nullptr;
    size_t crt_len = 0;
    if (apdu->lc == 0 || !ehl_parse_one(apdu->data, apdu->lc, &pos, &tag, &crt, &crt_len) ||
        pos != apdu->lc) {
        return apdu_sw(resp, SW_WRONG_DATA);
    }
    const int r = role_for_crt(tag, crt, crt_len);
    if (r < 0) {
        return apdu_sw(resp, SW_WRONG_DATA);
    }
    if (apdu->p1 == KEYPAIR_GENERATE) {
        if (!pw3_verified) {
            return apdu_sw(resp, SW_SECURITY_NOT_SATISFIED);
        }
        const uint16_t sw = generate_role_key(r);
        if (sw != SW_OK) {
            return apdu_sw(resp, sw);
        }
        LOG_I(TAG, "Key generated for role %d", r);
    }
    return respond_public_key(r, resp, resp_max);
}

/**
 * \brief Reads the public key of an ECC slot for a fingerprint:
 *        Ed25519 32 bytes, P-256 X || Y.
 * \return Public key length, 0 on failure.
 */
static size_t read_fingerprint_key(uint8_t slot, uint8_t pubkey[P256_RAW_PUBKEY_SIZE], uint8_t *curve) {
    if (!se_ecc_key_read(slot, pubkey, P256_RAW_PUBKEY_SIZE, curve)) return 0;
    return (*curve == CDC_CURVE_ED25519) ? ED25519_PUBKEY_SIZE : P256_RAW_PUBKEY_SIZE;
}

/**
 * \brief openpgp_generate_keys() body; caller holds the state lock.
 */
static bool generate_keys_locked(uint8_t curve, const char *user_id) {
    const size_t uid_len = user_id ? strnlen(user_id, OPENPGP_USER_ID_MAX) : 0;
    if (!gpg_storage_ready() || s_state_unverified || uid_len >= OPENPGP_USER_ID_MAX ||
        (curve != CDC_CURVE_ED25519 && curve != CDC_CURVE_P256) || !replacement_write_safe()) {
        return false;
    }

    // The new keys go to the spare banks; the old ones stay usable until the
    // state switching all three banks is stored.
    uint8_t dec_priv[P256_PRIVKEY_SIZE];
    uint8_t dec_pub[P256_PUBKEY_SIZE];
    bool ok = ecdh_p256_generate_keypair(dec_priv, dec_pub) &&
              stage_ecc_key(gpg_storage_sig_spare_slot(), curve, nullptr) &&
              stage_dec_key(dec_priv, dec_pub) && gpg_storage_check_spare_dec_key() &&
              stage_ecc_key(gpg_storage_aut_spare_slot(), curve, nullptr);
    mbedtls_platform_zeroize(dec_priv, sizeof(dec_priv));

    const uint32_t created = now_unix();
    uint8_t fp[CARD_ROLES][OPENPGP_FINGERPRINT_SIZE] = {};
    uint8_t pubkey[P256_RAW_PUBKEY_SIZE];
    uint8_t key_curve = curve;
    size_t len = ok ? read_fingerprint_key(gpg_storage_sig_spare_slot(), pubkey, &key_curve) : 0;
    ok = len > 0 && cdc::mod_gpg::calculateFingerprintV4(key_curve, pubkey, len, created, fp[ROLE_SIG]);
    ok = ok && cdc::mod_gpg::calculateFingerprintV4Ecdh(dec_pub + 1, created, fp[ROLE_DEC]);
    len = ok ? read_fingerprint_key(gpg_storage_aut_spare_slot(), pubkey, &key_curve) : 0;
    ok = len > 0 && cdc::mod_gpg::calculateFingerprintV4(key_curve, pubkey, len, created, fp[ROLE_AUT]);

    if (ok) {
        OpenpgpNvsState& st = state_edit();
        st.selected_curve_sig = curve;
        st.selected_curve_aut = curve;
        st.dec_curve = stored_curve(CDC_CURVE_P256);
        for (int r = ROLE_SIG; r <= ROLE_AUT; ++r) {
            state_switch_bank(st, r);
            st.role_is_rsa[r] = 0;
            state_set_new_key(st, r, KEY_ORIGIN_GENERATED, created);
            memcpy(state_fingerprint(st, r), fp[r], OPENPGP_FINGERPRINT_SIZE);
        }
        if (uid_len > 0) {
            memset(st.user_id, 0, sizeof(st.user_id));
            memcpy(st.user_id, user_id, uid_len);
            memset(st.cardholder_name, 0, sizeof(st.cardholder_name));
            memcpy(st.cardholder_name, user_id,
                   uid_len < sizeof(st.cardholder_name) ? uid_len : sizeof(st.cardholder_name) - 1);
        }
        ok = state_commit();
    }

    // The ECC spares hold the staged keys after a failure, the replaced ECC
    // keys after success; the RSA banks and the key store hold no key of these
    // roles.
    for (int r = ROLE_SIG; r <= ROLE_AUT; ++r) {
        if (!delete_ecc_bank(r, true)) LOG_W(TAG, "generate: spare bank of role %d not erased", r);
        if (!ok) continue;
        (void)erase_soft_keys(r);
        for (const bool spare : {false, true}) {
            if (!gpg_storage_delete_rsa_key(static_cast<uint8_t>(r), spare)) {
                LOG_W(TAG, "generate: RSA blob of role %d not erased", r);
            }
        }
    }
    if (!ok) {
        LOG_E(TAG, "generate: failed, previous keys kept");
        return false;
    }
    LOG_I(TAG, "generate: keys installed");
    return true;
}

bool openpgp_generate_keys(uint8_t curve, const char *user_id) {
    StateGuard guard(s_lock);
    const bool ok = generate_keys_locked(curve, user_id);
    feedback_report(FEEDBACK_SVC_GPG, FEEDBACK_OP_KEY_CREATE, ok ? FEEDBACK_OK : FEEDBACK_FAILED);
    return ok;
}

using cdc::mod_gpg::ATTESTATION_CERT_MAX;
static_assert(ATTESTATION_CERT_MAX == CARDHOLDER_CERT_MAX, "a statement fits a cardholder certificate");

/**
 * \brief Loads the attestation key and its certificate for a statement.
 *
 * A card without an attestation key makes one at first need, P-256 in the key
 * store, and a self-signed CA certificate. A certificate that does not belong
 * to a key generated here is replaced; for an imported key only the host can
 * supply it. After a change of the algorithm attributes the host provides the
 * key.
 * \param key Receives the key.
 * \param cert Receives the certificate, ATTESTATION_CERT_MAX bytes.
 * \param cert_len Receives its length.
 * \param subject Receives the subject, a view into `cert`.
 * \return An OpenPGP status word.
 */
static uint16_t attestation_authority(cdc::mod_gpg::SoftKeyPtr *key, uint8_t *cert, size_t *cert_len,
                                      cdc::x509::Span *subject) {
    using namespace cdc::mod_gpg;
    if (key_origin[ROLE_ATT] == KEY_ORIGIN_NONE) {
        if (role_is_rsa[ROLE_ATT] || role_curve[ROLE_ATT] != DEFAULT_CURVES[ROLE_ATT]) {
            return SW_CONDITIONS_NOT_SATISFIED;
        }
        const uint16_t sw = generate_role_key(ROLE_ATT);
        s_software_key_stored = false;
        if (sw != SW_OK) return sw;
        LOG_I(TAG, "Attestation key generated");
    }
    *key = load_soft_key(ROLE_ATT);
    if (!*key) return SW_UNKNOWN;
    if (softCertLoad(cert, cert_len) && attestationCertMatches(cert, *cert_len, **key, subject)) return SW_OK;
    if (key_origin[ROLE_ATT] != KEY_ORIGIN_GENERATED) {
        LOG_W(TAG, "No certificate of the attestation key");
        return SW_CONDITIONS_NOT_SATISFIED;
    }
    *cert_len = ATTESTATION_CERT_MAX;
    if (!attestationIssueAuthority(**key, cert, cert_len)) return SW_UNKNOWN;
    const auto res = softCertSave(cert, *cert_len);
    if (res != cdc::core::KeyStore::Result::OK) return keystore_sw(res);
    return attestationCertMatches(cert, *cert_len, **key, subject) ? SW_OK : SW_UNKNOWN;
}

/**
 * \brief GET DATA FC: the certificate of the attestation key, made at first
 *        need; empty when there is none.
 */
static int get_attestation_cert(const apdu_t *apdu, uint8_t *resp, size_t resp_max) {
    using namespace cdc::mod_gpg;
    static_assert(ATTESTATION_CERT_MAX <= sizeof(g_resp_buffer), "certificate fits the response buffer");
    size_t len = ATTESTATION_CERT_MAX;
    if (!softCertLoad(g_resp_buffer, &len)) {
        SoftKeyPtr key;
        cdc::x509::Span subject;
        len = ATTESTATION_CERT_MAX;
        if (attestation_authority(&key, g_resp_buffer, &len, &subject) != SW_OK) len = 0;
    }
    return respond_chunked(len, apdu->le, resp, resp_max);
}

/** \brief PUT DATA FC (PW3 verified): stores or, without data, erases the certificate. */
static int put_attestation_cert(const apdu_t *apdu, uint8_t *resp) {
    using cdc::core::KeyStore;
    if (apdu->lc > ATTESTATION_CERT_MAX) {
        return apdu_sw(resp, SW_WRONG_LENGTH);
    }
    const KeyStore::Result res = apdu->lc == 0 ? cdc::mod_gpg::softCertErase()
                                               : cdc::mod_gpg::softCertSave(apdu->data, apdu->lc);
    if (res == KeyStore::Result::OK || (apdu->lc == 0 && res == KeyStore::Result::NOT_FOUND)) {
        return apdu_sw(resp, SW_OK);
    }
    return apdu_sw(resp, keystore_sw(res));
}

/** \brief Room for the public key of any role as X.509 sees it. */
struct RolePublicKey {
    uint8_t point[cdc::crypto::P384_POINT_LEN];
    cdc::mod_gpg::SoftRsaPublic rsa;
};

/** \brief Reads the public key of role SIG, DEC or AUT; `out` views `buf`. */
static bool role_public_key(int r, RolePublicKey *buf, cdc::x509::PublicKey *out) {
    using cdc::x509::KeyType;
    *out = {};
    if (role_is_rsa[r]) {
        size_t n_len = 0, e_len = 0;
        static_assert(sizeof(buf->rsa.e) >= OPENPGP_RSA_E_MAX, "exponent buffer");
        if (rsa_role_public(r, buf->rsa.n, sizeof(buf->rsa.n), &n_len, buf->rsa.e, &e_len) != SW_OK) return false;
        *out = {KeyType::Rsa, {buf->rsa.n, n_len}, {buf->rsa.e, e_len}};
        return true;
    }
    if (role_in_keystore(r)) {
        const auto key = load_soft_key(r);
        if (!key) return false;
        memcpy(buf->point, key->pub, key->pubLen);
        *out = {key->alg == cdc::mod_gpg::SoftAlg::X25519 ? KeyType::X25519 : KeyType::P384, {buf->point, key->pubLen}};
        return true;
    }
    if (r == ROLE_DEC) {
        *out = {KeyType::P256, {buf->point, P256_PUBKEY_SIZE}};
        return gpg_storage_load_dec_pubkey(buf->point);
    }
    uint8_t curve = CDC_CURVE_P256;
    const uint8_t slot = r == ROLE_SIG ? gpg_storage_sig_slot() : gpg_storage_aut_slot();
    buf->point[0] = 0x04;
    if (!se_ecc_key_read(slot, buf->point + 1, P256_RAW_PUBKEY_SIZE, &curve)) return false;
    *out = curve == CDC_CURVE_ED25519
               ? cdc::x509::PublicKey{KeyType::Ed25519, {buf->point + 1, ED25519_PUBKEY_SIZE}}
               : cdc::x509::PublicKey{KeyType::P256, {buf->point, P256_PUBKEY_SIZE}};
    return true;
}

/** \brief Class byte of the Yubico command ATTEST. */
static constexpr uint8_t CLA_YUBICO = 0x80;

/**
 * \brief Handles APDU `80 FB <key reference> 00` (Yubico): writes a statement
 *        that the key of SIG (1), DEC (2) or AUT (3) was generated on this
 *        badge into the cardholder certificate of that key.
 *
 * Needs PW1 in mode 81 and, with UIF D9 set, a touch. 6A88 without a key, 6985
 * for a key that was imported or without a usable attestation key.
 */
static int cmd_attest(const apdu_t *apdu, uint8_t *resp) {
    using namespace cdc::mod_gpg;
    if (apdu->p1 < 1 || apdu->p1 > CARD_ROLES || apdu->p2 != 0x00) {
        return apdu_sw(resp, SW_INCORRECT_P1P2);
    }
    if (!pw1_cds_verified) {
        return apdu_sw(resp, SW_SECURITY_NOT_SATISFIED);
    }
    const int r = apdu->p1 - 1;
    if (!role_key_present(r)) {
        return apdu_sw(resp, SW_REFERENCED_DATA_NOT_FOUND);
    }
    if (key_origin[r] != KEY_ORIGIN_GENERATED) {
        return apdu_sw(resp, SW_CONDITIONS_NOT_SATISFIED);
    }
    if (!uif_confirmed(ROLE_ATT)) {
        return apdu_sw(resp, UIF_SW_NOT_CONFIRMED);
    }

    static EXT_RAM_BSS_ATTR uint8_t ca_cert[ATTESTATION_CERT_MAX];
    static EXT_RAM_BSS_ATTR uint8_t statement[ATTESTATION_CERT_MAX];
    static EXT_RAM_BSS_ATTR RolePublicKey public_key;
    SoftKeyPtr authority;
    cdc::x509::Span issuer;
    size_t len = sizeof(ca_cert);
    const uint16_t sw = attestation_authority(&authority, ca_cert, &len, &issuer);
    if (sw != SW_OK) {
        return apdu_sw(resp, sw);
    }

    static constexpr const char *ROLE_LABELS[CARD_ROLES] = {"SIG", "DEC", "AUT"};
    OpenpgpNvsState& st = state_edit();
    AttestedKey key = {};
    key.role = ROLE_LABELS[r];
    key.cardholder = cardholder_name;
    key.fingerprint = state_fingerprint(st, r);
    key.generated = state_gen_time(st, r);
    key.signatures = r == ROLE_SIG ? &sig_count : nullptr;
    key.serial = s_openpgp_aid + AID_SERIAL_OFFSET;
    key.uif = uif_mode[r];
    len = sizeof(statement);
    if (!role_public_key(r, &public_key, &key.key) || !attestationIssue(*authority, issuer, key, statement, &len)) {
        return apdu_sw(resp, SW_UNKNOWN);
    }
    if (const esp_err_t err = save_cardholder_cert(r, statement, len); err != ESP_OK) {
        return apdu_sw(resp, err == ESP_ERR_NVS_NOT_ENOUGH_SPACE ? SW_NOT_ENOUGH_SPACE : SW_UNKNOWN);
    }
    LOG_I(TAG, "Role %d attested (%u bytes)", r, static_cast<unsigned>(len));
    return apdu_sw(resp, SW_OK);
}

/**
 * \brief Handles APDU `F2 00 00` (Yubico): sets the attempts of PW1, the
 *        Resetting Code and PW3 (one byte each, 1 to 99) and restores the
 *        counters to them. Needs PW3. 0 for the Resetting Code keeps its limit.
 */
static int cmd_set_pin_retries(const apdu_t *apdu, uint8_t *resp) {
    if (apdu->p1 != 0x00 || apdu->p2 != 0x00) {
        return apdu_sw(resp, SW_INCORRECT_P1P2);
    }
    if (!pw3_verified) {
        return apdu_sw(resp, SW_SECURITY_NOT_SATISFIED);
    }
    if (apdu->lc != 3) {
        return apdu_sw(resp, SW_WRONG_LENGTH);
    }
    const uint8_t limit_max = cdc::core::PinManager::PW_RETRY_LIMIT_MAX;
    const uint8_t pw1 = apdu->data[0];
    const uint8_t rc = apdu->data[1] != 0 ? apdu->data[1] : pin_storage_openpgp_rc_retry_limit();
    const uint8_t pw3 = apdu->data[2];
    if (pw1 == 0 || pw1 > limit_max || rc > limit_max || pw3 == 0 || pw3 > limit_max) {
        return apdu_sw(resp, SW_WRONG_DATA);
    }
    if (s_state_unverified || !pin_storage_openpgp_set_retry_limits(pw1, rc, pw3)) {
        return apdu_sw(resp, SW_UNKNOWN);
    }
    OpenpgpNvsState& st = state_edit();
    st.rc_retries = rc;
    return apdu_sw(resp, state_commit() ? SW_OK : SW_UNKNOWN);
}

/**
 * \brief Trim an APDU response to the host-requested Le window.
 *
 * If the dispatcher produced more payload than the host asked for, the host
 * receives the head (Le bytes) with 61xx and fetches the rest via GET
 * RESPONSE (INS 0xC0); xx is the remaining payload size (0x00 for more than
 * 255). Responses that fit, responses without Le and error SWs pass through.
 */
static int apply_response_chaining(uint32_t le, uint8_t *resp, size_t resp_max,
                                   int result_len) {
    if (result_len < 2) return result_len;
    const size_t payload_len = static_cast<size_t>(result_len - 2);
    const uint16_t sw = static_cast<uint16_t>((resp[result_len - 2] << 8) |
                                              resp[result_len - 1]);
    // Only chain on successful payloads; error SWs must surface verbatim.
    if (sw != SW_OK || le == 0 || payload_len <= le || payload_len > sizeof(g_resp_buffer)) {
        return result_len;
    }
    memcpy(g_resp_buffer, resp, payload_len);
    mbedtls_platform_zeroize(resp, payload_len);
    return resp_chain_emit(&g_out, payload_len, le, resp, resp_max);
}

/**
 * \brief Handles INS GET RESPONSE (0xC0): drains the chained response buffer.
 */
static int cmd_get_response(const apdu_t *apdu, uint8_t *resp, size_t resp_max) {
    return resp_chain_get_response(&g_out, apdu, resp, resp_max);
}

/**
 * \brief Handles APDU `GET CHALLENGE` (OpenPGP 3.4 §7.2.15): Le random bytes,
 *        1 to CHALLENGE_MAX.
 */
static int cmd_get_challenge(const apdu_t *apdu, uint8_t *resp, size_t resp_max) {
    if (apdu->p1 != 0x00 || apdu->p2 != 0x00) {
        return apdu_sw(resp, SW_INCORRECT_P1P2);
    }
    if (apdu->lc != 0 || apdu->le == 0 || apdu->le > CHALLENGE_MAX) {
        return apdu_sw(resp, SW_WRONG_LENGTH);
    }
    uint8_t challenge[CHALLENGE_MAX];
    se_random_fill(challenge, apdu->le);
    return apdu_build_response(resp, resp_max, challenge, apdu->le, SW_OK);
}

/** \brief No feedback for a command. */
static constexpr feedback_op_t FEEDBACK_NONE = FEEDBACK_OP_COUNT;

/**
 * \brief Feedback operation of PUT DATA: the AES key is a key import, the
 *        Resetting Code a credential change, a user interaction flag a policy
 *        change, every other DO a setting.
 */
static feedback_op_t put_data_feedback_op(const apdu_t *apdu) {
    switch ((apdu->p1 << 8) | apdu->p2) {
        case DO_AES_KEY: return FEEDBACK_OP_KEY_IMPORT;
        case DO_RC:      return FEEDBACK_OP_CHANGE_PIN;
        case DO_UIF_SIG:
        case DO_UIF_DEC:
        case DO_UIF_AUT:
        case DO_UIF_ATT: return FEEDBACK_OP_POLICY;
        default:         return FEEDBACK_OP_SETTINGS;
    }
}

/** \brief Status word at the end of a response of at least two bytes. */
static uint16_t response_sw(const uint8_t *resp, int result_len) {
    return static_cast<uint16_t>((resp[result_len - 2] << 8) | resp[result_len - 1]);
}

/**
 * \brief Reports the outcome of a command to the badge user: a failed
 *        password check (check_failed_sw(), 6983) as a wrong or blocked password,
 *        otherwise `op` with the result of the status word.
 * \param op Operation of the command, FEEDBACK_NONE for none.
 * \param resp Response of the command, ending in its status word.
 * \param result_len Length of `resp`.
 */
static void report_outcome(feedback_op_t op, const uint8_t *resp, int result_len) {
    if (op == FEEDBACK_NONE || result_len < 2) {
        return;
    }
    const uint16_t sw = response_sw(resp, result_len);
    if (s_failed_check_tries >= 0) {
        feedback_report_verify(FEEDBACK_SVC_GPG, false, s_failed_check_tries);
    } else if (sw == SW_AUTH_METHOD_BLOCKED) {
        feedback_report_verify(FEEDBACK_SVC_GPG, false, 0);
    } else if (op == FEEDBACK_OP_VERIFY) {
        feedback_report_verify(FEEDBACK_SVC_GPG, sw == SW_OK, FEEDBACK_REMAINING_UNKNOWN);
    } else {
        feedback_report(FEEDBACK_SVC_GPG, op, sw == SW_OK ? FEEDBACK_OK : FEEDBACK_FAILED);
    }
}

/**
 * \brief Runs one complete command (after command chaining).
 * \return APDU status/response length result.
 */
static int process_command(const apdu_t *apdu, uint8_t *resp, size_t resp_max) {
    // SELECT is always allowed, even in TERMINATED state; otherwise the host
    // could not target the application to issue ACTIVATE FILE.
    if (apdu->ins == INS_SELECT) {
        return cmd_select(apdu, resp, resp_max);
    }

    // All other commands require application to be selected
    if (!app_selected) {
        return apdu_sw(resp, SW_CONDITIONS_NOT_SATISFIED);
    }

    // While terminated, only ACTIVATE FILE is honoured. Per OpenPGP 3.4.1
    // §7.2.16 every other INS must return SW_FILE_TERMINATED (0x6285).
    if (card_terminated && apdu->ins != INS_ACTIVATE) {
        return apdu_sw(resp, SW_FILE_TERMINATED);
    }

    int result_len = 0;
    feedback_op_t op = FEEDBACK_NONE;
    s_software_key_stored = false;
    s_failed_check_tries = -1;
    switch (apdu->ins) {
        case INS_GET_DATA:
            result_len = cmd_get_data(apdu, resp, resp_max);
            break;

        case INS_SELECT_DATA:
            result_len = cmd_select_data(apdu, resp);
            break;

        case INS_PUT_DATA:
            op = put_data_feedback_op(apdu);
            result_len = cmd_put_data(apdu, resp, resp_max);
            break;

        case INS_PUT_DATA_ODD:
            op = FEEDBACK_OP_KEY_IMPORT;
            result_len = cmd_put_data_odd(apdu, resp, resp_max);
            break;

        case INS_VERIFY:
            if (apdu->p1 == VERIFY_P1_CHECK && apdu->lc > 0) op = FEEDBACK_OP_VERIFY;
            result_len = cmd_verify(apdu, resp, resp_max);
            if (response_sw(resp, result_len) == SW_CONDITIONS_NOT_SATISFIED) op = FEEDBACK_OP_LOCK_REFUSED;
            break;

        case INS_CHANGE_PIN:
            op = FEEDBACK_OP_CHANGE_PIN;
            result_len = cmd_change_reference_data(apdu, resp, resp_max);
            if (response_sw(resp, result_len) == SW_CONDITIONS_NOT_SATISFIED) op = FEEDBACK_OP_LOCK_REFUSED;
            break;

        case INS_RESET_RETRY:
            op = FEEDBACK_OP_CHANGE_PIN;
            result_len = cmd_reset_retry_counter(apdu, resp, resp_max);
            break;

        case INS_PSO:
            if (apdu->p1 == 0x9E && apdu->p2 == 0x9A) {
                op = FEEDBACK_OP_SIGN;
                result_len = cmd_pso_cds(apdu, resp, resp_max);
            } else if (apdu->p1 == 0x80 && apdu->p2 == 0x86) {
                op = FEEDBACK_OP_DECRYPT;
                result_len = cmd_pso_decipher(apdu, resp, resp_max);
            } else if (apdu->p1 == 0x86 && apdu->p2 == 0x80) {
                result_len = cmd_pso_encipher(apdu, resp, resp_max);
            } else {
                result_len = apdu_sw(resp, SW_INCORRECT_P1P2);
            }
            break;

        case INS_INTERNAL_AUTH:
            op = FEEDBACK_OP_AUTHENTICATE;
            result_len = cmd_internal_authenticate(apdu, resp, resp_max);
            break;

        case INS_MSE:
            result_len = cmd_manage_security_env(apdu, resp, resp_max);
            break;

        case INS_GENERATE_KEYPAIR:
            if (apdu->p1 == KEYPAIR_GENERATE) op = FEEDBACK_OP_KEY_CREATE;
            result_len = cmd_generate_keypair(apdu, resp, resp_max);
            break;

        case INS_GET_CHALLENGE:
            result_len = cmd_get_challenge(apdu, resp, resp_max);
            break;

        case INS_GET_VERSION: {
            // Yubico vendor command: major, minor and patch as one BCD byte each,
            // the version the management applet reports.
            auto bcd = [](uint8_t v) { return static_cast<uint8_t>(((v / 10) << 4) | (v % 10)); };
            const uint8_t ver[3] = {bcd(SCARD_YK_VERSION_MAJOR), bcd(SCARD_YK_VERSION_MINOR),
                                    bcd(SCARD_YK_VERSION_PATCH)};
            result_len = apdu_build_response(resp, resp_max, ver, sizeof(ver), SW_OK);
            break;
        }

        case OPENPGP_INS_SET_PIN_RETRIES:
            op = FEEDBACK_OP_SETTINGS;
            result_len = cmd_set_pin_retries(apdu, resp);
            break;

        case OPENPGP_INS_ATTEST:
            if (apdu->cla != CLA_YUBICO) return apdu_sw(resp, SW_INS_NOT_SUPPORTED);
            op = FEEDBACK_OP_SIGN;
            result_len = cmd_attest(apdu, resp);
            break;

        case INS_GET_RESPONSE:
            // Response chaining: GET RESPONSE drains g_resp_buffer itself.
            return cmd_get_response(apdu, resp, resp_max);

        case INS_TERMINATE:
            op = FEEDBACK_OP_RESET;
            result_len = cmd_terminate_df(apdu, resp, resp_max);
            break;

        case INS_ACTIVATE:
            result_len = cmd_activate_file(apdu, resp, resp_max);
            break;

        default:
            LOG_W(TAG, "Unknown instruction: 0x%02X", apdu->ins);
            return apdu_sw(resp, SW_INS_NOT_SUPPORTED);
    }

    if (s_software_key_stored && response_sw(resp, result_len) == SW_OK) op = FEEDBACK_OP_KEY_SOFTWARE;
    report_outcome(op, resp, result_len);
    return apply_response_chaining(apdu->le, resp, resp_max, result_len);
}

/**
 * \brief Clears the session state (selection, PIN verification, command
 *        chain, pending response); caller holds the state lock.
 */
static void deselect_locked(void) {
    app_selected = false;
    s_cert_role = ROLE_AUT;
    clear_access_status();
    chain_reset();
    response_reset();
}

int openpgp_process_apdu(const uint8_t *cmd, size_t cmd_len,
                         uint8_t *resp, size_t resp_max) {
    std::unique_lock<std::recursive_mutex> lock(s_lock, std::try_to_lock);
    if (!lock.owns_lock()) {
        LOG_W(TAG, "Card state busy on the main task");
        return apdu_sw(resp, SW_UNKNOWN);
    }
    if (s_reset_pending.exchange(false)) {
        deselect_locked();
    }

    apdu_t apdu;
    if (!apdu_parse(cmd, cmd_len, &apdu)) {
        LOG_E(TAG, "Invalid APDU");
        return apdu_sw(resp, SW_WRONG_LENGTH);
    }

    LOG_D(TAG, "APDU: CLA=%02X INS=%02X P1=%02X P2=%02X Lc=%d",
             apdu.cla, apdu.ins, apdu.p1, apdu.p2, apdu.lc);

    // A PW1/PW3 change, here or on the badge, ends every verified state.
    const uint32_t pw_changes = pin_storage_openpgp_change_count();
    if (pw_changes != s_pw_changes_seen) {
        s_pw_changes_seen = pw_changes;
        clear_access_status();
    }

    // Any command other than GET RESPONSE drops a pending chained payload.
    if (apdu.ins != INS_GET_RESPONSE) {
        response_reset();
    }

    // ISO 7816 CLA: bit 4 = chaining. Reject secure messaging and channels >0;
    // only ATTEST has a class of its own.
    const bool attest = apdu.cla == CLA_YUBICO && apdu.ins == OPENPGP_INS_ATTEST;
    if ((apdu.cla & ~0x10) != 0x00 && !attest) {
        chain_reset();
        return apdu_sw(resp, SW_CLA_NOT_SUPPORTED);
    }

    // Command chaining (ISO 7816-4 §5.1.1): accumulate data while the CLA
    // chaining bit is set; dispatch once it clears. Any deviation in
    // INS/P1/P2 mid-chain is a protocol error and the chain is dropped. A
    // SELECT ends an open chain; chaining starts only once the application
    // is selected.
    const bool is_chain_block = (apdu.cla & 0x10) != 0;
    if (apdu.ins == INS_SELECT && g_chain_active) {
        chain_reset();
    }
    if (is_chain_block && !app_selected) {
        return apdu_sw(resp, SW_CONDITIONS_NOT_SATISFIED);
    }
    bool chained = false;
    if (is_chain_block || g_chain_active) {
        if (!g_chain_active) {
            g_chain_active = true;
            g_chain_ins = apdu.ins;
            g_chain_p1  = apdu.p1;
            g_chain_p2  = apdu.p2;
            g_chain_len = 0;
        } else if (apdu.ins != g_chain_ins ||
                   apdu.p1  != g_chain_p1  ||
                   apdu.p2  != g_chain_p2) {
            chain_reset();
            return apdu_sw(resp, SW_WRONG_DATA);
        }
        if (g_chain_len + apdu.lc > sizeof(g_chain_buffer)) {
            chain_reset();
            return apdu_sw(resp, SW_WRONG_LENGTH);
        }
        if (apdu.lc > 0 && apdu.data != nullptr) {
            memcpy(g_chain_buffer + g_chain_len, apdu.data, apdu.lc);
            g_chain_len += apdu.lc;
        }
        if (is_chain_block) {
            // Intermediate block: ACK and wait for more.
            return apdu_sw(resp, SW_OK);
        }
        // Final block: replace the parsed apdu's payload with the
        // accumulator so the per-command handlers see the full data.
        apdu.data = g_chain_buffer;
        apdu.lc   = static_cast<uint16_t>(g_chain_len);
        chained = true;
    }

    const int result_len = process_command(&apdu, resp, resp_max);
    if (chained) {
        chain_reset();
    }
    return result_len;
}

/**
 * \brief Applet deselect hook for the smartcard dispatcher.
 *
 * Invoked when another applet gets selected or the (virtual) card is power
 * cycled. Clears every piece of session state: selection, PIN verification,
 * command-chaining accumulator, and the GET RESPONSE buffer (which can still
 * hold PSO:DECIPHER plaintext). While the main task holds the state lock the
 * reset is left pending and runs before the next APDU.
 */
static void openpgp_deselect(void) {
    std::unique_lock<std::recursive_mutex> lock(s_lock, std::try_to_lock);
    if (!lock.owns_lock()) {
        s_reset_pending = true;
        return;
    }
    deselect_locked();
}

/**
 * \brief Returns the OpenPGP applet descriptor for scard_register_applet().
 *
 * The registered AID is the constant 6-byte OpenPGP RID, matching the
 * prefix check in cmd_select(); the full 16-byte AID is dynamic (serial
 * number from the MAC) and reported in DO 4F and DO 6E.
 */
const scard_applet_t *openpgp_applet(void) {
    static const uint8_t kOpenPgpRid[6] = {0xD2, 0x76, 0x00, 0x01, 0x24, 0x01};
    static const scard_applet_t applet = {
        .name = "openpgp",
        .aid = kOpenPgpRid,
        .aid_len = sizeof(kOpenPgpRid),
        .process_apdu = openpgp_process_apdu,
        .deselect = openpgp_deselect,
        .refused_while_locked = NULL,
        .feedback_service = FEEDBACK_SVC_GPG,
        .ins_get_response = 0,
    };
    return &applet;
}
