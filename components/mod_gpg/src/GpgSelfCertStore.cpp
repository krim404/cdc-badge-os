#include "mod_gpg/GpgSelfCertStore.h"
#include "cdc_core/NvsSpace.h"
#include "cdc_core/Raii.h"
#include "cdc_core/feedback_report.h"
#include "cdc_log.h"
#include "nvs.h"
#include "nvs_flash.h"
#include <algorithm>
#include <cstddef>
#include <cstdio>
#include <cstring>

static const char* TAG = "GPG_SCERT";

namespace cdc::mod_gpg {

namespace {
constexpr const char* kNamespace = "gpg_selfcert";
constexpr const char* kKeyPrefix = "ct_";
constexpr const char* kKeySubject = "subject";  ///< V4 fingerprint of the key the certifications are on.
constexpr size_t      kFpLen      = 20;
constexpr size_t      kHeaderLen  = offsetof(gpg_self_cert_t, sig_pkt);  ///< Record without the packet.

bool hasKeyPrefix(const char* k) {
    return k && std::strncmp(k, kKeyPrefix, 3) == 0;
}
} // namespace

GpgSelfCertStore& GpgSelfCertStore::instance() {
    static GpgSelfCertStore inst;
    return inst;
}

void GpgSelfCertStore::slotKeyName(uint8_t slot, char out[16]) {
    std::snprintf(out, 16, "%s%u", kKeyPrefix, static_cast<unsigned>(slot));
}

bool GpgSelfCertStore::findByIssuer(const uint8_t issuer_fp_v4[20], char name[16]) {
    nvs_iterator_t it = nullptr;
    if (nvs_entry_find("nvs", kNamespace, NVS_TYPE_BLOB, &it) != ESP_OK || !it) {
        return false;
    }
    bool found = false;
    while (it != nullptr) {
        nvs_entry_info_t info = {};
        nvs_entry_info(it, &info);
        gpg_self_cert_t c;
        if (hasKeyPrefix(info.key) && readByName(info.key, &c) &&
            std::memcmp(c.issuer_fp_v4, issuer_fp_v4, sizeof(c.issuer_fp_v4)) == 0) {
            std::snprintf(name, 16, "%s", info.key);
            found = true;
            break;
        }
        if (nvs_entry_next(&it) != ESP_OK) break;
    }
    nvs_release_iterator(it);
    return found;
}

bool GpgSelfCertStore::freeKeyName(char out[16]) {
    ::cdc::core::NvsScope nvs(kNamespace, NVS_READWRITE);
    if (!nvs) return false;
    for (uint8_t slot = 0; slot < kMaxCerts; ++slot) {
        slotKeyName(slot, out);
        size_t len = 0;
        esp_err_t err = nvs_get_blob(nvs, out, nullptr, &len);
        if (err == ESP_ERR_NVS_NOT_FOUND) return true;
        if (err != ESP_OK) return false;
    }
    return false;
}

bool GpgSelfCertStore::readByName(const char* nvs_key, gpg_self_cert_t* out) {
    if (!nvs_key || !out) return false;
    ::cdc::core::NvsScope nvs(kNamespace, NVS_READONLY);
    if (!nvs) return false;
    size_t len = sizeof(gpg_self_cert_t);
    if (nvs_get_blob(nvs, nvs_key, out, &len) != ESP_OK) return false;
    return len > kHeaderLen && out->sig_pkt_len <= len - kHeaderLen;
}

bool GpgSelfCertStore::writeByName(const char* nvs_key, const gpg_self_cert_t& cert) {
    if (!nvs_key) return false;
    ::cdc::core::NvsScope nvs(kNamespace, NVS_READWRITE);
    if (!nvs) return false;
    const esp_err_t err = ::cdc::core::nvsSetBulkBlob(nvs, nvs_key, &cert, kHeaderLen + cert.sig_pkt_len);
    if (err != ESP_OK) {
        LOG_W(TAG, "Certification not stored (0x%x)", static_cast<unsigned>(err));
        return false;
    }
    return nvs.commit() == ESP_OK;
}

bool GpgSelfCertStore::addCert(const gpg_self_cert_t& cert) {
    if (cert.sig_pkt_len == 0 || cert.sig_pkt_len > kGpgSelfCertSigMax) return false;

    char name[16];
    if (!findByIssuer(cert.issuer_fp_v4, name) && !freeKeyName(name)) {
        LOG_W(TAG, "Store full (%u certs)", static_cast<unsigned>(kMaxCerts));
        return false;
    }
    return writeByName(name, cert);
}

uint8_t GpgSelfCertStore::count() {
    nvs_iterator_t it = nullptr;
    if (nvs_entry_find("nvs", kNamespace, NVS_TYPE_BLOB, &it) != ESP_OK || !it) {
        return 0;
    }
    uint8_t n = 0;
    while (it != nullptr) {
        nvs_entry_info_t info = {};
        nvs_entry_info(it, &info);
        if (hasKeyPrefix(info.key)) ++n;
        if (n >= kMaxCerts) break;
        if (nvs_entry_next(&it) != ESP_OK) break;
    }
    nvs_release_iterator(it);
    return n;
}

uint8_t GpgSelfCertStore::listIndex(gpg_self_cert_index_entry_t* out, uint8_t max) {
    if (!out || max == 0) return 0;

    nvs_iterator_t it = nullptr;
    if (nvs_entry_find("nvs", kNamespace, NVS_TYPE_BLOB, &it) != ESP_OK || !it) {
        return 0;
    }

    uint8_t n = 0;
    while (it != nullptr && n < max) {
        nvs_entry_info_t info = {};
        nvs_entry_info(it, &info);
        if (hasKeyPrefix(info.key)) {
            gpg_self_cert_t c;
            if (readByName(info.key, &c)) {
                std::snprintf(out[n].nvs_key, sizeof(out[n].nvs_key), "%s", info.key);
                out[n].received_at = c.received_at;
                ++n;
            }
        }
        if (nvs_entry_next(&it) != ESP_OK) break;
    }
    nvs_release_iterator(it);

    std::sort(out, out + n,
              [](const gpg_self_cert_index_entry_t& a, const gpg_self_cert_index_entry_t& b) {
                  return a.received_at < b.received_at;
              });
    return n;
}

bool GpgSelfCertStore::resolveKeyName(uint8_t index, char out[16]) {
    auto buf = ::cdc::core::psramAlloc<gpg_self_cert_index_entry_t>(kMaxCerts);
    if (!buf) return false;
    uint8_t n = listIndex(buf.get(), kMaxCerts);
    if (index >= n) return false;
    std::snprintf(out, 16, "%s", buf[index].nvs_key);
    return true;
}

bool GpgSelfCertStore::getCert(uint8_t index, gpg_self_cert_t* out) {
    if (!out) return false;
    char name[16];
    if (!resolveKeyName(index, name)) return false;
    return readByName(name, out);
}

bool GpgSelfCertStore::deleteCert(const uint8_t issuer_fp_v4[20]) {
    char name[16];
    if (!issuer_fp_v4 || !findByIssuer(issuer_fp_v4, name)) return false;

    ::cdc::core::NvsScope nvs(kNamespace, NVS_READWRITE);
    const bool ok = nvs && nvs_erase_key(nvs, name) == ESP_OK && nvs.commit() == ESP_OK;
    feedback_report(FEEDBACK_SVC_GPG, FEEDBACK_OP_KEY_DELETE, ok ? FEEDBACK_OK : FEEDBACK_FAILED);
    return ok;
}

bool GpgSelfCertStore::dropCertsNotOn(const uint8_t* own_fp) {
    uint8_t subject[kFpLen] = {0};
    size_t subject_len = sizeof(subject);
    esp_err_t err = ESP_OK;
    {
        ::cdc::core::NvsScope nvs(kNamespace, NVS_READONLY);
        err = nvs ? nvs_get_blob(nvs, kKeySubject, subject, &subject_len) : ESP_ERR_NVS_NOT_FOUND;
    }
    if (err != ESP_OK && err != ESP_ERR_NVS_NOT_FOUND) return false;
    const bool has_subject = err == ESP_OK && subject_len == sizeof(subject);
    if (own_fp && has_subject && std::memcmp(subject, own_fp, sizeof(subject)) == 0) return true;

    ::cdc::core::NvsScope nvs(kNamespace, NVS_READWRITE);
    if (!nvs) return false;
    if (has_subject || !own_fp) {
        for (uint8_t slot = 0; slot < kMaxCerts; ++slot) {
            char name[16];
            slotKeyName(slot, name);
            err = nvs_erase_key(nvs, name);
            if (err == ESP_ERR_NVS_NOT_FOUND) continue;
            if (err != ESP_OK) return false;
            LOG_I(TAG, "Certification %s removed: made on a replaced own key", name);
        }
    }
    err = own_fp ? nvs_set_blob(nvs, kKeySubject, own_fp, kFpLen) : nvs_erase_key(nvs, kKeySubject);
    if (err != ESP_OK && err != ESP_ERR_NVS_NOT_FOUND) return false;
    return nvs.commit() == ESP_OK;
}

} // namespace cdc::mod_gpg
