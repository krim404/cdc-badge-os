#pragma once

#include "cdc_core/IModule.h"
#include "cdc_core/SlotManager.h"
#include <cstdint>
#include <cstddef>
#include <ctime>
#include <mutex>

namespace cdc::mod_2fa {

/**
 * \brief Hash algorithm used by an OATH entry's HMAC engine.
 */
enum class OathAlgorithm : uint8_t {
    SHA1 = 0,
    SHA256 = 1,
    SHA512 = 2
};

/**
 * \brief OATH entry type discriminator.
 */
enum class OathType : uint8_t {
    TOTP = 0,
    HOTP = 1,
    CR = 2
};

/**
 * \brief Per-entry flag bits stored in `OathEntry::flags`.
 */
namespace OathFlag {
    /// Require an on-device confirmation before a code or CR response is released.
    constexpr uint8_t TOUCH_REQUIRED = 0x01;
    /// Designate this CR entry as the USB OTP-HID slot-2 responder.
    constexpr uint8_t USB_CR_SLOT = 0x02;
}

/// Longest account label, the YKOATH credential name limit. The YKOATH name of
/// a TOTP or HOTP entry (`[period/]issuer:label`) must fit it as well.
constexpr uint8_t OATH_NAME_LEN = 64;
/// Usable issuer length.
constexpr uint8_t OATH_ISSUER_LEN = 32;

/**
 * \brief OATH entry fields without the secret.
 */
struct OathMeta {
    uint8_t type;                     ///< OathType discriminator.
    char name[OATH_NAME_LEN + 1];     ///< Account label.
    char issuer[OATH_ISSUER_LEN + 1]; ///< Optional issuer text.
    uint8_t algorithm;                ///< OathAlgorithm value.
    uint8_t digits;                   ///< Output digit count (TOTP/HOTP).
    uint32_t period;                  ///< TOTP step in seconds (TOTP only).
    uint64_t counter;                 ///< Moving factor (HOTP only).
    uint8_t flags;                    ///< OathFlag bits.
};

/**
 * \brief Unified OATH credential record (TOTP, HOTP and CR).
 */
struct OathEntry {
    uint8_t type;                     ///< OathType discriminator.
    char name[OATH_NAME_LEN + 1];     ///< Account label.
    char issuer[OATH_ISSUER_LEN + 1]; ///< Optional issuer text.
    uint8_t secret[64];               ///< Raw HMAC key.
    uint8_t secretLen;                ///< Valid bytes in \ref secret.
    uint8_t algorithm;                ///< OathAlgorithm value.
    uint8_t digits;                   ///< Output digit count (TOTP/HOTP).
    uint32_t period;                  ///< TOTP step in seconds (TOTP only).
    uint64_t counter;                 ///< Moving factor (HOTP only).
    uint8_t flags;                    ///< OathFlag bits.
};

/**
 * \brief OATH credential store on TROPIC01 R-Memory.
 *
 * Keeps the fields of every entry except the secret in a RAM index that is
 * loaded from the chip on first use and updated with every write, so listing
 * and lookups do not read the chip. Every public method is serialised by one
 * recursive mutex; the CCID worker and the main task both call in.
 */
class OathStore {
public:
    static constexpr uint8_t NAME_LEN = OATH_NAME_LEN;
    static constexpr uint8_t ISSUER_LEN = OATH_ISSUER_LEN;
    static constexpr uint8_t SECRET_LEN = 64;
    static constexpr uint8_t DEFAULT_DIGITS = 6;
    static constexpr uint32_t DEFAULT_PERIOD = 30;
    /// Largest HMAC output (SHA-512) returned by \ref calculateForChallenge.
    static constexpr uint8_t MAX_HMAC_LEN = 64;
    /// Entries the RAM index holds; slots beyond it are not used.
    static constexpr uint16_t MAX_ENTRIES = 100;

    /**
     * \brief Reads one entry including its secret from the chip.
     * \param slot Logical slot index.
     * \param out Receives the entry; the caller wipes it after use.
     * \return `true` on success.
     */
    bool readAccount(uint16_t slot, OathEntry* out);

    /**
     * \brief Reads the fields of one entry except the secret from the RAM index.
     * \param slot Logical slot index.
     * \param out Receives the fields.
     * \return `true` if the slot holds an entry.
     */
    bool readMeta(uint16_t slot, OathMeta* out);

    /**
     * \brief Adds a new OATH entry from a Base32 secret and reports the
     *        outcome to the badge user (cdc_core/feedback_report.h).
     */
    bool addAccount(uint8_t type, const char* name, const char* issuer,
                    const char* secretBase32, uint8_t digits, uint32_t period,
                    uint8_t algorithm, uint64_t counter, uint8_t flags = 0);

    /**
     * \brief Checks an entry for \ref addAccount without storing it: type,
     *        digits, period, algorithm, label and issuer lengths and, unless
     *        \p secretBase32 is `nullptr`, the Base32 secret.
     * \return `true` when \ref addAccount would accept the fields.
     */
    bool validateAccount(uint8_t type, const char* name, const char* issuer,
                         const char* secretBase32, uint8_t digits, uint32_t period,
                         uint8_t algorithm) const;

    /**
     * \brief Adds a new OATH entry from raw secret bytes.
     *
     * Same semantics as \ref addAccount, but takes the HMAC key directly
     * (YKOATH PUT delivers key bytes, not Base32).
     *
     * \param key Raw HMAC key.
     * \param keyLen Key length (1..SECRET_LEN).
     */
    bool addAccountRaw(uint8_t type, const char* name, const char* issuer,
                       const uint8_t* key, uint8_t keyLen, uint8_t digits,
                       uint32_t period, uint8_t algorithm, uint64_t counter,
                       uint8_t flags = 0);

    /**
     * \brief YKOATH CALCULATE: HMAC over the challenge, before truncation.
     *
     * TOTP: HMACs the host-supplied 8-byte big-endian challenge (time step
     * computed by the host). HOTP: ignores the challenge, consumes the
     * internal moving counter and persists the increment before the HMAC is
     * returned. CR entries are rejected (not part of the YKOATH surface).
     *
     * \param slot Logical slot index.
     * \param challenge 8-byte big-endian challenge from the host.
     * \param hmacOut Receives the HMAC, at least \ref MAX_HMAC_LEN bytes.
     * \param digitsOut Receives the entry's digit count.
     * \return HMAC length (20, 32 or 64), or `-1` on failure.
     */
    int calculateForChallenge(uint16_t slot, const uint8_t challenge[8],
                              uint8_t* hmacOut, uint8_t* digitsOut);
    bool updateAccount(uint16_t slot, uint8_t type, const char* name, const char* issuer,
                       const char* secretBase32, uint8_t digits, uint32_t period,
                       uint8_t algorithm, uint64_t counter, uint8_t flags = 0);

    /**
     * \brief Replaces the entry in \p slot from raw secret bytes, in one
     *        record write. Parameters as \ref addAccountRaw.
     */
    bool updateAccountRaw(uint16_t slot, uint8_t type, const char* name, const char* issuer,
                          const uint8_t* key, uint8_t keyLen, uint8_t digits,
                          uint32_t period, uint8_t algorithm, uint64_t counter,
                          uint8_t flags = 0);

    /**
     * \brief Changes label, issuer and period of an entry; the secret, type,
     *        counter and flags stay.
     * \param slot Logical slot index.
     * \param name New account label.
     * \param issuer New issuer, `nullptr` for none.
     * \param period New TOTP period (ignored for other types).
     * \return `true` on success.
     */
    bool renameAccount(uint16_t slot, const char* name, const char* issuer, uint32_t period);
    /**
     * \brief Deletes the entry in \p slot and reports the outcome to the
     *        badge user (cdc_core/feedback_report.h).
     * \param slot Logical slot index.
     * \return `true` when the chip record and its cache entry are gone.
     */
    bool deleteAccount(uint16_t slot);

    /**
     * \brief YKOATH RESET: deletes every TOTP and HOTP entry; CR entries
     *        stay. Not reported per entry; the reset reports itself.
     * \return `true` when every such entry is gone.
     */
    bool deleteOathAccounts();

    /// \brief Slots that hold data the last index build could not read. They
    ///        are in no list and deleteOathAccounts() leaves them.
    uint16_t unreadableSlots();

    /**
     * \brief Restores one entry from a backup: replaces the entry with this
     *        type, label and issuer or adds one. Parameters as
     *        \ref addAccount. Not reported; the backup import reports itself.
     * \return `true` on success.
     */
    bool restoreAccount(uint8_t type, const char* name, const char* issuer,
                        const char* secretBase32, uint8_t digits, uint32_t period,
                        uint8_t algorithm, uint64_t counter, uint8_t flags);

    /**
     * \brief Computes the raw HMAC challenge-response for a CR entry by name.
     *
     * Looks up the CR entry with that label and computes the full untruncated
     * `HMAC(secret, challenge)` using the entry's algorithm. No dynamic
     * truncation is applied (unlike TOTP/HOTP).
     *
     * \param entryName Account label to look up.
     * \param challenge Challenge bytes.
     * \param clen Challenge length in bytes.
     * \param out Output buffer for the digest (must hold at least 32 bytes).
     * \param touchRequiredOut Optional; receives the entry's touch-required flag.
     * \return Response length (20 for SHA1, 32 for SHA256), or `-1` on failure
     *         or when no CR entry has that name.
     */
    int challengeResponse(const char* entryName, const uint8_t* challenge, size_t clen,
                          uint8_t* out, bool* touchRequiredOut = nullptr);

    /**
     * \brief Computes the raw HMAC challenge-response for the USB-CR slot entry.
     *
     * Resolves the single CR entry flagged \ref OathFlag::USB_CR_SLOT (the
     * designated YubiKey slot-2 responder for the USB OTP-HID transport) and
     * computes its untruncated `HMAC(secret, challenge)`. No touch gate is
     * applied here; the caller withholds the response until confirmed.
     *
     * \param challenge Challenge bytes.
     * \param clen Challenge length in bytes.
     * \param out Output buffer for the digest (must hold at least 32 bytes).
     * \param touchRequiredOut Optional; receives the entry's touch-required flag.
     * \return Response length (20 for SHA1, 32 for SHA256), or `-1` when no
     *         entry is designated or computation fails.
     */
    int challengeResponseUsbSlot(const uint8_t* challenge, size_t clen, uint8_t* out,
                                 bool* touchRequiredOut = nullptr);

    /**
     * \brief Finds the logical slot of the CR entry flagged as the USB-CR slot.
     * \param slotOut Receives the logical slot index on success.
     * \return `true` if a USB-CR-designated entry exists.
     */
    bool findUsbCrSlot(uint16_t* slotOut);

    /**
     * \brief Returns whether at least one CR entry is stored.
     */
    bool hasCrEntry();

    /**
     * \brief Clears the USB-CR-slot flag on every entry except \p keepSlot.
     *
     * Enforces the "exactly one USB-CR responder" invariant: storing a
     * designated entry demotes any previously designated one.
     *
     * \param keepSlot Logical slot to keep designated (use `0xFFFF` to clear all).
     */
    void clearUsbCrFlagExcept(uint16_t keepSlot);

    /**
     * \brief Finds the TOTP or HOTP entry with this label and issuer.
     * \param name Account label.
     * \param issuer Issuer, `nullptr` or empty for none.
     * \param slotOut Receives the logical slot index on success.
     * \return `true` if such an entry exists. CR entries never match.
     */
    bool findOathAccount(const char* name, const char* issuer, uint16_t* slotOut);

    /**
     * \brief Renders the current code for an entry into \p codeOut.
     *
     * For TOTP this uses the wall-clock time step; for HOTP it consumes and
     * persists the moving counter (incremented and written back to the slot).
     *
     * \param slot Logical slot index.
     * \param codeOut Output buffer (must hold at least 9 bytes for 8-digit codes).
     * \param codeOutLen Size of \p codeOut in bytes.
     * \return Remaining seconds in the current TOTP step, `0` for HOTP, or `-1`
     *         on failure.
     */
    int generateCode(uint16_t slot, char* codeOut, size_t codeOutLen);

    /**
     * \brief Renders the HOTP code of an already consumed counter value with
     *        the stored secret, without changing the moving counter.
     *
     * \param slot Logical slot index of a HOTP entry.
     * \param counter Counter value below the stored moving counter.
     * \param codeOut Output buffer (must hold at least 9 bytes for 8-digit codes).
     * \param codeOutLen Size of \p codeOut in bytes.
     * \return `0` on success, `-1` for no HOTP entry, a counter not yet
     *         consumed or a failure.
     */
    int hotpCodeAt(uint16_t slot, uint64_t counter, char* codeOut, size_t codeOutLen);

    /**
     * \brief Returns whether the clock is good enough for TOTP
     *        (\ref cdc::hal::IRtc::isTimeSet).
     */
    bool isTimeValid() const;
    uint32_t timeRemaining(uint32_t period) const;

    static OathStore& instance();

    /// Longest owner id (a plugin id) \ref setOwner stores.
    static constexpr size_t OWNER_ID_LEN = 32;

    /**
     * \brief Marks the TOTP entry in \p slot as owned by \p owner (a plugin
     *        id), which may then list, change and delete it through the plugin
     *        host API. Any other change or deletion of the entry ends the
     *        ownership.
     * \return `true` when stored.
     */
    bool setOwner(uint16_t slot, const char* owner);

    /**
     * \brief True when \p owner owns the TOTP entry in \p slot and its label
     *        and issuer are still those it was marked with.
     */
    bool isOwnedBy(uint16_t slot, const char* owner);

    /// \brief Ends the ownership of every entry \p owner owns.
    void clearOwners(const char* owner);

    void setSlotRange(const cdc::core::IModule::SlotRange& range);
    uint16_t capacity() const;
    bool toPhysicalSlot(uint16_t logicalIndex, uint16_t* slotOut) const {
        return logicalIndex < capacity() && slots_.toPhysicalSlot(logicalIndex, slotOut);
    }
    bool toLogicalSlot(uint16_t slot, uint16_t* logicalIndexOut) const {
        uint16_t logical = 0;
        if (!slots_.toLogicalSlot(slot, &logical) || logical >= capacity()) return false;
        *logicalIndexOut = logical;
        return true;
    }
    bool hasSlotRange() const { return slots_.hasSlotRange(); }
    uint8_t moduleId() const { return slots_.moduleId(); }
    uint16_t rmemStart() const { return slots_.rmemStart(); }
    uint16_t rmemEnd() const { return slots_.rmemEnd(); }

private:
    OathStore() = default;

    bool readRecord(uint16_t slot, OathEntry* out);
    bool loadIndex();
    bool findSlot(bool (*match)(const OathMeta& meta, const void* ctx), const void* ctx,
                  uint16_t* slotOut);
    bool writeRecord(uint16_t slot, bool isNew, const OathEntry& entry);
    void clearOwner(uint16_t slot);
    bool addEntry(uint8_t type, const char* name, const char* issuer,
                  const uint8_t* key, uint8_t keyLen, uint8_t digits,
                  uint32_t period, uint8_t algorithm, uint64_t counter, uint8_t flags);
    bool eraseEntry(uint16_t slot);
    bool computeTruncated(const uint8_t* secret, size_t secretLen, uint64_t counter,
                          OathAlgorithm algorithm, uint32_t* binaryOut) const;
    bool hmacCompute(OathAlgorithm algo, const uint8_t* key, size_t keyLen,
                     const uint8_t* data, size_t dataLen,
                     uint8_t* output, size_t* outputLen) const;
    bool persistCounter(uint16_t slot, OathEntry& entry, uint64_t counter);
    int respondFromSlot(uint16_t slot, const uint8_t* challenge, size_t clen, uint8_t* out,
                        bool* touchRequiredOut);

    cdc::core::SlotManager slots_;
    std::recursive_mutex mutex_;
    bool indexLoaded_ = false;
    uint16_t unreadable_ = 0;
};

} // namespace cdc::mod_2fa
