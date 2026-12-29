#include "mod_gpg/GpgRecvStore.h"
#include "cdc_core/NvsSpace.h"
#include "cdc_core/Raii.h"
#include "cdc_core/feedback_report.h"
#include "cdc_log.h"
#include "nvs.h"
#include "nvs_flash.h"
#include <algorithm>
#include <cstdio>
#include <cstring>

static const char* TAG = "GPG_RECV";

namespace cdc::mod_gpg {

namespace {
constexpr const char* kNamespace  = "gpg_recv";
constexpr const char* kKeyPrefix  = "pk_";
constexpr const char* kPacketPrefix = "sg_";
constexpr const char* kKeySigner  = "signer";   ///< V4 fingerprint of the key that made the signatures.
constexpr size_t      kFpLen      = 20;

bool hasKeyPrefix(const char* k) {
    return k && std::strncmp(k, kKeyPrefix, 3) == 0;
}
} // namespace

GpgRecvStore& GpgRecvStore::instance() {
    static GpgRecvStore inst;
    return inst;
}

void GpgRecvStore::slotKeyName(uint8_t slot, char out[16]) {
    std::snprintf(out, 16, "%s%u", kKeyPrefix, static_cast<unsigned>(slot));
}

void GpgRecvStore::packetKeyName(const char* nvs_key, char out[16]) {
    std::snprintf(out, 16, "%s%s", kPacketPrefix, nvs_key + std::strlen(kKeyPrefix));
}

bool GpgRecvStore::erasePacket(const char* nvs_key) {
    char packet[16];
    packetKeyName(nvs_key, packet);
    ::cdc::core::NvsScope nvs(kNamespace, NVS_READWRITE);
    if (!nvs) return false;
    const esp_err_t err = nvs_erase_key(nvs, packet);
    if (err == ESP_ERR_NVS_NOT_FOUND) return true;
    return err == ESP_OK && nvs.commit() == ESP_OK;
}

bool GpgRecvStore::findByFingerprint(const uint8_t fp_v4[20], char name[16],
                                     gpg_recv_key_t* out) {
    nvs_iterator_t it = nullptr;
    if (nvs_entry_find("nvs", kNamespace, NVS_TYPE_BLOB, &it) != ESP_OK || !it) {
        return false;
    }
    bool found = false;
    while (it != nullptr) {
        nvs_entry_info_t info = {};
        nvs_entry_info(it, &info);
        if (hasKeyPrefix(info.key) && readByName(info.key, out) &&
            std::memcmp(out->fingerprint_v4, fp_v4, sizeof(out->fingerprint_v4)) == 0) {
            std::snprintf(name, 16, "%s", info.key);
            found = true;
            break;
        }
        if (nvs_entry_next(&it) != ESP_OK) break;
    }
    nvs_release_iterator(it);
    return found;
}

bool GpgRecvStore::freeKeyName(char out[16]) {
    ::cdc::core::NvsScope nvs(kNamespace, NVS_READWRITE);
    if (!nvs) return false;
    for (uint8_t slot = 0; slot < kMaxKeys; ++slot) {
        slotKeyName(slot, out);
        size_t len = 0;
        esp_err_t err = nvs_get_blob(nvs, out, nullptr, &len);
        if (err == ESP_ERR_NVS_NOT_FOUND) return true;
        if (err != ESP_OK) return false;
    }
    return false;
}

bool GpgRecvStore::readByName(const char* nvs_key, gpg_recv_key_t* out) {
    if (!nvs_key || !out) return false;
    ::cdc::core::NvsScope nvs(kNamespace, NVS_READONLY);
    if (!nvs) return false;
    size_t expected = sizeof(gpg_recv_key_t);
    if (nvs_get_blob(nvs, nvs_key, out, &expected) != ESP_OK) return false;
    return expected == sizeof(gpg_recv_key_t);
}

bool GpgRecvStore::writeByName(const char* nvs_key, const gpg_recv_key_t& key) {
    if (!nvs_key) return false;
    ::cdc::core::NvsScope nvs(kNamespace, NVS_READWRITE);
    if (!nvs) return false;
    const esp_err_t err = ::cdc::core::nvsSetBulkBlob(nvs, nvs_key, &key, sizeof(key));
    if (err != ESP_OK) {
        LOG_W(TAG, "Entry %s not stored (0x%x)", nvs_key, static_cast<unsigned>(err));
        return false;
    }
    return nvs.commit() == ESP_OK;
}

bool GpgRecvStore::addKey(const gpg_recv_key_t& key) {
    char name[16];
    gpg_recv_key_t stored;
    if (findByFingerprint(key.fingerprint_v4, name, &stored)) {
        if (stored.sig_len != 0) {
            LOG_I(TAG, "Key already stored, keeping cross-signed entry %s", name);
            return true;
        }
        // The entry keeps its place in listIndex().
        const uint32_t receivedAt = stored.received_at;
        stored = key;
        stored.received_at = receivedAt;
        return writeByName(name, stored);
    }
    if (!freeKeyName(name)) {
        LOG_W(TAG, "No free slot (%u keys max)", static_cast<unsigned>(kMaxKeys));
        return false;
    }
    return writeByName(name, key);
}

uint8_t GpgRecvStore::count() {
    nvs_iterator_t it = nullptr;
    if (nvs_entry_find("nvs", kNamespace, NVS_TYPE_BLOB, &it) != ESP_OK || !it) {
        return 0;
    }
    uint8_t n = 0;
    while (it != nullptr) {
        nvs_entry_info_t info = {};
        nvs_entry_info(it, &info);
        if (hasKeyPrefix(info.key)) ++n;
        if (n >= kMaxKeys) break;
        if (nvs_entry_next(&it) != ESP_OK) break;
    }
    nvs_release_iterator(it);
    return n;
}

uint8_t GpgRecvStore::listIndex(gpg_recv_index_entry_t* out, uint8_t max) {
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
            gpg_recv_key_t k;
            if (readByName(info.key, &k)) {
                std::memcpy(out[n].fingerprint_v4, k.fingerprint_v4, sizeof(out[n].fingerprint_v4));
                std::memcpy(out[n].user_id, k.user_id, sizeof(out[n].user_id));
                out[n].user_id[sizeof(out[n].user_id) - 1] = '\0';
                out[n].received_at = k.received_at;
                out[n].sig_len = k.sig_len;
                out[n].flags = k.flags;
                ++n;
            }
        }
        if (nvs_entry_next(&it) != ESP_OK) break;
    }
    nvs_release_iterator(it);

    std::sort(out, out + n,
              [](const gpg_recv_index_entry_t& a, const gpg_recv_index_entry_t& b) {
                  return a.received_at < b.received_at;
              });
    return n;
}

bool GpgRecvStore::findKey(const uint8_t fp_v4[20], gpg_recv_key_t* out) {
    if (!fp_v4 || !out) return false;
    char name[16];
    return findByFingerprint(fp_v4, name, out);
}

bool GpgRecvStore::deleteKey(const uint8_t fp_v4[20]) {
    char name[16];
    gpg_recv_key_t stored;
    if (!fp_v4 || !findByFingerprint(fp_v4, name, &stored)) return false;

    ::cdc::core::NvsScope nvs(kNamespace, NVS_READWRITE);
    const bool ok = erasePacket(name) && nvs && nvs_erase_key(nvs, name) == ESP_OK && nvs.commit() == ESP_OK;
    feedback_report(FEEDBACK_SVC_GPG, FEEDBACK_OP_KEY_DELETE, ok ? FEEDBACK_OK : FEEDBACK_FAILED);
    return ok;
}

bool GpgRecvStore::setSignature(const gpg_recv_key_t& signed_key,
                                const uint8_t* sig, size_t sig_len,
                                uint32_t sig_created_at,
                                uint8_t flags)
{
    if (!sig || sig_len == 0) return false;

    char name[16];
    gpg_recv_key_t key;
    if (!findByFingerprint(signed_key.fingerprint_v4, name, &key)) return false;
    if (std::strncmp(key.user_id, signed_key.user_id, sizeof(key.user_id)) != 0) {
        LOG_W(TAG, "Entry %s changed since it was signed", name);
        return false;
    }

    // The packet is stored before the entry that refers to it.
    const bool packet = sig_len > sizeof(key.my_signature);
    char packet_name[16];
    packetKeyName(name, packet_name);
    if (packet) {
        ::cdc::core::NvsScope nvs(kNamespace, NVS_READWRITE);
        if (!nvs || ::cdc::core::nvsSetBulkBlob(nvs, packet_name, sig, sig_len) != ESP_OK || nvs.commit() != ESP_OK) {
            return false;
        }
    }
    std::memset(key.my_signature, 0, sizeof(key.my_signature));
    if (!packet) std::memcpy(key.my_signature, sig, sig_len);
    key.sig_len = packet ? kGpgRecvSigPacket : static_cast<uint8_t>(sig_len);
    key.sig_created_at = sig_created_at;
    key.flags = flags;

    return writeByName(name, key);
}

size_t GpgRecvStore::loadSignaturePacket(const uint8_t fp_v4[20], uint8_t* out, size_t cap) {
    char name[16];
    gpg_recv_key_t key;
    if (!fp_v4 || !out || !findByFingerprint(fp_v4, name, &key) || key.sig_len != kGpgRecvSigPacket) {
        return 0;
    }
    char packet[16];
    packetKeyName(name, packet);
    ::cdc::core::NvsScope nvs(kNamespace, NVS_READONLY);
    size_t len = cap;
    return nvs && nvs_get_blob(nvs, packet, out, &len) == ESP_OK ? len : 0;
}

bool GpgRecvStore::dropSignaturesNotBy(const uint8_t* own_fp) {
    uint8_t signer[kFpLen] = {0};
    size_t signer_len = sizeof(signer);
    esp_err_t err = ESP_OK;
    {
        ::cdc::core::NvsScope nvs(kNamespace, NVS_READONLY);
        err = nvs ? nvs_get_blob(nvs, kKeySigner, signer, &signer_len) : ESP_ERR_NVS_NOT_FOUND;
    }
    if (err != ESP_OK && err != ESP_ERR_NVS_NOT_FOUND) return false;
    const bool has_signer = err == ESP_OK && signer_len == sizeof(signer);
    if (own_fp && has_signer && std::memcmp(signer, own_fp, sizeof(signer)) == 0) return true;

    if (has_signer || !own_fp) {
        for (uint8_t slot = 0; slot < kMaxKeys; ++slot) {
            char name[16];
            slotKeyName(slot, name);
            if (!erasePacket(name)) return false;
            gpg_recv_key_t key;
            if (!readByName(name, &key) || key.sig_len == 0) continue;
            std::memset(key.my_signature, 0, sizeof(key.my_signature));
            key.sig_len = 0;
            key.sig_created_at = 0;
            key.flags = 0;
            if (!writeByName(name, key)) return false;
            LOG_I(TAG, "Cross-signature of %s cleared: made by a replaced own key", name);
        }
    }

    ::cdc::core::NvsScope nvs(kNamespace, NVS_READWRITE);
    if (!nvs) return false;
    err = own_fp ? nvs_set_blob(nvs, kKeySigner, own_fp, kFpLen) : nvs_erase_key(nvs, kKeySigner);
    if (err != ESP_OK && err != ESP_ERR_NVS_NOT_FOUND) return false;
    return nvs.commit() == ESP_OK;
}

} // namespace cdc::mod_gpg
