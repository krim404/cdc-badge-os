#include "cdc_os_ui/SettingsHandlers.h"
#include "cdc_os_ui/views/LockScreenView.h"
#include "cdc_ui/ViewStack.h"
#include "cdc_ui/I18n.h"
#include "cdc_views/T9InputView.h"
#include "cdc_views/ToastView.h"
#include "cdc_hal/IDisplay.h"
#include "cdc_hal/ISleepController.h"
#include "cdc_hal/IRtc.h"
#include "cdc_core/UsbKeepUnlocked.h"
#include "cdc_core/Cp437.h"
#include "cdc_core/Raii.h"
#include "nvs.h"
#include <cstring>
#include <ctime>
#include <string>

namespace cdc::ui::settings {

/**
 * \brief External dependencies injected by `AppUi`.
 */
static hal::IDisplay* s_display = nullptr;
static hal::ISleepController* s_sleep = nullptr;
static LockScreenView* s_lockScreen = nullptr;

/**
 * \brief Badge text editing workflow state.
 */
static constexpr uint8_t BADGE_STEP_NONE = 0;
static constexpr uint8_t BADGE_STEP_NAME = 1;
static constexpr uint8_t BADGE_STEP_INFO = 2;
static constexpr uint8_t BADGE_STEP_INFO2 = 3;
static uint8_t s_badgeTextPendingStep = BADGE_STEP_NONE;

/**
 * \brief NVS location of the USB keep-unlocked time limit (minutes).
 */
static constexpr const char* USB_UNLOCK_NVS_NAMESPACE = "usb_unlock";
static constexpr const char* USB_UNLOCK_NVS_KEY_LIMIT = "limit_min";

static constexpr uint32_t SECONDS_PER_MINUTE = 60;

/** \brief Backlight levels (0..1023) per brightness slider step (0..100). */
static constexpr uint16_t BACKLIGHT_PER_SLIDER_STEP = 10;

/** \brief Backlight level in effect when the brightness slider opened. */
static uint16_t s_backlightBeforePreview = 0;

/** \brief NVS namespace of the badge text lines. */
static constexpr const char* DISPLAY_NVS_NAMESPACE = "display";

/**
 * \brief Forward declarations for internal helper callbacks.
 */
static void showBadgeTextStep(uint8_t step);
static void onBadgeNameSave(const char* text);
static void onBadgeInfoSave(const char* text);
static void onBadgeInfo2Save(const char* text);

/**
 * \brief Initializes shared dependencies used by the settings handlers.
 * \param display Display service used for brightness and rendering-related settings.
 * \param sleep Sleep controller used for auto-sleep configuration.
 * \param lockScreen Lock screen view used to reflect updated badge text.
 * \return void
 */
void init(hal::IDisplay* display, hal::ISleepController* sleep, LockScreenView* lockScreen) {
    s_display = display;
    s_sleep = sleep;
    s_lockScreen = lockScreen;
}

/**
 * \brief Processes the next pending badge-text wizard step.
 * \return void
 */
void processPendingBadgeText() {
    if (s_badgeTextPendingStep == BADGE_STEP_NONE) return;
    uint8_t step = s_badgeTextPendingStep;
    s_badgeTextPendingStep = BADGE_STEP_NONE;
    showBadgeTextStep(step);
}

/**
 * \brief Returns the current backlight level.
 * \return Level on the slider scale 0..BRIGHTNESS_MAX_PERCENT.
 */
uint16_t brightnessPercent() {
    return s_display ? s_display->getBacklight() / BACKLIGHT_PER_SLIDER_STEP : 0;
}

/**
 * \brief Records the backlight level in effect before the brightness preview.
 * \return Current level on the slider scale 0..BRIGHTNESS_MAX_PERCENT.
 */
uint16_t beginBrightnessPreview() {
    s_backlightBeforePreview = s_display ? s_display->getBacklight() : 0;
    return s_backlightBeforePreview / BACKLIGHT_PER_SLIDER_STEP;
}

/**
 * \brief Persists and applies selected backlight value.
 * \param value Slider value in 0..100 scale.
 * \return void
 */
void onBrightnessSave(uint16_t value) {
    if (s_display) {
        s_display->setBacklight(value * BACKLIGHT_PER_SLIDER_STEP);
        s_display->saveBacklight();
    }
}

/**
 * \brief Applies backlight preview without persisting.
 * \param value Slider value in 0..100 scale.
 * \return void
 */
void onBrightnessChange(uint16_t value) {
    if (s_display) {
        s_display->setBacklight(value * BACKLIGHT_PER_SLIDER_STEP);
    }
}

/**
 * \brief Restores the backlight level recorded by beginBrightnessPreview().
 * \return void
 */
void onBrightnessCancel() {
    if (s_display) {
        s_display->setBacklight(s_backlightBeforePreview);
    }
}

/**
 * \brief Returns adaptive brightness step size.
 * \param current Current slider value.
 * \param increasing Direction flag.
 * \return Step size for next adjustment.
 */
uint16_t brightnessStepCallback(uint16_t current, bool increasing) {
    if (increasing) {
        if (current < 1) return 1;
        if (current < 20) return 5;
        return 10;
    }
    if (current <= 1) return 1;
    if (current <= 20) return 5;
    return 10;
}

/**
 * \brief Returns the lock-screen sleep interval, an interval below one minute
 *        as one minute.
 * \return Interval in minutes, 0 for no timer wakeup or without a sleep controller.
 */
uint16_t sleepIntervalMin() {
    if (!s_sleep) return 0;
    const uint32_t seconds = s_sleep->getLightSleepInterval();
    return static_cast<uint16_t>((seconds + SECONDS_PER_MINUTE - 1) / SECONDS_PER_MINUTE);
}

/**
 * \brief Applies and stores the lock-screen sleep interval.
 * \param minutes Interval in minutes, 0 for no timer wakeup.
 * \return false above AUTO_SLEEP_MAX_MIN, without a sleep controller or when
 *         the controller refuses the interval.
 */
bool saveSleepIntervalMin(uint16_t minutes) {
    return minutes <= AUTO_SLEEP_MAX_MIN && s_sleep &&
           s_sleep->setLightSleepInterval(static_cast<uint32_t>(minutes) * SECONDS_PER_MINUTE);
}

/**
 * \brief Saves lock-screen sleep interval in minutes.
 * \param value Sleep interval in minutes, 0 for no timer wakeup.
 * \return void
 */
void onSleepIntervalSave(uint16_t value) {
    if (!saveSleepIntervalMin(value)) showToastError(ui::tr("core.failed"));
}

/**
 * \brief Returns the stored USB keep-unlocked time limit.
 * \return Limit in minutes, UsbKeepUnlocked::LIMIT_NONE for no limit;
 *         UsbKeepUnlocked::LIMIT_DEFAULT_MIN while none is stored.
 */
uint16_t usbUnlockLimitMin() {
    uint16_t value = core::UsbKeepUnlocked::LIMIT_DEFAULT_MIN;
    nvs_handle_t nvs;
    if (nvs_open(USB_UNLOCK_NVS_NAMESPACE, NVS_READONLY, &nvs) != ESP_OK) return value;
    uint16_t stored = 0;
    if (nvs_get_u16(nvs, USB_UNLOCK_NVS_KEY_LIMIT, &stored) == ESP_OK &&
        stored <= core::UsbKeepUnlocked::LIMIT_MAX_MIN) {
        value = stored;
    }
    nvs_close(nvs);
    return value;
}

/**
 * \brief Stores the USB keep-unlocked time limit. It applies from the next
 *        start of the mode.
 * \param value Limit in minutes, UsbKeepUnlocked::LIMIT_NONE for no limit.
 * \return `true` if stored; `false` above UsbKeepUnlocked::LIMIT_MAX_MIN or on
 *         an NVS error.
 */
bool saveUsbUnlockLimit(uint16_t value) {
    if (value > core::UsbKeepUnlocked::LIMIT_MAX_MIN) return false;
    nvs_handle_t nvs;
    if (nvs_open(USB_UNLOCK_NVS_NAMESPACE, NVS_READWRITE, &nvs) != ESP_OK) return false;
    const bool saved = nvs_set_u16(nvs, USB_UNLOCK_NVS_KEY_LIMIT, value) == ESP_OK &&
                       nvs_commit(nvs) == ESP_OK;
    nvs_close(nvs);
    return saved;
}

/**
 * \brief Slider save callback for the USB keep-unlocked time limit.
 * \param value Limit in minutes, UsbKeepUnlocked::LIMIT_NONE for no limit.
 * \return void
 */
void onUsbUnlockLimitSave(uint16_t value) {
    if (!saveUsbUnlockLimit(value)) showToastError(ui::tr("core.failed"));
}

/**
 * \brief Shows the current local time and date on the lock screen.
 * \return void
 */
static void refreshLockScreenClock() {
    time_t now = time(nullptr);
    struct tm* tm = localtime(&now);
    if (tm && s_lockScreen) {
        char buf[32];
        snprintf(buf, sizeof(buf), "%02d:%02d", tm->tm_hour, tm->tm_min);
        s_lockScreen->setClock(buf);
        snprintf(buf, sizeof(buf), "%02d.%02d.%04d", tm->tm_mday, tm->tm_mon + 1, tm->tm_year + 1900);
        s_lockScreen->setDate(buf);
    }
}

/**
 * \brief Sets, applies and stores the timezone offset and refreshes the
 *        lock-screen clock.
 * \param offsetHours Offset from UTC in hours.
 * \return false for an offset out of range or without an RTC.
 */
bool saveTimezone(int offsetHours) {
    auto* rtc = hal::getRtcInstance();
    if (!rtc || !hal::isValidTimezoneOffset(offsetHours)) return false;
    rtc->setTimezoneOffset(static_cast<int8_t>(offsetHours));
    refreshLockScreenClock();
    return true;
}

/**
 * \brief Switches daylight saving time, applies and stores it and refreshes
 *        the lock-screen clock.
 * \param on Whether daylight saving time is on.
 * \return false without an RTC.
 */
bool saveDaylightSaving(bool on) {
    auto* rtc = hal::getRtcInstance();
    if (!rtc) return false;
    rtc->setDaylightSaving(on);
    refreshLockScreenClock();
    return true;
}

/**
 * \brief Saves the timezone slider value.
 * \param value Offset minus hal::TZ_OFFSET_MIN_HOURS.
 */
void onTimezoneSave(uint16_t value) {
    (void)saveTimezone(value + hal::TZ_OFFSET_MIN_HOURS);
}

/**
 * \brief Applies confirmed date to system time.
 * \param day Day value.
 * \param month Month value.
 * \param year Year value.
 * \return void
 */
void onDateConfirm(uint8_t day, uint8_t month, uint16_t year) {
    auto* rtc = hal::getRtcInstance();
    if (!rtc || !rtc->setDate(year, month, day)) {
        showToastError(ui::tr("core.invalid_date"));
        return;
    }
    refreshLockScreenClock();
}

/**
 * \brief Applies confirmed time to system clock.
 * \param hour Hour value.
 * \param minute Minute value.
 * \return void
 */
void onTimeConfirm(uint8_t hour, uint8_t minute) {
    auto* rtc = hal::getRtcInstance();
    if (!rtc || !rtc->setTime(hour, minute, 0)) {
        showToastError(ui::tr("core.failed"));
        return;
    }
    refreshLockScreenClock();
}

/**
 * \brief Handles completion of PIN-change flow.
 * \param success Indicates whether PIN change succeeded.
 * \return void
 */
void onPinChangeComplete(bool success) {
    (void)success;
    ViewStack::instance().pop();
}

/**
 * \brief Starts badge-text editing wizard.
 * \return void
 */
void startBadgeTextEdit() {
    showBadgeTextStep(BADGE_STEP_NAME);
}

/**
 * \brief Shows one step of badge-text wizard.
 * \param step Wizard step identifier.
 * \return void
 */
static void showBadgeTextStep(uint8_t step) {
    if (!s_lockScreen) return;

    const char* title = nullptr;
    const char* initial = nullptr;
    T9InputView::SaveCallback cb = nullptr;

    switch (step) {
        case BADGE_STEP_NAME:
            title = ui::tr("core.name");
            initial = s_lockScreen->getDisplayName();
            cb = onBadgeNameSave;
            break;
        case BADGE_STEP_INFO:
            title = ui::tr("core.info");
            initial = s_lockScreen->getInfo();
            cb = onBadgeInfoSave;
            break;
        case BADGE_STEP_INFO2:
            title = ui::tr("core.info2");
            initial = s_lockScreen->getInfo2();
            cb = onBadgeInfo2Save;
            break;
        default:
            return;
    }

    // The badge text is stored and drawn as CP437, the T9 view edits UTF-8.
    const std::string initialUtf8 = cdc::core::cp437::toUtf8(initial);
    showT9Input(title, initialUtf8.c_str(), cb, LockScreenView::MAX_TEXT_LEN);
}

/**
 * \brief Handles save callback for badge display name.
 * \param text Saved text value.
 * \return void
 */
static void onBadgeNameSave(const char* text) {
    if (!saveBadgeName(text)) showToastError(ui::tr("core.failed"));
    s_badgeTextPendingStep = BADGE_STEP_INFO;
}

bool saveBadgeName(const char* text) {
    const std::string cp437 = cdc::core::cp437::fromUtf8(text ? text : "");
    if (s_lockScreen) s_lockScreen->setDisplayName(cp437.c_str());
    return saveDisplayField(DISPLAY_FIELD_NAME, cp437.c_str());
}

/**
 * \brief Handles save callback for badge info line 1.
 * \param text Saved text value.
 * \return void
 */
static void onBadgeInfoSave(const char* text) {
    const std::string cp437 = cdc::core::cp437::fromUtf8(text);
    if (s_lockScreen) s_lockScreen->setInfo(cp437.c_str());
    if (!saveDisplayField("info", cp437.c_str())) showToastError(ui::tr("core.failed"));
    s_badgeTextPendingStep = BADGE_STEP_INFO2;
}

/**
 * \brief Handles save callback for badge info line 2.
 * \param text Saved text value.
 * \return void
 */
static void onBadgeInfo2Save(const char* text) {
    const std::string cp437 = cdc::core::cp437::fromUtf8(text);
    if (s_lockScreen) s_lockScreen->setInfo2(cp437.c_str());
    if (!saveDisplayField("info2", cp437.c_str())) showToastError(ui::tr("core.failed"));
    s_badgeTextPendingStep = BADGE_STEP_NONE;
}

bool saveDisplayField(const char* key, const char* value) {
    if (!key) return false;
    const char* text = value ? value : "";
    const std::string bounded(text, strnlen(text, LockScreenView::MAX_TEXT_LEN - 1));
    core::NvsScope nvs(DISPLAY_NVS_NAMESPACE, NVS_READWRITE);
    return nvs && nvs_set_str(nvs, key, bounded.c_str()) == ESP_OK && nvs.commit() == ESP_OK;
}

/**
 * \brief Reads one display text field from NVS into the caller buffer.
 * \param key NVS key for the field.
 * \param out Destination buffer.
 * \param outSize Capacity of \p out in bytes.
 * \return true if a non-empty value was read.
 */
bool loadDisplayField(const char* key, char* out, size_t outSize) {
    if (!key || !out || outSize == 0) return false;
    nvs_handle_t nvs;
    if (nvs_open(DISPLAY_NVS_NAMESPACE, NVS_READONLY, &nvs) != ESP_OK) return false;
    size_t len = outSize;
    esp_err_t err = nvs_get_str(nvs, key, out, &len);
    nvs_close(nvs);
    return err == ESP_OK && len > 1;
}

} // namespace cdc::ui::settings
