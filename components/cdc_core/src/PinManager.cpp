/**
 * PinManager Implementation
 *
 * Device secret in TROPIC01 R-Memory slot 0, PIN record in NVS.
 * Combined record for Badge/FIDO2 and OpenPGP PINs.
 */

#include "cdc_core/PinManager.h"
#include "cdc_core/Crypto.h"
#include "cdc_core/DebugProbe.h"
#include "cdc_core/feature_flags.h"
#include "cdc_core/feedback_report.h"
#include "cdc_hal/IPowerManager.h"
#include "cdc_hal/ISecureElement.h"
#include "cdc_log.h"
#include "mbedtls/platform_util.h"
#include "esp_random.h"
#include "esp_timer.h"
#include "nvs.h"
#include <cstring>
#include <initializer_list>

static const char* TAG = "PinManager";

namespace cdc::core {

/**
 * \brief Computes a verifier HMAC-SHA256(secret, pinHash).
 * \param secret Device secret, DEVICE_SECRET_SIZE bytes.
 * \param pinHash Badge hash or S2K hash of the PIN.
 * \param hashLen Length of `pinHash`.
 * \param verifierOut Output, VERIFIER_SIZE bytes.
 * \return `true` on success.
 */
static bool hmacVerifier(const uint8_t* secret, const uint8_t* pinHash, size_t hashLen,
                         uint8_t* verifierOut) {
    return crypto::hmac(crypto::Hash::Sha256, secret, PinManager::DEVICE_SECRET_SIZE,
                        pinHash, hashLen, verifierOut);
}

/**
 * \brief Returns singleton PIN manager instance.
 * \return Singleton reference.
 */
PinManager& PinManager::instance() {
    static PinManager instance;
    return instance;
}

bool PinManager::init() {
    std::lock_guard<std::recursive_mutex> lock(mutex_);
    if (state_ != State::LOCKED) return true;
    recordLost_ = false;

    hal::ISecureElement* se = hal::getSecureElementInstance();
    if (!se) {
        LOG_E(TAG, "No secure element - PINs blocked");
        enterLocked();
        return false;
    }

    uint8_t secret[DEVICE_SECRET_SIZE];
    uint16_t len = 0;
    hal::SeResult result = se->rmemRead(RMEM_SLOT_DEVICE_SECRET, secret, sizeof(secret), &len);
    mbedtls_platform_zeroize(secret, sizeof(secret));
    if (result == hal::SeResult::SLOT_EMPTY) {
        LOG_I(TAG, "Badge not provisioned (no device secret)");
        state_ = State::UNPROVISIONED;
        return true;
    }
    if (result != hal::SeResult::OK || len != DEVICE_SECRET_SIZE) {
        LOG_E(TAG, "Device secret unreadable (err=%d len=%u) - PINs blocked",
              static_cast<int>(result), len);
        enterLocked();
        return false;
    }
    if (!readRecord()) {
        LOG_E(TAG, "PIN record missing or unreadable - PINs blocked until a wipe");
        recordLost_ = true;
        enterLocked();
        return false;
    }

    state_ = State::READY;
    if (badgeRetries_ == 0) {
        startLockout();
    }
    LOG_I(TAG, "PIN record loaded: badge retries=%u lockouts=%u remote=%u, PW1=%u PW3=%u retries",
          badgeRetries_, badgeLockoutCount_, remoteRetries_, pw1Retries_, pw3Retries_);
    return true;
}

bool PinManager::ensureReady() {
    if (state_ == State::LOCKED) {
        init();
    }
    return state_ == State::READY;
}

void PinManager::enterLocked() {
    state_ = State::LOCKED;
    badgeRetries_ = 0;
    remoteRetries_ = 0;
    pw1Retries_ = 0;
    pw3Retries_ = 0;
    duressSet_ = false;
    lockoutActive_ = false;
}

/**
 * \brief Loads the initial record of a newly provisioned badge: full retry
 *        windows, OpenPGP default PINs, no duress PIN.
 * \param secret Device secret the verifiers are bound to.
 * \return `true` if the PW1/PW3 verifiers were computed.
 */
bool PinManager::loadDefaults(const uint8_t* secret) {
    badgeRetries_ = MAX_RETRIES;
    badgeLockoutCount_ = 0;
    remoteRetries_ = MAX_RETRIES;
    lockoutActive_ = false;

    // Generate random salts
    generateSalt(pw1Salt_);
    generateSalt(pw3Salt_);

    uint8_t hash[KDF_HASH_SIZE];
    const bool ok = computeKdfHash(DEFAULT_PW1, pw1Salt_, hash) &&
                    hmacVerifier(secret, hash, KDF_HASH_SIZE, pw1Verifier_) &&
                    computeKdfHash(DEFAULT_PW3, pw3Salt_, hash) &&
                    hmacVerifier(secret, hash, KDF_HASH_SIZE, pw3Verifier_);
    mbedtls_platform_zeroize(hash, sizeof(hash));

    pw1Limit_ = rcLimit_ = pw3Limit_ = MAX_RETRIES;
    pw1Retries_ = pw1Limit_;
    pw3Retries_ = pw3Limit_;
    pw1Len_ = static_cast<uint8_t>(strlen(DEFAULT_PW1));
    pw3Len_ = static_cast<uint8_t>(strlen(DEFAULT_PW3));

    // Duress PIN is opt-in: defaults leave it disarmed.
    duressSet_ = false;
    memset(duressSalt_, 0, sizeof(duressSalt_));
    memset(duressVerifier_, 0, sizeof(duressVerifier_));
    return ok;
}

/**
 * \brief Fills a salt buffer using secure-element RNG or ESP fallback RNG.
 * \param salt Output salt buffer.
 */
void PinManager::generateSalt(uint8_t* salt) {
    // Try to get random from SE, fallback to ESP random
    hal::ISecureElement* se = hal::getSecureElementInstance();
    if (se && se->isSessionActive() && se->getRandom(salt, SALT_SIZE)) {
        return;
    }
    // Fallback to ESP32 RNG
    esp_fill_random(salt, SALT_SIZE);
}

/**
 * \brief Returns whether secure storage access is currently available.
 * \return `true` when secure-element session is active.
 */
bool PinManager::isStorageAvailable() const {
    hal::ISecureElement* se = hal::getSecureElementInstance();
    return se && se->isSessionActive();
}

bool PinManager::readRecord() {
    nvs_handle_t handle = 0;
    esp_err_t err = nvs_open(NVS_NAMESPACE, NVS_READONLY, &handle);
    uint8_t data[RECORD_SIZE_LIMITS];
    size_t len = sizeof(data);
    if (err == ESP_OK) {
        err = nvs_get_blob(handle, NVS_KEY_RECORD, data, &len);
        nvs_close(handle);
    }
    if (err != ESP_OK || (len != RECORD_SIZE && len != RECORD_SIZE_LIMITS)) {
        mbedtls_platform_zeroize(data, sizeof(data));
        LOG_E(TAG, "PIN record read failed (err=0x%x len=%u)",
              static_cast<unsigned>(err), static_cast<unsigned>(len));
        return false;
    }

    size_t pos = 0;
    memcpy(badgeVerifier_, &data[pos], VERIFIER_SIZE);
    pos += VERIFIER_SIZE;
    badgeRetries_ = data[pos++];
    badgeLockoutCount_ = data[pos++];

    memcpy(pw1Salt_, &data[pos], SALT_SIZE);
    pos += SALT_SIZE;
    memcpy(pw3Salt_, &data[pos], SALT_SIZE);
    pos += SALT_SIZE;
    memcpy(pw1Verifier_, &data[pos], KDF_HASH_SIZE);
    pos += KDF_HASH_SIZE;
    memcpy(pw3Verifier_, &data[pos], KDF_HASH_SIZE);
    pos += KDF_HASH_SIZE;
    pw1Retries_ = data[pos++];
    pw3Retries_ = data[pos++];

    const uint8_t duressFlag = data[pos++];
    duressSet_ = (duressFlag != 0);
    memcpy(duressSalt_, &data[pos], SALT_SIZE);
    pos += SALT_SIZE;
    memcpy(duressVerifier_, &data[pos], KDF_HASH_SIZE);
    pos += KDF_HASH_SIZE;
    remoteRetries_ = data[pos++];
    pw1Len_ = data[pos++];
    pw3Len_ = data[pos++];
    badgeLen_ = data[pos++];
    const uint8_t changeFlag = data[pos++];
    badgeChangeRequired_ = (changeFlag != 0);
    minPinFloor_ = data[pos++];
    const bool limits = len == RECORD_SIZE_LIMITS;
    pw1Limit_ = limits ? data[pos++] : MAX_RETRIES;
    rcLimit_ = limits ? data[pos++] : MAX_RETRIES;
    pw3Limit_ = limits ? data[pos++] : MAX_RETRIES;
    mbedtls_platform_zeroize(data, sizeof(data));

    auto limitValid = [](uint8_t limit) { return limit > 0 && limit <= PW_RETRY_LIMIT_MAX; };
    if (badgeRetries_ > MAX_RETRIES || remoteRetries_ > MAX_RETRIES || !limitValid(pw1Limit_) ||
        !limitValid(rcLimit_) || !limitValid(pw3Limit_) || pw1Retries_ > pw1Limit_ ||
        pw3Retries_ > pw3Limit_ || duressFlag > 1 || pw1Len_ < PW1_MIN || pw1Len_ > PW_REF_MAX ||
        pw3Len_ < PW3_MIN || pw3Len_ > PW_REF_MAX || badgeLen_ < BADGE_PIN_MIN ||
        badgeLen_ > BADGE_PIN_MAX || changeFlag > 1 || minPinFloor_ < BADGE_PIN_MIN ||
        minPinFloor_ > BADGE_PIN_MAX) {
        LOG_E(TAG, "PIN record holds invalid values");
        return false;
    }

    persistedPw1Retries_ = pw1Retries_;
    persistedPw3Retries_ = pw3Retries_;
    return true;
}

bool PinManager::defaultPwLimits() const {
    return pw1Limit_ == MAX_RETRIES && rcLimit_ == MAX_RETRIES && pw3Limit_ == MAX_RETRIES;
}

bool PinManager::writeRecord() {
    writeRefusedLowBattery_ = !hal::getPowerManagerInstance()->isWriteSafe();
    if (writeRefusedLowBattery_) {
        LOG_W(TAG, "Battery too low - PIN record write refused");
        return false;
    }

    uint8_t data[RECORD_SIZE_LIMITS];
    size_t pos = 0;

    memcpy(&data[pos], badgeVerifier_, VERIFIER_SIZE);
    pos += VERIFIER_SIZE;
    data[pos++] = badgeRetries_;
    data[pos++] = badgeLockoutCount_;

    memcpy(&data[pos], pw1Salt_, SALT_SIZE);
    pos += SALT_SIZE;
    memcpy(&data[pos], pw3Salt_, SALT_SIZE);
    pos += SALT_SIZE;
    memcpy(&data[pos], pw1Verifier_, KDF_HASH_SIZE);
    pos += KDF_HASH_SIZE;
    memcpy(&data[pos], pw3Verifier_, KDF_HASH_SIZE);
    pos += KDF_HASH_SIZE;
    data[pos++] = pw1Retries_;
    data[pos++] = pw3Retries_;

    data[pos++] = duressSet_ ? 0x01 : 0x00;
    memcpy(&data[pos], duressSalt_, SALT_SIZE);
    pos += SALT_SIZE;
    memcpy(&data[pos], duressVerifier_, KDF_HASH_SIZE);
    pos += KDF_HASH_SIZE;
    data[pos++] = remoteRetries_;
    data[pos++] = pw1Len_;
    data[pos++] = pw3Len_;
    data[pos++] = badgeLen_;
    data[pos++] = badgeChangeRequired_ ? 0x01 : 0x00;
    data[pos++] = minPinFloor_;
    const uint16_t size = defaultPwLimits() ? RECORD_SIZE : RECORD_SIZE_LIMITS;
    if (size == RECORD_SIZE_LIMITS) {
        data[pos++] = pw1Limit_;
        data[pos++] = rcLimit_;
        data[pos++] = pw3Limit_;
    }

    if (pos != size) {
        mbedtls_platform_zeroize(data, sizeof(data));
        LOG_E(TAG, "Record size mismatch (built=%zu, expected=%u)", pos, size);
        return false;
    }

    CDC_DBG_SPAN("pin_record_write");
    nvs_handle_t handle = 0;
    esp_err_t err = nvs_open(NVS_NAMESPACE, NVS_READWRITE, &handle);
    if (err == ESP_OK) {
        err = nvs_set_blob(handle, NVS_KEY_RECORD, data, size);
        if (err == ESP_OK) {
            err = nvs_commit(handle);
        }
        nvs_close(handle);
    }
    mbedtls_platform_zeroize(data, sizeof(data));
    if (err != ESP_OK) {
        LOG_E(TAG, "PIN record write failed (err=0x%x)", static_cast<unsigned>(err));
        return false;
    }

    persistedPw1Retries_ = pw1Retries_;
    persistedPw3Retries_ = pw3Retries_;
    return true;
}

bool PinManager::saveToStorage() {
    if (state_ != State::READY) {
        LOG_E(TAG, "PIN record not loaded - write refused");
        return false;
    }
    return writeRecord();
}

bool PinManager::commitChange() {
    if (saveToStorage()) return true;
    if (!readRecord()) {
        enterLocked();
    } else if (badgeRetries_ == 0 && !lockoutActive_) {
        startLockout();
    }
    return false;
}

bool PinManager::readDeviceSecret(uint8_t* secret) const {
    hal::ISecureElement* se = hal::getSecureElementInstance();
    if (!se) return false;

    uint16_t len = 0;
    const bool ok =
        se->rmemRead(RMEM_SLOT_DEVICE_SECRET, secret, DEVICE_SECRET_SIZE, &len) == hal::SeResult::OK &&
        len == DEVICE_SECRET_SIZE;
    if (!ok) {
        LOG_E(TAG, "Device secret unreadable");
    }
    return ok;
}

bool PinManager::computeVerifier(const uint8_t* pinHash, size_t hashLen,
                                 uint8_t* verifierOut) const {
    uint8_t secret[DEVICE_SECRET_SIZE];
    const bool ok = readDeviceSecret(secret) && hmacVerifier(secret, pinHash, hashLen, verifierOut);
    mbedtls_platform_zeroize(secret, sizeof(secret));
    return ok;
}

bool PinManager::deriveStorageKey(const char* info, uint8_t* keyOut) const {
    std::lock_guard<std::recursive_mutex> lock(mutex_);
    uint8_t secret[DEVICE_SECRET_SIZE];
    const bool ok = readDeviceSecret(secret) &&
                    crypto::hkdfSha256(nullptr, 0, secret, sizeof(secret),
                                       reinterpret_cast<const uint8_t*>(info), strlen(info),
                                       keyOut, crypto::SHA256_LEN);
    mbedtls_platform_zeroize(secret, sizeof(secret));
    return ok;
}

bool PinManager::computeKdfVerifier(const uint8_t* data, size_t len, const uint8_t* salt,
                                    uint8_t* verifierOut) const {
    std::lock_guard<std::recursive_mutex> lock(mutex_);
    uint8_t hash[KDF_HASH_SIZE];
    const bool ok = computeKdfHash(data, len, salt, hash) &&
                    computeVerifier(hash, KDF_HASH_SIZE, verifierOut);
    mbedtls_platform_zeroize(hash, sizeof(hash));
    return ok;
}

bool PinManager::matchesKdfVerifier(const uint8_t* data, size_t len, const uint8_t* salt,
                                    const uint8_t* verifier) const {
    uint8_t candidate[VERIFIER_SIZE];
    return computeKdfVerifier(data, len, salt, candidate) &&
           compareHash(verifier, candidate, VERIFIER_SIZE);
}

bool PinManager::replaceKdfVerifier(const uint8_t* data, size_t len, uint8_t* salt,
                                    uint8_t* verifier) {
    uint8_t newSalt[SALT_SIZE];
    uint8_t newVerifier[VERIFIER_SIZE];
    generateSalt(newSalt);
    if (!computeKdfVerifier(data, len, newSalt, newVerifier)) return false;
    memcpy(salt, newSalt, SALT_SIZE);
    memcpy(verifier, newVerifier, VERIFIER_SIZE);
    return true;
}

/**
 * \brief Computes truncated SHA-256 badge PIN hash.
 * \param pin Input badge PIN.
 * \param hashOut Output hash buffer.
 * \return `true` on success.
 */
bool PinManager::computeBadgeHash(const char* pin, uint8_t* hashOut) {
    if (!pin || !hashOut) return false;

    uint8_t fullHash[crypto::SHA256_LEN];
    const bool ok = crypto::sha256(pin, strlen(pin), fullHash);
    if (ok) memcpy(hashOut, fullHash, BADGE_HASH_SIZE);
    mbedtls_platform_zeroize(fullHash, sizeof(fullHash));
    return ok;
}

/**
 * \brief Computes Iterated+Salted S2K SHA-256 hash for OpenPGP PINs.
 * \param pin Input PIN text.
 * \param salt Salt bytes.
 * \param hashOut Output hash buffer.
 * \return `true` on success.
 */
bool PinManager::computeKdfHash(const char* pin, const uint8_t* salt, uint8_t* hashOut) const {
    if (!pin) return false;
    return computeKdfHash(reinterpret_cast<const uint8_t*>(pin), strlen(pin), salt, hashOut);
}

bool PinManager::computeKdfHash(const uint8_t* data, size_t len, const uint8_t* salt,
                                uint8_t* hashOut) const {
    if (!data || !salt || !hashOut) return false;
    // Salt + input must fit the iteration buffer; the KDF-DO path supplies a
    // pre-hash of up to PW_REF_MAX bytes, the cleartext path a PIN of up to PIN_MAX.
    if (len > PW_REF_MAX) return false;

    // OpenPGP Iterated+Salted S2K (RFC 4880): hash iteration-count bytes of
    // (salt + input) repeated.
    size_t combined = SALT_SIZE + len;
    size_t totalBytes = DEFAULT_ITERATIONS;

    uint8_t buffer[SALT_SIZE + PW_REF_MAX];
    memcpy(buffer, salt, SALT_SIZE);
    memcpy(buffer + SALT_SIZE, data, len);

    crypto::Hasher hasher(crypto::Hash::Sha256);
    size_t processed = 0;
    while (processed < totalBytes) {
        size_t chunk = (totalBytes - processed < combined) ? (totalBytes - processed) : combined;
        hasher.update(buffer, chunk);
        processed += chunk;
    }

    mbedtls_platform_zeroize(buffer, sizeof(buffer));
    return hasher.finish(hashOut);
}

/**
 * \brief Compares hash buffers in constant-time style.
 * \param h1 First hash buffer.
 * \param h2 Second hash buffer.
 * \param len Number of bytes to compare.
 * \return `true` when buffers are equal.
 */
bool PinManager::compareHash(const uint8_t* h1, const uint8_t* h2, size_t len) const {
    uint8_t diff = 0;
    for (size_t i = 0; i < len; i++) {
        diff |= h1[i] ^ h2[i];
    }
    return diff == 0;
}

/**
 * \brief Badge/FIDO2 PIN workflow.
 */

/**
 * \brief Cleartext PIN verification for the PW1 and PW3 slots.
 * \param slot Target PIN slot.
 * \param pin Candidate PIN string.
 * \return `true` if PIN matches the stored hash for the requested slot.
 */
bool PinManager::verifyPin(PinSlot slot, const char* pin) {
    if (!pin) return false;
    // The binary-capable path; the cleartext PIN is just its bytes.
    return verifyPinRaw(slot, reinterpret_cast<const uint8_t*>(pin), strlen(pin));
}

bool PinManager::verifyPinRaw(PinSlot slot, const uint8_t* data, size_t len) {
    if (!data || !ensureReady()) return false;

    // PW1/PW3: smartcard semantics. Pre-decrement is persisted synchronously
    // before the verify so a power-cycle between hash and persist cannot
    // resurrect the counter. Reaching zero is terminal until an admin reset.
    const char* label = nullptr;
    uint8_t* retries = nullptr;
    uint8_t* storedVerifier = nullptr;
    uint8_t* salt = nullptr;
    uint8_t* mirror = nullptr;
    uint8_t limit = MAX_RETRIES;

    switch (slot) {
        case PinSlot::PW1:
            label = "PW1";
            retries = &pw1Retries_;
            storedVerifier = pw1Verifier_;
            salt = pw1Salt_;
            mirror = &persistedPw1Retries_;
            limit = pw1Limit_;
            break;
        case PinSlot::PW3:
            label = "PW3";
            retries = &pw3Retries_;
            storedVerifier = pw3Verifier_;
            salt = pw3Salt_;
            mirror = &persistedPw3Retries_;
            limit = pw3Limit_;
            break;
    }

    if (*retries == 0) {
        LOG_W(TAG, "%s blocked", label);
        return false;
    }

    // A value longer than any reference is a wrong one and uses a try.
    const bool fits = len <= PW_REF_MAX;
    uint8_t candidate[VERIFIER_SIZE];
    if (!computeKdfVerifier(data, fits ? len : PW_REF_MAX, salt, candidate)) return false;

    const uint8_t before = *retries;
    (*retries)--;
    if (*retries < *mirror) {
        if (!saveToStorage()) {
            *retries = before;
            return false;
        }
    }

    if (fits && compareHash(storedVerifier, candidate, VERIFIER_SIZE)) {
        *retries = limit;
        if (*mirror != limit && !saveToStorage()) {
            LOG_E(TAG, "%s retry counter not restored in storage", label);
        }
        LOG_I(TAG, "%s verified", label);
        return true;
    }

    LOG_W(TAG, "Wrong %s, %d retries left", label, *retries);
    return false;
}

bool PinManager::verifyBadgePin(const char* pin, PinInput input) {
    uint8_t inputHash[BADGE_HASH_SIZE];
    const bool matched = computeBadgeHash(pin, inputHash) && verifyBadgePinHashCounted(inputHash, input);
    mbedtls_platform_zeroize(inputHash, sizeof(inputHash));
    return matched;
}

bool PinManager::changeBadgePin(const char* currentPin, const char* newPin, PinInput input) {
    uint8_t currentHash[BADGE_HASH_SIZE];
    const bool changed =
        computeBadgeHash(currentPin, currentHash) && changeBadgePin(currentHash, newPin, input);
    mbedtls_platform_zeroize(currentHash, sizeof(currentHash));
    return changed;
}

/**
 * \brief Reports the outcome of a badge or duress PIN change.
 * \param changed Whether the new PIN is stored.
 * \return `changed`.
 */
static bool reportPinChange(bool changed) {
    feedback_report(FEEDBACK_SVC_BADGE, FEEDBACK_OP_CHANGE_PIN, changed ? FEEDBACK_OK : FEEDBACK_FAILED);
    return changed;
}

bool PinManager::changeBadgePin(const uint8_t* currentPinHash, const char* newPin, PinInput input) {
    return reportPinChange(storeBadgePin(currentPinHash, newPin, input));
}

bool PinManager::storeBadgePin(const uint8_t* currentPinHash, const char* newPin, PinInput input) {
    std::lock_guard<std::recursive_mutex> lock(mutex_);
    if (!verifyBadgePinHashCounted(currentPinHash, input)) return false;
    if (!isValidNewBadgePin(newPin)) return false;

    uint8_t pinHash[BADGE_HASH_SIZE];
    uint8_t verifier[VERIFIER_SIZE];
    const bool computed =
        computeBadgeHash(newPin, pinHash) && computeVerifier(pinHash, BADGE_HASH_SIZE, verifier);
    mbedtls_platform_zeroize(pinHash, sizeof(pinHash));
    if (!computed) return false;

    if (badgeChangeRequired_ && compareHash(badgeVerifier_, verifier, VERIFIER_SIZE)) {
        LOG_E(TAG, "Badge PIN change required: the new PIN must differ");
        return false;
    }

    uint8_t previous[VERIFIER_SIZE];
    memcpy(previous, badgeVerifier_, VERIFIER_SIZE);
    const uint8_t previousLen = badgeLen_;
    const bool previousRequired = badgeChangeRequired_;
    memcpy(badgeVerifier_, verifier, VERIFIER_SIZE);
    badgeLen_ = static_cast<uint8_t>(strlen(newPin));
    badgeChangeRequired_ = false;
    if (!saveToStorage()) {
        memcpy(badgeVerifier_, previous, VERIFIER_SIZE);
        badgeLen_ = previousLen;
        badgeChangeRequired_ = previousRequired;
        return false;
    }
    badgeChanges_++;
    LOG_I(TAG, "Badge PIN changed");
    return true;
}

bool PinManager::setInitialBadgePin(const char* newPin) {
    return reportPinChange(provisionBadgePin(newPin));
}

bool PinManager::provisionBadgePin(const char* newPin) {
    std::lock_guard<std::recursive_mutex> lock(mutex_);
    init();
    if (state_ != State::UNPROVISIONED) {
        LOG_E(TAG, "Badge already provisioned");
        return false;
    }
    if (!isValidNewBadgePin(newPin)) return false;

    hal::ISecureElement* se = hal::getSecureElementInstance();
    uint8_t secret[DEVICE_SECRET_SIZE];
    uint8_t pinHash[BADGE_HASH_SIZE];
    bool ok = se && se->getRandomStrict(secret, sizeof(secret)) &&
              computeBadgeHash(newPin, pinHash) &&
              hmacVerifier(secret, pinHash, BADGE_HASH_SIZE, badgeVerifier_) &&
              loadDefaults(secret);
    badgeLen_ = static_cast<uint8_t>(strlen(newPin));
    badgeChangeRequired_ = false;
    if (ok) {
        // Record first: until slot 0 holds the secret the record is ignored.
        ok = writeRecord() &&
             se->rmemWrite(RMEM_SLOT_DEVICE_SECRET, secret, sizeof(secret)) == hal::SeResult::OK;
    }
    mbedtls_platform_zeroize(secret, sizeof(secret));
    mbedtls_platform_zeroize(pinHash, sizeof(pinHash));
    if (!ok) {
        LOG_E(TAG, "Writing the first badge PIN failed");
    }
    badgeChanges_++;

    // Read back what reached the chip and NVS.
    state_ = State::LOCKED;
    init();
    if (state_ != State::READY) return false;
    LOG_I(TAG, "Badge provisioned");
    return true;
}

bool PinManager::isValidNewBadgePin(const char* pin) const {
    std::lock_guard<std::recursive_mutex> lock(mutex_);
    if (!isBadgePinFormat(pin)) return false;
    if (duressSet_ && isDuressPin(pin)) {
        LOG_I(TAG, "Badge PIN must differ from duress PIN");
        return false;
    }
    return true;
}

bool PinManager::isBadgePinFormat(const char* pin) const {
    std::lock_guard<std::recursive_mutex> lock(mutex_);
    if (!pin) return false;
    size_t len = strlen(pin);
    uint8_t minLen = minPinFloor_ > BADGE_PIN_MIN ? minPinFloor_ : BADGE_PIN_MIN;
    if (len < minLen || len > BADGE_PIN_MAX) {
        LOG_E(TAG, "Badge PIN must be %d-%d digits", minLen, BADGE_PIN_MAX);
        return false;
    }
    for (size_t i = 0; i < len; i++) {
        if (pin[i] < '0' || pin[i] > '9') {
            LOG_E(TAG, "PIN must contain only digits");
            return false;
        }
    }
    return true;
}

bool PinManager::setMinPinLengthFloor(uint8_t minLen, bool requireChange) {
    std::lock_guard<std::recursive_mutex> lock(mutex_);
    if (minLen > BADGE_PIN_MAX) minLen = BADGE_PIN_MAX;
    if (minLen < BADGE_PIN_MIN) minLen = BADGE_PIN_MIN;
    if (!ensureReady()) {
        if (state_ != State::UNPROVISIONED) return false;
        minPinFloor_ = minLen;
        return true;
    }
    const bool required = badgeChangeRequired_ || requireChange || badgeLen_ < minLen;
    if (minPinFloor_ == minLen && badgeChangeRequired_ == required) return true;
    minPinFloor_ = minLen;
    badgeChangeRequired_ = required;
    if (!commitChange()) {
        LOG_E(TAG, "Minimum badge PIN length not stored");
        return false;
    }
    return true;
}

uint8_t PinManager::badgePinLength() const {
    std::lock_guard<std::recursive_mutex> lock(mutex_);
    return state_ == State::READY ? badgeLen_ : 0;
}

bool PinManager::isBadgePinChangeRequired() const {
    std::lock_guard<std::recursive_mutex> lock(mutex_);
    return state_ == State::READY && badgeChangeRequired_;
}

bool PinManager::setBadgePinChangeRequired(bool required) {
    std::lock_guard<std::recursive_mutex> lock(mutex_);
    if (!ensureReady()) return !required && state_ == State::UNPROVISIONED;
    if (badgeChangeRequired_ == required) return true;
    badgeChangeRequired_ = required;
    if (!commitChange()) {
        LOG_E(TAG, "Badge PIN change requirement not stored");
        return false;
    }
    return true;
}

bool PinManager::verifyBadgePinHashCounted(const uint8_t* hashIn, PinInput input) {
    std::lock_guard<std::recursive_mutex> lock(mutex_);
    if (!hashIn || !ensureReady()) return false;

    checkAndResetExpiredLockout();
    if (badgeRetries_ == 0) {
        LOG_W(TAG, "Badge PIN blocked");
        return false;
    }
    const bool keypad = input == PinInput::KEYPAD;
    uint8_t& retries = keypad ? badgeRetries_ : remoteRetries_;
    if (retries == 0) {
        LOG_W(TAG, "Remote badge PIN entry blocked until a keypad unlock");
        return false;
    }

    uint8_t candidate[VERIFIER_SIZE];
    if (!computeVerifier(hashIn, BADGE_HASH_SIZE, candidate)) return false;

    // The attempt is stored before the comparison decides it.
    const uint8_t retriesBefore = retries;
    const uint8_t lockoutsBefore = badgeLockoutCount_;
    retries--;
    if (keypad && retries == 0 && badgeLockoutCount_ < UINT8_MAX) {
        badgeLockoutCount_++;
    }
    if (!saveToStorage()) {
        retries = retriesBefore;
        badgeLockoutCount_ = lockoutsBefore;
        return false;
    }

    if (compareHash(badgeVerifier_, candidate, VERIFIER_SIZE)) {
        badgeMatches_++;
        remoteRetries_ = MAX_RETRIES;
        if (keypad) {
            badgeRetries_ = MAX_RETRIES;
            badgeLockoutCount_ = 0;
            lockoutActive_ = false;
        }
        if (!saveToStorage()) {
            LOG_E(TAG, "Badge retry window not restored in storage");
        }
        LOG_I(TAG, "Badge PIN verified (%s)", keypad ? "keypad" : "remote");
        return true;
    }

    badgeMismatches_++;
    LOG_W(TAG, "Wrong badge PIN (%s), %d retries left", keypad ? "keypad" : "remote", retries);
    if (keypad && retries == 0) {
        startLockout();
    }
    return false;
}

/**
 * \brief Duress / self-destruct PIN workflow.
 */

/**
 * \brief Sets the duress PIN, arming the self-destruct trigger.
 *
 * Reuses the PW1/PW3 KDF/salt machinery. The candidate must satisfy the badge
 * PIN format and must differ from the current badge PIN so the unlock path can
 * distinguish a duress entry from a normal unlock.
 *
 * \param pin Candidate duress PIN.
 * \return `true` if set and stored; `false` on invalid format, equality with the
 *         badge PIN or a record that cannot be stored.
 */
bool PinManager::setDuressPin(const char* pin) {
    return reportPinChange(armDuressPin(pin));
}

bool PinManager::armDuressPin(const char* pin) {
    std::lock_guard<std::recursive_mutex> lock(mutex_);
    if (!pin || !ensureReady()) return false;

    size_t len = strlen(pin);
    if (len < BADGE_PIN_MIN || len > BADGE_PIN_MAX) {
        LOG_I(TAG, "Duress PIN must be %d-%d digits", BADGE_PIN_MIN, BADGE_PIN_MAX);
        return false;
    }
    for (size_t i = 0; i < len; i++) {
        if (pin[i] < '0' || pin[i] > '9') {
            LOG_I(TAG, "Duress PIN must contain only digits");
            return false;
        }
    }

    // Must be distinct from the badge PIN: an ambiguous match would make the
    // unlock outcome non-deterministic.
    uint8_t candidateBadgeHash[BADGE_HASH_SIZE];
    uint8_t candidateVerifier[VERIFIER_SIZE];
    const bool computed = computeBadgeHash(pin, candidateBadgeHash) &&
                          computeVerifier(candidateBadgeHash, BADGE_HASH_SIZE, candidateVerifier);
    mbedtls_platform_zeroize(candidateBadgeHash, sizeof(candidateBadgeHash));
    if (!computed) {
        return false;
    }
    if (compareHash(badgeVerifier_, candidateVerifier, VERIFIER_SIZE)) {
        LOG_I(TAG, "Duress PIN must differ from badge PIN");
        return false;
    }

    if (!replaceKdfVerifier(reinterpret_cast<const uint8_t*>(pin), len, duressSalt_,
                            duressVerifier_)) {
        return false;
    }
    duressSet_ = true;

    if (!commitChange()) return false;
    LOG_I(TAG, "Duress PIN set");
    return true;
}

/**
 * \brief Clears the duress PIN, disarming the self-destruct trigger.
 * \return `true` if no duress PIN is armed or the record was updated.
 */
bool PinManager::clearDuressPin() {
    return reportPinChange(disarmDuressPin());
}

bool PinManager::disarmDuressPin() {
    std::lock_guard<std::recursive_mutex> lock(mutex_);
    if (!ensureReady()) return false;
    if (!duressSet_) return true;

    duressSet_ = false;
    memset(duressSalt_, 0, sizeof(duressSalt_));
    memset(duressVerifier_, 0, sizeof(duressVerifier_));

    if (!commitChange()) return false;
    LOG_I(TAG, "Duress PIN cleared");
    return true;
}

/**
 * \brief Constant-time check whether a candidate matches the duress PIN.
 * \param pin Candidate PIN string.
 * \return `true` if a duress PIN is armed and the candidate matches it.
 */
bool PinManager::isDuressPin(const char* pin) const {
    std::lock_guard<std::recursive_mutex> lock(mutex_);
    if (!pin) return false;
    size_t len = strlen(pin);
    if (len < BADGE_PIN_MIN || len > BADGE_PIN_MAX) return false;

    // Computed without an armed PIN too, so the time does not tell whether one is set.
    const bool match = matchesKdfVerifier(reinterpret_cast<const uint8_t*>(pin), len, duressSalt_,
                                          duressVerifier_);
    return match && duressSet_;
}

PinManager::RemotePin PinManager::verifyRemotePin(const char* pin) {
    std::lock_guard<std::recursive_mutex> lock(mutex_);
    const uint32_t mismatches = badgeMismatchCount();
    if (verifyBadgePin(pin, PinInput::REMOTE)) return RemotePin::BADGE;
    const bool counted = badgeMismatchCount() != mismatches;
    return counted && isDuressPin(pin) ? RemotePin::DURESS : RemotePin::NONE;
}

/**
 * \brief OpenPGP PW1 (user PIN) workflow.
 */

/**
 * \brief Verifies OpenPGP PW1 and updates retry counters.
 * \param pin Candidate PW1 value.
 * \return `true` if PW1 is valid.
 */
bool PinManager::verifyPW1(const char* pin) {
    std::lock_guard<std::recursive_mutex> lock(mutex_);
    return verifyPin(PinSlot::PW1, pin);
}

/**
 * \brief Changes PW1 after validating the current value.
 * \param currentPin Current PW1 value.
 * \param newPin New PW1 value.
 * \return `true` if change succeeded.
 */
bool PinManager::changePW1(const char* currentPin, const char* newPin) {
    std::lock_guard<std::recursive_mutex> lock(mutex_);
    if (!verifyPW1(currentPin)) return false;
    return setPW1(newPin);
}

/**
 * \brief Sets PW1 directly and refreshes salt/hash material.
 * \param newPin New PW1 value.
 * \return `true` if the new PW1 is stored.
 */
bool PinManager::setPW1(const char* newPin) {
    std::lock_guard<std::recursive_mutex> lock(mutex_);
    if (!newPin || !ensureReady()) return false;
    size_t len = strlen(newPin);
    if (len < PW1_MIN || len > PIN_MAX) {
        LOG_E(TAG, "PW1 must be %d-%d digits", PW1_MIN, PIN_MAX);
        return false;
    }

    // Generate new salt
    if (!replaceKdfVerifier(reinterpret_cast<const uint8_t*>(newPin), len, pw1Salt_,
                            pw1Verifier_)) {
        return false;
    }
    pw1Retries_ = pw1Limit_;
    pw1Len_ = static_cast<uint8_t>(len);

    if (!commitChange()) return false;
    pwChanges_++;
    LOG_I(TAG, "PW1 changed");
    return true;
}

bool PinManager::verifyPW1Raw(const uint8_t* data, size_t len) {
    std::lock_guard<std::recursive_mutex> lock(mutex_);
    return verifyPinRaw(PinSlot::PW1, data, len);
}

bool PinManager::setPW1Raw(const uint8_t* data, size_t len) {
    std::lock_guard<std::recursive_mutex> lock(mutex_);
    if (!data || (len != 32 && len != 64) || !ensureReady()) return false;
    if (!replaceKdfVerifier(data, len, pw1Salt_, pw1Verifier_)) return false;
    pw1Retries_ = pw1Limit_;
    pw1Len_ = static_cast<uint8_t>(len);
    if (!commitChange()) return false;
    pwChanges_++;
    LOG_I(TAG, "PW1 set from KDF reference");
    return true;
}

bool PinManager::matchesPW1(const char* pin) const {
    std::lock_guard<std::recursive_mutex> lock(mutex_);
    if (!pin || state_ != State::READY) return false;
    return matchesKdfVerifier(reinterpret_cast<const uint8_t*>(pin), strlen(pin), pw1Salt_,
                              pw1Verifier_);
}

/**
 * \brief Resets PW1 retry counter to maximum.
 */
void PinManager::resetPW1Retries() {
    std::lock_guard<std::recursive_mutex> lock(mutex_);
    if (!ensureReady()) return;
    if (pw1Retries_ < pw1Limit_) {
        pw1Retries_ = pw1Limit_;
        if (!commitChange()) {
            LOG_E(TAG, "PW1 retry reset not stored");
        }
    }
}

/**
 * \brief OpenPGP PW3 (admin PIN) workflow.
 */

/**
 * \brief Verifies OpenPGP PW3 and updates retry counters.
 * \param pin Candidate PW3 value.
 * \return `true` if PW3 is valid.
 */
bool PinManager::verifyPW3(const char* pin) {
    std::lock_guard<std::recursive_mutex> lock(mutex_);
    return verifyPin(PinSlot::PW3, pin);
}

/**
 * \brief Changes PW3 after validating the current value.
 * \param currentPin Current PW3 value.
 * \param newPin New PW3 value.
 * \return `true` if change succeeded.
 */
bool PinManager::changePW3(const char* currentPin, const char* newPin) {
    std::lock_guard<std::recursive_mutex> lock(mutex_);
    if (!verifyPW3(currentPin)) return false;
    return setPW3(newPin);
}

/**
 * \brief Sets PW3 directly and refreshes salt/hash material.
 * \param newPin New PW3 value.
 * \return `true` if the new PW3 is stored.
 */
bool PinManager::setPW3(const char* newPin) {
    std::lock_guard<std::recursive_mutex> lock(mutex_);
    if (!newPin || !ensureReady()) return false;
    size_t len = strlen(newPin);
    if (len < PW3_MIN || len > PIN_MAX) {
        LOG_E(TAG, "PW3 must be %d-%d digits", PW3_MIN, PIN_MAX);
        return false;
    }

    if (!replaceKdfVerifier(reinterpret_cast<const uint8_t*>(newPin), len, pw3Salt_,
                            pw3Verifier_)) {
        return false;
    }
    pw3Retries_ = pw3Limit_;
    pw3Len_ = static_cast<uint8_t>(len);

    if (!commitChange()) return false;
    pwChanges_++;
    LOG_I(TAG, "PW3 changed");
    return true;
}

bool PinManager::verifyPW3Raw(const uint8_t* data, size_t len) {
    std::lock_guard<std::recursive_mutex> lock(mutex_);
    return verifyPinRaw(PinSlot::PW3, data, len);
}

bool PinManager::setPW3Raw(const uint8_t* data, size_t len) {
    std::lock_guard<std::recursive_mutex> lock(mutex_);
    if (!data || (len != 32 && len != 64) || !ensureReady()) return false;
    if (!replaceKdfVerifier(data, len, pw3Salt_, pw3Verifier_)) return false;
    pw3Retries_ = pw3Limit_;
    pw3Len_ = static_cast<uint8_t>(len);
    if (!commitChange()) return false;
    pwChanges_++;
    LOG_I(TAG, "PW3 set from KDF reference");
    return true;
}

bool PinManager::matchesPW3(const char* pin) const {
    std::lock_guard<std::recursive_mutex> lock(mutex_);
    if (!pin || state_ != State::READY) return false;
    return matchesKdfVerifier(reinterpret_cast<const uint8_t*>(pin), strlen(pin), pw3Salt_,
                              pw3Verifier_);
}

/**
 * \brief Resets PW3 retry counter to maximum.
 */
void PinManager::resetPW3Retries() {
    std::lock_guard<std::recursive_mutex> lock(mutex_);
    if (!ensureReady()) return;
    if (pw3Retries_ < pw3Limit_) {
        pw3Retries_ = pw3Limit_;
        if (!commitChange()) {
            LOG_E(TAG, "PW3 retry reset not stored");
        }
    }
}

/**
 * \brief Lockout timer handling.
 */

/**
 * \brief Returns whether badge PIN entry is currently blocked by lockout.
 * \return `true` if blocked.
 */
bool PinManager::isBadgeBlocked() const {
    std::lock_guard<std::recursive_mutex> lock(mutex_);
    return badgeRetries_ == 0;
}

PinManager::BadgeBlock PinManager::getBadgeBlock() const {
    std::lock_guard<std::recursive_mutex> lock(mutex_);
    if (recordLost_) return BadgeBlock::RECORD_LOST;
    if (state_ == State::LOCKED) return BadgeBlock::UNAVAILABLE;
    if (badgeRetries_ == 0) return BadgeBlock::TIMER;
    return BadgeBlock::NONE;
}

/**
 * \brief Starts the badge recovery timer.
 */
void PinManager::startLockout() {
    std::lock_guard<std::recursive_mutex> lock(mutex_);
    lockoutStartMs_ = esp_timer_get_time() / 1000;
    lockoutActive_ = true;
    LOG_I(TAG, "Badge recovery timer started (%lu ms, lockouts=%u)",
          static_cast<unsigned long>(lockoutDurationMs(badgeLockoutCount_)),
          badgeLockoutCount_);
}

/**
 * \brief Returns remaining badge lockout duration.
 * \return Remaining lockout time in milliseconds.
 */
uint32_t PinManager::getLockoutRemainingMs() const {
    std::lock_guard<std::recursive_mutex> lock(mutex_);
    if (!lockoutActive_) {
        return 0;
    }

    uint32_t nowMs = esp_timer_get_time() / 1000;
    uint32_t elapsed = nowMs - lockoutStartMs_;
    const uint32_t duration = lockoutDurationMs(badgeLockoutCount_);

    if (elapsed >= duration) {
        return 0;
    }
    return duration - elapsed;
}

/**
 * \brief Returns whether lockout is currently active without mutating state.
 * \return `true` if lockout is still active.
 */
bool PinManager::isLockoutActive() const {
    std::lock_guard<std::recursive_mutex> lock(mutex_);
    if (!lockoutActive_) {
        return false;
    }
    return getLockoutRemainingMs() > 0;
}

/**
 * \brief Clears expired lockout state and persists updated retry counter.
 *
 * This is the non-const counterpart to `isLockoutActive()`. Callers in
 * non-const contexts use this to perform the lazy state update without
 * needing `const_cast`.
 */
void PinManager::checkAndResetExpiredLockout() {
    std::lock_guard<std::recursive_mutex> lock(mutex_);
    if (!lockoutActive_) return;
    if (getLockoutRemainingMs() > 0) return;

    lockoutActive_ = false;
    badgeRetries_ = MAX_RETRIES;
    LOG_I(TAG, "Badge recovery timer expired, retries restored to %u", MAX_RETRIES);
    if (!saveToStorage()) {
        LOG_E(TAG, "Restored badge retry window not stored");
    }
}

uint8_t PinManager::getBadgeRetries() const {
    std::lock_guard<std::recursive_mutex> lock(mutex_);
    return badgeRetries_;
}

uint8_t PinManager::getRemoteRetries() const {
    std::lock_guard<std::recursive_mutex> lock(mutex_);
    return remoteRetries_;
}

bool PinManager::isRemoteBlocked() const {
    std::lock_guard<std::recursive_mutex> lock(mutex_);
    return badgeRetries_ == 0 || remoteRetries_ == 0;
}

uint8_t PinManager::getBadgeLockoutCount() const {
    std::lock_guard<std::recursive_mutex> lock(mutex_);
    return badgeLockoutCount_;
}

uint8_t PinManager::minPinLengthFloor() const {
    std::lock_guard<std::recursive_mutex> lock(mutex_);
    return minPinFloor_;
}

bool PinManager::setPwRetryLimits(uint8_t pw1, uint8_t rc, uint8_t pw3) {
    std::lock_guard<std::recursive_mutex> lock(mutex_);
    for (const uint8_t limit : {pw1, rc, pw3}) {
        if (limit == 0 || limit > PW_RETRY_LIMIT_MAX) return false;
    }
    if (!ensureReady()) return false;
    pw1Limit_ = pw1Retries_ = pw1;
    rcLimit_ = rc;
    pw3Limit_ = pw3Retries_ = pw3;
    return commitChange();
}

uint8_t PinManager::getResetCodeRetryLimit() const {
    std::lock_guard<std::recursive_mutex> lock(mutex_);
    return rcLimit_;
}

uint8_t PinManager::getPW1Retries() const {
    std::lock_guard<std::recursive_mutex> lock(mutex_);
    return pw1Retries_;
}

uint8_t PinManager::getPW1Length() const {
    std::lock_guard<std::recursive_mutex> lock(mutex_);
    return pw1Len_;
}

bool PinManager::isPW1Blocked() const {
    std::lock_guard<std::recursive_mutex> lock(mutex_);
    return pw1Retries_ == 0;
}

uint8_t PinManager::getPW3Retries() const {
    std::lock_guard<std::recursive_mutex> lock(mutex_);
    return pw3Retries_;
}

uint8_t PinManager::getPW3Length() const {
    std::lock_guard<std::recursive_mutex> lock(mutex_);
    return pw3Len_;
}

bool PinManager::isPW3Blocked() const {
    std::lock_guard<std::recursive_mutex> lock(mutex_);
    return pw3Retries_ == 0;
}

bool PinManager::hasDuressPin() const {
    std::lock_guard<std::recursive_mutex> lock(mutex_);
    return duressSet_;
}

bool PinManager::isPinSet() const {
    std::lock_guard<std::recursive_mutex> lock(mutex_);
    return state_ != State::UNPROVISIONED;
}

bool PinManager::isWipeRequired() const {
    std::lock_guard<std::recursive_mutex> lock(mutex_);
    return recordLost_;
}

bool PinManager::isBatteryTooLowToStore() const {
    std::lock_guard<std::recursive_mutex> lock(mutex_);
    return writeRefusedLowBattery_;
}

} // namespace cdc::core
