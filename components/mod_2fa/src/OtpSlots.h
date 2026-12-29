/**
 * \file OtpSlots.h
 * \brief The two slots of the Yubico OTP application.
 */
#pragma once

#include "cdc_core/IKeyboardProvider.h"
#include "cdc_core/KeyStore.h"

#include <cstddef>
#include <cstdint>
#include <mutex>

namespace cdc::mod_2fa {

/// What a slot holds, told apart by the flags of its configuration.
enum class OtpKind : uint8_t { EMPTY, YUBICO_OTP, HOTP, STATIC_PASSWORD, HMAC_CHALLENGE, OTP_CHALLENGE };

/**
 * \brief Key sequence of one slot, ready for core::IKeyboardProvider::typeKeys().
 *
 * Characters go through the host layout, the scan codes of a static password
 * as they are.
 */
struct OtpTicket {
    /// Tab, reference string, 16 bytes in hex, tab, pause, 32 characters, tab, pause, Enter.
    static constexpr size_t MAX_KEYS = 1 + 16 + 32 + 2 + 32 + 2 + 1;
    core::IKeyboardProvider::TypedKey keys[MAX_KEYS];
    size_t count = 0;
    uint16_t pacingMs = 0;  ///< Added to the delay between keys.

    OtpTicket() = default;
    ~OtpTicket();
    OtpTicket(const OtpTicket&) = delete;
    OtpTicket& operator=(const OtpTicket&) = delete;
};

/**
 * \brief Stores and uses the 52-byte slot configurations of the Yubico OTP
 *        protocol (yubikit yubiotp.py, yubikey-personalization ykdef.h).
 *
 * Both slots are one sealed record of the key store, so a swap or a counter
 * step is stored completely or not at all. A record that does not open counts
 * as two empty slots; the next write replaces it.
 *
 * No value repeats after a restart: the usage counter of Yubico OTP goes up in
 * the record before the first OTP since the start of the badge (the session
 * counter in RAM covers the following ones), the HOTP counter before every
 * code.
 *
 * Not supported: static tickets (CFGFLAG_STATIC_TICKET), which no command of
 * ykman writes.
 *
 * Safe to call from any task with a stack in internal RAM.
 */
class OtpSlots {
public:
    static constexpr uint8_t COUNT = 2;
    static constexpr size_t CONFIG_LEN = 52;
    static constexpr size_t ACCESS_CODE_LEN = 6;
    static constexpr size_t HMAC_CHALLENGE_LEN = 64;
    static constexpr size_t HMAC_LEN = 20;
    static constexpr size_t OTP_CHALLENGE_LEN = 6;
    static constexpr size_t OTP_LEN = 16;

    enum class Result : uint8_t {
        OK,
        MALFORMED,     ///< Not a configuration, or of a kind the badge does not have.
        ACCESS_CODE,   ///< Wrong access code, or slot 1 protects slot 2.
        NOT_ALLOWED,   ///< No update allowed, slot dormant, usage counter at its end.
        NOT_CONFIGURED,///< Slot empty or of another kind.
        UNAVAILABLE,   ///< No badge PIN set, so the key store has no key.
        FULL,
        FAILED         ///< Storage, random or crypto error.
    };

    OtpSlots() = default;
    static OtpSlots& instance();

    // Without `commit` write(), update() and swap() only check whether the change is allowed.

    /** \brief Replaces a slot; a configuration of zeros empties it. */
    [[nodiscard]] Result write(uint8_t slot, const uint8_t config[CONFIG_LEN], const uint8_t access[ACCESS_CODE_LEN],
                               bool commit);
    /** \brief Replaces the access code and the flags an update may change; key and counter stay. */
    [[nodiscard]] Result update(uint8_t slot, const uint8_t config[CONFIG_LEN], const uint8_t access[ACCESS_CODE_LEN],
                                bool commit);
    /** \brief Exchanges the slots with their counters; \p access has to open both. */
    [[nodiscard]] Result swap(const uint8_t access[ACCESS_CODE_LEN], bool commit);

    /** \brief HMAC-SHA1 of a 64-byte challenge; its padding is removed when the slot asks for it.
     *         \p touch receives whether the key that answered needs a confirmation on the badge. */
    [[nodiscard]] Result hmac(uint8_t slot, const uint8_t challenge[HMAC_CHALLENGE_LEN], uint8_t out[HMAC_LEN],
                              bool* touch = nullptr);
    /** \brief Encrypted Yubico OTP block with the challenge XORed into the private ID. */
    [[nodiscard]] Result otpChallenge(uint8_t slot, const uint8_t challenge[OTP_CHALLENGE_LEN], uint8_t out[OTP_LEN]);
    /** \brief Generates what the slot types and stores its counter first. */
    [[nodiscard]] Result ticket(uint8_t slot, OtpTicket& out);

    OtpKind kind(uint8_t slot);
    /** \brief Whether a challenge to the slot needs a confirmation on the badge. */
    bool challengeNeedsTouch(uint8_t slot);
    /** \brief Touch level of the status structure: slots in use, slots used by touch, inverted LED. */
    uint8_t touchLevel();
    /** \brief Whether the last read found a record it could not use; the next change replaces it. */
    bool unreadable();

    /** \brief Empties both slots without asking for an access code. */
    bool reset();

private:
    struct Slot {
        uint8_t config[CONFIG_LEN];
        uint32_t counter;  ///< Yubico OTP: usage counter of the last OTP. HOTP: next moving factor.
    };
    struct Record {
        Slot slots[COUNT];
        ~Record();
    };
    /// Flags and session state in RAM; no secrets.
    struct Info {
        OtpKind kind;
        uint8_t ext;
        uint8_t cfg;
    };
    struct Session {
        bool started;   ///< The stored usage counter belongs to this start of the badge.
        uint8_t uses;   ///< Session counter of the last OTP.
    };

    Result load(Record& record);
    Result save(const Record& record);
    void refreshInfo(const Record& record);
    Info info(uint8_t slot);
    /** \brief Reads the record and checks that \p slot is in use as \p kind and not dormant. */
    Result open(Record& record, uint8_t slot, OtpKind kind);
    Result nextOtp(Record& record, uint8_t slot, const uint8_t* challenge, uint8_t out[OTP_LEN]);
    static bool writable(const Record& record, uint8_t slot, const uint8_t* access);

    std::mutex mutex_;
    bool infoValid_ = false;
    bool unreadable_ = false;
    Info info_[COUNT] = {};
    Session session_[COUNT] = {};
};

}  // namespace cdc::mod_2fa
