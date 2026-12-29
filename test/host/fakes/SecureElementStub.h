/**
 * \file SecureElementStub.h
 * \brief Secure element on which every operation fails, for tests that override
 *        the few they need.
 */
#pragma once

#include "cdc_hal/ISecureElement.h"

class SecureElementStub : public cdc::hal::ISecureElement {
public:
    using SeResult = cdc::hal::SeResult;

    bool getRandomStrict(uint8_t*, uint16_t) override { return false; }
    bool getRandom(uint8_t*, uint16_t) override { return false; }
    bool init() override { return true; }
    bool start() override { return true; }
    void stop() override {}
    cdc::core::ServiceState getState() const override { return cdc::core::ServiceState{}; }
    const char* getName() const override { return "stub"; }
    bool sessionStart() override { return true; }
    void sessionEnd() override {}
    bool isSessionActive() const override { return true; }
    void sleep() override {}
    SeResult pairingKeyWrite(uint8_t, const uint8_t[32]) override { return SeResult::NOT_SUPPORTED; }
    SeResult pairingKeyInvalidate(uint8_t) override { return SeResult::NOT_SUPPORTED; }
    uint8_t activePairingSlot() const override { return 0; }
    SeResult eccGenerate(uint8_t, cdc::hal::EccCurve) override { return SeResult::NOT_SUPPORTED; }
    SeResult eccImport(uint8_t, const uint8_t*, cdc::hal::EccCurve) override { return SeResult::NOT_SUPPORTED; }
    SeResult eccGetPublicKey(uint8_t, uint8_t*, cdc::hal::EccCurve*) override { return SeResult::NOT_SUPPORTED; }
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
    uint16_t getRmemSlotSize() const override { return RMEM_SLOT_SIZE; }
};
