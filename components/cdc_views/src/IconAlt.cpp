/**
 * \file
 * \brief Speech output texts of icons and list entry icons.
 */

#include "cdc_views/Icons.h"
#include "cdc_views/ListView.h"
#include "cdc_ui/I18n.h"

#include <cstring>
#include <strings.h>

namespace cdc::ui {

namespace {

/** \brief True if \p label ends in the on or off word of a switch label, e.g. "Bluetooth: on". */
bool statesOnOff(const char* label) {
    const char* space = label ? std::strrchr(label, ' ') : nullptr;
    if (!space || space == label || space[-1] != ':') return false;
    return strcasecmp(space + 1, tr("core.a11y_label_on")) == 0 ||
           strcasecmp(space + 1, tr("core.a11y_label_off")) == 0;
}

}  // namespace

const char* iconAlt(IconId id) {
    const auto code = static_cast<uint16_t>(id);
    return code < ICON_BITMAP_BASE ? glyphAlt(static_cast<uint8_t>(code)) : nullptr;
}

const char* itemAlt(const ListItem& item) {
    if (item.alt) return item.alt;
    if (!item.icon) return nullptr;
    if (item.iconDisabled) return tr("core.a11y_alt_disabled");
    if (item.icon == GLYPH_ACTIVE && statesOnOff(item.label)) return nullptr;
    return iconAlt(glyphIcon(item.icon));
}

}  // namespace cdc::ui
