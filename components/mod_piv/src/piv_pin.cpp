#include "piv_pin.h"

#include "cdc_core/Crypto.h"
#include "cdc_core/PinManager.h"
#include "cdc_core/Raii.h"
#include "cdc_hal/IPowerManager.h"
#include "cdc_hal/ISecureElement.h"
#include "cdc_log.h"

#include <cstring>

namespace cdc::mod_piv {
namespace {

const char* const TAG = "PIV";

constexpr char kNamespace[] = "mod_piv_pin";
constexpr char kKey[] = "record";
constexpr uint8_t kVersion = 1;

constexpr uint8_t kFactoryPin[PIV_PIN_FIELD_LEN] = {'1', '2', '3', '4', '5', '6', PIV_PIN_PAD, PIV_PIN_PAD};
constexpr uint8_t kFactoryPuk[PIV_PIN_FIELD_LEN] = {'1', '2', '3', '4', '5', '6', '7', '8'};

const uint8_t* factoryValue(uint8_t ref) { return ref == PIV_KEY_PUK ? kFactoryPuk : kFactoryPin; }

} // namespace

void OwnPin::load() {
    epoch_++;
    core::NvsScope nvs(kNamespace, NVS_READONLY);
    size_t len = sizeof(record_);
    const esp_err_t err = nvs ? nvs_get_blob(nvs, kKey, &record_, &len) : nvs.status();
    if (err == ESP_ERR_NVS_NOT_FOUND) {
        mode_ = Mode::OFF;
        return;
    }
    const auto valid = [](const Entry& e) { return e.remaining <= e.total && e.isDefault <= 1; };
    mode_ = err == ESP_OK && len == sizeof(record_) && record_.version == kVersion && valid(record_.pin) &&
                    valid(record_.puk)
                ? Mode::ON
                : Mode::DAMAGED;
    if (mode_ == Mode::DAMAGED) LOG_E(TAG, "PIV PIN record unreadable, PIN and PUK blocked");
}

bool OwnPin::seal(Entry* entry, uint8_t ref, const uint8_t field[PIV_PIN_FIELD_LEN], uint8_t total) {
    entry->total = total;
    entry->remaining = total;
    entry->isDefault = memcmp(field, factoryValue(ref), PIV_PIN_FIELD_LEN) == 0 ? 1 : 0;
    hal::ISecureElement* se = hal::getSecureElementInstance();
    return se && se->getRandomStrict(entry->salt, SALT_LEN) &&
           core::PinManager::instance().computeKdfVerifier(field, PIV_PIN_FIELD_LEN, entry->salt, entry->verifier);
}

bool OwnPin::store(const Record& record) {
    if (!hal::getPowerManagerInstance()->isWriteSafe()) {
        LOG_W(TAG, "Battery too low, PIV PIN record not stored");
        return false;
    }
    core::NvsScope nvs(kNamespace, NVS_READWRITE);
    esp_err_t err = nvs ? nvs_set_blob(nvs, kKey, &record, sizeof(record)) : nvs.status();
    if (err == ESP_OK) err = nvs.commit();
    if (err != ESP_OK) {
        LOG_E(TAG, "PIV PIN record not stored (0x%x)", static_cast<unsigned>(err));
        return false;
    }
    record_ = record;
    mode_ = Mode::ON;
    return true;
}

bool OwnPin::factory(uint8_t pinRetries, uint8_t pukRetries) {
    static_assert(sizeof(Record) == 1 + 2 * (3 + SALT_LEN + VERIFIER_LEN), "the record has no padding");
    Record next = {};
    next.version = kVersion;
    if (!seal(&next.pin, PIV_KEY_PIN, kFactoryPin, pinRetries) ||
        !seal(&next.puk, PIV_KEY_PUK, kFactoryPuk, pukRetries) || !store(next)) {
        return false;
    }
    epoch_++;
    return true;
}

bool OwnPin::turnOff() {
    core::NvsScope nvs(kNamespace, NVS_READWRITE);
    esp_err_t err = nvs ? nvs_erase_all(nvs) : nvs.status();
    if (err == ESP_OK) err = nvs.commit();
    if (err != ESP_OK) return false;
    mode_ = Mode::OFF;
    crypto::wipe(&record_, sizeof(record_));
    epoch_++;
    return true;
}

void OwnPin::info(uint8_t ref, piv_pin_info_t* out) const {
    if (mode_ != Mode::ON) {
        *out = {PIV_OWN_PIN_RETRIES, 0, false};
        return;
    }
    const Entry& e = ref == PIV_KEY_PUK ? record_.puk : record_.pin;
    *out = {e.total, e.remaining, e.isDefault != 0};
}

bool OwnPin::verify(uint8_t ref, const uint8_t field[PIV_PIN_FIELD_LEN]) {
    if (mode_ != Mode::ON) return false;
    Record next = record_;
    Entry& e = ref == PIV_KEY_PUK ? next.puk : next.pin;
    uint8_t candidate[VERIFIER_LEN];
    if (e.remaining == 0 ||
        !core::PinManager::instance().computeKdfVerifier(field, PIV_PIN_FIELD_LEN, e.salt, candidate)) {
        return false;
    }
    // The attempt is stored before the comparison decides it.
    e.remaining--;
    if (!store(next)) return false;
    if (!crypto::equalConstTime(candidate, e.verifier, VERIFIER_LEN)) {
        if (ref == PIV_KEY_PIN) epoch_++;
        return false;
    }
    e.remaining = e.total;
    if (!store(next)) LOG_E(TAG, "PIV attempts not restored in storage");
    return true;
}

bool OwnPin::set(uint8_t ref, const uint8_t field[PIV_PIN_FIELD_LEN]) {
    if (mode_ != Mode::ON) return false;
    Record next = record_;
    Entry& e = ref == PIV_KEY_PUK ? next.puk : next.pin;
    if (!seal(&e, ref, field, e.total) || !store(next)) return false;
    if (ref == PIV_KEY_PIN) epoch_++;
    return true;
}

} // namespace cdc::mod_piv
