/**
 * \file ListNavCommand.h
 * \brief The LISTNAV shell command: the list navigation (cdc_ui/ListNav.h).
 */

#pragma once

namespace cdc::serial {

/// Reply of the A11Y and LISTNAV commands when a setting could not be stored.
inline constexpr const char* MSG_NOT_STORED = "ERROR: setting not stored\r\n";

/** \brief Registers LISTNAV [SCROLL|NUMBERS]. */
void registerListNavCommand();

/** \brief Prints the list navigation in effect to the console of the running command. */
void printListNav();

}  // namespace cdc::serial
