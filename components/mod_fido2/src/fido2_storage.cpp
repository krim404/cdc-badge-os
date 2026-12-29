/**
 * \file
 * \brief FIDO2 storage layer using secure-element ECC slots, R-Memory, and NVS counters.
 */

#include "mod_fido2/fido2_storage.h"
#include "fido2_storage_internal.h"
#include "mod_fido2/fido2_common.h"
#include "mod_fido2/LargeBlobStore.h"
#include "cdc_core/NvsSpace.h"
#include "cdc_core/Raii.h"
#include "cdc_hal/ISecureElement.h"
#include "cdc_log.h"
#include "esp_attr.h"
#include "esp_random.h"
#include <mbedtls/platform_util.h>
#include <nvs_flash.h>
#include <nvs.h>
#include <string.h>
#include <algorithm>
#include <atomic>
#include <initializer_list>
#include <mutex>

using cdc::core::NvsScope;

static const char* TAG = "FIDO2";

/** \brief Persistent storage layout definitions. */

#define FIDO2_RMEM_MAGIC        "FID2"
#define FIDO2_RMEM_MAGIC_LEN    4
#define NVS_NAMESPACE           "fido2"
#define NVS_KEY_LARGEBLOB       "lblob"
#define NVS_KEY_ALWAYS_UV       "always_uv"
#define NVS_KEY_ENTERPRISE      "ent_att"
#define NVS_KEY_MIN_PIN_RPS     "minpin_rps"

/** \brief Bytes of user_name in a record, the NUL included in the short form. */
#define STORED_NAME_LEN         32
/** \brief Longest name and displayName in the long form of a record. */
#define USER_TEXT_MAX           (FIDO2_USER_NAME_MAX_LEN - 1)

#ifdef __DOXYGEN__
namespace cdc::mod_fido2 {
#endif

/**
 * \brief Credential record, the payload of an R-Memory header record.
 *
 * Short form, up to text_more: user_name is NUL-terminated, there is no
 * displayName and the two length fields are not used. A credential without
 * displayName whose name fits is always written in the short form.
 *
 * Long form, the whole structure: the name and the displayName follow each
 * other without NUL in user_name, text_more and text_end (names_get()).
 */
#pragma pack(push, 1)
typedef struct {
    uint8_t magic[FIDO2_RMEM_MAGIC_LEN];    // "FID2"
    uint8_t rp_id_hash[32];                 // SHA-256 of RP ID
    char rp_id[FIDO2_RP_ID_MAX_LEN];        // RP ID string (for display)
    uint8_t user_id[FIDO2_USER_ID_MAX_LEN]; // User handle
    uint8_t user_id_len;                    // Length of user ID
    char user_name[STORED_NAME_LEN];        // user.name, long form: text bytes 0 to 31
    uint32_t sign_count;                    // Per-credential counter
    uint8_t cred_id_nonce[16];              // Random nonce for credential ID
    uint8_t flags;                          // Flags (resident, cred_protect, etc.)
    uint8_t cred_protect;                   // Credential protection level
    uint8_t curve;                          // CDC_CURVE_P256 or CDC_CURVE_ED25519
    uint8_t name_len;                       // Long form: length of user.name
    uint8_t display_name_len;               // Long form: length of user.displayName
    char text_end[2];                       // Long form: text bytes 126 and 127
    uint8_t reserved[3];                    // Zero
    uint8_t large_blob_key[FIDO2_LARGE_BLOB_KEY_LEN]; // Random largeBlobKey (CTAP 2.1 12.3)
    uint8_t cred_random_uv[FIDO2_CRED_RANDOM_LEN];    // hmac-secret CredRandomWithUV (CTAP 2.1 12.5)
    uint8_t cred_random_no_uv[FIDO2_CRED_RANDOM_LEN]; // hmac-secret CredRandomWithoutUV
    char text_more[94];                     // Long form: text bytes 32 to 125
} fido2_stored_cred_t;
#pragma pack(pop)

#ifdef __DOXYGEN__
} // namespace cdc::mod_fido2
#endif

#define FIDO2_STORED_SIZE sizeof(fido2_stored_cred_t)
#define FIDO2_STORED_SIZE_SHORT offsetof(fido2_stored_cred_t, text_more)
static_assert(FIDO2_STORED_SIZE_SHORT == 323, "the short form is a fixed record layout");
static_assert(STORED_NAME_LEN + sizeof(fido2_stored_cred_t::text_more) + sizeof(fido2_stored_cred_t::text_end) ==
                  2 * USER_TEXT_MAX,
              "the long form holds the longest name and displayName");
static_assert(FIDO2_STORED_SIZE + sizeof(cdc::hal::ISecureElement::RMemHeader) <=
                  cdc::hal::ISecureElement::RMEM_SLOT_SIZE,
              "a credential record fits the smallest R-Memory slot");

/** \brief Copy of a credential record; zeroized when it goes out of scope, it holds the credential secrets. */
struct StoredCred : fido2_stored_cred_t {
    StoredCred() : fido2_stored_cred_t() {}
    ~StoredCred() { mbedtls_platform_zeroize(static_cast<fido2_stored_cred_t *>(this), FIDO2_STORED_SIZE); }
};

/** \brief Name and displayName of a credential, NUL-terminated. */
struct CredentialNames {
    char name[FIDO2_USER_NAME_MAX_LEN];
    char display_name[FIDO2_USER_NAME_MAX_LEN];
};

/** \brief Reads the names of a record of either form. */
static void names_get(const fido2_stored_cred_t &stored, CredentialNames *names) {
    memset(names, 0, sizeof(*names));
    if (stored.name_len == 0 && stored.display_name_len == 0) {
        memcpy(names->name, stored.user_name, STORED_NAME_LEN);
        return;
    }
    char text[2 * USER_TEXT_MAX];
    memcpy(text, stored.user_name, STORED_NAME_LEN);
    memcpy(text + STORED_NAME_LEN, stored.text_more, sizeof(stored.text_more));
    memcpy(text + STORED_NAME_LEN + sizeof(stored.text_more), stored.text_end, sizeof(stored.text_end));
    memcpy(names->name, text, stored.name_len);
    memcpy(names->display_name, text + stored.name_len, stored.display_name_len);
}

/** \brief Writes the names into a record, at most USER_TEXT_MAX bytes each, and selects its form. */
static void names_set(fido2_stored_cred_t *stored, const char *name, const char *display_name) {
    const size_t name_len = strnlen(name, USER_TEXT_MAX);
    const size_t display_len = strnlen(display_name, USER_TEXT_MAX);
    const bool long_form = display_len > 0 || name_len >= STORED_NAME_LEN;
    char text[2 * USER_TEXT_MAX] = {};
    memcpy(text, name, name_len);
    memcpy(text + name_len, display_name, display_len);
    memcpy(stored->user_name, text, STORED_NAME_LEN);
    memcpy(stored->text_more, text + STORED_NAME_LEN, sizeof(stored->text_more));
    memcpy(stored->text_end, text + STORED_NAME_LEN + sizeof(stored->text_more), sizeof(stored->text_end));
    stored->name_len = long_form ? static_cast<uint8_t>(name_len) : 0;
    stored->display_name_len = static_cast<uint8_t>(display_len);
}

/** \brief Stored-credential flag bits. */
#define FIDO2_FLAG_RESIDENT     0x01
/** \brief Name in the R-Memory record header. */
#define FIDO2_RMEM_RECORD_NAME  "fido2_cred"
/** \brief Highest credProtect level (userVerificationRequired). */
#define FIDO2_CRED_PROTECT_MAX  3

/** \brief Serialises every public function: the fido2 task and the main task share the cache. */
static std::recursive_mutex s_lock;
using StorageLock = std::lock_guard<std::recursive_mutex>;

/** \brief Runtime storage/cache state. */

EXT_RAM_BSS_ATTR static struct {
    // Cached credential info
    struct {
        bool valid;
        uint8_t rp_id_hash[32];
        char rp_id[FIDO2_RP_ID_MAX_LEN];
        CredentialNames names;
        uint8_t user_id[FIDO2_USER_ID_MAX_LEN];  // User handle for replacement detection
        uint8_t user_id_len;
        uint32_t sign_count;
        bool resident;
        uint8_t cred_protect;
        uint8_t curve;  // CDC_CURVE_P256 or CDC_CURVE_ED25519
        bool blocked;   // slot holds data that is no usable credential, never allocated
    } creds[FIDO2_MAX_CREDENTIALS];
} g_storage = {};

/** \brief Counts changes of the set of stored credentials. */
static std::atomic<uint32_t> s_generation{0};

static bool s_range_set = false;
static uint8_t s_ecc_start = 0;
static uint8_t s_ecc_end = 0;
static uint16_t s_rmem_start = 0;
static uint16_t s_rmem_end = 0;
static uint8_t s_module_id = 0;

/**
 * \brief Configures FIDO2 storage slot ranges.
 * \param ecc_start First ECC slot.
 * \param ecc_end Last ECC slot.
 * \param rmem_start First RMEM slot.
 * \param rmem_end Last RMEM slot.
 * \param module_id Module id written into every R-Memory record header.
 */
void fido2_storage_set_slot_range(uint8_t ecc_start, uint8_t ecc_end,
                                  uint16_t rmem_start, uint16_t rmem_end, uint8_t module_id) {
    StorageLock lock(s_lock);
    s_range_set = true;
    s_module_id = module_id;
    s_ecc_start = ecc_start;
    s_ecc_end = ecc_end;
    s_rmem_start = rmem_start;
    s_rmem_end = rmem_end;
}

/**
 * \brief Returns configured ECC start slot.
 * \return ECC start slot index.
 */
uint8_t fido2_storage_ecc_start(void) { return s_ecc_start; }

/**
 * \brief Returns configured ECC end slot.
 * \return ECC end slot index.
 */
uint8_t fido2_storage_ecc_end(void) { return s_ecc_end; }

/**
 * \brief Returns configured RMEM start slot.
 * \return RMEM start slot index.
 */
uint16_t fido2_storage_rmem_start(void) { return s_rmem_start; }

/**
 * \brief Returns configured RMEM end slot.
 * \return RMEM end slot index.
 */
uint16_t fido2_storage_rmem_end(void) { return s_rmem_end; }

/**
 * \brief Validates slot-range configuration.
 * \return `true` once a range was set, both ranges are monotonic and the ECC
 *         range fits the credential cache.
 */
static bool slot_range_valid(void) {
    return s_range_set && s_ecc_end >= s_ecc_start && s_rmem_end >= s_rmem_start &&
           s_ecc_end - s_ecc_start < FIDO2_MAX_CREDENTIALS;
}

/**
 * \brief Returns number of configured logical ECC slots.
 * \return ECC slot count.
 */
static uint16_t ecc_count(void) {
    if (!slot_range_valid()) return 0;
    return static_cast<uint16_t>(s_ecc_end - s_ecc_start + 1);
}

/**
 * \brief Returns number of configured logical RMEM slots.
 * \return RMEM slot count.
 */
static uint16_t rmem_count(void) {
    if (!slot_range_valid()) return 0;
    return static_cast<uint16_t>(s_rmem_end - s_rmem_start + 1);
}

/**
 * \brief Checks whether logical slot index is within range.
 * \param slot Logical slot index.
 * \return `true` if valid.
 */
static bool slot_logical_valid(uint8_t slot) {
    uint16_t count = ecc_count();
    return count > 0 && slot < count;
}

/**
 * \brief Maps logical slot to physical ECC slot.
 * \param slot Logical slot index.
 * \return Physical ECC slot.
 */
static uint8_t ecc_slot_for_logical(uint8_t slot) {
    return static_cast<uint8_t>(s_ecc_start + slot);
}

/**
 * \brief Maps logical slot to physical RMEM slot.
 * \param slot Logical slot index.
 * \return Physical RMEM slot.
 */
static uint16_t rmem_slot_for_logical(uint8_t slot) {
    if (!slot_range_valid()) return 0;
    uint16_t offset = static_cast<uint16_t>(slot);
    return static_cast<uint16_t>(s_rmem_start + offset);
}

/** \brief Internal helper functions for slot and cache management. */

/** \brief What the chip holds in the record slot of a credential. */
enum class RecordRead : uint8_t {
    OK,          ///< a valid credential record
    EMPTY,       ///< the chip reports the slot empty
    CORRUPT,     ///< the slot holds data that is no valid credential record
    UNREADABLE,  ///< the chip did not answer the read
};

/**
 * \brief Whether an R-Memory slot holds data, read with a one-byte buffer.
 * \return `true` when the chip returns data or reports it longer than the buffer.
 */
static bool rmem_holds_data(cdc::hal::ISecureElement* se, uint16_t rmem_slot) {
    uint8_t probe = 0;
    uint16_t len = 0;
    const auto res = se->rmemRead(rmem_slot, &probe, sizeof(probe), &len);
    return res == cdc::hal::SeResult::OK || res == cdc::hal::SeResult::INVALID_PARAM;
}

/**
 * \brief Reads a stored credential record from R-Memory and validates it.
 *
 * A record must carry this module's header, the exact payload size of one of
 * the two forms, the magic and in-range lengths and values. A slot is empty only when the chip says so;
 * a failed header read is CORRUPT when the slot still returns data, otherwise
 * UNREADABLE.
 *
 * \param logical_slot Logical credential slot index.
 * \param stored Output structure receiving the stored credential payload.
 * \return Classification of the slot; `stored` is valid only for OK.
 */
static RecordRead read_rmem_credential(uint8_t logical_slot, fido2_stored_cred_t* stored) {
    auto* se = cdc::hal::getSecureElementInstance();
    if (!se) return RecordRead::UNREADABLE;

    const uint16_t rmem_slot = rmem_slot_for_logical(logical_slot);
    cdc::hal::ISecureElement::RMemHeader header = {};
    uint16_t len = 0;
    const auto res = se->rmemReadWithHeader(rmem_slot, &header, reinterpret_cast<uint8_t*>(stored),
                                            sizeof(*stored), &len);
    if (res == cdc::hal::SeResult::SLOT_EMPTY) {
        return RecordRead::EMPTY;
    }
    if (res != cdc::hal::SeResult::OK) {
        if (!rmem_holds_data(se, rmem_slot)) {
            LOG_E(TAG, "R-Memory slot %u unreadable (%d)", rmem_slot, static_cast<int>(res));
            return RecordRead::UNREADABLE;
        }
        LOG_E(TAG, "Corrupt credential record in R-Memory slot %u", rmem_slot);
        return RecordRead::CORRUPT;
    }
    const bool short_form = len == FIDO2_STORED_SIZE_SHORT;
    if (short_form) {
        stored->name_len = 0;
        stored->display_name_len = 0;
        memset(stored->text_end, 0, sizeof(stored->text_end));
        memset(stored->text_more, 0, sizeof(stored->text_more));
    }
    if (header.moduleId != s_module_id || (!short_form && len != sizeof(*stored)) ||
        memcmp(stored->magic, FIDO2_RMEM_MAGIC, FIDO2_RMEM_MAGIC_LEN) != 0 ||
        stored->user_id_len > FIDO2_USER_ID_MAX_LEN ||
        memchr(stored->rp_id, '\0', sizeof(stored->rp_id)) == nullptr ||
        (short_form ? memchr(stored->user_name, '\0', sizeof(stored->user_name)) == nullptr
                    : stored->name_len + stored->display_name_len == 0) ||
        stored->name_len > USER_TEXT_MAX || stored->display_name_len > USER_TEXT_MAX ||
        stored->cred_protect > FIDO2_CRED_PROTECT_MAX ||
        (stored->curve != CDC_CURVE_P256 && stored->curve != CDC_CURVE_ED25519)) {
        LOG_E(TAG, "Corrupt credential record in R-Memory slot %u", rmem_slot);
        return RecordRead::CORRUPT;
    }
    return RecordRead::OK;
}

/** \brief Updates cache entry from stored credential payload. */
/**
 * \brief Updates in-memory cache entry from persisted credential structure.
 * \param slot Logical slot index.
 * \param stored Stored credential payload.
 * \param is_resident Resident-key flag.
 */
static void update_cache_from_stored(uint8_t slot, const fido2_stored_cred_t* stored,
                                      bool is_resident) {
    g_storage.creds[slot].valid = true;
    memcpy(g_storage.creds[slot].rp_id_hash, stored->rp_id_hash, 32);
    strncpy(g_storage.creds[slot].rp_id, stored->rp_id, FIDO2_RP_ID_MAX_LEN - 1);
    names_get(*stored, &g_storage.creds[slot].names);
    g_storage.creds[slot].user_id_len = stored->user_id_len;
    if (stored->user_id_len > 0) {
        memcpy(g_storage.creds[slot].user_id, stored->user_id, stored->user_id_len);
    }
    g_storage.creds[slot].sign_count = stored->sign_count;
    g_storage.creds[slot].resident = is_resident;
    g_storage.creds[slot].cred_protect = stored->cred_protect;
    g_storage.creds[slot].curve = stored->curve;
    s_generation.fetch_add(1, std::memory_order_relaxed);
}

/**
 * \brief Reads the record of a logical slot from the chip into the cache.
 *
 * A valid record becomes a cached credential; a corrupt or unreadable slot is
 * blocked, so it is never allocated, until a delete empties it.
 *
 * \param slot Logical slot index.
 * \return What the chip holds in the record slot.
 */
static RecordRead load_slot(uint8_t slot) {
    StoredCred stored;
    const RecordRead state = read_rmem_credential(slot, &stored);
    g_storage.creds[slot].valid = false;
    g_storage.creds[slot].blocked = state == RecordRead::CORRUPT || state == RecordRead::UNREADABLE;
    if (state == RecordRead::OK) {
        update_cache_from_stored(slot, &stored, (stored.flags & FIDO2_FLAG_RESIDENT) != 0);
    }
    return state;
}

/**
 * \brief Whether a chip delete or erase left the slot empty.
 */
static bool slot_cleared(cdc::hal::SeResult res) {
    return res == cdc::hal::SeResult::OK || res == cdc::hal::SeResult::SLOT_EMPTY;
}

/**
 * \brief Erases ECC key material and R-Memory data for a logical slot and
 *        marks it free in the cache.
 * \param logical_slot Logical credential slot index.
 * \return `true` when both chip slots are empty afterwards.
 */
static bool erase_slot_data(uint8_t logical_slot) {
    auto* se = cdc::hal::getSecureElementInstance();
    if (!se) return false;

    const bool key = slot_cleared(se->eccDelete(ecc_slot_for_logical(logical_slot)));
    const bool record = slot_cleared(se->rmemErase(rmem_slot_for_logical(logical_slot)));
    g_storage.creds[logical_slot].valid = false;
    g_storage.creds[logical_slot].blocked = !key || !record;
    s_generation.fetch_add(1, std::memory_order_relaxed);
    if (!key || !record) {
        LOG_E(TAG, "Erasing credential slot %u failed (key %d, record %d)", logical_slot, key, record);
    }
    return key && record;
}

/** \brief DER ASN.1 tags used for ECDSA signature encoding. */
static constexpr uint8_t DER_TAG_SEQUENCE = 0x30;
static constexpr uint8_t DER_TAG_INTEGER = 0x02;
/** \brief MSB mask used to detect when DER INTEGER needs a 0x00 padding byte. */
static constexpr uint8_t DER_INTEGER_MSB_MASK = 0x80;

/**
 * \brief Encodes a single ECDSA P-256 component (R or S) as a DER INTEGER.
 * \param p Output cursor (advances past written bytes).
 * \param mpi Big-endian magnitude buffer of length `FIDO2_SIG_COMPONENT_SIZE`.
 * \return Updated output cursor positioned after the encoded INTEGER.
 *
 * Strips leading zero bytes (keeping at least one) and prepends a 0x00 padding
 * byte when the MSB is set, ensuring the integer remains non-negative in DER.
 */
static uint8_t* encode_der_integer(uint8_t* p, const uint8_t* mpi) {
    // Skip leading zeros, but keep at least one byte. We only strip a zero if
    // the next byte's MSB is clear, otherwise the zero is required as padding.
    size_t skip = 0;
    while (skip + 1 < FIDO2_SIG_COMPONENT_SIZE && mpi[skip] == 0 &&
           !(mpi[skip + 1] & DER_INTEGER_MSB_MASK)) {
        skip++;
    }
    uint8_t pad = (mpi[skip] & DER_INTEGER_MSB_MASK) ? 1 : 0;
    uint8_t actual_len = static_cast<uint8_t>(FIDO2_SIG_COMPONENT_SIZE - skip);

    *p++ = DER_TAG_INTEGER;
    *p++ = static_cast<uint8_t>(pad + actual_len);
    if (pad) {
        *p++ = 0x00;
    }
    memcpy(p, mpi + skip, actual_len);
    return p + actual_len;
}

/**
 * \brief Converts a raw 64-byte ECDSA signature into DER encoding.
 * \param raw_sig Input raw signature buffer (`R || S`).
 * \param der_sig Output buffer of at least FIDO2_SIG_MAX_SIZE bytes.
 * \return Number of bytes written to `der_sig`.
 */
uint8_t fido2_der_signature(const uint8_t raw_sig[FIDO2_SIG_SIZE], uint8_t* der_sig) {
    uint8_t* p = der_sig;
    *p++ = DER_TAG_SEQUENCE;

    // Reserve a placeholder for the SEQUENCE length, then encode R and S.
    uint8_t* len_pos = p++;
    uint8_t* r_end = encode_der_integer(p, raw_sig);
    uint8_t* end = encode_der_integer(r_end, raw_sig + FIDO2_SIG_COMPONENT_SIZE);

    *len_pos = static_cast<uint8_t>(end - len_pos - 1);
    return static_cast<uint8_t>(end - der_sig);
}


/**
 * \brief Writes credential metadata to R-Memory as a header record.
 *
 * rmemWriteWithHeader replaces a record through the journal slot, so an
 * interruption leaves the old or the new record, and refuses without touching
 * the chip while the supply cannot carry the write.
 *
 * \param logical_slot Logical credential slot index.
 * \param stored Credential payload to persist.
 * \return `true` if write succeeded, otherwise `false`.
 */
static bool write_rmem_credential(uint8_t logical_slot, const fido2_stored_cred_t* stored) {
    auto* se = cdc::hal::getSecureElementInstance();
    if (!se) return false;

    const uint16_t rmem_slot = rmem_slot_for_logical(logical_slot);
    if (se->rmemWriteWithHeader(rmem_slot, s_module_id, FIDO2_RMEM_RECORD_NAME, 0,
                                reinterpret_cast<const uint8_t*>(stored),
                                stored->name_len || stored->display_name_len
                                    ? FIDO2_STORED_SIZE : FIDO2_STORED_SIZE_SHORT) != cdc::hal::SeResult::OK) {
        LOG_E(TAG, "Failed to write credential metadata to slot %d", rmem_slot);
        return false;
    }
    return true;
}

/** \brief authenticatorLargeBlobs and authenticatorConfig persistence (NVS). */

uint16_t fido2_storage_largeblob_length(void) {
    NvsScope nvs(NVS_NAMESPACE, NVS_READONLY);
    size_t sz = 0;
    if (!nvs || nvs_get_blob(nvs, NVS_KEY_LARGEBLOB, nullptr, &sz) != ESP_OK || sz == 0) {
        return cdc::mod_fido2::kLargeBlobEmptyLen;
    }
    return static_cast<uint16_t>(sz);
}

bool fido2_storage_largeblob_get(uint8_t* out, uint16_t max_len, uint16_t* out_len) {
    if (!out || !out_len) return false;

    NvsScope nvs(NVS_NAMESPACE, NVS_READONLY);
    if (nvs) {
        size_t sz = max_len;
        esp_err_t err = nvs_get_blob(nvs, NVS_KEY_LARGEBLOB, out, &sz);
        if (err == ESP_OK) {
            *out_len = static_cast<uint16_t>(sz);
            return true;
        }
        if (err != ESP_ERR_NVS_NOT_FOUND) {
            LOG_W(TAG, "largeblob read failed: %s", esp_err_to_name(err));
            return false;
        }
    }

    if (max_len < cdc::mod_fido2::kLargeBlobEmptyLen) return false;
    memcpy(out, cdc::mod_fido2::kLargeBlobEmpty, cdc::mod_fido2::kLargeBlobEmptyLen);
    *out_len = cdc::mod_fido2::kLargeBlobEmptyLen;
    return true;
}

esp_err_t fido2_storage_largeblob_set(const uint8_t* data, uint16_t len) {
    if (!data || len == 0 || len > cdc::mod_fido2::kLargeBlobMaxArray) return ESP_ERR_INVALID_ARG;
    NvsScope nvs(NVS_NAMESPACE, NVS_READWRITE);
    if (!nvs) return nvs.status();
    const esp_err_t err = cdc::core::nvsSetBulkBlob(nvs, NVS_KEY_LARGEBLOB, data, len);
    return err == ESP_OK ? nvs.commit() : err;
}

bool fido2_storage_get_always_uv(void) {
    NvsScope nvs(NVS_NAMESPACE, NVS_READONLY);
    uint8_t v = 0;
    return nvs && nvs_get_u8(nvs, NVS_KEY_ALWAYS_UV, &v) == ESP_OK && v != 0;
}

bool fido2_storage_set_always_uv(bool enabled) {
    NvsScope nvs(NVS_NAMESPACE, NVS_READWRITE);
    return nvs && nvs_set_u8(nvs, NVS_KEY_ALWAYS_UV, enabled ? 1 : 0) == ESP_OK && nvs.commit() == ESP_OK;
}

bool fido2_storage_get_enterprise_attestation(void) {
    NvsScope nvs(NVS_NAMESPACE, NVS_READONLY);
    uint8_t v = 0;
    return nvs && nvs_get_u8(nvs, NVS_KEY_ENTERPRISE, &v) == ESP_OK && v != 0;
}

bool fido2_storage_set_enterprise_attestation(bool enabled) {
    if (enabled == fido2_storage_get_enterprise_attestation()) return true;
    NvsScope nvs(NVS_NAMESPACE, NVS_READWRITE);
    return nvs && nvs_set_u8(nvs, NVS_KEY_ENTERPRISE, enabled ? 1 : 0) == ESP_OK && nvs.commit() == ESP_OK;
}

bool fido2_storage_set_min_pin_rps(const uint8_t (*rp_id_hashes)[32], uint8_t count) {
    if (count == 0 || count > FIDO2_MIN_PIN_RPIDS_MAX) return false;
    NvsScope nvs(NVS_NAMESPACE, NVS_READWRITE);
    return nvs && nvs_set_blob(nvs, NVS_KEY_MIN_PIN_RPS, rp_id_hashes, count * sizeof(*rp_id_hashes)) == ESP_OK &&
           nvs.commit() == ESP_OK;
}

bool fido2_storage_min_pin_rp_listed(const uint8_t *rp_id_hash) {
    uint8_t hashes[FIDO2_MIN_PIN_RPIDS_MAX][32];
    size_t size = sizeof(hashes);
    NvsScope nvs(NVS_NAMESPACE, NVS_READONLY);
    if (!nvs || nvs_get_blob(nvs, NVS_KEY_MIN_PIN_RPS, hashes, &size) != ESP_OK) return false;
    for (size_t i = 0; i < size / sizeof(hashes[0]); i++) {
        if (memcmp(hashes[i], rp_id_hash, sizeof(hashes[0])) == 0) return true;
    }
    return false;
}

/**
 * \brief Whether an NVS key erase left the key absent.
 */
static bool nvs_key_erased(esp_err_t err) {
    return err == ESP_OK || err == ESP_ERR_NVS_NOT_FOUND;
}

bool fido2_storage_config_reset(void) {
    NvsScope nvs(NVS_NAMESPACE, NVS_READWRITE);
    if (!nvs) return false;
    bool ok = true;
    for (const char* key : {NVS_KEY_LARGEBLOB, NVS_KEY_ALWAYS_UV, NVS_KEY_ENTERPRISE, NVS_KEY_MIN_PIN_RPS}) {
        ok = nvs_key_erased(nvs_erase_key(nvs, key)) && ok;
    }
    return nvs.commit() == ESP_OK && ok;
}

/** \brief Initialization and cache rebuild routines. */

/**
 * \brief Initializes the FIDO2 credential cache from the secure element.
 * \return `false` without a secure element or a valid slot range, or when a
 *         record slot could not be read.
 */
bool fido2_storage_init(void) {
    StorageLock lock(s_lock);
    LOG_I(TAG, "Initializing storage...");

    memset(&g_storage, 0, sizeof(g_storage));

    auto* se = cdc::hal::getSecureElementInstance();
    if (!se) {
        LOG_E(TAG, "No secure element available");
        return false;
    }

    // Load credential metadata from R-Memory
    if (!slot_range_valid()) {
        LOG_E(TAG, "Slot range not configured");
        return false;
    }

    uint16_t count = ecc_count();
    uint16_t rcount = rmem_count();
    if (rcount < count) {
        LOG_E(TAG, "R-Memory range smaller than ECC range");
        return false;
    }

    bool readable = true;
    for (uint8_t i = 0; i < count; i++) {
        readable = load_slot(i) != RecordRead::UNREADABLE && readable;
    }

    LOG_I(TAG, "Found %d credentials", fido2_storage_count());
    if (!readable) {
        LOG_E(TAG, "Credential slots unreadable");
    }
    return readable;
}

/** \brief Credential lookup operations using in-memory cache only. */

uint32_t fido2_storage_generation(void) {
    return s_generation.load(std::memory_order_relaxed);
}

/**
 * \brief Returns number of cached credentials.
 * \return Credential count.
 */
uint8_t fido2_storage_count(void) {
    StorageLock lock(s_lock);
    uint8_t count = 0;
    for (uint8_t i = 0; i < ecc_count(); i++) {
        count += g_storage.creds[i].valid ? 1 : 0;
    }
    return count;
}

/**
 * \brief Checks whether logical slot is occupied.
 * \param slot Logical slot index.
 * \return `true` if used.
 */
bool fido2_storage_slot_used(uint8_t slot) {
    StorageLock lock(s_lock);
    if (!slot_logical_valid(slot)) return false;
    return g_storage.creds[slot].valid;
}

/**
 * \brief Whether the cache holds neither a credential nor a block for a slot.
 */
static bool slot_free_in_cache(uint8_t slot) {
    return !g_storage.creds[slot].valid && !g_storage.creds[slot].blocked;
}

/**
 * \brief Picks a random unused logical slot: the credential ID carries the
 *        slot, so a fixed order would tell a site how many credentials exist.
 * \return Logical slot index or `-1` if full.
 */
int8_t fido2_storage_find_free_slot(void) {
    StorageLock lock(s_lock);
    const uint32_t count = std::min<uint32_t>(ecc_count(), FIDO2_MAX_CREDENTIALS);
    int8_t picked = -1;
    uint32_t seen = 0;
    for (uint8_t i = 0; i < count; i++) {
        // The n-th free slot replaces the pick with probability 1/n.
        if (slot_free_in_cache(i) && esp_random() % ++seen == 0) picked = static_cast<int8_t>(i);
    }
    return picked;
}

/**
 * \brief Counts the logical slots a new credential can take.
 * \return Free slot count.
 */
uint8_t fido2_storage_free_count(void) {
    StorageLock lock(s_lock);
    uint8_t count = 0;
    for (uint8_t i = 0; i < ecc_count(); i++) {
        count += slot_free_in_cache(i) ? 1 : 0;
    }
    return count;
}

/**
 * \brief Confirms on the chip that a slot the cache lists as free is empty.
 *
 * The record slot must read as empty. A key without a record is left from an
 * interrupted creation and cannot be used, since the credential ID nonce lives
 * only in the record; it is deleted. A slot that turns out to hold a record is
 * taken into the cache.
 *
 * \param slot Logical slot index the cache lists as free.
 * \param unreadable Set when the chip did not answer.
 * \return `true` when both chip slots are empty.
 */
static bool claim_slot(uint8_t slot, bool* unreadable) {
    const RecordRead record = load_slot(slot);
    if (record != RecordRead::EMPTY) {
        *unreadable = record == RecordRead::UNREADABLE;
        return false;
    }

    auto* se = cdc::hal::getSecureElementInstance();
    const uint8_t phys_slot = ecc_slot_for_logical(slot);
    uint8_t pubkey[64];
    auto res = se->eccGetPublicKey(phys_slot, pubkey, nullptr);
    if (res == cdc::hal::SeResult::OK) {
        LOG_W(TAG, "Deleting the key without a record in ECC slot %u", phys_slot);
        res = slot_cleared(se->eccDelete(phys_slot)) ? cdc::hal::SeResult::SLOT_EMPTY
                                                     : cdc::hal::SeResult::ERROR;
    }
    if (res != cdc::hal::SeResult::SLOT_EMPTY) {
        LOG_E(TAG, "ECC slot %u not confirmed empty (%d)", phys_slot, static_cast<int>(res));
        g_storage.creds[slot].blocked = true;
        *unreadable = true;
        return false;
    }
    return true;
}

/**
 * \brief Finds credentials matching RP hash.
 * \param rp_id_hash RP ID hash (32 bytes).
 * \param out_slots Output slot array.
 * \param max_slots Maximum writable slots.
 * \return Number of matches.
 */
uint8_t fido2_storage_find_by_rp(const uint8_t *rp_id_hash,
                                  uint8_t *out_slots, uint8_t max_slots) {
    StorageLock lock(s_lock);
    uint8_t count = 0;

    uint16_t total = ecc_count();
    for (uint8_t i = 0; i < total && i < FIDO2_MAX_CREDENTIALS && count < max_slots; i++) {
        if (g_storage.creds[i].valid &&
            memcmp(g_storage.creds[i].rp_id_hash, rp_id_hash, 32) == 0) {
            out_slots[count++] = i;
        }
    }

    return count;
}

/**
 * \brief Finds resident credentials matching RP hash.
 * \param rp_id_hash RP ID hash (32 bytes).
 * \param out_slots Output slot array.
 * \param max_slots Maximum writable slots.
 * \return Number of matches.
 */
uint8_t fido2_storage_find_by_rp_resident(const uint8_t *rp_id_hash,
                                          uint8_t *out_slots, uint8_t max_slots) {
    StorageLock lock(s_lock);
    uint8_t count = 0;

    uint16_t total = ecc_count();
    for (uint8_t i = 0; i < total && i < FIDO2_MAX_CREDENTIALS && count < max_slots; i++) {
        if (g_storage.creds[i].valid) {
            bool rp_match = memcmp(g_storage.creds[i].rp_id_hash, rp_id_hash, 32) == 0;
            LOG_D(TAG, "Slot %d: valid=%d resident=%d rp_match=%d rp=%s",
                  i, g_storage.creds[i].valid, g_storage.creds[i].resident,
                  rp_match, g_storage.creds[i].rp_id);
            if (g_storage.creds[i].resident && rp_match) {
                out_slots[count++] = i;
            }
        }
    }

    return count;
}

/**
 * \brief Returns resident-key flag for slot.
 * \param slot Logical slot index.
 * \return `true` if resident credential.
 */
bool fido2_storage_is_resident(uint8_t slot) {
    StorageLock lock(s_lock);
    if (!slot_logical_valid(slot)) return false;
    return g_storage.creds[slot].valid && g_storage.creds[slot].resident;
}

/**
 * \brief Finds the discoverable credential of an RP hash and user handle, the one a
 *        new discoverable credential replaces.
 * \param rp_id_hash RP ID hash (32 bytes).
 * \param user_id User handle bytes.
 * \param user_id_len User handle length.
 * \return Matching slot index or `-1`.
 */
int8_t fido2_storage_find_by_rp_user(const uint8_t *rp_id_hash,
                                      const uint8_t *user_id,
                                      uint8_t user_id_len) {
    StorageLock lock(s_lock);
    if (!rp_id_hash) return -1;

    uint16_t total = ecc_count();
    for (uint8_t i = 0; i < total && i < FIDO2_MAX_CREDENTIALS; i++) {
        if (!g_storage.creds[i].valid || !g_storage.creds[i].resident) continue;

        // Check RP ID hash match
        if (memcmp(g_storage.creds[i].rp_id_hash, rp_id_hash, 32) != 0) continue;

        // Check User ID match
        if (g_storage.creds[i].user_id_len != user_id_len) continue;
        if (user_id_len == 0) {
            // Both have empty user_id - match!
            LOG_D(TAG, "Found existing credential in slot %d (empty user_id)", i);
            return i;
        }
        if (user_id && memcmp(g_storage.creds[i].user_id, user_id, user_id_len) == 0) {
            LOG_D(TAG, "Found existing credential in slot %d for replacement", i);
            return i;
        }
    }

    return -1;  // No existing credential found
}

/**
 * \brief Resolves and verifies logical slot from credential-id blob.
 * \param cred_id Credential ID bytes.
 * \param cred_id_len Credential ID length.
 * \return Slot index or `-1` on mismatch.
 */
int8_t fido2_storage_find_slot_by_cred_id(const uint8_t *cred_id, uint16_t cred_id_len) {
    StorageLock lock(s_lock);
    if (!cred_id || cred_id_len != FIDO2_CRED_ID_LEN) return -1;

    uint8_t slot = cred_id[0];
    if (!slot_logical_valid(slot) || !g_storage.creds[slot].valid) {
        return -1;
    }

    uint8_t stored_id[FIDO2_CRED_ID_LEN];
    if (!fido2_storage_get_cred_id(slot, stored_id)) {
        return -1;
    }

    if (memcmp(stored_id, cred_id, FIDO2_CRED_ID_LEN) != 0) {
        return -1;
    }

    return (int8_t)slot;
}

/**
 * \brief Loads user handle and optional names for a credential slot.
 * \param slot Logical slot index.
 * \param user_id Output user-handle buffer.
 * \param user_id_len Output user-handle length.
 * \param names Output name and displayName, or `nullptr`.
 * \return `true` on success.
 */
static bool get_user(uint8_t slot, uint8_t *user_id, uint8_t *user_id_len, CredentialNames *names) {
    StorageLock lock(s_lock);
    if (!slot_logical_valid(slot) || !g_storage.creds[slot].valid) {
        return false;
    }

    StoredCred stored;
    if (read_rmem_credential(slot, &stored) != RecordRead::OK) {
        return false;
    }

    if (user_id && user_id_len) {
        uint8_t len = stored.user_id_len;
        if (len > FIDO2_USER_ID_MAX_LEN) len = FIDO2_USER_ID_MAX_LEN;
        memcpy(user_id, stored.user_id, len);
        *user_id_len = len;
    }

    if (names) names_get(stored, names);

    return true;
}

/**
 * \brief Verifies credential-id for logical slot.
 * \param slot Logical slot index.
 * \param cred_id Credential ID bytes.
 * \return `true` if credential-id matches slot data.
 */
bool fido2_storage_verify_cred_id(uint8_t slot, const uint8_t *cred_id) {
    StorageLock lock(s_lock);
    if (!cred_id) return false;
    uint8_t stored_id[FIDO2_CRED_ID_LEN];
    if (!fido2_storage_get_cred_id(slot, stored_id)) {
        return false;
    }
    return memcmp(stored_id, cred_id, FIDO2_CRED_ID_LEN) == 0;
}

/**
 * \brief Builds credential-id blob for logical slot.
 * \param slot Logical slot index.
 * \param out_cred_id Output credential-id buffer.
 * \return `true` on success.
 */
bool fido2_storage_get_cred_id(uint8_t slot, uint8_t *out_cred_id) {
    StorageLock lock(s_lock);
    if (!slot_logical_valid(slot) || !g_storage.creds[slot].valid || !out_cred_id) {
        return false;
    }

    StoredCred stored;
    if (read_rmem_credential(slot, &stored) != RecordRead::OK) {
        LOG_E(TAG, "Failed to read credential %d", slot);
        return false;
    }

    // Build credential ID: slot (1) + nonce (16) + padding (47) = 64 bytes
    memset(out_cred_id, 0, FIDO2_CRED_ID_LEN);
    out_cred_id[0] = slot;
    memcpy(out_cred_id + 1, stored.cred_id_nonce, 16);

    return true;
}

/** \brief Credential create/read/delete operations. */

/**
 * \brief Returns cached credential metadata for slot.
 * \param slot Logical slot index.
 * \param info Output credential info.
 * \return `true` on success.
 */
bool fido2_storage_get_credential(uint8_t slot, fido2_credential_info_t *info) {
    StorageLock lock(s_lock);
    if (!slot_logical_valid(slot) || !g_storage.creds[slot].valid || !info) {
        return false;
    }

    memset(info, 0, sizeof(*info));
    info->slot = slot;
    memcpy(info->rp_id_hash, g_storage.creds[slot].rp_id_hash, 32);
    strncpy(info->rp_id, g_storage.creds[slot].rp_id, FIDO2_RP_ID_MAX_LEN - 1);
    CredentialNames names = g_storage.creds[slot].names;
    info->user_id_len = 0;
    info->sign_count = g_storage.creds[slot].sign_count;
    info->resident_key = g_storage.creds[slot].resident;
    info->cred_protect = g_storage.creds[slot].cred_protect;
    info->curve = g_storage.creds[slot].curve;

    // Load user ID from R-Memory (not cached)
    uint8_t user_id_len = 0;
    if (get_user(slot, info->user_id, &user_id_len, &names)) {
        info->user_id_len = user_id_len;
    }
    memcpy(info->user_name, names.name, sizeof(info->user_name));
    memcpy(info->display_name, names.display_name, sizeof(info->display_name));

    return true;
}

/**
 * \brief Returns stored curve identifier for slot.
 * \param slot Logical slot index.
 * \return Curve id or `0xFF` if invalid.
 */
uint8_t fido2_storage_get_curve(uint8_t slot) {
    StorageLock lock(s_lock);
    if (!slot_logical_valid(slot) || !g_storage.creds[slot].valid) {
        return 0xFF;  // Invalid
    }
    return g_storage.creds[slot].curve;
}

/**
 * \brief Creates a credential in a free slot.
 *
 * An existing credential is never touched; the caller deletes a replaced one
 * once the new one is complete. A slot is used only after the chip confirmed
 * it empty (claim_slot).
 *
 * \param rp_id Relying-party id string.
 * \param rp_id_hash RP ID hash (32 bytes).
 * \param user_id User handle bytes.
 * \param user_id_len User handle length.
 * \param user_name user.name, may be `nullptr`.
 * \param display_name user.displayName, may be `nullptr`.
 * \param resident_key Resident-key flag.
 * \param cred_protect Credential protection policy.
 * \param curve Requested key curve.
 * \param out_slot Output logical slot.
 * \param out_cred_id Output credential-id.
 * \param out_pubkey Output public key bytes.
 * \return `true` on success.
 */
bool fido2_storage_create_credential(
    const char *rp_id,
    const uint8_t *rp_id_hash,
    const uint8_t *user_id,
    uint8_t user_id_len,
    const char *user_name,
    const char *display_name,
    bool resident_key,
    uint8_t cred_protect,
    uint8_t curve,
    uint8_t *out_slot,
    uint8_t *out_cred_id,
    uint8_t *out_pubkey
) {
    StorageLock lock(s_lock);
    if (user_id && user_id_len > FIDO2_USER_ID_MAX_LEN) {
        LOG_E(TAG, "User ID too long: %u", user_id_len);
        return false;
    }

    auto* se = cdc::hal::getSecureElementInstance();
    if (!se) return false;

    int8_t slot = -1;
    bool unreadable = false;
    while (slot < 0 && !unreadable) {
        const int8_t candidate = fido2_storage_find_free_slot();
        if (candidate < 0) break;
        if (claim_slot(static_cast<uint8_t>(candidate), &unreadable)) slot = candidate;
    }
    if (slot < 0) {
        LOG_E(TAG, unreadable ? "Credential slot unreadable" : "No free slots");
        return false;
    }

    const char *curve_name = (curve == CDC_CURVE_ED25519) ? "Ed25519" : "P-256";
    LOG_I(TAG, "Creating %s credential in slot %d for %s", curve_name, slot, rp_id);

    const uint8_t phys_slot = ecc_slot_for_logical(static_cast<uint8_t>(slot));
    const cdc::hal::EccCurve se_curve =
        (curve == CDC_CURVE_ED25519) ? cdc::hal::EccCurve::ED25519 : cdc::hal::EccCurve::P256;
    if (se->eccGenerate(phys_slot, se_curve) != cdc::hal::SeResult::OK) {
        LOG_E(TAG, "Failed to generate %s key in slot %d", curve_name, slot);
        return false;
    }

    // P-256: 64 bytes (X||Y without 0x04 prefix); Ed25519: 32 bytes
    uint8_t pubkey[64];
    const uint8_t pubkey_size = (curve == CDC_CURVE_ED25519) ? 32 : 64;
    cdc::hal::EccCurve se_read_curve = cdc::hal::EccCurve::P256;
    StoredCred stored;
    if (se->eccGetPublicKey(phys_slot, pubkey, &se_read_curve) != cdc::hal::SeResult::OK ||
        !se->getRandom(stored.cred_id_nonce, sizeof(stored.cred_id_nonce)) ||
        !se->getRandomStrict(stored.large_blob_key, sizeof(stored.large_blob_key)) ||
        !se->getRandomStrict(stored.cred_random_uv, sizeof(stored.cred_random_uv)) ||
        !se->getRandomStrict(stored.cred_random_no_uv, sizeof(stored.cred_random_no_uv))) {
        LOG_E(TAG, "Failed to read public key or random values for slot %d", slot);
        erase_slot_data(static_cast<uint8_t>(slot));
        return false;
    }

    // Credential ID (64 bytes): slot (1) + nonce (16) + zero padding (47)
    memset(out_cred_id, 0, FIDO2_CRED_ID_LEN);
    out_cred_id[0] = slot;
    memcpy(out_cred_id + 1, stored.cred_id_nonce, sizeof(stored.cred_id_nonce));

    memcpy(stored.magic, FIDO2_RMEM_MAGIC, FIDO2_RMEM_MAGIC_LEN);
    memcpy(stored.rp_id_hash, rp_id_hash, 32);
    if (rp_id) {
        strncpy(stored.rp_id, rp_id, FIDO2_RP_ID_MAX_LEN - 1);
    }
    if (user_id && user_id_len > 0) {
        memcpy(stored.user_id, user_id, user_id_len);
        stored.user_id_len = user_id_len;
    }
    names_set(&stored, user_name ? user_name : "", display_name ? display_name : "");
    stored.sign_count = 0;
    stored.flags = resident_key ? FIDO2_FLAG_RESIDENT : 0;
    stored.cred_protect = cred_protect;
    stored.curve = curve;

    if (!write_rmem_credential(static_cast<uint8_t>(slot), &stored)) {
        erase_slot_data(static_cast<uint8_t>(slot));
        return false;
    }

    update_cache_from_stored(static_cast<uint8_t>(slot), &stored, resident_key);

    memcpy(out_pubkey, pubkey, pubkey_size);
    *out_slot = slot;

    LOG_I(TAG, "Created %s credential in slot %d", curve_name, slot);
    return true;
}

/**
 * \brief Deletes credential and associated slot data.
 * \param slot Logical slot index.
 * \return `true` when key and record are gone.
 */
bool fido2_storage_delete_credential(uint8_t slot) {
    StorageLock lock(s_lock);
    if (!slot_logical_valid(slot) || !g_storage.creds[slot].valid) {
        return false;
    }

    LOG_I(TAG, "Deleting credential in slot %d", slot);
    return erase_slot_data(slot);
}

/**
 * \brief Deletes the key and record of every slot of the FIDO2 range,
 *        including slots the cache does not know.
 * \return `true` when every slot is empty afterwards.
 */
bool fido2_storage_delete_all(void) {
    StorageLock lock(s_lock);
    if (!slot_range_valid()) return false;
    bool ok = true;
    for (uint8_t slot = 0; slot < ecc_count(); slot++) {
        ok = erase_slot_data(slot) && ok;
    }
    return ok;
}

/**
 * \brief Increments the per-credential sign counter and persists it.
 *
 * The cache follows only after the record is written, so a counter is never
 * handed out that a restart would lose.
 *
 * \param slot Logical slot index.
 * \return New sign count, or `0` when it could not be persisted.
 */
uint32_t fido2_storage_increment_sign_count(uint8_t slot) {
    StorageLock lock(s_lock);
    if (!slot_logical_valid(slot) || !g_storage.creds[slot].valid) {
        return 0;
    }

    StoredCred stored;
    if (read_rmem_credential(slot, &stored) != RecordRead::OK || stored.sign_count == UINT32_MAX) {
        return 0;
    }
    stored.sign_count++;
    if (!write_rmem_credential(slot, &stored)) {
        LOG_E(TAG, "Sign count for slot %d not persisted", slot);
        return 0;
    }
    g_storage.creds[slot].sign_count = stored.sign_count;
    return stored.sign_count;
}

/**
 * \brief Replaces the names of a credential (updateUserInformation).
 *
 * The cache follows only after the record is written.
 *
 * \param slot Logical slot index.
 * \param user_name New user.name, empty to remove it.
 * \param display_name New user.displayName, empty to remove it.
 * \return `true` when the record is written.
 */
bool fido2_storage_set_user_names(uint8_t slot, const char *user_name, const char *display_name) {
    StorageLock lock(s_lock);
    if (!slot_logical_valid(slot) || !g_storage.creds[slot].valid || !user_name || !display_name) {
        return false;
    }

    StoredCred stored;
    if (read_rmem_credential(slot, &stored) != RecordRead::OK) {
        return false;
    }
    names_set(&stored, user_name, display_name);
    if (!write_rmem_credential(slot, &stored)) {
        return false;
    }
    update_cache_from_stored(slot, &stored, g_storage.creds[slot].resident);
    return true;
}

/**
 * \brief Reads the largeBlobKey of a credential.
 * \param slot Logical slot index.
 * \param out Output, FIDO2_LARGE_BLOB_KEY_LEN bytes.
 * \return `true` on success.
 */
bool fido2_storage_get_large_blob_key(uint8_t slot, uint8_t *out) {
    StorageLock lock(s_lock);
    if (!slot_logical_valid(slot) || !g_storage.creds[slot].valid || !out) {
        return false;
    }

    StoredCred stored;
    if (read_rmem_credential(slot, &stored) != RecordRead::OK) {
        return false;
    }
    memcpy(out, stored.large_blob_key, FIDO2_LARGE_BLOB_KEY_LEN);
    return true;
}

/**
 * \brief Reads one hmac-secret CredRandom of a credential.
 * \param slot Logical slot index.
 * \param uv `true` for CredRandomWithUV, `false` for CredRandomWithoutUV.
 * \param out Output, FIDO2_CRED_RANDOM_LEN bytes.
 * \return `true` on success.
 */
bool fido2_storage_get_cred_random(uint8_t slot, bool uv, uint8_t *out) {
    StorageLock lock(s_lock);
    if (!slot_logical_valid(slot) || !g_storage.creds[slot].valid || !out) {
        return false;
    }

    StoredCred stored;
    if (read_rmem_credential(slot, &stored) != RecordRead::OK) {
        return false;
    }
    memcpy(out, uv ? stored.cred_random_uv : stored.cred_random_no_uv, FIDO2_CRED_RANDOM_LEN);
    return true;
}

/** \brief Signing operations requiring secure-element access. */

/**
 * \brief Signs a message with the credential key: the raw 64-byte EdDSA
 *        signature, or ECDSA P-256 R || S over SHA-256 of the message.
 * \param slot Logical slot index.
 * \param msg Message bytes (hashed inside the secure element for ECDSA).
 * \param msg_len Message length.
 * \param signature Output buffer of `FIDO2_SIG_SIZE` bytes.
 * \return `true` on success.
 */
bool fido2_storage_sign_raw(uint8_t slot, const uint8_t *msg, uint16_t msg_len,
                            uint8_t *signature) {
    StorageLock lock(s_lock);
    if (!slot_logical_valid(slot) || !g_storage.creds[slot].valid) {
        return false;
    }

    auto* se = cdc::hal::getSecureElementInstance();
    if (!se) return false;
    uint8_t phys_slot = ecc_slot_for_logical(slot);

    if (g_storage.creds[slot].curve == CDC_CURVE_ED25519) {
        if (se->eddsaSign(phys_slot, msg, msg_len, signature) != cdc::hal::SeResult::OK) {
            LOG_E(TAG, "EdDSA sign failed for slot %d", slot);
            return false;
        }
        LOG_D(TAG, "EdDSA signed %d bytes with slot %d", msg_len, slot);
        return true;
    }

    size_t raw_len = FIDO2_SIG_SIZE;
    if (se->ecdsaSign(phys_slot, msg, msg_len, signature, &raw_len) !=
            cdc::hal::SeResult::OK ||
        raw_len != FIDO2_SIG_SIZE) {
        LOG_E(TAG, "ECDSA sign failed for slot %d", slot);
        return false;
    }
    LOG_D(TAG, "ECDSA signed %d bytes with slot %d", msg_len, slot);
    return true;
}

/**
 * \brief Signs a message with the credential key in the WebAuthn signature format of its curve.
 * \param slot Logical slot index.
 * \param msg Message bytes (hashed inside the secure element for ECDSA).
 * \param msg_len Message length.
 * \param signature Output buffer of at least `FIDO2_SIG_MAX_SIZE` bytes.
 * \param sig_len Output signature length.
 * \return `true` on success.
 *
 * P-256 credentials yield an ASN.1 DER `Ecdsa-Sig-Value`, Ed25519 credentials the raw
 * 64-byte EdDSA signature.
 */
bool fido2_storage_sign(uint8_t slot, const uint8_t *msg, uint16_t msg_len,
                        uint8_t *signature, uint8_t *sig_len) {
    StorageLock lock(s_lock);
    if (fido2_storage_get_curve(slot) == CDC_CURVE_ED25519) {
        if (!fido2_storage_sign_raw(slot, msg, msg_len, signature)) return false;
        *sig_len = FIDO2_SIG_SIZE;
        return true;
    }
    uint8_t raw_sig[FIDO2_SIG_SIZE];
    if (!fido2_storage_sign_raw(slot, msg, msg_len, raw_sig)) return false;
    *sig_len = fido2_der_signature(raw_sig, signature);
    return true;
}

/**
 * \brief Reads public key from secure-element slot.
 * \param slot Logical slot index.
 * \param pubkey Output public-key buffer.
 * \return `true` on success.
 */
bool fido2_storage_get_pubkey(uint8_t slot, uint8_t *pubkey) {
    StorageLock lock(s_lock);
    if (!slot_logical_valid(slot)) {
        return false;
    }

    auto* se = cdc::hal::getSecureElementInstance();
    if (!se) {
        return false;
    }

    uint8_t phys_slot = ecc_slot_for_logical(slot);
    if (!se->eccSlotUsed(phys_slot)) {
        return false;
    }

    cdc::hal::EccCurve curve = cdc::hal::EccCurve::P256;
    return se->eccGetPublicKey(phys_slot, pubkey, &curve) == cdc::hal::SeResult::OK;
}
