/*
 * Target implementation of the YKOATH applet backend: bridges the applet to
 * the existing OathStore (credentials), NVS (device salt + access key) and
 * cdc_core/Crypto.h (HMAC-SHA1 for the CCID access-key challenge/response).
 */

#include "OathApplet.h"
#include "OtpApplet.h"
#include "mod_2fa/OathStore.h"
#include "cdc_hal/ISecureElement.h"
#include "cdc_scard/applet.h"
#include "cdc_scard/mgmt.h"
#include "cdc_ui/I18n.h"
#include "cdc_views/ConfirmView.h"
#include "cdc_views/TouchPrompt.h"
#include "cdc_log.h"
#include "cdc_core/Cp437.h"
#include "cdc_core/Crypto.h"
#include "cdc_core/feedback_report.h"

#include <esp_timer.h>
#include <nvs.h>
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

const char* TAG = "OATH";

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

bool beValid(uint8_t type, const char* name, const char* issuer, uint8_t digits, uint32_t period,
             uint8_t algorithm) {
    return store().validateAccount(type, name, issuer, nullptr, digits, period, algorithm);
}

// Whether every slot holds an entry or data the store cannot read.
bool storeFull() {
    uint16_t taken = store().unreadableSlots();
    OathMeta m;
    for (uint16_t s = 0; s < store().capacity(); s++) {
        if (store().readMeta(s, &m)) taken++;
    }
    return taken >= store().capacity();
}

oath_put_t bePut(uint8_t type, const char* name, const char* issuer,
                 const uint8_t* key, uint8_t keyLen, uint8_t digits,
                 uint32_t period, uint8_t algorithm, uint64_t counter, uint8_t flags) {
    uint16_t existing = 0;
    if (store().findOathAccount(name, issuer, &existing)) {
        const bool ok = store().updateAccountRaw(existing, type, name, issuer, key, keyLen, digits,
                                                 period, algorithm, counter, flags);
        feedback_report(FEEDBACK_SVC_OATH, FEEDBACK_OP_KEY_UPDATE, ok ? FEEDBACK_OK : FEEDBACK_FAILED);
        return ok ? OATH_PUT_OK : OATH_PUT_FAILED;
    }
    if (store().addAccountRaw(type, name, issuer, key, keyLen, digits, period,
                              algorithm, counter, flags)) {
        return OATH_PUT_OK;
    }
    return storeFull() ? OATH_PUT_NO_SPACE : OATH_PUT_FAILED;
}

bool beRename(uint16_t slot, const char* name, const char* issuer, uint32_t period) {
    return store().renameAccount(slot, name, issuer[0] ? issuer : nullptr, period);
}

bool beRemove(uint16_t slot) { return store().deleteAccount(slot); }

// YKOATH RESET: removes every TOTP and HOTP credential and the device salt;
// challenge-response entries are not OATH credentials and stay. The salt stays
// while a credential is left.
bool beWipeAll() {
    if (!store().deleteOathAccounts()) return false;
    // The reset completes, or one broken slot would block it for good; the
    // badge tells the user that data stayed.
    if (const uint16_t left = store().unreadableSlots()) {
        char detail[24];
        snprintf(detail, sizeof(detail), "%u unreadable", static_cast<unsigned>(left));
        feedback_report_detail(FEEDBACK_SVC_OATH, FEEDBACK_OP_KEY_DELETE, FEEDBACK_FAILED, detail);
    }
    nvs_handle_t h;
    if (nvs_open(kNvsNamespace, NVS_READWRITE, &h) == ESP_OK) {
        nvs_erase_key(h, kDevIdKey);
        nvs_commit(h);
        nvs_close(h);
    }
    return true;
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

oath_akey_t beAkeyGet(uint8_t out[16]) {
    nvs_handle_t h;
    size_t len = kAccessKeyLen;
    esp_err_t err = nvs_open(kNvsNamespace, NVS_READONLY, &h);
    if (err == ESP_OK) {
        err = nvs_get_blob(h, kAccessKey, out, &len);
        nvs_close(h);
    }
    if (err == ESP_ERR_NVS_NOT_FOUND) return OATH_AKEY_NONE;
    if (err == ESP_OK && len == kAccessKeyLen) return OATH_AKEY_SET;
    LOG_E(TAG, "Access key unreadable (%s)", esp_err_to_name(err));
    return OATH_AKEY_UNREADABLE;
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
    return crypto::hmac(crypto::Hash::Sha1, key, keyLen, data, dataLen, out);
}

bool beRng(uint8_t* buf, size_t len) {
    auto* se = cdc::hal::getSecureElementInstance();
    return se && se->getRandom(buf, static_cast<uint16_t>(len));
}

// Names in the prompt of the command that waits for a confirmation.
std::mutex s_promptMutex;
char s_promptName[OATH_META_NAME_MAX + 1];
char s_promptNewName[OATH_META_NAME_MAX + 1];

int64_t confirmNowMs() { return esp_timer_get_time() / 1000; }

// The CCID worker waits under the dispatcher lock: it gives up as soon as
// another task waits for that lock (module start or stop).
bool confirmAbort() { return scard_lock_wanted(); }

ui::TouchConfirm s_confirm(confirmNowMs, confirmAbort);

/// Prompt reason of an OtpConfirm, next to those of oath_confirm_t.
constexpr uint8_t otpReason(OtpConfirm what) {
    return static_cast<uint8_t>(OATH_CONFIRM_FIRST_KEY + 1 + static_cast<uint8_t>(what));
}
constexpr int64_t MS_PER_SECOND = 1000;

bool beConfirm(oath_confirm_t reason, const char* name, const char* newName) {
    {
        std::lock_guard<std::mutex> lock(s_promptMutex);
        cdc::core::cp437::displaySafe(name ? name : "", s_promptName, sizeof(s_promptName));
        cdc::core::cp437::displaySafe(newName ? newName : "", s_promptNewName, sizeof(s_promptNewName));
    }
    return s_confirm.confirm(reason, 0, false);
}

ui::ConfirmView::Icon formatConfirm(const ui::TouchConfirm::Request& request, char* out, size_t outLen) {
    const unsigned otpSlot = request.keyRef + 1u;
    std::lock_guard<std::mutex> lock(s_promptMutex);
    switch (request.reason) {
        case OATH_CONFIRM_CODE:
            snprintf(out, outLen, ui::tr("mod_2fa.touch_confirm"), s_promptName);
            return ui::ConfirmView::Icon::QUESTION;
        case OATH_CONFIRM_RENAME:
            snprintf(out, outLen, ui::tr("mod_2fa.confirm_rename"), s_promptName, s_promptNewName);
            return ui::ConfirmView::Icon::QUESTION;
        case OATH_CONFIRM_DELETE:
            snprintf(out, outLen, ui::tr("mod_2fa.confirm_delete"), s_promptName);
            return ui::ConfirmView::Icon::WARNING;
        case OATH_CONFIRM_REPLACE:
            snprintf(out, outLen, ui::tr("mod_2fa.confirm_replace"), s_promptName);
            return ui::ConfirmView::Icon::WARNING;
        case otpReason(OtpConfirm::ERASE):
            snprintf(out, outLen, ui::tr("mod_2fa.confirm_otp_delete"), otpSlot);
            return ui::ConfirmView::Icon::WARNING;
        case otpReason(OtpConfirm::OVERWRITE):
            snprintf(out, outLen, ui::tr("mod_2fa.confirm_otp_write"), otpSlot);
            return ui::ConfirmView::Icon::WARNING;
        case otpReason(OtpConfirm::UPDATE):
            snprintf(out, outLen, ui::tr("mod_2fa.confirm_otp_update"), otpSlot);
            return ui::ConfirmView::Icon::QUESTION;
        case otpReason(OtpConfirm::SWAP):
            snprintf(out, outLen, "%s", ui::tr("mod_2fa.confirm_otp_swap"));
            return ui::ConfirmView::Icon::QUESTION;
        case otpReason(OtpConfirm::CHALLENGE):
            snprintf(out, outLen, "%s", ui::tr("mod_2fa.cr_confirm"));
            return ui::ConfirmView::Icon::QUESTION;
        case OATH_CONFIRM_FIRST_KEY:
            snprintf(out, outLen, "%s", ui::tr("mod_2fa.confirm_first_key"));
            return ui::ConfirmView::Icon::QUESTION;
        default:
            snprintf(out, outLen, "%s", ui::tr("mod_2fa.confirm_reset"));
            return ui::ConfirmView::Icon::WARNING;
    }
}

// Prompt of the confirmation the CCID worker waits for.
ui::TouchPrompt& confirmPrompt() {
    static ui::TouchPrompt prompt(s_confirm, formatConfirm);
    return prompt;
}

const oath_backend_t g_backend = {
    beCapacity, beRead, beCalculate, beValid, bePut, beRename, beRemove, beWipeAll,
    beDevId, beAkeyGet, beAkeySet, beAkeyClear,
    beHmacSha1, beRng, beConfirm,
};

} // namespace

void oath_backend_install() {
    oath_set_backend(&g_backend);
    LOG_I(TAG, "YKOATH backend installed");
}

bool oath_reset() {
    // The access key guards the credentials a failed erase leaves.
    if (!beWipeAll()) return false;
    beAkeyClear();
    uint8_t key[kAccessKeyLen];
    const bool cleared = beAkeyGet(key) == OATH_AKEY_NONE;
    crypto::wipe(key, sizeof(key));
    return cleared && store().unreadableSlots() == 0;
}

bool otp_confirm(OtpConfirm what, uint8_t slot) {
    const uint8_t seconds = what == OtpConfirm::CHALLENGE ? scard_mgmt_chalresp_timeout() : 0;
    return s_confirm.confirm(otpReason(what), slot, false,
                             seconds ? seconds * MS_PER_SECOND : ui::TouchConfirm::kTimeoutMs);
}

void oath_backend_hide_prompt() { confirmPrompt().hide(); }

void oath_backend_tick() { confirmPrompt().tick(); }

} // namespace cdc::mod_2fa
