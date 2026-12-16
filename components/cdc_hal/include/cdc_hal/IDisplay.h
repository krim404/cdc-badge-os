#pragma once

#include "cdc_core/IService.h"
#include <cstdint>
#if FEATURE_AGENT_DEBUG
#include <cstddef>
#endif

namespace cdc::hal {

/**
 * Display refresh modes
 */
enum class RefreshMode : uint8_t {
    FULL,          // Full display refresh (multi-flash OTP waveform, slow, no ghosting)
    FAST,          // Full-screen refresh with the short waveform (single flash); clears most ghosting.
                   // Escalated to FULL after FEATURE_EPD_MAX_FASTS_BEFORE_FULL fast refreshes.
    PARTIAL,       // Partial refresh (fast, may ghost); escalated to FAST after
                   // FEATURE_EPD_MAX_PARTIALS_BEFORE_FAST consecutive partials
    PARTIAL_LIGHT  // Partial refresh never promoted; for tiny low-churn updates (e.g. lock-screen clock)
};

#if FEATURE_AGENT_DEBUG
/** \brief Refresh state of the panel as seen by the agent debug interface. */
struct DisplayDebugInfo {
    uint32_t frameSeq;    ///< Number of completed panel refreshes
    uint32_t lastDoneMs;  ///< Uptime in ms at which the last refresh completed
    bool refreshing;      ///< A refresh is being driven
    bool pending;         ///< An async refresh is queued
};

/** \brief One resolved panel refresh in the agent refresh trace. */
struct RefreshTraceEntry {
    uint32_t ms;            ///< Uptime in ms when the mode was resolved
    RefreshMode requested;  ///< Mode the caller asked for
    RefreshMode resolved;   ///< Mode driven after escalation
    uint16_t sinceFull;     ///< Non-full refreshes since the last FULL, before this one
};

/** \brief Number of refreshes kept in the agent refresh trace. */
static constexpr size_t kRefreshTraceMax = 32;

/** \brief Refresh counters and the newest resolved refreshes, oldest first. */
struct RefreshTraceSnapshot {
    uint32_t perMode[4];   ///< Resolved refreshes since boot, indexed by RefreshMode
    uint16_t sinceFull;    ///< Non-full refreshes since the last FULL
    uint16_t settleAfter;  ///< Threshold at which settleRefresh() returns FULL
    size_t count;          ///< Valid entries
    RefreshTraceEntry entries[kRefreshTraceMax];
};
#endif

/**
 * Display interface for E-Paper and other displays
 */
class IDisplay : public core::IService {
public:
    virtual ~IDisplay() = default;

    /**
     * Clear the display buffer
     */
    virtual void clear() = 0;

    /**
     * Flush buffer to display (async)
     * @param mode Refresh mode
     */
    virtual void flush(RefreshMode mode = RefreshMode::PARTIAL) = 0;

    /**
     * Flush buffer to display (blocking)
     * @param mode Refresh mode
     */
    virtual void flushSync(RefreshMode mode = RefreshMode::PARTIAL) = 0;

    /**
     * Check if display is busy (refreshing)
     */
    virtual bool isBusy() const = 0;

    /**
     * \brief Number of refreshes requested so far (flush and flushSync).
     *
     * A framebuffer state flushed as request n is on the panel once
     * refreshesCompleted() has reached n. Both counters wrap. Displays
     * without completion tracking report 0 for both.
     */
    virtual uint32_t refreshesRequested() const { return 0; }

    /** \brief Highest request number whose refresh completed (see refreshesRequested()). */
    virtual uint32_t refreshesCompleted() const { return 0; }

    /**
     * \brief Refresh mode for a screen that stays on the panel for a long time.
     *
     * FULL once FEATURE_EPD_SETTLE_AFTER_REFRESHES PARTIAL or FAST refreshes
     * ran since the last FULL, else PARTIAL. Displays without refresh tracking
     * return PARTIAL.
     */
    virtual RefreshMode settleRefresh() const { return RefreshMode::PARTIAL; }

    /**
     * Get display dimensions
     */
    virtual uint16_t getWidth() const = 0;
    virtual uint16_t getHeight() const = 0;

    /**
     * Set backlight level (0-1023)
     * Note: E-Paper typically has frontlight, not backlight
     * Does NOT persist to NVS - call saveBacklight() to persist
     */
    virtual void setBacklight(uint16_t level) = 0;

    /**
     * Save current backlight level to NVS
     * Call this when the user confirms the brightness setting
     */
    virtual void saveBacklight() = 0;

    /**
     * Get current backlight level
     */
    virtual uint16_t getBacklight() const = 0;

    /**
     * Check if backlight is on (level > 0)
     */
    virtual bool isBacklightOn() const = 0;

    /**
     * Turn backlight on (restores saved level)
     */
    virtual void backlightOn() = 0;

    /**
     * Turn backlight off (preserves saved level)
     */
    virtual void backlightOff() = 0;

    /**
     * Get native display handle (for direct GFX access)
     * Returns Gdey029T94* for the CDC Badge
     */
    virtual void* getNativeHandle() = 0;

    /**
     * Show boot splash screen; after start() the backlight lights once the
     * splash is on the panel.
     */
    virtual void showSplash(const char* subtitle = nullptr) = 0;

    // === GFX Drawing Methods (avoid unsafe casts) ===

    /**
     * Draw a single pixel
     */
    virtual void drawPixel(int16_t x, int16_t y, uint16_t color) = 0;

    /**
     * Draw a line
     */
    virtual void drawLine(int16_t x0, int16_t y0, int16_t x1, int16_t y1, uint16_t color) = 0;

    /**
     * Draw a rectangle outline
     */
    virtual void drawRect(int16_t x, int16_t y, int16_t w, int16_t h, uint16_t color) = 0;

    /**
     * Draw a filled rectangle
     */
    virtual void fillRect(int16_t x, int16_t y, int16_t w, int16_t h, uint16_t color) = 0;

    /**
     * Set text cursor position
     */
    virtual void setCursor(int16_t x, int16_t y) = 0;

    /**
     * Set text color
     */
    virtual void setTextColor(uint16_t color) = 0;

    /**
     * Set text size multiplier
     */
    virtual void setTextSize(uint8_t size) = 0;

    /**
     * Set font (nullptr = built-in 6x8)
     */
    virtual void setFont(const void* font) = 0;

    /**
     * Print text at current cursor
     */
    virtual void print(const char* text) = 0;

    /**
     * Print formatted text
     */
    virtual void printf(const char* fmt, ...) = 0;

#if FEATURE_AGENT_DEBUG
    /**
     * \brief Copies the last frame sent to the panel (physical layout).
     * \param dst Destination buffer.
     * \param len Size of dst; must equal the panel buffer size.
     * \param timeoutMs Maximum wait for the frame lock.
     * \param seq Output: number of completed refreshes at copy time.
     * \return false on size mismatch or lock timeout.
     */
    virtual bool debugCopyFrame(uint8_t* dst, size_t len, uint32_t timeoutMs, uint32_t* seq) const {
        (void)dst;
        (void)len;
        (void)timeoutMs;
        (void)seq;
        return false;
    }

    /** \brief Returns the current refresh state. */
    virtual DisplayDebugInfo debugInfo() const { return {}; }

    /**
     * \brief Copies the refresh counters and trace.
     * \param out Destination snapshot.
     * \return false when the display keeps no trace.
     */
    virtual bool debugRefreshTrace(RefreshTraceSnapshot& out) const {
        (void)out;
        return false;
    }

    /** \brief Returns the name of the task holding the panel lock, or nullptr. */
    virtual const char* debugPanelHolder() const { return nullptr; }
#endif
};

// Factory function to get display instance
IDisplay* getDisplayInstance();

/**
 * \brief Blink the backlight as a visual "look at me" signal.
 *
 * Toggles the e-paper frontlight off/on \p count times with \p period_ms
 * milliseconds in each half-cycle, then restores the logical backlight state.
 * Returns at once: an esp_timer drives the phases under the backlight mutex.
 * Callable from any FreeRTOS task; no framebuffer rendering happens. A call
 * while a blink runs restarts the sequence with the new parameters.
 *
 * Used for FIDO2/CTAPHID WINK identification, USB pairing prompts, and any
 * other "draw the user's attention" notification.
 *
 * \param count Number of off/on cycles (clamped to 1..10, default 2).
 * \param period_ms Duration of each half-cycle in ms (clamped to 50..1000,
 *                  default 150). Total wall time is 2 * count * period_ms.
 */
void winkBacklight(uint8_t count = 2, uint16_t period_ms = 150);

/**
 * \brief Drives the frontlight for an alert: full brightness when \p on, dark
 *        otherwise.
 *
 * Leaves the logical backlight state untouched; restoreBacklight() returns
 * the frontlight to it. Safe to call from any FreeRTOS task.
 */
void alertBacklight(bool on);

/**
 * \brief Sets the frontlight to the logical backlight state.
 */
void restoreBacklight();

/**
 * \brief Returns the LEDC duty last written to the frontlight (0 = dark).
 */
uint16_t appliedBacklightDuty();

} // namespace cdc::hal
