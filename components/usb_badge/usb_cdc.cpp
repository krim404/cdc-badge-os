/**
 * USB CDC Serial Implementation
 *
 * Uses TinyUSB for USB CDC serial console.
 * Based on cdc-badge-os-legacy/components/usb_badge/usb_hid.cpp
 */

#include "usb_badge/usb_cdc.h"
#include "usb_badge/usb_hid.h"
#include "cdc_core/feature_flags.h"

#include "cdc_log.h"
#include "cdc_core/EventBus.h"
#include "cdc_core/feedback_report.h"
#include "cdc_core/UsbKeepUnlocked.h"
#include "esp_err.h"
#include "esp_idf_version.h"
#include "esp_rom_sys.h"
#include "esp_system.h"
#include "esp_task_wdt.h"

#if ESP_IDF_VERSION >= ESP_IDF_VERSION_VAL(5, 3, 0) && defined(CONFIG_SOC_USB_OTG_SUPPORTED) && CONFIG_SOC_USB_OTG_SUPPORTED
#include "esp_private/usb_phy.h"
#include "soc/rtc_cntl_reg.h"
#include "soc/soc.h"
#endif

#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

extern "C" {
#include "tusb.h"
#include "class/cdc/cdc.h"
}

#include <atomic>
#include <cstring>

static const char* TAG = "USB";

/**
 * \brief Internal USB CDC startup and task state.
 */

/** \brief Root hub port tusb_init() brings up. */
static constexpr uint8_t kUsbRhport = 0;

/** \brief Longest time usb_cdc_write() waits without the host taking a byte. */
static constexpr uint32_t kCdcWriteTimeoutMs = 20;

/** \brief Longest wait of the device task for a TinyUSB event; it feeds the TWDT at least this often. */
static constexpr uint32_t kUsbTaskWdtFeedMs = 1000;

static bool g_usb_prepared = false;    // PHY and descriptors ready
static bool g_usb_started = false;     // TinyUSB running
static TaskHandle_t g_usb_task = nullptr;
/** \brief Number of host configurations since boot; counted on the TinyUSB device task. */
static std::atomic<uint32_t> g_mount_generation{0};
/** \brief Called when the host closes the serial port. */
static std::atomic<void (*)(void)> g_session_end_hook{nullptr};

#if ESP_IDF_VERSION >= ESP_IDF_VERSION_VAL(5, 3, 0) && defined(CONFIG_SOC_USB_OTG_SUPPORTED) && CONFIG_SOC_USB_OTG_SUPPORTED
static usb_phy_handle_t g_usb_phy = nullptr;

/**
 * \brief Initializes USB PHY once on supported platforms.
 * \return `true` if PHY is ready.
 */
static bool usb_phy_init_once(void) {
    if (g_usb_phy) return true;

    // RTC_CNTL_USB_CONF survives deep sleep and watchdog resets. The OTG core
    // reset in tusb_init() completes from its power-on value 0, where the
    // internal PHY belongs to the USB Serial JTAG until usb_new_phy() takes it.
    const uint32_t usbConf = REG_READ(RTC_CNTL_USB_CONF_REG);
    if (usbConf != 0) {
        LOG_W(TAG, "RTC USB config 0x%08lx kept from before the reset, cleared",
              (unsigned long)usbConf);
        REG_WRITE(RTC_CNTL_USB_CONF_REG, 0);
    }

    usb_phy_config_t phy_conf = {
        .controller = USB_PHY_CTRL_OTG,
        .target = USB_PHY_TARGET_INT,
        .otg_mode = USB_OTG_MODE_DEVICE,
        .otg_speed = USB_PHY_SPEED_UNDEFINED,
        .ext_io_conf = nullptr,
        .otg_io_conf = nullptr,
    };

    esp_err_t err = usb_new_phy(&phy_conf, &g_usb_phy);
    if (err != ESP_OK) {
        LOG_E(TAG, "USB PHY init failed: %s", esp_err_to_name(err));
        return false;
    }
    return true;
}
#endif

/**
 * \brief TinyUSB device task.
 */

/**
 * \brief TinyUSB device task loop. Watched by the task watchdog: a class
 *        callback that blocks it ends in a panic with a core dump.
 * \param arg Task parameter (unused).
 */
static void usb_device_task(void* arg) {
    (void)arg;
    const bool watched = esp_task_wdt_add(nullptr) == ESP_OK;
    if (!watched) LOG_E(TAG, "USB device task not watched by the TWDT");
    while (1) {
        tud_task_ext(kUsbTaskWdtFeedMs, false);
        if (watched) esp_task_wdt_reset();
    }
}

/**
 * \brief Public USB CDC API implementation.
 */

/**
 * \brief Disconnects from the host and releases the PHY before a restart.
 */
static void usb_shutdown_handler(void) {
    if (tud_inited()) {
        tud_disconnect();
        esp_rom_delay_us(50000);
    }
#if ESP_IDF_VERSION >= ESP_IDF_VERSION_VAL(5, 3, 0) && defined(CONFIG_SOC_USB_OTG_SUPPORTED) && CONFIG_SOC_USB_OTG_SUPPORTED
    if (g_usb_phy) {
        usb_del_phy(g_usb_phy);
        g_usb_phy = nullptr;
    }
#endif
    esp_rom_delay_us(50000);
}

/**
 * \brief Starts the TinyUSB stack and creates the USB device task.
 *
 * Without the device task the stack is shut down again, so tud_inited()
 * reports it as not running.
 *
 * \return `true` if USB stack startup succeeded, otherwise `false`.
 */
static bool usb_start_stack(void) {
    if (g_usb_started) return true;

    if (!tusb_init()) {
        LOG_E(TAG, "TinyUSB init failed");
        return false;
    }

    vTaskDelay(pdMS_TO_TICKS(10));

    // Runs the TinyUSB class callbacks of CDC, HID, MSC and CCID; CCID APDUs
    // run on the CCID worker task (components/cdc_scard/src/ccid_driver.cpp).
    if (xTaskCreate(usb_device_task, "usbd", 8192, nullptr,
                    configMAX_PRIORITIES - 1, &g_usb_task) != pdPASS) {
        LOG_E(TAG, "USB device task creation failed");
        g_usb_task = nullptr;
        if (!tusb_deinit(kUsbRhport)) {
            LOG_E(TAG, "TinyUSB deinit failed");
        }
        return false;
    }

    g_usb_started = true;
    return true;
}

bool usb_cdc_init(void) {
    if (g_usb_prepared) return true;

    // Prepare USB descriptors and PHY
    if (!usb_hid_init()) {
        LOG_E(TAG, "USB HID init failed");
        return false;
    }

#if ESP_IDF_VERSION >= ESP_IDF_VERSION_VAL(5, 3, 0) && defined(CONFIG_SOC_USB_OTG_SUPPORTED) && CONFIG_SOC_USB_OTG_SUPPORTED
    if (!usb_phy_init_once()) {
        LOG_E(TAG, "USB PHY init failed");
        return false;
    }
#endif

    g_usb_prepared = true;

    // Registered at boot before any WiFi start: esp_restart() calls the newest
    // handler first, so the WiFi handlers stop the radio before the USB PHY is
    // released.
    const esp_err_t err = esp_register_shutdown_handler(usb_shutdown_handler);
    if (err != ESP_OK) {
        LOG_E(TAG, "USB shutdown handler registration failed: %s", esp_err_to_name(err));
    }

#ifdef CONFIG_USB_EARLY_DEBUG
    // Early debug mode: Start USB immediately
    LOG_I(TAG, "USB CDC init (early debug mode)");
    if (!usb_start_stack()) {
        return false;
    }
    LOG_I(TAG, "USB CDC ready (will re-enumerate after modules load)");
#else
    // Production mode: Defer USB start until usb_cdc_start() is called
    // Note: No logging here as USB is not yet available!
#endif

    return true;
}

/**
 * \brief Starts USB CDC runtime (or triggers re-enumeration in early-debug mode).
 * \return `true` if USB is running after call.
 */
bool usb_cdc_start(void) {
    if (!g_usb_prepared) {
        // Not initialized yet
        return false;
    }

    if (g_usb_started) {
#ifdef CONFIG_USB_EARLY_DEBUG
        // In early debug mode, we need to re-enumerate after modules loaded
        LOG_I(TAG, "USB re-enumerating with final configuration...");
        usb_cdc_reenumerate();
#endif
        return true;
    }

    // Start USB stack for the first time (production mode)
    if (!usb_start_stack()) {
        return false;
    }

    LOG_I(TAG, "USB CDC started");
    return true;
}

/**
 * \brief Forces a USB re-enumeration by toggling the bus connection.
 */
void usb_cdc_reenumerate(void) {
    if (!g_usb_started || !tud_inited()) return;
    tud_disconnect();
    vTaskDelay(pdMS_TO_TICKS(50));
    tud_connect();
}

/**
 * \brief Returns whether USB CDC is connected and ready.
 * \return `true` if host CDC connection is active.
 */
bool usb_cdc_ready(void) {
    return g_usb_started && tud_cdc_connected();
}

/**
 * \brief Returns whether a USB host has configured the badge and keeps the
 *        bus running.
 * \return `false` on a pure power supply, before enumeration and while the
 *         bus is suspended.
 */
/**
 * \brief Returns the number of host configurations since boot.
 * \return Configuration count.
 */
uint32_t usb_cdc_mount_generation(void) {
    return g_mount_generation.load(std::memory_order_relaxed);
}

void usb_cdc_set_session_end_hook(void (*hook)(void)) {
    g_session_end_hook.store(hook, std::memory_order_release);
}

bool usb_cdc_in_device_task(void) {
    return g_usb_task != nullptr && xTaskGetCurrentTaskHandle() == g_usb_task;
}

bool usb_host_enumerated(void) {
    return g_usb_started && tud_mounted() && !tud_suspended();
}

/**
 * \brief Writes byte buffer to USB CDC endpoint.
 *
 * Writes nothing while no terminal has the port open (DTR clear). A reading
 * host receives any length completely; once the host has taken no byte for
 * kCdcWriteTimeoutMs, the rest is dropped.
 *
 * \param data Data buffer.
 * \param len Number of bytes to write.
 * \return Number of bytes written.
 */
size_t usb_cdc_write(const uint8_t* data, size_t len) {
    if (!g_usb_started || !data || len == 0 || !tud_cdc_connected()) return 0;

    size_t written = 0;
    TickType_t lastProgress = xTaskGetTickCount();
    while (written < len) {
        size_t avail = tud_cdc_write_available();
        if (avail == 0) {
            tud_cdc_write_flush();
            if (xTaskGetTickCount() - lastProgress >= pdMS_TO_TICKS(kCdcWriteTimeoutMs)) break;
            vTaskDelay(1);
            continue;
        }

        size_t chunk = (len - written > avail) ? avail : (len - written);
        size_t sent = tud_cdc_write(data + written, chunk);
        written += sent;

        if (sent == 0) break;
        lastProgress = xTaskGetTickCount();
    }

    tud_cdc_write_flush();
    return written;
}

/**
 * \brief Writes null-terminated string to USB CDC.
 * \param str String to write.
 * \return Number of bytes written.
 */
size_t usb_cdc_print(const char* str) {
    if (!str) return 0;
    return usb_cdc_write((const uint8_t*)str, strlen(str));
}

/**
 * \brief Reads bytes from USB CDC endpoint.
 * \param data Output buffer.
 * \param len Maximum bytes to read.
 * \return Number of bytes read.
 */
size_t usb_cdc_read(uint8_t* data, size_t len) {
    if (!g_usb_started || !data || len == 0) return 0;
    return tud_cdc_read(data, len);
}

/**
 * \brief Reads one character from USB CDC stream.
 * \return Character value or `-1` if unavailable.
 */
int usb_cdc_getchar(void) {
    if (!g_usb_started) return -1;

    uint8_t c;
    if (tud_cdc_read(&c, 1) == 1) {
        return c;
    }
    return -1;
}

/**
 * \brief Returns number of bytes available for read.
 * \return Pending byte count.
 */
size_t usb_cdc_available(void) {
    if (!g_usb_started) return 0;
    return tud_cdc_available();
}

/**
 * \brief Flushes pending USB CDC writes.
 */
void usb_cdc_flush(void) {
    if (!g_usb_started) return;
    tud_cdc_write_flush();
    vTaskDelay(pdMS_TO_TICKS(10));
}

/** \brief Runs the hook of usb_cdc_set_session_end_hook(), if any. */
static void runSessionEndHook() {
    void (*hook)(void) = g_session_end_hook.load(std::memory_order_acquire);
    if (hook) hook();
}

// TinyUSB device-level callbacks, published on the EventBus (queued, dispatched
// from the main loop). tud_mount_cb: the host configured the device;
// tud_umount_cb lives in usb_msc.cpp next to the MSC detach handling and runs
// when the host deconfigures the device. The USB controller does not sense
// VBUS, so an unplugged cable raises no unmount: the charger driver publishes
// POWER_USB_DISCONNECTED when input power is lost. tud_suspend_cb: the host
// suspended the bus or the cable was pulled; it ends the USB keep-unlocked
// mode right away. tud_mount_cb also counts the configuration synchronously,
// before the device task delivers any report of the new configuration.
extern "C" void tud_mount_cb(void) {
    runSessionEndHook();
    g_mount_generation.fetch_add(1, std::memory_order_relaxed);
    feedback_usb_data(true);
    cdc::core::EventBus::instance().publish(cdc::core::EventType::POWER_USB_CONNECTED);
}

// The host opens the serial port with DTR set and closes it with DTR clear.
extern "C" void tud_cdc_line_state_cb(uint8_t itf, bool dtr, bool rts) {
    (void)itf;
    (void)rts;
    static bool open = false;
    const bool closed = open && !dtr;
    open = dtr;
    if (closed) runSessionEndHook();
}

extern "C" void tud_suspend_cb(bool remote_wakeup_en) {
    (void)remote_wakeup_en;
    runSessionEndHook();
    cdc::core::UsbKeepUnlocked::instance().end();
    if (!cdc::core::EventBus::instance().publish(cdc::core::EventType::USB_SUSPENDED)) {
        LOG_E(TAG, "Event queue full, USB suspend lost");
    }
}
