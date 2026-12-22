/**
 * \file
 * \brief What a view with list navigation NUMBERS links against, for a host
 *        test: NumberEntry.cpp, a list navigation the test switches
 *        (g_listNav), an announcer that records the last line (g_announced)
 *        and counts the FOCUS repeats (g_focusRepeats),
 *        the English I18n of A11yI18n.h and no keypad.
 */
#pragma once

#include "../../../components/cdc_views/src/NumberEntry.cpp"
#include "A11yI18n.h"
#include "cdc_hal/IKeypad.h"
#include "cdc_ui/ListNav.h"

#include <string>

namespace cdc::ui {

ListNav g_listNav = ListNav::SCROLL;
std::string g_announced;
int g_focusRepeats = 0;

ListNav listNav() { return g_listNav; }

A11yAnnouncer& A11yAnnouncer::instance() {
    static A11yAnnouncer announcer;
    return announcer;
}

void A11yAnnouncer::announce(const char* line, const IView*) { g_announced = line ? line : ""; }
void A11yAnnouncer::repeatFocus() { ++g_focusRepeats; }

}  // namespace cdc::ui

namespace cdc::hal {
IKeypad* getKeypadInstance() { return nullptr; }
}  // namespace cdc::hal
