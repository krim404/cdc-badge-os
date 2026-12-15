/**
 * \file
 * \brief HID Report Map parsing for the keyboard input report (HID 1.11,
 *        6.2.2 Report Descriptor).
 */

#include "mod_blekbd/HidReportParser.h"

#include <cstring>

namespace cdc::mod_blekbd {

namespace {

// Item types and tags (HID 1.11, 6.2.2.4 to 6.2.2.8).
constexpr uint8_t TYPE_MAIN = 0;
constexpr uint8_t TYPE_GLOBAL = 1;
constexpr uint8_t TYPE_LOCAL = 2;
constexpr uint8_t LONG_ITEM_PREFIX = 0xFE;

constexpr uint8_t MAIN_INPUT = 0x8;
constexpr uint8_t MAIN_COLLECTION = 0xA;
constexpr uint8_t MAIN_END_COLLECTION = 0xC;

constexpr uint8_t GLOBAL_USAGE_PAGE = 0x0;
constexpr uint8_t GLOBAL_REPORT_SIZE = 0x7;
constexpr uint8_t GLOBAL_REPORT_ID = 0x8;
constexpr uint8_t GLOBAL_REPORT_COUNT = 0x9;

constexpr uint8_t LOCAL_USAGE = 0x0;
constexpr uint8_t LOCAL_USAGE_MIN = 0x1;

constexpr uint32_t COLLECTION_APPLICATION = 0x01;
constexpr uint32_t INPUT_CONSTANT = 1u << 0;
constexpr uint32_t INPUT_VARIABLE = 1u << 1;

constexpr uint32_t PAGE_GENERIC_DESKTOP = 0x01;
constexpr uint32_t PAGE_KEYBOARD = 0x07;
constexpr uint32_t USAGE_KEYBOARD = 0x06;
constexpr uint32_t USAGE_LEFT_CONTROL = 0xE0;

constexpr uint8_t MODIFIER_BITS = 8;
constexpr uint8_t KEY_BITS = 8;
constexpr uint8_t BITS_PER_BYTE = 8;
constexpr uint8_t MAX_REPORT_IDS = 16;

/// Input bits seen so far per report ID.
struct ReportBits {
    uint8_t id;
    uint32_t bits;
};

}  // namespace

KeyboardReportLayout parseKeyboardReportMap(const uint8_t* map, size_t len) {
    KeyboardReportLayout out;
    if (!map) return out;

    uint32_t usagePage = 0;
    uint32_t reportSize = 0;
    uint32_t reportCount = 0;
    uint8_t reportId = 0;
    uint32_t usage = 0;
    uint32_t usageMin = 0;
    bool haveUsage = false;

    int depth = 0;
    int keyboardDepth = -1;  // depth of the keyboard application collection
    bool haveModifiers = false;
    bool haveKeys = false;
    uint8_t kbdId = 0;
    uint32_t modifierBit = 0;
    uint32_t keysBit = 0;
    uint8_t keysCount = 0;

    ReportBits reports[MAX_REPORT_IDS] = {};
    uint8_t reportIds = 0;
    auto bitsOf = [&](uint8_t id) -> uint32_t* {
        for (uint8_t i = 0; i < reportIds; ++i) {
            if (reports[i].id == id) return &reports[i].bits;
        }
        if (reportIds >= MAX_REPORT_IDS) return nullptr;
        reports[reportIds] = {id, 0};
        return &reports[reportIds++].bits;
    };

    size_t pos = 0;
    while (pos < len) {
        const uint8_t prefix = map[pos];
        if (prefix == LONG_ITEM_PREFIX) {
            if (pos + 1 >= len) break;
            pos += 3 + map[pos + 1];
            continue;
        }
        const uint8_t sizeCode = prefix & 0x3;
        const uint8_t size = sizeCode == 3 ? 4 : sizeCode;
        const uint8_t type = (prefix >> 2) & 0x3;
        const uint8_t tag = prefix >> 4;
        if (pos + 1 + size > len) break;
        uint32_t data = 0;
        for (uint8_t i = 0; i < size; ++i) data |= static_cast<uint32_t>(map[pos + 1 + i]) << (8 * i);
        pos += 1 + size;

        if (type == TYPE_GLOBAL) {
            switch (tag) {
                case GLOBAL_USAGE_PAGE: usagePage = data; break;
                case GLOBAL_REPORT_SIZE: reportSize = data; break;
                case GLOBAL_REPORT_COUNT: reportCount = data; break;
                case GLOBAL_REPORT_ID: reportId = static_cast<uint8_t>(data); break;
                default: break;
            }
        } else if (type == TYPE_LOCAL) {
            if (tag == LOCAL_USAGE && !haveUsage) {
                usage = data;
                haveUsage = true;
            } else if (tag == LOCAL_USAGE_MIN) {
                usageMin = data;
            }
        } else if (type == TYPE_MAIN) {
            if (tag == MAIN_COLLECTION) {
                if (keyboardDepth < 0 && data == COLLECTION_APPLICATION &&
                    usagePage == PAGE_GENERIC_DESKTOP && usage == USAGE_KEYBOARD) {
                    keyboardDepth = depth;
                }
                ++depth;
            } else if (tag == MAIN_END_COLLECTION) {
                if (depth > 0) --depth;
                if (keyboardDepth == depth) keyboardDepth = -2;  // closed: no second one
            } else if (tag == MAIN_INPUT) {
                uint32_t* bits = bitsOf(reportId);
                if (!bits) break;
                const uint32_t start = *bits;
                if (keyboardDepth >= 0 && (data & INPUT_CONSTANT) == 0 && usagePage == PAGE_KEYBOARD) {
                    const bool variable = (data & INPUT_VARIABLE) != 0;
                    const uint32_t first = haveUsage ? usage : usageMin;
                    if (variable && !haveModifiers && reportSize == 1 &&
                        reportCount == MODIFIER_BITS && first == USAGE_LEFT_CONTROL) {
                        haveModifiers = true;
                        modifierBit = start;
                        kbdId = reportId;
                    } else if (!variable && !haveKeys && reportSize == KEY_BITS && reportCount > 0) {
                        haveKeys = true;
                        keysBit = start;
                        keysCount = static_cast<uint8_t>(reportCount > MAX_REPORT_KEYS ? MAX_REPORT_KEYS
                                                                                       : reportCount);
                        if (!haveModifiers) kbdId = reportId;
                    }
                }
                *bits += reportSize * reportCount;
            }
            haveUsage = false;
            usage = 0;
            usageMin = 0;
        }
    }

    if (!haveModifiers || !haveKeys) return out;
    uint32_t* total = bitsOf(kbdId);
    if (!total || modifierBit % BITS_PER_BYTE != 0 || keysBit % BITS_PER_BYTE != 0) return out;
    const uint32_t length = (*total + BITS_PER_BYTE - 1) / BITS_PER_BYTE;
    if (length > UINT8_MAX || keysBit / BITS_PER_BYTE + keysCount > length) return out;
    out.found = true;
    out.reportId = kbdId;
    out.length = static_cast<uint8_t>(length);
    out.modifierOffset = static_cast<uint8_t>(modifierBit / BITS_PER_BYTE);
    out.keysOffset = static_cast<uint8_t>(keysBit / BITS_PER_BYTE);
    out.keysCount = keysCount;
    return out;
}

KeyboardReportLayout bootReportLayout() {
    KeyboardReportLayout l;
    l.found = true;
    l.length = BOOT_REPORT_LENGTH;
    l.modifierOffset = 0;
    l.keysOffset = BOOT_KEYS_OFFSET;
    l.keysCount = BOOT_KEYS_COUNT;
    return l;
}

bool readKeyboardReport(const KeyboardReportLayout& layout, const uint8_t* data, size_t len,
                        KeyboardReport* out) {
    if (!layout.found || !data || !out || len != layout.length) return false;
    out->modifiers = data[layout.modifierOffset];
    out->keyCount = layout.keysCount;
    std::memcpy(out->keys, data + layout.keysOffset, layout.keysCount);
    return true;
}

}  // namespace cdc::mod_blekbd
