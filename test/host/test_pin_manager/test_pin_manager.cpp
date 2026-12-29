/**
 * \file
 * \brief Host unit test for the PIN storage of PinManager.
 *
 * Compiles components/cdc_core/src/PinManager.cpp on the host against models
 * of NVS and the TROPIC01 R-Memory. A reboot destroys the RAM state and keeps
 * both stores. Covers the states derived from slot 0 and the NVS record, the
 * first PIN, the single change path, the persisted failed-attempt counters
 * of keypad and remote input, the lockout window schedule, the block reason
 * the PIN entry shows, and the refusal of every record write the supply cannot
 * carry.
 */

#include <cstdint>
#include <cstring>
#include <map>
#include <new>
#include <string>
#include <vector>

#include "cdc_hal/ISecureElement.h"

// The test reconstructs the singleton to model a reboot.
#define private public
#include "cdc_core/PinManager.h"
#undef private

#include "../../../components/cdc_core/src/PinManager.cpp"
#include "../fakes/CryptoFake.h"
#include "../fakes/PowerManagerModel.h"

#include <unity.h>

/** \brief Feedback reports to the badge user, recorded in order. */
struct Report {
    feedback_service_t service;
    feedback_op_t op;
    feedback_result_t result;
};
static std::vector<Report> s_reports;
extern "C" void feedback_report(feedback_service_t service, feedback_op_t op, feedback_result_t result) {
    s_reports.push_back({service, op, result});
}

using cdc::core::PinManager;
using cdc::hal::ISecureElement;
using cdc::hal::SeResult;

static const char* const kOwnerPin = "4711";
static const char* const kNewPin = "8642";
static const char* const kWrongPin = "0000";
static const char* const kFormerDefaultPin = "123456";
static constexpr uint8_t kMaxRetries = 3;
static constexpr PinManager::PinInput kKeypad = PinManager::PinInput::KEYPAD;
static constexpr PinManager::PinInput kRemote = PinManager::PinInput::REMOTE;

/** \brief Thrown by a model to cut power in the middle of an operation. */
struct PowerLoss {};

/** \brief When a model cuts power relative to the store it is asked to make. */
enum class Cut { NONE, BEFORE_STORE, AFTER_STORE };

// ---------------------------------------------------------------------------
// NVS model: a blob write replaces the old value in one step
// ---------------------------------------------------------------------------

struct NvsModel {
    std::map<std::string, std::vector<uint8_t>> blobs;
    esp_err_t setError = ESP_OK;
    esp_err_t getError = ESP_OK;
    Cut cut = Cut::NONE;
    unsigned writes = 0;
    unsigned failFromWrite = UINT32_MAX;  ///< writes with this index and later fail
};

static NvsModel s_nvs;
static std::string s_openNs;

static std::string nvsKey(const char* key) { return s_openNs + "/" + key; }

esp_err_t nvs_open(const char* ns, nvs_open_mode_t, nvs_handle_t* handle) {
    s_openNs = ns;
    *handle = 1;
    return ESP_OK;
}

void nvs_close(nvs_handle_t) {}

esp_err_t nvs_get_blob(nvs_handle_t, const char* key, void* out, size_t* length) {
    if (s_nvs.getError != ESP_OK) return s_nvs.getError;
    auto it = s_nvs.blobs.find(nvsKey(key));
    if (it == s_nvs.blobs.end()) return ESP_ERR_NVS_NOT_FOUND;
    if (it->second.size() > *length) return ESP_ERR_NVS_INVALID_LENGTH;
    std::memcpy(out, it->second.data(), it->second.size());
    *length = it->second.size();
    return ESP_OK;
}

esp_err_t nvs_set_blob(nvs_handle_t, const char* key, const void* value, size_t length) {
    if (s_nvs.cut == Cut::BEFORE_STORE) { s_nvs.cut = Cut::NONE; throw PowerLoss{}; }
    if (s_nvs.setError != ESP_OK) return s_nvs.setError;
    if (s_nvs.writes >= s_nvs.failFromWrite) return ESP_FAIL;
    const uint8_t* v = static_cast<const uint8_t*>(value);
    s_nvs.blobs[nvsKey(key)].assign(v, v + length);
    s_nvs.writes++;
    if (s_nvs.cut == Cut::AFTER_STORE) { s_nvs.cut = Cut::NONE; throw PowerLoss{}; }
    return ESP_OK;
}

esp_err_t nvs_commit(nvs_handle_t) { return ESP_OK; }

static std::vector<uint8_t>* storedRecord() {
    auto it = s_nvs.blobs.find(std::string(PinManager::NVS_NAMESPACE) + "/" + PinManager::NVS_KEY_RECORD);
    return it == s_nvs.blobs.end() ? nullptr : &it->second;
}

// ---------------------------------------------------------------------------
// Secure element model: R-Memory survives a reboot of the ESP32
// ---------------------------------------------------------------------------

class ModelSe : public ISecureElement {
public:
    std::map<uint16_t, std::vector<uint8_t>> rmem;
    SeResult readResult = SeResult::OK;
    SeResult writeResult = SeResult::OK;
    Cut writeCut = Cut::NONE;
    uint8_t nextRandom = 1;

    bool init() override { return true; }
    bool start() override { return true; }
    void stop() override {}
    cdc::core::ServiceState getState() const override { return cdc::core::ServiceState{}; }
    const char* getName() const override { return "model"; }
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
    SeResult rmemRead(uint16_t slot, uint8_t* data, uint16_t maxLen, uint16_t* actual) override {
        if (readResult != SeResult::OK) return readResult;
        auto it = rmem.find(slot);
        if (it == rmem.end()) { if (actual) *actual = 0; return SeResult::SLOT_EMPTY; }
        if (it->second.size() > maxLen) return SeResult::INVALID_PARAM;
        std::memcpy(data, it->second.data(), it->second.size());
        if (actual) *actual = static_cast<uint16_t>(it->second.size());
        return SeResult::OK;
    }
    SeResult rmemWrite(uint16_t slot, const uint8_t* d, uint16_t n) override {
        if (writeCut == Cut::BEFORE_STORE) { writeCut = Cut::NONE; throw PowerLoss{}; }
        if (rmem.count(slot)) return SeResult::SLOT_OCCUPIED;
        rmem[slot].assign(d, d + n);
        if (writeCut == Cut::AFTER_STORE) { writeCut = Cut::NONE; throw PowerLoss{}; }
        return writeResult;
    }
    SeResult rmemErase(uint16_t slot) override { rmem.erase(slot); return SeResult::OK; }
    SeResult rmemWriteWithHeader(uint16_t, uint8_t, const char*, uint8_t, const uint8_t*, uint16_t) override {
        return SeResult::NOT_SUPPORTED;
    }
    SeResult rmemReadWithHeader(uint16_t, RMemHeader*, uint8_t*, uint16_t, uint16_t*) override {
        return SeResult::NOT_SUPPORTED;
    }
    bool getRandom(uint8_t* b, uint16_t n) override { return getRandomStrict(b, n); }
    bool getRandomStrict(uint8_t* b, uint16_t n) override {
        for (uint16_t i = 0; i < n; i++) b[i] = nextRandom++;
        return true;
    }
    bool getChipId(uint8_t*, uint8_t) override { return false; }
    bool getFwVersion(uint8_t[4], uint8_t[4]) override { return false; }
    bool fwUpdateRecommended() const override { return false; }
    uint16_t getRmemSlotSize() const override { return RMEM_SLOT_SIZE; }

    bool hasSecret() const { return rmem.count(PinManager::RMEM_SLOT_DEVICE_SECRET) != 0; }
};

static ModelSe s_se;
static ISecureElement* s_seInstance = &s_se;
static int64_t s_nowUs = 0;

static PowerManagerModel s_power;

namespace cdc::hal {
ISecureElement* getSecureElementInstance() { return s_seInstance; }
IPowerManager* getPowerManagerInstance() { return &s_power; }
}

void esp_fill_random(void* buf, size_t len) { std::memset(buf, 0x5A, len); }
int64_t esp_timer_get_time(void) { return s_nowUs; }
extern "C" void log_write(log_level_t, const char*, const char*, ...) {}

// ---------------------------------------------------------------------------
// Helpers
// ---------------------------------------------------------------------------

/** \brief Reboots the ESP32: RAM state is lost, NVS and R-Memory stay. */
static PinManager& reboot() {
    PinManager& pm = PinManager::instance();
    pm.~PinManager();
    new (&pm) PinManager();
    pm.init();
    return pm;
}

/** \brief Runs one operation that loses power, then reboots. */
template <typename Op>
static PinManager& powerLossDuring(Op op) {
    bool cut = false;
    try {
        op();
    } catch (const PowerLoss&) {
        cut = true;
    }
    TEST_ASSERT_TRUE_MESSAGE(cut, "the modelled power loss did not happen");
    return reboot();
}

static PinManager& provisioned() {
    PinManager& pm = reboot();
    TEST_ASSERT_TRUE(pm.setInitialBadgePin(kOwnerPin));
    return pm;
}

static void advanceMs(uint32_t ms) { s_nowUs += static_cast<int64_t>(ms) * 1000; }

void setUp(void) {
    s_nvs = NvsModel{};
    s_se.rmem.clear();
    s_se.readResult = SeResult::OK;
    s_se.writeResult = SeResult::OK;
    s_se.writeCut = Cut::NONE;
    s_seInstance = &s_se;
    s_power = PowerManagerModel{};
    s_nowUs = 0;
    s_reports.clear();
}

void tearDown(void) {}

/** \brief Asserts that exactly one badge CHANGE_PIN report with `result` arrived, then clears. */
static void assertOneChangeReport(feedback_result_t result) {
    TEST_ASSERT_EQUAL_size_t(1, s_reports.size());
    TEST_ASSERT_EQUAL(FEEDBACK_SVC_BADGE, s_reports[0].service);
    TEST_ASSERT_EQUAL(FEEDBACK_OP_CHANGE_PIN, s_reports[0].op);
    TEST_ASSERT_EQUAL(result, s_reports[0].result);
    s_reports.clear();
}

// ---------------------------------------------------------------------------
// States
// ---------------------------------------------------------------------------

void test_empty_slot0_is_not_provisioned_without_default_pin(void) {
    PinManager& pm = reboot();
    TEST_ASSERT_FALSE(pm.isPinSet());
    TEST_ASSERT_FALSE(pm.isBadgeBlocked());
    TEST_ASSERT_FALSE(pm.verifyBadgePin(kFormerDefaultPin, kKeypad));
    TEST_ASSERT_FALSE(pm.verifyPW1(PinManager::DEFAULT_PW1));
    TEST_ASSERT_FALSE(pm.changeBadgePin(kFormerDefaultPin, kNewPin, kKeypad));
    TEST_ASSERT_EQUAL_UINT(0, s_nvs.writes);
    TEST_ASSERT_FALSE(s_se.hasSecret());
}

void test_record_without_secret_is_ignored(void) {
    provisioned();
    s_se.rmem.clear();
    PinManager& pm = reboot();
    TEST_ASSERT_FALSE(pm.isPinSet());
    TEST_ASSERT_FALSE(pm.verifyBadgePin(kOwnerPin, kKeypad));
}

void test_first_pin_provisions_and_survives_reboot(void) {
    PinManager& pm = provisioned();
    TEST_ASSERT_TRUE(pm.isPinSet());
    TEST_ASSERT_TRUE(s_se.hasSecret());
    TEST_ASSERT_EQUAL_UINT(PinManager::DEVICE_SECRET_SIZE,
                           s_se.rmem[PinManager::RMEM_SLOT_DEVICE_SECRET].size());
    TEST_ASSERT_NOT_NULL(storedRecord());

    PinManager& after = reboot();
    TEST_ASSERT_TRUE(after.isPinSet());
    TEST_ASSERT_FALSE(after.verifyBadgePin(kWrongPin, kKeypad));
    TEST_ASSERT_TRUE(after.verifyBadgePin(kOwnerPin, kKeypad));
    TEST_ASSERT_TRUE(after.verifyPW1(PinManager::DEFAULT_PW1));
    TEST_ASSERT_TRUE(after.verifyPW3(PinManager::DEFAULT_PW3));
}

void test_first_pin_refused_once_provisioned(void) {
    PinManager& pm = provisioned();
    const std::vector<uint8_t> secret = s_se.rmem[PinManager::RMEM_SLOT_DEVICE_SECRET];
    TEST_ASSERT_FALSE(pm.setInitialBadgePin(kNewPin));
    TEST_ASSERT_TRUE(secret == s_se.rmem[PinManager::RMEM_SLOT_DEVICE_SECRET]);
    TEST_ASSERT_TRUE(reboot().verifyBadgePin(kOwnerPin, kKeypad));
}

void test_first_pin_format_checked(void) {
    PinManager& pm = reboot();
    TEST_ASSERT_FALSE(pm.setInitialBadgePin("12"));
    TEST_ASSERT_FALSE(pm.setInitialBadgePin("12a4"));
    TEST_ASSERT_FALSE(pm.setInitialBadgePin("123456789"));
    TEST_ASSERT_FALSE(pm.isPinSet());
    TEST_ASSERT_FALSE(s_se.hasSecret());
}

void test_secret_without_record_locks_until_wipe(void) {
    provisioned();
    const std::vector<uint8_t> secret = s_se.rmem[PinManager::RMEM_SLOT_DEVICE_SECRET];
    s_nvs.blobs.clear();
    const unsigned writes = s_nvs.writes;

    PinManager& pm = reboot();
    TEST_ASSERT_FALSE(pm.init());
    TEST_ASSERT_TRUE(pm.isWipeRequired());
    TEST_ASSERT_TRUE(pm.isPinSet());
    TEST_ASSERT_TRUE(pm.isBadgeBlocked());
    TEST_ASSERT_FALSE(pm.verifyBadgePin(kOwnerPin, kKeypad));
    TEST_ASSERT_FALSE(pm.setInitialBadgePin(kNewPin));
    TEST_ASSERT_FALSE(pm.verifyPW1(PinManager::DEFAULT_PW1));
    TEST_ASSERT_FALSE(pm.setPW1("654321"));
    TEST_ASSERT_FALSE(pm.setDuressPin("9999"));

    TEST_ASSERT_NULL(storedRecord());
    TEST_ASSERT_EQUAL_UINT(writes, s_nvs.writes);
    TEST_ASSERT_TRUE(secret == s_se.rmem[PinManager::RMEM_SLOT_DEVICE_SECRET]);

    // The full wipe erases NVS and R-Memory: the badge is not provisioned and
    // takes a first PIN again.
    s_nvs.blobs.clear();
    s_se.rmem.clear();
    PinManager& wiped = reboot();
    TEST_ASSERT_FALSE(wiped.isWipeRequired());
    TEST_ASSERT_FALSE(wiped.isPinSet());
    TEST_ASSERT_TRUE(wiped.getBadgeBlock() == PinManager::BadgeBlock::NONE);
    TEST_ASSERT_TRUE(wiped.setInitialBadgePin(kNewPin));
    TEST_ASSERT_TRUE(reboot().verifyBadgePin(kNewPin, kKeypad));
}

void test_unreadable_record_locks_and_stays_untouched(void) {
    provisioned();
    std::vector<uint8_t>* rec = storedRecord();
    TEST_ASSERT_NOT_NULL(rec);
    rec->pop_back();
    const std::vector<uint8_t> truncated = *rec;

    PinManager& pm = reboot();
    TEST_ASSERT_TRUE(pm.isBadgeBlocked());
    TEST_ASSERT_TRUE(pm.isPW1Blocked());
    TEST_ASSERT_FALSE(pm.verifyPW1(PinManager::DEFAULT_PW1));
    uint8_t zeroHash[PinManager::BADGE_HASH_SIZE] = {};
    TEST_ASSERT_FALSE(pm.verifyBadgePinHashCounted(zeroHash, kRemote));
    TEST_ASSERT_TRUE(truncated == *storedRecord());

    s_nvs.getError = ESP_FAIL;
    s_nvs.blobs.clear();
    PinManager& failing = reboot();
    TEST_ASSERT_TRUE(failing.isPinSet());
    TEST_ASSERT_TRUE(failing.isBadgeBlocked());
}

void test_invalid_counter_value_locks(void) {
    provisioned();
    (*storedRecord())[PinManager::VERIFIER_SIZE] = kMaxRetries + 1;
    PinManager& pm = reboot();
    TEST_ASSERT_TRUE(pm.isBadgeBlocked());
    TEST_ASSERT_FALSE(pm.verifyBadgePin(kOwnerPin, kKeypad));
}

void test_unreachable_chip_locks_and_recovers(void) {
    provisioned();
    s_se.readResult = SeResult::SESSION_REQUIRED;
    PinManager& pm = reboot();
    TEST_ASSERT_FALSE(pm.init());
    TEST_ASSERT_FALSE(pm.isWipeRequired());
    TEST_ASSERT_TRUE(pm.isPinSet());
    TEST_ASSERT_TRUE(pm.isBadgeBlocked());
    TEST_ASSERT_FALSE(pm.verifyBadgePin(kOwnerPin, kKeypad));
    TEST_ASSERT_FALSE(pm.verifyBadgePin(kFormerDefaultPin, kKeypad));
    TEST_ASSERT_FALSE(pm.setInitialBadgePin(kNewPin));

    s_se.readResult = SeResult::OK;
    TEST_ASSERT_TRUE(pm.verifyBadgePin(kOwnerPin, kKeypad));
}

void test_no_secure_element_locks(void) {
    provisioned();
    s_seInstance = nullptr;
    PinManager& pm = reboot();
    TEST_ASSERT_TRUE(pm.isPinSet());
    TEST_ASSERT_TRUE(pm.isBadgeBlocked());
    TEST_ASSERT_FALSE(pm.setInitialBadgePin(kNewPin));
}

void test_badge_block_names_the_reason(void) {
    PinManager& pm = provisioned();
    TEST_ASSERT_TRUE(pm.getBadgeBlock() == PinManager::BadgeBlock::NONE);
    for (uint8_t i = 0; i < kMaxRetries; i++) {
        TEST_ASSERT_FALSE(pm.verifyBadgePin(kWrongPin, kKeypad));
    }
    TEST_ASSERT_TRUE(pm.getBadgeBlock() == PinManager::BadgeBlock::TIMER);
    advanceMs(PinManager::lockoutDurationMs(1));
    pm.checkAndResetExpiredLockout();
    TEST_ASSERT_TRUE(pm.getBadgeBlock() == PinManager::BadgeBlock::NONE);

    s_se.readResult = SeResult::SESSION_REQUIRED;
    PinManager& unreachable = reboot();
    TEST_ASSERT_TRUE(unreachable.isBadgeBlocked());
    TEST_ASSERT_TRUE(unreachable.getBadgeBlock() == PinManager::BadgeBlock::UNAVAILABLE);
    s_se.readResult = SeResult::OK;
    TEST_ASSERT_TRUE(unreachable.verifyBadgePin(kOwnerPin, kKeypad));
    TEST_ASSERT_TRUE(unreachable.getBadgeBlock() == PinManager::BadgeBlock::NONE);

    s_nvs.blobs.clear();
    PinManager& lost = reboot();
    TEST_ASSERT_TRUE(lost.isBadgeBlocked());
    TEST_ASSERT_TRUE(lost.getBadgeBlock() == PinManager::BadgeBlock::RECORD_LOST);
}

void test_verifier_bound_to_device_secret(void) {
    provisioned();
    s_se.rmem[PinManager::RMEM_SLOT_DEVICE_SECRET][0] ^= 0xFF;
    TEST_ASSERT_FALSE(reboot().verifyBadgePin(kOwnerPin, kKeypad));
}

/** \brief Offsets in the NVS record, in the order of the PinManager.h description. */
static constexpr size_t kOffPw1Salt = PinManager::VERIFIER_SIZE + 2;
static constexpr size_t kOffPw1Verifier = kOffPw1Salt + 2 * PinManager::SALT_SIZE;
static constexpr size_t kOffDuressSalt = kOffPw1Verifier + 2 * PinManager::VERIFIER_SIZE + 3;
static constexpr size_t kOffDuressVerifier = kOffDuressSalt + PinManager::SALT_SIZE;
static const char* const kDuressPin = "9999";

void test_record_alone_does_not_verify(void) {
    PinManager& pm = provisioned();
    TEST_ASSERT_TRUE(pm.setDuressPin(kDuressPin));
    const std::vector<uint8_t> rec = *storedRecord();
    TEST_ASSERT_EQUAL_UINT(PinManager::RECORD_SIZE, rec.size());

    // No stored value equals the plain hash an offline attacker can compute.
    uint8_t plain[PinManager::KDF_HASH_SIZE];
    TEST_ASSERT_TRUE(pm.computeKdfHash(PinManager::DEFAULT_PW1, &rec[kOffPw1Salt], plain));
    TEST_ASSERT_FALSE(std::memcmp(plain, &rec[kOffPw1Verifier], sizeof(plain)) == 0);
    TEST_ASSERT_TRUE(pm.computeKdfHash(kDuressPin, &rec[kOffDuressSalt], plain));
    TEST_ASSERT_FALSE(std::memcmp(plain, &rec[kOffDuressVerifier], sizeof(plain)) == 0);
    uint8_t badgeHash[PinManager::BADGE_HASH_SIZE];
    TEST_ASSERT_TRUE(PinManager::computeBadgeHash(kOwnerPin, badgeHash));
    TEST_ASSERT_FALSE(std::memcmp(badgeHash, rec.data(), sizeof(badgeHash)) == 0);

    // The same record next to another device secret verifies nothing.
    s_se.rmem[PinManager::RMEM_SLOT_DEVICE_SECRET].assign(PinManager::DEVICE_SECRET_SIZE, 0x00);
    PinManager& other = reboot();
    TEST_ASSERT_FALSE(other.matchesPW1(PinManager::DEFAULT_PW1));
    TEST_ASSERT_FALSE(other.matchesPW3(PinManager::DEFAULT_PW3));
    TEST_ASSERT_TRUE(other.hasDuressPin());
    TEST_ASSERT_FALSE(other.isDuressPin(kDuressPin));
    TEST_ASSERT_FALSE(other.verifyPW1(PinManager::DEFAULT_PW1));
    TEST_ASSERT_FALSE(other.verifyBadgePin(kOwnerPin, kKeypad));
}

void test_openpgp_and_duress_verify_and_change(void) {
    PinManager& pm = provisioned();
    TEST_ASSERT_TRUE(pm.matchesPW1(PinManager::DEFAULT_PW1));
    TEST_ASSERT_FALSE(pm.matchesPW1("654321"));
    TEST_ASSERT_EQUAL_UINT8(kMaxRetries, pm.getPW1Retries());
    TEST_ASSERT_EQUAL_UINT8(6, pm.getPW1Length());
    TEST_ASSERT_EQUAL_UINT8(8, pm.getPW3Length());
    const uint32_t changes = pm.pwChangeCount();
    TEST_ASSERT_TRUE(pm.changePW1(PinManager::DEFAULT_PW1, "6543210"));
    TEST_ASSERT_TRUE(pm.changePW3(PinManager::DEFAULT_PW3, "87654321"));
    const uint8_t raw[PinManager::KDF_HASH_SIZE] = {1, 2, 3};
    TEST_ASSERT_TRUE(pm.setPW3Raw(raw, sizeof(raw)));
    TEST_ASSERT_EQUAL_UINT32(changes + 3, pm.pwChangeCount());
    TEST_ASSERT_TRUE(pm.setDuressPin(kDuressPin));

    PinManager& after = reboot();
    TEST_ASSERT_EQUAL_UINT8(7, after.getPW1Length());
    TEST_ASSERT_EQUAL_UINT8(PinManager::KDF_HASH_SIZE, after.getPW3Length());
    TEST_ASSERT_FALSE(after.verifyPW1(PinManager::DEFAULT_PW1));
    TEST_ASSERT_TRUE(after.verifyPW1("6543210"));
    TEST_ASSERT_TRUE(after.verifyPW3Raw(raw, sizeof(raw)));
    TEST_ASSERT_FALSE(after.matchesPW3("87654321"));
    TEST_ASSERT_TRUE(after.isDuressPin(kDuressPin));
    TEST_ASSERT_FALSE(after.isDuressPin(kOwnerPin));
    TEST_ASSERT_TRUE(after.clearDuressPin());
    TEST_ASSERT_FALSE(reboot().isDuressPin(kDuressPin));
}

void test_unreadable_secret_keeps_openpgp_pin(void) {
    PinManager& pm = provisioned();
    s_se.readResult = SeResult::ERROR;
    TEST_ASSERT_FALSE(pm.setPW1("654321"));
    TEST_ASSERT_FALSE(pm.verifyPW1(PinManager::DEFAULT_PW1));
    TEST_ASSERT_EQUAL_UINT8(kMaxRetries, pm.getPW1Retries());
    s_se.readResult = SeResult::OK;
    TEST_ASSERT_TRUE(pm.verifyPW1(PinManager::DEFAULT_PW1));
}

// ---------------------------------------------------------------------------
// Failed-attempt counter
// ---------------------------------------------------------------------------

void test_counter_survives_reboot(void) {
    PinManager& pm = provisioned();
    TEST_ASSERT_FALSE(pm.verifyBadgePin(kWrongPin, kKeypad));
    TEST_ASSERT_FALSE(pm.verifyBadgePin(kWrongPin, kKeypad));

    PinManager& after = reboot();
    TEST_ASSERT_EQUAL_UINT8(1, after.getBadgeRetries());
    TEST_ASSERT_FALSE(after.verifyBadgePin(kWrongPin, kKeypad));
    TEST_ASSERT_TRUE(after.isBadgeBlocked());

    PinManager& locked = reboot();
    TEST_ASSERT_TRUE(locked.isBadgeBlocked());
    TEST_ASSERT_EQUAL_UINT8(1, locked.getBadgeLockoutCount());
    TEST_ASSERT_FALSE(locked.verifyBadgePin(kOwnerPin, kKeypad));

    advanceMs(PinManager::lockoutDurationMs(1));
    TEST_ASSERT_TRUE(locked.verifyBadgePin(kOwnerPin, kKeypad));
    TEST_ASSERT_EQUAL_UINT8(0, reboot().getBadgeLockoutCount());
    TEST_ASSERT_EQUAL_UINT8(kMaxRetries, PinManager::instance().getBadgeRetries());
}

void test_expired_lockout_window_survives_reboot(void) {
    PinManager& pm = provisioned();
    for (uint8_t i = 0; i < kMaxRetries; i++) {
        TEST_ASSERT_FALSE(pm.verifyBadgePin(kWrongPin, kKeypad));
    }
    advanceMs(PinManager::lockoutDurationMs(1));
    pm.checkAndResetExpiredLockout();

    PinManager& after = reboot();
    TEST_ASSERT_EQUAL_UINT8(kMaxRetries, after.getBadgeRetries());
    TEST_ASSERT_FALSE(after.isLockoutActive());
    TEST_ASSERT_EQUAL_UINT8(1, after.getBadgeLockoutCount());
}

void test_lockout_window_doubles_and_is_capped(void) {
    TEST_ASSERT_EQUAL_UINT32(PinManager::LOCKOUT_BASE_MS, PinManager::lockoutDurationMs(0));
    TEST_ASSERT_EQUAL_UINT32(PinManager::LOCKOUT_BASE_MS, PinManager::lockoutDurationMs(1));
    TEST_ASSERT_EQUAL_UINT32(PinManager::LOCKOUT_BASE_MS * 2, PinManager::lockoutDurationMs(2));
    TEST_ASSERT_EQUAL_UINT32(PinManager::LOCKOUT_BASE_MS * 4, PinManager::lockoutDurationMs(3));
    TEST_ASSERT_EQUAL_UINT32(PinManager::LOCKOUT_BASE_MS * 8, PinManager::lockoutDurationMs(4));
    const uint32_t cap = PinManager::LOCKOUT_BASE_MS << PinManager::LOCKOUT_MAX_SHIFT;
    TEST_ASSERT_EQUAL_UINT32(cap, PinManager::lockoutDurationMs(PinManager::LOCKOUT_MAX_SHIFT + 1));
    TEST_ASSERT_EQUAL_UINT32(cap, PinManager::lockoutDurationMs(PinManager::LOCKOUT_MAX_SHIFT + 2));
    TEST_ASSERT_EQUAL_UINT32(cap, PinManager::lockoutDurationMs(255));
}

void test_attempt_stored_before_result(void) {
    provisioned();
    reboot();

    // Power lost right after the attempt reached NVS: the attempt counts.
    s_nvs.cut = Cut::AFTER_STORE;
    PinManager& pm = powerLossDuring([] { PinManager::instance().verifyBadgePin(kOwnerPin, kKeypad); });
    TEST_ASSERT_EQUAL_UINT8(kMaxRetries - 1, pm.getBadgeRetries());

    // Attempt not storable: no answer, not even for the right PIN.
    s_nvs.setError = ESP_FAIL;
    TEST_ASSERT_FALSE(pm.verifyBadgePin(kOwnerPin, kKeypad));
    TEST_ASSERT_EQUAL_UINT8(kMaxRetries - 1, pm.getBadgeRetries());
    s_nvs.setError = ESP_OK;
    TEST_ASSERT_TRUE(pm.verifyBadgePin(kOwnerPin, kKeypad));
}

void test_pw1_attempt_stored_before_result(void) {
    provisioned();
    s_nvs.cut = Cut::AFTER_STORE;
    PinManager& pm = powerLossDuring([] { PinManager::instance().verifyPW1("999999"); });
    TEST_ASSERT_EQUAL_UINT8(kMaxRetries - 1, pm.getPW1Retries());
}

void test_ctap_hash_path_shares_verifier(void) {
    PinManager& pm = provisioned();
    uint8_t hash[PinManager::BADGE_HASH_SIZE];
    TEST_ASSERT_TRUE(PinManager::computeBadgeHash(kOwnerPin, hash));
    TEST_ASSERT_TRUE(pm.verifyBadgePinHashCounted(hash, kRemote));
    uint8_t zeroHash[PinManager::BADGE_HASH_SIZE] = {};
    TEST_ASSERT_FALSE(pm.verifyBadgePinHashCounted(zeroHash, kRemote));
}

// Without a digest nothing matches, and no verifier is replaced.
void test_hash_error_matches_nothing(void) {
    PinManager& pm = provisioned();
    uint8_t hash[PinManager::BADGE_HASH_SIZE];
    TEST_ASSERT_TRUE(PinManager::computeBadgeHash(kOwnerPin, hash));
    crypto_fake::g_fail = true;
    const bool computed = PinManager::computeBadgeHash(kOwnerPin, hash);
    const bool badge = pm.verifyBadgePin(kOwnerPin, kKeypad);
    const bool remote = pm.verifyBadgePinHashCounted(hash, kRemote);
    const bool pw1 = pm.verifyPW1(kFormerDefaultPin);
    const bool changed = pm.changeBadgePin(kOwnerPin, kNewPin, kKeypad);
    crypto_fake::g_fail = false;
    TEST_ASSERT_FALSE(computed);
    TEST_ASSERT_FALSE(badge);
    TEST_ASSERT_FALSE(remote);
    TEST_ASSERT_FALSE(pw1);
    TEST_ASSERT_FALSE(changed);
    TEST_ASSERT_TRUE(pm.verifyBadgePin(kOwnerPin, kKeypad));
    TEST_ASSERT_TRUE(pm.verifyPW1(kFormerDefaultPin));
}

// The FIDO2 key agreement key is regenerated when this count moves.
void test_mismatch_count_covers_every_badge_path(void) {
    PinManager& pm = provisioned();
    const uint32_t start = pm.badgeMismatchCount();
    uint8_t hash[PinManager::BADGE_HASH_SIZE];
    TEST_ASSERT_TRUE(PinManager::computeBadgeHash(kOwnerPin, hash));
    TEST_ASSERT_TRUE(pm.verifyBadgePin(kOwnerPin, kKeypad));
    TEST_ASSERT_TRUE(pm.verifyBadgePinHashCounted(hash, kRemote));
    TEST_ASSERT_EQUAL_UINT32(start, pm.badgeMismatchCount());

    TEST_ASSERT_FALSE(pm.verifyBadgePin(kWrongPin, kKeypad));
    TEST_ASSERT_FALSE(pm.changeBadgePin(kWrongPin, kNewPin, kKeypad));
    uint8_t zeroHash[PinManager::BADGE_HASH_SIZE] = {};
    TEST_ASSERT_FALSE(pm.verifyBadgePinHashCounted(zeroHash, kRemote));
    TEST_ASSERT_EQUAL_UINT32(start + 3, pm.badgeMismatchCount());
}

// ---------------------------------------------------------------------------
// Remote input counter
// ---------------------------------------------------------------------------

void test_remote_duress_pin_needs_a_stored_attempt(void) {
    using RemotePin = PinManager::RemotePin;
    PinManager& pm = provisioned();
    TEST_ASSERT_TRUE(pm.verifyRemotePin(kDuressPin) == RemotePin::NONE);  // none armed
    TEST_ASSERT_TRUE(pm.verifyRemotePin(kOwnerPin) == RemotePin::BADGE);
    TEST_ASSERT_TRUE(pm.setDuressPin(kDuressPin));

    // Without a stored attempt nothing tells whether the PIN is the duress PIN.
    s_power.writeSafe = false;
    TEST_ASSERT_TRUE(pm.verifyRemotePin(kDuressPin) == RemotePin::NONE);
    TEST_ASSERT_EQUAL_UINT8(kMaxRetries, pm.getRemoteRetries());
    s_power.writeSafe = true;

    TEST_ASSERT_TRUE(pm.verifyRemotePin(kWrongPin) == RemotePin::NONE);
    TEST_ASSERT_TRUE(pm.verifyRemotePin(kDuressPin) == RemotePin::DURESS);
    TEST_ASSERT_TRUE(pm.verifyRemotePin(kWrongPin) == RemotePin::NONE);
    TEST_ASSERT_TRUE(pm.isRemoteBlocked());
    TEST_ASSERT_TRUE(pm.verifyRemotePin(kDuressPin) == RemotePin::NONE);
}

void test_remote_failures_leave_keypad_untouched(void) {
    PinManager& pm = provisioned();
    TEST_ASSERT_TRUE(pm.setDuressPin(kDuressPin));
    const uint32_t start = pm.badgeMismatchCount();

    // To the badge PIN check a duress PIN is one more wrong remote attempt.
    TEST_ASSERT_FALSE(pm.verifyBadgePin(kWrongPin, kRemote));
    TEST_ASSERT_FALSE(pm.verifyBadgePin(kDuressPin, kRemote));
    TEST_ASSERT_FALSE(pm.verifyBadgePin(kWrongPin, kRemote));
    TEST_ASSERT_EQUAL_UINT32(start + kMaxRetries, pm.badgeMismatchCount());
    TEST_ASSERT_TRUE(pm.hasDuressPin());

    TEST_ASSERT_EQUAL_UINT8(0, pm.getRemoteRetries());
    TEST_ASSERT_TRUE(pm.isRemoteBlocked());
    TEST_ASSERT_EQUAL_UINT8(kMaxRetries, pm.getBadgeRetries());
    TEST_ASSERT_EQUAL_UINT8(0, pm.getBadgeLockoutCount());
    TEST_ASSERT_FALSE(pm.isBadgeBlocked());
    TEST_ASSERT_FALSE(pm.isLockoutActive());

    // Exhausted remote input refuses the right PIN and uses no attempt.
    const unsigned writes = s_nvs.writes;
    TEST_ASSERT_FALSE(pm.verifyBadgePin(kOwnerPin, kRemote));
    uint8_t ownerHash[PinManager::BADGE_HASH_SIZE];
    TEST_ASSERT_TRUE(PinManager::computeBadgeHash(kOwnerPin, ownerHash));
    TEST_ASSERT_FALSE(pm.verifyBadgePinHashCounted(ownerHash, kRemote));
    TEST_ASSERT_FALSE(pm.changeBadgePin(ownerHash, kNewPin, kRemote));
    TEST_ASSERT_EQUAL_UINT(writes, s_nvs.writes);

    // The state survives a reboot; the keypad still accepts the PIN.
    PinManager& after = reboot();
    TEST_ASSERT_TRUE(after.isRemoteBlocked());
    TEST_ASSERT_FALSE(after.verifyBadgePin(kOwnerPin, kRemote));
    TEST_ASSERT_TRUE(after.verifyBadgePin(kOwnerPin, kKeypad));
}

void test_keypad_unlock_restores_remote_input(void) {
    PinManager& pm = provisioned();
    for (uint8_t i = 0; i < kMaxRetries; i++) {
        TEST_ASSERT_FALSE(pm.verifyBadgePin(kWrongPin, kRemote));
    }
    TEST_ASSERT_FALSE(pm.verifyBadgePin(kWrongPin, kKeypad));
    TEST_ASSERT_TRUE(pm.verifyBadgePin(kOwnerPin, kKeypad));
    TEST_ASSERT_EQUAL_UINT8(kMaxRetries, pm.getBadgeRetries());
    TEST_ASSERT_EQUAL_UINT8(kMaxRetries, pm.getRemoteRetries());

    PinManager& after = reboot();
    TEST_ASSERT_FALSE(after.isRemoteBlocked());
    TEST_ASSERT_TRUE(after.verifyBadgePin(kOwnerPin, kRemote));
}

void test_remote_success_restores_only_remote_counter(void) {
    PinManager& pm = provisioned();
    TEST_ASSERT_FALSE(pm.verifyBadgePin(kWrongPin, kKeypad));
    TEST_ASSERT_FALSE(pm.verifyBadgePin(kWrongPin, kRemote));
    TEST_ASSERT_FALSE(pm.verifyBadgePin(kWrongPin, kRemote));
    TEST_ASSERT_TRUE(pm.verifyBadgePin(kOwnerPin, kRemote));
    TEST_ASSERT_EQUAL_UINT8(kMaxRetries, pm.getRemoteRetries());
    TEST_ASSERT_EQUAL_UINT8(kMaxRetries - 1, pm.getBadgeRetries());
    TEST_ASSERT_EQUAL_UINT8(kMaxRetries - 1, reboot().getBadgeRetries());
}

void test_keypad_lockout_refuses_remote_input(void) {
    PinManager& pm = provisioned();
    for (uint8_t i = 0; i < kMaxRetries; i++) {
        TEST_ASSERT_FALSE(pm.verifyBadgePin(kWrongPin, kKeypad));
    }
    TEST_ASSERT_TRUE(pm.isRemoteBlocked());
    TEST_ASSERT_FALSE(pm.verifyBadgePin(kOwnerPin, kRemote));
    TEST_ASSERT_EQUAL_UINT8(kMaxRetries, pm.getRemoteRetries());

    advanceMs(PinManager::lockoutDurationMs(1));
    TEST_ASSERT_TRUE(pm.verifyBadgePin(kOwnerPin, kRemote));
    TEST_ASSERT_EQUAL_UINT8(1, pm.getBadgeLockoutCount());
}

void test_remote_attempt_stored_before_result(void) {
    provisioned();
    s_nvs.cut = Cut::AFTER_STORE;
    PinManager& pm = powerLossDuring([] { PinManager::instance().verifyBadgePin(kOwnerPin, kRemote); });
    TEST_ASSERT_EQUAL_UINT8(kMaxRetries - 1, pm.getRemoteRetries());
    TEST_ASSERT_EQUAL_UINT8(kMaxRetries, pm.getBadgeRetries());
}

void test_invalid_remote_counter_value_locks(void) {
    provisioned();
    (*storedRecord())[kOffDuressVerifier + PinManager::VERIFIER_SIZE] = kMaxRetries + 1;
    PinManager& pm = reboot();
    TEST_ASSERT_TRUE(pm.isRemoteBlocked());
    TEST_ASSERT_FALSE(pm.verifyBadgePin(kOwnerPin, kKeypad));
}

// ---------------------------------------------------------------------------
// Change path and interrupted writes
// ---------------------------------------------------------------------------

void test_change_requires_current_pin(void) {
    PinManager& pm = provisioned();
    TEST_ASSERT_FALSE(pm.changeBadgePin(kWrongPin, kNewPin, kKeypad));
    TEST_ASSERT_EQUAL_UINT8(kMaxRetries - 1, pm.getBadgeRetries());
    TEST_ASSERT_TRUE(pm.changeBadgePin(kOwnerPin, kNewPin, kKeypad));

    PinManager& after = reboot();
    TEST_ASSERT_FALSE(after.verifyBadgePin(kOwnerPin, kKeypad));
    TEST_ASSERT_TRUE(after.verifyBadgePin(kNewPin, kKeypad));
}

/** \brief Every badge and duress PIN change reports once; a PIN check reports nothing. */
void test_pin_changes_report_once(void) {
    PinManager& pm = provisioned();
    assertOneChangeReport(FEEDBACK_OK);

    TEST_ASSERT_TRUE(pm.verifyBadgePin(kOwnerPin, kKeypad));
    TEST_ASSERT_FALSE(pm.verifyBadgePin(kWrongPin, kRemote));
    TEST_ASSERT_TRUE(s_reports.empty());

    TEST_ASSERT_FALSE(pm.changeBadgePin(kWrongPin, kNewPin, kKeypad));
    assertOneChangeReport(FEEDBACK_FAILED);
    TEST_ASSERT_TRUE(pm.changeBadgePin(kOwnerPin, kNewPin, kRemote));
    assertOneChangeReport(FEEDBACK_OK);

    uint8_t newHash[PinManager::BADGE_HASH_SIZE];
    TEST_ASSERT_TRUE(PinManager::computeBadgeHash(kNewPin, newHash));
    TEST_ASSERT_TRUE(pm.changeBadgePin(newHash, kOwnerPin, kRemote));
    assertOneChangeReport(FEEDBACK_OK);

    TEST_ASSERT_TRUE(pm.setDuressPin("9999"));
    assertOneChangeReport(FEEDBACK_OK);
    TEST_ASSERT_TRUE(pm.clearDuressPin());
    assertOneChangeReport(FEEDBACK_OK);
}

// CTAP2 changePIN supplies the current PIN as LEFT(SHA256(PIN), 16).
/** \brief CTAP2 forcePINChange: a stored requirement that only a badge PIN change ends. */
void test_required_change_needs_a_new_pin(void) {
    PinManager& pm = provisioned();
    TEST_ASSERT_EQUAL_UINT8(std::strlen(kOwnerPin), pm.badgePinLength());
    TEST_ASSERT_FALSE(pm.isBadgePinChangeRequired());
    TEST_ASSERT_TRUE(pm.setBadgePinChangeRequired(true));

    PinManager& after = reboot();
    TEST_ASSERT_TRUE(after.isBadgePinChangeRequired());
    TEST_ASSERT_FALSE(after.changeBadgePin(kOwnerPin, kOwnerPin, kKeypad));
    TEST_ASSERT_TRUE(after.isBadgePinChangeRequired());
    TEST_ASSERT_TRUE(after.changeBadgePin(kOwnerPin, kNewPin, kKeypad));
    TEST_ASSERT_FALSE(after.isBadgePinChangeRequired());

    PinManager& changed = reboot();
    TEST_ASSERT_FALSE(changed.isBadgePinChangeRequired());
    TEST_ASSERT_EQUAL_UINT8(std::strlen(kNewPin), changed.badgePinLength());
    // Without a requirement the same PIN may be set again.
    TEST_ASSERT_TRUE(changed.changeBadgePin(kNewPin, kNewPin, kKeypad));
}

/** \brief CTAP2 minPINLength: stored in the record, binding on every input. */
void test_min_length_stored_in_record(void) {
    PinManager& fresh = reboot();
    TEST_ASSERT_TRUE(fresh.setMinPinLengthFloor(5, false));
    TEST_ASSERT_FALSE(fresh.setInitialBadgePin(kOwnerPin));
    TEST_ASSERT_TRUE(fresh.setInitialBadgePin("47110"));
    TEST_ASSERT_FALSE(fresh.isBadgePinChangeRequired());

    PinManager& pm = reboot();
    TEST_ASSERT_EQUAL_UINT8(5, pm.minPinLengthFloor());
    TEST_ASSERT_FALSE(pm.changeBadgePin("47110", kNewPin, kKeypad));
    TEST_ASSERT_TRUE(pm.setMinPinLengthFloor(6, false));
    TEST_ASSERT_TRUE(pm.isBadgePinChangeRequired());

    PinManager& after = reboot();
    TEST_ASSERT_EQUAL_UINT8(6, after.minPinLengthFloor());
    TEST_ASSERT_TRUE(after.isBadgePinChangeRequired());
    TEST_ASSERT_FALSE(after.changeBadgePin("47110", "86420", kKeypad));
    TEST_ASSERT_TRUE(after.changeBadgePin("47110", "864200", kKeypad));
    TEST_ASSERT_FALSE(after.isBadgePinChangeRequired());

    // A write that fails leaves minimum and requirement as stored.
    s_nvs.setError = ESP_FAIL;
    TEST_ASSERT_FALSE(after.setMinPinLengthFloor(8, true));
    s_nvs.setError = ESP_OK;
    TEST_ASSERT_EQUAL_UINT8(6, after.minPinLengthFloor());
    TEST_ASSERT_FALSE(after.isBadgePinChangeRequired());
}

void test_change_with_ctap_hash(void) {
    PinManager& pm = provisioned();
    uint8_t wrongHash[PinManager::BADGE_HASH_SIZE];
    uint8_t ownerHash[PinManager::BADGE_HASH_SIZE];
    TEST_ASSERT_TRUE(PinManager::computeBadgeHash(kWrongPin, wrongHash));
    TEST_ASSERT_TRUE(PinManager::computeBadgeHash(kOwnerPin, ownerHash));
    const uint32_t start = pm.badgeMismatchCount();

    TEST_ASSERT_FALSE(pm.changeBadgePin(wrongHash, kNewPin, kRemote));
    TEST_ASSERT_EQUAL_UINT8(kMaxRetries - 1, pm.getRemoteRetries());
    TEST_ASSERT_EQUAL_UINT8(kMaxRetries, pm.getBadgeRetries());
    TEST_ASSERT_EQUAL_UINT32(start + 1, pm.badgeMismatchCount());
    TEST_ASSERT_FALSE(pm.changeBadgePin(ownerHash, "12", kRemote));
    TEST_ASSERT_EQUAL_UINT8(kMaxRetries, pm.getRemoteRetries());
    TEST_ASSERT_TRUE(pm.changeBadgePin(ownerHash, kNewPin, kRemote));

    PinManager& after = reboot();
    TEST_ASSERT_FALSE(after.verifyBadgePin(kOwnerPin, kKeypad));
    TEST_ASSERT_TRUE(after.verifyBadgePin(kNewPin, kKeypad));
}

void test_change_rejects_duress_pin_and_bad_format(void) {
    PinManager& pm = provisioned();
    TEST_ASSERT_TRUE(pm.setDuressPin(kDuressPin));
    TEST_ASSERT_FALSE(pm.setDuressPin(kOwnerPin));
    // Only a verified current PIN counts as a match, so a refused new PIN
    // tells nothing to a caller whose attempt was not compared.
    const uint32_t matches = pm.badgeMatchCount();
    TEST_ASSERT_FALSE(pm.changeBadgePin(kOwnerPin, kDuressPin, kKeypad));
    TEST_ASSERT_EQUAL_UINT32(matches + 1, pm.badgeMatchCount());
    s_power.writeSafe = false;
    TEST_ASSERT_FALSE(pm.changeBadgePin(kOwnerPin, kDuressPin, kKeypad));
    TEST_ASSERT_EQUAL_UINT32(matches + 1, pm.badgeMatchCount());
    s_power.writeSafe = true;
    TEST_ASSERT_FALSE(pm.changeBadgePin(kOwnerPin, "12", kKeypad));
    TEST_ASSERT_TRUE(reboot().verifyBadgePin(kOwnerPin, kKeypad));
}

void test_failed_change_keeps_old_pin(void) {
    PinManager& pm = provisioned();
    // The change stores the attempt and the restored window, then the new
    // verifier: only the third write fails.
    s_nvs.failFromWrite = s_nvs.writes + 2;
    TEST_ASSERT_FALSE(pm.changeBadgePin(kOwnerPin, kNewPin, kKeypad));
    s_nvs.failFromWrite = UINT32_MAX;
    TEST_ASSERT_TRUE(pm.verifyBadgePin(kOwnerPin, kKeypad));
    TEST_ASSERT_FALSE(pm.verifyBadgePin(kNewPin, kKeypad));
    TEST_ASSERT_TRUE(reboot().verifyBadgePin(kOwnerPin, kKeypad));
}

void test_low_supply_stores_and_counts_nothing(void) {
    s_power.writeSafe = false;
    TEST_ASSERT_FALSE(reboot().setInitialBadgePin(kOwnerPin));
    TEST_ASSERT_FALSE(s_se.hasSecret());
    TEST_ASSERT_EQUAL_UINT(0, s_nvs.writes);

    s_power.writeSafe = true;
    PinManager& pm = provisioned();
    const std::vector<uint8_t> record = *storedRecord();
    const unsigned writes = s_nvs.writes;

    s_power.writeSafe = false;
    TEST_ASSERT_FALSE(pm.verifyBadgePin(kOwnerPin, kKeypad));
    TEST_ASSERT_TRUE(pm.isBatteryTooLowToStore());
    TEST_ASSERT_FALSE(pm.verifyBadgePin(kWrongPin, kRemote));
    TEST_ASSERT_FALSE(pm.verifyPW1(PinManager::DEFAULT_PW1));
    TEST_ASSERT_FALSE(pm.changeBadgePin(kOwnerPin, kNewPin, kKeypad));
    TEST_ASSERT_FALSE(pm.setDuressPin("9999"));
    TEST_ASSERT_FALSE(pm.hasDuressPin());
    TEST_ASSERT_EQUAL_UINT(writes, s_nvs.writes);
    TEST_ASSERT_TRUE(record == *storedRecord());
    TEST_ASSERT_EQUAL_UINT8(kMaxRetries, pm.getBadgeRetries());
    TEST_ASSERT_EQUAL_UINT8(kMaxRetries, pm.getRemoteRetries());
    TEST_ASSERT_EQUAL_UINT8(kMaxRetries, pm.getPW1Retries());

    s_power.writeSafe = true;
    TEST_ASSERT_TRUE(pm.verifyBadgePin(kOwnerPin, kKeypad));
    TEST_ASSERT_FALSE(pm.isBatteryTooLowToStore());
}

void test_failed_write_keeps_stored_openpgp_and_duress_pins(void) {
    PinManager& pm = provisioned();
    TEST_ASSERT_TRUE(pm.setDuressPin(kDuressPin));
    const uint8_t raw[PinManager::KDF_HASH_SIZE] = {1, 2, 3};
    s_nvs.setError = ESP_FAIL;
    TEST_ASSERT_FALSE(pm.setPW1("654321"));
    TEST_ASSERT_FALSE(pm.setPW3Raw(raw, sizeof(raw)));
    TEST_ASSERT_FALSE(pm.clearDuressPin());
    TEST_ASSERT_TRUE(pm.matchesPW1(PinManager::DEFAULT_PW1));
    TEST_ASSERT_TRUE(pm.matchesPW3(PinManager::DEFAULT_PW3));
    TEST_ASSERT_TRUE(pm.isDuressPin(kDuressPin));
    s_nvs.setError = ESP_OK;
    PinManager& after = reboot();
    TEST_ASSERT_TRUE(after.matchesPW1(PinManager::DEFAULT_PW1));
    TEST_ASSERT_TRUE(after.matchesPW3(PinManager::DEFAULT_PW3));
    TEST_ASSERT_TRUE(after.isDuressPin(kDuressPin));
}

void test_failed_write_after_an_expired_lockout_restarts_the_timer(void) {
    PinManager& pm = provisioned();
    for (int i = 0; i < kMaxRetries; i++) pm.verifyBadgePin(kWrongPin, kKeypad);
    TEST_ASSERT_TRUE(pm.isBadgeBlocked());
    advanceMs(PinManager::lockoutDurationMs(1));
    s_nvs.setError = ESP_FAIL;
    pm.checkAndResetExpiredLockout();
    TEST_ASSERT_FALSE(pm.setPW1("654321"));
    s_nvs.setError = ESP_OK;
    TEST_ASSERT_TRUE(pm.isBadgeBlocked());
    TEST_ASSERT_TRUE(pm.isLockoutActive());
    advanceMs(PinManager::lockoutDurationMs(1));
    TEST_ASSERT_TRUE(pm.verifyBadgePin(kOwnerPin, kKeypad));
}

void test_power_loss_during_change_leaves_a_valid_record(void) {
    const Cut cuts[] = {Cut::BEFORE_STORE, Cut::AFTER_STORE};
    for (Cut c : cuts) {
        setUp();
        provisioned();
        reboot();
        // Third NVS write of the change: attempt, success reset, new verifier.
        unsigned target = s_nvs.writes + 2;
        PinManager& pm = powerLossDuring([&] {
            auto& m = PinManager::instance();
            m.verifyBadgePin(kOwnerPin, kKeypad);  // two writes
            TEST_ASSERT_EQUAL_UINT(target, s_nvs.writes);
            s_nvs.cut = c;
            m.changeBadgePin(kOwnerPin, kNewPin, kKeypad);
        });
        TEST_ASSERT_TRUE(pm.isPinSet());
        TEST_ASSERT_FALSE(pm.isBadgeBlocked());
        const bool oldValid = pm.verifyBadgePin(kOwnerPin, kKeypad);
        const bool newValid = pm.verifyBadgePin(kNewPin, kKeypad);
        TEST_ASSERT_TRUE(oldValid != newValid);
    }
}

void test_power_loss_during_first_pin(void) {
    // Record stored, secret not yet: still not provisioned, setup again.
    reboot();
    s_nvs.cut = Cut::AFTER_STORE;
    PinManager& pm = powerLossDuring([] { PinManager::instance().setInitialBadgePin(kOwnerPin); });
    TEST_ASSERT_FALSE(pm.isPinSet());
    TEST_ASSERT_TRUE(pm.setInitialBadgePin(kNewPin));
    TEST_ASSERT_TRUE(reboot().verifyBadgePin(kNewPin, kKeypad));

    // Secret stored, power lost before the answer: ready with the new PIN.
    setUp();
    reboot();
    s_se.writeCut = Cut::AFTER_STORE;
    PinManager& ready = powerLossDuring([] { PinManager::instance().setInitialBadgePin(kOwnerPin); });
    TEST_ASSERT_TRUE(ready.isPinSet());
    TEST_ASSERT_TRUE(ready.verifyBadgePin(kOwnerPin, kKeypad));
}

void test_first_pin_write_error_reread(void) {
    // The chip reports an error although the secret landed.
    s_se.writeResult = SeResult::ERROR;
    PinManager& pm = reboot();
    TEST_ASSERT_TRUE(pm.setInitialBadgePin(kOwnerPin));
    TEST_ASSERT_TRUE(reboot().verifyBadgePin(kOwnerPin, kKeypad));

    // The NVS write fails: nothing provisioned.
    setUp();
    s_nvs.setError = ESP_FAIL;
    PinManager& none = reboot();
    TEST_ASSERT_FALSE(none.setInitialBadgePin(kOwnerPin));
    TEST_ASSERT_FALSE(none.isPinSet());
    TEST_ASSERT_FALSE(s_se.hasSecret());
}

/** \brief The storage key depends on its purpose and the device secret, not on the PIN. */
void test_storage_key_follows_the_device_secret(void) {
    uint8_t a[32];
    uint8_t b[32];
    TEST_ASSERT_FALSE(reboot().deriveStorageKey("ONE", a));

    PinManager& pm = provisioned();
    TEST_ASSERT_TRUE(pm.deriveStorageKey("ONE", a));
    TEST_ASSERT_TRUE(pm.deriveStorageKey("TWO", b));
    TEST_ASSERT_FALSE(std::memcmp(a, b, sizeof(a)) == 0);
    const auto& secret = s_se.rmem.at(PinManager::RMEM_SLOT_DEVICE_SECRET);
    TEST_ASSERT_FALSE(std::memcmp(a, secret.data(), sizeof(a)) == 0);

    TEST_ASSERT_TRUE(reboot().deriveStorageKey("ONE", b));
    TEST_ASSERT_EQUAL_HEX8_ARRAY(a, b, sizeof(a));

    s_se.rmem.at(PinManager::RMEM_SLOT_DEVICE_SECRET)[0] ^= 1;
    TEST_ASSERT_TRUE(pm.deriveStorageKey("ONE", b));
    TEST_ASSERT_FALSE(std::memcmp(a, b, sizeof(a)) == 0);
}

/** \brief The default record keeps its size and format; own limits append three bytes. */
void test_openpgp_retry_limits(void) {
    PinManager& pm = provisioned();
    TEST_ASSERT_EQUAL_size_t(163, storedRecord()->size());
    const std::vector<uint8_t> original = *storedRecord();
    TEST_ASSERT_FALSE(pm.setPwRetryLimits(0, 3, 3));
    TEST_ASSERT_FALSE(pm.setPwRetryLimits(3, 0, 3));
    TEST_ASSERT_FALSE(pm.setPwRetryLimits(3, 3, 100));
    TEST_ASSERT_TRUE(original == *storedRecord());

    TEST_ASSERT_TRUE(pm.setPwRetryLimits(5, 7, 99));
    TEST_ASSERT_EQUAL_size_t(166, storedRecord()->size());
    PinManager& after = reboot();
    TEST_ASSERT_EQUAL_UINT8(5, after.getPW1Retries());
    TEST_ASSERT_EQUAL_UINT8(7, after.getResetCodeRetryLimit());
    TEST_ASSERT_EQUAL_UINT8(99, after.getPW3Retries());

    // The attempt is stored before the comparison, a success restores the limit.
    const uint8_t wrong[6] = {};
    s_nvs.cut = Cut::AFTER_STORE;
    PinManager& cut = powerLossDuring([&] { after.verifyPW1Raw(wrong, sizeof(wrong)); });
    TEST_ASSERT_EQUAL_UINT8(4, cut.getPW1Retries());
    TEST_ASSERT_TRUE(cut.verifyPW1(PinManager::DEFAULT_PW1));
    TEST_ASSERT_EQUAL_UINT8(5, reboot().getPW1Retries());
    for (int left = 4; left >= 0; left--) {
        TEST_ASSERT_FALSE(PinManager::instance().verifyPW1Raw(wrong, sizeof(wrong)));
        TEST_ASSERT_EQUAL_UINT8(left, PinManager::instance().getPW1Retries());
    }
    TEST_ASSERT_FALSE(reboot().verifyPW1(PinManager::DEFAULT_PW1));

    // Limits that cannot be stored change nothing.
    s_nvs.setError = ESP_FAIL;
    TEST_ASSERT_FALSE(PinManager::instance().setPwRetryLimits(9, 9, 9));
    s_nvs.setError = ESP_OK;
    TEST_ASSERT_EQUAL_UINT8(0, PinManager::instance().getPW1Retries());

    // The default limits go back to the format without them.
    TEST_ASSERT_TRUE(PinManager::instance().setPwRetryLimits(3, 3, 3));
    TEST_ASSERT_TRUE(original == *storedRecord());
    TEST_ASSERT_EQUAL_UINT8(3, reboot().getPW1Retries());

    // A counter above its limit is no valid record.
    storedRecord()->insert(storedRecord()->end(), {2, 3, 3});
    TEST_ASSERT_TRUE(reboot().isWipeRequired());
}

int main(int, char**) {
    UNITY_BEGIN();
    RUN_TEST(test_empty_slot0_is_not_provisioned_without_default_pin);
    RUN_TEST(test_record_without_secret_is_ignored);
    RUN_TEST(test_first_pin_provisions_and_survives_reboot);
    RUN_TEST(test_first_pin_refused_once_provisioned);
    RUN_TEST(test_first_pin_format_checked);
    RUN_TEST(test_secret_without_record_locks_until_wipe);
    RUN_TEST(test_unreadable_record_locks_and_stays_untouched);
    RUN_TEST(test_invalid_counter_value_locks);
    RUN_TEST(test_unreachable_chip_locks_and_recovers);
    RUN_TEST(test_no_secure_element_locks);
    RUN_TEST(test_badge_block_names_the_reason);
RUN_TEST(test_verifier_bound_to_device_secret);
    RUN_TEST(test_record_alone_does_not_verify);
    RUN_TEST(test_openpgp_and_duress_verify_and_change);
    RUN_TEST(test_unreadable_secret_keeps_openpgp_pin);
    RUN_TEST(test_counter_survives_reboot);
    RUN_TEST(test_expired_lockout_window_survives_reboot);
    RUN_TEST(test_lockout_window_doubles_and_is_capped);
    RUN_TEST(test_attempt_stored_before_result);
    RUN_TEST(test_pw1_attempt_stored_before_result);
    RUN_TEST(test_ctap_hash_path_shares_verifier);
    RUN_TEST(test_hash_error_matches_nothing);
    RUN_TEST(test_mismatch_count_covers_every_badge_path);
    RUN_TEST(test_remote_duress_pin_needs_a_stored_attempt);
    RUN_TEST(test_remote_failures_leave_keypad_untouched);
    RUN_TEST(test_keypad_unlock_restores_remote_input);
    RUN_TEST(test_remote_success_restores_only_remote_counter);
    RUN_TEST(test_keypad_lockout_refuses_remote_input);
    RUN_TEST(test_remote_attempt_stored_before_result);
    RUN_TEST(test_invalid_remote_counter_value_locks);
    RUN_TEST(test_change_requires_current_pin);
    RUN_TEST(test_pin_changes_report_once);
    RUN_TEST(test_change_with_ctap_hash);
    RUN_TEST(test_required_change_needs_a_new_pin);
    RUN_TEST(test_min_length_stored_in_record);
    RUN_TEST(test_change_rejects_duress_pin_and_bad_format);
    RUN_TEST(test_failed_change_keeps_old_pin);
    RUN_TEST(test_low_supply_stores_and_counts_nothing);
    RUN_TEST(test_failed_write_keeps_stored_openpgp_and_duress_pins);
    RUN_TEST(test_failed_write_after_an_expired_lockout_restarts_the_timer);
    RUN_TEST(test_power_loss_during_change_leaves_a_valid_record);
    RUN_TEST(test_power_loss_during_first_pin);
    RUN_TEST(test_first_pin_write_error_reread);
    RUN_TEST(test_storage_key_follows_the_device_secret);
    RUN_TEST(test_openpgp_retry_limits);
    return UNITY_END();
}
