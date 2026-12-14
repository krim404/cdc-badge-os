/**
 * \file
 * \brief Implementation of the SystemLock lockdown latch.
 */

#include "cdc_core/SystemLock.h"
#include "cdc_core/SleepBackstop.h"
#include "cdc_hal/ISecureElement.h"
#include "cdc_log.h"
#include "esp_sleep.h"
#include "esp_system.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "nvs.h"

#include <cstring>

static const char* TAG = "SysLock";

namespace cdc::core {

static constexpr const char* kRecordNs = "syslock";
static constexpr const char* kRecordKey = "last";

/**
 * \brief Returns the process-wide lockdown latch singleton.
 */
SystemLock& SystemLock::instance() {
    static SystemLock s_instance;
    return s_instance;
}

const char* SystemLock::reasonText(LockdownReason reason) {
    switch (reason) {
        case LockdownReason::TR01_ALARM_MODE:  return "Secure element alarm";
        case LockdownReason::TR01_UNREACHABLE: return "Secure element offline";
        case LockdownReason::TR01_INIT_FAILED: return "Secure element init failed";
        case LockdownReason::NVS_UNREADABLE:   return "Non-volatile storage unreadable";
        case LockdownReason::BOOT_STEP_FAILED: return "Boot step failed";
        default:                               return "Unknown failure";
    }
}

esp_err_t SystemLock::readLastLockdown(LockdownRecord* out) {
    nvs_handle_t handle = 0;
    esp_err_t err = nvs_open(kRecordNs, NVS_READONLY, &handle);
    if (err != ESP_OK) {
        return err;
    }
    size_t len = sizeof(*out);
    err = nvs_get_blob(handle, kRecordKey, out, &len);
    nvs_close(handle);
    if (err == ESP_OK && len != sizeof(*out)) {
        err = ESP_ERR_INVALID_SIZE;
    }
    if (err == ESP_OK) {
        out->detail[sizeof(out->detail) - 1] = '\0';
    }
    return err;
}

/**
 * \brief Stores reason and detail as one NVS blob. NVS skips the flash write
 *        when the stored record is identical.
 */
void SystemLock::storeRecord(LockdownReason reason, const char* detail) {
    LockdownRecord record = {};
    record.reason = reason;
    if (detail) {
        strlcpy(record.detail, detail, sizeof(record.detail));
    }
    nvs_handle_t handle = 0;
    esp_err_t err = nvs_open(kRecordNs, NVS_READWRITE, &handle);
    if (err == ESP_OK) {
        err = nvs_set_blob(handle, kRecordKey, &record, sizeof(record));
        if (err == ESP_OK) {
            err = nvs_commit(handle);
        }
        nvs_close(handle);
    }
    if (err != ESP_OK) {
        LOG_E(TAG, "Storing the lockdown record failed: %s", esp_err_to_name(err));
    }
}

/**
 * \brief Latches the lockdown flag. Idempotent.
 * \param reason Reason recorded only on the first call.
 * \param detail Optional static-lifetime string with extra context.
 */
void SystemLock::triggerLockdown(LockdownReason reason, const char* detail) {
    bool expected = false;
    if (locked_.compare_exchange_strong(expected, true,
                                        std::memory_order_acq_rel,
                                        std::memory_order_acquire)) {
        reason_.store(reason, std::memory_order_release);
        detail_.store(detail, std::memory_order_release);
        LOG_E(TAG, "LOCKDOWN triggered (reason=%u, detail=%s)",
              static_cast<unsigned>(reason), detail ? detail : "(none)");
    }
}

/**
 * \brief Stores the UI shutdown handler pointer.
 * \param handler Handler invoked once from main context before deep sleep.
 */
void SystemLock::setShutdownHandler(ShutdownHandler handler) {
    handler_.store(handler, std::memory_order_release);
}

/**
 * \brief Main-loop poll. Runs the shutdown sequence if the latch is set.
 */
void SystemLock::enforceIfLocked() {
    if (!locked_.load(std::memory_order_acquire)) {
        return;
    }
    performShutdown();
}

/**
 * \brief Final shutdown: record, handler, log flush, secure-element sleep,
 *        then deep sleep without wakes.
 */
[[noreturn]] void SystemLock::performShutdown() {
    LockdownReason reason = reason_.load(std::memory_order_acquire);
    LOG_E(TAG, "Entering hardware lockdown - reason=%u", static_cast<unsigned>(reason));

    const char* detail = detail_.load(std::memory_order_acquire);
    storeRecord(reason, detail);

    ShutdownHandler handler = handler_.load(std::memory_order_acquire);
    if (handler) {
        handler(reason, detail);
    }

    // Give the UI handler time to drive a full e-paper refresh (~1 s) and the
    // CDC / UART transports time to drain the lockdown log entries before
    // power is cut. Other tasks see isLocked()==true and are expected to
    // drop any new input events for the duration.
    console_flush();
    vTaskDelay(pdMS_TO_TICKS(2000));
    console_flush();

    if (auto* se = hal::getSecureElementInstance()) {
        se->sleep();
    }

    // Nothing may wake the badge from the lockdown, the sleep backstop included.
    sleepBackstopDisarm();
    esp_sleep_disable_wakeup_source(ESP_SLEEP_WAKEUP_ALL);
    esp_deep_sleep_start();

    // Defensive: deep sleep does not return.
    for (;;) {
        vTaskDelay(portMAX_DELAY);
    }
}

} // namespace cdc::core
