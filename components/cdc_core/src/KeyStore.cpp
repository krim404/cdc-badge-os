#include "cdc_core/KeyStore.h"

#include "cdc_core/Bytes.h"
#include "cdc_core/Crypto.h"
#include "cdc_core/NvsSpace.h"
#include "cdc_core/PinManager.h"
#include "cdc_core/Raii.h"
#include "cdc_hal/ISecureElement.h"
#include "cdc_log.h"
#include "esp_partition.h"
#include "nvs_flash.h"
#include "sdkconfig.h"

#include <cstring>

static const char* TAG = "KeyStore";

namespace cdc::core {

namespace {

constexpr const char* kMarkerKey = "formatted";

// Sealed record: version, type, public length (2, big endian), public part,
// nonce, ciphertext, tag.
constexpr uint8_t kVersion = 1;
constexpr size_t kHeaderLen = 4;
constexpr size_t kNonceLen = 12;
constexpr size_t kOverhead = kHeaderLen + kNonceLen + crypto::GCM_TAG_LEN;
constexpr size_t kKeyLen = 32;
constexpr const char* kKeyInfo = "KEYSTORE-V1";

/// A sealed record preceded by its namespace and name, each with its
/// terminator. Everything up to the end of the public part is the AAD.
struct RecordBuffer {
    size_t namesLen;
    PsramUniquePtr<uint8_t> bytes;

    RecordBuffer(const char* ns, const char* name, size_t recordLen)
        : namesLen(std::strlen(ns) + 1 + std::strlen(name) + 1), bytes(psramAlloc<uint8_t>(namesLen + recordLen))
    {
        if (!bytes) return;
        const size_t nsLen = std::strlen(ns) + 1;
        std::memcpy(bytes.get(), ns, nsLen);
        std::memcpy(bytes.get() + nsLen, name, namesLen - nsLen);
    }

    uint8_t* record() { return bytes.get() + namesLen; }
};

/// The storage key, wiped at the end of the scope.
struct StorageKey {
    uint8_t bytes[kKeyLen];
    const bool ok = PinManager::instance().deriveStorageKey(kKeyInfo, bytes);
    ~StorageKey() { crypto::wipe(bytes, sizeof(bytes)); }
};

esp_err_t openPartition()
{
#ifdef CONFIG_NVS_ENCRYPTION
    // The keys of the main NVS, which nvs_flash_init() has generated.
    nvs_sec_cfg_t cfg = {};
    esp_err_t err = nvs_flash_read_security_cfg_v2(nvs_flash_get_default_security_scheme(), &cfg);
    if (err == ESP_OK) err = nvs_flash_secure_init_partition(KeyStore::PARTITION, &cfg);
    crypto::wipe(&cfg, sizeof(cfg));
    return err;
#else
    return nvs_flash_init_partition(KeyStore::PARTITION);
#endif
}

NvsScope openNamespace(const char* ns, nvs_open_mode_t mode)
{
    nvs_handle_t handle = 0;
    const esp_err_t err = nvs_open_from_partition(KeyStore::PARTITION, ns, mode, &handle);
    return NvsScope(handle, err);
}

KeyStore::Result toResult(esp_err_t err)
{
    switch (err) {
        case ESP_OK:                       return KeyStore::Result::OK;
        case ESP_ERR_NVS_NOT_FOUND:        return KeyStore::Result::NOT_FOUND;
        case ESP_ERR_NVS_NOT_ENOUGH_SPACE: return KeyStore::Result::FULL;
        case ESP_ERR_NVS_INVALID_LENGTH:   return KeyStore::Result::BUFFER_TOO_SMALL;
        default:
            LOG_E(TAG, "NVS error: %s", esp_err_to_name(err));
            return KeyStore::Result::FAILED;
    }
}

}  // namespace

KeyStore& KeyStore::instance()
{
    static KeyStore store;
    return store;
}

bool KeyStore::init()
{
    std::lock_guard<std::mutex> lock(mutex_);
    if (partition_ == State::READY) return true;
    if (!esp_partition_find_first(ESP_PARTITION_TYPE_DATA, ESP_PARTITION_SUBTYPE_DATA_NVS, PARTITION)) {
        LOG_W(TAG, "No partition %s, key store off", PARTITION);
        partition_ = State::NO_PARTITION;
        return false;
    }

    NvsScope marker(MARKER_NS, NVS_READWRITE);
    uint8_t formatted = 0;
    esp_err_t err = marker ? nvs_get_u8(marker, kMarkerKey, &formatted) : marker.status();
    const bool format = marker && err == ESP_ERR_NVS_NOT_FOUND;
    if (format) {
        LOG_I(TAG, "Formatting the key store");
        err = nvs_flash_erase_partition(PARTITION);
    }
    if (err == ESP_OK) err = openPartition();
    if (err == ESP_OK && format) {
        err = nvs_set_u8(marker, kMarkerKey, 1);
        if (err == ESP_OK) err = marker.commit();
        // Without the marker the next boot formats again, so nothing may be stored.
        if (err != ESP_OK) nvs_flash_deinit_partition(PARTITION);
    }
    if (err != ESP_OK) {
        LOG_E(TAG, "Key store unavailable: %s", esp_err_to_name(err));
        return false;
    }
    partition_ = State::READY;
    return true;
}

KeyStore::State KeyStore::stateLocked() const
{
    if (partition_ != State::READY) return partition_;
    return PinManager::instance().isPinSet() ? State::READY : State::NO_DEVICE_SECRET;
}

KeyStore::State KeyStore::state() const
{
    std::lock_guard<std::mutex> lock(mutex_);
    return stateLocked();
}

KeyStore::Result KeyStore::write(const char* ns, const char* name, const uint8_t* data, size_t len)
{
    esp_err_t err = nvsCheckRoom(nvsBlobEntries(len), 0, PARTITION);
    if (err != ESP_OK) return toResult(err);
    NvsScope nvs = openNamespace(ns, NVS_READWRITE);
    err = nvs ? nvs_set_blob(nvs, name, data, len) : nvs.status();
    if (err == ESP_OK) err = nvs.commit();
    return toResult(err);
}

KeyStore::Result KeyStore::put(const char* ns, const char* name, uint8_t type, const uint8_t* pub, size_t pubLen,
                               const uint8_t* secret, size_t secretLen)
{
    if (pubLen > UINT16_MAX) return Result::FAILED;
    std::lock_guard<std::mutex> lock(mutex_);
    if (stateLocked() != State::READY) return Result::UNAVAILABLE;

    const size_t recordLen = kOverhead + pubLen + secretLen;
    RecordBuffer buf(ns, name, recordLen);
    if (!buf.bytes) return Result::FAILED;
    uint8_t* header = buf.record();
    header[0] = kVersion;
    header[1] = type;
    writeBe16(header + 2, static_cast<uint16_t>(pubLen));
    if (pubLen > 0) std::memcpy(header + kHeaderLen, pub, pubLen);
    uint8_t* nonce = header + kHeaderLen + pubLen;
    uint8_t* ct = nonce + kNonceLen;

    hal::ISecureElement* se = hal::getSecureElementInstance();
    if (!se || !se->getRandomStrict(nonce, kNonceLen)) {
        LOG_E(TAG, "No random nonce from the secure element");
        return Result::FAILED;
    }
    StorageKey key;
    if (!key.ok) return Result::UNAVAILABLE;
    if (!crypto::aesGcm256Seal(key.bytes, nonce, kNonceLen, buf.bytes.get(), buf.namesLen + kHeaderLen + pubLen,
                               secret, secretLen, ct, ct + secretLen)) {
        return Result::FAILED;
    }
    return write(ns, name, buf.record(), recordLen);
}

KeyStore::Result KeyStore::get(const char* ns, const char* name, uint8_t* type, uint8_t* pub, size_t* pubLen,
                               uint8_t* secret, size_t* secretLen)
{
    std::lock_guard<std::mutex> lock(mutex_);
    if (stateLocked() != State::READY) return Result::UNAVAILABLE;

    NvsScope nvs = openNamespace(ns, NVS_READONLY);
    size_t recordLen = 0;
    esp_err_t err = nvs ? nvs_get_blob(nvs, name, nullptr, &recordLen) : nvs.status();
    if (err != ESP_OK) return toResult(err);
    if (recordLen < kOverhead) return Result::DAMAGED;
    RecordBuffer buf(ns, name, recordLen);
    if (!buf.bytes) return Result::FAILED;
    err = nvs_get_blob(nvs, name, buf.record(), &recordLen);
    if (err != ESP_OK) return toResult(err);

    const uint8_t* header = buf.record();
    const size_t storedPubLen = readBe16(header + 2);
    if (header[0] != kVersion || storedPubLen > recordLen - kOverhead) return Result::DAMAGED;
    const size_t storedSecretLen = recordLen - kOverhead - storedPubLen;
    if (storedPubLen > *pubLen || storedSecretLen > *secretLen) return Result::BUFFER_TOO_SMALL;

    StorageKey key;
    if (!key.ok) return Result::UNAVAILABLE;
    const uint8_t* nonce = header + kHeaderLen + storedPubLen;
    const uint8_t* ct = nonce + kNonceLen;
    if (!crypto::aesGcm256Open(key.bytes, nonce, kNonceLen, buf.bytes.get(),
                               buf.namesLen + kHeaderLen + storedPubLen, ct, storedSecretLen,
                               ct + storedSecretLen, secret)) {
        LOG_E(TAG, "Record %s/%s does not open", ns, name);
        return Result::DAMAGED;
    }
    *type = header[1];
    if (storedPubLen > 0) std::memcpy(pub, header + kHeaderLen, storedPubLen);
    *pubLen = storedPubLen;
    *secretLen = storedSecretLen;
    return Result::OK;
}

KeyStore::Result KeyStore::putBlob(const char* ns, const char* name, const uint8_t* data, size_t len)
{
    std::lock_guard<std::mutex> lock(mutex_);
    return stateLocked() == State::READY ? write(ns, name, data, len) : Result::UNAVAILABLE;
}

KeyStore::Result KeyStore::getBlob(const char* ns, const char* name, uint8_t* out, size_t* len)
{
    std::lock_guard<std::mutex> lock(mutex_);
    if (stateLocked() != State::READY) return Result::UNAVAILABLE;
    NvsScope nvs = openNamespace(ns, NVS_READONLY);
    return toResult(nvs ? nvs_get_blob(nvs, name, out, len) : nvs.status());
}

KeyStore::Result KeyStore::erase(const char* ns, const char* name)
{
    std::lock_guard<std::mutex> lock(mutex_);
    if (partition_ != State::READY) return Result::UNAVAILABLE;
    NvsScope nvs = openNamespace(ns, NVS_READWRITE);
    esp_err_t err = nvs ? nvs_erase_key(nvs, name) : nvs.status();
    if (err == ESP_OK) err = nvs.commit();
    return toResult(err);
}

KeyStore::Result KeyStore::eraseNamespace(const char* ns)
{
    std::lock_guard<std::mutex> lock(mutex_);
    if (partition_ != State::READY) return Result::UNAVAILABLE;
    NvsScope nvs = openNamespace(ns, NVS_READWRITE);
    esp_err_t err = nvs ? nvs_erase_all(nvs) : nvs.status();
    if (err == ESP_OK) err = nvs.commit();
    return toResult(err);
}

size_t KeyStore::list(const char* ns, char (*names)[NVS_KEY_NAME_MAX_SIZE], size_t max)
{
    std::lock_guard<std::mutex> lock(mutex_);
    if (partition_ != State::READY) return 0;
    size_t count = 0;
    nvs_iterator_t it = nullptr;
    esp_err_t err = nvs_entry_find(PARTITION, ns, NVS_TYPE_BLOB, &it);
    while (err == ESP_OK && count < max) {
        nvs_entry_info_t info = {};
        nvs_entry_info(it, &info);
        std::memcpy(names[count++], info.key, NVS_KEY_NAME_MAX_SIZE);
        err = nvs_entry_next(&it);
    }
    nvs_release_iterator(it);
    return count;
}

}  // namespace cdc::core
