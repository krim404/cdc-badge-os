/**
 * E-Paper Display HAL Implementation
 * Wraps CalEPD library for Gdey029T94 (296x128 B/W)
 *
 * Every object is created lazily on first use; no global constructor
 * touches the panel or the SPI bus.
 */

#include "cdc_hal/IDisplay.h"
#include "cdc_hal/GfxClip.h"
#include "cdc_hal/hw_config.h"
#include "cdc_core/DebugProbe.h"
#include "cdc_core/Raii.h"
#include "cdc_core/EventBus.h"
#include "cdc_core/feature_flags.h"
#include "cdc_log.h"
#include "driver/gpio.h"
#include "driver/ledc.h"
#include "esp_private/esp_sleep_internal.h"
#include "nvs_flash.h"
#include "nvs.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/semphr.h"
#include <goodisplay/gdey029T94.h>
#include <Fonts/FreeMonoBold12pt7b.h>
#include <Fonts/FreeMonoBold9pt7b.h>
#include <atomic>
#include <cstring>
#include <cstdarg>
#include "esp_attr.h"
#if FEATURE_AGENT_DEBUG
#include "esp_timer.h"
#endif

static const char* TAG = "EpaperDisplay";

/** \brief Splash-screen text defaults. */
static constexpr const char* SPLASH_TITLE = "CDC Badge";
static constexpr const char* SPLASH_VERSION = "v" APP_VERSION;

namespace cdc::hal {

/** \brief LEDC backlight PWM configuration constants. */
static constexpr ledc_timer_t LEDC_TIMER = EPD_LED_LEDC_TIMER;
static constexpr ledc_mode_t LEDC_MODE = LEDC_LOW_SPEED_MODE;
static constexpr ledc_channel_t LEDC_CHANNEL = EPD_LED_LEDC_CHANNEL;
static constexpr ledc_timer_bit_t LEDC_DUTY_RES = LEDC_TIMER_10_BIT;
static constexpr uint32_t LEDC_FREQUENCY = 10000;

/** \brief NVS namespace and keys for display settings. */
static constexpr const char* NVS_NAMESPACE = "display";
static constexpr const char* NVS_KEY_BACKLIGHT = "backlight";

/** \brief Display timing and geometry constants. */
static constexpr uint16_t WIDTH = 296;
static constexpr uint16_t HEIGHT = 128;
static constexpr uint16_t BACKLIGHT_DEFAULT = 512;
static constexpr uint16_t BACKLIGHT_MAX = 1023;

/**
 * \brief Lazily initialized display objects to avoid global constructors.
 *        The panel driver clips its line and fill primitives to the panel.
 */
static EpdSpi* s_epd_spi = nullptr;
static Gdey029T94* s_epd_display = nullptr;

/** \brief Mutable display state cache. */
static bool s_initialized = false;
static uint16_t s_backlightLevel = BACKLIGHT_DEFAULT;
static bool s_backlightOn = true;
// True once the backlight LEDC timer and channel are configured.
static bool s_backlightReady = false;

// Serialises writes to the backlight state (s_backlightOn / s_backlightLevel)
// and the LEDC duty across the UI, fido2 and ctaphid tasks.
static SemaphoreHandle_t s_backlightMutex = nullptr;

/** \brief Render-task runtime state. */
static SemaphoreHandle_t s_renderMutex = nullptr;
static TaskHandle_t s_renderTask = nullptr;
static volatile bool s_renderPending = false;
static volatile RefreshMode s_renderMode = RefreshMode::PARTIAL;
// Refresh requests so far and the highest request whose refresh completed
// (IDisplay::refreshesRequested()).
static std::atomic<uint32_t> s_refreshesRequested{0};
static std::atomic<uint32_t> s_refreshesCompleted{0};

// Newest frame handed over by flush() or flushSync(), guarded by s_renderMutex.
// A refresh sends a copy of it, so drawing the next frame never changes the
// frame under transfer.
EXT_RAM_BSS_ATTR static uint8_t s_stagedFrame[GDEY029T94_BUFFER_SIZE];

/** \brief Hands the drawn frame over to the next refresh. Caller must hold s_renderMutex. */
static void stageFrame() {
    memcpy(s_stagedFrame, s_epd_display->drawBuffer(), sizeof(s_stagedFrame));
}

/** \brief Raises s_refreshesCompleted to \p request; it never moves back. */
static void markRefreshCompleted(uint32_t request) {
    uint32_t current = s_refreshesCompleted.load();
    while (static_cast<int32_t>(request - current) > 0 &&
           !s_refreshesCompleted.compare_exchange_weak(current, request)) {
    }
}

// Serialises the actual SSD1680 SPI transfer. The render task and any
// synchronous flushSync() caller (e.g. a plugin host edit running on the
// plg_tick task) may both drive the panel; the driver is not reentrant.
static SemaphoreHandle_t s_panelMutex = nullptr;

// The SSD1680 accumulates ghosting across consecutive partial updates and
// eventually stops applying new partials cleanly. Refreshes escalate in two
// stages to bound ghosting with minimal visible flashing: after
// FEATURE_EPD_MAX_PARTIALS_BEFORE_FAST partials the next refresh is promoted
// to FAST (single flash), and after FEATURE_EPD_MAX_FASTS_BEFORE_FULL fast
// refreshes the next one is promoted to FULL (multi-flash OTP waveform).
// Both counters are guarded by s_panelMutex.
static_assert(FEATURE_EPD_MAX_PARTIALS_BEFORE_FAST > 0, "partial threshold must be positive");
static_assert(FEATURE_EPD_MAX_FASTS_BEFORE_FULL > 0, "fast threshold must be positive");
static uint16_t s_partialsSinceFast = 0;
static uint16_t s_fastsSinceFull = 0;
static constexpr uint16_t kMaxPartialsBeforeFast = FEATURE_EPD_MAX_PARTIALS_BEFORE_FAST;
static constexpr uint16_t kMaxFastsBeforeFull = FEATURE_EPD_MAX_FASTS_BEFORE_FULL;

// PARTIAL and FAST refreshes driven since the last FULL; settleRefresh()
// compares it with FEATURE_EPD_SETTLE_AFTER_REFRESHES. Written under
// s_panelMutex, read without it. The escalation chain promotes to FULL before
// it can overflow.
static_assert(FEATURE_EPD_SETTLE_AFTER_REFRESHES > 0, "settle threshold must be positive");
static_assert((FEATURE_EPD_MAX_PARTIALS_BEFORE_FAST + 1) * (FEATURE_EPD_MAX_FASTS_BEFORE_FULL + 1) < UINT16_MAX,
              "refreshes between two FULL refreshes must fit s_refreshesSinceFull");
static std::atomic<uint16_t> s_refreshesSinceFull{0};
static constexpr uint16_t kSettleAfterRefreshes = FEATURE_EPD_SETTLE_AFTER_REFRESHES;

// A panel that leaves BUSY high for kMaxBusyTimeoutRefreshes refreshes in a
// row counts as failed and the service reports ServiceState::ERROR. While it
// is failed, every refresh resolves to FULL and at most one probe refresh per
// kFailedProbeIntervalMs drives the panel; the render task retries the
// current frame after that interval without a new request. A probe without a
// BUSY timeout clears the failed state. s_busyTimeoutRefreshes and
// s_lastProbeTick are guarded by s_panelMutex.
static constexpr uint8_t kMaxBusyTimeoutRefreshes = 3;
static constexpr uint32_t kFailedProbeIntervalMs = 30000;
static constexpr TickType_t kFailedProbeInterval = pdMS_TO_TICKS(kFailedProbeIntervalMs);
static uint8_t s_busyTimeoutRefreshes = 0;
static TickType_t s_lastProbeTick = 0;
static std::atomic<bool> s_panelFailed{false};

// Decide the effective refresh mode, escalating PARTIAL -> FAST -> FULL to
// clear ghosting. Caller must hold s_panelMutex.
static RefreshMode escalateRefresh(RefreshMode mode) {
    if (s_panelFailed) {
        s_partialsSinceFast = 0;
        s_fastsSinceFull = 0;
        return RefreshMode::FULL;
    }
    // Light partials (e.g. the lock-screen clock) never promote and do not
    // advance the ghost counters; they stay partial until a FAST/FULL clears them.
    if (mode == RefreshMode::PARTIAL_LIGHT) {
        return mode;
    }
    if (mode == RefreshMode::PARTIAL) {
        if (s_partialsSinceFast < kMaxPartialsBeforeFast) {
            ++s_partialsSinceFast;
            return mode;
        }
        mode = RefreshMode::FAST; // falls through to the FAST accounting below
    }
    if (mode == RefreshMode::FAST) {
        s_partialsSinceFast = 0;
        if (s_fastsSinceFull < kMaxFastsBeforeFull) {
            // A FAST refresh does not fully DC-balance the film, so it does
            // not reset the full-refresh counter.
            ++s_fastsSinceFull;
#if FEATURE_EPD_FAST_REFRESH
            return mode;
#else
            return RefreshMode::FULL; // hardware fast waveform disabled
#endif
        }
        mode = RefreshMode::FULL;
    }
    s_partialsSinceFast = 0;
    s_fastsSinceFull = 0;
    return RefreshMode::FULL;
}

#if FEATURE_AGENT_DEBUG
// Agent refresh trace: ring of the newest resolved refreshes plus per-mode
// totals, guarded by s_dbgTraceMux.
static portMUX_TYPE s_dbgTraceMux = portMUX_INITIALIZER_UNLOCKED;
static RefreshTraceEntry s_dbgTrace[kRefreshTraceMax];
static uint32_t s_dbgTraceNext = 0;
static uint32_t s_dbgTracePerMode[4] = {};

static void dbgTraceRefresh(RefreshMode requested, RefreshMode resolved, uint16_t sinceFull) {
    const RefreshTraceEntry entry{static_cast<uint32_t>(esp_timer_get_time() / 1000), requested, resolved,
                                  sinceFull};
    portENTER_CRITICAL(&s_dbgTraceMux);
    s_dbgTrace[s_dbgTraceNext % kRefreshTraceMax] = entry;
    ++s_dbgTraceNext;
    ++s_dbgTracePerMode[static_cast<size_t>(resolved)];
    portEXIT_CRITICAL(&s_dbgTraceMux);
}
#endif

// Escalate the requested mode and count the result toward
// s_refreshesSinceFull. Caller must hold s_panelMutex.
static RefreshMode resolveRefresh(RefreshMode mode) {
    const RefreshMode resolved = escalateRefresh(mode);
#if FEATURE_AGENT_DEBUG
    dbgTraceRefresh(mode, resolved, s_refreshesSinceFull);
#endif
    if (resolved == RefreshMode::FULL) {
        s_refreshesSinceFull = 0;
    } else if (resolved != RefreshMode::PARTIAL_LIGHT) {
        ++s_refreshesSinceFull;
    }
    return resolved;
}

// Coalescing rank for queued async refreshes: when several flush() calls
// collapse into one render, the stronger mode wins.
// FULL > FAST > PARTIAL > PARTIAL_LIGHT.
static int refreshStrength(RefreshMode mode) {
    switch (mode) {
        case RefreshMode::FULL:          return 3;
        case RefreshMode::FAST:          return 2;
        case RefreshMode::PARTIAL:       return 1;
        case RefreshMode::PARTIAL_LIGHT: return 0;
    }
    return 1;
}

#if FEATURE_AGENT_DEBUG
// Copy of the last frame sent to the panel (physical layout), guarded by
// s_dbgFrameMutex.
EXT_RAM_BSS_ATTR static uint8_t s_dbgFrame[GDEY029T94_BUFFER_SIZE];
static SemaphoreHandle_t s_dbgFrameMutex = nullptr;
static std::atomic<uint32_t> s_dbgFrameSeq{0};
static std::atomic<uint32_t> s_dbgLastDoneMs{0};
static std::atomic<uint32_t> s_dbgRefreshActive{0};

/** \brief Marks one panel refresh as active from request pickup to completion. */
class DbgRefreshScope {
public:
    DbgRefreshScope() { ++s_dbgRefreshActive; }
    ~DbgRefreshScope() {
        ++s_dbgFrameSeq;
        s_dbgLastDoneMs = static_cast<uint32_t>(esp_timer_get_time() / 1000);
        --s_dbgRefreshActive;
    }
    DbgRefreshScope(const DbgRefreshScope&) = delete;
    DbgRefreshScope& operator=(const DbgRefreshScope&) = delete;
};
#endif

// Count a refresh in which a BUSY wait timed out and mark the panel failed
// after kMaxBusyTimeoutRefreshes in a row. Caller must hold s_panelMutex.
static void trackBusyTimeout() {
    if (!s_epd_display->takeBusyTimeout()) {
        s_busyTimeoutRefreshes = 0;
        if (s_panelFailed) {
            s_panelFailed = false;
            LOG_I(TAG, "Panel answers BUSY again, refreshes resumed");
        }
        return;
    }
    s_epd_display->forgetPanelImage();
    if (s_panelFailed) return;
    if (++s_busyTimeoutRefreshes < kMaxBusyTimeoutRefreshes) {
        LOG_W(TAG, "Panel BUSY timeout (%u/%u)", s_busyTimeoutRefreshes, kMaxBusyTimeoutRefreshes);
        return;
    }
    s_panelFailed = true;
    s_lastProbeTick = xTaskGetTickCount();
    LOG_E(TAG, "Panel does not answer BUSY, probing every %u ms",
          static_cast<unsigned>(kFailedProbeIntervalMs));
}

// Drive the panel with the already-resolved refresh mode. Caller must hold
// s_panelMutex.
static void driveRefresh(RefreshMode resolved) {
    if (s_panelFailed) {
        const TickType_t now = xTaskGetTickCount();
        if (now - s_lastProbeTick < kFailedProbeInterval) return;
        s_lastProbeTick = now;
    }
    {
        cdc::core::MutexGuard guard(s_renderMutex);
        s_epd_display->loadFrame(s_stagedFrame);
    }
#if FEATURE_AGENT_DEBUG
    {
        cdc::core::MutexGuard guard(s_dbgFrameMutex);
        memcpy(s_dbgFrame, s_epd_display->monoBuffer(), sizeof(s_dbgFrame));
    }
#endif
    // A partial refresh drives only the pixels that differ from the image
    // the driver last sent with updateWindow(); FULL and FAST send the frame
    // another way, so the next partial drives every pixel once.
    switch (resolved) {
        case RefreshMode::FULL: {
            CDC_DBG_SPAN("epd_full");
            s_epd_display->update();
            s_epd_display->forgetPanelImage();
            break;
        }
        case RefreshMode::FAST: {
            CDC_DBG_SPAN("epd_fast");
            s_epd_display->updateFast();
            s_epd_display->forgetPanelImage();
            break;
        }
        default: {
            CDC_DBG_SPAN("epd_partial");
            // updateWindow takes physical coordinates (128 x 296). HAL
            // WIDTH/HEIGHT are logical post-rotation values; swap them and
            // pass using_rotation=false.
            s_epd_display->updateWindow(0, 0, HEIGHT, WIDTH, false);
            break;
        }
    }
    trackBusyTimeout();
}

/**
 * \brief Applies backlight PWM duty level.
 * \param level Duty value in LEDC resolution units.
 */
static std::atomic<uint16_t> s_appliedDuty{0};

// True while a duty above 0 keeps the backlight lit in light sleep.
static std::atomic<bool> s_litInSleep{false};

/**
 * \brief Keeps the PWM running in light sleep while the backlight is lit:
 *        the XTAL that clocks the LEDC timer stays powered and the pin keeps
 *        its LEDC function. While it is dark, the XTAL powers down in light
 *        sleep and the pin is isolated; the pull-down on the gate keeps the
 *        light off.
 * \param lit Applied duty above 0.
 */
static void keepBacklightInSleep(bool lit) {
    if (s_litInSleep.exchange(lit) == lit) return;
    esp_err_t err = esp_sleep_sub_mode_config(ESP_SLEEP_DIG_USE_XTAL_MODE, lit);
    if (err == ESP_OK) err = lit ? gpio_sleep_sel_dis(EPD_LED_PIN) : gpio_sleep_sel_en(EPD_LED_PIN);
    if (err != ESP_OK) LOG_W(TAG, "Backlight sleep setup failed: %s", esp_err_to_name(err));
}

static void applyBacklight(uint16_t level) {
    if (!s_backlightReady) return;
    esp_err_t err = ledc_set_duty(LEDC_MODE, LEDC_CHANNEL, level);
    if (err == ESP_OK) err = ledc_update_duty(LEDC_MODE, LEDC_CHANNEL);
    if (err == ESP_OK) {
        s_appliedDuty.store(level);
        keepBacklightInSleep(level > 0);
    }
    if (err != ESP_OK) LOG_W(TAG, "Backlight duty failed: %s", esp_err_to_name(err));
}

/**
 * \brief Loads persisted backlight level from NVS.
 */
static void loadBacklight() {
    nvs_handle_t nvs;
    if (nvs_open(NVS_NAMESPACE, NVS_READONLY, &nvs) == ESP_OK) {
        uint16_t saved = BACKLIGHT_DEFAULT;
        if (nvs_get_u16(nvs, NVS_KEY_BACKLIGHT, &saved) == ESP_OK) {
            s_backlightLevel = (saved > BACKLIGHT_MAX) ? BACKLIGHT_MAX : saved;
        }
        nvs_close(nvs);
    }
}

/**
 * \brief Persists backlight level to NVS.
 * \param level Backlight level to store.
 */
static void persistBacklight(uint16_t level) {
    nvs_handle_t nvs;
    if (nvs_open(NVS_NAMESPACE, NVS_READWRITE, &nvs) == ESP_OK) {
        nvs_set_u16(nvs, NVS_KEY_BACKLIGHT, level);
        nvs_commit(nvs);
        nvs_close(nvs);
        LOG_D(TAG, "Backlight saved to NVS: %u", level);
    }
}

/**
 * \brief Render worker task processing async flush requests.
 * \param arg Task parameter (unused).
 */
static void renderTask(void* arg) {
    while (true) {
        ulTaskNotifyTake(pdTRUE, s_panelFailed ? kFailedProbeInterval : portMAX_DELAY);
#if FEATURE_AGENT_DEBUG
        DbgRefreshScope dbgScope;
#endif

        RefreshMode mode;
        uint32_t covered;
        {
            cdc::core::MutexGuard guard(s_renderMutex);
            mode = s_renderMode;
            s_renderPending = false;
            covered = s_refreshesRequested.load();
        }

        if (s_epd_display) {
            cdc::core::MutexGuard guard(s_panelMutex);
            const RefreshMode resolved = resolveRefresh(mode);
            // A FAST/FULL waveform leaves the panel unreadable for its whole
            // duration; bracket it with a DISPLAY_REFRESH begin/end so plugins
            // can pause. PARTIAL refreshes are transparent and stay silent.
            const bool heavy =
                (resolved == RefreshMode::FULL || resolved == RefreshMode::FAST);
            if (heavy) {
                cdc::core::EventBus::instance().publish(
                    cdc::core::EventType::DISPLAY_REFRESH, 1);
            }
            driveRefresh(resolved);
            if (heavy) {
                cdc::core::EventBus::instance().publish(
                    cdc::core::EventType::DISPLAY_REFRESH, 0);
            }
        }
        markRefreshCompleted(covered);
    }
}

/**
 * Simple display wrapper using static functions
 */
class EpaperDisplay : public IDisplay {
public:
    bool init() override;
    bool start() override;
    void stop() override;
    core::ServiceState getState() const override {
        return s_panelFailed ? core::ServiceState::ERROR : state_;
    }
    const char* getName() const override { return "display"; }

    void clear() override;
    void flush(RefreshMode mode) override;
    void flushSync(RefreshMode mode) override;
    bool isBusy() const override { return s_renderPending; }
    uint32_t refreshesRequested() const override { return s_refreshesRequested.load(); }
    uint32_t refreshesCompleted() const override { return s_refreshesCompleted.load(); }
    RefreshMode settleRefresh() const override {
        return s_refreshesSinceFull >= kSettleAfterRefreshes ? RefreshMode::FULL : RefreshMode::PARTIAL;
    }
    uint16_t getWidth() const override { return WIDTH; }
    uint16_t getHeight() const override { return HEIGHT; }
    void setBacklight(uint16_t level) override;
    void saveBacklight() override;
    uint16_t getBacklight() const override { return s_backlightLevel; }
    bool isBacklightOn() const override { return s_backlightOn && s_backlightLevel > 0; }
    void backlightOn() override;
    void backlightOff() override;
    void* getNativeHandle() override { return s_epd_display; }
    void showSplash(const char* subtitle = nullptr) override;

    // GFX Drawing Methods
    void drawPixel(int16_t x, int16_t y, uint16_t color) override;
    void drawLine(int16_t x0, int16_t y0, int16_t x1, int16_t y1, uint16_t color) override;
    void drawRect(int16_t x, int16_t y, int16_t w, int16_t h, uint16_t color) override;
    void fillRect(int16_t x, int16_t y, int16_t w, int16_t h, uint16_t color) override;
    void setCursor(int16_t x, int16_t y) override;
    void setTextColor(uint16_t color) override;
    void setTextSize(uint8_t size) override;
    void setFont(const void* font) override;
    void print(const char* text) override;
    void printf(const char* fmt, ...) override;
#if FEATURE_AGENT_DEBUG
    bool debugCopyFrame(uint8_t* dst, size_t len, uint32_t timeoutMs, uint32_t* seq) const override;
    DisplayDebugInfo debugInfo() const override;
    bool debugRefreshTrace(RefreshTraceSnapshot& out) const override;
    const char* debugPanelHolder() const override;
#endif

private:
    core::ServiceState state_ = core::ServiceState::UNINITIALIZED;
};

/**
 * \brief Initializes display hardware, backlight, and render task.
 * \return `true` on successful initialization.
 */
bool EpaperDisplay::init() {
    if (s_initialized) {
        return true;
    }

    LOG_I(TAG, "Initializing E-Paper display...");

    // Load backlight from NVS
    loadBacklight();

    // Configure backlight PWM
    ledc_timer_config_t ledcTimer = {
        .speed_mode = LEDC_MODE,
        .duty_resolution = LEDC_DUTY_RES,
        .timer_num = LEDC_TIMER,
        .freq_hz = LEDC_FREQUENCY,
        .clk_cfg = LEDC_USE_XTAL_CLK,
        .deconfigure = false
    };
    esp_err_t err = ledc_timer_config(&ledcTimer);

    ledc_channel_config_t ledcChannel = {
        .gpio_num = EPD_LED_PIN,
        .speed_mode = LEDC_MODE,
        .channel = LEDC_CHANNEL,
        .intr_type = LEDC_INTR_DISABLE,
        .timer_sel = LEDC_TIMER,
        .duty = 0,
        .hpoint = 0,
        .sleep_mode = LEDC_SLEEP_MODE_NO_ALIVE_NO_PD,
        .flags = {.output_invert = 0}
    };
    if (err == ESP_OK) err = ledc_channel_config(&ledcChannel);
    s_backlightReady = (err == ESP_OK);
    if (s_backlightReady) {
        LOG_I(TAG, "Backlight configured");
    } else {
        LOG_E(TAG, "Backlight PWM setup failed: %s", esp_err_to_name(err));
    }

    // LAZY create display objects
    if (!s_epd_spi) {
        s_epd_spi = new EpdSpi();
    }
    if (!s_epd_display) {
        s_epd_display = new gfx::ClippedGfx<Gdey029T94>(
            GDEY029T94_WIDTH, GDEY029T94_HEIGHT, *s_epd_spi);
    }

    // Initialize display
    s_epd_display->init(false);
    s_epd_display->setRotation(1);
    s_epd_display->setMonoMode(true);
    s_epd_display->cp437(true);
    s_epd_display->fillScreen(EPD_WHITE);

    LOG_I(TAG, "Display hardware initialized");

    // Create render task
    s_renderMutex = xSemaphoreCreateMutex();
    s_panelMutex = xSemaphoreCreateMutex();
    s_backlightMutex = xSemaphoreCreateMutex();
#if FEATURE_AGENT_DEBUG
    s_dbgFrameMutex = xSemaphoreCreateMutex();
#endif
    if (!s_renderMutex || !s_panelMutex || !s_backlightMutex) {
        LOG_E(TAG, "Failed to create render mutex");
        state_ = core::ServiceState::ERROR;
        return false;
    }

    BaseType_t ret = xTaskCreate(renderTask, "epd_render", 4096, nullptr, 5, &s_renderTask);
    if (ret != pdPASS) {
        LOG_E(TAG, "Failed to create render task");
        state_ = core::ServiceState::ERROR;
        return false;
    }

    s_initialized = true;
    state_ = core::ServiceState::INITIALIZED;
    LOG_I(TAG, "Display initialized (%ux%u), backlight=%u", WIDTH, HEIGHT, s_backlightLevel);
    return true;
}

/**
 * \brief Starts display service; the backlight lights once the boot splash
 *        is on the panel.
 * \return `true` if display is started after the call.
 */
bool EpaperDisplay::start() {
    if (state_ == core::ServiceState::INITIALIZED) {
        state_ = core::ServiceState::STARTED;
        s_backlightOn = true;
        return true;
    }
    return state_ == core::ServiceState::STARTED;
}

/**
 * \brief Stops display service and disables backlight.
 */
void EpaperDisplay::stop() {
    if (state_ == core::ServiceState::STARTED) {
        s_backlightOn = false;
        applyBacklight(0);
        state_ = core::ServiceState::STOPPED;
    }
}

/**
 * \brief Clears framebuffer to white.
 */
void EpaperDisplay::clear() {
    if (s_epd_display) {
        s_epd_display->fillScreen(EPD_WHITE);
    }
}

/**
 * \brief Requests asynchronous display refresh.
 * \param mode Refresh mode.
 */
void EpaperDisplay::flush(RefreshMode mode) {
    // If no render task, fall back to sync
    if (!s_renderTask) {
        flushSync(mode);
        return;
    }

    {
        cdc::core::MutexGuard guard(s_renderMutex);
        stageFrame();
        s_refreshesRequested.fetch_add(1);
        if (s_renderPending) {
            // Coalesce with the already-queued refresh: keep the stronger mode.
            if (refreshStrength(mode) > refreshStrength(s_renderMode)) s_renderMode = mode;
        } else {
            s_renderPending = true;
            s_renderMode = mode;
        }
    }

    xTaskNotifyGive(s_renderTask);
}

/**
 * \brief Performs synchronous display refresh.
 * \param mode Refresh mode.
 */
void EpaperDisplay::flushSync(RefreshMode mode) {
    if (!s_epd_display) return;
#if FEATURE_AGENT_DEBUG
    DbgRefreshScope dbgScope;
#endif
    {
        cdc::core::MutexGuard stageGuard(s_renderMutex);
        stageFrame();
    }
    cdc::core::MutexGuard guard(s_panelMutex);
    const uint32_t request = s_refreshesRequested.fetch_add(1) + 1;
    driveRefresh(resolveRefresh(mode));
    markRefreshCompleted(request);
}

#if FEATURE_AGENT_DEBUG
/**
 * \brief Copies the last frame sent to the panel (physical layout).
 * \param dst Destination buffer.
 * \param len Size of dst; must equal the panel buffer size.
 * \param timeoutMs Maximum wait for the frame lock.
 * \param seq Output: number of completed refreshes at copy time.
 * \return false on size mismatch or lock timeout.
 */
bool EpaperDisplay::debugCopyFrame(uint8_t* dst, size_t len, uint32_t timeoutMs, uint32_t* seq) const {
    if (!dst || !seq || len != sizeof(s_dbgFrame)) return false;
    auto guard = cdc::core::MutexGuard::tryLock(s_dbgFrameMutex, pdMS_TO_TICKS(timeoutMs));
    if (!guard.locked()) return false;
    memcpy(dst, s_dbgFrame, len);
    *seq = s_dbgFrameSeq;
    return true;
}

/**
 * \brief Returns the current refresh state.
 * \return Frame counter, completion time and busy flags.
 */
DisplayDebugInfo EpaperDisplay::debugInfo() const {
    return {s_dbgFrameSeq, s_dbgLastDoneMs, s_dbgRefreshActive != 0, s_renderPending};
}

/**
 * \brief Copies the refresh counters and trace, oldest entry first.
 * \param out Destination snapshot.
 * \return Always true.
 */
bool EpaperDisplay::debugRefreshTrace(RefreshTraceSnapshot& out) const {
    out.sinceFull = s_refreshesSinceFull;
    out.settleAfter = kSettleAfterRefreshes;
    portENTER_CRITICAL(&s_dbgTraceMux);
    memcpy(out.perMode, s_dbgTracePerMode, sizeof(out.perMode));
    out.count = s_dbgTraceNext < kRefreshTraceMax ? s_dbgTraceNext : kRefreshTraceMax;
    const uint32_t first = s_dbgTraceNext - out.count;
    for (size_t i = 0; i < out.count; i++) {
        out.entries[i] = s_dbgTrace[(first + i) % kRefreshTraceMax];
    }
    portEXIT_CRITICAL(&s_dbgTraceMux);
    return true;
}

/**
 * \brief Returns the task holding the panel lock.
 * \return Task name, or nullptr while the panel is free.
 */
const char* EpaperDisplay::debugPanelHolder() const {
    return cdc::core::debugMutexHolderName(s_panelMutex);
}
#endif

/**
 * \brief Sets current backlight level and applies immediately.
 * \param level New backlight level.
 */
void EpaperDisplay::setBacklight(uint16_t level) {
    if (level > BACKLIGHT_MAX) level = BACKLIGHT_MAX;
    cdc::core::MutexGuard guard(s_backlightMutex);
    s_backlightLevel = level;
    // Always apply immediately for live preview (e.g., brightness slider)
    // Also turn on backlight if level > 0
    if (level > 0) {
        s_backlightOn = true;
    }
    applyBacklight(level);
}

/**
 * \brief Persists current backlight level.
 */
void EpaperDisplay::saveBacklight() {
    persistBacklight(s_backlightLevel);
}

/**
 * \brief Enables backlight using current configured level.
 */
void EpaperDisplay::backlightOn() {
    cdc::core::MutexGuard guard(s_backlightMutex);
    s_backlightOn = true;
    applyBacklight(s_backlightLevel);
    LOG_I(TAG, "Backlight ON (level=%u)", s_backlightLevel);
}

/**
 * \brief Disables backlight output.
 */
void EpaperDisplay::backlightOff() {
    cdc::core::MutexGuard guard(s_backlightMutex);
    s_backlightOn = false;
    applyBacklight(0);
    LOG_I(TAG, "Backlight OFF");
}

/**
 * \brief Renders and displays boot splash screen.
 * \param subtitle Optional subtitle override.
 */
void EpaperDisplay::showSplash(const char* subtitle) {
    if (!s_epd_display) return;

    LOG_I(TAG, "Showing splash screen");

    s_epd_display->fillScreen(EPD_BLACK);
    s_epd_display->setTextColor(EPD_WHITE);

    // App name - large, centered
    s_epd_display->setFont(&FreeMonoBold12pt7b);
    int16_t x1, y1;
    uint16_t w, h;
    s_epd_display->getTextBounds(SPLASH_TITLE, 0, 0, &x1, &y1, &w, &h);
    int name_x = (s_epd_display->width() - w) / 2;
    s_epd_display->setCursor(name_x, 55);
    s_epd_display->print(SPLASH_TITLE);

    // Subtitle or version - smaller, centered below name
    const char* sub = subtitle ? subtitle : SPLASH_VERSION;
    s_epd_display->setFont(&FreeMonoBold9pt7b);
    s_epd_display->getTextBounds(sub, 0, 0, &x1, &y1, &w, &h);
    int ver_x = (s_epd_display->width() - w) / 2;
    s_epd_display->setCursor(ver_x, 80);
    s_epd_display->print(sub);

    // Small text at bottom - built-in font (6x8)
    s_epd_display->setFont(nullptr);
    s_epd_display->setTextSize(1);

    // Build date
    char build_str[20];
    snprintf(build_str, sizeof(build_str), "%.3s%2.2s %.5s", __DATE__, __DATE__ + 4, __TIME__);
    s_epd_display->setCursor(2, 120);
    s_epd_display->print(build_str);

    // Right: tagline
    const char* status_text = "Open Hardware Security";
    int status_x = s_epd_display->width() - (strlen(status_text) * 6) - 2;
    s_epd_display->setCursor(status_x, 120);
    s_epd_display->print(status_text);

    // Full refresh (blocking); the backlight stays dark until the panel
    // holds the splash.
    flushSync(RefreshMode::FULL);
    if (s_backlightOn) applyBacklight(s_backlightLevel);
    LOG_I(TAG, "Splash screen displayed");
}

/** \brief Adafruit-GFX method implementations. */

/**
 * \brief Draws a single pixel on framebuffer.
 * \param x X coordinate.
 * \param y Y coordinate.
 * \param color Pixel color.
 */
void EpaperDisplay::drawPixel(int16_t x, int16_t y, uint16_t color) {
    if (s_epd_display) s_epd_display->drawPixel(x, y, color);
}

/**
 * \brief Draws a line on framebuffer.
 * \param x0 Start x.
 * \param y0 Start y.
 * \param x1 End x.
 * \param y1 End y.
 * \param color Line color.
 */
void EpaperDisplay::drawLine(int16_t x0, int16_t y0, int16_t x1, int16_t y1, uint16_t color) {
    if (s_epd_display) s_epd_display->drawLine(x0, y0, x1, y1, color);
}

/**
 * \brief Draws rectangle outline on framebuffer.
 * \param x Left coordinate.
 * \param y Top coordinate.
 * \param w Width.
 * \param h Height.
 * \param color Outline color.
 */
void EpaperDisplay::drawRect(int16_t x, int16_t y, int16_t w, int16_t h, uint16_t color) {
    if (s_epd_display) s_epd_display->drawRect(x, y, w, h, color);
}

/**
 * \brief Draws filled rectangle on framebuffer.
 * \param x Left coordinate.
 * \param y Top coordinate.
 * \param w Width.
 * \param h Height.
 * \param color Fill color.
 */
void EpaperDisplay::fillRect(int16_t x, int16_t y, int16_t w, int16_t h, uint16_t color) {
    if (s_epd_display) s_epd_display->fillRect(x, y, w, h, color);
}

/**
 * \brief Sets text cursor position.
 * \param x Cursor x.
 * \param y Cursor y.
 */
void EpaperDisplay::setCursor(int16_t x, int16_t y) {
    if (s_epd_display) s_epd_display->setCursor(x, y);
}

/**
 * \brief Sets active text color.
 * \param color Text color.
 */
void EpaperDisplay::setTextColor(uint16_t color) {
    if (s_epd_display) s_epd_display->setTextColor(color);
}

/**
 * \brief Sets active text scale.
 * \param size Text size factor.
 */
void EpaperDisplay::setTextSize(uint8_t size) {
    if (s_epd_display) s_epd_display->setTextSize(size);
}

/**
 * \brief Sets active font pointer.
 * \param font Font pointer cast-compatible with `GFXfont`.
 */
void EpaperDisplay::setFont(const void* font) {
    if (s_epd_display) s_epd_display->setFont(static_cast<const GFXfont*>(font));
}

/**
 * \brief Prints text at current cursor position.
 * \param text Null-terminated string.
 */
void EpaperDisplay::print(const char* text) {
    if (s_epd_display && text) s_epd_display->print(text);
}

/**
 * \brief Formatted print helper for display text output.
 * \param fmt Printf-style format string.
 */
void EpaperDisplay::printf(const char* fmt, ...) {
    if (!s_epd_display || !fmt) return;
    char buf[128];
    va_list args;
    va_start(args, fmt);
    vsnprintf(buf, sizeof(buf), fmt, args);
    va_end(args);
    s_epd_display->print(buf);
}

/** \brief Lazily created singleton display instance. */
static EpaperDisplay* s_display = nullptr;

/**
 * \brief Returns lazily created singleton display instance.
 * \return Pointer to global display service.
 */
IDisplay* getDisplayInstance() {
    if (!s_display) {
        s_display = new EpaperDisplay();
    }
    return s_display;
}

// Wink sequence state, guarded by s_backlightMutex. Each timer tick ends one
// off- or on-phase; s_winkPhasesLeft counts the phases still running.
static esp_timer_handle_t s_winkTimer = nullptr;
static uint8_t s_winkPhasesLeft = 0;

/** \brief Duty for the logical backlight state (s_backlightOn, s_backlightLevel). */
static uint16_t restingDuty() {
    return (s_backlightOn && s_backlightLevel > 0) ? s_backlightLevel : 0;
}

/**
 * \brief Ends the current wink phase: starts the next one, or restores the
 *        resting duty and stops the timer after the last phase.
 */
static void winkStep(void*) {
    cdc::core::MutexGuard guard(s_backlightMutex);
    if (s_winkPhasesLeft == 0) return;
    --s_winkPhasesLeft;
    if (s_winkPhasesLeft == 0) {
        esp_err_t err = esp_timer_stop(s_winkTimer);
        if (err != ESP_OK) LOG_W(TAG, "Wink timer stop failed: %s", esp_err_to_name(err));
        applyBacklight(restingDuty());
        return;
    }
    applyBacklight((s_winkPhasesLeft % 2) ? s_backlightLevel : 0);
}

void winkBacklight(uint8_t count, uint16_t period_ms) {
    if (count == 0) count = 1;
    if (count > 10) count = 10;
    if (period_ms < 50)   period_ms = 50;
    if (period_ms > 1000) period_ms = 1000;
    if (!s_backlightMutex) return;

    cdc::core::MutexGuard guard(s_backlightMutex);
    if (!s_winkTimer) {
        const esp_timer_create_args_t args = {
            .callback = winkStep,
            .arg = nullptr,
            .dispatch_method = ESP_TIMER_TASK,
            .name = "bl_wink",
            .skip_unhandled_events = true,
        };
        esp_err_t err = esp_timer_create(&args, &s_winkTimer);
        if (err != ESP_OK) {
            LOG_W(TAG, "Wink timer create failed: %s", esp_err_to_name(err));
            s_winkTimer = nullptr;
            return;
        }
    }
    if (esp_timer_is_active(s_winkTimer)) {
        esp_err_t err = esp_timer_stop(s_winkTimer);
        if (err != ESP_OK) LOG_W(TAG, "Wink timer stop failed: %s", esp_err_to_name(err));
    }

    // Pulse the LEDC duty only; never touch the logical state (s_backlightOn),
    // so a concurrent owner (lock screen / FIDO2 prompt) stays authoritative.
    esp_err_t err = esp_timer_start_periodic(s_winkTimer, static_cast<uint64_t>(period_ms) * 1000);
    if (err != ESP_OK) {
        LOG_W(TAG, "Wink timer start failed: %s", esp_err_to_name(err));
        s_winkPhasesLeft = 0;
        applyBacklight(restingDuty());
        return;
    }
    s_winkPhasesLeft = static_cast<uint8_t>(2 * count);
    applyBacklight(0);
}

void alertBacklight(bool on) {
    cdc::core::MutexGuard guard(s_backlightMutex);
    applyBacklight(on ? BACKLIGHT_MAX : 0);
}

void restoreBacklight() {
    cdc::core::MutexGuard guard(s_backlightMutex);
    applyBacklight(restingDuty());
}

uint16_t appliedBacklightDuty() {
    return s_appliedDuty.load();
}

} // namespace cdc::hal
