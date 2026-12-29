/**
 * \file PivCardModel.h
 * \brief The badge around the PIV backend: TROPIC01 slots, NVS partitions and
 *        supply, with injected errors and a power cut before any write.
 */
#pragma once

#include <atomic>
#include <cstring>
#include <map>
#include <mutex>

// A restart rebuilds the singletons, whose constructors are private.
#define private public
#include "cdc_core/KeyStore.h"
#include "cdc_core/PinManager.h"
#undef private

#include "cdc_core/Crypto.h"
#include "cdc_core/IModule.h"
#include "cdc_hal/ISecureElement.h"
#include "cdc_log.h"
#include "cdc_scard/applet.h"
#include "../fakes/NvsPartitionsModel.h"
#include "../fakes/PowerManagerModel.h"
#include "../../../main/tropic_slot_map.h"

/** \brief Thrown before a write when the power is cut. */
struct PowerCut {};

/// Writes until the cut; negative: no cut.
inline int s_writesLeft = -1;

inline void beforeWrite() {
    if (s_writesLeft == 0) {
        s_writesLeft = -1;
        throw PowerCut{};
    }
    if (s_writesLeft > 0) --s_writesLeft;
}

/** \brief ECC slots, R-Memory records and random numbers of the TROPIC01. */
class ElementModel : public cdc::hal::ISecureElement {
public:
    using SeResult = cdc::hal::SeResult;
    using EccCurve = cdc::hal::EccCurve;

    struct EccKey {
        Bytes secret;
        EccCurve curve;
        bool operator==(const EccKey& o) const { return secret == o.secret && curve == o.curve; }
    };
    struct Record {
        uint8_t moduleId;
        Bytes payload;
        bool damaged = false;
        bool operator==(const Record& o) const {
            return moduleId == o.moduleId && payload == o.payload && damaged == o.damaged;
        }
    };

    std::map<uint8_t, EccKey> ecc;
    std::map<uint16_t, Record> records;
    std::map<uint16_t, Bytes> raw;  ///< Slots without a record header (device secret).
    bool answers = true;            ///< false: every operation fails.
    bool erases = true;             ///< false: erased slots keep their content.
    uint32_t random = 1;

    SeResult eccGenerate(uint8_t slot, EccCurve curve) override {
        if (!answers) return SeResult::ERROR;
        beforeWrite();
        if (ecc.count(slot)) return SeResult::SLOT_OCCUPIED;
        Bytes secret(32);
        getRandomStrict(secret.data(), 32);
        ecc[slot] = {secret, curve};
        return SeResult::OK;
    }
    SeResult eccImport(uint8_t slot, const uint8_t* key, EccCurve curve) override {
        if (!answers) return SeResult::ERROR;
        beforeWrite();
        if (ecc.count(slot)) return SeResult::SLOT_OCCUPIED;
        ecc[slot] = {Bytes(key, key + 32), curve};
        return SeResult::OK;
    }
    SeResult eccGetPublicKey(uint8_t slot, uint8_t* pub, EccCurve* curve) override {
        if (!answers) return SeResult::ERROR;
        const auto it = ecc.find(slot);
        if (it == ecc.end()) return SeResult::SLOT_EMPTY;
        if (curve) *curve = it->second.curve;
        uint8_t point[65];
        if (it->second.curve == EccCurve::ED25519) {
            return cdc::crypto::ed25519PublicKey(it->second.secret.data(), pub) ? SeResult::OK : SeResult::ERROR;
        }
        if (!cdc::crypto::p256PublicKey(it->second.secret.data(), point)) return SeResult::ERROR;
        std::memcpy(pub, point + 1, 64);
        return SeResult::OK;
    }
    SeResult eccDelete(uint8_t slot) override {
        if (!answers) return SeResult::ERROR;
        beforeWrite();
        if (erases) ecc.erase(slot);
        return SeResult::OK;
    }
    bool eccSlotUsed(uint8_t slot) const override { return !answers || ecc.count(slot) != 0; }
    SeResult ecdsaSignDigest(uint8_t slot, const uint8_t digest[32], uint8_t* sig, size_t* sigLen) override {
        const auto it = ecc.find(slot);
        if (!answers || it == ecc.end() || it->second.curve != EccCurve::P256) return SeResult::ERROR;
        *sigLen = 64;
        return cdc::crypto::p256Sign(it->second.secret.data(), digest, sig) ? SeResult::OK : SeResult::ERROR;
    }
    SeResult eddsaSign(uint8_t slot, const uint8_t* msg, size_t len, uint8_t* sig) override {
        const auto it = ecc.find(slot);
        if (!answers || it == ecc.end() || it->second.curve != EccCurve::ED25519) return SeResult::ERROR;
        return cdc::crypto::ed25519Sign(it->second.secret.data(), msg, len, sig) ? SeResult::OK : SeResult::ERROR;
    }

    SeResult rmemRead(uint16_t slot, uint8_t* data, uint16_t maxLen, uint16_t* len) override {
        if (!answers) return SeResult::ERROR;
        const auto it = raw.find(slot);
        const auto record = records.find(slot);
        if (it == raw.end() && record == records.end()) return SeResult::SLOT_EMPTY;
        const Bytes& content = it != raw.end() ? it->second : record->second.payload;
        if (content.size() > maxLen) return SeResult::INVALID_PARAM;
        std::memcpy(data, content.data(), content.size());
        *len = static_cast<uint16_t>(content.size());
        return SeResult::OK;
    }
    SeResult rmemWrite(uint16_t slot, const uint8_t* data, uint16_t len) override {
        raw[slot].assign(data, data + len);
        return SeResult::OK;
    }
    SeResult rmemErase(uint16_t slot) override {
        if (!answers) return SeResult::ERROR;
        beforeWrite();
        if (erases) records.erase(slot);
        return SeResult::OK;
    }
    SeResult rmemWriteWithHeader(uint16_t slot, uint8_t moduleId, const char*, uint8_t, const uint8_t* data,
                                 uint16_t len) override {
        if (!answers) return SeResult::ERROR;
        beforeWrite();
        records[slot] = {moduleId, Bytes(data, data + len)};
        return SeResult::OK;
    }
    SeResult rmemReadWithHeader(uint16_t slot, RMemHeader* header, uint8_t* out, uint16_t max, uint16_t* len) override {
        if (!answers) return SeResult::ERROR;
        const auto it = records.find(slot);
        if (it == records.end()) return SeResult::SLOT_EMPTY;
        if (it->second.damaged) return SeResult::ERROR;
        if (it->second.payload.size() > max) return SeResult::INVALID_PARAM;
        header->moduleId = it->second.moduleId;
        std::memcpy(out, it->second.payload.data(), it->second.payload.size());
        *len = static_cast<uint16_t>(it->second.payload.size());
        return SeResult::OK;
    }

    bool getRandom(uint8_t* b, uint16_t n) override { return getRandomStrict(b, n); }
    bool getRandomStrict(uint8_t* b, uint16_t n) override {
        if (!answers) return false;
        for (uint16_t i = 0; i < n; i++) b[i] = static_cast<uint8_t>((random = random * 1103515245 + 12345) >> 16);
        return true;
    }

    bool init() override { return true; }
    bool start() override { return true; }
    void stop() override {}
    cdc::core::ServiceState getState() const override { return cdc::core::ServiceState{}; }
    const char* getName() const override { return "model"; }
    bool sessionStart() override { return true; }
    void sessionEnd() override {}
    bool isSessionActive() const override { return answers; }
    void sleep() override {}
    SeResult pairingKeyWrite(uint8_t, const uint8_t[32]) override { return SeResult::NOT_SUPPORTED; }
    SeResult pairingKeyInvalidate(uint8_t) override { return SeResult::NOT_SUPPORTED; }
    uint8_t activePairingSlot() const override { return 0; }
    SeResult ecdsaSign(uint8_t, const uint8_t*, size_t, uint8_t*, size_t*) override { return SeResult::NOT_SUPPORTED; }
    bool getChipId(uint8_t*, uint8_t) override { return false; }
    bool getFwVersion(uint8_t[4], uint8_t[4]) override { return false; }
    bool fwUpdateRecommended() const override { return false; }
    uint16_t getRmemSlotSize() const override { return RMEM_SLOT_SIZE; }
};

inline ElementModel s_se;
inline PowerManagerModel s_power;

namespace cdc::hal {
ISecureElement* getSecureElementInstance() { return &s_se; }
IPowerManager* getPowerManagerInstance() { return &s_power; }
}  // namespace cdc::hal

void esp_fill_random(void* buf, size_t len) { std::memset(buf, 0x5A, len); }
int64_t esp_timer_get_time(void) { return 0; }
extern "C" void log_write(log_level_t, const char*, const char*, ...) {}
extern "C" bool scard_lock_wanted(void) { return false; }

/** \brief Slot range the slot map gives mod_piv. */
inline cdc::core::IModule::SlotRange pivRange() {
    cdc::core::IModule::SlotRange range = {};
    range.hasEcc = range.hasRmem = true;
    range.eccStart = ECC_SLOT_MOD_PIV_START;
    range.eccEnd = ECC_SLOT_MOD_PIV_END;
    range.rmemStart = RMEM_SLOT_MOD_PIV_START;
    range.rmemEnd = RMEM_SLOT_MOD_PIV_END;
    return range;
}
