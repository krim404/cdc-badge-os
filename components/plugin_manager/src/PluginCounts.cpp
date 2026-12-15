/**
 * \file
 * \brief The counts plugins show, kept in NVS.
 */

#include "plugin_manager/PluginCounts.h"
#include "cdc_core/Raii.h"
#include "cdc_log.h"

#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "nvs.h"

namespace cdc::plugin_manager {

namespace {

const char* TAG = "PLG_COUNT";
constexpr const char* NVS_NAMESPACE = "plg_counts";
constexpr const char* NVS_KEY_TABLE = "table";

SemaphoreHandle_t countsMutex() {
    static SemaphoreHandle_t s_mutex = xSemaphoreCreateMutex();
    return s_mutex;
}

} // namespace

PluginCounts& PluginCounts::instance() {
    static PluginCounts s_instance;
    return s_instance;
}

void PluginCounts::loadOnce() {
    if (loaded_) return;
    loaded_ = true;
    core::NvsScope nvs(NVS_NAMESPACE, NVS_READONLY);
    if (!nvs) return;  // nothing stored yet
    uint8_t record[PluginCountTable::RECORD_BYTES];
    size_t len = sizeof(record);
    const esp_err_t err = nvs_get_blob(nvs, NVS_KEY_TABLE, record, &len);
    if (err == ESP_ERR_NVS_NOT_FOUND) return;
    if (err != ESP_OK || !table_.load(record, len)) LOG_E(TAG, "Plugin counts not readable");
}

bool PluginCounts::save() {
    core::NvsScope nvs(NVS_NAMESPACE, NVS_READWRITE);
    esp_err_t err = nvs.status();
    if (err == ESP_OK) err = nvs_set_blob(nvs, NVS_KEY_TABLE, table_.record(), PluginCountTable::RECORD_BYTES);
    if (err == ESP_OK) err = nvs.commit();
    if (err != ESP_OK) LOG_E(TAG, "Plugin counts not stored: %s", esp_err_to_name(err));
    return err == ESP_OK;
}

uint16_t PluginCounts::get(const char* id) {
    core::MutexGuard guard(countsMutex());
    loadOnce();
    return table_.get(id);
}

bool PluginCounts::set(const char* id, uint16_t count) {
    core::MutexGuard guard(countsMutex());
    loadOnce();
    const uint16_t before = table_.get(id);
    if (!table_.set(id, count)) return before == count;
    generation_.fetch_add(1, std::memory_order_acq_rel);
    return save();
}

} // namespace cdc::plugin_manager
