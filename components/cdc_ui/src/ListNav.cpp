/**
 * \file ListNav.cpp
 * \brief The list navigation setting.
 */

#include "cdc_ui/ListNav.h"
#include "cdc_ui/A11ySetting.h"
#include "cdc_ui/ViewStack.h"
#include "cdc_core/NvsU8Setting.h"

#include <strings.h>

namespace cdc::ui {

static core::NvsU8Setting s_setting{a11y::NVS_NAMESPACE, "list_nav"};

/// Names of the list navigations, indexed by ListNav.
static constexpr const char* NAMES[] = {"scroll", "numbers"};

ListNav listNav() {
    return s_setting.value() == static_cast<uint8_t>(ListNav::NUMBERS) ? ListNav::NUMBERS : ListNav::SCROLL;
}

void loadListNav() { s_setting.load(static_cast<uint8_t>(ListNav::SCROLL)); }

bool setListNav(ListNav mode) {
    if (mode == listNav()) return true;
    if (!s_setting.storeIfChanged(static_cast<uint8_t>(mode))) return false;
    ViewStack::instance().listNavChanged();
    return true;
}

const char* listNavName(ListNav mode) { return NAMES[static_cast<uint8_t>(mode)]; }

bool parseListNav(const char* name, ListNav* mode) {
    for (uint8_t i = 0; name && i < sizeof(NAMES) / sizeof(NAMES[0]); ++i) {
        if (strcasecmp(name, NAMES[i]) == 0) {
            *mode = static_cast<ListNav>(i);
            return true;
        }
    }
    return false;
}

}  // namespace cdc::ui
