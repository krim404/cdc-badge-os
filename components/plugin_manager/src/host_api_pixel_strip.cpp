/**
 * \file host_api_pixel_strip.cpp
 * \brief Addressable pixel strip host API (WS2811/WS2812/WS2813/SK6812).
 *
 * Thin wrapper on top of ESP-IDF `espressif/led_strip` v3.x. One strip
 * exists at a time and belongs to the plugin that initialised it: only that
 * plugin drives, reads or deinitialises it, and unloading the plugin clears
 * and frees it. The data pin is taken through the GPIO pin lock, so it must be
 * a pin the manifest grants (`gpio_pins`, or the Grove pins with `grove`) and
 * no other plugin holds. Manifest must declare `capabilities.pixel_strip`.
 *
 * Supply limit: the strip hangs on the unfused 5 V rail of the badge. Channel
 * values are scaled so that the whole strip at full white draws at most
 * STRIP_CURRENT_BUDGET_MA; a strip longer than MAX_FULL_WHITE_LEDS is dimmed.
 */

#include "plugin_manager/host_api.h"
#include "plugin_manager/Plugin.h"
#include "plugin_manager/StripProbe.h"
#include "StripFrameGate.h"
#include "cdc_hal/ISleepController.h"
#include "cdc_log.h"

#include "led_strip.h"
#include "led_strip_rmt.h"
#include "led_strip_types.h"

#include "esp_pm.h"
#include "esp_private/cache_utils.h"
#include "esp_timer.h"
#include "soc/soc_caps.h"

#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"

#include <algorithm>
#include <cstring>

extern "C" void* plg_get_active_plugin(void);
extern "C" int   plg_gpio_acquire(uint8_t pin);
extern "C" void  plg_gpio_release(uint8_t pin);

namespace {

constexpr uint16_t MAX_PIXELS = 1024;

// WS2812-class LED at full white (all three channels at 255), 5 V.
constexpr uint32_t LED_FULL_WHITE_MA        = 60;
constexpr uint32_t STRIP_CURRENT_BUDGET_MA  = 1200;
constexpr uint32_t MAX_FULL_WHITE_LEDS      = STRIP_CURRENT_BUDGET_MA / LED_FULL_WHITE_MA;

constexpr uint32_t RMT_RESOLUTION_HZ = 10 * 1000 * 1000;
constexpr size_t   BITS_PER_BYTE     = 8;
// Reset gap and end marker, which the driver appends to the pixel data.
constexpr size_t   FRAME_END_SYMBOLS = 2;
// 2 KB of internal DMA memory. Holds a whole frame of 21 RGB LEDs; a longer
// frame is refilled in halves of 256 symbols, 307 us at 1.2 us per symbol.
constexpr size_t   DMA_MAX_SYMBOLS   = 512;

// Longest frame (1024 RGBW LEDs) is about 40 ms on the wire.
constexpr TickType_t SLEEP_HOLD_WAIT = pdMS_TO_TICKS(100);

led_strip_handle_t s_handle = nullptr;
void*              s_owner  = nullptr;
uint8_t            s_gpio   = 0xFF;
uint16_t           s_count  = 0;
uint8_t            s_format = 0xFF;
cdc::plugin_manager::StripFrameGate s_gate;
#if FEATURE_AGENT_DEBUG
const cdc::plugin_manager::StripProbe* s_probe = nullptr;
#endif

SemaphoreHandle_t mutex()
{
    static SemaphoreHandle_t m = xSemaphoreCreateMutex();
    return m;
}

bool manifest_allows()
{
    auto* p = static_cast<cdc::plugin_manager::Plugin*>(plg_get_active_plugin());
    if (!p) return false;
    return p->manifest().capabilities.pixel_strip;
}

// True if the calling plugin owns the live strip.
bool caller_owns_strip()
{
    return s_handle && s_owner == plg_get_active_plugin();
}

// Channel value after the supply limit of a strip with `count` LEDs.
uint8_t limit(uint8_t value, uint16_t count)
{
    if (count <= MAX_FULL_WHITE_LEDS) return value;
    return static_cast<uint8_t>(static_cast<uint32_t>(value) * MAX_FULL_WHITE_LEDS / count);
}

// Channel order on the wire. False for an unknown format.
bool map_format(uint8_t fmt, led_color_component_format_t& out)
{
    switch (fmt) {
        case PIXEL_FORMAT_GRB:
        case PIXEL_FORMAT_RGB:  out = LED_STRIP_COLOR_COMPONENT_FMT_GRB; return true;  // set_pixel() swaps R and G
        case PIXEL_FORMAT_GRBW:
        case PIXEL_FORMAT_RGBW: out = LED_STRIP_COLOR_COMPONENT_FMT_GRBW; return true;
        default:                return false;
    }
}

// Writes one pixel with the supply limit and the channel order of s_format.
esp_err_t set_pixel(uint16_t index, uint8_t r, uint8_t g, uint8_t b)
{
    r = limit(r, s_count);
    g = limit(g, s_count);
    b = limit(b, s_count);
    s_gate.set(index, r, g, b);
    const bool rgb_order = s_format == PIXEL_FORMAT_RGB || s_format == PIXEL_FORMAT_RGBW;
    return rgb_order ? led_strip_set_pixel(s_handle, index, g, r, b)
                     : led_strip_set_pixel(s_handle, index, r, g, b);
}

// DMA buffer of a strip: the whole frame, within the limits of the driver and
// of DMA_MAX_SYMBOLS.
constexpr size_t dma_symbols(uint16_t count, bool has_white)
{
    const size_t bytes_per_pixel = has_white ? 4 : 3;
    return std::clamp<size_t>(count * bytes_per_pixel * BITS_PER_BYTE + FRAME_END_SYMBOLS,
                              SOC_RMT_MEM_WORDS_PER_CHANNEL, DMA_MAX_SYMBOLS);
}

// Runs led_strip_refresh() or led_strip_clear() with flash writes and erases
// held off: they mask the interrupt that refills the RMT buffer. The CPU and APB
// clocks stay at full speed until the frame is out; with DMA the RMT driver
// takes no frequency lock of its own. The wait for a running flash operation
// ends before the clock lock is taken.
esp_err_t send_frame(esp_err_t (*send)(led_strip_handle_t))
{
    static esp_pm_lock_handle_t clockLock = nullptr;
    if (!clockLock && esp_pm_lock_create(ESP_PM_CPU_FREQ_MAX, 0, "strip", &clockLock) != ESP_OK) return ESP_FAIL;
    spi_flash_op_lock();
#if FEATURE_AGENT_DEBUG
    const cdc::plugin_manager::StripFrame frame{ s_gate.pixels(), s_count, s_gpio,
        s_format == PIXEL_FORMAT_GRBW || s_format == PIXEL_FORMAT_RGBW };
    const esp_pm_lock_handle_t lock = s_probe ? s_probe->before(frame, clockLock) : clockLock;
#else
    const esp_pm_lock_handle_t lock = clockLock;
#endif
    if (lock) esp_pm_lock_acquire(lock);
    const esp_err_t err = send(s_handle);
    if (lock) esp_pm_lock_release(lock);
#if FEATURE_AGENT_DEBUG
    if (s_probe) s_probe->after(frame, err);
#endif
    spi_flash_op_unlock();
    return err;
}

uint32_t now_ms()
{
    return static_cast<uint32_t>(esp_timer_get_time() / 1000);
}

// Turns every pixel off. The refresh that follows is sent as well.
esp_err_t clear_strip()
{
    s_gate.clear();
    return send_frame(led_strip_clear);
}

// Sends the pixel buffer unless the strip already shows it.
esp_err_t refresh_strip()
{
    if (!s_gate.due(now_ms())) return ESP_OK;
    const esp_err_t err = send_frame(led_strip_refresh);
    if (err == ESP_OK) s_gate.sent(now_ms());
    return err;
}

int create_strip(uint8_t gpio, uint16_t count, uint8_t format)
{
    led_color_component_format_t components{};
    if (!map_format(format, components)) return HOST_ERR_INVALID_ARG;

    led_strip_config_t cfg{};
    cfg.strip_gpio_num   = gpio;
    cfg.max_leds         = count;
    cfg.color_component_format = components;
    cfg.led_model        = LED_MODEL_WS2812;
    const bool has_white = format == PIXEL_FORMAT_GRBW || format == PIXEL_FORMAT_RGBW;

    led_strip_rmt_config_t rmt{};
    rmt.clk_src        = RMT_CLK_SRC_XTAL;
    rmt.resolution_hz  = RMT_RESOLUTION_HZ;
    rmt.mem_block_symbols = dma_symbols(count, has_white);
    rmt.flags.with_dma = 1;

    led_strip_handle_t h = nullptr;
    if (led_strip_new_rmt_device(&cfg, &rmt, &h) != ESP_OK) {
        // No DMA channel or DMA memory free: RMT memory of two channels.
        rmt.mem_block_symbols = 2 * SOC_RMT_MEM_WORDS_PER_CHANNEL;
        rmt.flags.with_dma = 0;
        if (led_strip_new_rmt_device(&cfg, &rmt, &h) != ESP_OK) return HOST_ERR_GENERIC;
    }
    s_handle = h;
    s_owner  = plg_get_active_plugin();
    s_gpio   = gpio;
    s_count  = count;
    s_format = format;
    s_gate.begin(count);
    return HOST_OK;
}

void destroy_strip()
{
    if (s_handle) {
        clear_strip();
        led_strip_del(s_handle);
        s_handle = nullptr;
    }
    if (s_gpio != 0xFF) plg_gpio_release(s_gpio);
    s_owner  = nullptr;
    s_count  = 0;
    s_gpio   = 0xFF;
    s_format = 0xFF;
}

struct Lock {
    SemaphoreHandle_t m;
    bool ok;
    explicit Lock(SemaphoreHandle_t s) : m(s), ok(xSemaphoreTake(s, pdMS_TO_TICKS(100)) == pdTRUE) {}
    ~Lock() { if (ok) xSemaphoreGive(m); }
};

// Light sleep stops the RMT clock whatever power management locks are held, so
// the main task holds the strip mutex from before the sleep until after the
// wakeup and no frame is cut.
bool s_sleep_hold = false;

void hold_for_sleep(void*)
{
    s_sleep_hold = xSemaphoreTake(mutex(), SLEEP_HOLD_WAIT) == pdTRUE;
}

void release_after_sleep(void*)
{
    if (s_sleep_hold) xSemaphoreGive(mutex());
    s_sleep_hold = false;
}

}  // namespace

#if FEATURE_AGENT_DEBUG
bool cdc::plugin_manager::setStripProbe(const StripProbe* probe)
{
    Lock l(mutex());
    if (l.ok) s_probe = probe;
    return l.ok;
}
#endif

extern "C" {

int host_pixel_strip_init(uint8_t gpio_pin, uint16_t num_pixels, uint8_t format)
{
    if (!manifest_allows())            return HOST_ERR_NO_CAPABILITY;
    if (num_pixels == 0)               return HOST_ERR_INVALID_ARG;
    if (num_pixels > MAX_PIXELS)       return HOST_ERR_INVALID_ARG;

    Lock l(mutex());
    if (!l.ok) return HOST_ERR_BUSY;
    if (s_handle && !caller_owns_strip()) return HOST_ERR_BUSY;

    if (s_handle && s_gpio == gpio_pin && s_count == num_pixels && s_format == format) {
        return HOST_OK;  // idempotent re-init with identical params
    }
    destroy_strip();
    const int rc = plg_gpio_acquire(gpio_pin);
    if (rc != HOST_OK) return rc;
    s_gpio = gpio_pin;
    const int created = create_strip(gpio_pin, num_pixels, format);
    if (created != HOST_OK) destroy_strip();
    return created;
}

int host_pixel_strip_deinit(void)
{
    if (!manifest_allows()) return HOST_ERR_NO_CAPABILITY;
    Lock l(mutex());
    if (!l.ok) return HOST_ERR_BUSY;
    if (!caller_owns_strip()) return HOST_ERR_NOT_FOUND;
    destroy_strip();
    return HOST_OK;
}

int host_pixel_strip_set(uint16_t index, uint8_t r, uint8_t g, uint8_t b)
{
    if (!manifest_allows()) return HOST_ERR_NO_CAPABILITY;
    Lock l(mutex());
    if (!l.ok)                return HOST_ERR_BUSY;
    if (!caller_owns_strip()) return HOST_ERR_NOT_FOUND;
    if (index >= s_count)     return HOST_ERR_INVALID_ARG;
    return set_pixel(index, r, g, b) == ESP_OK ? HOST_OK : HOST_ERR_GENERIC;
}

int host_pixel_strip_fill(uint8_t r, uint8_t g, uint8_t b)
{
    if (!manifest_allows()) return HOST_ERR_NO_CAPABILITY;
    Lock l(mutex());
    if (!l.ok)                return HOST_ERR_BUSY;
    if (!caller_owns_strip()) return HOST_ERR_NOT_FOUND;
    for (uint16_t i = 0; i < s_count; ++i) {
        if (set_pixel(i, r, g, b) != ESP_OK) return HOST_ERR_GENERIC;
    }
    return HOST_OK;
}

int host_pixel_strip_clear(void)
{
    if (!manifest_allows()) return HOST_ERR_NO_CAPABILITY;
    Lock l(mutex());
    if (!l.ok)                return HOST_ERR_BUSY;
    if (!caller_owns_strip()) return HOST_ERR_NOT_FOUND;
    return clear_strip() == ESP_OK ? HOST_OK : HOST_ERR_GENERIC;
}

int host_pixel_strip_refresh(void)
{
    if (!manifest_allows()) return HOST_ERR_NO_CAPABILITY;
    Lock l(mutex());
    if (!l.ok)                return HOST_ERR_BUSY;
    if (!caller_owns_strip()) return HOST_ERR_NOT_FOUND;
    return refresh_strip() == ESP_OK ? HOST_OK : HOST_ERR_GENERIC;
}

uint16_t host_pixel_strip_length(void)
{
    if (!manifest_allows()) return 0;
    Lock l(mutex());
    if (!l.ok || !caller_owns_strip()) return 0;
    return s_count;
}

bool host_pixel_strip_ready(void)
{
    if (!manifest_allows()) return false;
    Lock l(mutex());
    return l.ok && caller_owns_strip();
}

/// Registers the sleep callbacks that keep frames out of light sleep.
void plg_pixel_strip_init(void)
{
    constexpr uint8_t PRIORITY = 100;
    auto* sleep = cdc::hal::getSleepControllerInstance();
    if (!sleep->registerPreSleepCallback({"strip", hold_for_sleep, nullptr, PRIORITY}) ||
        !sleep->registerWakeupCallback({"strip", release_after_sleep, nullptr, PRIORITY})) {
        LOG_E("plg_strip", "sleep callbacks not registered");
    }
}

/// Clear and free the strip of a plugin that is being unloaded.
void plg_pixel_strip_on_unload(void* plugin)
{
    Lock l(mutex());
    if (s_handle && s_owner == plugin) destroy_strip();
}

}  // extern "C"
