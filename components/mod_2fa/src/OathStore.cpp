#include "mod_2fa/OathStore.h"
#include "cdc_hal/ISecureElement.h"
#include "cdc_hal/IRtc.h"
#include "cdc_core/TropicStorage.h"
#include "cdc_core/feedback_report.h"
#include "cdc_log.h"
#include "esp_attr.h"
#include "nvs.h"
#include <mbedtls/md.h>
#include <mbedtls/sha256.h>
#include <mbedtls/platform_util.h>
#include <cstdio>
#include <cstring>
#include <ctime>
#include <cstdint>

static const char* TAG = "2FA";

namespace cdc::mod_2fa {

using Lock = std::lock_guard<std::recursive_mutex>;

/**
 * \brief Allowed OATH digit count range per RFC 4226 / RFC 6238.
 */
static constexpr uint8_t OATH_DIGITS_MIN = 6;
static constexpr uint8_t OATH_DIGITS_MAX = 8;

/**
 * \brief Allowed TOTP period range in seconds.
 */
static constexpr uint32_t TOTP_PERIOD_MIN = 15;
static constexpr uint32_t TOTP_PERIOD_MAX = 300;

/// Bits per Base32 character and per output byte.
static constexpr int BASE32_BITS = 5;
static constexpr int BYTE_BITS = 8;

/**
 * \brief Validates OATH entry parameters and fills in defaults.
 * \param type Entry type, rejected if out of the supported range.
 * \param digits In/out digit count, replaced by the default if zero.
 * \param period In/out period seconds (TOTP only), replaced by the default if zero.
 * \param algorithm Algorithm code.
 * \return `true` if the parameters are valid.
 */
static bool validateOathParams(uint8_t type, uint8_t& digits, uint32_t& period,
                               uint8_t algorithm) {
    if (type > static_cast<uint8_t>(OathType::CR)) {
        LOG_W(TAG, "Invalid OATH type %u", type);
        return false;
    }

    // CR produces a raw HMAC and ignores digits/period; only the algorithm
    // matters, and it is restricted to the HMAC sizes the transports support.
    if (type == static_cast<uint8_t>(OathType::CR)) {
        if (algorithm != static_cast<uint8_t>(OathAlgorithm::SHA1) &&
            algorithm != static_cast<uint8_t>(OathAlgorithm::SHA256)) {
            LOG_W(TAG, "CR algorithm %u unsupported (expected SHA1 or SHA256)", algorithm);
            return false;
        }
        return true;
    }

    if (digits == 0) {
        digits = OathStore::DEFAULT_DIGITS;
    } else if (digits < OATH_DIGITS_MIN || digits > OATH_DIGITS_MAX) {
        LOG_W(TAG, "Invalid OATH digits %u, expected %u-%u",
              digits, OATH_DIGITS_MIN, OATH_DIGITS_MAX);
        return false;
    }

    // Period only constrains TOTP; HOTP ignores it.
    if (type == static_cast<uint8_t>(OathType::TOTP)) {
        if (period == 0) {
            period = OathStore::DEFAULT_PERIOD;
        } else if (period < TOTP_PERIOD_MIN || period > TOTP_PERIOD_MAX) {
            LOG_W(TAG, "Invalid TOTP period %lu, expected %u-%u",
                  static_cast<unsigned long>(period), TOTP_PERIOD_MIN, TOTP_PERIOD_MAX);
            return false;
        }
    }

    if (algorithm > static_cast<uint8_t>(OathAlgorithm::SHA512)) {
        LOG_W(TAG, "Invalid OATH algorithm %u", algorithm);
        return false;
    }

    return true;
}

/**
 * \brief Checks label and issuer against the field lengths and, for TOTP and
 *        HOTP, the YKOATH name `[period/]issuer:label` against NAME_LEN.
 * \param period TOTP period after defaults are applied.
 */
static bool validateNames(uint8_t type, const char* name, const char* issuer, uint32_t period) {
    const size_t nameLen = name ? strlen(name) : 0;
    if (nameLen == 0 || nameLen > OathStore::NAME_LEN) {
        LOG_W(TAG, "OATH name empty or too long (max %u)", OathStore::NAME_LEN);
        return false;
    }
    const size_t issuerLen = issuer ? strlen(issuer) : 0;
    if (issuerLen > OathStore::ISSUER_LEN) {
        LOG_W(TAG, "OATH issuer too long (max %u)", OathStore::ISSUER_LEN);
        return false;
    }
    if (type == static_cast<uint8_t>(OathType::CR)) return true;
    size_t idLen = nameLen + (issuerLen > 0 ? issuerLen + 1 : 0);
    if (type == static_cast<uint8_t>(OathType::TOTP) && period != OathStore::DEFAULT_PERIOD) {
        idLen += static_cast<size_t>(snprintf(nullptr, 0, "%lu/", static_cast<unsigned long>(period)));
    }
    if (idLen > OathStore::NAME_LEN) {
        LOG_W(TAG, "OATH issuer and name too long together (max %u)", OathStore::NAME_LEN);
        return false;
    }
    return true;
}

/// Record payload after the R-Memory header, whose name field carries the
/// start of the label for storage listings. `name` and `issuer` hold up to
/// NAME_LEN and ISSUER_LEN characters and are not terminated when full.
#pragma pack(push, 1)
struct OathPayload {
    uint8_t type;
    char name[OathStore::NAME_LEN];
    char issuer[OathStore::ISSUER_LEN];
    uint8_t secret[OathStore::SECRET_LEN];
    uint8_t secretLen;
    uint8_t digits;
    uint32_t period;
    uint64_t counter;
    uint8_t algorithm;
    uint8_t flags;
};
#pragma pack(pop)

/// RAM index of the stored entries without secrets, by logical slot.
struct IndexSlot {
    bool used;
    OathMeta meta;
};
EXT_RAM_BSS_ATTR static IndexSlot s_index[OathStore::MAX_ENTRIES];

/**
 * \brief Copies the fields of an entry except the secret.
 */
static void toMeta(const OathEntry& e, OathMeta* out) {
    out->type = e.type;
    memcpy(out->name, e.name, sizeof(out->name));
    memcpy(out->issuer, e.issuer, sizeof(out->issuer));
    out->algorithm = e.algorithm;
    out->digits = e.digits;
    out->period = e.period;
    out->counter = e.counter;
    out->flags = e.flags;
}

/**
 * \brief Fills an entry from parameters; label and issuer must be validated.
 */
static void fillEntry(OathEntry* e, uint8_t type, const char* name, const char* issuer,
                      const uint8_t* key, uint8_t keyLen, uint8_t digits, uint32_t period,
                      uint8_t algorithm, uint64_t counter, uint8_t flags) {
    memset(e, 0, sizeof(*e));
    e->type = type;
    strncpy(e->name, name, sizeof(e->name) - 1);
    if (issuer) strncpy(e->issuer, issuer, sizeof(e->issuer) - 1);
    memcpy(e->secret, key, keyLen);
    e->secretLen = keyLen;
    e->digits = digits;
    e->period = period;
    e->algorithm = algorithm;
    e->counter = counter;
    e->flags = flags;
}

/**
 * \brief Converts one Base32 character into 5-bit value.
 * \param c Input character.
 * \return Value in range 0..31, or `-1` if invalid.
 */
static int base32CharValue(char c) {
    if (c >= 'A' && c <= 'Z') return c - 'A';
    if (c >= 'a' && c <= 'z') return c - 'a';
    if (c >= '2' && c <= '7') return c - '2' + 26;
    return -1;
}

/**
 * \brief Decodes a Base32 secret into raw bytes.
 *
 * Case-insensitive; whitespace is skipped anywhere, `=` padding is accepted
 * only after the last data character.
 *
 * \param encoded Base32 input string.
 * \param out Output byte buffer.
 * \param outMax Output capacity.
 * \return Number of decoded bytes, or `-1` on error.
 */
static int base32Decode(const char* encoded, uint8_t* out, size_t outMax) {
    if (!encoded || !out) return -1;

    uint32_t buffer = 0;
    int bitsLeft = 0;
    size_t count = 0;
    bool padding = false;

    for (const char* p = encoded; *p; ++p) {
        if (*p == ' ' || *p == '\t' || *p == '\r' || *p == '\n') continue;
        if (*p == '=') {
            padding = true;
            continue;
        }
        int value = base32CharValue(*p);
        if (value < 0 || padding) return -1;
        buffer = (buffer << BASE32_BITS) | static_cast<uint32_t>(value);
        bitsLeft += BASE32_BITS;
        if (bitsLeft >= BYTE_BITS) {
            bitsLeft -= BYTE_BITS;
            if (count >= outMax) return -1;
            out[count++] = static_cast<uint8_t>(buffer >> bitsLeft);
        }
        buffer &= (1u << bitsLeft) - 1u;
    }

    return static_cast<int>(count);
}

/**
 * \brief Decodes a Base32 secret, runs \p use on the bytes and wipes them.
 * \param secretBase32 Base32 secret.
 * \param use Called as `use(secret, secretLen)` for a valid secret.
 * \return Result of \p use, `false` for an invalid secret.
 */
template <typename Use>
static bool withDecodedSecret(const char* secretBase32, Use use) {
    uint8_t secret[OathStore::SECRET_LEN];
    const int secretLen = base32Decode(secretBase32, secret, sizeof(secret));
    const bool ok = secretLen > 0 && use(secret, static_cast<uint8_t>(secretLen));
    if (secretLen <= 0) LOG_E(TAG, "Invalid Base32 secret");
    mbedtls_platform_zeroize(secret, sizeof(secret));
    return ok;
}

/**
 * \brief Reports an account created or deleted by the user to the badge user.
 * \return \p ok.
 */
static bool reportAccount(feedback_op_t op, bool ok) {
    feedback_report(FEEDBACK_SVC_OATH, op, ok ? FEEDBACK_OK : FEEDBACK_FAILED);
    return ok;
}

static const uint32_t POWERS_10[] = {
    1, 10, 100, 1000, 10000, 100000, 1000000, 10000000, 100000000
};

/**
 * \brief Returns singleton OATH store instance.
 * \return Store singleton reference.
 */
OathStore& OathStore::instance() {
    static OathStore inst;
    return inst;
}

/**
 * \brief Configures logical-to-physical slot mapping for OATH entries.
 * \param range Slot range descriptor (RMEM fields are consumed).
 */
void OathStore::setSlotRange(const cdc::core::IModule::SlotRange& range) {
    Lock lock(mutex_);
    slots_.setSlotRange(range);
    indexLoaded_ = false;
}

/**
 * \brief Returns the number of usable logical slots.
 */
uint16_t OathStore::capacity() const {
    uint16_t cap = slots_.capacity();
    return cap < MAX_ENTRIES ? cap : MAX_ENTRIES;
}

/**
 * \brief Reads one record from the chip. Mutex must be held.
 * \param slot Logical slot index.
 * \param out Output entry structure.
 * \return `true` on successful read.
 */
bool OathStore::readRecord(uint16_t slot, OathEntry* out) {
    uint16_t physSlot = 0;
    if (!toPhysicalSlot(slot, &physSlot)) return false;

    auto* se = cdc::hal::getSecureElementInstance();
    if (!se) return false;

    cdc::hal::ISecureElement::RMemHeader header = {};
    uint8_t payloadBuf[sizeof(OathPayload)] = {};
    uint16_t payloadLen = 0;

    auto res = se->rmemReadWithHeader(physSlot, &header, payloadBuf, sizeof(payloadBuf), &payloadLen);
    bool ok = res == cdc::hal::SeResult::OK && header.moduleId == slots_.moduleId();
    if (ok && payloadLen != sizeof(OathPayload)) {
        LOG_W(TAG, "Slot %u payload size mismatch (%u != %u), rejecting",
              physSlot, payloadLen, static_cast<unsigned>(sizeof(OathPayload)));
        ok = false;
    }

    if (ok) {
        const auto* payload = reinterpret_cast<const OathPayload*>(payloadBuf);
        memset(out, 0, sizeof(*out));
        out->type = payload->type;
        memcpy(out->name, payload->name, sizeof(payload->name));
        memcpy(out->issuer, payload->issuer, sizeof(payload->issuer));
        memcpy(out->secret, payload->secret, sizeof(out->secret));
        // Clamp the persisted length to the fixed buffer so a corrupt slot cannot
        // drive an out-of-bounds read in later consumers (e.g. base32Encode).
        out->secretLen = payload->secretLen > sizeof(out->secret)
                             ? static_cast<uint8_t>(sizeof(out->secret))
                             : payload->secretLen;
        out->digits = payload->digits;
        out->period = payload->period;
        out->counter = payload->counter;
        out->algorithm = payload->algorithm;
        out->flags = payload->flags;
    }
    mbedtls_platform_zeroize(payloadBuf, sizeof(payloadBuf));
    return ok;
}

/**
 * \brief Loads the RAM index from the chip once. Mutex must be held.
 * \return `true` when the index is usable.
 */
bool OathStore::loadIndex() {
    if (indexLoaded_) return true;
    if (!slots_.hasSlotRange()) return false;
    memset(s_index, 0, sizeof(s_index));
    unreadable_ = 0;

    auto cb = [](uint16_t physSlot, const cdc::core::TropicStorage::CacheEntry&, void* user) {
        auto* self = static_cast<OathStore*>(user);
        uint16_t logical = 0;
        if (!self->toLogicalSlot(physSlot, &logical)) return;
        OathEntry e = {};
        if (self->readRecord(logical, &e)) {
            s_index[logical].used = true;
            toMeta(e, &s_index[logical].meta);
        } else {
            ++self->unreadable_;
            LOG_W(TAG, "Slot %u unreadable, left out of the index", physSlot);
        }
        mbedtls_platform_zeroize(&e, sizeof(e));
    };
    cdc::core::TropicStorage::instance().forEachSlot(
        slots_.moduleId(), slots_.rmemStart(), slots_.rmemEnd(), cb, this);
    indexLoaded_ = true;
    return true;
}

/**
 * \brief Reads one OATH entry from secure-element storage.
 * \param slot Logical slot index.
 * \param out Output entry structure.
 * \return `true` on successful read.
 */
bool OathStore::readAccount(uint16_t slot, OathEntry* out) {
    if (!out) return false;
    Lock lock(mutex_);
    if (!loadIndex() || slot >= capacity() || !s_index[slot].used) return false;
    return readRecord(slot, out);
}

/**
 * \brief Reads the fields of one entry except the secret from the RAM index.
 */
bool OathStore::readMeta(uint16_t slot, OathMeta* out) {
    if (!out) return false;
    Lock lock(mutex_);
    if (!loadIndex() || slot >= capacity() || !s_index[slot].used) return false;
    *out = s_index[slot].meta;
    return true;
}

/**
 * \brief Writes a record into a logical slot (new or replacing). Mutex must
 *        be held. A slot that holds data is replaced atomically by the HAL.
 *        A CR entry designated for the USB slot takes the designation from
 *        any other entry.
 * \param slot Logical slot index; ignored when \p isNew, a free slot is taken.
 * \param isNew `true` to allocate a free slot.
 * \param entry Fields to store.
 * \return `true` when the chip and the slot cache hold the record.
 */
bool OathStore::writeRecord(uint16_t slot, bool isNew, const OathEntry& entry) {
    auto* se = cdc::hal::getSecureElementInstance();
    if (!se) return false;

    OathPayload payload = {};
    payload.type = entry.type;
    memcpy(payload.name, entry.name, strnlen(entry.name, sizeof(payload.name)));
    memcpy(payload.issuer, entry.issuer, strnlen(entry.issuer, sizeof(payload.issuer)));
    memcpy(payload.secret, entry.secret, entry.secretLen);
    payload.secretLen = entry.secretLen;
    payload.digits = entry.digits;
    payload.period = entry.period;
    payload.counter = entry.counter;
    payload.algorithm = entry.algorithm;
    payload.flags = entry.flags;
    const auto* bytes = reinterpret_cast<const uint8_t*>(&payload);

    auto& storage = cdc::core::TropicStorage::instance();
    uint16_t physSlot = 0;
    bool written = false;
    bool cached = false;
    uint16_t lastPhys = static_cast<uint16_t>(slots_.rmemStart() + capacity() - 1);
    if (isNew) {
        written = cached = storage.addRecord(slots_.moduleId(), slots_.rmemStart(), lastPhys,
                                             entry.name, entry.flags, bytes, sizeof(payload),
                                             &physSlot);
    } else if (toPhysicalSlot(slot, &physSlot)) {
        written = se->rmemWriteWithHeader(physSlot, slots_.moduleId(), entry.name, entry.flags,
                                          bytes, sizeof(payload)) == cdc::hal::SeResult::OK;
        cached = written && storage.writeSlot(slots_.moduleId(), physSlot, entry.name, entry.flags);
    }
    mbedtls_platform_zeroize(&payload, sizeof(payload));

    if (!written) {
        LOG_E(TAG, "Failed to write OATH record");
        return false;
    }
    uint16_t logical = 0;
    if (toLogicalSlot(physSlot, &logical)) {
        if (isNew) clearOwner(logical);
        s_index[logical].used = true;
        toMeta(entry, &s_index[logical].meta);
        if (entry.type == static_cast<uint8_t>(OathType::CR) && (entry.flags & OathFlag::USB_CR_SLOT)) {
            clearUsbCrFlagExcept(logical);
        }
    }
    if (!cached) LOG_E(TAG, "Slot %u written, cache update failed", physSlot);
    return cached;
}

/**
 * \brief Adds a new OATH entry from a Base32 secret.
 * \param type Entry type (`OathType`).
 * \param name Account label.
 * \param issuer Optional issuer text.
 * \param secretBase32 Base32 secret.
 * \param digits Desired output digits.
 * \param period TOTP period in seconds.
 * \param algorithm Hash algorithm identifier.
 * \param counter Initial HOTP counter (ignored for TOTP).
 * \param flags Entry flag bits (`OathFlag`).
 * \return `true` on successful write.
 */
bool OathStore::addAccount(uint8_t type, const char* name, const char* issuer,
                           const char* secretBase32, uint8_t digits, uint32_t period,
                           uint8_t algorithm, uint64_t counter, uint8_t flags) {
    return reportAccount(FEEDBACK_OP_KEY_CREATE,
                         withDecodedSecret(secretBase32, [&](const uint8_t* secret, uint8_t secretLen) {
                             return addEntry(type, name, issuer, secret, secretLen, digits, period,
                                             algorithm, counter, flags);
                         }));
}

/**
 * \brief Checks an entry without storing it.
 * \copydetails OathStore::validateAccount
 */
bool OathStore::validateAccount(uint8_t type, const char* name, const char* issuer,
                                const char* secretBase32, uint8_t digits, uint32_t period,
                                uint8_t algorithm) const {
    if (!validateOathParams(type, digits, period, algorithm)) return false;
    if (!validateNames(type, name, issuer, period)) return false;
    return !secretBase32 || withDecodedSecret(secretBase32, [](const uint8_t*, uint8_t) { return true; });
}

/**
 * \brief Adds a new OATH entry from raw secret bytes.
 * \copydetails OathStore::addAccountRaw
 */
bool OathStore::addAccountRaw(uint8_t type, const char* name, const char* issuer,
                              const uint8_t* key, uint8_t keyLen, uint8_t digits,
                              uint32_t period, uint8_t algorithm, uint64_t counter,
                              uint8_t flags) {
    return reportAccount(FEEDBACK_OP_KEY_CREATE,
                         addEntry(type, name, issuer, key, keyLen, digits, period, algorithm,
                                  counter, flags));
}

/**
 * \brief Restores one entry from a backup.
 * \copydetails OathStore::restoreAccount
 */
bool OathStore::restoreAccount(uint8_t type, const char* name, const char* issuer,
                               const char* secretBase32, uint8_t digits, uint32_t period,
                               uint8_t algorithm, uint64_t counter, uint8_t flags) {
    if (!name) return false;
    struct Key { uint8_t type; const char* name; const char* issuer; } key = { type, name, issuer ? issuer : "" };
    Lock lock(mutex_);
    uint16_t slot = 0;
    const bool exists = findSlot([](const OathMeta& m, const void* ctx) {
        auto* k = static_cast<const Key*>(ctx);
        return m.type == k->type && strcmp(m.name, k->name) == 0 && strcmp(m.issuer, k->issuer) == 0;
    }, &key, &slot);
    return withDecodedSecret(secretBase32, [&](const uint8_t* secret, uint8_t secretLen) {
        return exists ? updateAccountRaw(slot, type, name, issuer, secret, secretLen, digits,
                                         period, algorithm, counter, flags)
                      : addEntry(type, name, issuer, secret, secretLen, digits, period,
                                 algorithm, counter, flags);
    });
}

/**
 * \brief Stores a new entry from raw secret bytes, parameters as
 *        \ref addAccountRaw; not reported.
 */
bool OathStore::addEntry(uint8_t type, const char* name, const char* issuer,
                         const uint8_t* key, uint8_t keyLen, uint8_t digits,
                         uint32_t period, uint8_t algorithm, uint64_t counter,
                         uint8_t flags) {
    if (!key || keyLen == 0 || keyLen > SECRET_LEN) return false;
    if (!validateOathParams(type, digits, period, algorithm)) return false;
    if (!validateNames(type, name, issuer, period)) return false;

    Lock lock(mutex_);
    if (!loadIndex()) return false;
    OathEntry e;
    fillEntry(&e, type, name, issuer, key, keyLen, digits, period, algorithm, counter, flags);
    bool ok = writeRecord(0, true, e);
    mbedtls_platform_zeroize(&e, sizeof(e));
    return ok;
}

/**
 * \brief Updates an existing OATH entry from a Base32 secret.
 * \param slot Logical slot index.
 * \param type Entry type (`OathType`).
 * \param name Account label.
 * \param issuer Optional issuer text.
 * \param secretBase32 Base32 secret.
 * \param digits Desired output digits.
 * \param period TOTP period in seconds.
 * \param algorithm Hash algorithm identifier.
 * \param counter HOTP counter (ignored for TOTP).
 * \param flags Entry flag bits (`OathFlag`).
 * \return `true` on successful update.
 */
bool OathStore::updateAccount(uint16_t slot, uint8_t type, const char* name, const char* issuer,
                              const char* secretBase32, uint8_t digits, uint32_t period,
                              uint8_t algorithm, uint64_t counter, uint8_t flags) {
    return withDecodedSecret(secretBase32, [&](const uint8_t* secret, uint8_t secretLen) {
        return updateAccountRaw(slot, type, name, issuer, secret, secretLen, digits, period,
                                algorithm, counter, flags);
    });
}

/**
 * \brief Replaces an existing entry from raw secret bytes.
 * \copydetails OathStore::updateAccountRaw
 */
bool OathStore::updateAccountRaw(uint16_t slot, uint8_t type, const char* name, const char* issuer,
                                 const uint8_t* key, uint8_t keyLen, uint8_t digits,
                                 uint32_t period, uint8_t algorithm, uint64_t counter,
                                 uint8_t flags) {
    if (!key || keyLen == 0 || keyLen > SECRET_LEN) return false;
    if (!validateOathParams(type, digits, period, algorithm)) return false;
    if (!validateNames(type, name, issuer, period)) return false;

    Lock lock(mutex_);
    if (!loadIndex() || slot >= capacity() || !s_index[slot].used) return false;
    clearOwner(slot);
    OathEntry e;
    fillEntry(&e, type, name, issuer, key, keyLen, digits, period, algorithm, counter, flags);
    bool ok = writeRecord(slot, false, e);
    mbedtls_platform_zeroize(&e, sizeof(e));
    return ok;
}

/**
 * \brief Changes label, issuer and period of an entry.
 * \copydetails OathStore::renameAccount
 */
bool OathStore::renameAccount(uint16_t slot, const char* name, const char* issuer,
                              uint32_t period) {
    Lock lock(mutex_);
    clearOwner(slot);
    OathEntry e = {};
    if (!readAccount(slot, &e)) return false;
    uint32_t newPeriod = e.type == static_cast<uint8_t>(OathType::TOTP) ? period : e.period;
    bool ok = validateOathParams(e.type, e.digits, newPeriod, e.algorithm) &&
              validateNames(e.type, name, issuer, newPeriod);
    if (ok) {
        memset(e.name, 0, sizeof(e.name));
        memset(e.issuer, 0, sizeof(e.issuer));
        strncpy(e.name, name, sizeof(e.name) - 1);
        if (issuer) strncpy(e.issuer, issuer, sizeof(e.issuer) - 1);
        e.period = newPeriod;
        ok = writeRecord(slot, false, e);
    }
    mbedtls_platform_zeroize(&e, sizeof(e));
    return ok;
}

/**
 * \brief Deletes account in logical slot and reports it.
 * \copydetails OathStore::deleteAccount
 */
bool OathStore::deleteAccount(uint16_t slot) {
    return reportAccount(FEEDBACK_OP_KEY_DELETE, eraseEntry(slot));
}

/**
 * \brief Deletes every TOTP and HOTP entry.
 * \copydetails OathStore::deleteOathAccounts
 */
bool OathStore::deleteOathAccounts() {
    Lock lock(mutex_);
    bool ok = true;
    const uint16_t cap = capacity();
    for (uint16_t s = 0; s < cap; s++) {
        OathMeta m = {};
        if (readMeta(s, &m) && m.type != static_cast<uint8_t>(OathType::CR) && !eraseEntry(s)) {
            LOG_E(TAG, "RESET: slot %u not erased", s);
            ok = false;
        }
    }
    return ok;
}

uint16_t OathStore::unreadableSlots() {
    Lock lock(mutex_);
    return loadIndex() ? unreadable_ : 0;
}

/**
 * \brief Erases the entry in a logical slot; not reported.
 * \param slot Logical slot index.
 * \return `true` when the chip record and its cache entry are gone.
 */
bool OathStore::eraseEntry(uint16_t slot) {
    Lock lock(mutex_);
    uint16_t physSlot = 0;
    if (!loadIndex() || !toPhysicalSlot(slot, &physSlot)) return false;
    auto* se = cdc::hal::getSecureElementInstance();
    if (!se) return false;

    if (se->rmemErase(physSlot) != cdc::hal::SeResult::OK) return false;
    s_index[slot].used = false;
    clearOwner(slot);
    return cdc::core::TropicStorage::instance().eraseSlot(slots_.moduleId(), physSlot);
}

/**
 * \brief Computes the masked 31-bit dynamic-truncation value (RFC 4226 §5.3)
 *        for a moving factor, before the digit modulo is applied.
 * \param secret Secret byte buffer.
 * \param secretLen Secret length.
 * \param counter Moving factor (8-byte big-endian HMAC input).
 * \param algorithm Hash algorithm.
 * \param binaryOut Receives the truncated value.
 * \return `true` on success.
 */
bool OathStore::computeTruncated(const uint8_t* secret, size_t secretLen, uint64_t counter,
                                 OathAlgorithm algorithm, uint32_t* binaryOut) const {
    if (!secret || secretLen == 0 || secretLen > SECRET_LEN || !binaryOut) {
        return false;
    }

    uint8_t counterBytes[8];
    uint64_t c = counter;
    for (int i = 7; i >= 0; i--) {
        counterBytes[i] = static_cast<uint8_t>(c & 0xFF);
        c >>= 8;
    }

    uint8_t hmac[MAX_HMAC_LEN] = {};
    size_t hmacLen = 0;
    bool ok = hmacCompute(algorithm, secret, secretLen, counterBytes, 8, hmac, &hmacLen);
    if (ok) {
        int offset = hmac[hmacLen - 1] & 0x0F;
        *binaryOut =
            ((hmac[offset] & 0x7F) << 24) |
            ((hmac[offset + 1] & 0xFF) << 16) |
            ((hmac[offset + 2] & 0xFF) << 8) |
            (hmac[offset + 3] & 0xFF);
    }
    mbedtls_platform_zeroize(hmac, sizeof(hmac));
    return ok;
}

/**
 * \brief YKOATH CALCULATE backend: HMAC for a host challenge.
 * \copydetails OathStore::calculateForChallenge
 */
int OathStore::calculateForChallenge(uint16_t slot, const uint8_t challenge[8],
                                     uint8_t* hmacOut, uint8_t* digitsOut) {
    if (!challenge || !hmacOut) return -1;

    Lock lock(mutex_);
    OathEntry entry = {};
    int result = -1;
    if (readAccount(slot, &entry) && entry.type != static_cast<uint8_t>(OathType::CR)) {
        uint8_t message[8];
        bool ok = true;
        if (entry.type == static_cast<uint8_t>(OathType::HOTP)) {
            uint64_t c = entry.counter;
            for (int i = 7; i >= 0; i--) {
                message[i] = static_cast<uint8_t>(c & 0xFF);
                c >>= 8;
            }
            // Persist the incremented moving factor before releasing the code
            // (RFC 4226: a counter value must never be reused).
            ok = persistCounter(slot, entry, entry.counter + 1);
            if (!ok) LOG_E(TAG, "Failed to persist HOTP counter for slot %u", slot);
        } else {
            memcpy(message, challenge, sizeof(message));
        }
        size_t hmacLen = 0;
        if (ok && hmacCompute(static_cast<OathAlgorithm>(entry.algorithm), entry.secret,
                              entry.secretLen, message, sizeof(message), hmacOut, &hmacLen)) {
            if (digitsOut) *digitsOut = entry.digits;
            result = static_cast<int>(hmacLen);
        }
    }
    mbedtls_platform_zeroize(&entry, sizeof(entry));
    return result;
}

/**
 * \brief Computes HMAC for selected OATH algorithm.
 * \param algo Hash algorithm.
 * \param key HMAC key.
 * \param keyLen Key length.
 * \param data Input data.
 * \param dataLen Data length.
 * \param output Output digest buffer.
 * \param outputLen Optional output length.
 * \return `true` on success.
 */
bool OathStore::hmacCompute(OathAlgorithm algo, const uint8_t* key, size_t keyLen,
                            const uint8_t* data, size_t dataLen,
                            uint8_t* output, size_t* outputLen) const {
    mbedtls_md_type_t mdType;
    size_t expectedLen;

    switch (algo) {
        case OathAlgorithm::SHA256:
            mdType = MBEDTLS_MD_SHA256;
            expectedLen = 32;
            break;
        case OathAlgorithm::SHA512:
            mdType = MBEDTLS_MD_SHA512;
            expectedLen = 64;
            break;
        default:
            mdType = MBEDTLS_MD_SHA1;
            expectedLen = 20;
            break;
    }

    const mbedtls_md_info_t* mdInfo = mbedtls_md_info_from_type(mdType);
    if (!mdInfo) {
        return false;
    }

    int ret = mbedtls_md_hmac(mdInfo, key, keyLen, data, dataLen, output);
    if (ret != 0) {
        return false;
    }

    if (outputLen) {
        *outputLen = expectedLen;
    }
    return true;
}

/**
 * \brief Persists an updated HOTP counter back to the entry's slot.
 * \param slot Logical slot index.
 * \param entry Entry whose stored fields are preserved; its counter is updated.
 * \param counter New counter value to store.
 * \return `true` on successful write.
 */
bool OathStore::persistCounter(uint16_t slot, OathEntry& entry, uint64_t counter) {
    uint64_t previous = entry.counter;
    entry.counter = counter;
    bool ok = writeRecord(slot, false, entry);
    entry.counter = previous;
    return ok;
}

/**
 * \brief Formats a numeric code into \p codeOut with leading zeros.
 * \param code Numeric code value.
 * \param digits Number of digits to pad to.
 * \param codeOut Output text buffer.
 * \param codeOutLen Output buffer size.
 */
static void formatCode(uint32_t code, uint8_t digits, char* codeOut, size_t codeOutLen) {
    snprintf(codeOut, codeOutLen, "%0*lu", static_cast<int>(digits),
             static_cast<unsigned long>(code));
}

/**
 * \brief Generates a formatted code string for an account slot.
 * \param slot Logical slot index.
 * \param codeOut Output text buffer.
 * \param codeOutLen Output buffer size.
 * \return Remaining seconds for the current TOTP step, `0` for HOTP, or `-1`
 *         on failure.
 */
int OathStore::generateCode(uint16_t slot, char* codeOut, size_t codeOutLen) {
    if (!codeOut || codeOutLen == 0) return -1;
    codeOut[0] = '\0';

    Lock lock(mutex_);
    OathEntry account = {};
    if (!readAccount(slot, &account) || account.type == static_cast<uint8_t>(OathType::CR) ||
        account.digits < OATH_DIGITS_MIN || account.digits > OATH_DIGITS_MAX) {
        mbedtls_platform_zeroize(&account, sizeof(account));
        return -1;
    }

    int result = -1;
    uint64_t counter = 0;
    if (account.type == static_cast<uint8_t>(OathType::HOTP)) {
        counter = account.counter;
        // Persist the incremented counter so the next code differs and survives
        // a reboot (RFC 4226 moving factor).
        if (persistCounter(slot, account, counter + 1)) {
            result = 0;
        } else {
            LOG_E(TAG, "Failed to persist HOTP counter for slot %u", slot);
        }
    } else if (isTimeValid()) {
        counter = static_cast<uint64_t>(time(nullptr)) / account.period;
        result = static_cast<int>(timeRemaining(account.period));
    }

    uint32_t binary = 0;
    if (result >= 0 && computeTruncated(account.secret, account.secretLen, counter,
                                        static_cast<OathAlgorithm>(account.algorithm), &binary)) {
        formatCode(binary % POWERS_10[account.digits], account.digits, codeOut, codeOutLen);
    } else {
        result = -1;
    }
    mbedtls_platform_zeroize(&account, sizeof(account));
    return result;
}

/**
 * \brief Renders the HOTP code of a consumed counter value.
 * \copydetails OathStore::hotpCodeAt
 */
int OathStore::hotpCodeAt(uint16_t slot, uint64_t counter, char* codeOut, size_t codeOutLen) {
    if (!codeOut || codeOutLen == 0) return -1;
    codeOut[0] = '\0';

    Lock lock(mutex_);
    OathEntry account = {};
    int result = -1;
    uint32_t binary = 0;
    if (readAccount(slot, &account) && account.type == static_cast<uint8_t>(OathType::HOTP) &&
        account.digits >= OATH_DIGITS_MIN && account.digits <= OATH_DIGITS_MAX &&
        counter < account.counter &&
        computeTruncated(account.secret, account.secretLen, counter,
                         static_cast<OathAlgorithm>(account.algorithm), &binary)) {
        formatCode(binary % POWERS_10[account.digits], account.digits, codeOut, codeOutLen);
        result = 0;
    }
    mbedtls_platform_zeroize(&account, sizeof(account));
    return result;
}

/**
 * \brief Returns seconds remaining in current TOTP time step.
 * \param period TOTP period in seconds.
 * \return Remaining seconds.
 */
uint32_t OathStore::timeRemaining(uint32_t period) const {
    if (period == 0) period = DEFAULT_PERIOD;
    return period - static_cast<uint32_t>(static_cast<uint64_t>(time(nullptr)) % period);
}

/**
 * \brief Returns whether system time is valid for TOTP.
 * \return `true` when the RTC reports the clock as set.
 */
bool OathStore::isTimeValid() const {
    auto* rtc = cdc::hal::getRtcInstance();
    return rtc && rtc->isTimeSet();
}

/**
 * \brief Returns the first logical slot whose index entry matches. Mutex
 *        must be held.
 */
bool OathStore::findSlot(bool (*match)(const OathMeta& meta, const void* ctx), const void* ctx,
                         uint16_t* slotOut) {
    if (!slotOut || !loadIndex()) return false;
    uint16_t cap = capacity();
    for (uint16_t s = 0; s < cap; s++) {
        if (s_index[s].used && match(s_index[s].meta, ctx)) {
            *slotOut = s;
            return true;
        }
    }
    return false;
}

/**
 * \brief Finds the TOTP or HOTP entry with this label and issuer.
 * \copydetails OathStore::findOathAccount
 */
bool OathStore::findOathAccount(const char* name, const char* issuer, uint16_t* slotOut) {
    if (!name) return false;
    struct Key { const char* name; const char* issuer; } key = { name, issuer ? issuer : "" };
    Lock lock(mutex_);
    return findSlot([](const OathMeta& m, const void* ctx) {
        auto* k = static_cast<const Key*>(ctx);
        return m.type != static_cast<uint8_t>(OathType::CR) &&
               strcmp(m.name, k->name) == 0 && strcmp(m.issuer, k->issuer) == 0;
    }, &key, slotOut);
}

/**
 * \brief Returns whether at least one CR entry is stored.
 */
bool OathStore::hasCrEntry() {
    uint16_t slot = 0;
    Lock lock(mutex_);
    return findSlot([](const OathMeta& m, const void*) {
        return m.type == static_cast<uint8_t>(OathType::CR);
    }, nullptr, &slot);
}

/**
 * \brief Computes the raw HMAC challenge-response for a named CR entry.
 *
 * Shares the same HMAC engine as TOTP/HOTP via \ref hmacCompute, but returns
 * the full digest without dynamic truncation. SHA512 is rejected here because
 * neither transport carries it and the unified validator already limits CR to
 * SHA1/SHA256 at write time.
 *
 * \param entryName Account label to look up.
 * \param challenge Challenge bytes.
 * \param clen Challenge length in bytes.
 * \param out Output digest buffer (>= 32 bytes).
 * \param touchRequiredOut Optional; receives the entry's touch-required flag.
 * \return Digest length, or `-1` on failure.
 */
int OathStore::challengeResponse(const char* entryName, const uint8_t* challenge, size_t clen,
                                 uint8_t* out, bool* touchRequiredOut) {
    if (!entryName || !out) return -1;
    if (clen != 0 && !challenge) return -1;

    Lock lock(mutex_);
    uint16_t slot = 0;
    if (!findSlot([](const OathMeta& m, const void* ctx) {
            return m.type == static_cast<uint8_t>(OathType::CR) &&
                   strcmp(m.name, static_cast<const char*>(ctx)) == 0;
        }, entryName, &slot)) {
        return -1;
    }
    return respondFromSlot(slot, challenge, clen, out, touchRequiredOut);
}

/**
 * \brief Computes the raw HMAC challenge-response with the CR entry in a slot.
 *        Mutex must be held.
 * \param slot Logical slot of a CR entry; other parameters and the return
 *        value as \ref challengeResponse.
 */
int OathStore::respondFromSlot(uint16_t slot, const uint8_t* challenge, size_t clen,
                               uint8_t* out, bool* touchRequiredOut) {
    OathEntry entry = {};
    int result = -1;
    if (readAccount(slot, &entry) && entry.secretLen > 0) {
        auto algo = static_cast<OathAlgorithm>(entry.algorithm);
        size_t outLen = 0;
        if ((algo == OathAlgorithm::SHA1 || algo == OathAlgorithm::SHA256) &&
            hmacCompute(algo, entry.secret, entry.secretLen, challenge, clen, out, &outLen)) {
            if (touchRequiredOut) {
                *touchRequiredOut = (entry.flags & OathFlag::TOUCH_REQUIRED) != 0;
            }
            result = static_cast<int>(outLen);
        } else {
            LOG_W(TAG, "CR entry in slot %u failed (algorithm %u)", slot, entry.algorithm);
        }
    }
    mbedtls_platform_zeroize(&entry, sizeof(entry));
    return result;
}

/**
 * \brief Finds the logical slot of the entry flagged as the USB-CR responder.
 * \param slotOut Receives the logical slot index on success.
 * \return `true` if a USB-CR-designated CR entry exists.
 */
bool OathStore::findUsbCrSlot(uint16_t* slotOut) {
    Lock lock(mutex_);
    return findSlot([](const OathMeta& m, const void*) {
        return m.type == static_cast<uint8_t>(OathType::CR) &&
               (m.flags & OathFlag::USB_CR_SLOT) != 0;
    }, nullptr, slotOut);
}

/**
 * \brief Computes the raw HMAC challenge-response for the USB-CR slot entry.
 * \param challenge Challenge bytes.
 * \param clen Challenge length in bytes.
 * \param out Output digest buffer (>= 32 bytes).
 * \param touchRequiredOut Optional; receives the entry's touch-required flag.
 * \return Digest length, or `-1` on failure.
 */
int OathStore::challengeResponseUsbSlot(const uint8_t* challenge, size_t clen,
                                        uint8_t* out, bool* touchRequiredOut) {
    if (!out || (clen != 0 && !challenge)) return -1;

    Lock lock(mutex_);
    uint16_t slot = 0;
    if (!findUsbCrSlot(&slot)) return -1;
    return respondFromSlot(slot, challenge, clen, out, touchRequiredOut);
}

/**
 * \brief Clears the USB-CR-slot flag on every entry except \p keepSlot.
 * \param keepSlot Logical slot to keep designated (`0xFFFF` clears all).
 */
void OathStore::clearUsbCrFlagExcept(uint16_t keepSlot) {
    Lock lock(mutex_);
    if (!loadIndex()) return;
    uint16_t cap = capacity();
    for (uint16_t s = 0; s < cap; s++) {
        if (s == keepSlot || !s_index[s].used ||
            (s_index[s].meta.flags & OathFlag::USB_CR_SLOT) == 0) {
            continue;
        }
        OathEntry entry = {};
        if (readAccount(s, &entry)) {
            entry.flags = static_cast<uint8_t>(entry.flags & ~OathFlag::USB_CR_SLOT);
            if (!writeRecord(s, false, entry)) {
                LOG_E(TAG, "Failed to clear the USB-CR flag of slot %u", s);
            }
        }
        mbedtls_platform_zeroize(&entry, sizeof(entry));
    }
}


// Plugin ownership ------------------------------------------------------------
// NVS namespace of the owner records. Plugins only reach namespaces that start
// with "plg_", so none can write these.
static constexpr const char* OWNER_NAMESPACE = "oath_owner";
static constexpr size_t OWNER_FP_LEN = 8;
static constexpr size_t OWNER_KEY_LEN = 8;  // "s" and up to 5 digits

/// Owner record of one logical slot: the owner id and a fingerprint of the
/// label and issuer the entry had when it was marked.
struct OwnerRecord {
    char owner[OathStore::OWNER_ID_LEN + 1];
    uint8_t fp[OWNER_FP_LEN];
};

static void ownerKey(uint16_t slot, char (&key)[OWNER_KEY_LEN]) {
    snprintf(key, sizeof(key), "s%u", static_cast<unsigned>(slot));
}

/// First OWNER_FP_LEN bytes of SHA-256 over label, a NUL and the issuer.
static void ownerFingerprint(const char* name, const char* issuer, uint8_t (&fp)[OWNER_FP_LEN]) {
    uint8_t digest[32];
    mbedtls_sha256_context ctx;
    mbedtls_sha256_init(&ctx);
    mbedtls_sha256_starts(&ctx, 0);
    mbedtls_sha256_update(&ctx, reinterpret_cast<const uint8_t*>(name), strlen(name) + 1);
    mbedtls_sha256_update(&ctx, reinterpret_cast<const uint8_t*>(issuer), strlen(issuer));
    mbedtls_sha256_finish(&ctx, digest);
    mbedtls_sha256_free(&ctx);
    memcpy(fp, digest, OWNER_FP_LEN);
}

bool OathStore::setOwner(uint16_t slot, const char* owner) {
    if (!owner || strlen(owner) == 0 || strlen(owner) > OWNER_ID_LEN) return false;
    Lock lock(mutex_);
    OathMeta m = {};
    if (!readMeta(slot, &m) || m.type != static_cast<uint8_t>(OathType::TOTP)) return false;
    OwnerRecord rec = {};
    strncpy(rec.owner, owner, OWNER_ID_LEN);
    ownerFingerprint(m.name, m.issuer, rec.fp);
    nvs_handle_t h;
    if (nvs_open(OWNER_NAMESPACE, NVS_READWRITE, &h) != ESP_OK) return false;
    char key[OWNER_KEY_LEN];
    ownerKey(slot, key);
    esp_err_t err = nvs_set_blob(h, key, &rec, sizeof(rec));
    if (err == ESP_OK) err = nvs_commit(h);
    nvs_close(h);
    return err == ESP_OK;
}

bool OathStore::isOwnedBy(uint16_t slot, const char* owner) {
    if (!owner || !*owner) return false;
    Lock lock(mutex_);
    OathMeta m = {};
    if (!readMeta(slot, &m) || m.type != static_cast<uint8_t>(OathType::TOTP)) return false;
    nvs_handle_t h;
    if (nvs_open(OWNER_NAMESPACE, NVS_READONLY, &h) != ESP_OK) return false;
    char key[OWNER_KEY_LEN];
    ownerKey(slot, key);
    OwnerRecord rec = {};
    size_t len = sizeof(rec);
    const esp_err_t err = nvs_get_blob(h, key, &rec, &len);
    nvs_close(h);
    if (err != ESP_OK || len != sizeof(rec)) return false;
    rec.owner[OWNER_ID_LEN] = '\0';
    uint8_t fp[OWNER_FP_LEN];
    ownerFingerprint(m.name, m.issuer, fp);
    return strcmp(rec.owner, owner) == 0 && memcmp(rec.fp, fp, OWNER_FP_LEN) == 0;
}

void OathStore::clearOwners(const char* owner) {
    if (!owner || !*owner) return;
    Lock lock(mutex_);
    const uint16_t cap = capacity();
    for (uint16_t s = 0; s < cap; s++) {
        nvs_handle_t h;
        if (nvs_open(OWNER_NAMESPACE, NVS_READONLY, &h) != ESP_OK) return;
        char key[OWNER_KEY_LEN];
        ownerKey(s, key);
        OwnerRecord rec = {};
        size_t len = sizeof(rec);
        const bool found = nvs_get_blob(h, key, &rec, &len) == ESP_OK && len == sizeof(rec);
        nvs_close(h);
        rec.owner[OWNER_ID_LEN] = '\0';
        if (found && strcmp(rec.owner, owner) == 0) clearOwner(s);
    }
}

/// Ends the ownership of the entry in \p slot; called by every change and
/// deletion of an entry, before it is written.
void OathStore::clearOwner(uint16_t slot) {
    nvs_handle_t h;
    if (nvs_open(OWNER_NAMESPACE, NVS_READWRITE, &h) != ESP_OK) return;
    char key[OWNER_KEY_LEN];
    ownerKey(slot, key);
    if (nvs_erase_key(h, key) == ESP_OK) nvs_commit(h);
    nvs_close(h);
}

} // namespace cdc::mod_2fa
