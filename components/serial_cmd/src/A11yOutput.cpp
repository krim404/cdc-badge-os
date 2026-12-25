/**
 * \file A11yOutput.cpp
 * \brief Speech output delivery and the A11Y shell command.
 */

#include "serial_cmd/A11yOutput.h"
#include "A11yKeyboard.h"
#include "ListNavCommand.h"
#include "serial_cmd/Console.h"
#include "serial_cmd/ICommandRegistry.h"
#include "serial_cmd/SerialCmd.h"
#include "serial_cmd/SubCommand.h"
#include "cdc_core/EventBus.h"
#include "cdc_core/IKeyboardProvider.h"
#include "cdc_core/ModuleRegistry.h"
#include "cdc_core/ServiceRegistry.h"
#include "cdc_core/StringUtils.h"
#include "cdc_core/WipedPsram.h"
#include "cdc_hal/IBluetoothController.h"
#include "cdc_core/Cp437.h"
#include "cdc_ui/A11yAnnouncer.h"
#include "cdc_ui/A11ySetting.h"
#include "cdc_ui/A11yStatus.h"
#include "cdc_log.h"
#include "mbedtls/platform_util.h"

#include <cstring>
#include <strings.h>

static const char* TAG = "A11Y";

namespace cdc::serial::a11y {

using ui::A11yAnnouncer;
using ui::a11y::LINK_HID;
using ui::a11y::LINK_NUS;
using ui::a11y::NUS_MODULE;
using ui::a11y::OUT_BLE;
using ui::a11y::OUT_KBD;
using ui::a11y::OUT_ON;
using ui::a11y::OUT_TRANSPORTS;
using ui::a11y::OUT_USB;
using ui::a11y::outputOn;
using ui::a11y::outputUses;
using ui::a11y::setting;

/// Console transports in the order announcements are printed.
static constexpr uint8_t CONSOLE_ROUTES[] = {CONSOLE_ROUTE_USB, CONSOLE_ROUTE_HOOK, CONSOLE_ROUTE_UART};
/// Longest A11Y argument word.
static constexpr size_t WORD_LEN = 8;

/** \brief A transport of the speech output and its name in the shell. */
struct Transport {
    uint8_t bit;
    const char* name;
};
static constexpr Transport TRANSPORTS[] = {{OUT_USB, "USB"}, {OUT_BLE, "BLE"}, {OUT_KBD, "KBD"}};
/// Bytes of the transport names transportNames() writes, terminator included.
static constexpr size_t TRANSPORT_NAMES_LEN = sizeof("USB BLE KBD");
static constexpr const char* USAGE_ON = "Usage: A11Y ON [USB] [BLE] [KBD]\r\n";
static constexpr const char* MSG_NEEDS_PIN = "ERROR: Set a badge PIN, then log in with AUTH <pin>\r\n";
/// End of every printed line.
static constexpr char LINE_END[] = "\r\n";
/// Bytes of the printed lines of one announcement: each line gains
/// ANNOUNCE_LINE_START and a carriage return.
static constexpr size_t FRAMED_CAP = 2 * A11yAnnouncer::TEXT_CAP;

/** \brief Text of the output, allocated while the announcer runs or A11Y SHOW prints. */
struct OutputTexts {
    char text[A11yAnnouncer::TEXT_CAP];  ///< Announcements taken from the announcer, UTF-8 lines.
    char framed[FRAMED_CAP];             ///< The same lines as consoles and BLE print them.
};

static core::WipedPsramPtr<OutputTexts> s_texts;
/// Consoles whose live output is on (CONSOLE_ROUTE_* bits).
static uint8_t s_liveRoutes = 0;

/// keepLinks() runs at the next poll(): set at startup, on a setting change,
/// after a full wake from light sleep and after every disconnect.
static bool s_keepLinksPending = false;

/// USB keyboard provided at the last poll() while the speech output includes KBD.
static bool s_wiredKeyboard = false;
/// Bluetooth transports paused at the last poll() (ui::a11y::pauseBluetooth()).
static bool s_bluetoothPaused = false;

/** \brief Whether a module runs. */
static bool moduleRuns(const char* name) {
    auto& reg = core::ModuleRegistry::instance();
    const int index = reg.findModuleIndex(name);
    const core::IModule* module = index >= 0 ? reg.getModuleAt(static_cast<uint8_t>(index)) : nullptr;
    return module && module->getState() == core::ServiceState::STARTED;
}

/**
 * \brief Switches Bluetooth on for the links the speech output needs and
 *        keeps the BLE keyboard reachable for its host while that host is
 *        not connected (IKeyboardProvider::keepReachable()): once a host is
 *        bonded the badge no longer presents itself as a keyboard, a new
 *        host finds it only after BLEHID START or the menu. Advertising then
 *        runs while the badge is awake.
 */
static void keepLinks() {
    const uint8_t links = ui::a11y::bluetoothLinks();
    if (links == 0) return;
    hal::IBluetoothController* ble = hal::getBluetoothControllerInstance();
    if (!ble) return;
    if (!ble->isEnabled() && !ble->enable()) {
        LOG_W(TAG, "Bluetooth not switched on");
        return;
    }
    if (!(links & LINK_HID)) return;
    core::IKeyboardProvider* kb =
        core::ServiceRegistry::instance().request<core::IKeyboardProvider>(core::ServiceType::KEYBOARD);
    if (kb && !kb->isConnected() && !kb->keepReachable()) LOG_W(TAG, "BLE keyboard not advertised");
}

static void onLinkEvent(const core::Event& event) {
    (void)event;
    s_keepLinksPending = true;
}

/** \brief Console transports of the persistent output. */
static uint8_t streamRoutes() {
    return (outputUses(OUT_USB) ? CONSOLE_ROUTE_USB : 0) | (outputUses(OUT_BLE) ? CONSOLE_ROUTE_HOOK : 0);
}

/**
 * \brief Mutes the log on the stream transports, allocates or frees the
 *        output text and switches the announcer and the keyboard transport.
 */
static void apply() {
    log_set_muted_routes(streamRoutes());
    const bool wanted = outputOn() || s_liveRoutes != 0;
    if (!wanted) {
        s_texts.reset();
    } else if (!s_texts) {
        s_texts = core::wipedPsramAlloc<OutputTexts>();
        if (!s_texts) LOG_E(TAG, "No memory for the speech output");
    }
    A11yAnnouncer::instance().setEnabled(wanted && s_texts);
    if (!outputUses(OUT_KBD)) stopKeyboard();
    s_keepLinksPending = true;
}

/** \brief Stores and applies the setting; NVS is written only on a change. */
static bool saveSetting(uint8_t value) {
    if (!ui::a11y::storeSetting(value)) return false;
    apply();
    return true;
}

/**
 * \brief Writes each line of \p text as \p prefix, the line and CR LF; the
 *        first line that does not fit ends the output.
 * \return Bytes written without the terminator.
 */
static size_t frameLines(const char* text, const char* prefix, char* out, size_t cap) {
    const size_t prefixLen = strlen(prefix);
    const size_t endLen = sizeof(LINE_END) - 1;
    size_t len = 0;
    out[0] = '\0';
    core::forEachLine(text, [&](const char* line, size_t n) {
        if (len + prefixLen + n + endLen >= cap) return false;
        std::memcpy(out + len, prefix, prefixLen);
        std::memcpy(out + len + prefixLen, line, n);
        std::memcpy(out + len + prefixLen + n, LINE_END, endLen);
        len += prefixLen + n + endLen;
        out[len] = '\0';
        return true;
    });
    return len;
}

/** \brief Prints the FULL description of the current top layer to the running command's console. */
static void printCurrentView() {
    const bool temporary = !s_texts;
    if (temporary) s_texts = core::wipedPsramAlloc<OutputTexts>();
    if (!s_texts) {
        Console::print("ERROR: no memory\r\n");
        return;
    }
    if (A11yAnnouncer::instance().show(s_texts->text, sizeof(s_texts->text)) == 0) {
        Console::print("ERROR: no view\r\n");
    } else {
        frameLines(s_texts->text, "", s_texts->framed, sizeof(s_texts->framed));
        Console::print(s_texts->framed);
    }
    mbedtls_platform_zeroize(s_texts.get(), sizeof(OutputTexts));
    if (temporary) s_texts.reset();
}

void poll() {
    A11yAnnouncer& announcer = A11yAnnouncer::instance();
    announcer.sync();
    if (outputUses(OUT_KBD)) {
        const bool wired = ui::a11y::wiredKeyboard();
        if (s_wiredKeyboard && !wired) s_keepLinksPending = true;
        s_wiredKeyboard = wired;
    }
    if (s_keepLinksPending) {
        s_keepLinksPending = false;
        keepLinks();
    }
    const uint8_t live = s_liveRoutes & SerialCmd::sessionRoutes();
    if (live != s_liveRoutes || ui::a11y::bluetoothPaused() != s_bluetoothPaused) {
        s_liveRoutes = live;
        s_bluetoothPaused = ui::a11y::bluetoothPaused();
        apply();
    }
    if (!s_texts || announcer.take(s_texts->text, sizeof(s_texts->text)) == 0) return;
    const uint8_t routes = streamRoutes() | s_liveRoutes;
    const ui::a11y::BleAnnouncer ble = outputUses(OUT_BLE) ? ui::a11y::bleAnnouncer() : nullptr;
    if (routes || ble) {
        frameLines(s_texts->text, ANNOUNCE_LINE_START, s_texts->framed, sizeof(s_texts->framed));
        for (const uint8_t route : CONSOLE_ROUTES) {
            if (routes & route) SerialCmd::printAbovePrompt(route, s_texts->framed);
        }
        if (ble) ble(s_texts->framed);
    }
    if (outputUses(OUT_KBD)) typeAnnouncement(s_texts->text);
    mbedtls_platform_zeroize(s_texts.get(), sizeof(OutputTexts));
}

// ---------------------------------------------------------------------------
// A11Y command
// ---------------------------------------------------------------------------

/** \brief Writes the names of the transport bits, e.g. "USB KBD", or "-" for none. */
static void transportNames(uint8_t bits, char (&out)[TRANSPORT_NAMES_LEN]) {
    size_t n = 0;
    out[0] = '\0';
    for (const Transport& t : TRANSPORTS) {
        if (bits & t.bit) n += snprintf(out + n, sizeof(out) - n, "%s%s", n ? " " : "", t.name);
    }
    if (n == 0) snprintf(out, sizeof(out), "-");
}

/** \brief A11Y: switches the live output of this console. */
static void toggleLive() {
    const uint8_t route = SerialCmd::currentRoute();
    s_liveRoutes ^= route;
    const bool on = (s_liveRoutes & route) != 0;
    Console::printf("OK: live output %s\r\n", on ? "on" : "off");
    if (!on) {
        apply();
        return;
    }
    if (A11yAnnouncer::instance().enabled()) {
        printCurrentView();
    } else {
        apply();
    }
}

/** \brief A11Y SHOW: prints the current view once. */
static void cmdShow(const char* args) {
    (void)args;
    printCurrentView();
}

/** \brief A11Y ON [USB] [BLE] [KBD]: persistent output on the listed transports. */
static void cmdOn(const char* args) {
    uint8_t transports = 0;
    char word[WORD_LEN];
    const char* p = args;
    while ((p = core::nextToken(p, word, sizeof(word))) && word[0]) {
        const Transport* match = nullptr;
        for (const Transport& t : TRANSPORTS) {
            if (strcasecmp(word, t.name) == 0) match = &t;
        }
        if (!match) break;
        transports |= match->bit;
    }
    if (!p || word[0]) {
        Console::print(USAGE_ON);
        return;
    }
    if (!SerialCmd::sessionHasPin()) {
        Console::print(MSG_NEEDS_PIN);
        return;
    }
    const uint8_t stored = setting() & OUT_TRANSPORTS;
    if (transports == 0) transports = stored ? stored : OUT_KBD;
    const bool wasOn = outputOn();
    if (!saveSetting(OUT_ON | transports)) {
        Console::print(MSG_NOT_STORED);
        return;
    }
    char names[TRANSPORT_NAMES_LEN];
    transportNames(transports, names);
    Console::printf("OK: speech output on: %s\r\n", names);
    if ((transports & OUT_BLE) && !moduleRuns(NUS_MODULE)) {
        Console::print("NOTE: BLE serial is off, the BLE transport needs it on\r\n");
    }
    if (wasOn || s_liveRoutes) A11yAnnouncer::instance().repeat();
}

/** \brief A11Y OFF: persistent output off, the transports stay stored. */
static void cmdOff(const char* args) {
    (void)args;
    if (!saveSetting(setting() & OUT_TRANSPORTS)) {
        Console::print(MSG_NOT_STORED);
        return;
    }
    Console::print("OK: speech output off\r\n");
}

/** \brief Whether a bonded host is connected. */
static bool bondedHostConnected(const hal::IBluetoothController& ble) {
    hal::BleBondInfo bonds[hal::IBluetoothController::MAX_BONDED_DEVICES];
    const uint8_t count = ble.getBondedDevices(bonds, hal::IBluetoothController::MAX_BONDED_DEVICES);
    for (uint8_t i = 0; i < count; ++i) {
        if (bonds[i].connected) return true;
    }
    return false;
}

/** \brief Prints the state of Bluetooth and of the BLE serial for the links of the stored transports. */
static void printBluetoothState(uint8_t links) {
    const hal::IBluetoothController* ble = hal::getBluetoothControllerInstance();
    if (!ble || !ble->isEnabled()) {
        Console::print("Bluetooth: off\r\n");
    } else {
        Console::printf("Bluetooth: on, %s, bonded host %s\r\n",
                        ble->isAdvertising() ? "advertising" : "not advertising",
                        bondedHostConnected(*ble) ? "connected" : "not connected");
    }
    if (links & LINK_NUS) Console::printf("BLE serial: %s\r\n", moduleRuns(NUS_MODULE) ? "on" : "off");
}

/**
 * \brief A11Y INFO: persistent output and its pauses, live output of this
 *        console, Bluetooth, keyboard, list navigation and the status line.
 */
static void cmdInfo(const char* args) {
    (void)args;
    char names[TRANSPORT_NAMES_LEN];
    transportNames(setting() & OUT_TRANSPORTS, names);
    Console::printf("Speech output: %s (%s)\r\n", outputOn() ? "on" : "off", names);
    if (ui::a11y::bluetoothPaused()) {
        Console::print("Paused until restart: BLE and KBD (Bluetooth emergency off)\r\n");
    }
    if (keyboardPaused()) Console::print("Paused after auto-type: KBD, long press 5 resumes\r\n");
    Console::printf("Live output on this console: %s\r\n",
                    (s_liveRoutes & SerialCmd::currentRoute()) ? "on" : "off");
    const bool wired = ui::a11y::wiredKeyboard();
    const uint8_t links = ui::a11y::linkNeeds(true, setting() & OUT_TRANSPORTS, wired);
    if (links) printBluetoothState(links);
    core::IKeyboardProvider* kb = core::getKeyboard();
    if (!kb) {
        Console::print("Keyboard: none\r\n");
    } else {
        Console::printf("Keyboard: %s (%s)\r\n", kb->isConnected() ? "connected" : "not connected",
                        wired ? "USB" : "BLE");
    }
    printListNav();
    char status[ui::a11y::STATUS_LINE_CAP];
    ui::a11y::statusLine(status, sizeof(status));
    Console::printf("Status: %s\r\n", core::cp437::toUtf8(status).c_str());
}

static const SubCommand kA11ySubs[] = {
    {"SHOW", "",                  "Print the current view once", cmdShow},
    {"ON",   "[USB] [BLE] [KBD]", "Speech output on, stored (no list: the stored transports, else KBD)", cmdOn},
    {"OFF",  "",                  "Speech output off, transports stay stored", cmdOff},
    {"INFO", "",                  "Speech output and its pauses, live output of this console, Bluetooth, keyboard, list navigation and status", cmdInfo},
    {nullptr, nullptr, nullptr, nullptr},
};

static void cmdA11y(const char* args) {
    if (!args || !*core::skipSpaces(args)) {
        toggleLive();
        return;
    }
    dispatchSubCommand("A11Y", args, kA11ySubs);
}

void init() {
    initKeyboard();
    ui::a11y::loadSetting();
    if (core::EventBus::instance().subscribe(
            onLinkEvent, core::EventBus::eventMask(core::EventType::SYSTEM_WAKE) |
                             core::EventBus::eventMask(core::EventType::BLE_DISCONNECTED)) == 0) {
        LOG_E(TAG, "No EventBus slot: Bluetooth link not kept after wake and disconnect");
    }
    if (!getCommandRegistry().registerCommand(
            {"A11Y", "Speech output: A11Y toggles live output on this console; SHOW/ON/OFF/INFO",
             cmdA11y, "a11y", true, kA11ySubs})) {
        LOG_W(TAG, "A11Y command not registered");
    }
    registerListNavCommand();
    apply();
}

}  // namespace cdc::serial::a11y
