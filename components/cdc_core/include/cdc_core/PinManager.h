#pragma once

#include <atomic>
#include <cstdint>
#include <cstddef>
#include <mutex>

namespace cdc::core {

/**
 * PIN Manager - Manages all device PINs
 *
 * Storage:
 * - TROPIC01 R-Memory slot 0 holds a random 32-byte device secret. It is
 *   written once when the first badge PIN is set and never rewritten.
 * - NVS namespace "pin", key "record" holds the PIN record as one blob
 *   (one NVS write, so a reset leaves either the old or the new record).
 *   Every verifier is an HMAC-SHA256 with the device secret, so the record
 *   alone does not allow checking a PIN guess:
 *   [Badge Verifier]  (32) - HMAC-SHA256(device secret, LEFT(SHA256(PIN), 16))
 *   [Badge Retries]   (1)  - Remaining attempts in the current window
 *   [Badge Lockouts]  (1)  - Consecutive lockouts; scales the recovery timer
 *   [PW1 Salt]        (8)  - Random salt for User PIN
 *   [PW3 Salt]        (8)  - Random salt for Admin PIN
 *   [PW1 Verifier]    (32) - HMAC-SHA256(device secret, S2K(User PIN, PW1 salt))
 *   [PW3 Verifier]    (32) - HMAC-SHA256(device secret, S2K(Admin PIN, PW3 salt))
 *   [PW1 Retries]     (1)  - Remaining attempts (smartcard-style, no recovery)
 *   [PW3 Retries]     (1)  - Remaining attempts (smartcard-style, no recovery)
 *   [Duress Set]      (1)  - 0x00 not set, 0x01 set (self-destruct armed)
 *   [Duress Salt]     (8)  - Random salt for duress PIN
 *   [Duress Verifier] (32) - HMAC-SHA256(device secret, S2K(duress PIN, duress salt))
 *   [Remote Retries]  (1)  - Remaining remote badge PIN attempts
 *   [PW1 Length]      (1)  - Length of the PW1 reference (cleartext PIN or KDF-DO pre-hash)
 *   [PW3 Length]      (1)  - Length of the PW3 reference
 *   [Badge Length]    (1)  - Digits of the badge PIN
 *   [Badge Change]    (1)  - 0x01 while a badge PIN change is required (CTAP2 forcePINChange)
 *   [Badge Minimum]   (1)  - Minimum digits of a new badge PIN (CTAP2 minPINLength)
 *   Only while one of them differs from MAX_RETRIES (setPwRetryLimits()):
 *   [PW1 Limit]       (1)  - Attempts PW1 gets when its counter is restored
 *   [RC Limit]        (1)  - The same for the OpenPGP Resetting Code
 *   [PW3 Limit]       (1)  - The same for PW3
 *
 * States (see init()):
 * - slot 0 empty: not provisioned. No badge PIN exists; the first one is set
 *   with setInitialBadgePin(). There is no default badge PIN.
 * - secret and record readable: ready.
 * - anything else (chip unreachable, secret unreadable, record missing or
 *   unreadable): locked. Every PIN is blocked and nothing is written; a
 *   locked state caused by the record only clears with a full wipe.
 *
 * Every attempt is persisted before the comparison, for the badge PIN and
 * for PW1/PW3, so a reset cannot hide a wrong guess. The counters sit in
 * plain flash: whoever can write the flash can reset them. A setter or retry
 * reset whose change cannot be stored fails and leaves the RAM state as stored.
 * The record is not written while the supply cannot carry the write
 * (hal::IPowerManager::isWriteSafe()): every attempt and change then fails
 * without a comparison and without touching a counter.
 *
 * Thread safety: the keypad and shell (main task), CTAP2 (fido2 task) and
 * OpenPGP/PIV (usbd task) share the instance. Every public method holds one
 * recursive mutex for its whole run, including the secure-element and NVS
 * accesses it makes.
 *
 * Badge PIN: every attempt names its input (PinInput) and counts on the
 * counter of that input only.
 * - Keypad: three attempts per window. The last wrong attempt records a
 *   lockout and starts the recovery timer (also at boot while no attempt is
 *   left), whose length doubles with every recorded lockout (see
 *   lockoutDurationMs). On expiry the window is restored to MAX_RETRIES and
 *   stored; only a correct keypad PIN clears the lockout count.
 * - Remote (serial console, PIV, CTAP2 ClientPIN): MAX_RETRIES attempts, no
 *   timer. An exhausted remote counter refuses remote input until the next
 *   correct keypad PIN, which restores both counters; a correct remote PIN
 *   restores only the remote counter. Remote attempts never touch the keypad
 *   counter. Remote input is also refused while the keypad counter is empty.
 *
 * PW1/PW3: smartcard semantics; reaching zero is terminal until an admin
 * reset. Their number of attempts is MAX_RETRIES unless setPwRetryLimits()
 * changed it.
 *
 * OpenPGP defaults set when the badge is provisioned:
 * - OpenPGP PW1 (User): "123456" (min 6 digits)
 * - OpenPGP PW3 (Admin): "12345678" (min 8 digits)
 */
class PinManager {
public:
    // PIN constraints
    static constexpr uint8_t BADGE_PIN_MIN = 4;
    static constexpr uint8_t BADGE_PIN_MAX = 8;
    static constexpr uint8_t PW1_MIN = 6;
    static constexpr uint8_t PW3_MIN = 8;
    static constexpr uint8_t PIN_MAX = 16;      // longest cleartext PW1/PW3
    static constexpr uint8_t PW_REF_MAX = 64;   // longest PW1/PW3 reference: a SHA-512 KDF-DO pre-hash
    static constexpr uint8_t MAX_RETRIES = 3;   // attempts per badge window; default of PW1, PW3
    static constexpr uint8_t PW_RETRY_LIMIT_MAX = 99;  // largest limit setPwRetryLimits() takes

    // Storage
    static constexpr uint16_t RMEM_SLOT_DEVICE_SECRET = 0;
    static constexpr uint8_t DEVICE_SECRET_SIZE = 32;
    static constexpr const char* NVS_NAMESPACE = "pin";
    static constexpr const char* NVS_KEY_RECORD = "record";

    // Hash sizes
    static constexpr uint8_t BADGE_HASH_SIZE = 16;  // LEFT(SHA256, 16)
    static constexpr uint8_t VERIFIER_SIZE = 32;    // HMAC-SHA256
    static constexpr uint8_t KDF_HASH_SIZE = 32;    // Full SHA256
    static constexpr uint8_t SALT_SIZE = 8;

    // KDF parameters (OpenPGP spec)
    static constexpr uint8_t KDF_ITERSALTED_S2K = 0x03;
    static constexpr uint8_t HASH_SHA256 = 0x08;
    static constexpr uint32_t DEFAULT_ITERATIONS = 100000;

    // OpenPGP defaults
    static constexpr const char* DEFAULT_PW1 = "123456";
    static constexpr const char* DEFAULT_PW3 = "12345678";

    static PinManager& instance();

    /**
     * \brief Determines the storage state from slot 0 and the NVS record.
     *
     * A locked state is evaluated again by the next call of any method that
     * needs the record.
     *
     * \return `true` when the state is known (ready or not provisioned),
     *         `false` while locked.
     */
    bool init();

    // === Badge/FIDO2 PIN ===
    /** \brief Where a badge PIN attempt was entered; selects its retry counter. */
    enum class PinInput : uint8_t {
        KEYPAD,   ///< the badge's own keypad
        REMOTE    ///< a host: serial console, PIV, CTAP2 ClientPIN
    };

    /**
     * \brief Verifies a badge PIN through the retry counter of its input.
     * \param pin Candidate PIN.
     * \param input Where the PIN was entered.
     * \return `true` if the PIN matches and the input is not blocked.
     */
    bool verifyBadgePin(const char* pin, PinInput input);

    /**
     * \brief Changes the badge PIN. The only way to replace an existing badge PIN.
     *
     * Verifies the current PIN through the retry counter of `input`, then
     * stores the verifier of the new PIN.
     * Reports the outcome as FEEDBACK_SVC_BADGE / FEEDBACK_OP_CHANGE_PIN.
     *
     * \param currentPin Current badge PIN.
     * \param newPin New badge PIN (4-8 digits, at least the minimum-length floor,
     *               distinct from the duress PIN; while a change is required,
     *               distinct from the current PIN).
     * \param input Where the PINs were entered.
     * \return `true` if the new PIN is stored.
     */
    bool changeBadgePin(const char* currentPin, const char* newPin, PinInput input);

    /**
     * \brief changeBadgePin() with the current PIN given as its hash (CTAP2 changePIN).
     * \param currentPinHash LEFT(SHA256(current PIN), 16).
     * \param newPin New badge PIN, same rules as changeBadgePin().
     * \param input Where the PINs were entered.
     * \return `true` if the new PIN is stored.
     */
    bool changeBadgePin(const uint8_t* currentPinHash, const char* newPin, PinInput input);

    /**
     * \brief Checks the format of a new badge PIN (length, digits, duress).
     * \param pin Candidate PIN.
     * \return `true` if acceptable.
     */
    bool isValidNewBadgePin(const char* pin) const;

    /**
     * \brief Checks length and digits of a new badge PIN, not the duress PIN.
     *
     * The check an input path may run before the current PIN is verified.
     * \param pin Candidate PIN.
     * \return `true` if the format is acceptable.
     */
    bool isBadgePinFormat(const char* pin) const;

    /**
     * \brief Sets the first badge PIN of a badge that is not provisioned.
     *
     * Writes the PIN record (with the OpenPGP default PINs) to NVS, then the
     * new device secret to R-Memory slot 0. An interruption leaves either a
     * badge that is not provisioned or a ready badge with the new PIN.
     * Reports the outcome as FEEDBACK_SVC_BADGE / FEEDBACK_OP_CHANGE_PIN.
     *
     * \param newPin New badge PIN (4-8 digits, at least the minimum-length floor).
     * \return `true` if the badge is provisioned with this PIN.
     */
    bool setInitialBadgePin(const char* newPin);

    /**
     * \brief Verifies a badge PIN hash through the retry counter of its input.
     * \param hashIn Candidate LEFT(SHA256(PIN), 16) hash.
     * \param input Where the PIN was entered.
     * \return `true` if the hash matches and the input is not blocked.
     */
    bool verifyBadgePinHashCounted(const uint8_t* hashIn, PinInput input);

    /**
     * \brief Number of wrong badge PINs since boot, over every input path (RAM, wraps).
     *
     * State derived from an earlier PIN exchange compares it to notice a wrong
     * attempt made elsewhere.
     */
    uint32_t badgeMismatchCount() const { return badgeMismatches_.load(); }

    /**
     * \brief Number of badge PINs verified by comparison since boot (RAM, wraps).
     *
     * Tells a refused new PIN, whose current PIN matched, from an attempt that
     * was never compared.
     */
    uint32_t badgeMatchCount() const { return badgeMatches_.load(); }

    /**
     * \brief Number of badge PINs stored since boot, the first one included (RAM, wraps).
     *
     * State derived from an earlier PIN exchange compares it to notice a
     * change made elsewhere.
     */
    uint32_t badgePinChangeCount() const { return badgeChanges_.load(); }
    uint8_t getBadgeRetries() const;
    /** \brief `true` while no keypad attempt is left (recovery timer or locked storage). */
    bool isBadgeBlocked() const;

    /** \brief Why keypad entry of the badge PIN is refused. */
    enum class BadgeBlock : uint8_t {
        NONE,         ///< entry open (or badge not provisioned)
        TIMER,        ///< no attempt left, the recovery timer restores them
        RECORD_LOST,  ///< PIN record missing or unreadable: only a full wipe clears it
        UNAVAILABLE   ///< chip unreachable or device secret unreadable: the next PIN call tries again
    };

    /** \brief Reason of isBadgeBlocked(), for the PIN entry display. */
    BadgeBlock getBadgeBlock() const;

    /** \brief Remaining remote badge PIN attempts until the next correct keypad PIN. */
    uint8_t getRemoteRetries() const;

    /** \brief `true` while remote badge PIN input is refused (remote or keypad counter empty). */
    bool isRemoteBlocked() const;

    // === CTAP2 forcePINChange ===
    /** \brief Digits of the current badge PIN; 0 on a badge that is not provisioned. */
    uint8_t badgePinLength() const;

    /**
     * \brief `true` while the badge PIN must be changed before CTAP2 issues a
     *        pinUvAuthToken. Every badge PIN change clears it.
     */
    bool isBadgePinChangeRequired() const;

    /**
     * \brief Sets or clears the required badge PIN change and stores it.
     * \param required New state.
     * \return `true` when the state is stored (or already had this value).
     */
    bool setBadgePinChangeRequired(bool required);

    // === Minimum badge PIN length (CTAP2 minPINLength), stored in the PIN record ===
    /**
     * \brief Sets the minimum length of every new badge PIN, from every input.
     *
     * A ready badge stores the minimum and the resulting change requirement in
     * one record write. A badge that is not provisioned holds the minimum in
     * RAM; the first PIN must meet it and stores it with the record.
     *
     * \param minLen New minimum; clamped into `[BADGE_PIN_MIN, BADGE_PIN_MAX]`.
     * \param requireChange Also require a badge PIN change. A current PIN
     *        shorter than `minLen` requires one in any case.
     * \return `true` when stored (or held, while not provisioned); `false`
     *         while locked or when the record cannot be stored.
     */
    bool setMinPinLengthFloor(uint8_t minLen, bool requireChange);
    uint8_t minPinLengthFloor() const;

    // === Lockout Timer ===
    // The recovery window doubles with every consecutive lockout. The count is
    // persisted in the NVS record; a correct PIN clears it.
    static constexpr uint32_t LOCKOUT_BASE_MS = 60000;  // 60 seconds
    static constexpr uint8_t LOCKOUT_MAX_SHIFT = 10;    // cap: 60 s * 1024 (~17 h)

    /**
     * \brief Recovery window for a given consecutive-lockout count.
     * \param lockoutCount Consecutive lockouts recorded so far (0 behaves like 1).
     * \return Lockout duration in milliseconds.
     */
    static constexpr uint32_t lockoutDurationMs(uint8_t lockoutCount) {
        uint8_t shift = lockoutCount > 0 ? static_cast<uint8_t>(lockoutCount - 1) : 0;
        if (shift > LOCKOUT_MAX_SHIFT) shift = LOCKOUT_MAX_SHIFT;
        return LOCKOUT_BASE_MS << shift;
    }
    uint8_t getBadgeLockoutCount() const;
    void startLockout();
    uint32_t getLockoutRemainingMs() const;
    bool isLockoutActive() const;

    /**
     * \brief Clears expired lockout state and stores the restored retry window.
     *
     * Call this from non-const contexts to perform the lazy state update
     * that `isLockoutActive()` only observes.
     */
    void checkAndResetExpiredLockout();

    // === OpenPGP PW1 (User PIN) ===
    // The setters return `true` only once the new PIN is stored.
    // The stored reference length is the split point of CHANGE REFERENCE DATA.
    bool verifyPW1(const char* pin);
    bool changePW1(const char* currentPin, const char* newPin);
    bool setPW1(const char* newPin);
    /** \brief Compares a PIN with PW1 without touching the retry counter. */
    bool matchesPW1(const char* pin) const;
    uint8_t getPW1Retries() const;
    bool isPW1Blocked() const;
    void resetPW1Retries();
    /** \brief Length of the stored PW1 reference in bytes. */
    uint8_t getPW1Length() const;

    // OpenPGP KDF-DO path: PW1 reference is a host-supplied pre-hash (binary,
    // may contain NUL bytes, up to 64 bytes). Same stored format and retry
    // semantics as the cleartext path; only the input differs.
    bool verifyPW1Raw(const uint8_t* data, size_t len);
    bool setPW1Raw(const uint8_t* data, size_t len);

    // === OpenPGP PW3 (Admin PIN) ===
    bool verifyPW3(const char* pin);
    bool changePW3(const char* currentPin, const char* newPin);
    bool setPW3(const char* newPin);
    /** \brief Compares a PIN with PW3 without touching the retry counter. */
    bool matchesPW3(const char* pin) const;
    uint8_t getPW3Retries() const;
    bool isPW3Blocked() const;
    void resetPW3Retries();
    /** \brief Length of the stored PW3 reference in bytes. */
    uint8_t getPW3Length() const;

    /// OpenPGP KDF-DO path: PW3 reference is a host-supplied pre-hash.
    bool verifyPW3Raw(const uint8_t* data, size_t len);
    bool setPW3Raw(const uint8_t* data, size_t len);

    /**
     * \brief Sets the attempts of PW1, the OpenPGP Resetting Code and PW3 and
     *        gives PW1 and PW3 that many. The Resetting Code counts in the
     *        OpenPGP card state; only its limit is kept here.
     * \param pw1 1 to PW_RETRY_LIMIT_MAX, as are \p rc and \p pw3.
     * \return `true` if limits and counters are stored.
     */
    bool setPwRetryLimits(uint8_t pw1, uint8_t rc, uint8_t pw3);
    /** \brief Attempts of the OpenPGP Resetting Code. */
    uint8_t getResetCodeRetryLimit() const;

    /**
     * \brief Number of stored PW1/PW3 changes since boot (RAM, wraps).
     *
     * An access status derived from an earlier PW1/PW3 verification compares
     * it to notice a change made elsewhere.
     */
    uint32_t pwChangeCount() const { return pwChanges_.load(); }

    // === Duress / Self-Destruct PIN (optional, default NOT set) ===
    /**
     * \brief Sets the duress PIN, arming the self-destruct trigger.
     *
     * The duress PIN must be distinct from the current badge PIN so the
     * unlock path can tell them apart unambiguously. Setting it again
     * overwrites the previous duress PIN.
     * Reports the outcome as FEEDBACK_SVC_BADGE / FEEDBACK_OP_CHANGE_PIN.
     *
     * \param pin Candidate duress PIN (4-8 digits).
     * \return `true` if set and stored; `false` on invalid format, if equal
     *         to the current badge PIN or if the record cannot be stored.
     */
    bool setDuressPin(const char* pin);

    /**
     * \brief Clears the duress PIN, disarming the self-destruct trigger.
     *
     * Reports the outcome as FEEDBACK_SVC_BADGE / FEEDBACK_OP_CHANGE_PIN.
     * \return `true` if no duress PIN is armed or the record was updated.
     */
    bool clearDuressPin();

    /** \brief Returns whether a duress PIN is currently armed. */
    bool hasDuressPin() const;

    /**
     * \brief Constant-time check whether a candidate matches the duress PIN.
     * \param pin Candidate PIN string.
     * \return `true` if a duress PIN is set and the candidate matches it.
     */
    bool isDuressPin(const char* pin) const;

    /** \brief What a PIN sent by a computer matched. */
    enum class RemotePin : uint8_t { NONE, BADGE, DURESS };

    /**
     * \brief Checks a PIN from the serial console against the badge PIN, then
     *        the duress PIN.
     *
     * The duress PIN is compared only after a wrong remote attempt was stored,
     * so a computer cannot try more PINs than the remote counter allows.
     */
    RemotePin verifyRemotePin(const char* pin);

    // === KDF Parameters (for OpenPGP KDF-DO) ===
    uint8_t getKdfAlgorithm() const { return KDF_ITERSALTED_S2K; }
    uint8_t getHashAlgorithm() const { return HASH_SHA256; }

    // === Status ===
    /** \brief Returns `false` only on a badge that is not provisioned (slot 0 empty). */
    bool isPinSet() const;
    /** \brief `true` while locked by a missing or unreadable PIN record: only a full wipe clears it. */
    bool isWipeRequired() const;
    bool isStorageAvailable() const;
    /** \brief `true` while the last PIN record write was refused because the battery is too low. */
    bool isBatteryTooLowToStore() const;

    /**
     * \brief Derives a storage key from the device secret with HKDF-SHA-256.
     *
     * The key changes with the device secret, so a full wipe makes everything
     * sealed with it unreadable.
     * \param info Purpose of the key; each purpose gets an own key.
     * \param keyOut Output, 32 bytes; the caller wipes it.
     * \return `false` without a readable device secret; `keyOut` is then unusable.
     */
    bool deriveStorageKey(const char* info, uint8_t* keyOut) const;

    /**
     * \brief Computes the verifier of a smartcard PIN: S2K hash with `salt`,
     *        then HMAC-SHA256 with the device secret.
     *
     * PW1 and PW3 use it, and applets that keep an own PIN record.
     * \param data PIN bytes, at most PW_REF_MAX.
     * \param salt SALT_SIZE random bytes.
     * \param verifierOut Output, VERIFIER_SIZE bytes.
     * \return `false` if the device secret cannot be read.
     */
    bool computeKdfVerifier(const uint8_t* data, size_t len, const uint8_t* salt,
                            uint8_t* verifierOut) const;

private:
    PinManager() = default;

    static constexpr uint16_t RECORD_SIZE = 163;       ///< With default retry limits.
    static constexpr uint16_t RECORD_SIZE_LIMITS = RECORD_SIZE + 3;

    /** \brief Held by every public method; private methods expect it held. */
    mutable std::recursive_mutex mutex_;

    /** \brief Storage state, see the class description. */
    enum class State : uint8_t {
        LOCKED,
        UNPROVISIONED,
        READY
    };
    State state_ = State::LOCKED;
    bool recordLost_ = false;   // locked because the record is missing or unreadable
    bool writeRefusedLowBattery_ = false;  // result of the last writeRecord() supply check

    // Badge/FIDO2 (retry window and lockout count are persisted)
    uint8_t badgeVerifier_[VERIFIER_SIZE] = {};
    uint8_t badgeRetries_ = MAX_RETRIES;
    uint8_t badgeLockoutCount_ = 0;
    uint8_t remoteRetries_ = MAX_RETRIES;
    uint8_t minPinFloor_  = BADGE_PIN_MIN;
    std::atomic<uint32_t> badgeMismatches_{0};
    std::atomic<uint32_t> badgeMatches_{0};
    std::atomic<uint32_t> badgeChanges_{0};
    uint8_t badgeLen_ = 0;
    bool badgeChangeRequired_ = false;

    // OpenPGP KDF data
    uint8_t pw1Salt_[SALT_SIZE] = {};
    uint8_t pw3Salt_[SALT_SIZE] = {};
    uint8_t pw1Verifier_[VERIFIER_SIZE] = {};
    uint8_t pw3Verifier_[VERIFIER_SIZE] = {};
    uint8_t pw1Retries_ = MAX_RETRIES;
    uint8_t pw3Retries_ = MAX_RETRIES;
    uint8_t pw1Limit_ = MAX_RETRIES;
    uint8_t rcLimit_ = MAX_RETRIES;
    uint8_t pw3Limit_ = MAX_RETRIES;
    uint8_t pw1Len_ = 0;
    uint8_t pw3Len_ = 0;
    std::atomic<uint32_t> pwChanges_{0};

    // Duress / self-destruct PIN (optional, default not set). Same verifier
    // construction as PW1/PW3.
    bool    duressSet_ = false;
    uint8_t duressSalt_[SALT_SIZE] = {};
    uint8_t duressVerifier_[VERIFIER_SIZE] = {};

    // Mirrors of the PW1/PW3 retries currently persisted. Updated by
    // writeRecord() after a successful write. Used to skip redundant writes
    // when the in-RAM state already matches the stored value.
    uint8_t persistedPw1Retries_  = MAX_RETRIES;
    uint8_t persistedPw3Retries_  = MAX_RETRIES;

    // Badge recovery timer (RAM only). Runs from boot while no attempt is
    // left and after every transition of badgeRetries_ to zero, for
    // lockoutDurationMs(count). On expiry badgeRetries_ is restored to
    // MAX_RETRIES and stored; the lockout count stays until a correct PIN
    // clears it.
    uint32_t lockoutStartMs_ = 0;
    bool lockoutActive_ = false;

    /** \brief Runs init() again while locked. \return `true` when ready. */
    bool ensureReady();

    /** \brief changeBadgePin() without the feedback report. */
    bool storeBadgePin(const uint8_t* currentPinHash, const char* newPin, PinInput input);

    /** \brief setInitialBadgePin() without the feedback report. */
    bool provisionBadgePin(const char* newPin);

    /** \brief setDuressPin() without the feedback report. */
    bool armDuressPin(const char* pin);

    /** \brief clearDuressPin() without the feedback report. */
    bool disarmDuressPin();

    /** \brief Enters the locked state: every retry counter reads zero. */
    void enterLocked();

    /** \brief Loads the NVS record into RAM. \return `false` if missing or unreadable. */
    bool readRecord();

    /** \brief Stores the RAM state as the NVS record. \return `true` if committed. */
    bool writeRecord();

    /** \brief `true` while every PW1, RC and PW3 limit is MAX_RETRIES. */
    bool defaultPwLimits() const;

    /** \brief writeRecord() for a ready badge; refuses in any other state. */
    bool saveToStorage();

    /**
     * \brief Stores a change of the RAM state. If it cannot be stored, the RAM
     *        state is reloaded from the stored record (locked if unreadable).
     * \return `true` if the change is stored.
     */
    bool commitChange();

    /**
     * \brief Reads the device secret from slot 0.
     * \param secret Output, DEVICE_SECRET_SIZE bytes; wiped by the caller in any case.
     */
    bool readDeviceSecret(uint8_t* secret) const;

    /**
     * \brief Computes a verifier with the device secret from slot 0.
     * \param pinHash LEFT(SHA256(PIN), 16) or an S2K hash.
     * \param hashLen Length of `pinHash`.
     * \param verifierOut Output, VERIFIER_SIZE bytes.
     * \return `false` if the secret cannot be read.
     */
    bool computeVerifier(const uint8_t* pinHash, size_t hashLen, uint8_t* verifierOut) const;

    /** \brief Constant-time check of `data` against an S2K verifier. */
    bool matchesKdfVerifier(const uint8_t* data, size_t len, const uint8_t* salt,
                            const uint8_t* verifier) const;

    /**
     * \brief Replaces salt and verifier for a new S2K PIN; both stay unchanged
     *        if the verifier cannot be computed.
     */
    bool replaceKdfVerifier(const uint8_t* data, size_t len, uint8_t* salt, uint8_t* verifier);

    // Badge hash: LEFT(SHA256(PIN), 16)
    static bool computeBadgeHash(const char* pin, uint8_t* hashOut);

    // OpenPGP KDF hash: SHA256 iterated with salt
    bool computeKdfHash(const char* pin, const uint8_t* salt, uint8_t* hashOut) const;
    // Length-aware variant accepting binary input (NUL-safe, up to 64 bytes),
    // used by the KDF-DO pre-hashed PIN path.
    bool computeKdfHash(const uint8_t* data, size_t len, const uint8_t* salt,
                        uint8_t* hashOut) const;

    bool compareHash(const uint8_t* h1, const uint8_t* h2, size_t len) const;
    void generateSalt(uint8_t* salt);
    bool loadDefaults(const uint8_t* secret);

    /**
     * \brief Identifies the PIN slot operated on by `verifyPin()`.
     */
    enum class PinSlot : uint8_t {
        PW1,
        PW3
    };

    /**
     * \brief Cleartext verification for the PW1/PW3 slots through verifyPinRaw().
     * \param slot Target PIN slot.
     * \param pin Candidate PIN string.
     * \return `true` if PIN matches the stored hash.
     */
    bool verifyPin(PinSlot slot, const char* pin);

    /**
     * \brief Binary-input verification for the PW1/PW3 slots (KDF-DO path).
     * \param slot PW1 or PW3.
     * \param data Candidate pre-hash bytes.
     * \param len Candidate length (1..64).
     * \return `true` if the value matches the stored reference.
     */
    bool verifyPinRaw(PinSlot slot, const uint8_t* data, size_t len);
};

} // namespace cdc::core
