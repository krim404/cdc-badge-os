/**
 * \file A11yOutput.h
 * \brief Speech output delivery: the A11Y and LISTNAV shell commands and the
 *        transports that carry the announcements.
 *
 * Announcements (cdc_ui A11yAnnouncer) go above the shell prompt of USB CDC
 * and of the BLE console (bonded, encrypted peers only), are typed through
 * the keyboard provider (KBD), and are printed on every console whose live
 * output is on. Only the shell switches any of this (the `a11y_out` setting,
 * cdc_ui/A11ySetting.h); no GUI path does.
 *
 * While the speech output uses a Bluetooth link (ui::a11y::linkNeeds()), the
 * badge keeps Bluetooth on and, whenever it is awake and the bonded host is
 * not connected, advertises for it: at startup, after every full wake from
 * light sleep and after every disconnect it switches Bluetooth on again and
 * makes the BLE keyboard discoverable again for LINK_HID. Sleep is unchanged.
 */

#pragma once

namespace cdc::serial::a11y {

/// Start of every announcement line on a console: carriage return and ANSI
/// "erase to end of line", which erases the prompt and marks the line.
inline constexpr const char* ANNOUNCE_LINE_START = "\r\x1b[K";

/** \brief Loads `a11y_out`, registers the A11Y and LISTNAV commands and applies the setting. */
void init();

/**
 * \brief Delivers the waiting announcements and ends the live output of
 *        consoles whose session ended. Called by SerialCmd::process() while
 *        no command waits for a result.
 */
void poll();

}  // namespace cdc::serial::a11y
