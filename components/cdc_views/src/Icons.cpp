/**
 * \file
 * \brief Built-in icons: ids, names, picker order and the bitmap table, built
 *        at compile time from the art in IconArt.inc. Drawing is in
 *        IconRender.cpp.
 */

#include "cdc_views/Icons.h"

#include <cstdio>
#include <cstring>

namespace cdc::ui {

namespace {

/// Pixel characters of the art: black and white.
constexpr char ART_INK = '#';
constexpr char ART_PAPER = '.';
constexpr int BITS_PER_BYTE = 8;
constexpr int BYTES_PER_ROW = ICON_SIZE / BITS_PER_BYTE;
constexpr uint8_t TOP_BIT = 0x80;

/// Glyph codes that draw nothing and are no icon.
constexpr uint8_t GLYPH_EMPTY_NUL = 0x00;
constexpr uint8_t GLYPH_EMPTY_SPACE = 0x20;
constexpr uint8_t GLYPH_EMPTY_NBSP = 0xFF;
/// Glyphs in the picker: 0x01 to 0xFE without the space.
constexpr uint16_t GLYPH_PICKER_COUNT = 0xFE - 0x01 + 1 - 1;

constexpr char GLYPH_NAME_PREFIX[] = "glyph:";
constexpr size_t GLYPH_NAME_PREFIX_LEN = sizeof(GLYPH_NAME_PREFIX) - 1;
constexpr size_t GLYPH_HEX_DIGITS = 2;

/** \brief The rows of one icon as drawn in IconArt.inc. */
struct IconArt {
    const char* rows[ICON_SIZE];
};

struct IconBitmap {
    uint8_t bytes[ICON_BYTES];
};

/** \brief Whether every row of \p art has ICON_SIZE ink or paper characters. */
constexpr bool artValid(const IconArt& art) {
    for (const char* row : art.rows) {
        if (!row) return false;
        int n = 0;
        for (; row[n] != '\0'; ++n) {
            if (row[n] != ART_INK && row[n] != ART_PAPER) return false;
        }
        if (n != ICON_SIZE) return false;
    }
    return true;
}

constexpr IconBitmap toBitmap(const IconArt& art) {
    IconBitmap bmp{};
    for (int y = 0; y < ICON_SIZE; ++y) {
        for (int x = 0; x < ICON_SIZE; ++x) {
            if (art.rows[y][x] == ART_INK) {
                bmp.bytes[y * BYTES_PER_ROW + x / BITS_PER_BYTE] |=
                    static_cast<uint8_t>(TOP_BIT >> (x % BITS_PER_BYTE));
            }
        }
    }
    return bmp;
}

struct BitmapIcon {
    const char* name;
    IconBitmap bitmap;
};

#define ICON_ART(id, name, ...) \
    static_assert(artValid(IconArt{{__VA_ARGS__}}), "icon art " name " must be 16 rows of 16 '#' or '.'");
#include "cdc_views/IconArt.inc"
#undef ICON_ART

constexpr BitmapIcon BITMAP_ICONS[] = {
#define ICON_ART(id, name, ...) {name, toBitmap(IconArt{{__VA_ARGS__}})},
#include "cdc_views/IconArt.inc"
#undef ICON_ART
};
static_assert(sizeof(BITMAP_ICONS) / sizeof(BITMAP_ICONS[0]) == ICON_BITMAP_COUNT, "one art per icon");

/** \brief Table entry of bitmap icon \p id, nullptr for any other id. */
const BitmapIcon* bitmapEntry(IconId id) {
    const uint16_t v = static_cast<uint16_t>(id);
    if (v < ICON_BITMAP_BASE || v >= ICON_BITMAP_BASE + ICON_BITMAP_COUNT) return nullptr;
    return &BITMAP_ICONS[v - ICON_BITMAP_BASE];
}

/** \brief Value of hex digit \p c, -1 if it is none. */
int hexValue(char c) {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

} // namespace

bool iconIsGlyph(IconId id) {
    const uint16_t v = static_cast<uint16_t>(id);
    return v < ICON_BITMAP_BASE && v != GLYPH_EMPTY_NUL && v != GLYPH_EMPTY_SPACE &&
           v != GLYPH_EMPTY_NBSP;
}

bool iconValid(IconId id) {
    return iconIsGlyph(id) || bitmapEntry(id) != nullptr;
}

const uint8_t* iconBitmap(IconId id) {
    const BitmapIcon* e = bitmapEntry(id);
    return e ? e->bitmap.bytes : nullptr;
}

bool iconName(IconId id, char* out, size_t outSize) {
    if (!out || outSize == 0) return false;
    out[0] = '\0';
    int n = -1;
    if (const BitmapIcon* e = bitmapEntry(id)) {
        n = std::snprintf(out, outSize, "%s", e->name);
    } else if (iconIsGlyph(id)) {
        n = std::snprintf(out, outSize, "%s%02X", GLYPH_NAME_PREFIX, static_cast<unsigned>(id));
    }
    if (n < 0 || static_cast<size_t>(n) >= outSize) {
        out[0] = '\0';
        return false;
    }
    return true;
}

IconId iconByName(const char* name) {
    if (!name) return IconId::NONE;
    if (std::strncmp(name, GLYPH_NAME_PREFIX, GLYPH_NAME_PREFIX_LEN) == 0) {
        const char* hex = name + GLYPH_NAME_PREFIX_LEN;
        if (std::strlen(hex) != GLYPH_HEX_DIGITS) return IconId::NONE;
        const int hi = hexValue(hex[0]);
        const int lo = hexValue(hex[1]);
        if (hi < 0 || lo < 0) return IconId::NONE;
        const IconId id = glyphIcon(static_cast<uint8_t>(hi << 4 | lo));
        return iconIsGlyph(id) ? id : IconId::NONE;
    }
    for (uint16_t i = 0; i < ICON_BITMAP_COUNT; ++i) {
        if (std::strcmp(BITMAP_ICONS[i].name, name) == 0) {
            return static_cast<IconId>(ICON_BITMAP_BASE + i);
        }
    }
    return IconId::NONE;
}

uint16_t iconPickerCount() {
    return ICON_BITMAP_COUNT + GLYPH_PICKER_COUNT;
}

IconId iconPickerAt(uint16_t index) {
    if (index < ICON_BITMAP_COUNT) return static_cast<IconId>(ICON_BITMAP_BASE + index);
    index -= ICON_BITMAP_COUNT;
    if (index >= GLYPH_PICKER_COUNT) return IconId::NONE;
    uint16_t code = index + 1;              // 0x01 first
    if (code >= GLYPH_EMPTY_SPACE) ++code;  // the space is skipped
    return glyphIcon(static_cast<uint8_t>(code));
}

uint16_t iconPickerIndex(IconId id) {
    if (bitmapEntry(id)) return static_cast<uint16_t>(id) - ICON_BITMAP_BASE;
    if (!iconIsGlyph(id)) return 0;
    uint16_t code = static_cast<uint16_t>(id);
    if (code > GLYPH_EMPTY_SPACE) --code;
    return ICON_BITMAP_COUNT + code - 1;
}

bool parseIconBitmap(const char* hex, size_t len, uint8_t* out) {
    if (!hex || !out || len != ICON_HEX_LEN) return false;
    uint8_t bytes[ICON_BYTES];
    for (size_t i = 0; i < ICON_BYTES; ++i) {
        const int hi = hexValue(hex[2 * i]);
        const int lo = hexValue(hex[2 * i + 1]);
        if (hi < 0 || lo < 0) return false;
        bytes[i] = static_cast<uint8_t>(hi << 4 | lo);
    }
    std::memcpy(out, bytes, ICON_BYTES);
    return true;
}

} // namespace cdc::ui
