/**
 * \file ListNavCommand.cpp
 * \brief The LISTNAV shell command: the list navigation (cdc_ui/ListNav.h).
 */

#include "ListNavCommand.h"
#include "serial_cmd/Console.h"
#include "serial_cmd/ICommandRegistry.h"
#include "cdc_core/StringUtils.h"
#include "cdc_ui/ListNav.h"
#include "cdc_log.h"

static const char* TAG = "LISTNAV";

namespace cdc::serial {

/// Longest LISTNAV argument word.
static constexpr size_t WORD_LEN = 8;
static constexpr const char* USAGE = "Usage: LISTNAV [SCROLL|NUMBERS]\r\n";

void printListNav() { Console::printf("List navigation: %s\r\n", ui::listNavName(ui::listNav())); }

/** \brief LISTNAV [SCROLL|NUMBERS]: sets the list navigation, without argument prints it. */
static void cmdListNav(const char* args) {
    char word[WORD_LEN];
    const char* rest = core::nextToken(args ? args : "", word, sizeof(word));
    if (rest && !word[0]) {
        printListNav();
        return;
    }
    ui::ListNav mode;
    if (!rest || !ui::parseListNav(word, &mode)) {
        Console::print(USAGE);
        return;
    }
    if (!ui::setListNav(mode)) {
        Console::print(MSG_NOT_STORED);
        return;
    }
    Console::printf("OK: list navigation %s\r\n", ui::listNavName(mode));
}

void registerListNavCommand() {
    if (!getCommandRegistry().registerCommand(
            {"LISTNAV", "List navigation: SCROLL (2/8) or NUMBERS (entries by number); no argument prints it",
             cmdListNav, "a11y", true})) {
        LOG_W(TAG, "LISTNAV command not registered");
    }
}

}  // namespace cdc::serial
