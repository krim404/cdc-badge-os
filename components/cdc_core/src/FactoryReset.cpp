#include "cdc_core/FactoryReset.h"
#include "cdc_core/AttestationKeyService.h"
#include "cdc_core/KeyStore.h"
#include "cdc_core/feedback_report.h"
#include "cdc_log.h"
#include "nvs.h"
#include "nvs_flash.h"
#include "esp_partition.h"
#include "esp_system.h"
#include <initializer_list>

static const char* TAG = "FactoryReset";

namespace cdc::core {

/// True for an NVS error other than a missing namespace or key or a stored
/// value of another type.
static bool isNvsFault(esp_err_t err) {
    return err != ESP_OK && err != ESP_ERR_NVS_NOT_FOUND && err != ESP_ERR_NVS_TYPE_MISMATCH;
}

/// Erases the whole data partition of the given subtype.
static esp_err_t eraseDataPartition(esp_partition_subtype_t subtype) {
    const esp_partition_t* part = esp_partition_find_first(ESP_PARTITION_TYPE_DATA, subtype, nullptr);
    if (!part) {
        LOG_E(TAG, "No data partition of subtype 0x%02X", static_cast<unsigned>(subtype));
        return ESP_ERR_NOT_FOUND;
    }
    esp_err_t err = esp_partition_erase_range(part, 0, part->size);
    if (err != ESP_OK) {
        LOG_E(TAG, "Erasing partition %s failed: %s", part->label, esp_err_to_name(err));
    }
    return err;
}

/// Erases the key store partition; a partition table without it has nothing to erase.
static esp_err_t eraseKeyStore() {
    const esp_err_t err = nvs_flash_erase_partition(KeyStore::PARTITION);
    if (err == ESP_ERR_NOT_FOUND) {
        return ESP_OK;
    }
    if (err != ESP_OK) {
        LOG_E(TAG, "Erasing partition %s failed: %s", KeyStore::PARTITION, esp_err_to_name(err));
    }
    return err;
}

/// Stores the build-profile byte and the data level in one commit.
static esp_err_t storeWipeMarkers(uint8_t profileByte, uint32_t dataLevel) {
    nvs_handle_t handle = 0;
    esp_err_t err = nvs_open(kBootProfileNs, NVS_READWRITE, &handle);
    if (err != ESP_OK) {
        return err;
    }
    err = nvs_set_u8(handle, kBootProfileKey, profileByte);
    if (err == ESP_OK) {
        err = nvs_set_u32(handle, kDataLevelKey, dataLevel);
    }
    if (err == ESP_OK) {
        err = nvs_commit(handle);
    }
    nvs_close(handle);
    return err;
}

/// Removes both wipe markers, so the boot path repeats an interrupted wipe.
static esp_err_t eraseWipeMarkers() {
    nvs_handle_t handle = 0;
    esp_err_t err = nvs_open(kBootProfileNs, NVS_READWRITE, &handle);
    if (err != ESP_OK) {
        return err;
    }
    for (const char* key : {kBootProfileKey, kDataLevelKey}) {
        const esp_err_t keyErr = nvs_erase_key(handle, key);
        if (keyErr != ESP_OK && keyErr != ESP_ERR_NVS_NOT_FOUND) {
            err = keyErr;
        }
    }
    if (err == ESP_OK) {
        err = nvs_commit(handle);
    }
    nvs_close(handle);
    return err;
}

TropicWipeResult wipeTropic(hal::ISecureElement* se,
                             uint16_t progressEvery,
                             void (*onRmemProgress)(uint16_t, uint16_t)) {
    TropicWipeResult result;

    if (!se || !se->isSessionActive()) {
        LOG_E(TAG, "Cannot wipe TROPIC01: SE session unavailable");
        return result;
    }
    result.sessionReady = true;

    for (uint8_t slot = 0; slot < hal::ISecureElement::ECC_SLOT_COUNT; ++slot) {
        if (se->eccDelete(slot) != hal::SeResult::OK) {
            result.eccFailed++;
        }
    }

    const uint16_t total = hal::ISecureElement::RMEM_SLOT_COUNT;
    for (uint16_t slot = 0; slot < total; ++slot) {
        if (progressEvery && onRmemProgress && (slot % progressEvery) == 0) {
            onRmemProgress(slot, total);
        }
        if (se->rmemErase(slot) != hal::SeResult::OK) {
            result.rmemFailed++;
        }
    }
    if (progressEvery && onRmemProgress) {
        onRmemProgress(total, total);
    }

    // The new key comes last: every erase runs before the key generation.
    result.attestationKey = se->eccGenerate(AttestationKeyService::ATTESTATION_ECC_SLOT,
                                            hal::EccCurve::P256) == hal::SeResult::OK;
    return result;
}

esp_err_t wipeNvs() {
    esp_err_t err = nvs_flash_erase();
    if (err != ESP_OK) {
        LOG_E(TAG, "nvs_flash_erase failed: %s", esp_err_to_name(err));
        return err;
    }
    err = nvs_flash_init();
    if (err != ESP_OK) {
        LOG_E(TAG, "nvs_flash_init failed: %s", esp_err_to_name(err));
        return err;
    }
    return ESP_OK;
}

esp_err_t readDataLevel(uint32_t* level) {
    nvs_handle_t handle = 0;
    esp_err_t err = nvs_open(kBootProfileNs, NVS_READONLY, &handle);
    if (err != ESP_OK) {
        return err;
    }
    err = nvs_get_u32(handle, kDataLevelKey, level);
    nvs_close(handle);
    return err;
}

WipeCheck checkWipeRequired(uint8_t profileByte, uint32_t minDataLevel) {
    nvs_handle_t handle = 0;
    uint8_t profile = 0;
    esp_err_t profileErr = nvs_open(kBootProfileNs, NVS_READONLY, &handle);
    if (profileErr == ESP_OK) {
        profileErr = nvs_get_u8(handle, kBootProfileKey, &profile);
        nvs_close(handle);
    }
    uint32_t level = 0;
    const esp_err_t levelErr = readDataLevel(&level);

    if (isNvsFault(profileErr) || isNvsFault(levelErr)) {
        LOG_E(TAG, "Wipe markers unreadable (profile: %s, data level: %s)",
              esp_err_to_name(profileErr), esp_err_to_name(levelErr));
        return WipeCheck::NvsFault;
    }
    if (profileErr != ESP_OK) {
        LOG_W(TAG, "Build profile absent, full wipe");
        return WipeCheck::Required;
    }
    if (profile != profileByte) {
        LOG_W(TAG, "Build profile 0x%02X differs from 0x%02X, full wipe", profile, profileByte);
        return WipeCheck::Required;
    }
    if (levelErr != ESP_OK) {
        LOG_W(TAG, "Data level absent, full wipe");
        return WipeCheck::Required;
    }
    if (level < minDataLevel) {
        LOG_W(TAG, "Data level %lu below %lu, full wipe",
              static_cast<unsigned long>(level), static_cast<unsigned long>(minDataLevel));
        return WipeCheck::Required;
    }
    return WipeCheck::NotRequired;
}

esp_err_t wipeFlashData() {
    esp_err_t err = wipeNvs();
    if (err == ESP_OK) {
        err = eraseKeyStore();
    }
    if (err == ESP_OK) {
        err = eraseDataPartition(ESP_PARTITION_SUBTYPE_DATA_FAT);
    }
    if (err == ESP_OK) {
        err = eraseDataPartition(ESP_PARTITION_SUBTYPE_DATA_COREDUMP);
    }
    return err;
}

bool finishFullWipe(hal::ISecureElement* se, uint8_t profileByte, uint32_t minDataLevel) {
    const TropicWipeResult result = wipeTropic(se);
    if (!result.complete()) {
        LOG_E(TAG, "TROPIC01 wipe incomplete (session %d, %u ECC, %u R-Memory erases failed, attestation key %d), wipe stays pending",
              result.sessionReady, result.eccFailed, result.rmemFailed, result.attestationKey);
        return false;
    }
    const esp_err_t err = storeWipeMarkers(profileByte, minDataLevel);
    if (err != ESP_OK) {
        LOG_E(TAG, "Storing wipe markers failed: %s, wipe stays pending", esp_err_to_name(err));
        return false;
    }
    LOG_W(TAG, "Full wipe complete, data level %lu", static_cast<unsigned long>(minDataLevel));
    return true;
}

void selfDestruct(hal::ISecureElement* se, uint8_t profileByte, void (*quiesce)()) {
    if (se && !se->isSessionActive() && !se->sessionStart()) {
        LOG_E(TAG, "SE session start failed");
    }
    // Markers first, so an interrupted wipe repeats at boot; then the secure
    // element, which holds the keys and secrets. Nothing before that waits for a
    // USB host or a plugin. The second pass covers slots written until the
    // quiesce; the flash partitions come last.
    const esp_err_t markersErr = eraseWipeMarkers();
    if (markersErr != ESP_OK) {
        LOG_E(TAG, "Removing the wipe markers failed: %s", esp_err_to_name(markersErr));
    }
    (void)wipeTropic(se);  // the second pass decides
    quiesce();
    feedback_discard_stored();
    const TropicWipeResult tropic = wipeTropic(se);
    const esp_err_t flashErr = wipeFlashData();
    bool complete = false;
    if (!tropic.complete() || flashErr != ESP_OK) {
        LOG_E(TAG, "Self-destruct incomplete (TROPIC01 %s, flash %s), wipe stays pending",
              tropic.complete() ? "complete" : "incomplete", esp_err_to_name(flashErr));
    } else {
        const esp_err_t err = storeWipeMarkers(profileByte, kMinDataLevel);
        if (err != ESP_OK) {
            LOG_E(TAG, "Storing wipe markers failed: %s, wipe stays pending", esp_err_to_name(err));
        } else {
            complete = true;
        }
    }
    // Critical reports survive the restart and are shown after it.
    feedback_report(FEEDBACK_SVC_BADGE, FEEDBACK_OP_RESET, complete ? FEEDBACK_OK : FEEDBACK_FAILED);
    esp_restart();
}

} // namespace cdc::core
