/**
 * \file AltText.cpp
 * \brief The tables of the glyphs and text markers that show a state, with
 *        the i18n keys of their speech output text.
 */

#include "cdc_ui/AltText.h"
#include "cdc_ui/I18n.h"

#include <cstring>

namespace cdc::ui {

namespace {

struct GlyphAlt {
    uint8_t glyph;
    const char* key;
};

/// List icons with a meaning.
constexpr GlyphAlt GLYPH_ALTS[] = {
    {GLYPH_ERROR, "core.a11y_alt_error"},
    {GLYPH_FAVORITE, "core.a11y_alt_favorite"},
    {GLYPH_WARNING, "core.a11y_alt_warning"},
    {GLYPH_ACTIVE, "core.a11y_alt_active"},
    {GLYPH_INSTALLED, "core.a11y_alt_installed"},
};

struct MarkerAlt {
    const char* marker;  ///< CP437 as drawn.
    const char* key;
};

/// State markers drawn in labels: checkboxes, service and module states.
constexpr MarkerAlt MARKER_ALTS[] = {
    {"[x]", "core.a11y_alt_checked"},
    {"[X]", "core.a11y_alt_checked"},
    {"[ ]", "core.a11y_alt_unchecked"},
    {"[ON]", "core.on"},
    {"[OFF]", "core.off"},
    {"[SUSP]", "core.a11y_alt_suspended"},
    {"[--]", "core.inactive"},
    {"[FAIL]", "core.a11y_alt_error"},
};

}  // namespace

const char* glyphAlt(uint8_t glyph) {
    for (const GlyphAlt& e : GLYPH_ALTS) {
        if (e.glyph == glyph) return tr(e.key);
    }
    return nullptr;
}

const char* markerAlt(const char* text, size_t len, size_t* markerLen) {
    for (const MarkerAlt& e : MARKER_ALTS) {
        const size_t n = strlen(e.marker);
        if (n <= len && strncmp(text, e.marker, n) == 0) {
            if (markerLen) *markerLen = n;
            return tr(e.key);
        }
    }
    return nullptr;
}

}  // namespace cdc::ui
