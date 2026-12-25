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
    LOCK         = (1 << 0),   // Key lock engaged (padlock)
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
    BEACON       = (1 << 14),  // Beacon sends or searches (broadcast waves), optional badge count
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
 * \brief Status icons of the status bar the unlocked screen can select, left
 *        to right; NONE selects none.
 */
enum class StatusSlot : uint8_t { USB, BLE, BEACON, WIFI, BATTERY, NONE };

/// Number of selectable status icons.
inline constexpr uint8_t STATUS_SLOT_COUNT = static_cast<uint8_t>(StatusSlot::NONE);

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
 * Press any key to unlock (triggers callback). While the key lock is engaged
 * (IKeypad::setKeyLockArmed()) no key acts; StatusIcon::LOCK shows its padlock
 * and the footer names the keys that release it.
 *
 * Revealing it on an unlocked badge, which the root callback locks, plays the
 * padlock animation (PadlockAnimation::Direction::LOCK) at the place of the
 * small padlock of the unlocked screen: the open, swinging, lowering and
 * closed padlock as PARTIAL_LIGHT frames, then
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

    /// \brief setBeaconCount() value that shows the beacon icon without a number.
    static constexpr int16_t NO_BEACON_COUNT = -1;

    /**
     * \brief Set the number drawn next to the beacon icon (StatusIcon::BEACON);
     *        a count of 0 draws no number.
     * \param count Badges found, or NO_BEACON_COUNT while the search is off.
     */
    void setBeaconCount(int16_t count);

    /** \brief Badges the beacon search found, NO_BEACON_COUNT while it is off. */
    int16_t getBeaconCount() const { return beaconCount_; }

    /** \brief Battery level shown, 0 to 100. */
    uint8_t getBatteryPercent() const { return batteryPercent_; }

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
     * Publishes SYSTEM_SLEEP, draws the deep-sleep screen, turns the backlight
     * off, waits for the keys to be released and enters deep sleep with the
     * key and alarm wakeup. Does not return.
     */
    void enterDeepSleep();

    /**
     * Callback invoked at the start of every render so the host can sync the
     * lock-screen state (battery percent, charge/USB icons) with current
     * hardware readings. No automatic polling happens outside this hook.
     */
    using PreRenderCallback = void (*)();
    void setPreRenderCallback(PreRenderCallback callback) { preRenderCb_ = callback; }

    /**
     * \brief Draws the status bar: clock and date (top left), battery (top
     *        right) and the status icons left of the battery. Bluetooth and
     *        WiFi always show, struck through while off. The unlocked screen
     *        draws the same bar with every selectable icon (StatusSlot) shown,
     *        USB and beacon struck through while off, and a double frame
     *        around the selected one.
     * \param gfx Native graphics pointer (Gdey029T94).
     * \param allSlots Whether USB and the beacon show while they are off.
     * \param focus Icon framed as selected, NONE for none.
     */
    void renderStatusBar(void* gfx, bool allSlots = false, StatusSlot focus = StatusSlot::NONE);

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
    int16_t beaconCount_ = NO_BEACON_COUNT;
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

    /** \brief Left and right edge of each drawn selectable icon, for its focus frame. */
    struct SlotExtents {
        int16_t left[STATUS_SLOT_COUNT];
        int16_t right[STATUS_SLOT_COUNT];
    };

    void renderStatusIcons(void* gfx, int x, int y, bool allSlots, SlotExtents& extents);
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
