/**
 * \file RandomElement.h
 * \brief Secure element that only draws random numbers.
 *
 * Include it in one source file of a test.
 */
#pragma once

#include "cdc_hal/ISecureElement.h"

class RandomElement : public cdc::hal::ISecureElement {
public:
    using SeResult = cdc::hal::SeResult;
    using EccCurve = cdc::hal::EccCurve;

    bool answers = true;  ///< false: the random source fails.
    uint32_t state = 1;

    bool getRandomStrict(uint8_t* b, uint16_t n) override {
        if (!answers) return false;
        for (uint16_t i = 0; i < n; i++) b[i] = static_cast<uint8_t>((state = state * 1103515245 + 12345) >> 16);
        return true;
    }
    /// No key or challenge comes from the source that falls back to software.
    bool getRandom(uint8_t*, uint16_t) override { return false; }

    bool init() override { return true; }
    bool start() override { return true; }
    void stop() override {}
    cdc::core::ServiceState getState() const override { return cdc::core::ServiceState{}; }
    const char* getName() const override { return "random"; }
    bool sessionStart() override { return true; }
    void sessionEnd() override {}
    bool isSessionActive() const override { return true; }
    void sleep() override {}
    SeResult pairingKeyWrite(uint8_t, const uint8_t[32]) override { return SeResult::NOT_SUPPORTED; }
    SeResult pairingKeyInvalidate(uint8_t) override { return SeResult::NOT_SUPPORTED; }
    uint8_t activePairingSlot() const override { return 0; }
    SeResult eccGenerate(uint8_t, EccCurve) override { return SeResult::NOT_SUPPORTED; }
    SeResult eccImport(uint8_t, const uint8_t*, EccCurve) override { return SeResult::NOT_SUPPORTED; }
    SeResult eccGetPublicKey(uint8_t, uint8_t*, EccCurve*) override { return SeResult::NOT_SUPPORTED; }
    SeResult eccDelete(uint8_t) override { return SeResult::NOT_SUPPORTED; }
    bool eccSlotUsed(uint8_t) const override { return false; }
    SeResult ecdsaSign(uint8_t, const uint8_t*, size_t, uint8_t*, size_t*) override { return SeResult::NOT_SUPPORTED; }
    SeResult ecdsaSignDigest(uint8_t, const uint8_t[32], uint8_t*, size_t*) override { return SeResult::NOT_SUPPORTED; }
    SeResult eddsaSign(uint8_t, const uint8_t*, size_t, uint8_t*) override { return SeResult::NOT_SUPPORTED; }
    SeResult rmemRead(uint16_t, uint8_t*, uint16_t, uint16_t*) override { return SeResult::NOT_SUPPORTED; }
    SeResult rmemWrite(uint16_t, const uint8_t*, uint16_t) override { return SeResult::NOT_SUPPORTED; }
    SeResult rmemErase(uint16_t) override { return SeResult::NOT_SUPPORTED; }
    SeResult rmemWriteWithHeader(uint16_t, uint8_t, const char*, uint8_t, const uint8_t*, uint16_t) override {
        return SeResult::NOT_SUPPORTED;
    }
    SeResult rmemReadWithHeader(uint16_t, RMemHeader*, uint8_t*, uint16_t, uint16_t*) override {
        return SeResult::NOT_SUPPORTED;
    }
    bool getChipId(uint8_t*, uint8_t) override { return false; }
    bool getFwVersion(uint8_t[4], uint8_t[4]) override { return false; }
    bool fwUpdateRecommended() const override { return false; }
    uint16_t getRmemSlotSize() const override { return 444; }
};

inline RandomElement s_element;
namespace cdc::hal {
ISecureElement* getSecureElementInstance() { return &s_element; }
}  // namespace cdc::hal
