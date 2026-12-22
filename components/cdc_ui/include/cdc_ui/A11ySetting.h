/**
 * \file A11ySetting.h
 * \brief The speech output setting (`a11y_out`), the Bluetooth links it
 *        needs and the registration of its BLE transport.
 *
 * Only the shell (A11Y, serial_cmd/A11yOutput.h) switches the speech output;
 * the GUI reads the setting so that Bluetooth stays on while the speech
 * output uses it, and the BLE serial module registers the transport that
 * sends the announcements to its bonded host.
 */

#pragma once

#include <cstdint>

namespace cdc::ui::a11y {

/// NVS namespace of the speech output and list navigation settings.
inline constexpr const char* NVS_NAMESPACE = "a11y";

/// Transports of the persistent speech output (`a11y_out`).
inline constexpr uint8_t OUT_USB = 0x01;
inline constexpr uint8_t OUT_BLE = 0x02;
inline constexpr uint8_t OUT_KBD = 0x04;
inline constexpr uint8_t OUT_TRANSPORTS = OUT_USB | OUT_BLE | OUT_KBD;
/// Bit of the stored setting: the speech output is on.
inline constexpr uint8_t OUT_ON = 0x80;
/// Transports the Bluetooth emergency off pauses (pauseBluetooth()).
inline constexpr uint8_t OUT_BLUETOOTH_PAUSED = OUT_BLE | OUT_KBD;

/// Bluetooth links the speech output keeps to its bonded host, bits of linkNeeds().
inline constexpr uint8_t LINK_NUS = 0x01;  ///< BLE console (BLE serial), transport BLE
inline constexpr uint8_t LINK_HID = 0x02;  ///< BLE keyboard, transport KBD without a USB keyboard

/** \brief Module that carries LINK_NUS. */
inline constexpr const char* NUS_MODULE = "mod_ble_serial";
/** \brief Module that carries LINK_HID. */
inline constexpr const char* HID_MODULE = "mod_blehid";

/**
 * \brief Bluetooth links the speech output needs.
 * \param on Speech output on.
 * \param transports OUT_* bits of the speech output.
 * \param wiredKeyboard A USB keyboard is provided; KBD then types over USB.
 * \return LINK_* bits.
 */
constexpr uint8_t linkNeeds(bool on, uint8_t transports, bool wiredKeyboard) {
    if (!on) return 0;
    return static_cast<uint8_t>(((transports & OUT_BLE) ? LINK_NUS : 0) |
                                (((transports & OUT_KBD) && !wiredKeyboard) ? LINK_HID : 0));
}

/** \brief Loads `a11y_out`; without a stored value the speech output is off. */
void loadSetting();

/** \brief The setting: OUT_ON and the OUT_* transports. */
uint8_t setting();

/** \brief Whether the speech output is on. */
inline bool outputOn() { return (setting() & OUT_ON) != 0; }

/**
 * \brief The Bluetooth emergency off of the menu: pauses the transports of
 *        OUT_BLUETOOTH_PAUSED until the next reboot, so Bluetooth may go off.
 *        The stored setting stays.
 */
void pauseBluetooth();

/** \brief Whether pauseBluetooth() paused the Bluetooth transports. */
bool bluetoothPaused();

/**
 * \brief Whether the speech output is on and includes \p transport (an OUT_*
 *        bit) and the transport is not paused by pauseBluetooth().
 */
inline bool outputUses(uint8_t transport) {
    if (bluetoothPaused()) transport &= static_cast<uint8_t>(~OUT_BLUETOOTH_PAUSED);
    return outputOn() && (setting() & transport) != 0;
}

/**
 * \brief Stores the setting; NVS is written only on a change.
 * \param value OUT_ON and the OUT_* transports.
 * \return false if it could not be stored; the setting then stays as it was.
 */
bool storeSetting(uint8_t value);

/** \brief Whether a USB keyboard is provided; KBD then types over USB. */
bool wiredKeyboard();

/**
 * \brief Bluetooth links the speech output needs now (linkNeeds() of the
 *        setting), none while pauseBluetooth() paused them. While any is
 *        needed, Bluetooth stays on: the Bluetooth switch offers only the
 *        emergency off and `BLE OFF` refuses.
 * \return LINK_* bits.
 */
uint8_t bluetoothLinks();

/**
 * \brief Whether stopping a module would cut a link the speech output needs.
 * \param moduleName Module name, e.g. NUS_MODULE.
 */
bool needsModule(const char* moduleName);

/**
 * \brief Sends announcement lines to a secure, bonded BLE console subscriber
 *        while no console peer is bound.
 * \param lines UTF-8 lines as the console shows them, each ending in CR LF.
 */
using BleAnnouncer = void (*)(const char* lines);

/**
 * \brief Registers the BLE announcer of the BLE serial module. The speech
 *        output calls it for every announcement while it includes BLE.
 * \param announcer Announcer, or nullptr to remove it.
 */
void setBleAnnouncer(BleAnnouncer announcer);

/** \brief The registered BLE announcer, nullptr for none. */
BleAnnouncer bleAnnouncer();

}  // namespace cdc::ui::a11y
