#include "fakes.h"

#include "cdc_core/Crypto.h"
#include "cdc_core/MainWatchdog.h"
#include "cdc_core/NvsSpace.h"
#include "cdc_core/PinManager.h"
#include "cdc_core/pin_storage_c.h"
#include "cdc_core/usb_applet_lock.h"
#include "cdc_hal/IDisplay.h"
#include "cdc_scard/ccid.h"
#include "mod_fido2/fido2_storage.h"
#include "mod_fido2/u2f.h"

#include <freertos/FreeRTOS.h>
#include <freertos/task.h>

#include <chrono>
#include <condition_variable>
#include <cstring>
#include <mutex>
#include <thread>

using cdc::core::PinManager;
using cdc::hal::EccCurve;
using cdc::hal::ISecureElement;
using cdc::hal::SeResult;

Fakes g;
std::atomic<int64_t> g_now_us{0};

// --- random numbers: a counter, hashed -------------------------------------

static std::atomic<uint32_t> s_random{0};
void esp_fill_random(void* out, size_t len) {
    auto* p = static_cast<uint8_t*>(out);
    while (len > 0) {
        uint8_t block[32];
        const uint32_t v = ++s_random;
        if (!cdc::crypto::sha256(&v, sizeof(v), block)) abort();
        const size_t part = len < sizeof(block) ? len : sizeof(block);
        memcpy(p, block, part);
        p += part;
        len -= part;
    }
}
uint32_t esp_random(void) {
    uint32_t v;
    esp_fill_random(&v, sizeof(v));
    return v;
}

// --- secure element ----------------------------------------------------------

class FakeSe : public ISecureElement {
public:
    bool init() override { return true; }
    bool start() override { return true; }
    void stop() override {}
    cdc::core::ServiceState getState() const override { return cdc::core::ServiceState{}; }
    const char* getName() const override { return "fake"; }
    bool sessionStart() override { return true; }
    void sessionEnd() override {}
    bool isSessionActive() const override { return true; }
    void sleep() override {}
    SeResult pairingKeyWrite(uint8_t, const uint8_t[32]) override { return SeResult::NOT_SUPPORTED; }
    SeResult pairingKeyInvalidate(uint8_t) override { return SeResult::NOT_SUPPORTED; }
    uint8_t activePairingSlot() const override { return 0; }
    SeResult eccGenerate(uint8_t slot, EccCurve curve) override {
        uint8_t scalar[32], point[65];
        if (!cdc::crypto::p256Generate(random, scalar, point)) return SeResult::ERROR;
        g.keys[slot] = {curve, Bytes(scalar, scalar + 32)};
        return SeResult::OK;
    }
    SeResult eccImport(uint8_t, const uint8_t*, EccCurve) override { return SeResult::NOT_SUPPORTED; }
    SeResult eccGetPublicKey(uint8_t slot, uint8_t* pub, EccCurve* curve) override {
        const auto it = g.keys.find(slot);
        if (it == g.keys.end()) return SeResult::SLOT_EMPTY;
        uint8_t point[65];
        if (!cdc::crypto::p256PublicKey(it->second.second.data(), point)) return SeResult::ERROR;
        memcpy(pub, point + 1, it->second.first == EccCurve::P256 ? 64 : 32);
        if (curve) *curve = it->second.first;
        return SeResult::OK;
    }
    SeResult eccDelete(uint8_t slot) override {
        g.keys.erase(slot);
        return SeResult::OK;
    }
    bool eccSlotUsed(uint8_t slot) const override { return g.keys.count(slot) != 0; }
    SeResult ecdsaSign(uint8_t slot, const uint8_t* msg, size_t len, uint8_t* sig, size_t* sigLen) override {
        *sigLen = 64;
        return sign(slot, msg, len, sig);
    }
    SeResult ecdsaSignDigest(uint8_t, const uint8_t[32], uint8_t*, size_t*) override { return SeResult::NOT_SUPPORTED; }
    SeResult eddsaSign(uint8_t slot, const uint8_t* msg, size_t len, uint8_t* sig) override { return sign(slot, msg, len, sig); }
    SeResult rmemRead(uint16_t slot, uint8_t*, uint16_t, uint16_t*) override {
        return g.records.count(slot) ? SeResult::INVALID_PARAM : SeResult::SLOT_EMPTY;
    }
    SeResult rmemWrite(uint16_t, const uint8_t*, uint16_t) override { return SeResult::NOT_SUPPORTED; }
    SeResult rmemErase(uint16_t slot) override {
        g.records.erase(slot);
        return SeResult::OK;
    }
    SeResult rmemWriteWithHeader(uint16_t slot, uint8_t, const char*, uint8_t, const uint8_t* data, uint16_t len) override {
        if (len + sizeof(RMemHeader) > RMEM_SLOT_SIZE) return SeResult::INVALID_PARAM;
        g.records[slot].assign(data, data + len);
        return SeResult::OK;
    }
    SeResult rmemReadWithHeader(uint16_t slot, RMemHeader* header, uint8_t* out, uint16_t max, uint16_t* len) override {
        const auto it = g.records.find(slot);
        if (it == g.records.end()) return SeResult::SLOT_EMPTY;
        if (it->second.size() > max) return SeResult::INVALID_PARAM;
        header->moduleId = kModuleId;
        memcpy(out, it->second.data(), it->second.size());
        *len = static_cast<uint16_t>(it->second.size());
        return SeResult::OK;
    }
    bool getRandom(uint8_t* out, uint16_t len) override { return random(out, len); }
    bool getRandomStrict(uint8_t* out, uint16_t len) override { return random(out, len); }
    bool getChipId(uint8_t*, uint8_t) override { return false; }
    bool getFwVersion(uint8_t[4], uint8_t[4]) override { return false; }
    bool fwUpdateRecommended() const override { return false; }
    uint16_t getRmemSlotSize() const override { return RMEM_SLOT_SIZE; }

private:
    static bool random(uint8_t* out, size_t len) {
        esp_fill_random(out, len);
        return true;
    }
    static SeResult sign(uint8_t slot, const uint8_t* msg, size_t len, uint8_t* sig) {
        const auto it = g.keys.find(slot);
        uint8_t digest[32];
        if (it == g.keys.end()) return SeResult::SLOT_EMPTY;
        return cdc::crypto::sha256(msg, len, digest) && cdc::crypto::p256Sign(it->second.second.data(), digest, sig)
                   ? SeResult::OK : SeResult::ERROR;
    }
};
namespace cdc::hal {
ISecureElement* getSecureElementInstance() {
    static FakeSe se;
    return &se;
}
}  // namespace cdc::hal

// --- NVS ----------------------------------------------------------------------

static std::map<nvs_handle_t, std::string> s_open_nvs;
static std::mutex s_nvs_lock;
static std::string nvs_path(nvs_handle_t h, const char* key) { return s_open_nvs[h] + "/" + key; }

esp_err_t nvs_open(const char* ns, nvs_open_mode_t, nvs_handle_t* handle) {
    static nvs_handle_t next = 1;
    std::lock_guard<std::mutex> lock(s_nvs_lock);
    *handle = next++;
    s_open_nvs[*handle] = ns;
    return ESP_OK;
}
void nvs_close(nvs_handle_t h) {
    std::lock_guard<std::mutex> lock(s_nvs_lock);
    s_open_nvs.erase(h);
}
esp_err_t nvs_commit(nvs_handle_t) { return ESP_OK; }
esp_err_t nvs_get_blob(nvs_handle_t h, const char* key, void* out, size_t* len) {
    std::lock_guard<std::mutex> lock(s_nvs_lock);
    const auto it = g.nvs.find(nvs_path(h, key));
    if (it == g.nvs.end()) return ESP_ERR_NVS_NOT_FOUND;
    if (out && *len < it->second.size()) return ESP_ERR_NVS_INVALID_LENGTH;
    if (out) memcpy(out, it->second.data(), it->second.size());
    *len = it->second.size();
    return ESP_OK;
}
esp_err_t nvs_set_blob(nvs_handle_t h, const char* key, const void* in, size_t len) {
    std::lock_guard<std::mutex> lock(s_nvs_lock);
    const auto* p = static_cast<const uint8_t*>(in);
    g.nvs[nvs_path(h, key)].assign(p, p + len);
    return ESP_OK;
}
esp_err_t nvs_get_str(nvs_handle_t h, const char* key, char* out, size_t* len) { return nvs_get_blob(h, key, out, len); }
esp_err_t nvs_set_str(nvs_handle_t h, const char* key, const char* in) { return nvs_set_blob(h, key, in, strlen(in) + 1); }
esp_err_t nvs_get_u8(nvs_handle_t h, const char* key, uint8_t* out) {
    size_t len = 1;
    return nvs_get_blob(h, key, out, &len);
}
esp_err_t nvs_set_u8(nvs_handle_t h, const char* key, uint8_t in) { return nvs_set_blob(h, key, &in, 1); }
esp_err_t nvs_erase_key(nvs_handle_t h, const char* key) {
    std::lock_guard<std::mutex> lock(s_nvs_lock);
    return g.nvs.erase(nvs_path(h, key)) ? ESP_OK : ESP_ERR_NVS_NOT_FOUND;
}
namespace cdc::core {
esp_err_t nvsSetBulkBlob(nvs_handle_t h, const char* key, const void* data, size_t len) { return nvs_set_blob(h, key, data, len); }
void mainWatchdogPause() {}
void mainWatchdogResume() {}

// --- badge PIN ----------------------------------------------------------------

PinManager& PinManager::instance() {
    static PinManager pm;
    return pm;
}
bool PinManager::init() { return true; }
bool PinManager::isWipeRequired() const { return false; }
void PinManager::checkAndResetExpiredLockout() {}
bool PinManager::isRemoteBlocked() const { return g.remote_retries == 0; }
uint8_t PinManager::getRemoteRetries() const { return g.remote_retries; }
bool PinManager::isBadgePinChangeRequired() const { return badgeChangeRequired_; }
bool PinManager::setBadgePinChangeRequired(bool required) {
    badgeChangeRequired_ = required;
    return true;
}
uint8_t PinManager::minPinLengthFloor() const { return minPinFloor_; }
bool PinManager::setMinPinLengthFloor(uint8_t len, bool force) {
    minPinFloor_ = len;
    if (force || (!g.pin.empty() && g.pin.size() < len)) badgeChangeRequired_ = true;
    return true;
}
bool PinManager::isValidNewBadgePin(const char* pin) const {
    const size_t n = strlen(pin);
    return n >= minPinFloor_ && n <= BADGE_PIN_MAX && strspn(pin, "0123456789") == n;
}
bool PinManager::setInitialBadgePin(const char* pin) {
    if (!g.pin.empty() || !isValidNewBadgePin(pin)) return false;
    g.pin = pin;
    badgeChanges_++;
    return true;
}
bool PinManager::verifyBadgePinHashCounted(const uint8_t* hash, PinInput) {
    uint8_t expected[32];
    if (g.remote_retries == 0 || !cdc::crypto::sha256(g.pin.data(), g.pin.size(), expected)) return false;
    if (memcmp(hash, expected, 16) != 0) {
        g.remote_retries--;
        badgeMismatches_++;
        return false;
    }
    g.remote_retries = MAX_RETRIES;
    badgeMatches_++;
    return true;
}
bool PinManager::changeBadgePin(const uint8_t* hash, const char* pin, PinInput input) {
    if (!verifyBadgePinHashCounted(hash, input) || !isValidNewBadgePin(pin) || (badgeChangeRequired_ && g.pin == pin)) return false;
    g.pin = pin;
    badgeChangeRequired_ = false;
    badgeChanges_++;
    return true;
}
}  // namespace cdc::core

bool pin_storage_is_set(void) { return !g.pin.empty(); }
bool pin_storage_fido2_available(void) { return !g.pin.empty(); }
bool pin_storage_verify_fido2_hash(const uint8_t* hash) {
    return PinManager::instance().verifyBadgePinHashCounted(hash, PinManager::PinInput::REMOTE);
}
uint8_t pin_storage_get_min_pin_floor(void) { return PinManager::instance().minPinLengthFloor(); }

bool usb_applets_locked(void) { return g.locked; }
uint32_t usb_applets_lock_count(void) { return g.locks; }
void feedback_report(feedback_service_t, feedback_op_t, feedback_result_t) {}
void feedback_report_detail(feedback_service_t, feedback_op_t, feedback_result_t, const char*) {}
void feedback_report_verify(feedback_service_t, bool, int) {}

// --- around fido2.cpp: threads, USB HID, prompt ----------------------------------

static std::mutex s_task_lock;
static std::condition_variable s_task_cv;
static bool s_wake = false;
static bool s_notified = false;
static std::function<void()> s_job;

BaseType_t xTaskCreate(void (*fn)(void*), const char*, uint32_t, void* arg, UBaseType_t, TaskHandle_t* handle) {
    std::thread(fn, arg).detach();
    static int task;
    *handle = &task;
    return pdPASS;
}
void xTaskNotifyGive(TaskHandle_t) {
    std::lock_guard<std::mutex> lock(s_task_lock);
    s_notified = true;
    s_task_cv.notify_all();
}
uint32_t ulTaskNotifyTake(BaseType_t, TickType_t) {
    std::unique_lock<std::mutex> lock(s_task_lock);
    s_task_cv.wait(lock, [] { return s_notified; });
    s_notified = false;
    return 1;
}
void vTaskDelay(TickType_t ticks) { std::this_thread::sleep_for(std::chrono::milliseconds(ticks)); }
TickType_t xTaskGetTickCount() { return static_cast<TickType_t>(g_now_us.load() / 1000); }

namespace cdc::hal {
void winkBacklight(uint8_t, uint16_t) {}
}
void ccid_remove_card(uint32_t ms) { g.card_out_ms = ms; }

namespace cdc::mod_fido2 {
bool fido2_usb_ready() { return true; }
bool fido2_usb_write(const uint8_t*) { return true; }
void fido2_usb_drain() {}
uint32_t fido2_usb_generation() { return 1; }
void fido2_usb_wake() {
    std::lock_guard<std::mutex> lock(s_task_lock);
    s_wake = true;
    s_task_cv.notify_all();
}
/// No packets: the fido2 task waits here, so on_task() runs its function here.
bool fido2_usb_receive(uint8_t*, uint32_t*, uint32_t) {
    std::unique_lock<std::mutex> lock(s_task_lock);
    s_task_cv.wait(lock, [] { return s_wake || s_job; });
    s_wake = false;
    if (s_job) {
        const std::function<void()> job = s_job;
        lock.unlock();
        job();
        lock.lock();
        s_job = nullptr;
        s_task_cv.notify_all();
    }
    return false;
}
}  // namespace cdc::mod_fido2

void on_task(const std::function<void()>& fn) {
    std::unique_lock<std::mutex> lock(s_task_lock);
    s_job = fn;
    s_task_cv.notify_all();
    s_task_cv.wait(lock, [] { return !s_job; });
}

static fido2_user_presence_result_t prompt(const char* rp_id, fido2_action_t action, const char*, bool identifies) {
    g.prompt_rp = rp_id ? rp_id : "";
    g.prompt_action = action;
    g.prompt_identifies = identifies;
    g.prompts++;
    while (g.user.load() == User::Wait) {
        if (ctap2_request_aborted()) return FIDO2_UP_DENIED;
        ctap2_send_keepalive(CTAP_STATUS_UPNEEDED);
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    const User user = g.user.load();
    return user == User::Approve ? FIDO2_UP_APPROVED : user == User::Timeout ? FIDO2_UP_TIMEOUT : FIDO2_UP_DENIED;
}

void attestation_reset() {
    g.keys[0] = {EccCurve::P256, Bytes(32, 0x5C)};
    g.nvs.erase("attest/self");
    s_random = 0;
    if (!u2f_clear_attestation_cert()) abort();
}

void plug_in() {
    fido2_note_usb_power_lost();
    fido2_note_usb_connect();
}
void close_reset_window() { g_now_us += 11LL * 1000 * 1000; }

void fakes_reload() {
    on_task([] {
        fido2_storage_set_slot_range(kEccStart, kEccEnd, kRmemStart, kRmemStart + (kEccEnd - kEccStart), kModuleId);
        if (!fido2_storage_init() || !ctap2_init()) abort();
        ctap2_reset_session();
    });
}

void fakes_boot() {
    if (!fido2_is_initialized()) {
        cdc::hal::getSecureElementInstance()->eccGenerate(0, EccCurve::P256);
        fido2_storage_set_slot_range(kEccStart, kEccEnd, kRmemStart, kRmemStart + (kEccEnd - kEccStart), kModuleId);
        fido2_set_user_presence_callback(prompt);
        if (!fido2_init()) abort();
        fido2_transport_enable(true);
    }
    on_task([] {
        g.user = User::Approve;
        g.prompts = 0;
        g.prompt_identifies = false;
        g.pin.clear();
        g.remote_retries = 3;
        g.locked = false;
        g.card_out_ms = 0;
        plug_in();
        g.nvs.clear();
        g.records.clear();
        g.keys.erase(g.keys.upper_bound(0), g.keys.end());  // the attestation key in slot 0 stays
        PinManager::instance().setMinPinLengthFloor(PinManager::BADGE_PIN_MIN, false);
        PinManager::instance().setBadgePinChangeRequired(false);
    });
    fakes_reload();
}
