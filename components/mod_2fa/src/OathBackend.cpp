/*
 * Target implementation of the YKOATH applet backend: bridges the applet to
 * the existing OathStore (credentials), NVS (device salt + access key) and
 * mbedtls (HMAC-SHA1 for the CCID access-key challenge/response).
 */

#include "OathApplet.h"
#include "mod_2fa/OathStore.h"
#include "cdc_hal/ISecureElement.h"
#include "cdc_ui/I18n.h"
#include "cdc_views/ConfirmView.h"
#include "cdc_ui/ViewStack.h"
#include "cdc_log.h"
#include "cdc_core/feedback_report.h"

#include <esp_timer.h>
#include <nvs.h>
#include <mbedtls/md.h>
#include <cstdio>
#include <cstring>
#include <mutex>

namespace cdc::mod_2fa {
namespace {

static_assert(OATH_META_NAME_MAX == OathStore::NAME_LEN, "oath_meta_t name size");
static_assert(OATH_META_ISSUER_MAX == OathStore::ISSUER_LEN, "oath_meta_t issuer size");
static_assert(OATH_MAX_CREDENTIALS == OathStore::MAX_ENTRIES, "applet buffer size");
static_assert(OATH_MAX_HMAC_LEN == OathStore::MAX_HMAC_LEN, "applet HMAC size");

constexpr char kNvsNamespace[] = "mod_2fa";
constexpr char kDevIdKey[] = "oath_devid";
constexpr char kAccessKey[] = "oath_akey";
constexpr size_t kDevIdLen = 8;
constexpr size_t kAccessKeyLen = 16;
// Room for the translated prompt text around the credential name.
constexpr size_t kPromptTextMax = 32;

const char* TAG = "OATH";

// A confirmed touch releases one CALCULATE of that credential within this window.
constexpr int64_t kTouchWindowUs = 15 * 1000 * 1000;
constexpr uint16_t kNoSlot = 0xFFFF;

/// Credential identity a touch request or confirmation refers to.
struct TouchTarget {
    uint16_t slot = kNoSlot;
    char name[OATH_META_NAME_MAX + 1] = {};

    bool matches(uint16_t s, const char* n) const {
        return slot == s && strcmp(name, n) == 0;
    }
    void set(uint16_t s, const char* n) {
        slot = s;
        strncpy(name, n, sizeof(name) - 1);
        name[sizeof(name) - 1] = '\0';
    }
};

/**
 * \brief On-badge confirmation for one touch-required credential.
 *
 * The prompt state lives as long as the dialog: it is set when the dialog is
 * shown and cleared however the dialog goes away.
 */
class TouchConfirmView : public ui::ConfirmView {
public:
    TouchTarget target;

    void onEnter(void* context) override;
    void onExit() override;
};

std::mutex s_touchMutex;
TouchTarget s_requested;            // queued for the main task
bool s_promptOnScreen = false;      // a TouchConfirmView is shown
TouchTarget s_armed;                // confirmed, not yet consumed
int64_t s_armedUntilUs = 0;
TouchConfirmView s_touchView;

void TouchConfirmView::onEnter(void* context) {
    ui::ConfirmView::onEnter(context);
    std::lock_guard<std::mutex> lock(s_touchMutex);
    s_promptOnScreen = true;
}

void TouchConfirmView::onExit() {
    ui::ConfirmView::onExit();
    std::lock_guard<std::mutex> lock(s_touchMutex);
    s_promptOnScreen = false;
}

OathStore& store() { return OathStore::instance(); }

uint16_t beCapacity() { return store().capacity(); }

bool beRead(uint16_t slot, oath_meta_t* out) {
    OathMeta m = {};
    if (!store().readMeta(slot, &m)) {
        out->used = false;
        return false;
    }
    out->used = true;
    memcpy(out->name, m.name, sizeof(out->name));
    memcpy(out->issuer, m.issuer, sizeof(out->issuer));
    out->type = m.type;
    out->algorithm = m.algorithm;
    out->digits = m.digits;
    out->period = m.period;
    out->flags = m.flags;
    return true;
}

bool beCalculate(uint16_t slot, const uint8_t challenge[8], uint8_t hmac[OATH_MAX_HMAC_LEN],
                 size_t* hmacLen, uint8_t* digits) {
    int len = store().calculateForChallenge(slot, challenge, hmac, digits);
    if (len <= 0) return false;
    *hmacLen = static_cast<size_t>(len);
    return true;
}

bool bePut(uint8_t type, const char* name, const char* issuer,
           const uint8_t* key, uint8_t keyLen, uint8_t digits,
           uint32_t period, uint8_t algorithm, uint64_t counter, uint8_t flags) {
    uint16_t existing = 0;
    if (store().findOathAccount(name, issuer, &existing)) {
        return store().updateAccountRaw(existing, type, name, issuer, key, keyLen, digits,
                                        period, algorithm, counter, flags);
    }
    return store().addAccountRaw(type, name, issuer, key, keyLen, digits, period,
                                 algorithm, counter, flags);
}

bool beRename(uint16_t slot, const char* name, const char* issuer, uint32_t period) {
    return store().renameAccount(slot, name, issuer[0] ? issuer : nullptr, period);
}

bool beRemove(uint16_t slot) { return store().deleteAccount(slot); }

// YKOATH RESET: removes every TOTP and HOTP credential and the device salt;
// challenge-response entries are not OATH credentials and stay.
bool beWipeAll() {
    const bool erased = store().deleteOathAccounts();
    nvs_handle_t h;
    if (nvs_open(kNvsNamespace, NVS_READWRITE, &h) == ESP_OK) {
        nvs_erase_key(h, kDevIdKey);
        nvs_commit(h);
        nvs_close(h);
    }
    return erased;
}

// Loads (or generates and stores) the 8-byte device salt used by YKOATH as
// the device id and as the access-key PBKDF2 salt (host side).
void beDevId(uint8_t out[8]) {
    auto* se = cdc::hal::getSecureElementInstance();
    nvs_handle_t h;
    bool nvsOk = nvs_open(kNvsNamespace, NVS_READWRITE, &h) == ESP_OK;
    size_t len = kDevIdLen;
    if (nvsOk && nvs_get_blob(h, kDevIdKey, out, &len) == ESP_OK && len == kDevIdLen) {
        nvs_close(h);
        return;
    }
    if (!se || !se->getRandom(out, kDevIdLen)) {
        LOG_E(TAG, "No random source for the device salt");
        memset(out, 0, kDevIdLen);
    } else if (nvsOk && (nvs_set_blob(h, kDevIdKey, out, kDevIdLen) != ESP_OK ||
                         nvs_commit(h) != ESP_OK)) {
        LOG_W(TAG, "Device salt not stored");
    }
    if (nvsOk) nvs_close(h);
}

bool beAkeyGet(uint8_t out[16]) {
    nvs_handle_t h;
    if (nvs_open(kNvsNamespace, NVS_READONLY, &h) != ESP_OK) return false;
    size_t len = kAccessKeyLen;
    esp_err_t err = nvs_get_blob(h, kAccessKey, out, &len);
    nvs_close(h);
    return err == ESP_OK && len == kAccessKeyLen;
}

bool beAkeySet(const uint8_t key[16]) {
    nvs_handle_t h;
    if (nvs_open(kNvsNamespace, NVS_READWRITE, &h) != ESP_OK) return false;
    esp_err_t err = nvs_set_blob(h, kAccessKey, key, kAccessKeyLen);
    if (err == ESP_OK) err = nvs_commit(h);
    nvs_close(h);
    return err == ESP_OK;
}

void beAkeyClear() {
    nvs_handle_t h;
    if (nvs_open(kNvsNamespace, NVS_READWRITE, &h) != ESP_OK) return;
    nvs_erase_key(h, kAccessKey);
    nvs_commit(h);
    nvs_close(h);
}

bool beHmacSha1(const uint8_t* key, size_t keyLen,
                const uint8_t* data, size_t dataLen, uint8_t out[20]) {
    const mbedtls_md_info_t* info = mbedtls_md_info_from_type(MBEDTLS_MD_SHA1);
    if (!info) return false;
    return mbedtls_md_hmac(info, key, keyLen, data, dataLen, out) == 0;
}

bool beRng(uint8_t* buf, size_t len) {
    auto* se = cdc::hal::getSecureElementInstance();
    return se && se->getRandom(buf, static_cast<uint16_t>(len));
}

// A declined prompt withholds the code: the host's CALCULATE stays refused.
void onTouchDecline(void*) {
    feedback_report(FEEDBACK_SVC_OATH, FEEDBACK_OP_CODE, FEEDBACK_FAILED);
}

void onTouchConfirm(void* userData) {
    auto* view = static_cast<TouchConfirmView*>(userData);
    std::lock_guard<std::mutex> lock(s_touchMutex);
    s_armed = view->target;
    s_armedUntilUs = esp_timer_get_time() + kTouchWindowUs;
}

// Runs on the CCID worker task: the prompt is queued for the main task and
// the APDU is answered immediately; the confirmation arms the next CALCULATE
// of the same credential.
bool beTouchOk(uint16_t slot, const char* name) {
    std::lock_guard<std::mutex> lock(s_touchMutex);
    if (s_armed.matches(slot, name) && esp_timer_get_time() < s_armedUntilUs) {
        s_armed = TouchTarget{};
        return true;
    }
    if (!s_promptOnScreen && s_requested.slot == kNoSlot) {
        s_requested.set(slot, name);
    }
    return false;
}

const oath_backend_t g_backend = {
    beCapacity, beRead, beCalculate, bePut, beRename, beRemove, beWipeAll,
    beDevId, beAkeyGet, beAkeySet, beAkeyClear,
    beHmacSha1, beRng, beTouchOk,
};

} // namespace

void oath_backend_install() {
    oath_set_backend(&g_backend);
    LOG_I(TAG, "YKOATH backend installed");
}

void oath_backend_tick() {
    TouchTarget request;
    {
        std::lock_guard<std::mutex> lock(s_touchMutex);
        if (s_requested.slot == kNoSlot) return;
        request = s_requested;
        s_requested = TouchTarget{};
    }
    char message[OATH_META_NAME_MAX + kPromptTextMax];
    snprintf(message, sizeof(message), ui::tr("mod_2fa.touch_confirm"), request.name);
    s_touchView.target = request;
    s_touchView.init(message, ui::ConfirmView::Icon::QUESTION);
    s_touchView.setOnConfirm(onTouchConfirm, &s_touchView);
    s_touchView.setOnCancel(onTouchDecline);
    ui::ViewStack::instance().showModal(&s_touchView);
    ui::ViewStack::instance().render();
}

} // namespace cdc::mod_2fa
