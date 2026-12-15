#pragma once

#include <cstddef>
#include <cstdint>

namespace cdc::mod_blekbd {

/**
 * \brief Where a keyboard input report keeps its keys, from a HID Report Map.
 *
 * Offsets count bytes of the report as HID over GATT notifies it: without
 * the report ID byte.
 */
struct KeyboardReportLayout {
    bool found = false;        ///< The map has a supported keyboard input report
    uint8_t reportId = 0;      ///< 0 when the map uses no report IDs
    uint8_t length = 0;        ///< Bytes of the report
    uint8_t modifierOffset = 0;
    uint8_t keysOffset = 0;
    uint8_t keysCount = 0;     ///< Entries of the key array
};

/// \brief Bytes of a boot keyboard input report: modifiers, reserved, 6 keys.
constexpr uint8_t BOOT_REPORT_LENGTH = 8;
constexpr uint8_t BOOT_KEYS_OFFSET = 2;
constexpr uint8_t BOOT_KEYS_COUNT = 6;
/// \brief Key array entries kept from a report at most.
constexpr uint8_t MAX_REPORT_KEYS = 16;

/**
 * \brief Finds the keyboard input report of a HID Report Map: the input
 *        report of an application collection Generic Desktop / Keyboard
 *        with an 8-bit modifier field and a key array of 8-bit usages of the
 *        Keyboard page, both byte aligned. Bitmap (NKRO) keyboards are not
 *        supported.
 * \param map Report Map bytes.
 * \param len Length of \p map.
 * \return The layout; `found` is false without a supported keyboard report.
 */
KeyboardReportLayout parseKeyboardReportMap(const uint8_t* map, size_t len);

/// \brief Modifier byte and pressed keys of one keyboard input report.
struct KeyboardReport {
    uint8_t modifiers = 0;
    uint8_t keys[MAX_REPORT_KEYS] = {};
    uint8_t keyCount = 0;
};

/**
 * \brief Reads a keyboard input report as notified.
 * \param layout Layout of the report (a boot report has modifiers at 0,
 *        keys at BOOT_KEYS_OFFSET).
 * \return false for a report of another length.
 */
bool readKeyboardReport(const KeyboardReportLayout& layout, const uint8_t* data, size_t len,
                        KeyboardReport* out);

/// \brief Layout of the boot keyboard input report.
KeyboardReportLayout bootReportLayout();

}  // namespace cdc::mod_blekbd
