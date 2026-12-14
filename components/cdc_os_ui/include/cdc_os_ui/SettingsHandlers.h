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

// Brightness control: beginBrightnessPreview() records the current level and
// returns it on the slider scale; onBrightnessCancel() restores that level.
uint16_t beginBrightnessPreview();
void onBrightnessSave(uint16_t value);
void onBrightnessChange(uint16_t value);
void onBrightnessCancel();
uint16_t brightnessStepCallback(uint16_t current, bool increasing);

// Sleep interval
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

// Date/Time: a confirmed value refreshes the lock screen clock; a date the
// RTC rejects shows "Invalid date".
void onDateConfirm(uint8_t day, uint8_t month, uint16_t year);
void onTimeConfirm(uint8_t hour, uint8_t minute);

// PIN change
void onPinChangeComplete(bool success);

// Badge text editing flow
void startBadgeTextEdit();

// Stores one badge text line in NVS, cut to what the lock screen shows
// (LockScreenView::MAX_TEXT_LEN - 1 bytes). Returns true once committed.
bool saveDisplayField(const char* key, const char* value);

// Reads one display text field from NVS into the caller buffer.
// Returns true if a non-empty value was found; the buffer is left untouched
// otherwise.
bool loadDisplayField(const char* key, char* out, size_t outSize);

} // namespace settings

} // namespace cdc::ui
