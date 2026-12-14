#pragma once

#include "cdc_core/IService.h"
#include "cdc_hal/ISecureElement.h"
#include <cstdint>

namespace cdc::core {

/**
 * \brief Checks the attestation key in ECC slot 0 at start. The key is
 *        generated only by the full wipe (\ref wipeTropic).
 */
class AttestationKeyService : public IService {
public:
    static constexpr uint8_t ATTESTATION_ECC_SLOT = 0;

    /** \brief Result of the key check. */
    enum class KeyState : uint8_t {
        PENDING,     ///< Not checked yet or the secure element could not be read; retried.
        READY,       ///< Slot 0 holds a P-256 key.
        UNREADABLE,  ///< Slot 0 is empty or holds another curve; only a wipe restores it.
    };

    void setSecureElement(hal::ISecureElement* se) { secureElement_ = se; }

    bool init() override;
    bool start() override;
    void stop() override;
    ServiceState getState() const override { return state_; }
    const char* getName() const override { return "attestation_key"; }

    void onTick(uint32_t nowMs);

    KeyState keyState() const { return keyState_; }

private:
    void checkKey();

    hal::ISecureElement* secureElement_ = nullptr;
    ServiceState state_ = ServiceState::UNINITIALIZED;
    KeyState keyState_ = KeyState::PENDING;
    uint32_t lastAttemptMs_ = 0;
};

} // namespace cdc::core
