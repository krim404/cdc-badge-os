#pragma once

#include "cdc_os_ui/views/PadlockAnimation.h"
#include "cdc_ui/IView.h"
#include <cstdint>

namespace cdc {
namespace hal {
class ISleepController;
}
}

namespace cdc::ui {

// Deep sleep hold threshold (5 seconds)
static constexpr uint32_t DEEP_SLEEP_HOLD_MS = 5000;

/**
 * Status icons for lock screen
 */
enum class StatusIcon : uint16_t {
    NONE         = 0,
    LOCK         = (1 << 0),   // Padlock
    DEEP_SLEEP   = (1 << 1),   // zzZ
    LIGHT_SLEEP  = (1 << 2),   // z
    BACKLIGHT    = (1 << 3),   // Sun
    USB          = (1 << 4),   // USB connected
    BLE          = (1 << 5),   // Bluetooth
    WIFI         = (1 << 6),   // WiFi connected
    SAO          = (1 << 7),   // SAO detected
    CHARGING     = (1 << 8),   // Battery charging
    NO_BATTERY   = (1 << 9),   // No battery connected
    CAFFEINATED  = (1 << 10),  // Sleep inhibited (coffee cup)
    BACKGROUND   = (1 << 11),  // Background plugin running
    USB_UNLOCKED = (1 << 12),  // USB keep-unlocked mode active (open padlock)
    USB_DATA     = (1 << 13),  // A USB host has the badge enumerated (arrows)
};

// Allow bitwise operations
inline StatusIcon operator|(StatusIcon a, StatusIcon b) {
    return static_cast<StatusIcon>(static_cast<uint16_t>(a) | static_cast<uint16_t>(b));
}
inline StatusIcon operator&(StatusIcon a, StatusIcon b) {
    return static_cast<StatusIcon>(static_cast<uint16_t>(a) & static_cast<uint16_t>(b));
}
inline StatusIcon& operator|=(StatusIcon& a, StatusIcon b) {
    return a = a | b;
}

/**
 * LockScreenView - Main lock screen display
 *
 * Shows:
 * - Clock and date (top)
 * - Status icons (top right)
 * - Three text lines (center), or the owner's picture (LockImage::still())
 *   in their place; the reason of a refused picture file replaces the name
 * - Battery indicator
 *
 * Press any key to unlock (triggers callback).
 *
 * Revealing it on an unlocked badge, which the root callback locks, plays the
 * padlock animation (PadlockAnimation::Direction::LOCK) in the middle of the
 * screen: the open, lifted and closed padlock as PARTIAL_LIGHT frames, then
 * the lock screen with the refresh IDisplay::settleRefresh() named when the
 * animation started. With custom frames (LockImage::frames()) it plays all
 * but the last one in the picture box instead; the lock screen then shows the
 * last one. The picture is not shown while the animation runs. It is skipped
 * under a modal and while the display is failed. A key, a long press, a cover
 * by another view or modal, sleep and the transition screens end it at once.
 */
class LockScreenView : public ViewBase {
public:
    static constexpr uint8_t MAX_TEXT_LEN = 64;

    /**
     * Unlock callback
     */
    using UnlockCallback = void(*)();

    /**
     * Initialize lock screen
     */
    void init();

    /**
     * Set unlock callback
     */
    void setOnUnlock(UnlockCallback callback) { onUnlock_ = callback; }

    /**
     * Set display texts
     */
    void setDisplayName(const char* name);
    void setInfo(const char* info);
    void setInfo2(const char* info2);

    const char* getDisplayName() const { return name_; }
    const char* getInfo() const { return info_; }
    const char* getInfo2() const { return info2_; }

    /**
     * Set clock display ("HH:MM" or "--:--")
     */
    void setClock(const char* clock);

    /**
     * Set date display ("DD.MM" or empty)
     */
    void setDate(const char* date);

    /**
     * Set battery level (0-100)
     */
    void setBatteryPercent(uint8_t percent);

    /**
     * Set status icons
     */
    void setStatusIcons(StatusIcon icons);
    void addStatusIcon(StatusIcon icon);
    void removeStatusIcon(StatusIcon icon);
    StatusIcon getStatusIcons() const { return statusIcons_; }

    // IView implementation
    void render(bool partial) override;
    InputResult onKey(char key) override;
    InputResult onLongPress(char key) override;
    InputResult onCancel() override;
    void onTick(uint32_t nowMs) override;
    void onEnter(void* context) override;
    void onResume() override;
    void onPause() override;
    const char* getName() const override { return "LockScreenView"; }
    const char* getFooterHint() const override;
    // Clock/icon updates are tiny; keep them pure partials (no forced full).
    bool prefersLightRefresh() const override { return true; }
    // Revealing the lock screen uses IDisplay::settleRefresh(), PARTIAL_LIGHT
    // while the padlock animation runs.
    hal::RefreshMode preferredEnterRefresh() const override;

    /** \brief Whether the padlock animation shows an intermediate frame. */
    bool padlockAnimating() const { return animation_.running(); }

    /**
     * \brief Ends a running padlock animation: the next render draws the lock
     *        screen with the settle refresh of the animation.
     */
    void finishLockAnimation();

    /**
     * \brief Draws the three text lines in place of the owner's picture until
     *        restart, for the bootloader banner.
     */
    void hideImage();

    /**
     * Toggle backlight from context menu
     */
    void toggleBacklight();

    /**
     * Callback invoked at the start of every render so the host can sync the
     * lock-screen state (battery percent, charge/USB icons) with current
     * hardware readings. No automatic polling happens outside this hook.
     */
    using PreRenderCallback = void (*)();
    void setPreRenderCallback(PreRenderCallback callback) { preRenderCb_ = callback; }

    /**
     * \brief Draws the status bar: clock and date (top left), battery (top
     *        right) and the status icons left of the battery. The unlocked
     *        screen draws the same bar.
     * \param gfx Native graphics pointer (Gdey029T94).
     */
    void renderStatusBar(void* gfx);

    /**
     * \brief Draws a footer hint centered at the bottom in the built-in font,
     *        as the lock screen and the unlocked screen show it.
     * \param gfx Native graphics pointer (Gdey029T94).
     * \param hint CP437 hint text; nothing is drawn for nullptr or "".
     */
    static void renderFooterHint(void* gfx, const char* hint);

private:
    char name_[MAX_TEXT_LEN] = {};
    char info_[MAX_TEXT_LEN] = {};
    char info2_[MAX_TEXT_LEN] = {};
    char clock_[8] = "--:--";
    char date_[12] = {};
    uint8_t batteryPercent_ = 0;
    StatusIcon statusIcons_ = StatusIcon::NONE;
    UnlockCallback onUnlock_ = nullptr;
    PreRenderCallback preRenderCb_ = nullptr;
    FrameSequencer animation_;
    bool customFrames_ = false;  ///< animation_ plays LockImage::frames().
    bool imageHidden_ = false;
    hal::RefreshMode settleMode_ = hal::RefreshMode::PARTIAL;

    // Footer mode for transition screens (deep sleep / ship mode / battery)
    enum class FooterMode : uint8_t { NORMAL, DEEP_SLEEP, SHIP_MODE, BATTERY_CRITICAL };

    // Long-press N for deep sleep (flight mode)
    uint32_t nPressStartMs_ = 0;
    FooterMode footerMode_ = FooterMode::NORMAL;

    void renderStatusIcons(void* gfx, int x, int y);
    void renderBattery(void* gfx, int x, int y);
    void renderTransitionScreen(FooterMode mode);
    void renderDeepSleepScreen();
    void checkDeepSleepTrigger(uint32_t nowMs);

public:
    /**
     * Renders the ship-mode transition screen and blocks until the e-paper
     * refresh completes. Invoked right before the battery is disconnected.
     */
    void renderShipModeScreen();

    /**
     * Renders the battery-critical transition screen and blocks until the
     * e-paper refresh completes. Invoked right before the battery policy
     * enters deep sleep.
     */
    void renderBatteryCriticalScreen();
};

} // namespace cdc::ui
