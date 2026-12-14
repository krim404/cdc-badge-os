/**
 * \file PowerScaling.cpp
 * \brief Dynamic frequency scaling and CPU power-down in light sleep.
 */

#include "cdc_hal/PowerScaling.h"

#include "cdc_log.h"
#include "esp_pm.h"
#include "esp_private/sleep_cpu.h"
#include "sdkconfig.h"

static const char* TAG = "PM";

namespace cdc::hal {

/** \brief CPU frequency lock held while USB is present; called from the main task only. */
static esp_pm_lock_handle_t s_usbLock = nullptr;
static bool s_usbLockHeld = false;

bool powerScalingInit() {
    esp_err_t err = esp_pm_lock_create(ESP_PM_CPU_FREQ_MAX, 0, "usb", &s_usbLock);
    if (err != ESP_OK) {
        LOG_E(TAG, "USB lock not created: %s", esp_err_to_name(err));
        return false;
    }
    // The main loop releases the lock on its first pass if no USB is present.
    err = esp_pm_lock_acquire(s_usbLock);
    if (err != ESP_OK) {
        LOG_E(TAG, "USB lock not acquired: %s", esp_err_to_name(err));
        return false;
    }
    s_usbLockHeld = true;

    const esp_pm_config_t config = {
        .max_freq_mhz = CONFIG_ESP_DEFAULT_CPU_FREQ_MHZ,
        .min_freq_mhz = kPmMinCpuMhz,
        .light_sleep_enable = false,
    };
    err = esp_pm_configure(&config);
    if (err != ESP_OK) {
        LOG_E(TAG, "Frequency scaling not configured: %s", esp_err_to_name(err));
        return false;
    }

    // esp_pm_configure() allocates the CPU retention memory only together with
    // automatic light sleep; the manual light sleep needs it as well.
    err = sleep_cpu_configure(true);
    if (err != ESP_OK) {
        LOG_W(TAG, "CPU stays powered in light sleep: %s", esp_err_to_name(err));
    }
    return true;
}

void powerScalingSetUsbPresent(bool usbPresent) {
    if (!s_usbLock || usbPresent == s_usbLockHeld) return;
    const esp_err_t err = usbPresent ? esp_pm_lock_acquire(s_usbLock) : esp_pm_lock_release(s_usbLock);
    if (err != ESP_OK) {
        LOG_E(TAG, "USB lock %s failed: %s", usbPresent ? "acquire" : "release", esp_err_to_name(err));
        return;
    }
    s_usbLockHeld = usbPresent;
}

}  // namespace cdc::hal
