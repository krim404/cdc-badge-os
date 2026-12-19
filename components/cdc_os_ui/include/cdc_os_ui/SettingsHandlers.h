#pragma once

#include <cstdint>
#include <cstddef>

// Forward declarations
namespace cdc::hal {
class IDisplay;
class ISleepController;
}
namespace cdc::ui {
class LockScreenView;
}

namespace cdc::ui {

// Settings-related callbacks and handlers
namespace settings {

// Initialize dependencies (call from AppUi::ui_init)
void init(hal::IDisplay* display, hal::ISleepController* sleep, LockScreenView* lockScreen);

// Process pending badge text steps (call from ui_process)
void processPendingBadgeText();

// Brightness control on the slider scale 0..BRIGHTNESS_MAX_PERCENT:
// beginBrightnessPreview() records the current level and returns it;
// onBrightnessCancel() restores that level; onBrightnessSave() applies and
// stores a level.
inline constexpr uint16_t BRIGHTNESS_MAX_PERCENT = 100;
uint16_t brightnessPercent();
uint16_t beginBrightnessPreview();
void onBrightnessSave(uint16_t value);
void onBrightnessChange(uint16_t value);
void onBrightnessCancel();
uint16_t brightnessStepCallback(uint16_t current, bool increasing);

// Lock-screen sleep interval in minutes, 0 for no timer wakeup.
// sleepIntervalMin rounds a stored interval up to whole minutes.
// saveSleepIntervalMin returns false above AUTO_SLEEP_MAX_MIN, without a sleep
// controller or when the controller refuses the interval.
inline constexpr uint16_t AUTO_SLEEP_MAX_MIN = 60;
uint16_t sleepIntervalMin();
bool saveSleepIntervalMin(uint16_t minutes);
void onSleepIntervalSave(uint16_t value);

// USB keep-unlocked time limit in minutes (0 = no limit)
// saveUsbUnlockLimit returns false above UsbKeepUnlocked::LIMIT_MAX_MIN or on an NVS error.
uint16_t usbUnlockLimitMin();
bool saveUsbUnlockLimit(uint16_t value);
void onUsbUnlockLimitSave(uint16_t value);

// Timezone: saveTimezone sets the offset in hours from UTC, applies and stores
// it and refreshes the lock screen clock; it returns false for an offset
// outside hal::TZ_OFFSET_MIN_HOURS..hal::TZ_OFFSET_MAX_HOURS or without an RTC.
// The slider value is the offset minus hal::TZ_OFFSET_MIN_HOURS.
bool saveTimezone(int offsetHours);
void onTimezoneSave(uint16_t value);

// Daylight saving time: saveDaylightSaving switches it, applies and stores it
// and refreshes the lock screen clock; it returns false without an RTC.
bool saveDaylightSaving(bool on);

// Date/Time: a confirmed value refreshes the lock screen clock; a date the
// RTC rejects shows "Invalid date".
void onDateConfirm(uint8_t day, uint8_t month, uint16_t year);
void onTimeConfirm(uint8_t hour, uint8_t minute);

// PIN change
void onPinChangeComplete(bool success);

// Badge text editing flow
void startBadgeTextEdit();

// NVS key of the lock-screen name line in the badge text namespace.
inline constexpr const char* DISPLAY_FIELD_NAME = "name";

// Sets the lock-screen name line from UTF-8 text (T9 input) and stores it, as
// the name step of the badge text flow does. Returns true once committed.
bool saveBadgeName(const char* text);

// Stores one badge text line in NVS, cut to what the lock screen shows
// (LockScreenView::MAX_TEXT_LEN - 1 bytes). Returns true once committed.
bool saveDisplayField(const char* key, const char* value);

// Reads one display text field from NVS into the caller buffer.
// Returns true if a non-empty value was found; the buffer is left untouched
// otherwise.
bool loadDisplayField(const char* key, char* out, size_t outSize);

} // namespace settings

} // namespace cdc::ui
