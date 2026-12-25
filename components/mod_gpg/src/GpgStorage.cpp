/**
 * \brief Encrypted persistent storage for OpenPGP secret material.
 *
 * Seals payloads with AES-256-GCM. The wrapping key is derived via HKDF over
 * the chip serial number with the slot index as salt; the AAD binds the record
 * to (slot_id, magic) and to the public part stored next to the sealed one.
 */

#include "mod_gpg/GpgStorage.h"
#include "cdc_hal/ISecureElement.h"
#include "cdc_core/Crypto.h"
#include "cdc_log.h"
#include "tropic_slot_map.h"
#include <mbedtls/hkdf.h>
#include <mbedtls/md.h>
#include <mbedtls/platform_util.h>
#include <esp_attr.h>
#include <string.h>

static const char* TAG = "GPGStorage";

using cdc::hal::ISecureElement;
using cdc::hal::SeResult;

/** \brief Slots the ECC range must hold. */
static constexpr uint16_t ECC_SLOTS = 4;

/** \brief Slots the R-Memory range must hold. */
static constexpr uint16_t RMEM_SLOTS = 3;

// ECC slot offsets within the mod_gpg range.
static constexpr uint8_t ECC_SIG_BANK0 = 0;
static constexpr uint8_t ECC_SIG_BANK1 = 1;
static constexpr uint8_t ECC_AUT_BANK0 = 2;
static constexpr uint8_t ECC_AUT_BANK1 = 3;

// R-Memory slot offsets within the mod_gpg range.
static constexpr uint16_t RMEM_DEC_BANK0 = 1;
static constexpr uint16_t RMEM_DEC_BANK1 = 0;
static constexpr uint16_t RMEM_AES = 2;

/** \brief Magic marker for encrypted DEC private key records. */
static constexpr uint8_t DEC_KEY_MAGIC[4] = {'E', 'C', 'D', 'H'};

/** \brief Magic marker for symmetric AES key records (DO 0xD5). */
static constexpr uint8_t AES_KEY_MAGIC[4] = {'A', 'E', 'S', '1'};

/** \brief Magic marker for encrypted RSA private-key records. */
static constexpr uint8_t RSA_KEY_MAGIC[4] = {'R', 'S', 'A', '1'};

/** \brief R-Memory header names of the record kinds. */
static constexpr char DEC_RECORD_NAME[] = "gpg_dec";
static constexpr char AES_RECORD_NAME[] = "gpg_aes";
static constexpr char RSA_RECORD_NAME[] = "gpg_rsa";

static constexpr size_t MAGIC_SIZE = 4;
static constexpr size_t NONCE_SIZE = 12;
static constexpr size_t TAG_SIZE = 16;
static constexpr size_t KEY_SIZE = 32;
static constexpr size_t SLOT_ID_SIZE = 2;
static constexpr size_t CHIP_ID_SIZE = 16;
static constexpr size_t PRIVKEY_SIZE = 32;
static constexpr size_t DEC_PUBKEY_SIZE = 65;
static constexpr size_t AES_MAX_KEY_SIZE = 32;
static constexpr size_t AES_RECORD_SECRET = 1 + AES_MAX_KEY_SIZE;
static constexpr size_t SEAL_OVERHEAD = MAGIC_SIZE + NONCE_SIZE + TAG_SIZE;
static constexpr size_t SEALED_RECORD_MAX = SEAL_OVERHEAD + AES_RECORD_SECRET + DEC_PUBKEY_SIZE;
static constexpr size_t AAD_MAX = SLOT_ID_SIZE + MAGIC_SIZE + DEC_PUBKEY_SIZE;

/** \brief Payload bytes one R-Memory slot holds behind the record header. */
static constexpr size_t SLOT_PAYLOAD_CAP = ISecureElement::RMEM_SLOT_SIZE - sizeof(ISecureElement::RMemHeader);

/** \brief HKDF info string for storage key derivation. */
static constexpr char HKDF_INFO[] = "GPG-STORAGE-V2";

static_assert(SEALED_RECORD_MAX <= SLOT_PAYLOAD_CAP, "sealed record exceeds one R-Memory slot");
static_assert(ECC_SLOT_MOD_GPG_END - ECC_SLOT_MOD_GPG_START + 1 >= ECC_SLOTS, "mod_gpg ECC range too small");
static_assert(RMEM_SLOT_MOD_GPG_END - RMEM_SLOT_MOD_GPG_START + 1 >= RMEM_SLOTS, "mod_gpg R-Memory range too small");

static struct {
    bool eccValid = false;
    bool rmemValid = false;
    uint16_t eccStart = 0;
    uint16_t rmemStart = 0;
    bool sigAlt = false;
    bool decAlt = false;
    bool autAlt = false;
    bool chipIdValid = false;
    uint8_t chipId[CHIP_ID_SIZE] = {};
} s_storage;

static ISecureElement* get_se() {
    return cdc::hal::getSecureElementInstance();
}

/** \brief An erase that found the slot empty counts as done. */
static bool erased(SeResult res) {
    return res == SeResult::OK || res == SeResult::SLOT_EMPTY;
}

/**
 * \brief Provides the chip serial number, read from the chip once.
 * \return `nullptr` while it cannot be read.
 */
static const uint8_t* chip_id(ISecureElement* se) {
    if (!s_storage.chipIdValid) {
        if (!se->getChipId(s_storage.chipId, CHIP_ID_SIZE)) {
            LOG_E(TAG, "Chip serial number not readable");
            return nullptr;
        }
        s_storage.chipIdValid = true;
    }
    return s_storage.chipId;
}

/**
 * \brief Derives the 32-byte storage key for a slot.
 * \param slot_id Absolute R-Memory slot identifier (HKDF salt).
 * \param key_out 32-byte output buffer.
 * \return `true` on success.
 */
static bool derive_storage_key(ISecureElement* se, uint16_t slot_id, uint8_t* key_out) {
    const uint8_t* ikm = chip_id(se);
    const mbedtls_md_info_t* md = mbedtls_md_info_from_type(MBEDTLS_MD_SHA256);
    if (!ikm || !md) return false;
    const uint8_t salt[SLOT_ID_SIZE] = {static_cast<uint8_t>(slot_id >> 8),
                                        static_cast<uint8_t>(slot_id & 0xFF)};
    return mbedtls_hkdf(md, salt, sizeof(salt), ikm, CHIP_ID_SIZE,
                        reinterpret_cast<const uint8_t*>(HKDF_INFO), strlen(HKDF_INFO),
                        key_out, KEY_SIZE) == 0;
}

/**
 * \brief Builds the AAD: slot_id (BE) || magic || public part.
 * \return AAD length.
 */
static size_t build_aad(uint16_t slot_id, const uint8_t* magic,
                        const uint8_t* pub, size_t pub_len, uint8_t* aad_out) {
    aad_out[0] = static_cast<uint8_t>(slot_id >> 8);
    aad_out[1] = static_cast<uint8_t>(slot_id & 0xFF);
    memcpy(aad_out + SLOT_ID_SIZE, magic, MAGIC_SIZE);
    if (pub_len > 0) memcpy(aad_out + SLOT_ID_SIZE + MAGIC_SIZE, pub, pub_len);
    return SLOT_ID_SIZE + MAGIC_SIZE + pub_len;
}

/**
 * \brief Seals `secret` for `slot_id` into `out` as magic || nonce || ct || tag.
 * \param out Output, SEAL_OVERHEAD + secret_len bytes.
 */
static bool seal(ISecureElement* se, uint16_t slot_id, const uint8_t* magic,
                 const uint8_t* secret, size_t secret_len,
                 const uint8_t* pub, size_t pub_len, uint8_t* out) {
    uint8_t key[KEY_SIZE];
    uint8_t* nonce = out + MAGIC_SIZE;
    uint8_t* ct = nonce + NONCE_SIZE;
    memcpy(out, magic, MAGIC_SIZE);
    if (!derive_storage_key(se, slot_id, key)) {
        mbedtls_platform_zeroize(key, sizeof(key));
        return false;
    }
    if (!se->getRandomStrict(nonce, NONCE_SIZE)) {
        mbedtls_platform_zeroize(key, sizeof(key));
        LOG_E(TAG, "Cannot get hardware entropy for nonce on slot %u", slot_id);
        return false;
    }
    uint8_t aad[AAD_MAX];
    const size_t aad_len = build_aad(slot_id, magic, pub, pub_len, aad);
    const bool ok = cdc::core::aesGcm256Seal(key, nonce, NONCE_SIZE, aad, aad_len,
                                             secret, secret_len, ct, ct + secret_len);
    mbedtls_platform_zeroize(key, sizeof(key));
    return ok;
}

/**
 * \brief Opens a record built by seal().
 * \param in magic || nonce || ct || tag, SEAL_OVERHEAD + secret_len bytes.
 */
static bool unseal(ISecureElement* se, uint16_t slot_id, const uint8_t* magic,
                   const uint8_t* in, size_t secret_len,
                   const uint8_t* pub, size_t pub_len, uint8_t* secret_out) {
    if (memcmp(in, magic, MAGIC_SIZE) != 0) return false;
    uint8_t key[KEY_SIZE];
    if (!derive_storage_key(se, slot_id, key)) {
        mbedtls_platform_zeroize(key, sizeof(key));
        return false;
    }
    const uint8_t* nonce = in + MAGIC_SIZE;
    const uint8_t* ct = nonce + NONCE_SIZE;
    uint8_t aad[AAD_MAX];
    const size_t aad_len = build_aad(slot_id, magic, pub, pub_len, aad);
    const bool ok = cdc::core::aesGcm256Open(key, nonce, NONCE_SIZE, aad, aad_len,
                                             ct, secret_len, ct + secret_len, secret_out);
    mbedtls_platform_zeroize(key, sizeof(key));
    if (!ok) mbedtls_platform_zeroize(secret_out, secret_len);
    return ok;
}

/**
 * \brief Writes a single-slot record: magic || nonce || ct || tag || pub.
 */
static bool write_sealed_record(uint16_t slot_id, const uint8_t* magic, const char* name,
                                const uint8_t* secret, size_t secret_len,
                                const uint8_t* pub, size_t pub_len) {
    auto* se = get_se();
    if (!se) return false;
    uint8_t record[SEALED_RECORD_MAX];
    const size_t sealed_len = SEAL_OVERHEAD + secret_len;
    bool ok = seal(se, slot_id, magic, secret, secret_len, pub, pub_len, record);
    if (ok) {
        if (pub_len > 0) memcpy(record + sealed_len, pub, pub_len);
        const SeResult res = se->rmemWriteWithHeader(slot_id, MODULE_ID_MOD_GPG, name, 0, record,
                                                     static_cast<uint16_t>(sealed_len + pub_len));
        ok = res == SeResult::OK;
        if (!ok) LOG_E(TAG, "R-Mem slot %u not written (%d)", slot_id, static_cast<int>(res));
    }
    mbedtls_platform_zeroize(record, sizeof(record));
    return ok;
}

/**
 * \brief Reads a single-slot record of `secret_len` sealed and `pub_len`
 *        clear bytes into `record` and checks its owner and magic.
 */
static bool read_sealed_record(ISecureElement* se, uint16_t slot_id, const uint8_t* magic,
                               size_t secret_len, size_t pub_len, uint8_t* record) {
    ISecureElement::RMemHeader header = {};
    uint16_t len = 0;
    const size_t expected = SEAL_OVERHEAD + secret_len + pub_len;
    return se->rmemReadWithHeader(slot_id, &header, record, SEALED_RECORD_MAX, &len) == SeResult::OK &&
           header.moduleId == MODULE_ID_MOD_GPG && len == expected &&
           memcmp(record, magic, MAGIC_SIZE) == 0;
}

/**
 * \brief Reads and unseals a single-slot record.
 * \param secret_out Receives the secret, or `nullptr` to read the public part only.
 * \param pub_out Receives the public part, may be `nullptr`.
 */
static bool load_sealed_record(uint16_t slot_id, const uint8_t* magic,
                               uint8_t* secret_out, size_t secret_len,
                               uint8_t* pub_out, size_t pub_len) {
    auto* se = get_se();
    if (!se) return false;
    uint8_t record[SEALED_RECORD_MAX];
    bool ok = read_sealed_record(se, slot_id, magic, secret_len, pub_len, record);
    const uint8_t* pub = record + SEAL_OVERHEAD + secret_len;
    if (ok && secret_out) {
        ok = unseal(se, slot_id, magic, record, secret_len, pub, pub_len, secret_out);
    }
    if (ok && pub_out) memcpy(pub_out, pub, pub_len);
    mbedtls_platform_zeroize(record, sizeof(record));
    return ok;
}

/** \brief Returns `true` if the slot holds a record of this kind. */
static bool has_sealed_record(uint16_t slot_id, const uint8_t* magic, size_t secret_len, size_t pub_len) {
    auto* se = get_se();
    if (!se) return false;
    uint8_t record[SEALED_RECORD_MAX];
    const bool ok = read_sealed_record(se, slot_id, magic, secret_len, pub_len, record);
    mbedtls_platform_zeroize(record, sizeof(record));
    return ok;
}

/** \brief Erases one R-Memory slot; an empty slot counts as erased. */
static bool erase_slot(uint16_t slot_id) {
    auto* se = get_se();
    return se && erased(se->rmemErase(slot_id));
}

/**
 * \brief Resolves an R-Memory offset of the mod_gpg range.
 * \return `false` while the range is not valid.
 */
static bool rmem_slot(uint16_t offset, uint16_t* slot_out) {
    if (!s_storage.rmemValid || offset >= RMEM_SLOTS) return false;
    *slot_out = static_cast<uint16_t>(s_storage.rmemStart + offset);
    return true;
}

/** \brief R-Memory slot of the active or the spare DEC record. */
static bool dec_slot(bool spare, uint16_t* slot_out) {
    const bool alt = s_storage.decAlt != spare;
    return rmem_slot(alt ? RMEM_DEC_BANK1 : RMEM_DEC_BANK0, slot_out);
}

/** \brief ECC slot at an offset of the mod_gpg range. */
static uint8_t ecc_slot(uint8_t offset) {
    if (!s_storage.eccValid) return GPG_STORAGE_NO_SLOT;
    return static_cast<uint8_t>(s_storage.eccStart + offset);
}

void gpg_storage_set_slot_range(uint16_t eccStart, uint16_t eccEnd) {
    s_storage.eccValid = eccStart > 0 && eccStart <= eccEnd &&
                         eccEnd < ISecureElement::ECC_SLOT_COUNT &&
                         eccEnd - eccStart + 1 >= ECC_SLOTS;
    s_storage.eccStart = s_storage.eccValid ? eccStart : 0;
}

void gpg_storage_set_rmem_range(uint16_t rmemStart, uint16_t rmemEnd) {
    s_storage.rmemValid = rmemStart > 0 && rmemStart <= rmemEnd &&
                          rmemEnd < ISecureElement::RMEM_SLOT_COUNT &&
                          rmemEnd - rmemStart + 1 >= RMEM_SLOTS;
    s_storage.rmemStart = s_storage.rmemValid ? rmemStart : 0;
}

bool gpg_storage_ready(void) { return s_storage.eccValid && s_storage.rmemValid; }

void gpg_storage_select_banks(bool sig_alt, bool dec_alt, bool aut_alt) {
    s_storage.sigAlt = sig_alt;
    s_storage.decAlt = dec_alt;
    s_storage.autAlt = aut_alt;
}

uint8_t gpg_storage_sig_slot(void) {
    return ecc_slot(s_storage.sigAlt ? ECC_SIG_BANK1 : ECC_SIG_BANK0);
}

uint8_t gpg_storage_sig_spare_slot(void) {
    return ecc_slot(s_storage.sigAlt ? ECC_SIG_BANK0 : ECC_SIG_BANK1);
}

uint8_t gpg_storage_aut_slot(void) {
    return ecc_slot(s_storage.autAlt ? ECC_AUT_BANK1 : ECC_AUT_BANK0);
}

uint8_t gpg_storage_aut_spare_slot(void) {
    return ecc_slot(s_storage.autAlt ? ECC_AUT_BANK0 : ECC_AUT_BANK1);
}

bool gpg_storage_save_dec_key(bool spare, const uint8_t* privkey, const uint8_t* pubkey65) {
    uint16_t slot = 0;
    if (!privkey || !pubkey65 || !dec_slot(spare, &slot)) return false;
    const bool ok = write_sealed_record(slot, DEC_KEY_MAGIC, DEC_RECORD_NAME,
                                        privkey, PRIVKEY_SIZE, pubkey65, DEC_PUBKEY_SIZE);
    if (ok) LOG_I(TAG, "Saved DEC key (slot %u)", slot);
    return ok;
}

bool gpg_storage_load_dec_privkey(uint8_t* privkey_out) {
    uint16_t slot = 0;
    return privkey_out && dec_slot(false, &slot) &&
           load_sealed_record(slot, DEC_KEY_MAGIC, privkey_out, PRIVKEY_SIZE, nullptr, DEC_PUBKEY_SIZE);
}

bool gpg_storage_load_dec_pubkey(uint8_t* pubkey65_out) {
    uint16_t slot = 0;
    return pubkey65_out && dec_slot(false, &slot) &&
           load_sealed_record(slot, DEC_KEY_MAGIC, nullptr, PRIVKEY_SIZE, pubkey65_out, DEC_PUBKEY_SIZE);
}

bool gpg_storage_has_dec_privkey(void) {
    uint16_t slot = 0;
    return dec_slot(false, &slot) && has_sealed_record(slot, DEC_KEY_MAGIC, PRIVKEY_SIZE, DEC_PUBKEY_SIZE);
}

bool gpg_storage_check_spare_dec_key(void) {
    uint16_t slot = 0;
    uint8_t privkey[PRIVKEY_SIZE];
    const bool ok = dec_slot(true, &slot) &&
                    load_sealed_record(slot, DEC_KEY_MAGIC, privkey, PRIVKEY_SIZE, nullptr, DEC_PUBKEY_SIZE);
    mbedtls_platform_zeroize(privkey, sizeof(privkey));
    return ok;
}

bool gpg_storage_delete_dec_key(bool spare) {
    uint16_t slot = 0;
    return dec_slot(spare, &slot) && erase_slot(slot);
}

bool gpg_storage_save_aes_key(const uint8_t* key, size_t key_len) {
    uint16_t slot = 0;
    if (!key || (key_len != 16 && key_len != 32) || !rmem_slot(RMEM_AES, &slot)) return false;
    uint8_t secret[AES_RECORD_SECRET] = {};
    secret[0] = static_cast<uint8_t>(key_len);
    memcpy(secret + 1, key, key_len);
    const bool ok = write_sealed_record(slot, AES_KEY_MAGIC, AES_RECORD_NAME,
                                        secret, sizeof(secret), nullptr, 0);
    mbedtls_platform_zeroize(secret, sizeof(secret));
    if (ok) LOG_I(TAG, "Saved AES key (slot %u)", slot);
    return ok;
}

bool gpg_storage_load_aes_key(uint8_t* key_out, size_t* key_len_out) {
    uint16_t slot = 0;
    if (!key_out || !key_len_out || !rmem_slot(RMEM_AES, &slot)) return false;
    uint8_t secret[AES_RECORD_SECRET];
    bool ok = load_sealed_record(slot, AES_KEY_MAGIC, secret, sizeof(secret), nullptr, 0);
    const size_t len = secret[0];
    ok = ok && (len == 16 || len == 32);
    if (ok) {
        memcpy(key_out, secret + 1, len);
        *key_len_out = len;
    }
    mbedtls_platform_zeroize(secret, sizeof(secret));
    return ok;
}

bool gpg_storage_has_aes_key(void) {
    uint16_t slot = 0;
    return rmem_slot(RMEM_AES, &slot) && has_sealed_record(slot, AES_KEY_MAGIC, AES_RECORD_SECRET, 0);
}

bool gpg_storage_delete_aes_key(void) {
    uint16_t slot = 0;
    return rmem_slot(RMEM_AES, &slot) && erase_slot(slot);
}

/** \brief R-Memory slots of one RSA record bank. */
static constexpr uint16_t RSA_SLOTS_PER_BANK = 2;
static constexpr uint16_t RSA_BANKS = 2;
static constexpr uint8_t  RSA_ROLE_COUNT = 3;
static constexpr uint16_t RSA_SLOTS = RSA_ROLE_COUNT * RSA_BANKS * RSA_SLOTS_PER_BANK;
static constexpr size_t   RSA_REC_HEADER = 2;  // u16 LE record-body length prefix
static constexpr size_t   RSA_RECORD_MAX = RSA_REC_HEADER + SEAL_OVERHEAD + GPG_RSA_BLOB_MAX;

static_assert(RSA_RECORD_MAX <= RSA_SLOTS_PER_BANK * SLOT_PAYLOAD_CAP, "RSA record exceeds two slots");
static_assert(RMEM_SLOT_MOD_GPG_RSA_END - RMEM_SLOT_MOD_GPG_RSA_START + 1 >= RSA_SLOTS,
              "mod_gpg_rsa range too small");

static uint16_t s_rsa_rmem_start = 0;

// Record and blob scratch of the RSA save, load and check paths; the OpenPGP
// state lock serializes them.
EXT_RAM_BSS_ATTR static uint8_t s_rsa_record[RSA_RECORD_MAX];
EXT_RAM_BSS_ATTR static uint8_t s_rsa_check_blob[GPG_RSA_BLOB_MAX];

void gpg_storage_set_rsa_slot_range(uint16_t start, uint16_t end) {
    const bool valid = start > 0 && start <= end &&
                       end < ISecureElement::RMEM_SLOT_COUNT && end - start + 1 >= RSA_SLOTS;
    s_rsa_rmem_start = valid ? start : 0;
}

/** \brief Active bank of a key role (gpg_storage_select_banks()). */
static bool role_alt(uint8_t role) {
    return role == 0 ? s_storage.sigAlt : role == 1 ? s_storage.decAlt : s_storage.autAlt;
}

/**
 * \brief Resolves the two consecutive R-Memory slots of the active or the
 *        spare RSA bank of a key role.
 * \param role 0 = SIG, 1 = DEC, 2 = AUT.
 * \param spare The spare bank instead of the active one.
 * \param slot0 First slot output.
 * \param slot1 Second slot output (RSA-3072 and RSA-4096 spill into it).
 * \return `false` while the range is not valid.
 */
static bool rsa_bank_slots(uint8_t role, bool spare, uint16_t* slot0, uint16_t* slot1) {
    if (role >= RSA_ROLE_COUNT || s_rsa_rmem_start == 0) return false;
    const uint16_t bank = (role_alt(role) != spare) ? 1 : 0;
    const uint16_t base = static_cast<uint16_t>(s_rsa_rmem_start +
                                                 (role * RSA_BANKS + bank) * RSA_SLOTS_PER_BANK);
    *slot0 = base;
    *slot1 = static_cast<uint16_t>(base + 1);
    return true;
}

/** \brief Writes one part of an RSA record. */
static bool write_rsa_part(ISecureElement* se, uint16_t slot, const uint8_t* part, size_t len) {
    const SeResult res = se->rmemWriteWithHeader(slot, MODULE_ID_MOD_GPG_RSA, RSA_RECORD_NAME, 0,
                                                 part, static_cast<uint16_t>(len));
    if (res != SeResult::OK) LOG_E(TAG, "RSA record slot %u not written (%d)", slot, static_cast<int>(res));
    return res == SeResult::OK;
}

/** \brief Reads one part of an RSA record into `out`. */
static bool read_rsa_part(ISecureElement* se, uint16_t slot, uint8_t* out, size_t cap, size_t* len_out) {
    ISecureElement::RMemHeader header = {};
    uint16_t len = 0;
    if (se->rmemReadWithHeader(slot, &header, out, static_cast<uint16_t>(cap), &len) != SeResult::OK ||
        header.moduleId != MODULE_ID_MOD_GPG_RSA) {
        return false;
    }
    *len_out = len;
    return true;
}

bool gpg_storage_save_rsa_key(uint8_t role, const uint8_t* blob, size_t blob_len) {
    if (!blob || blob_len == 0 || blob_len > GPG_RSA_BLOB_MAX) return false;
    uint16_t slot0 = 0, slot1 = 0;
    if (!rsa_bank_slots(role, true, &slot0, &slot1)) return false;
    auto* se = get_se();
    if (!se) return false;

    const size_t rec_body = SEAL_OVERHEAD + blob_len;
    const size_t total = RSA_REC_HEADER + rec_body;
    s_rsa_record[0] = static_cast<uint8_t>(rec_body & 0xFF);
    s_rsa_record[1] = static_cast<uint8_t>((rec_body >> 8) & 0xFF);
    bool ok = seal(se, slot0, RSA_KEY_MAGIC, blob, blob_len, nullptr, 0, s_rsa_record + RSA_REC_HEADER);
    const size_t head = (total > SLOT_PAYLOAD_CAP) ? SLOT_PAYLOAD_CAP : total;
    if (ok && total > head) {
        ok = write_rsa_part(se, slot1, s_rsa_record + head, total - head);
    }
    ok = ok && write_rsa_part(se, slot0, s_rsa_record, head);
    mbedtls_platform_zeroize(s_rsa_record, sizeof(s_rsa_record));
    if (!ok) return false;
    LOG_I(TAG, "Saved RSA key (role %u, %zu bytes, slots %u/%u)", role, blob_len, slot0, slot1);
    return true;
}

/** \brief Reads and unseals the RSA record of the active or the spare bank. */
static bool load_rsa_bank(uint8_t role, bool spare, uint8_t* blob_out, size_t blob_cap,
                          size_t* blob_len_out) {
    if (!blob_out || !blob_len_out) return false;
    uint16_t slot0 = 0, slot1 = 0;
    if (!rsa_bank_slots(role, spare, &slot0, &slot1)) return false;
    auto* se = get_se();
    if (!se) return false;

    size_t have = 0;
    bool ok = read_rsa_part(se, slot0, s_rsa_record, SLOT_PAYLOAD_CAP, &have) &&
              have >= RSA_REC_HEADER + SEAL_OVERHEAD;
    const size_t rec_body = ok ? (static_cast<size_t>(s_rsa_record[0]) |
                                  (static_cast<size_t>(s_rsa_record[1]) << 8))
                               : 0;
    const size_t total = RSA_REC_HEADER + rec_body;
    ok = ok && rec_body > SEAL_OVERHEAD && total <= sizeof(s_rsa_record);
    if (ok && total > have) {
        size_t tail = 0;
        ok = have == SLOT_PAYLOAD_CAP &&
             read_rsa_part(se, slot1, s_rsa_record + have, sizeof(s_rsa_record) - have, &tail) &&
             have + tail == total;
    } else if (ok) {
        ok = have == total;
    }
    const size_t blob_len = rec_body - SEAL_OVERHEAD;
    ok = ok && blob_len <= GPG_RSA_BLOB_MAX && blob_len <= blob_cap &&
         unseal(se, slot0, RSA_KEY_MAGIC, s_rsa_record + RSA_REC_HEADER, blob_len, nullptr, 0, blob_out);
    mbedtls_platform_zeroize(s_rsa_record, sizeof(s_rsa_record));
    if (ok) *blob_len_out = blob_len;
    return ok;
}

bool gpg_storage_load_rsa_key(uint8_t role, uint8_t* blob_out, size_t blob_cap,
                              size_t* blob_len_out) {
    return load_rsa_bank(role, false, blob_out, blob_cap, blob_len_out);
}

bool gpg_storage_check_spare_rsa_key(uint8_t role) {
    size_t len = 0;
    const bool ok = load_rsa_bank(role, true, s_rsa_check_blob, sizeof(s_rsa_check_blob), &len);
    mbedtls_platform_zeroize(s_rsa_check_blob, sizeof(s_rsa_check_blob));
    return ok;
}

bool gpg_storage_has_rsa_key(uint8_t role) {
    uint16_t slot0 = 0, slot1 = 0;
    if (!rsa_bank_slots(role, false, &slot0, &slot1)) return false;
    auto* se = get_se();
    if (!se) return false;
    size_t len = 0;
    const bool present = read_rsa_part(se, slot0, s_rsa_record, SLOT_PAYLOAD_CAP, &len) &&
                         len >= RSA_REC_HEADER + MAGIC_SIZE &&
                         memcmp(s_rsa_record + RSA_REC_HEADER, RSA_KEY_MAGIC, MAGIC_SIZE) == 0;
    mbedtls_platform_zeroize(s_rsa_record, sizeof(s_rsa_record));
    return present;
}

bool gpg_storage_any_key(void) {
    auto* se = get_se();
    if (!se || !gpg_storage_ready()) return true;
    for (uint8_t i = 0; i < ECC_SLOTS; ++i) {
        if (se->eccSlotUsed(ecc_slot(i))) return true;
    }
    const auto occupied = [&](uint16_t slot) {
        return se->rmemRead(slot, s_rsa_record, sizeof(s_rsa_record), nullptr) != SeResult::SLOT_EMPTY;
    };
    bool found = false;
    for (uint16_t i = 0; i < RMEM_SLOTS && !found; ++i) {
        found = occupied(static_cast<uint16_t>(s_storage.rmemStart + i));
    }
    for (uint16_t i = 0; s_rsa_rmem_start != 0 && i < RSA_SLOTS && !found; ++i) {
        found = occupied(static_cast<uint16_t>(s_rsa_rmem_start + i));
    }
    mbedtls_platform_zeroize(s_rsa_record, sizeof(s_rsa_record));
    return found;
}

bool gpg_storage_delete_rsa_key(uint8_t role, bool spare) {
    uint16_t slot0 = 0, slot1 = 0;
    if (!rsa_bank_slots(role, spare, &slot0, &slot1)) return false;
    const bool a = erase_slot(slot0);
    const bool b = erase_slot(slot1);
    return a && b;
}
