#include "cdc_core/AttestationKeyService.h"
#include "cdc_log.h"
#include <cstddef>

static const char* TAG = "AttestKey";
static constexpr uint32_t RETRY_INTERVAL_MS = 3000;

/** \brief Uncompressed P-256 public key, raw X||Y coordinates (no SEC1 0x04 prefix). */
static constexpr size_t P256_PUBKEY_RAW_SIZE = 64;

namespace cdc::core {

/**
 * \brief Initializes service state.
 * \return `true` if service is initialized.
 */
bool AttestationKeyService::init() {
    if (state_ != ServiceState::UNINITIALIZED) {
        return state_ == ServiceState::INITIALIZED || state_ == ServiceState::STARTED;
    }
    state_ = ServiceState::INITIALIZED;
    return true;
}

/**
 * \brief Starts service, ensures initialized state, and checks the
 *        attestation key synchronously before dependent module inits (FIDO2
 *        attestation certificate) run. Falls back to onTick retries while the
 *        secure element cannot be read.
 * \return `true` if service is started.
 */
bool AttestationKeyService::start() {
    if (state_ == ServiceState::UNINITIALIZED) {
        if (!init()) return false;
    }
    state_ = ServiceState::STARTED;
    checkKey();
    return true;
}

/**
 * \brief Stops attestation-key background processing.
 */
void AttestationKeyService::stop() {
    state_ = ServiceState::STOPPED;
}

/**
 * \brief Repeats the key check while the secure element could not be read.
 * \param nowMs Current uptime in milliseconds.
 */
void AttestationKeyService::onTick(uint32_t nowMs) {
    if (state_ != ServiceState::STARTED || keyState_ != KeyState::PENDING) return;
    if (nowMs - lastAttemptMs_ < RETRY_INTERVAL_MS) return;
    lastAttemptMs_ = nowMs;
    checkKey();
}

/**
 * \brief Checks that ECC slot 0 holds a P-256 key. Only the full wipe
 *        (\ref wipeTropic) generates the key; an empty slot or a key of
 *        another curve leaves it unreadable until the next wipe.
 */
void AttestationKeyService::checkKey() {
    if (!secureElement_) {
        LOG_W(TAG, "Secure element not set");
        return;
    }
    if (!secureElement_->isSessionActive()) {
        if (!secureElement_->sessionStart()) {
            LOG_W(TAG, "Secure element session not active");
            return;
        }
    }

    uint8_t pubkey[P256_PUBKEY_RAW_SIZE] = {};
    hal::EccCurve curve = hal::EccCurve::P256;
    const hal::SeResult res = secureElement_->eccGetPublicKey(ATTESTATION_ECC_SLOT, pubkey, &curve);
    if (res == hal::SeResult::SLOT_EMPTY) {
        keyState_ = KeyState::UNREADABLE;
        LOG_E(TAG, "Attestation key missing - attestation unavailable until a wipe");
    } else if (res != hal::SeResult::OK) {
        LOG_W(TAG, "Attestation key read failed: %d", static_cast<int>(res));
    } else if (curve != hal::EccCurve::P256) {
        keyState_ = KeyState::UNREADABLE;
        LOG_E(TAG, "Attestation key has the wrong curve - attestation unavailable until a wipe");
    } else {
        keyState_ = KeyState::READY;
        LOG_I(TAG, "Attestation key ready");
    }
}

} // namespace cdc::core
