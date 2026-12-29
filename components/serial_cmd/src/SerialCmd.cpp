/**
 * Serial Command Processor Implementation
 * Handles input buffering, line editing, and command dispatch
 */

#include "serial_cmd/SerialCmd.h"
#include "serial_cmd/Console.h"
#include "serial_cmd/ICommandRegistry.h"
#include "serial_cmd/A11yOutput.h"
#include "serial_cmd/LineEditor.h"
#include "serial_cmd/SubCommand.h"
#include "cdc_core/feature_flags.h"
#include "cdc_core/feedback_report.h"
#include "cdc_core/Cp437.h"
#include "cdc_core/StringUtils.h"
#include "cdc_core/EventBus.h"
#include "cdc_core/ModuleRegistry.h"
#include "cdc_core/UsbManager.h"
#include "cdc_core/UsbServiceManager.h"
#include "cdc_core/UsbKeepUnlocked.h"
#include "cdc_core/PinManager.h"
#include "cdc_core/TropicSlotMap.h"
#include "cdc_core/TropicStorage.h"
#include "cdc_core/FactoryReset.h"
#include "cdc_core/KeyStore.h"
#include "cdc_core/SystemLock.h"
#include "cdc_core/CpuStats.h"
#include "cdc_hal/IKeypad.h"
#include "cdc_hal/ISecureElement.h"
#include "cdc_hal/IWifiController.h"
#include "cdc_hal/IPowerManager.h"
#include "cdc_hal/IRtc.h"
#include "cdc_os_ui/AppUi.h"
#include "cdc_os_ui/WifiHandlers.h"
#include "cdc_os_ui/FirmwareCheck.h"
#include "cdc_os_ui/SettingsHandlers.h"
#include "cdc_log.h"
#include "cdc_views/ConfirmView.h"
#include "cdc_views/RenderHelpers.h"
#include "cdc_views/T9InputView.h"
#include "cdc_ui/I18n.h"
#include "cdc_ui/ViewStack.h"
#include "plugin_manager/host_api.h"
#include "tropic_slot_map.h"
#include "usb_badge/usb_cdc.h"
#include "esp_timer.h"
#include "esp_attr.h"
#include "esp_efuse.h"
#include "esp_secure_boot.h"
#include "nvs_flash.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "esp_memory_utils.h"
#include "mbedtls/platform_util.h"
#include <algorithm>
#include <atomic>
#include <iterator>
#include <cstring>
#include <strings.h>
#include <cctype>
#include <cstdlib>
#include <sys/time.h>
#include <time.h>

static const char* TAG = "SERIAL";

namespace cdc::serial {

/**
 * \brief Internal constants used by serial command processing.
 */

static constexpr size_t HISTORY_MAX = 10;
static constexpr size_t HEX_DUMP_WIDTH = 16;
static constexpr size_t NVS_KEY_MAX_LEN = 15;
static constexpr size_t NVS_NAMESPACE_MAX_LEN = 15;
static constexpr int YEAR_MIN = 2020;
static constexpr int YEAR_MAX = 2100;

static bool s_initialized = false;

/**
 * \brief Line editing state of one console input transport.
 */
struct InputTransport {
    LineEditor line;
    size_t historyPos = 0;  // history entries stepped back with arrow up
};

/**
 * \brief Console input transports, each with its own line: USB CDC, console
 *        input hook (e.g. BLE), UART0.
 */
static constexpr uint8_t TRANSPORT_ROUTES[] = {CONSOLE_ROUTE_USB, CONSOLE_ROUTE_HOOK, CONSOLE_ROUTE_UART};
static constexpr size_t TRANSPORT_COUNT = sizeof(TRANSPORT_ROUTES);
static InputTransport s_transports[TRANSPORT_COUNT];

/**
 * \brief Number of input transports with their own session: 0 = USB/UART, 1 = console input hook (e.g. BLE).
 */
static constexpr size_t SESSION_COUNT = 2;

/**
 * \brief Command history ring buffer of one transport's session.
 *
 * Filled and readable only while that session is authenticated, wiped when
 * the session ends. Lines whose command carries a secret are never stored.
 */
struct CommandHistory {
    char lines[HISTORY_MAX][SerialCmd::CMD_BUFFER_SIZE];
    size_t count;
    size_t head;
};
EXT_RAM_BSS_ATTR static CommandHistory s_history[SESSION_COUNT];

/**
 * \brief Optional callbacks injected by higher-level modules.
 */
static TextChangeCallback s_textCallback = nullptr;
static TimeChangeCallback s_timeCallback = nullptr;

/**
 * \brief Per-transport session authentication state (USB/UART and the
 *        console input hook, e.g. BLE). A session opened on one transport never
 *        authorises commands arriving on the other. Locking the badge and a
 *        new badge PIN end every session; USB suspend, disconnect and closing
 *        the serial port end the USB/UART session, the disconnect of the BLE
 *        console peer the hook session.
 */
struct AuthSession {
    bool authenticated = false;
    uint64_t timestamp = 0;
    uint32_t pinChanges = 0;  ///< PinManager::badgePinChangeCount() at login; another count ends the session.
    bool withPin = false;     ///< Login proved the badge PIN; false for the bare AUTH of a badge without a PIN.
};
static AuthSession s_auth[SESSION_COUNT];
/**
 * \brief CONSOLE_ROUTE_* bits of the transports whose session end was
 *        requested and is not applied yet. Written from any task.
 */
static std::atomic<uint8_t> s_endRequested{0};
static uint8_t s_inputSource = 0;  // index into s_auth: 0 = USB/UART, 1 = hook
static uint8_t s_inputRoute = CONSOLE_ROUTE_USB;  // CONSOLE_ROUTE_* bit of the transport being processed

/**
 * \brief Rest of a command that waits for a result without blocking the main
 *        loop. Called once per \ref cdc::serial::SerialCmd::process with the
 *        output routed to the command's transport; returns `true` once the
 *        command has printed its last line.
 */
using CommandContinuation = bool (*)();
static CommandContinuation s_continuation = nullptr;
static uint8_t s_continuationRoute = CONSOLE_ROUTE_USB;  // CONSOLE_ROUTE_* bits of the waiting command's transport

/**
 * \brief Lets the running command finish on later main-loop iterations. Until
 *        \p rest returns `true`, no further input is read and no prompt shown.
 * \param rest Continuation of the running command.
 */
static void continueCommand(CommandContinuation rest) {
    s_continuation = rest;
    s_continuationRoute = s_inputRoute;
}

/**
 * \brief Makes a transport the one whose input is being processed.
 * \param route CONSOLE_ROUTE_* bit of the transport.
 */
static void selectInput(uint8_t route) {
    s_inputRoute = route;
    s_inputSource = (route == CONSOLE_ROUTE_HOOK) ? 1 : 0;
}

/**
 * \brief Runs the pending continuation once; shows the prompt when it ends.
 * \return `true` if no command is waiting any more.
 */
static bool runContinuation() {
    selectInput(s_continuationRoute);
    console_set_output_route(s_continuationRoute);
    if (s_continuation()) {
        s_continuation = nullptr;
        Console::showPrompt();
    }
    console_set_output_route(CONSOLE_ROUTE_ALL);
    return s_continuation == nullptr;
}

/**
 * \brief Transport provider of the command registry.
 * \return CONSOLE_ROUTE_* bit of the transport whose input is being processed.
 */
static uint8_t inputRoute() {
    return s_inputRoute;
}

/**
 * \brief Names the transport whose input is being processed, for feedback.
 * \return "BLE" for the console input hook, "UART" for UART0, else "USB".
 */
static const char* inputTransportName() {
    switch (s_inputRoute) {
        case CONSOLE_ROUTE_HOOK: return "BLE";
        case CONSOLE_ROUTE_UART: return "UART";
        default:                 return "USB";
    }
}

/**
 * \brief Returns the line editing state of a transport.
 * \param route CONSOLE_ROUTE_* bit of the transport.
 * \return Its line state; USB CDC for an unknown route.
 */
static InputTransport& transportOf(uint8_t route) {
    for (size_t i = 0; i < TRANSPORT_COUNT; i++) {
        if (TRANSPORT_ROUTES[i] == route) return s_transports[i];
    }
    return s_transports[0];
}

/**
 * \brief General-purpose helper functions.
 */

/**
 * \brief Adds a command line to a transport's history ring buffer.
 * \param history History of the transport the line came from.
 * \param cmd Command string to store.
 * \return void
 */
static void historyAdd(CommandHistory& history, const char* cmd) {
    if (!cmd || !*cmd) return;

    strncpy(history.lines[history.head], cmd, SerialCmd::CMD_BUFFER_SIZE - 1);
    history.lines[history.head][SerialCmd::CMD_BUFFER_SIZE - 1] = '\0';

    history.head = (history.head + 1) % HISTORY_MAX;
    if (history.count < HISTORY_MAX) {
        history.count++;
    }
}

/**
 * \brief Returns a history entry by reverse index (`0` = newest).
 * \param history History to read.
 * \param idx Reverse history index.
 * \return Pointer to the command string, or `nullptr` if out of range.
 */
static const char* historyGet(const CommandHistory& history, size_t idx) {
    if (idx >= history.count) return nullptr;
    size_t pos = (history.head + HISTORY_MAX - 1 - idx) % HISTORY_MAX;
    return history.lines[pos];
}

/**
 * \brief Returns the console route of a transport.
 * \param source Index into `s_auth`.
 * \return CONSOLE_ROUTE_HOOK for the hook, CONSOLE_ROUTE_USB and
 *         CONSOLE_ROUTE_UART otherwise.
 */
static uint8_t routeOf(uint8_t source) {
    return source ? CONSOLE_ROUTE_HOOK : (CONSOLE_ROUTE_USB | CONSOLE_ROUTE_UART);
}

/**
 * \brief Ends the session of one transport, wipes its command history and
 *        ends the input modes (multiline paste, binary upload) it armed.
 * \param source Index into `s_auth` and `s_history`.
 * \return void
 */
static void endSession(uint8_t source) {
    s_auth[source] = {};
    memset(&s_history[source], 0, sizeof(s_history[source]));
    getCommandRegistry().endInputModes(routeOf(source));
}

/**
 * \brief Discards the partial command lines of a session's transports.
 * \param source Index into `s_auth`.
 * \return void
 */
static void discardPendingInput(uint8_t source) {
    for (size_t i = 0; i < TRANSPORT_COUNT; i++) {
        if (TRANSPORT_ROUTES[i] & routeOf(source)) {
            s_transports[i].line.clear();
            s_transports[i].historyPos = 0;
        }
    }
}

#if FEATURE_SECURE_SERIAL
/**
 * \brief Returns whether a transport has an authenticated session that has
 *        not timed out, belongs to the current badge PIN and has no pending
 *        end. Reads only, so any task may call it.
 * \param source Index into `s_auth`.
 * \return `true` while the session is open.
 */
static bool sessionOpen(uint8_t source) {
    const AuthSession& session = s_auth[source];
    return session.authenticated &&
           (s_endRequested.load(std::memory_order_acquire) & routeOf(source)) == 0 &&
           session.pinChanges == core::PinManager::instance().badgePinChangeCount() &&
           (esp_timer_get_time() - session.timestamp) <= (SerialCmd::AUTH_TIMEOUT_MS * 1000ULL);
}

/**
 * \brief Restarts the idle timeout of the current transport's open session.
 * \return void
 */
static void resetAuthTimer() {
    if (sessionOpen(s_inputSource)) {
        s_auth[s_inputSource].timestamp = esp_timer_get_time();
    }
}

/**
 * \brief Opens a session on the current transport.
 * \param withPin Whether the login proved the badge PIN.
 * \return void
 */
static void openSession(bool withPin) {
    s_auth[s_inputSource] = {true, static_cast<uint64_t>(esp_timer_get_time()),
                             core::PinManager::instance().badgePinChangeCount(), withPin};
}
#endif

/**
 * \brief Ends the sessions whose end was requested since the last call and
 *        discards the pending input of their transports. Ends the sessions
 *        that timed out or belong to a former badge PIN.
 * \return void
 */
static void applySessionEnds() {
    const uint8_t routes = s_endRequested.exchange(0, std::memory_order_acq_rel);
    for (uint8_t source = 0; source < SESSION_COUNT; source++) {
        if (routes & routeOf(source)) {
            endSession(source);
            discardPendingInput(source);
        }
#if FEATURE_SECURE_SERIAL
        if (s_auth[source].authenticated && !sessionOpen(source)) {
            endSession(source);
            LOG_I(TAG, "Session ended: timeout or new badge PIN");
        }
#endif
    }
}

/**
 * \brief USB CDC hook: closing the port, a bus suspend and a new host
 *        configuration end the USB/UART session. Runs on the USB device task.
 * \return void
 */
static void onUsbSessionEnd() {
    SerialCmd::requestSessionEnd(CONSOLE_ROUTE_USB);
}

/**
 * \brief EventBus handler: USB suspend or disconnect ends the USB/UART session.
 * \param event POWER_USB_DISCONNECTED or USB_SUSPENDED (unused).
 * \return void
 */
static void onSessionEndEvent(const core::Event& /*event*/) {
    SerialCmd::requestSessionEnd(CONSOLE_ROUTE_USB);
}

/**
 * \brief Auth-gate hook of `cdc_log`: INFO/DEBUG/VERBOSE log lines reach only
 *        transports with an open session.
 * \return CONSOLE_ROUTE_* bits of the transports with an open session.
 */
static uint8_t authenticatedRoutes() {
#if FEATURE_SECURE_SERIAL
    return (sessionOpen(0) ? CONSOLE_ROUTE_USB : 0) | (sessionOpen(1) ? CONSOLE_ROUTE_HOOK : 0);
#else
    return CONSOLE_ROUTE_ALL;
#endif
}

/**
 * \brief Tells a transport that its idle input mode ended.
 * \param owner CONSOLE_ROUTE_* bit of the transport, 0 if no mode ended.
 * \param message Line sent to that transport.
 * \return void
 */
static void reportExpiredMode(uint8_t owner, const char* message) {
    if (!owner) return;
    console_set_output_route(owner);
    Console::printf("\r\n%s\r\n", message);
    Console::showPrompt();
    console_set_output_route(CONSOLE_ROUTE_ALL);
}

/**
 * \brief Once a paste whose input mode ended is over, tells its transport if
 *        text of it was dropped and shows the prompt. Called with no input
 *        left to read.
 * \return void
 */
static void reportPasteTailEnd() {
    bool dropped = false;
    const uint8_t routes = getCommandRegistry().endPasteTail(dropped);
    if (!routes) return;
    console_set_output_route(routes);
    if (dropped) Console::printf("ERROR: rest of the paste discarded\r\n");
    Console::showPrompt();
    console_set_output_route(CONSOLE_ROUTE_ALL);
}

/**
 * \brief Ends the binary streaming mode once its idle limit passed and tells
 *        its transport `ERR upload_timeout <received>/<expected>`. The prompt
 *        follows once the rest of the payload is dropped (reportPasteTailEnd()).
 * \return void
 */
static void reportExpiredByteMode() {
    auto& registry = getCommandRegistry();
    const uint8_t owner = registry.endExpiredByteMode();
    if (!owner) return;
    const ICommandRegistry::ByteModeProgress progress = registry.byteModeProgress();
    console_set_output_route(owner);
    Console::printf("\r\nERR upload_timeout %u/%u\r\n",
                    static_cast<unsigned>(progress.received), static_cast<unsigned>(progress.expected));
    console_set_output_route(CONSOLE_ROUTE_ALL);
}

/**
 * \brief Confirmation of a shell command by a key press on the badge.
 */

/** \brief Time a shell command waits for the key press on the badge. */
static constexpr uint32_t BADGE_CONFIRM_TIMEOUT_MS = 30000;

/** \brief Which key presses answer a prompt in the agent build. */
enum class ConfirmKeys : uint8_t {
    ANY,       ///< Keypad and DBG key injection.
    PHYSICAL,  ///< Keypad only; injection is refused while the prompt is open.
};

/** \brief Command that waits for a key press on the badge. */
static struct {
    ui::ConfirmView view;
    SerialCmd::ConfirmedCommand onYes = nullptr;
    int64_t deadlineMs = 0;  // esp_timer time in ms after which the prompt counts as refused
    bool confirmed = false;
} s_badgeConfirm;

/** \brief Y callback of the prompt. */
static void onBadgeConfirmed(void* /*userData*/) {
    s_badgeConfirm.confirmed = true;
}

/**
 * \brief Allows or refuses DBG key injection. Only the agent build has one.
 * \param allowed Whether injection is allowed.
 */
static void allowKeyInjection(bool allowed) {
#if FEATURE_AGENT_DEBUG
    if (auto* keypad = hal::getKeypadInstance()) keypad->debugAllowInject(allowed);
#else
    (void)allowed;
#endif
}

/**
 * \brief Continuation of a command that asks on the badge: runs it after Y,
 *        refuses it after N, the timeout, the end of the session or a prompt
 *        that another request replaced.
 * \return `false` while the prompt waits for a key.
 */
static bool finishBadgeConfirm() {
    auto& vs = ui::ViewStack::instance();
#if FEATURE_SECURE_SERIAL
    const bool open = sessionOpen(s_inputSource);
#else
    const bool open = true;
#endif
    if (!s_badgeConfirm.confirmed && vs.isModalShown(&s_badgeConfirm.view)) {
        if (open && esp_timer_get_time() / 1000 < s_badgeConfirm.deadlineMs) return false;
        vs.removeModal(&s_badgeConfirm.view);
        vs.ignoreKeysUntilRelease();
        vs.render();
    }
    allowKeyInjection(true);
    if (s_badgeConfirm.confirmed && open) {
        s_badgeConfirm.onYes();
    } else {
        Console::printf("ERROR: Not confirmed on the badge\r\n");
    }
    return true;
}

/**
 * \brief Asks on the badge before the running command goes on, see
 *        SerialCmd::confirmOnBadge().
 * \param keys Which key presses count in the agent build.
 */
static void askOnBadge(const char* message, SerialCmd::ConfirmedCommand onYes, ConfirmKeys keys) {
    s_badgeConfirm.view.init(message, ui::ConfirmView::Icon::WARNING);
    s_badgeConfirm.view.setOnConfirm(onBadgeConfirmed);
    s_badgeConfirm.onYes = onYes;
    s_badgeConfirm.confirmed = false;
    if (keys == ConfirmKeys::PHYSICAL) allowKeyInjection(false);
    if (!s_badgeConfirm.view.showPrompt()) {
        allowKeyInjection(true);
        Console::printf("ERROR: Badge busy, close the PIN entry or prompt it shows first\r\n");
        return;
    }
    s_badgeConfirm.deadlineMs = esp_timer_get_time() / 1000 + BADGE_CONFIRM_TIMEOUT_MS;
    Console::printf("Confirm on the badge: press Y within %u s\r\n",
                    static_cast<unsigned>(BADGE_CONFIRM_TIMEOUT_MS / 1000));
    Console::flush();
    continueCommand(finishBadgeConfirm);
}

/**
 * \brief Whether the waiting command keeps the shell from reading input. In
 *        the agent build DBG lines are read while a prompt is open.
 */
static bool inputPaused() {
#if FEATURE_AGENT_DEBUG
    return s_continuation && s_continuation != finishBadgeConfirm;
#else
    return s_continuation != nullptr;
#endif
}

/**
 * \brief Slot parsing helpers for secure-element commands.
 */

/**
 * Result of slot parsing operation
 */
struct SlotParseResult {
    bool valid;
    long value;
};

/**
 * \brief Parses a slot number from a string argument.
 * \param args Input string containing the slot number.
 * \param maxSlot Maximum valid slot value (exclusive).
 * \param slotTypeName Name for error messages (for example, "ECC slot" or "R-Memory slot").
 * \return Parse result with validity flag and parsed value.
 */
static SlotParseResult parseSlotArg(const char* args, uint16_t maxSlot, const char* slotTypeName) {
    SlotParseResult result = {false, 0};

    if (!args || !*args) {
        Console::printf("Usage: Provide a %s number\r\n", slotTypeName);
        return result;
    }

    unsigned long slotVal = 0;
    if (!parseNumberArg(args, maxSlot, slotVal)) {
        Console::printf("ERROR: Invalid %s (0-%d)\r\n", slotTypeName, maxSlot - 1);
        return result;
    }

    result.valid = true;
    result.value = static_cast<long>(slotVal);
    return result;
}

/**
 * \brief Secure-element access helpers.
 */

/**
 * \brief Returns the secure element instance after availability validation.
 * \return Pointer to the secure element instance, or `nullptr` if unavailable.
 */
static hal::ISecureElement* getSecureElementWithCheck() {
    auto* se = hal::getSecureElementInstance();
    if (!se) {
        Console::printf("ERROR: Secure Element not available\r\n");
    }
    return se;
}

/**
 * \brief NVS utility helpers used by command handlers.
 */

/**
 * \brief Prints a bounded hex dump of binary data.
 * \param data Input binary buffer.
 * \param len Total data length.
 * \param maxBytes Maximum number of bytes to print.
 * \return void
 */
static void printHexDump(const uint8_t* data, size_t len, size_t maxBytes) {
    for (size_t i = 0; i < len && i < maxBytes; i += HEX_DUMP_WIDTH) {
        Console::printf("  %04X: ", (unsigned)i);
        for (size_t j = 0; j < HEX_DUMP_WIDTH && (i + j) < len; j++) {
            Console::printf("%02X ", data[i + j]);
        }
        Console::printf("\r\n");
    }
    if (len > maxBytes) {
        Console::printf("  ... (%d more bytes)\r\n", (int)(len - maxBytes));
    }
}

/**
 * \brief Returns a human-readable name for an NVS type value.
 * \param type NVS value type.
 * \return Static type-name string.
 */
static const char* getNvsTypeName(nvs_type_t type) {
    switch (type) {
        case NVS_TYPE_U8:   return "u8";
        case NVS_TYPE_I8:   return "i8";
        case NVS_TYPE_U16:  return "u16";
        case NVS_TYPE_I16:  return "i16";
        case NVS_TYPE_U32:  return "u32";
        case NVS_TYPE_I32:  return "i32";
        case NVS_TYPE_U64:  return "u64";
        case NVS_TYPE_I64:  return "i64";
        case NVS_TYPE_STR:  return "str";
        case NVS_TYPE_BLOB: return "blob";
        default:            return "?";
    }
}

/**
 * \brief Finds the stored NVS type of a key by namespace iteration.
 * \param ns NVS namespace name.
 * \param key Key name to inspect.
 * \return Resolved NVS type, or `NVS_TYPE_ANY` if unknown.
 */
static nvs_type_t findNvsKeyType(const char* ns, const char* key) {
    nvs_iterator_t it = nullptr;
    esp_err_t err = nvs_entry_find("nvs", ns, NVS_TYPE_ANY, &it);
    nvs_type_t keyType = NVS_TYPE_ANY;

    while (it != nullptr) {
        nvs_entry_info_t info;
        nvs_entry_info(it, &info);
        if (strcmp(info.key, key) == 0) {
            keyType = info.type;
            break;
        }
        err = nvs_entry_next(&it);
        if (err != ESP_OK) break;
    }
    nvs_release_iterator(it);
    return keyType;
}

/**
 * \brief Prints an NVS value according to its stored type.
 * \param nvs Open NVS handle.
 * \param key Key name.
 * \param type Value type of the key.
 * \return void
 */
static void printNvsValue(nvs_handle_t nvs, const char* key, nvs_type_t type) {
    switch (type) {
        case NVS_TYPE_U8: {
            uint8_t val;
            if (nvs_get_u8(nvs, key, &val) == ESP_OK) {
                Console::printf("%u (0x%02X)\r\n", val, val);
            }
            break;
        }
        case NVS_TYPE_I8: {
            int8_t val;
            if (nvs_get_i8(nvs, key, &val) == ESP_OK) {
                Console::printf("%d\r\n", val);
            }
            break;
        }
        case NVS_TYPE_U16: {
            uint16_t val;
            if (nvs_get_u16(nvs, key, &val) == ESP_OK) {
                Console::printf("%u (0x%04X)\r\n", val, val);
            }
            break;
        }
        case NVS_TYPE_I16: {
            int16_t val;
            if (nvs_get_i16(nvs, key, &val) == ESP_OK) {
                Console::printf("%d\r\n", val);
            }
            break;
        }
        case NVS_TYPE_U32: {
            uint32_t val;
            if (nvs_get_u32(nvs, key, &val) == ESP_OK) {
                Console::printf("%lu (0x%08lX)\r\n", (unsigned long)val, (unsigned long)val);
            }
            break;
        }
        case NVS_TYPE_I32: {
            int32_t val;
            if (nvs_get_i32(nvs, key, &val) == ESP_OK) {
                Console::printf("%ld\r\n", (long)val);
            }
            break;
        }
        case NVS_TYPE_U64: {
            uint64_t val;
            if (nvs_get_u64(nvs, key, &val) == ESP_OK) {
                Console::printf("%llu\r\n", (unsigned long long)val);
            }
            break;
        }
        case NVS_TYPE_I64: {
            int64_t val;
            if (nvs_get_i64(nvs, key, &val) == ESP_OK) {
                Console::printf("%lld\r\n", (long long)val);
            }
            break;
        }
        case NVS_TYPE_STR: {
            size_t len = 0;
            if (nvs_get_str(nvs, key, nullptr, &len) == ESP_OK && len > 0) {
                char* buf = static_cast<char*>(malloc(2 * len));
                if (!buf) {
                    LOG_E(TAG, "Failed to allocate %d bytes for NVS string", (int)(2 * len));
                    Console::printf("(allocation failed)\r\n");
                    break;
                }
                if (nvs_get_str(nvs, key, buf, &len) == ESP_OK) {
                    char* safe = buf + len;
                    core::copyTerminalSafe(buf, safe, len);
                    Console::printf("\"%s\"\r\n", safe);
                }
                free(buf);
            }
            break;
        }
        case NVS_TYPE_BLOB: {
            size_t len = 0;
            if (nvs_get_blob(nvs, key, nullptr, &len) == ESP_OK && len > 0) {
                Console::printf("(blob, %d bytes)\r\n", (int)len);
                uint8_t* buf = static_cast<uint8_t*>(malloc(len));
                if (!buf) {
                    LOG_E(TAG, "Failed to allocate %d bytes for NVS blob", (int)len);
                    Console::printf("  (allocation failed)\r\n");
                    break;
                }
                if (nvs_get_blob(nvs, key, buf, &len) == ESP_OK) {
                    printHexDump(buf, len, len);
                }
                free(buf);
            }
            break;
        }
        default:
            Console::printf("(unknown type)\r\n");
            break;
    }
}

/**
 * \brief Date/time parsing and validation helpers.
 */

/**
 * \brief Retrieves the current time as `timeval` and local `tm`.
 * \param tv Output `timeval`.
 * \param tm Caller-owned output `tm` populated via `localtime_r`.
 * \return `true` if time conversion succeeded, otherwise `false`.
 */
static bool getCurrentTime(struct timeval& tv, struct tm& tm) {
    gettimeofday(&tv, nullptr);
    return localtime_r(&tv.tv_sec, &tm) != nullptr;
}

/**
 * \brief System command handlers.
 */

/**
 * \brief Prints the registered command overview.
 * \param args Unused command arguments.
 */
static void cmdHelp(const char* args) {
    (void)args;
    getCommandRegistry().showHelp();
}

/**
 * \brief Replies with a liveness check response.
 * \param args Unused command arguments.
 */
static void cmdPing(const char* args) {
    (void)args;
    Console::printf("PONG\r\n");
}

/**
 * \brief Prints the firmware version, the plugin host API level, the build
 *        profile, the TROPIC01 firmware versions, the stored data level, the
 *        last stored lockdown and the last upstream firmware-check result
 *        (if any).
 * \param args Unused command arguments.
 */
static void cmdVersion(const char* args) {
    (void)args;
    Console::printf("Firmware: %s\r\n", APP_VERSION);
    Console::printf("API level: %s\r\n", HOST_API_LEVEL_STR);
    // Build profile: lets the provisioning tool verify a release build
    // (debug off, secure serial on) before it burns any lockdown eFuses.
    // flash_enc/secure_boot are RUNTIME eFuse states, not build flags, so the
    // tool can confirm the lockdown actually took effect on this chip.
    // pairing_slot is the SH0 slot the firmware authenticates with, required
    // by rotate-key --verify before the old slot may be invalidated.
    int pairingSlot = -1;
    auto* se = hal::getSecureElementInstance();
    if (se) {
        pairingSlot = (int)se->activePairingSlot();
    }
    Console::printf("Profile: 0x%02X debug=%d secure_serial=%d provisioning=%d "
                    "pairing_slot=%d flash_enc=%d secure_boot=%d\r\n",
                    (unsigned)BUILD_PROFILE_BYTE, (int)DEBUG_MODE,
                    (int)FEATURE_SECURE_SERIAL, (int)FEATURE_PROVISIONING,
                    pairingSlot, esp_efuse_is_flash_encryption_enabled() ? 1 : 0,
                    esp_secure_boot_enabled() ? 1 : 0);
    uint8_t riscvVer[4] = {0};
    uint8_t spectVer[4] = {0};
    if (se && se->getFwVersion(riscvVer, spectVer)) {
        Console::printf("TR01 FW: riscv=%u.%u.%u spect=%u.%u.%u%s\r\n",
                        riscvVer[3], riscvVer[2], riscvVer[1],
                        spectVer[3], spectVer[2], spectVer[1],
                        se->fwUpdateRecommended() ? " update_recommended" : "");
    } else {
        Console::printf("TR01 FW: unknown\r\n");
    }
    // stored is written only by a completed full wipe; none means the full
    // wipe has not completed and runs at the next boot.
    uint32_t dataLevel = 0;
    const esp_err_t levelErr = core::readDataLevel(&dataLevel);
    if (levelErr == ESP_OK) {
        Console::printf("Data level: stored=%lu min=%lu\r\n",
                        (unsigned long)dataLevel, (unsigned long)core::kMinDataLevel);
    } else {
        Console::printf("Data level: stored=none (%s) min=%lu\r\n",
                        esp_err_to_name(levelErr), (unsigned long)core::kMinDataLevel);
    }
    core::LockdownRecord lockdown;
    const esp_err_t lockdownErr = core::SystemLock::readLastLockdown(&lockdown);
    if (lockdownErr == ESP_OK) {
        Console::printf("Last lockdown: %s (%s)\r\n", core::SystemLock::reasonText(lockdown.reason),
                        lockdown.detail[0] ? lockdown.detail : "-");
    } else {
        Console::printf("Last lockdown: none (%s)\r\n", esp_err_to_name(lockdownErr));
    }
    char last[64];
    if (cdc::ui::firmwareCheckLastResult(last, sizeof(last))) {
        Console::printf("Latest: %s\r\n", last);
    } else {
        Console::printf("Latest: not checked yet\r\n");
    }
    Console::flush();
}

/**
 * \brief Prints runtime status information for the device.
 * \param args Unused command arguments.
 */
static void cmdStatus(const char* args) {
    (void)args;
    Console::printf("=== System Status ===\r\n");
    Console::printf("Free heap: %lu bytes\r\n", (unsigned long)esp_get_free_heap_size());
    Console::printf("Min free heap: %lu bytes\r\n", (unsigned long)esp_get_minimum_free_heap_size());
    Console::printf("Uptime: %llu ms\r\n", esp_timer_get_time() / 1000ULL);
    Console::flush();
}

static void cmdCpu(const char* args) {
    (void)args;
    Console::printf("Measuring CPU load (~250 ms)...\r\n");
    Console::flush();
    uint8_t load = cdc::core::CpuStats::loadOverWindow();
    Console::printf("CPU load: %u %%\r\n", (unsigned)load);
    Console::flush();
}

/**
 * \brief Prints heap and PSRAM usage statistics.
 * \param args Unused command arguments.
 */
/**
 * \brief Prints detailed per-task stack watermarks plus heap fragmentation.
 *        Heavier than cmdMem; only relevant for diagnostics.
 */
static void printHeapRegion(const char* label, uint32_t caps) {
    multi_heap_info_t info;
    heap_caps_get_info(&info, caps);
    if (info.total_free_bytes + info.total_allocated_bytes == 0) return;
    Console::printf("\r\n-- %s --\r\n", label);
    Console::printf("  total free      : %lu\r\n", (unsigned long)info.total_free_bytes);
    Console::printf("  total allocated : %lu\r\n", (unsigned long)info.total_allocated_bytes);
    Console::printf("  largest free    : %lu\r\n", (unsigned long)info.largest_free_block);
    Console::printf("  min ever free   : %lu\r\n", (unsigned long)info.minimum_free_bytes);
    Console::printf("  free blocks     : %lu\r\n", (unsigned long)info.free_blocks);
    Console::printf("  alloc blocks    : %lu\r\n", (unsigned long)info.allocated_blocks);
}

static void cmdMemInfo(const char* args) {
    (void)args;
    Console::printf("=== Detailed Memory Info ===\r\n");

    printHeapRegion("Internal (any)",       MALLOC_CAP_INTERNAL);
    printHeapRegion("Internal DRAM (8-bit)", MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
    printHeapRegion("Internal 32-bit only",  MALLOC_CAP_INTERNAL | MALLOC_CAP_32BIT);
#ifdef MALLOC_CAP_EXEC
    printHeapRegion("IRAM (executable)",     MALLOC_CAP_EXEC);
#endif
    printHeapRegion("DMA-capable",           MALLOC_CAP_DMA);
    printHeapRegion("PSRAM",                 MALLOC_CAP_SPIRAM);
    printHeapRegion("RTC slow RAM",          MALLOC_CAP_RTCRAM);

    Console::printf("\r\n-- Heap totals (heap_caps_get_total_size) --\r\n");
    Console::printf("  INTERNAL : %u\r\n", (unsigned)heap_caps_get_total_size(MALLOC_CAP_INTERNAL));
#ifdef MALLOC_CAP_EXEC
    Console::printf("  EXEC     : %u\r\n", (unsigned)heap_caps_get_total_size(MALLOC_CAP_EXEC));
#endif
    Console::printf("  SPIRAM   : %u\r\n", (unsigned)heap_caps_get_total_size(MALLOC_CAP_SPIRAM));
    Console::printf("  DMA      : %u\r\n", (unsigned)heap_caps_get_total_size(MALLOC_CAP_DMA));
#ifdef MALLOC_CAP_EXEC
    Console::printf("  INTERNAL|EXEC : free=%u largest=%u total=%u\r\n",
                    (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL | MALLOC_CAP_EXEC),
                    (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL | MALLOC_CAP_EXEC),
                    (unsigned)heap_caps_get_total_size(MALLOC_CAP_INTERNAL | MALLOC_CAP_EXEC));
#endif
    Console::printf("  32BIT          : free=%u largest=%u\r\n",
                    (unsigned)heap_caps_get_free_size(MALLOC_CAP_32BIT),
                    (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_32BIT));

#if CONFIG_FREERTOS_USE_TRACE_FACILITY
    UBaseType_t numTasks = uxTaskGetNumberOfTasks();
    TaskStatus_t* tasks = (TaskStatus_t*)calloc(numTasks, sizeof(TaskStatus_t));
    if (tasks) {
        numTasks = uxTaskGetSystemState(tasks, numTasks, nullptr);
        Console::printf("\r\n-- Tasks (%u) --\r\n", (unsigned)numTasks);
        Console::printf("  %-16s  Prio  StkMinFree  Stk@   State  Core\r\n", "Name");
        uint32_t totalStackFree = 0;
        for (UBaseType_t i = 0; i < numTasks; i++) {
            const char* st = "?";
            switch (tasks[i].eCurrentState) {
                case eRunning:   st = "RUN"; break;
                case eReady:     st = "RDY"; break;
                case eBlocked:   st = "BLK"; break;
                case eSuspended: st = "SUS"; break;
                case eDeleted:   st = "DEL"; break;
                case eInvalid:   st = "INV"; break;
            }
            BaseType_t coreId = -1;
#if INCLUDE_xTaskGetCoreID
            coreId = xTaskGetCoreID(tasks[i].xHandle);
#endif
            const char* stackLoc = "DRAM";
            if (tasks[i].pxStackBase != nullptr &&
                esp_ptr_external_ram(tasks[i].pxStackBase)) {
                stackLoc = "PSRAM";
            }
            Console::printf("  %-16s  %-4u  %-10lu  %-5s  %-5s  %d\r\n",
                            tasks[i].pcTaskName,
                            (unsigned)tasks[i].uxCurrentPriority,
                            (unsigned long)tasks[i].usStackHighWaterMark,
                            stackLoc,
                            st,
                            (int)coreId);
            totalStackFree += tasks[i].usStackHighWaterMark;
        }
        Console::printf("  (Sum stack headroom across all tasks: %lu B)\r\n",
                        (unsigned long)totalStackFree);
        free(tasks);
    }
#else
    Console::printf("\r\nTask list unavailable (FREERTOS_USE_TRACE_FACILITY=n)\r\n");
#endif

    Console::flush();
}

static void cmdMem(const char* args) {
    (void)args;
    Console::printf("=== Memory Usage ===\r\n");
    Console::printf("Heap (total): %lu / %lu bytes free\r\n",
                   (unsigned long)esp_get_free_heap_size(),
                   (unsigned long)heap_caps_get_total_size(MALLOC_CAP_DEFAULT));

    size_t intFree = heap_caps_get_free_size(MALLOC_CAP_INTERNAL);
    size_t intTotal = heap_caps_get_total_size(MALLOC_CAP_INTERNAL);
    size_t intLargest = heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL);
    Console::printf("Internal DRAM: %lu / %lu free (largest block %lu)\r\n",
                    (unsigned long)intFree,
                    (unsigned long)intTotal,
                    (unsigned long)intLargest);

    size_t dmaFree = heap_caps_get_free_size(MALLOC_CAP_DMA);
    size_t dmaLargest = heap_caps_get_largest_free_block(MALLOC_CAP_DMA);
    Console::printf("DMA-capable: %lu free (largest %lu)\r\n",
                    (unsigned long)dmaFree,
                    (unsigned long)dmaLargest);

    size_t psramFree = heap_caps_get_free_size(MALLOC_CAP_SPIRAM);
    size_t psramTotal = heap_caps_get_total_size(MALLOC_CAP_SPIRAM);
    if (psramTotal > 0) {
        Console::printf("PSRAM: %lu / %lu bytes free\r\n",
                       (unsigned long)psramFree,
                       (unsigned long)psramTotal);
    }
    Console::flush();
}

/**
 * \brief Reboots the device after flushing serial output.
 * \param args Unused command arguments.
 */
static void cmdReboot(const char* args) {
    (void)args;
    Console::printf("Rebooting...\r\n");
    Console::flush();
    vTaskDelay(pdMS_TO_TICKS(100));
    esp_restart();
}

/** \brief Reboots the device into USB download (bootloader) mode. */
static void enterBootloader() {
    Console::printf("Rebooting into download mode...\r\n");
    Console::flush();
    cdc::ui::rebootIntoBootloader();
}

/**
 * \brief Reboots into USB download mode after Y on the badge; the agent build
 *        does not ask.
 * \param args Unused command arguments.
 */
static void cmdBootloader(const char* args) {
    (void)args;
#if FEATURE_AGENT_DEBUG
    enterBootloader();
#else
    SerialCmd::confirmOnBadge(ui::tr("core.bootloader_q"), enterBootloader);
#endif
}

/**
 * \brief Enters ship mode (disconnects the battery via BATFET).
 * \param args Unused command arguments.
 */
static void cmdShipMode(const char* args) {
    (void)args;
    auto* power = hal::getPowerManagerInstance();
    if (!power) {
        Console::printf("ERROR: Power manager not available\r\n");
        return;
    }
    Console::printf("Entering ship mode (battery disconnect)...\r\n");
    Console::flush();
    power->enterShipMode();
    Console::printf("OK\r\n");
}

static void cmdPaste(const char* args) {
    if (!args || !*args) {
        Console::printf("Usage: PASTE <text>\r\n");
        return;
    }
    cdc::ui::IView* top = cdc::ui::ViewStack::instance().current();
    cdc::ui::T9InputView* t9 = top ? top->asT9Input() : nullptr;
    if (!t9) {
        Console::printf("ERROR: T9 input view not active\r\n");
        return;
    }
    // The shell line is CP437, the T9 view takes UTF-8.
    std::string utf8 = cdc::core::cp437::toUtf8(args);
    uint16_t added = t9->appendRaw(utf8.c_str());
    mbedtls_platform_zeroize(utf8.data(), utf8.size());
    Console::printf("OK: %u bytes\r\n", static_cast<unsigned>(added));
}

/**
 * \brief Displays the error log or clears it when `CLEAR` is passed.
 * \param args Optional action argument.
 */
static void cmdErrorLog(const char* args) {
    if (args && strcasecmp(args, "CLEAR") == 0) {
        error_log_clear();
        Console::printf("Error log cleared.\r\n");
    } else {
        error_log_dump();
    }
}

/**
 * \brief NVS command handlers.
 */

/**
 * \brief Returns whether a namespace holds state that protects keys in the
 *        secure element. Only its module or the full wipe
 *        (`TR01 WIPE CONFIRM`), which erases the keys as well, removes it.
 * \param ns Namespace name.
 * \return `true` for the wipe markers, the PIN record, the OpenPGP card state,
 *         the FIDO2 settings, the OATH access key, the own PIV PIN, the format
 *         marker of the key store and the lock state of the management applet.
 */
static bool isProtectedNamespace(const char* ns) {
    static constexpr const char* PROTECTED[] = {core::kBootProfileNs, "pin", "openpgp", "fido2",
                                                "mod_2fa", "mod_piv_pin", core::KeyStore::MARKER_NS, "mgmt"};
    return std::any_of(std::begin(PROTECTED), std::end(PROTECTED),
                       [ns](const char* name) { return strcmp(ns, name) == 0; });
}

/**
 * \brief Reports an NVS data deletion requested from the shell.
 * \param err Outcome of the erase and commit.
 */
static void reportNvsDelete(esp_err_t err) {
    feedback_report(FEEDBACK_SVC_BADGE, FEEDBACK_OP_SETTINGS, err == ESP_OK ? FEEDBACK_OK : FEEDBACK_FAILED);
}

/**
 * \brief Erases one NVS namespace.
 * \param ns Namespace name.
 * \return ESP_OK, or the first NVS error.
 */
static esp_err_t eraseNvsNamespace(const char* ns) {
    nvs_handle_t nvs;
    esp_err_t err = nvs_open(ns, NVS_READWRITE, &nvs);
    if (err != ESP_OK) return err;
    err = nvs_erase_all(nvs);
    if (err == ESP_OK) err = nvs_commit(nvs);
    nvs_close(nvs);
    return err;
}

/**
 * \brief Erases every NVS namespace except the protected ones
 *        (isProtectedNamespace()).
 * \return ESP_OK, or the first NVS error.
 */
static esp_err_t eraseNvsKeepingProtected() {
    for (;;) {
        char ns[NVS_NAMESPACE_MAX_LEN + 1] = {0};
        nvs_iterator_t it = nullptr;
        esp_err_t err = nvs_entry_find("nvs", nullptr, NVS_TYPE_ANY, &it);
        while (err == ESP_OK) {
            nvs_entry_info_t info;
            nvs_entry_info(it, &info);
            if (!isProtectedNamespace(info.namespace_name)) {
                strncpy(ns, info.namespace_name, sizeof(ns) - 1);
                break;
            }
            err = nvs_entry_next(&it);
        }
        nvs_release_iterator(it);
        if (err == ESP_ERR_NVS_NOT_FOUND) return ESP_OK;
        if (err != ESP_OK) return err;
        err = eraseNvsNamespace(ns);
        if (err != ESP_OK) return err;
    }
}

/**
 * \brief Erases all NVS data except the protected namespaces after explicit
 *        confirmation.
 * \param args Confirmation argument (`YES` required).
 */
static void cmdNvsClear(const char* args) {
    if (!args || strcmp(args, "YES") != 0) {
        Console::printf("WARNING: This will ERASE the NVS data!\r\n");
        Console::printf("  - All module settings\r\n");
        Console::printf("  - All stored preferences\r\n");
        Console::printf("  - WiFi credentials and BLE bonds\r\n");
        Console::printf("  - Timezone settings\r\n");
        Console::printf("PINs and the OpenPGP, FIDO2 and 2FA state stay.\r\n");
        Console::printf("Secure element data stays; for a full factory reset use TR01 WIPE CONFIRM.\r\n");
        Console::printf("\r\nTo proceed, type: NVS CLEAR YES\r\n");
        return;
    }

    Console::printf("Clearing NVS...\r\n");
    esp_err_t err = eraseNvsKeepingProtected();
    reportNvsDelete(err);
    if (err != ESP_OK) {
        Console::printf("ERROR: NVS wipe failed (%s)\r\n", esp_err_to_name(err));
        return;
    }
    Console::printf("OK: NVS cleared. Reboot recommended.\r\n");
}

/**
 * \brief Lists NVS entries, optionally filtered by namespace.
 * \param args Optional namespace filter.
 */
static void cmdNvsList(const char* args) {
    const char* nsFilter = (args && *args) ? args : nullptr;

    nvs_iterator_t it = nullptr;
    esp_err_t err = nvs_entry_find("nvs", nsFilter, NVS_TYPE_ANY, &it);

    if (err == ESP_ERR_NVS_NOT_FOUND) {
        if (nsFilter) {
            Console::printf("Namespace '%s' not found or empty\r\n", nsFilter);
        } else {
            Console::printf("NVS is empty\r\n");
        }
        return;
    }

    if (err != ESP_OK) {
        Console::printf("ERROR: nvs_entry_find failed (%s)\r\n", esp_err_to_name(err));
        return;
    }

    Console::printf("=== NVS Contents ===\r\n");
    if (nsFilter) {
        Console::printf("Namespace: %s\r\n", nsFilter);
    }

    char lastNs[NVS_NAMESPACE_MAX_LEN + 1] = {0};
    char safe[NVS_KEY_NAME_MAX_SIZE] = {0};
    int count = 0;

    while (it != nullptr) {
        nvs_entry_info_t info;
        nvs_entry_info(it, &info);

        if (!nsFilter && strcmp(lastNs, info.namespace_name) != 0) {
            strncpy(lastNs, info.namespace_name, sizeof(lastNs) - 1);
            core::copyTerminalSafe(info.namespace_name, safe, sizeof(safe));
            Console::printf("\r\n[%s]\r\n", safe);
        }

        core::copyTerminalSafe(info.key, safe, sizeof(safe));
        Console::printf("  %s (%s)\r\n", safe, getNvsTypeName(info.type));
        count++;

        err = nvs_entry_next(&it);
        if (err != ESP_OK) break;
    }

    nvs_release_iterator(it);
    Console::printf("\r\nTotal: %d entries\r\n", count);
}

/**
 * \brief Reads and prints a single NVS key value.
 * \param args Arguments in the form `<namespace> <key>`.
 */
static void cmdNvsRead(const char* args) {
    if (!args || !*args) {
        Console::printf("Usage: NVS READ <namespace> <key>\r\n");
        return;
    }

    char ns[NVS_NAMESPACE_MAX_LEN + 1] = {0};
    char key[NVS_KEY_MAX_LEN + 1] = {0};
    if (sscanf(args, "%15s %15s", ns, key) != 2) {
        Console::printf("Usage: NVS READ <namespace> <key>\r\n");
        return;
    }

    nvs_handle_t nvs;
    esp_err_t err = nvs_open(ns, NVS_READONLY, &nvs);
    if (err != ESP_OK) {
        Console::printf("ERROR: Cannot open namespace '%s' (%s)\r\n", ns, esp_err_to_name(err));
        return;
    }

    nvs_type_t keyType = findNvsKeyType(ns, key);
    if (keyType == NVS_TYPE_ANY) {
        Console::printf("ERROR: Key '%s' not found in namespace '%s'\r\n", key, ns);
        nvs_close(nvs);
        return;
    }

    Console::printf("%s.%s = ", ns, key);
    printNvsValue(nvs, key, keyType);
    nvs_close(nvs);
}

/**
 * \brief Deletes an NVS key or an entire namespace.
 * \param args Arguments in the form `<namespace> [key]`.
 */
static void cmdNvsDel(const char* args) {
    if (!args || !*args) {
        Console::printf("Usage: NVS DEL <namespace> [key]\r\n");
        Console::printf("  Without key: erases entire namespace\r\n");
        return;
    }

    char ns[NVS_NAMESPACE_MAX_LEN + 1] = {0};
    char key[NVS_KEY_MAX_LEN + 1] = {0};
    int parsed = sscanf(args, "%15s %15s", ns, key);

    if (parsed < 1) {
        Console::printf("Usage: NVS DEL <namespace> [key]\r\n");
        return;
    }
    if (isProtectedNamespace(ns)) {
        Console::printf("ERROR: '%s' holds security state; use the commands of its module, "
                        "or TR01 WIPE CONFIRM for a factory reset\r\n", ns);
        return;
    }

    nvs_handle_t nvs;
    esp_err_t err = nvs_open(ns, NVS_READWRITE, &nvs);
    if (err != ESP_OK) {
        Console::printf("ERROR: Cannot open namespace '%s' (%s)\r\n", ns, esp_err_to_name(err));
        return;
    }

    if (parsed == 1 || key[0] == '\0') {
        err = nvs_erase_all(nvs);
        if (err == ESP_OK) err = nvs_commit(nvs);
        reportNvsDelete(err);
        if (err == ESP_OK) {
            Console::printf("OK: Namespace '%s' erased\r\n", ns);
        } else {
            Console::printf("ERROR: Erase failed (%s)\r\n", esp_err_to_name(err));
        }
    } else {
        err = nvs_erase_key(nvs, key);
        if (err == ESP_OK) err = nvs_commit(nvs);
        if (err != ESP_ERR_NVS_NOT_FOUND) reportNvsDelete(err);
        if (err == ESP_OK) {
            Console::printf("OK: Key '%s.%s' deleted\r\n", ns, key);
        } else if (err == ESP_ERR_NVS_NOT_FOUND) {
            Console::printf("ERROR: Key '%s' not found\r\n", key);
        } else {
            Console::printf("ERROR: Delete failed (%s)\r\n", esp_err_to_name(err));
        }
    }

    nvs_close(nvs);
}

/**
 * \brief Date/time command handlers.
 */

/**
 * \brief Prints the current local time.
 * \param args Unused command arguments.
 */
static void cmdGetTime(const char* args) {
    (void)args;
    struct timeval tv;
    struct tm tm;
    if (getCurrentTime(tv, tm)) {
        Console::printf("%02d:%02d:%02d\r\n", tm.tm_hour, tm.tm_min, tm.tm_sec);
    } else {
        Console::printf("--:--:--\r\n");
    }
}

/**
 * \brief Prints the current local date.
 * \param args Unused command arguments.
 */
static void cmdGetDate(const char* args) {
    (void)args;
    struct timeval tv;
    struct tm tm;
    if (getCurrentTime(tv, tm)) {
        Console::printf("%02d.%02d.%04d\r\n", tm.tm_mday, tm.tm_mon + 1, tm.tm_year + 1900);
    } else {
        Console::printf("--.---.----\r\n");
    }
}

/**
 * \brief Updates the system clock time component.
 * \param args Time string in format `HH:MM:SS`.
 */
static void cmdSetTime(const char* args) {
    if (!args || !*args) {
        Console::printf("Usage: SET_TIME HH:MM:SS\r\n");
        return;
    }
    int h, m, s;
    if (sscanf(args, "%d:%d:%d", &h, &m, &s) != 3) {
        Console::printf("ERROR: Invalid format. Use HH:MM:SS\r\n");
        return;
    }
    if (h < 0 || h > 23 || m < 0 || m > 59 || s < 0 || s > 59) {
        Console::printf("ERROR: Invalid time values\r\n");
        return;
    }

    auto* rtc = hal::getRtcInstance();
    if (rtc && rtc->setTime(h, m, s)) {
        Console::printf("OK: Time set to %02d:%02d:%02d\r\n", h, m, s);
        if (s_timeCallback) {
            s_timeCallback();
        }
    } else {
        Console::printf("ERROR: Failed to set time\r\n");
    }
}

/**
 * \brief Updates the system clock date component.
 * \param args Date string in format `DD.MM.YYYY`.
 */
static void cmdSetDate(const char* args) {
    if (!args || !*args) {
        Console::printf("Usage: SET_DATE DD.MM.YYYY | <unix_seconds>\r\n");
        return;
    }

    int d, m, y;
    if (sscanf(args, "%d.%d.%d", &d, &m, &y) == 3) {
        if (d < 1 || d > 31 || m < 1 || m > 12 || y < YEAR_MIN || y > YEAR_MAX) {
            Console::printf("ERROR: Invalid date values\r\n");
            return;
        }
        auto* rtc = hal::getRtcInstance();
        if (rtc && rtc->setDate(y, m, d)) {
            Console::printf("OK: Date set to %02d.%02d.%04d\r\n", d, m, y);
            if (s_timeCallback) {
                s_timeCallback();
            }
            return;
        }
        Console::printf("ERROR: Failed to set date\r\n");
        return;
    }

    // No dotted date: treat the argument as a Unix timestamp (UTC seconds)
    // and set the full clock (date and time of day) at once.
    long long ts;
    if (sscanf(args, "%lld", &ts) != 1 || ts < 0) {
        Console::printf("ERROR: Invalid format. Use DD.MM.YYYY or a Unix timestamp\r\n");
        return;
    }
    time_t secs = static_cast<time_t>(ts);
    struct tm tm;
    if (!gmtime_r(&secs, &tm)) {
        Console::printf("ERROR: Failed to set date\r\n");
        return;
    }
    int year = tm.tm_year + 1900;
    if (year < YEAR_MIN || year > YEAR_MAX) {
        Console::printf("ERROR: Timestamp out of range (%d-%d)\r\n", YEAR_MIN, YEAR_MAX);
        return;
    }
    auto* rtc = hal::getRtcInstance();
    if (rtc && rtc->setTimestamp(secs)) {
        Console::printf("OK: Time set to %lld (%04d-%02d-%02d %02d:%02d:%02d UTC)\r\n",
                        ts, year, tm.tm_mon + 1, tm.tm_mday, tm.tm_hour, tm.tm_min, tm.tm_sec);
        if (s_timeCallback) {
            s_timeCallback();
        }
    } else {
        Console::printf("ERROR: Failed to set date\r\n");
    }
}

/**
 * \brief TZ DST [ON|OFF]: prints the daylight saving switch, or sets it the
 *        way Settings > Timezone does (applied at once, stored in NVS).
 * \param args Empty, `ON` or `OFF`.
 */
static void cmdTzDst(const char* args) {
    auto* rtc = hal::getRtcInstance();
    if (!*args) {
        Console::printf("%s\r\n", rtc->isDaylightSaving() ? "on" : "off");
        return;
    }
    const bool on = strcasecmp(args, "ON") == 0;
    if (!on && strcasecmp(args, "OFF") != 0) {
        Console::printf("Usage: TZ DST [ON|OFF]\r\n");
        return;
    }
    if (!ui::settings::saveDaylightSaving(on)) {
        Console::printf("ERROR: No RTC\r\n");
        return;
    }
    Console::printf("OK: Daylight saving time %s\r\n", on ? "on" : "off");
}

/**
 * \brief Prints the timezone offset, or sets it the way the Settings slider
 *        does (applied at once, stored in NVS); `TZ DST` reads or sets the
 *        daylight saving switch (cmdTzDst()).
 * \param args Empty, the offset in hours from UTC, e.g. `+2` or `-5`, or
 *        `DST [ON|OFF]`.
 */
static void cmdTz(const char* args) {
    auto* rtc = hal::getRtcInstance();
    if (!rtc) {
        Console::printf("ERROR: No RTC\r\n");
        return;
    }
    if (!args || !*args) {
        Console::printf("%+d\r\n", rtc->getTimezoneOffset());
        return;
    }
    const char* sub = nullptr;
    size_t subLen = 0;
    const char* rest = nullptr;
    parseSubCommand(args, sub, subLen, rest);
    if (subCommandEquals(sub, subLen, "DST")) {
        cmdTzDst(rest);
        return;
    }
    long offset = 0;
    if (!parseSignedArg(args, hal::TZ_OFFSET_MIN_HOURS, hal::TZ_OFFSET_MAX_HOURS, offset) ||
        !ui::settings::saveTimezone(static_cast<int>(offset))) {
        Console::printf("ERROR: Invalid offset. Use %+d to %+d hours\r\n", hal::TZ_OFFSET_MIN_HOURS,
                        hal::TZ_OFFSET_MAX_HOURS);
        return;
    }
    Console::printf("OK: Timezone set to %+ld\r\n", offset);
}

/**
 * \brief Prints the backlight level, or sets it the way the Settings slider
 *        does (applied at once, stored in NVS).
 * \param args Empty, or the level in percent.
 */
static void cmdBrightness(const char* args) {
    if (!args || !*args) {
        Console::printf("%u%%\r\n", static_cast<unsigned>(ui::settings::brightnessPercent()));
        return;
    }
    unsigned long percent = 0;
    if (!parseNumberArg(args, ui::settings::BRIGHTNESS_MAX_PERCENT + 1UL, percent)) {
        Console::printf("Usage: BRIGHTNESS [0-%u]\r\n", static_cast<unsigned>(ui::settings::BRIGHTNESS_MAX_PERCENT));
        return;
    }
    ui::settings::onBrightnessSave(static_cast<uint16_t>(percent));
    Console::printf("OK: Brightness set to %lu%%\r\n", percent);
}

/**
 * \brief Prints the lock-screen sleep interval, or sets it the way the
 *        Settings slider does (applied at once, stored in NVS).
 * \param args Empty, or the interval in minutes, 0 for no timer wakeup.
 */
static void cmdAutoSleep(const char* args) {
    if (!args || !*args) {
        Console::printf("%u min\r\n", static_cast<unsigned>(ui::settings::sleepIntervalMin()));
        return;
    }
    unsigned long minutes = 0;
    if (!parseNumberArg(args, ui::settings::AUTO_SLEEP_MAX_MIN + 1UL, minutes)) {
        Console::printf("Usage: AUTOSLEEP [0-%u]\r\n", static_cast<unsigned>(ui::settings::AUTO_SLEEP_MAX_MIN));
        return;
    }
    if (!ui::settings::saveSleepIntervalMin(static_cast<uint16_t>(minutes))) {
        Console::printf("ERROR: Failed to set the sleep interval\r\n");
        return;
    }
    Console::printf("OK: Auto sleep set to %lu min\r\n", minutes);
}

/**
 * \brief Display text command handlers.
 */

/**
 * \brief Sets the lock-screen name text through the text callback.
 * \param args New name string.
 */
static void cmdSetName(const char* args) {
    if (!args) args = "";
    if (s_textCallback) {
        s_textCallback("name", args);
    }
    Console::printf("OK: Name set to \"%s\"\r\n", args);
}

/**
 * \brief Sets the first info line through the text callback.
 * \param args New info text.
 */
static void cmdSetInfo(const char* args) {
    if (!args) args = "";
    if (s_textCallback) {
        s_textCallback("info", args);
    }
    Console::printf("OK: Info set to \"%s\"\r\n", args);
}

/**
 * \brief Sets the second info line through the text callback.
 * \param args New secondary info text.
 */
static void cmdSetInfo2(const char* args) {
    if (!args) args = "";
    if (s_textCallback) {
        s_textCallback("info2", args);
    }
    Console::printf("OK: Info2 set to \"%s\"\r\n", args);
}

/**
 * \brief Authentication command handlers for secure serial mode.
 */

#if FEATURE_SECURE_SERIAL
/** \brief Console reply while the remote badge PIN counter is used up. */
static constexpr const char* REMOTE_PIN_BLOCKED_HINT =
    "Remote PIN entry blocked. Enter the PIN on the badge keypad to allow it again.";

/**
 * \brief Authenticates the serial session with the supplied PIN.
 *
 * Without a PIN argument: on a badge that has no PIN and over USB it opens a
 * session that ends once a PIN is set; otherwise it logs out.
 * \param args PIN string.
 */
static void cmdAuth(const char* args) {
    auto& pm = core::PinManager::instance();

    // A blocked badge PIN never gets here: the registry answers every command
    // but PING with the reason of the block.
    if (pm.isRemoteBlocked()) {
        Console::printf("ERROR: %s\r\n", REMOTE_PIN_BLOCKED_HINT);
        return;
    }

    if (!args || !*args) {
        // Badge without a PIN, USB transport: a bare AUTH opens a session.
        if (!pm.isPinSet() && s_inputRoute == CONSOLE_ROUTE_USB) {
            openSession(false);
            Console::printf("OK: Authenticated (badge has no PIN)\r\n");
            return;
        }
        // No PIN argument: treat as logout.
        if (SerialCmd::isAuthenticated()) {
            SerialCmd::logout();
            Console::printf("OK: Logged out\r\n");
        } else {
            Console::printf("Usage: AUTH <pin>\r\n");
            Console::printf("Retries: %d\r\n", pm.getRemoteRetries());
        }
        return;
    }

    if (!pm.isPinSet()) {
        Console::printf("ERROR: This badge has no PIN. Send AUTH without a PIN over USB.\r\n");
        return;
    }

    if (SerialCmd::authenticate(args)) {
        Console::printf("OK: Authenticated\r\n");
    } else {
        // Wrong PIN drops any active session so the next command runs
        // unprivileged instead of inheriting the previous session.
        if (SerialCmd::isAuthenticated()) {
            SerialCmd::logout();
        }
        uint8_t retries = pm.getRemoteRetries();
        if (retries == 0) {
            Console::printf("ERROR: Wrong PIN. %s\r\n", REMOTE_PIN_BLOCKED_HINT);
        } else {
            Console::printf("ERROR: Wrong PIN. %d retries remaining.\r\n", retries);
        }
    }
}

/**
 * \brief Logs out and clears the authenticated serial session state.
 * \param args Unused command arguments.
 */
static void cmdLogout(const char* args) {
    (void)args;
    SerialCmd::logout();
    Console::printf("OK: Logged out\r\n");
}
#endif

/**
 * \brief PIN state inspection and maintenance handlers.
 */

/**
 * \brief Prints the current badge PIN status snapshot.
 * \param args Unused command arguments.
 */
static void cmdPinStatus(const char* args) {
    (void)args;
    auto& pm = core::PinManager::instance();
    Console::printf("Badge PIN: retries=%d blocked=%s set=%s remote_retries=%d remote_blocked=%s\r\n",
                    pm.getBadgeRetries(),
                    pm.isBadgeBlocked() ? "yes" : "no",
                    pm.isPinSet() ? "yes" : "no",
                    pm.getRemoteRetries(),
                    pm.isRemoteBlocked() ? "yes" : "no");
}

/**
 * \brief Changes the badge PIN after verifying the current one.
 * \param args "<currentPin> <newPin>" - both must be 4..8 digits.
 */
static void cmdPinChange(const char* args) {
    if (!args || !args[0]) {
        Console::printf("Usage: PIN CHANGE <currentPin> <newPin>\r\n");
        return;
    }

    const char* space = strchr(args, ' ');
    if (!space) {
        Console::printf("Usage: PIN CHANGE <currentPin> <newPin>\r\n");
        return;
    }

    const size_t curLen = static_cast<size_t>(space - args);
    const char* newPin = space + 1;
    while (*newPin == ' ') newPin++;
    const size_t newLen = strlen(newPin);
    if (curLen == 0 || curLen > core::PinManager::BADGE_PIN_MAX ||
        newLen == 0 || newLen > core::PinManager::BADGE_PIN_MAX) {
        Console::printf("ERROR: PIN length must be %u-%u digits\r\n",
                        static_cast<unsigned>(core::PinManager::BADGE_PIN_MIN),
                        static_cast<unsigned>(core::PinManager::BADGE_PIN_MAX));
        return;
    }

    auto isDigits = [](const char* s, size_t len) {
        for (size_t i = 0; i < len; ++i) if (!isdigit(static_cast<unsigned char>(s[i]))) return false;
        return true;
    };
    if (!isDigits(args, curLen) || !isDigits(newPin, newLen)) {
        Console::printf("ERROR: PIN must be digits only\r\n");
        return;
    }

    auto& pm = core::PinManager::instance();
    if (pm.isRemoteBlocked()) {
        Console::printf("ERROR: PIN entry blocked (lockout active or no retries left)\r\n");
        return;
    }

    char currentPin[core::PinManager::BADGE_PIN_MAX + 1] = {};
    memcpy(currentPin, args, curLen);
    const bool changed = pm.changeBadgePin(currentPin, newPin, core::PinManager::PinInput::REMOTE);
    mbedtls_platform_zeroize(currentPin, sizeof(currentPin));
    if (!changed) {
        Console::printf("ERROR: PIN change failed (current PIN wrong, new PIN invalid or not stored)\r\n");
        return;
    }

    // The session that proved the current PIN stays open, every other one ends.
    s_auth[s_inputSource].pinChanges = pm.badgePinChangeCount();
    Console::printf("OK: PIN changed\r\n");
}

/**
 * \brief Arms the duress / self-destruct PIN.
 *
 * Entering the duress PIN at the lock screen wipes all data and reboots.
 * The current badge PIN is verified through the remote retry counter first.
 * The duress PIN must be 4-8 digits and differ from the badge PIN.
 *
 * \param args "<currentPin> <duressPin>".
 */
static void cmdPinDuress(const char* args) {
    const char* space = args ? strchr(args, ' ') : nullptr;
    if (!space || space == args) {
        Console::printf("Usage: PIN DURESS <currentPin> <duressPin>\r\n");
        return;
    }
    const size_t curLen = static_cast<size_t>(space - args);
    const char* duress = space + 1;
    while (*duress == ' ') duress++;
    const size_t len = strlen(duress);
    if (curLen > core::PinManager::BADGE_PIN_MAX || len == 0 || len > core::PinManager::BADGE_PIN_MAX) {
        Console::printf("ERROR: PIN length must be %u-%u digits\r\n",
                        static_cast<unsigned>(core::PinManager::BADGE_PIN_MIN),
                        static_cast<unsigned>(core::PinManager::BADGE_PIN_MAX));
        return;
    }

    auto& pm = core::PinManager::instance();
    char currentPin[core::PinManager::BADGE_PIN_MAX + 1] = {};
    memcpy(currentPin, args, curLen);
    const bool verified = pm.verifyBadgePin(currentPin, core::PinManager::PinInput::REMOTE);
    mbedtls_platform_zeroize(currentPin, sizeof(currentPin));
    if (!verified) {
        Console::printf("ERROR: Current PIN wrong or PIN entry blocked. %d retries remaining.\r\n",
                        pm.getRemoteRetries());
        return;
    }

    if (!pm.setDuressPin(duress)) {
        Console::printf("ERROR: Duress PIN rejected (invalid length, non-digit, equal to badge PIN, or not stored)\r\n");
        return;
    }

    Console::printf("OK: Duress PIN armed\r\n");
}

/**
 * \brief Disarms the duress / self-destruct PIN.
 * \param args Unused command arguments.
 */
static void cmdPinDuressClear(const char* args) {
    (void)args;
    if (!core::PinManager::instance().clearDuressPin()) {
        Console::printf("ERROR: Duress PIN not cleared (PIN record not stored)\r\n");
        return;
    }
    Console::printf("OK: Duress PIN cleared\r\n");
}

/**
 * \brief TROPIC01 secure-element maintenance and diagnostic handlers.
 */

/**
 * \brief Prints secure-element session status.
 * \param args Unused command arguments.
 */
static void cmdTr01Status(const char* args) {
    (void)args;
    auto* se = getSecureElementWithCheck();
    if (!se) return;

    Console::printf("TR01 Status:\r\n");
    Console::printf("  Session: %s\r\n", se->isSessionActive() ? "active" : "inactive");
}

/**
 * \brief Prints secure-element chip and firmware information.
 * \param args Unused command arguments.
 */
static void cmdTr01Info(const char* args) {
    (void)args;
    auto* se = getSecureElementWithCheck();
    if (!se) return;

    uint8_t chipId[8];
    uint8_t riscvVer[4] = {0};
    uint8_t spectVer[4] = {0};

    Console::printf("TR01 Info:\r\n");

    if (se->getChipId(chipId, sizeof(chipId))) {
        Console::printf("  Chip ID: ");
        for (int i = 0; i < 8; i++) {
            Console::printf("%02X", chipId[i]);
        }
        Console::printf("\r\n");
    } else {
        Console::printf("  Chip ID: (read failed)\r\n");
    }

    if (se->getFwVersion(riscvVer, spectVer)) {
        Console::printf("  RISC-V FW: v%u.%u.%u (build %u)\r\n",
                        riscvVer[3], riscvVer[2], riscvVer[1], riscvVer[0]);
        Console::printf("  SPECT FW:  v%u.%u.%u (build %u)\r\n",
                        spectVer[3], spectVer[2], spectVer[1], spectVer[0]);
    } else {
        Console::printf("  FW Version: (read failed)\r\n");
    }
}

/**
 * \brief Starts a secure-element session, restarting it if already active.
 * \param args Unused command arguments.
 */
static void cmdTr01Session(const char* args) {
    (void)args;
    auto* se = getSecureElementWithCheck();
    if (!se) return;

    if (se->isSessionActive()) {
        Console::printf("Session already active, reconnecting...\r\n");
        se->sessionEnd();
    }

    if (se->sessionStart()) {
        Console::printf("OK: Session started\r\n");
    } else {
        Console::printf("ERROR: Session start failed\r\n");
    }
}

/**
 * \brief Prints usage information for ECC and R-Memory slots.
 * \param args Unused command arguments.
 */
static void cmdTr01Slots(const char* args) {
    (void)args;
    auto* se = getSecureElementWithCheck();
    if (!se) return;

    Console::printf("ECC Key Slots (0-31):\r\n");
    int eccCount = 0;
    for (uint8_t i = 0; i < hal::ISecureElement::ECC_SLOT_COUNT; i++) {
        if (se->eccSlotUsed(i)) {
            Console::printf("  [%02d] Used\r\n", i);
            eccCount++;
        }
    }
    if (eccCount == 0) {
        Console::printf("  (none)\r\n");
    }

    Console::printf("\r\nR-Memory Slots:\r\n");
    Console::printf("  Slot 0:    PIN device secret\r\n");
    cdc::core::TropicSlotMap::instance().forEachRange(
        cdc::core::TropicSlotMap::SlotType::RMEM,
        [](const cdc::core::TropicSlotMap::SlotRange& r, void*) {
            Console::printf("  %4u-%4u: %s\r\n", r.start, r.end,
                            r.moduleName ? r.moduleName : "?");
        },
        nullptr);
}

/** \brief R-Memory slot TR01 RMEM_READ dumps after the confirmation on the badge. */
static uint16_t s_rmemReadSlot = 0;

/** \brief Reads and dumps the R-Memory slot s_rmemReadSlot. */
static void dumpRmemSlot() {
    auto* se = getSecureElementWithCheck();
    if (!se) return;

    uint8_t data[256];
    uint16_t actualLen = 0;

    hal::SeResult seResult = se->rmemRead(s_rmemReadSlot, data, sizeof(data), &actualLen);
    if (seResult != hal::SeResult::OK) {
        Console::printf("ERROR: Read failed (slot may be empty)\r\n");
        return;
    }

    Console::printf("R-Memory Slot %u (%u bytes):\r\n", static_cast<unsigned>(s_rmemReadSlot),
                    static_cast<unsigned>(actualLen));
    printHexDump(data, actualLen, actualLen);
    mbedtls_platform_zeroize(data, sizeof(data));
}

/**
 * \brief Dumps one secure-element R-Memory slot after Y on the badge.
 * \param args Slot number argument.
 */
static void cmdTr01RmemRead(const char* args) {
    auto result = parseSlotArg(args, hal::ISecureElement::RMEM_SLOT_COUNT, "R-Memory slot");
    if (!result.valid) {
        Console::printf("Usage: TR01 RMEM_READ <slot>\r\n");
        return;
    }
    if (!getSecureElementWithCheck()) return;

    s_rmemReadSlot = static_cast<uint16_t>(result.value);
    char question[ui::ConfirmView::MAX_MSG_LEN];
    snprintf(question, sizeof(question), ui::tr("core.rmem_read_q"), static_cast<unsigned>(s_rmemReadSlot));
    askOnBadge(question, dumpRmemSlot, ConfirmKeys::PHYSICAL);
}

/**
 * \brief Reports a secure element slot deletion requested from the shell.
 * \param result Outcome of the erase.
 */
static void reportSeKeyDelete(hal::SeResult result) {
    feedback_report(FEEDBACK_SVC_BADGE, FEEDBACK_OP_KEY_DELETE,
                    result == hal::SeResult::OK ? FEEDBACK_OK : FEEDBACK_FAILED);
}

/**
 * \brief Refuses a slot whose content protects keys in other slots; only the
 *        full wipe erases it.
 * \param isReserved Whether the slot is such a slot.
 * \return `isReserved`.
 */
static bool refuseReservedSlot(bool isReserved) {
    if (isReserved) {
        Console::printf("ERROR: Slot protects other keys; use the reset of its module, "
                        "or TR01 WIPE CONFIRM for a factory reset\r\n");
    }
    return isReserved;
}

/**
 * \brief Deletes one ECC key slot.
 * \param args ECC slot number argument.
 */
static void cmdTr01EccDel(const char* args) {
    auto result = parseSlotArg(args, hal::ISecureElement::ECC_SLOT_COUNT, "ECC slot");
    if (!result.valid) {
        Console::printf("Usage: TR01 ECC_DEL <slot>\r\n");
        return;
    }
    if (refuseReservedSlot(result.value == tropic_map::ECC_SLOT_RESERVED)) return;

    auto* se = getSecureElementWithCheck();
    if (!se) return;

    uint8_t slot = static_cast<uint8_t>(result.value);
    hal::SeResult seResult = se->eccDelete(slot);
    reportSeKeyDelete(seResult);
    if (seResult == hal::SeResult::OK) {
        Console::printf("OK: ECC slot %d deleted\r\n", slot);
    } else {
        Console::printf("ERROR: Delete failed\r\n");
    }
}

/**
 * \brief Erases one R-Memory slot.
 * \param args R-Memory slot number argument.
 */
static void cmdTr01RmemDel(const char* args) {
    auto result = parseSlotArg(args, hal::ISecureElement::RMEM_SLOT_COUNT, "R-Memory slot");
    if (!result.valid) {
        Console::printf("Usage: TR01 RMEM_DEL <slot>\r\n");
        return;
    }
    // Device secret of the PINs, write journal, piv_state.
    if (refuseReservedSlot(result.value == tropic_map::RMEM_SLOT_RESERVED ||
                           result.value == tropic_map::RMEM_SLOT_JOURNAL ||
                           result.value == RMEM_SLOT_MOD_PIV_START)) {
        return;
    }

    auto* se = getSecureElementWithCheck();
    if (!se) return;

    uint16_t slot = static_cast<uint16_t>(result.value);
    hal::SeResult seResult = se->rmemErase(slot);
    reportSeKeyDelete(seResult);
    if (seResult == hal::SeResult::OK) {
        Console::printf("OK: R-Memory slot %d erased\r\n", slot);
    } else {
        Console::printf("ERROR: Erase failed\r\n");
    }
}

/**
 * \brief Restarts the secure-element session to resynchronize state.
 * \param args Unused command arguments.
 */
static void cmdTr01Resync(const char* args) {
    (void)args;
    auto* se = getSecureElementWithCheck();
    if (!se) return;

    Console::printf("Resyncing TR01 session...\r\n");

    if (se->isSessionActive()) {
        se->sessionEnd();
    }

    if (se->sessionStart()) {
        Console::printf("OK: Session restarted, cache invalidated\r\n");
    } else {
        Console::printf("ERROR: Session restart failed\r\n");
    }
}

/**
 * \brief Rebuilds the Tropic slot cache and prints per-slot diagnostics.
 * \param args Unused command arguments.
 */
static void cmdTr01CacheRebuild(const char* args) {
    (void)args;
    auto& storage = core::TropicStorage::instance();
    Console::printf("Rebuilding TR01 cache...\r\n");

    auto logFn = [](uint16_t slot, const char* message, void* ctx) {
        (void)ctx;
        if (!message) return;
        if (strcmp(message, "invalid header") == 0 ||
            strcmp(message, "mismatched module") == 0 ||
            strcmp(message, "nvs write failed") == 0 ||
            strcmp(message, "session start failed") == 0 ||
            strcmp(message, "read failed") == 0) {
            Console::printf("  slot %u: %s\r\n", slot, message);
        } else {
            char name[hal::ISecureElement::RMEM_NAME_LEN];
            core::copyTerminalSafe(message, name, sizeof(name));
            Console::printf("  slot %u: found %s\r\n", slot, name);
        }
    };

    if (storage.rebuildVerbose(logFn, nullptr)) {
        Console::printf("OK: Cache rebuilt\r\n");
    } else {
        Console::printf("ERROR: Cache rebuild failed\r\n");
    }
}

/**
 * \brief Cleans up slot metadata inconsistencies and rebuilds cache state.
 * \param args Unused command arguments.
 */
static void cmdTr01Cleanup(const char* args) {
    (void)args;
    auto& storage = core::TropicStorage::instance();
    Console::printf("Cleaning TR01 cache + slots...\r\n");
    if (storage.cleanup()) {
        Console::printf("OK: Cleanup complete\r\n");
    } else {
        Console::printf("ERROR: Cleanup failed\r\n");
    }
}

/**
 * \brief Runs the full factory wipe after confirmation, then restarts.
 * \param args Confirmation argument (`CONFIRM` required).
 */
static void cmdTr01Wipe(const char* args) {
    if (!getSecureElementWithCheck()) return;

    if (!args || strcmp(args, "CONFIRM") != 0) {
        Console::printf("WARNING: This is a full factory reset!\r\n");
        Console::printf("  - All TROPIC01 ECC keys and R-Memory data, new attestation key\r\n");
        Console::printf("  - All NVS data, the FAT volume and the core dump\r\n");
        Console::printf("The badge restarts when done.\r\n");
        Console::printf("\r\nTo proceed, type: TR01 WIPE CONFIRM\r\n");
        return;
    }

    Console::printf("=== Factory Reset, the badge restarts when done ===\r\n");
    Console::flush();
    ui::runFullWipe();
}

#if FEATURE_PROVISIONING
/**
 * \brief Decodes exactly `len` bytes from `2*len` hex characters.
 * \param hex Null-terminated hex string (no separators).
 * \param out Output buffer of `len` bytes.
 * \param len Expected byte count.
 * \return true on success, false if the string is the wrong length or contains
 *         a non-hex character.
 */
static bool decodeHexExact(const char* hex, uint8_t* out, size_t len) {
    if (!hex || !out) return false;
    size_t n = strlen(hex);
    if (n != len * 2) return false;
    auto nibble = [](char c) -> int {
        if (c >= '0' && c <= '9') return c - '0';
        if (c >= 'a' && c <= 'f') return c - 'a' + 10;
        if (c >= 'A' && c <= 'F') return c - 'A' + 10;
        return -1;
    };
    for (size_t i = 0; i < len; ++i) {
        int hi = nibble(hex[2 * i]);
        int lo = nibble(hex[2 * i + 1]);
        if (hi < 0 || lo < 0) return false;
        out[i] = static_cast<uint8_t>((hi << 4) | lo);
    }
    return true;
}

/**
 * \brief Writes a host X25519 public key into an empty TROPIC01 pairing slot.
 * \param args "<slot> <64-hex-char pubkey>".
 *
 * One-shot per slot, irreversible. Used only by tools/provision.py for SH0
 * sync-key rotation. The driver rejects the active pairing slot.
 */
static void cmdTr01PairWrite(const char* args) {
    unsigned slot = 0;
    char hex[80] = {0};
    if (!args || sscanf(args, "%u %79s", &slot, hex) != 2) {
        Console::printf("Usage: TR01 PAIR_WRITE <slot 0-3> <64-hex-char pubkey>\r\n");
        return;
    }
    uint8_t pub[32];
    if (!decodeHexExact(hex, pub, sizeof(pub))) {
        Console::printf("ERROR: pubkey must be exactly 64 hex chars (32 bytes)\r\n");
        return;
    }

    auto* se = getSecureElementWithCheck();
    if (!se) return;

    hal::SeResult r = se->pairingKeyWrite(static_cast<uint8_t>(slot), pub);
    if (r == hal::SeResult::OK) {
        Console::printf("OK: pairing key written to slot %u\r\n", slot);
    } else if (r == hal::SeResult::INVALID_PARAM) {
        Console::printf("ERROR: invalid slot (0-3, not the active slot)\r\n");
    } else {
        Console::printf("ERROR: pairing write failed (slot occupied or no session)\r\n");
    }
}

/**
 * \brief PERMANENTLY invalidates a TROPIC01 pairing slot after confirmation.
 * \param args "<slot> CONFIRM".
 *
 * Irreversible: the slot is dead forever. Guarded by an explicit CONFIRM token
 * in addition to the tool-side gates; the driver rejects the active slot.
 */
static void cmdTr01PairInvalidate(const char* args) {
    unsigned slot = 0;
    char token[16] = {0};
    int n = args ? sscanf(args, "%u %15s", &slot, token) : 0;
    if (n < 1) {
        Console::printf("Usage: TR01 PAIR_INVALIDATE <slot 0-3> CONFIRM\r\n");
        return;
    }
    if (n < 2 || strcmp(token, "CONFIRM") != 0) {
        Console::printf("WARNING: PERMANENTLY invalidates pairing slot %u.\r\n", slot);
        Console::printf("  The slot is dead forever. Invalidating all 4 bricks the chip.\r\n");
        Console::printf("\r\nTo proceed, type: TR01 PAIR_INVALIDATE %u CONFIRM\r\n", slot);
        return;
    }

    auto* se = getSecureElementWithCheck();
    if (!se) return;

    hal::SeResult r = se->pairingKeyInvalidate(static_cast<uint8_t>(slot));
    if (r == hal::SeResult::OK) {
        Console::printf("OK: pairing slot %u permanently invalidated\r\n", slot);
    } else if (r == hal::SeResult::INVALID_PARAM) {
        Console::printf("ERROR: invalid slot (0-3, not the active slot)\r\n");
    } else {
        Console::printf("ERROR: pairing invalidate failed (no session)\r\n");
    }
}
#endif // FEATURE_PROVISIONING

/**
 * \brief Public `SerialCmd` interface implementation.
 */

/**
 * \brief Initializes the serial console and registers built-in commands.
 */
void SerialCmd::init() {
    if (s_initialized) return;

    Console::init();

    getCommandRegistry().setTransportProvider(inputRoute);
#if FEATURE_SECURE_SERIAL
    getCommandRegistry().setAuthProvider(isAuthenticated);
    getCommandRegistry().setOnCommandExecuted(resetAuthTimer);
#endif
    log_register_authgate_hook(authenticatedRoutes);
    const uint8_t endEventsId = core::EventBus::instance().subscribe(
        onSessionEndEvent, core::EventBus::eventMask(core::EventType::POWER_USB_DISCONNECTED) |
                               core::EventBus::eventMask(core::EventType::USB_SUSPENDED));
    if (endEventsId == 0) {
        LOG_E(TAG, "No EventBus slot: USB disconnect cannot end shell sessions");
    }
    usb_cdc_set_session_end_hook(onUsbSessionEnd);

    registerBuiltinCommands();
    a11y::init();

    s_initialized = true;
    LOG_I(TAG, "Serial command processor initialized");

    Console::printf("\r\n=== CDC Badge OS Serial Console ===\r\n");
#if FEATURE_SECURE_SERIAL
    Console::printf("Login with: AUTH <pin>\r\n");
#endif
    Console::printf("Type 'HELP' for available commands.\r\n");
    Console::showPrompt();
}

/**
 * \brief Replaces the input line of the current transport with a history entry.
 *
 * Navigates the input transport's command history in either direction and
 * updates the visible console line accordingly. No-op without an
 * authenticated session on that transport, or when the requested direction
 * has no further entries available.
 *
 * \param dir Navigation direction (older = arrow up, newer = arrow down).
 */
void SerialCmd::handleHistoryNav(HistoryDirection dir) {
    if (!isAuthenticated()) return;
    const CommandHistory& history = s_history[s_inputSource];
    InputTransport& in = transportOf(s_inputRoute);

    if (dir == HistoryDirection::OLDER) {
        if (in.historyPos >= history.count) return;
        const char* hist = historyGet(history, in.historyPos);
        if (hist) {
            in.line.replace(hist);
            in.historyPos++;
        }
        return;
    }

    // HistoryDirection::NEWER
    if (in.historyPos == 0) return;
    in.historyPos--;
    if (in.historyPos == 0) {
        in.line.replace("");
        return;
    }
    const char* hist = historyGet(history, in.historyPos - 1);
    if (hist) {
        in.line.replace(hist);
    }
}

/**
 * \brief Runs a completed input line of the current transport.
 *
 * A line that overflowed is discarded and ends the transport's multiline
 * input mode. Any other line is stored in the session history (unless it is a
 * login or carries a secret) and dispatched.
 *
 * \param line Line editor holding the submitted line.
 */
void SerialCmd::submitLine(LineEditor& line) {
    if (line.overflowed()) {
        Console::printf("ERROR: line too long (max %u characters), discarded\r\n",
                        static_cast<unsigned>(CMD_BUFFER_SIZE - 1));
        if (getCommandRegistry().endInputModes(s_inputRoute)) {
            Console::printf("ERROR: paste aborted\r\n");
        }
        return;
    }

    char* cmd = trim(line.buffer());
    if (!*cmd) return;
#if FEATURE_AGENT_DEBUG
    if (s_continuation && strncasecmp(cmd, "DBG ", 4) != 0) {
        Console::printf("ERROR: A command waits for a key press on the badge\r\n");
        return;
    }
#endif
    if (!LineEditor::isAuthLine(cmd) && isAuthenticated() && !getCommandRegistry().hasSecretArgs(cmd)) {
        historyAdd(s_history[s_inputSource], cmd);
    }
    executeCommand(cmd);
}

/**
 * \brief Processes the pending input bytes of every console transport.
 *
 * While a command waits for a result (\ref continueCommand), only the speech
 * output and its continuation run and the input stays buffered
 * (\ref inputPaused).
 *
 * \return `true` if a command line was completed, otherwise `false`.
 */
bool SerialCmd::process() {
    bool anyCommandReady = false;
    applySessionEnds();
    reportExpiredMode(getCommandRegistry().endExpiredLineMode(), "ERROR: paste timed out");
    reportExpiredByteMode();
    a11y::poll();
    if (s_continuation && !runContinuation() && inputPaused()) return false;
    // Drain every byte that is currently buffered, not just one per main-loop
    // tick. Without this, binary uploads were rate-limited to one byte per
    // ~50 ms UI tick (~20 B/s).
    for (int i = 0; i < 4096; ++i) {
        int c = Console::getchar();
        if (c < 0) {
            reportPasteTailEnd();
            break;
        }

        // Echo and command output go back only to the transport the byte came from.
        selectInput(console_input_route());
        console_set_output_route(s_inputRoute);

        // The rest of a paste whose input mode ended never reaches the shell.
        if (getCommandRegistry().dropPasteTail(static_cast<uint8_t>(c))) continue;

        // A binary upload consumes the bytes of the transport that armed it.
        if (getCommandRegistry().feedByte(static_cast<uint8_t>(c))) continue;

        InputTransport& in = transportOf(s_inputRoute);
        switch (in.line.feed(static_cast<uint8_t>(c))) {
            case LineEditor::Event::SUBMIT:
                submitLine(in.line);
                in.line.clear();
                in.historyPos = 0;
                if (!s_continuation && !getCommandRegistry().inPasteTail()) Console::showPrompt();
                anyCommandReady = true;
                break;
            case LineEditor::Event::CANCEL:
                in.historyPos = 0;
                Console::showPrompt();
                break;
            case LineEditor::Event::HISTORY_OLDER:
                handleHistoryNav(HistoryDirection::OLDER);
                break;
            case LineEditor::Event::HISTORY_NEWER:
                handleHistoryNav(HistoryDirection::NEWER);
                break;
            case LineEditor::Event::NONE:
                break;
        }
        if (inputPaused()) break;
    }
    console_set_output_route(CONSOLE_ROUTE_ALL);
    return anyCommandReady;
}

uint8_t SerialCmd::currentRoute() {
    return s_inputRoute;
}

uint8_t SerialCmd::sessionRoutes() {
#if FEATURE_SECURE_SERIAL
    return (sessionOpen(0) ? routeOf(0) : 0) | (sessionOpen(1) ? routeOf(1) : 0);
#else
    return CONSOLE_ROUTE_ALL;
#endif
}

void SerialCmd::printAbovePrompt(uint8_t route, const char* lines) {
    const bool locked = console_lock();
    console_set_output_route(route);
    Console::print(lines);
    if (!s_continuation) {
        Console::showPrompt();
        transportOf(route).line.redraw();
    }
    Console::flush();
    console_set_output_route(CONSOLE_ROUTE_ALL);
    if (locked) console_unlock();
}

void SerialCmd::confirmOnBadge(const char* message, ConfirmedCommand onYes) {
    askOnBadge(message, onYes, ConfirmKeys::ANY);
}

bool SerialCmd::sessionHasPin() {
#if FEATURE_SECURE_SERIAL
    return isAuthenticated() && s_auth[s_inputSource].withPin;
#else
    return true;
#endif
}

#if FEATURE_AGENT_DEBUG
/**
 * \brief Returns whether the command line being executed came from USB CDC.
 * \return `true` if the line's transport is USB CDC.
 */
bool SerialCmd::lineFromUsb() {
    return s_inputRoute == CONSOLE_ROUTE_USB;
}
#endif

/**
 * \brief Returns the shared command registry instance.
 * \return Reference to the command registry.
 */
ICommandRegistry& SerialCmd::getRegistry() {
    return getCommandRegistry();
}

/**
 * \brief Sets the callback used by text-setting commands.
 * \param callback Callback receiving field key and new value.
 */
void SerialCmd::setTextCallback(TextChangeCallback callback) {
    s_textCallback = callback;
}

/**
 * \brief Sets the callback invoked after successful date/time updates.
 * \param callback Callback triggered on time change.
 */
void SerialCmd::setTimeCallback(TimeChangeCallback callback) {
    s_timeCallback = callback;
}

/**
 * \brief Returns whether the serial session is currently authenticated.
 * \return `true` when authenticated (and not timed out), otherwise `false`.
 */
bool SerialCmd::isAuthenticated() {
#if FEATURE_SECURE_SERIAL
    applySessionEnds();
    return sessionOpen(s_inputSource);
#else
    return true;
#endif
}

/**
 * \brief Attempts to authenticate the serial session with a PIN. The duress
 *        PIN runs the full wipe and does not return, like on the lock screen.
 * \param pin Candidate PIN string.
 * \return `true` on successful authentication, otherwise `false`.
 */
bool SerialCmd::authenticate(const char* pin) {
    auto& pm = core::PinManager::instance();

    if (pm.isRemoteBlocked()) {
        LOG_W(TAG, "Remote PIN entry blocked");
        return false;
    }

    if (!pin || !*pin) {
        LOG_W(TAG, "Empty PIN provided");
        return false;
    }

    const auto result = pm.verifyRemotePin(pin);
    if (result == core::PinManager::RemotePin::DURESS) {
        ui::runFullWipe();
    }
    const bool accepted = result == core::PinManager::RemotePin::BADGE;
    feedback_report_verify_detail(FEEDBACK_SVC_SHELL, accepted, pm.getRemoteRetries(),
                                  inputTransportName());
    if (!accepted) {
        LOG_W(TAG, "Authentication failed, %d remote retries remaining", pm.getRemoteRetries());
        return false;
    }

#if FEATURE_SECURE_SERIAL
    openSession(true);
#endif
    LOG_I(TAG, "Authenticated via serial");
    return true;
}

/**
 * \brief Keeps the auth session alive during a long-running serial activity.
 */
void SerialCmd::touchAuthSession() {
#if FEATURE_SECURE_SERIAL
    resetAuthTimer();
#endif
}

void SerialCmd::finishLater(CommandRest rest) {
    continueCommand(rest);
}

bool SerialCmd::commandSessionOpen() {
#if FEATURE_SECURE_SERIAL
    return sessionOpen(s_inputSource);
#else
    return true;
#endif
}

/**
 * \brief Requests the end of the sessions of the given transports.
 * \param routes CONSOLE_ROUTE_* bits of the transports.
 */
void SerialCmd::requestSessionEnd(uint8_t routes) {
    s_endRequested.fetch_or(routes, std::memory_order_acq_rel);
}

/**
 * \brief Logs out the current serial session and wipes its command history.
 */
void SerialCmd::logout() {
    endSession(s_inputSource);
    LOG_I(TAG, "Logged out");
}

/**
 * \brief Normalizes and dispatches a command line to the registry.
 * \param cmd Mutable command buffer.
 */
void SerialCmd::executeCommand(char* cmd) {
    cmd = trim(cmd);
    if (!*cmd) return;

    char first_token[24];
    size_t i = 0;
    while (cmd[i] && !isspace(static_cast<unsigned char>(cmd[i])) &&
           i < sizeof(first_token) - 1) {
        first_token[i] = cmd[i];
        i++;
    }
    first_token[i] = '\0';
    LOG_D(TAG, "Executing: %s", first_token);
    getCommandRegistry().processCommand(cmd);
}

/**
 * \brief Trims leading and trailing ASCII whitespace in-place.
 * \param str Mutable string pointer.
 * \return Pointer to the first non-space character inside `str`.
 */
char* SerialCmd::trim(char* str) {
    if (!str) return str;

    while (*str && isspace(static_cast<unsigned char>(*str))) str++;
    if (*str == '\0') return str;

    char* end = str + strlen(str) - 1;
    while (end > str && isspace(static_cast<unsigned char>(*end))) end--;
    *(end + 1) = '\0';

    return str;
}

/**
 * \brief WiFi serial command handlers.
 *
 * Thin wrappers around \ref cdc::ui::WifiHandlers for credential storage and
 * connection lifecycle, plus \ref cdc::hal::IWifiController for runtime state
 * (scan, mode, IP/MAC/RSSI).
 */

static constexpr uint8_t  WIFI_MAX_SCAN_NETWORKS = hal::IWifiController::MAX_SCAN_NETWORKS;

static const char* wifiSecurityName(hal::WifiSecurity sec) {
    switch (sec) {
        case hal::WifiSecurity::OPEN:            return "OPEN";
        case hal::WifiSecurity::WEP:             return "WEP";
        case hal::WifiSecurity::WPA_PSK:         return "WPA";
        case hal::WifiSecurity::WPA2_PSK:        return "WPA2";
        case hal::WifiSecurity::WPA3_PSK:        return "WPA3";
        case hal::WifiSecurity::WPA2_ENTERPRISE: return "WPA2-E";
        case hal::WifiSecurity::WPA_WPA2_PSK:    return "WPA/WPA2";
        case hal::WifiSecurity::WPA2_WPA3_PSK:   return "WPA2/WPA3";
        case hal::WifiSecurity::WAPI_PSK:        return "WAPI";
        case hal::WifiSecurity::OWE:             return "OWE";
        case hal::WifiSecurity::WPA_ENTERPRISE:  return "WPA-E";
        case hal::WifiSecurity::WPA3_ENTERPRISE: return "WPA3-E";
        case hal::WifiSecurity::WPA2_WPA3_ENTERPRISE: return "WPA2/WPA3-E";
        case hal::WifiSecurity::DPP:             return "DPP";
        default:                                 return "?";
    }
}

static const char* wifiStateName(hal::WifiState st) {
    switch (st) {
        case hal::WifiState::DISCONNECTED:      return "DISCONNECTED";
        case hal::WifiState::CONNECTING:        return "CONNECTING";
        case hal::WifiState::CONNECTED:         return "CONNECTED";
        case hal::WifiState::CONNECTION_FAILED: return "FAILED";
        case hal::WifiState::GOT_IP:            return "GOT_IP";
        default:                                return "?";
    }
}

static const char* wifiFailureName(hal::WifiFailure f) {
    switch (f) {
        case hal::WifiFailure::NONE:    return "none";
        case hal::WifiFailure::NO_AP:   return "network not found";
        case hal::WifiFailure::AUTH:    return "authentication failed";
        case hal::WifiFailure::TIMEOUT: return "timeout";
        case hal::WifiFailure::OTHER:   return "other";
        default:                        return "?";
    }
}

static const char* wifiModeName(hal::WifiMode m) {
    switch (m) {
        case hal::WifiMode::OFF:    return "OFF";
        case hal::WifiMode::STA:    return "STA";
        case hal::WifiMode::AP:     return "AP";
        case hal::WifiMode::STA_AP: return "STA_AP";
        default:                    return "?";
    }
}

/**
 * \brief Deduplicates scan results by SSID (keeping strongest RSSI) and sorts
 *        the survivors descending by RSSI in place.
 */
static uint8_t wifiDedupAndSort(hal::WifiScanResult* results, uint8_t count) {
    if (count <= 1) return count;

    uint8_t unique = 0;
    for (uint8_t i = 0; i < count; i++) {
        bool seen = false;
        for (uint8_t j = 0; j < unique; j++) {
            if (strcmp(results[i].ssid, results[j].ssid) == 0) {
                seen = true;
                if (results[i].rssi > results[j].rssi) results[j] = results[i];
                break;
            }
        }
        if (!seen && results[i].ssid[0] != '\0') {
            if (unique != i) results[unique] = results[i];
            unique++;
        }
    }

    for (uint8_t i = 0; i < unique; i++) {
        for (uint8_t j = i + 1; j < unique; j++) {
            if (results[j].rssi > results[i].rssi) {
                hal::WifiScanResult tmp = results[i];
                results[i] = results[j];
                results[j] = tmp;
            }
        }
    }
    return unique;
}

/** \brief WIFI_SCAN waiting for the end of its scan. */
static struct {
    hal::IWifiController* wifi = nullptr;
    bool enabledForScan = false;  // radio turned on for the scan, off again at the end
    int64_t deadlineMs = 0;       // esp_timer time in ms after which the scan has timed out
} s_wifiScan;

/**
 * \brief Continuation of WIFI_SCAN: once the scan ended, prints the networks
 *        (deduplicated, sorted by RSSI) and turns off a radio turned on for it.
 * \return `false` while the scan runs and has not timed out.
 */
static bool finishWifiScan() {
    hal::IWifiController* wifi = s_wifiScan.wifi;
    const bool complete = wifi->isScanComplete();
    if (!complete && esp_timer_get_time() / 1000 < s_wifiScan.deadlineMs) return false;

    EXT_RAM_BSS_ATTR static hal::WifiScanResult results[WIFI_MAX_SCAN_NETWORKS];
    const uint8_t scanned = complete ? wifi->getScanNetworks(results, WIFI_MAX_SCAN_NETWORKS) : 0;
    if (s_wifiScan.enabledForScan) {
        wifi->disable();
    }
    if (!complete) {
        Console::printf("ERROR: Scan timeout\r\n");
        return true;
    }
    uint8_t count = wifiDedupAndSort(results, scanned);

    if (count == 0) {
        Console::printf("No networks found\r\n");
    } else {
        Console::printf("#  %-32s %5s %3s %s\r\n", "SSID", "RSSI", "Ch", "Security");
        for (uint8_t i = 0; i < count; i++) {
            char ssid[sizeof(results[i].ssid)];
            core::copyTerminalSafe(results[i].ssid, ssid, sizeof(ssid));
            Console::printf("%-2u %-32s %4d %3u %s\r\n",
                            static_cast<unsigned>(i + 1),
                            ssid,
                            results[i].rssi,
                            static_cast<unsigned>(results[i].channel),
                            wifiSecurityName(results[i].security));
        }
    }

    Console::printf("OK\r\n");
    return true;
}

/**
 * \brief WIFI_SCAN - scan and print networks (deduplicated, sorted by RSSI).
 *
 * Scans in the current mode, so an access point and a station connection stay
 * up. A radio turned on for the scan is turned off again afterwards. The main
 * loop keeps running during the scan; \ref finishWifiScan prints the result.
 */
static void cmdWifiScan(const char* args) {
    (void)args;

    auto* wifi = hal::getWifiControllerInstance();
    if (!wifi) {
        Console::printf("ERROR: WiFi not available\r\n");
        return;
    }

    const bool enabledForScan = !wifi->isEnabled();
    if (enabledForScan) {
        if (!wifi->enable(hal::WifiMode::STA)) {
            Console::printf("ERROR: Failed to enable WiFi\r\n");
            return;
        }
    }

    Console::printf("Scanning...\r\n");
    if (!wifi->startScan()) {
        Console::printf("ERROR: Scan start failed\r\n");
        if (enabledForScan) {
            wifi->disable();
        }
        return;
    }

    s_wifiScan.wifi = wifi;
    s_wifiScan.enabledForScan = enabledForScan;
    s_wifiScan.deadlineMs = esp_timer_get_time() / 1000 + ui::WIFI_SCAN_TIMEOUT_MS;
    continueCommand(finishWifiScan);
}

/**
 * \brief Prints the access point's SSID, security and password, and the
 *        number of connected stations, while an AP mode is enabled.
 */
static void printWifiAp(const hal::IWifiController& wifi) {
    const hal::WifiApConfig* ap = wifi.getApConfig();
    if (!ap) return;
    Console::printf("AP SSID:     %s\r\n", hal::WifiApConfig::SSID);
    Console::printf("AP security: %s\r\n", wifiSecurityName(hal::WifiApConfig::SECURITY));
    Console::printf("AP password: %s\r\n", ap->password);
    Console::printf("AP clients:  %u\r\n", static_cast<unsigned>(wifi.getConnectedStations()));
}

/**
 * \brief WIFI_STATUS - show runtime state, the access point and saved configuration.
 */
static void cmdWifiStatus(const char* args) {
    (void)args;

    auto* wifi = hal::getWifiControllerInstance();
    if (!wifi) {
        Console::printf("ERROR: WiFi not available\r\n");
        return;
    }

    Console::printf("Mode:      %s\r\n", wifiModeName(wifi->getMode()));
    Console::printf("Enabled:   %s\r\n", wifi->isEnabled() ? "yes" : "no");
    Console::printf("State:     %s\r\n", wifiStateName(wifi->getWifiState()));
    Console::printf("Failure:   %s\r\n", wifiFailureName(wifi->getLastFailure()));
    printWifiAp(*wifi);

    if (wifi->isConnected()) {
        char ssid[sizeof(ui::WifiHandlers::instance().config().ssid)];
        core::copyTerminalSafe(wifi->getCurrentSsid(), ssid, sizeof(ssid));
        Console::printf("SSID:      %s\r\n", ssid);

        char ip[16] = {};
        if (wifi->getIpAddress(ip, sizeof(ip))) {
            Console::printf("IP:        %s\r\n", ip);
        }
        uint8_t mac[6] = {};
        if (wifi->getMacAddress(mac)) {
            Console::printf("MAC:       %02X:%02X:%02X:%02X:%02X:%02X\r\n",
                            mac[0], mac[1], mac[2], mac[3], mac[4], mac[5]);
        }
        int8_t rssi = wifi->getRssi();
        if (rssi != 0) {
            Console::printf("RSSI:      %d dBm\r\n", rssi);
        }
    }

    auto& wh = ui::WifiHandlers::instance();
    wh.loadConfig();
    const auto& cfg = wh.config();
    if (cfg.valid) {
        char ssid[sizeof(cfg.ssid)];
        core::copyTerminalSafe(cfg.ssid, ssid, sizeof(ssid));
        Console::printf("\r\nSaved config:\r\n");
        Console::printf("SSID:      %s\r\n", ssid);
        Console::printf("Security:  %s\r\n",
                        wifiSecurityName(static_cast<hal::WifiSecurity>(cfg.security)));
        Console::printf("Timeout:   %lu ms\r\n",
                        static_cast<unsigned long>(wh.getConnectTimeoutMs()));
    } else {
        Console::printf("\r\nSaved config: (none)\r\n");
    }

    Console::printf("OK\r\n");
}

/**
 * \brief Prints the address when connected, otherwise that the connection
 *        is being made in the background.
 */
static void printWifiConnectStarted() {
    auto* wifi = hal::getWifiControllerInstance();
    char ip[16] = {};
    if (wifi && wifi->getIpAddress(ip, sizeof(ip))) {
        Console::printf("OK: %s\r\n", ip);
    } else {
        Console::printf("OK: connecting, see WIFI STATUS\r\n");
    }
}

/**
 * \brief WIFI_ON [sta|ap|sta_ap] - enable WiFi radio.
 *
 * AP modes start an access point (WifiApConfig) and print its SSID and
 * password. In STA modes, starts reconnecting via WifiHandlers when saved
 * credentials exist; returns without waiting for the connection.
 */
static void cmdWifiOn(const char* args) {
    hal::WifiMode mode = hal::WifiMode::STA;

    if (args && args[0]) {
        if (strcasecmp(args, "ap") == 0) {
            mode = hal::WifiMode::AP;
        } else if (strcasecmp(args, "sta_ap") == 0) {
            mode = hal::WifiMode::STA_AP;
        } else if (strcasecmp(args, "sta") != 0) {
            Console::printf("Usage: WIFI ON [sta|ap|sta_ap]\r\n");
            return;
        }
    }

    auto* wifi = hal::getWifiControllerInstance();
    if (!wifi) {
        Console::printf("ERROR: WiFi not available\r\n");
        return;
    }

    if (!wifi->enable(mode)) {
        Console::printf("ERROR: Failed to enable WiFi\r\n");
        return;
    }

    Console::printf("OK: %s mode enabled\r\n", wifiModeName(mode));
    printWifiAp(*wifi);

    if (mode == hal::WifiMode::AP) return;

    auto& wh = ui::WifiHandlers::instance();
    wh.loadConfig();
    if (!wh.config().valid) return;

    char ssid[sizeof(wh.config().ssid)];
    core::copyTerminalSafe(wh.config().ssid, ssid, sizeof(ssid));
    Console::printf("Reconnecting to %s...\r\n", ssid);
    if (!wh.setUserEnabled(true)) {
        wifi->disable();
        const char* err = wh.getLastError();
        Console::printf("ERROR: Reconnect failed (%s)\r\n", err ? err : "?");
        return;
    }

    printWifiConnectStarted();
}

/**
 * \brief WIFI_OFF - disconnect and disable WiFi radio.
 */
static void cmdWifiOff(const char* args) {
    (void)args;

    auto* wifi = hal::getWifiControllerInstance();
    if (!wifi) {
        Console::printf("ERROR: WiFi not available\r\n");
        return;
    }
    if (!wifi->isEnabled()) {
        Console::printf("OK: already off\r\n");
        return;
    }
    ui::WifiHandlers::instance().setUserEnabled(false);
    Console::printf("OK: WiFi disabled\r\n");
}

/**
 * \brief Turns the radio on and starts connecting with the saved
 *        configuration; returns without waiting for the connection.
 */
static void startWifiConnect() {
    auto& wh = ui::WifiHandlers::instance();
    if (!wh.setUserEnabled(true)) {
        const char* err = wh.getLastError();
        Console::printf("ERROR: Connection failed (%s)\r\n", err ? err : "?");
        return;
    }
    printWifiConnectStarted();
}

/**
 * \brief Starts connecting with WiFi credentials, which are saved once they
 *        work; returns without waiting for the connection.
 * \param args UTF-8 `<ssid> <password>`.
 */
static void wifiConnect(const char* args) {
    if (!args || !args[0]) {
        Console::printf("Usage: WIFI CONNECT <ssid> <password>\r\n");
        return;
    }

    const char* space = strchr(args, ' ');
    if (!space) {
        Console::printf("Usage: WIFI CONNECT <ssid> <password>\r\n");
        return;
    }

    char ssid[33] = {};
    char password[65] = {};

    size_t ssidLen = static_cast<size_t>(space - args);
    if (ssidLen >= sizeof(ssid)) {
        Console::printf("ERROR: SSID too long (max %u)\r\n", static_cast<unsigned>(sizeof(ssid) - 1));
        return;
    }
    memcpy(ssid, args, ssidLen);
    ssid[ssidLen] = '\0';

    const char* pw = space + 1;
    while (*pw == ' ') pw++;
    size_t pwLen = strlen(pw);
    if (pwLen >= sizeof(password)) {
        Console::printf("ERROR: password too long (max %u)\r\n", static_cast<unsigned>(sizeof(password) - 1));
        return;
    }
    memcpy(password, pw, pwLen);
    password[pwLen] = '\0';

    if (ssid[0] == '\0') {
        Console::printf("ERROR: SSID required\r\n");
        return;
    }

    auto& wh = ui::WifiHandlers::instance();
    wh.setCredentials(ssid, password);
    wh.tryConfig();

    Console::printf("Connecting to %s (timeout: %lu ms)...\r\n",
                    ssid, static_cast<unsigned long>(wh.getConnectTimeoutMs()));
    startWifiConnect();
}

/**
 * \brief WIFI_CONNECT <ssid> <password> - start connecting with new
 *        credentials; returns without waiting for the connection.
 * \param args CP437 shell arguments; SSID and passphrase are stored as UTF-8.
 */
static void cmdWifiConnect(const char* args) {
    std::string utf8 = cdc::core::cp437::toUtf8(args);
    wifiConnect(utf8.c_str());
    mbedtls_platform_zeroize(utf8.data(), utf8.size());
}

/**
 * \brief WIFI_TIMEOUT [ms] - get or set the connect timeout.
 */
static void cmdWifiTimeout(const char* args) {
    auto& wh = ui::WifiHandlers::instance();
    if (!args || !args[0]) {
        Console::printf("%lu ms\r\n",
                        static_cast<unsigned long>(wh.getConnectTimeoutMs()));
        return;
    }

    char* end = nullptr;
    long val = strtol(args, &end, 10);
    if (end == args || *end != '\0'
        || val < static_cast<long>(ui::WIFI_CONNECT_TIMEOUT_MIN_MS)
        || val > static_cast<long>(ui::WIFI_CONNECT_TIMEOUT_MAX_MS)) {
        Console::printf("Usage: WIFI TIMEOUT [%lu-%lu]\r\n",
                        static_cast<unsigned long>(ui::WIFI_CONNECT_TIMEOUT_MIN_MS),
                        static_cast<unsigned long>(ui::WIFI_CONNECT_TIMEOUT_MAX_MS));
        return;
    }

    if (!wh.setConnectTimeoutMs(static_cast<uint32_t>(val))) {
        Console::printf("ERROR: Failed to persist timeout\r\n");
        return;
    }
    Console::printf("OK: %ld ms\r\n", val);
}

/**
 * \brief Fills the WiFi wizard with the saved network for a change of single
 *        fields.
 * \return false, after printing the error, while no network is saved.
 */
static bool editWifiConfig() {
    auto& wh = ui::WifiHandlers::instance();
    wh.loadConfig();
    if (wh.editConfig()) return true;
    Console::printf("ERROR: No saved WiFi configuration, use WIFI CONNECT first\r\n");
    return false;
}

/**
 * \brief Stores the wizard as the saved network and starts connecting with
 *        it, as the end of the Settings > WiFi setup does.
 */
static void saveWifiConfigAndConnect() {
    ui::WifiHandlers::instance().saveConfig();
    startWifiConnect();
}

/** \brief Prints the IP settings of the saved network. */
static void printWifiIp(const ui::WifiConfig& cfg) {
    if (cfg.useDhcp) {
        Console::printf("DHCP\r\n");
        return;
    }
    char ip[sizeof(ui::WifiWizard::staticIp)];
    char gateway[sizeof(ui::WifiWizard::gateway)];
    char netmask[sizeof(ui::WifiWizard::netmask)];
    ui::WifiHandlers::formatIpAddress(cfg.staticIp, ip, sizeof(ip));
    ui::WifiHandlers::formatIpAddress(cfg.gateway, gateway, sizeof(gateway));
    ui::WifiHandlers::formatIpAddress(cfg.netmask, netmask, sizeof(netmask));
    Console::printf("STATIC %s %s %s\r\n", ip, gateway, netmask);
}

/**
 * \brief Reads the next blank-separated IPv4 address of \p args.
 * \param args In: text to read; out: the text after the address.
 * \param out Destination of the address text.
 * \param outSize Capacity of \p out in bytes.
 * \return false for a missing, too long or invalid address.
 */
static bool takeIpArg(const char*& args, char* out, size_t outSize) {
    const char* word = nullptr;
    size_t len = 0;
    parseSubCommand(args, word, len, args);
    if (len == 0 || len >= outSize) return false;
    memcpy(out, word, len);
    out[len] = '\0';
    return ui::WifiHandlers::isValidIpAddress(out);
}

/**
 * \brief WIFI IP [DHCP | STATIC <ip> <gateway> <netmask>] - prints or changes
 *        the IP settings of the saved network, then connects with them.
 */
static void cmdWifiIp(const char* args) {
    if (!args || !*args) {
        auto& wh = ui::WifiHandlers::instance();
        wh.loadConfig();
        const ui::WifiConfig cfg = wh.config();
        if (!cfg.valid) {
            Console::printf("ERROR: No saved WiFi configuration\r\n");
            return;
        }
        printWifiIp(cfg);
        return;
    }
    const char* mode = nullptr;
    size_t modeLen = 0;
    const char* rest = nullptr;
    parseSubCommand(args, mode, modeLen, rest);
    const bool dhcp = subCommandEquals(mode, modeLen, "DHCP");
    if ((!dhcp && !subCommandEquals(mode, modeLen, "STATIC")) || (dhcp && *rest)) {
        Console::printf("Usage: WIFI IP [DHCP | STATIC <ip> <gateway> <netmask>]\r\n");
        return;
    }
    if (!editWifiConfig()) return;
    auto& wizard = ui::WifiHandlers::instance().wizard();
    wizard.useDhcp = dhcp;
    if (!dhcp && (!takeIpArg(rest, wizard.staticIp, sizeof(wizard.staticIp)) ||
                  !takeIpArg(rest, wizard.gateway, sizeof(wizard.gateway)) ||
                  !takeIpArg(rest, wizard.netmask, sizeof(wizard.netmask)) || *rest)) {
        Console::printf("ERROR: Invalid address. Use STATIC <ip> <gateway> <netmask>, e.g. "
                        "STATIC 192.168.1.50 192.168.1.1 255.255.255.0\r\n");
        return;
    }
    saveWifiConfigAndConnect();
}

/** \brief Security types of the WiFi setup, by their shell name. */
static constexpr struct {
    const char* name;
    hal::WifiSecurity security;
} WIFI_SETUP_SECURITY[] = {
    {"OPEN", hal::WifiSecurity::OPEN},
    {"WEP",  hal::WifiSecurity::WEP},
    {"WPA",  hal::WifiSecurity::WPA_PSK},
    {"WPA2", hal::WifiSecurity::WPA2_PSK},
    {"WPA3", hal::WifiSecurity::WPA3_PSK},
};

/**
 * \brief WIFI SECURITY [OPEN|WEP|WPA|WPA2|WPA3] - prints or changes the
 *        security type of the saved network, then connects with it. OPEN
 *        drops the stored password; the other types need one.
 */
static void cmdWifiSecurity(const char* args) {
    if (!args || !*args) {
        auto& wh = ui::WifiHandlers::instance();
        wh.loadConfig();
        const ui::WifiConfig cfg = wh.config();
        if (!cfg.valid) {
            Console::printf("ERROR: No saved WiFi configuration\r\n");
            return;
        }
        Console::printf("%s\r\n", wifiSecurityName(static_cast<hal::WifiSecurity>(cfg.security)));
        return;
    }
    const auto* entry = std::find_if(std::begin(WIFI_SETUP_SECURITY), std::end(WIFI_SETUP_SECURITY),
                                     [args](const auto& e) { return strcasecmp(e.name, args) == 0; });
    if (entry == std::end(WIFI_SETUP_SECURITY)) {
        Console::printf("Usage: WIFI SECURITY [OPEN|WEP|WPA|WPA2|WPA3]\r\n");
        return;
    }
    if (!editWifiConfig()) return;
    auto& wizard = ui::WifiHandlers::instance().wizard();
    if (hal::isPasswordless(entry->security)) {
        mbedtls_platform_zeroize(wizard.password, sizeof(wizard.password));
    } else if (wizard.password[0] == '\0') {
        Console::printf("ERROR: %s needs a password, use WIFI CONNECT <ssid> <password> first\r\n", entry->name);
        return;
    }
    wizard.security = entry->security;
    saveWifiConfigAndConnect();
}

/**
 * \brief WIFI_FORGET - disable WiFi and erase the saved configuration.
 */
static void cmdWifiForget(const char* args) {
    (void)args;

    auto& wh = ui::WifiHandlers::instance();
    wh.disconnect();
    if (!wh.clearConfig()) {
        Console::printf("ERROR: Failed to erase the WiFi configuration\r\n");
        return;
    }

    Console::printf("OK: WiFi configuration cleared\r\n");
}

/**
 * \brief Module management serial command handlers.
 */

/**
 * \brief Finds a registered module index by name (case-insensitive).
 * \param name Module name to look up.
 * \return Module index, or -1 if not found.
 */
static int findModuleIndex(const char* name) {
    auto& reg = core::ModuleRegistry::instance();
    uint8_t count = reg.getModuleCount();
    for (uint8_t i = 0; i < count; i++) {
        core::IModule* module = reg.getModuleAt(i);
        if (module && module->getName() &&
            strcasecmp(module->getName(), name) == 0) {
            return i;
        }
    }
    return -1;
}

/**
 * \brief MODULE LIST - list registered modules with state and errors.
 * \param args Unused command arguments.
 */
static void cmdModuleList(const char* args) {
    (void)args;
    auto& reg = core::ModuleRegistry::instance();
    uint8_t count = reg.getModuleCount();

    Console::printf("=== Modules (%u) ===\r\n", static_cast<unsigned>(count));
    for (uint8_t i = 0; i < count; i++) {
        core::IModule* module = reg.getModuleAt(i);
        if (!module) continue;

        const char* error = reg.getModuleSlotError(i);
        Console::printf("  [%2u] %-16s %-8s %-6s %s\r\n",
                        static_cast<unsigned>(i),
                        module->getName() ? module->getName() : "?",
                        reg.isModuleEnabled(i) ? "enabled" : "disabled",
                        reg.getModuleStatusLabel(i),
                        error ? error : "");
    }
}

/**
 * \brief MODULE ENABLE <name> - enable a module by name (persistent).
 * \param args Module name.
 */
static void cmdModuleEnable(const char* args) {
    if (!args || !*args) {
        Console::printf("Usage: MODULE ENABLE <name>\r\n");
        return;
    }

    int index = findModuleIndex(args);
    if (index < 0) {
        Console::printf("ERROR: Module '%s' not found\r\n", args);
        return;
    }

    auto& reg = core::ModuleRegistry::instance();
    uint8_t idx = static_cast<uint8_t>(index);

    if (reg.isModuleEnabled(idx)) {
        Console::printf("OK: Module '%s' already enabled\r\n", args);
        return;
    }

    bool needsReplugBefore = core::UsbManager::instance().needsReplug();

    reg.toggleModuleEnabled(idx);
    if (!reg.startModule(idx)) {
        switch (reg.classifyStartFailure(idx)) {
            case core::ModuleStartFailure::SlotError:
                Console::printf("ERROR: %s\r\n", reg.getModuleSlotError(idx));
                break;
            case core::ModuleStartFailure::UsbBudgetFull:
                Console::printf("ERROR: No free USB slot - disable a USB module (e.g. GPG) first\r\n");
                break;
            case core::ModuleStartFailure::Generic:
                Console::printf("ERROR: Failed to start module '%s'\r\n", args);
                break;
        }
        return;
    }

    Console::printf("OK: Module '%s' enabled\r\n", args);

    if (core::UsbManager::instance().newlyRequiresReplug(needsReplugBefore)) {
        Console::printf("NOTE: USB replug required\r\n");
    }
}

/**
 * \brief MODULE DISABLE <name> - disable a module by name (persistent).
 * \param args Module name.
 */
static void cmdModuleDisable(const char* args) {
    if (!args || !*args) {
        Console::printf("Usage: MODULE DISABLE <name>\r\n");
        return;
    }

    int index = findModuleIndex(args);
    if (index < 0) {
        Console::printf("ERROR: Module '%s' not found\r\n", args);
        return;
    }

    auto& reg = core::ModuleRegistry::instance();
    uint8_t idx = static_cast<uint8_t>(index);

    if (!reg.isModuleEnabled(idx)) {
        Console::printf("OK: Module '%s' already disabled\r\n", args);
        return;
    }

    bool needsReplugBefore = core::UsbManager::instance().needsReplug();

    reg.toggleModuleEnabled(idx);
    core::IModule* module = reg.getModuleAt(idx);
    if (module && module->getState() == core::ServiceState::STARTED) {
        module->stop();
    }

    Console::printf("OK: Module '%s' disabled\r\n", args);

    if (core::UsbManager::instance().newlyRequiresReplug(needsReplugBefore)) {
        Console::printf("NOTE: USB replug required\r\n");
    }
}

/**
 * \brief USBSVC LIST - list USB services with state and endpoint cost.
 * \param args Unused.
 */
static void cmdUsbSvcList(const char* args) {
    (void)args;
    auto& mgr = core::UsbServiceManager::instance();

    Console::printf("=== USB Services (%u) ===\r\n", static_cast<unsigned>(mgr.count()));
    for (uint8_t i = 0; i < mgr.count(); i++) {
        const core::UsbServiceDesc* desc = mgr.at(i);
        if (!desc) continue;
        Console::printf("  %-8s %-12s IN:%u OUT:%u\r\n",
                        desc->id, core::UsbServiceManager::stateName(mgr.state(i)),
                        static_cast<unsigned>(desc->cost.in_eps),
                        static_cast<unsigned>(desc->cost.out_eps));
    }
    const usb_ep_usage_t usage = mgr.usage();
    Console::printf("Endpoints: IN %u/%u OUT %u/%u\r\n",
                    static_cast<unsigned>(usage.in_eps), USB_EP_BUDGET_MAX_IN,
                    static_cast<unsigned>(usage.out_eps), USB_EP_BUDGET_MAX_OUT);
}

/**
 * \brief Runs a USB service toggle and prints the classified result.
 * \param id Service id.
 * \param enabled Desired state.
 */
static void runUsbSvcToggle(const char* id, bool enabled) {
    using Result = core::UsbServiceManager::ToggleResult;

    bool needsReplugBefore = core::UsbManager::instance().needsReplug();

    switch (core::UsbServiceManager::instance().setEnabled(id, enabled)) {
        case Result::Ok:
            Console::printf("OK: Service '%s' %s\r\n", id, enabled ? "enabled" : "disabled");
            if (core::UsbManager::instance().newlyRequiresReplug(needsReplugBefore)) {
                Console::printf("NOTE: USB replug required\r\n");
            }
            return;
        case Result::BudgetFull:
            Console::printf("ERROR: USB endpoint budget exhausted - disable another service first\r\n");
            return;
        case Result::SlotBusy:
            Console::printf("ERROR: USB slot in use by a conflicting service\r\n");
            return;
        case Result::Busy:
            Console::printf("ERROR: Service busy (endpoint borrowed) - try again later\r\n");
            return;
        case Result::NotFound:
            Console::printf("ERROR: Service '%s' not found (see USBSVC LIST)\r\n", id);
            return;
        case Result::Failed:
        default:
            Console::printf("ERROR: Failed to %s service '%s'\r\n",
                            enabled ? "enable" : "disable", id);
            return;
    }
}

/**
 * \brief USBSVC ENABLE <id> - enable a USB service (persistent).
 * \param args Service id.
 */
static void cmdUsbSvcEnable(const char* args) {
    if (!args || !*args) {
        Console::printf("Usage: USBSVC ENABLE <id>\r\n");
        return;
    }
    runUsbSvcToggle(args, true);
}

/**
 * \brief USBSVC DISABLE <id> [CONFIRM] - disable a USB service (persistent).
 *
 * Disabling "cdc" kills this serial console immediately, so it demands an
 * explicit CONFIRM argument; recovery is Settings > USB > USB Services on the badge.
 * \param args Service id, optionally followed by CONFIRM.
 */
static void cmdUsbSvcDisable(const char* args) {
    if (!args || !*args) {
        Console::printf("Usage: USBSVC DISABLE <id> [CONFIRM]\r\n");
        return;
    }

    char id[16];
    bool confirmed = false;
    const char* space = strchr(args, ' ');
    if (space) {
        size_t len = static_cast<size_t>(space - args);
        if (len >= sizeof(id)) len = sizeof(id) - 1;
        memcpy(id, args, len);
        id[len] = '\0';
        confirmed = (strcmp(space + 1, "CONFIRM") == 0);
    } else {
        strlcpy(id, args, sizeof(id));
    }

    if (strcmp(id, "cdc") == 0 && !confirmed) {
        Console::printf("WARNING: Disabling 'cdc' kills this serial console immediately.\r\n");
        Console::printf("Re-enable via badge menu: Settings > USB > USB Services.\r\n");
        Console::printf("To proceed: USBSVC DISABLE cdc CONFIRM\r\n");
        return;
    }

    runUsbSvcToggle(id, false);
}

/**
 * \brief USBSVC UNLOCK_LIMIT [minutes] - prints or stores the USB
 *        keep-unlocked time limit like Settings > USB; it applies from the
 *        next start of the mode.
 * \param args Empty, or the limit in minutes, 0 for no limit.
 */
static void cmdUsbSvcUnlockLimit(const char* args) {
    if (!args || !*args) {
        Console::printf("%u min\r\n", static_cast<unsigned>(ui::settings::usbUnlockLimitMin()));
        return;
    }
    unsigned long minutes = 0;
    if (!parseNumberArg(args, core::UsbKeepUnlocked::LIMIT_MAX_MIN + 1UL, minutes)) {
        Console::printf("Usage: USBSVC UNLOCK_LIMIT [0-%u]\r\n",
                        static_cast<unsigned>(core::UsbKeepUnlocked::LIMIT_MAX_MIN));
        return;
    }
    if (!ui::settings::saveUsbUnlockLimit(static_cast<uint16_t>(minutes))) {
        Console::printf("ERROR: Failed to store the limit\r\n");
        return;
    }
    Console::printf("OK: USB unlock limit set to %lu min\r\n", minutes);
}

/**
 * \brief Sub-command tables and dispatchers for grouped commands.
 */

static const SubCommand kNvsSubs[] = {
    {"LIST",  "[namespace]",   "List entries (optional namespace filter)", cmdNvsList},
    {"READ",  "<ns> <key>",    "Read key value",                            cmdNvsRead},
    {"DEL",   "<ns> [key]",    "Delete key, or entire namespace if omitted",cmdNvsDel},
    {"CLEAR", "YES",           "Erase NVS except security state (confirmation required)", cmdNvsClear},
    {nullptr, nullptr, nullptr, nullptr},
};
static void cmdNvs(const char* args) { dispatchSubCommand("NVS", args, kNvsSubs); }

static const SubCommand kPinSubs[] = {
    {"STATUS",       "",                      "Show PIN retries / lockout state",         cmdPinStatus},
    {"CHANGE",       "<currentPin> <newPin>", "Change badge PIN (4-8 digits)",            cmdPinChange},
    {"DURESS",       "<currentPin> <pin>",    "Arm self-destruct PIN (wipes on entry)",   cmdPinDuress},
    {"DURESS_CLEAR", "",                      "Disarm the self-destruct PIN",             cmdPinDuressClear},
    {nullptr, nullptr, nullptr, nullptr},
};
static void cmdPin(const char* args) { dispatchSubCommand("PIN", args, kPinSubs); }

static const SubCommand kTr01Subs[] = {
    {"STATUS",        "",         "Show TR01 connection status",                   cmdTr01Status},
    {"INFO",          "",         "Show TR01 chip info (ID, firmware)",            cmdTr01Info},
    {"SESSION",       "",         "Start/restart TR01 session",                    cmdTr01Session},
    {"SLOTS",         "",         "Show TR01 slot usage summary",                  cmdTr01Slots},
    {"RMEM_READ",     "<slot>",   "Read and dump R-Memory slot",                   cmdTr01RmemRead},
    {"ECC_DEL",       "<slot>",   "Delete ECC key slot",                           cmdTr01EccDel},
    {"RMEM_DEL",      "<slot>",   "Delete R-Memory slot",                          cmdTr01RmemDel},
    {"RESYNC",        "",         "Resync TR01 session and cache",                 cmdTr01Resync},
    {"CACHE_REBUILD", "",         "Rebuild TR01 cache from chip",                  cmdTr01CacheRebuild},
    {"CLEANUP",       "",         "Cleanup mismatched slots and rebuild cache",    cmdTr01Cleanup},
    {"WIPE",          "CONFIRM",  "Full factory reset (TR01, NVS, FAT), restarts", cmdTr01Wipe},
#if FEATURE_PROVISIONING
    {"PAIR_WRITE",    "<slot> <hexpub>", "Write host pubkey to empty pairing slot (1-shot)", cmdTr01PairWrite},
    {"PAIR_INVALIDATE", "<slot> CONFIRM", "PERMANENTLY invalidate a pairing slot",       cmdTr01PairInvalidate},
#endif
    {nullptr, nullptr, nullptr, nullptr},
};
static void cmdTr01(const char* args) { dispatchSubCommand("TR01", args, kTr01Subs); }

static const SubCommand kWifiSubs[] = {
    {"SCAN",    "",                       "Scan for available networks",                       cmdWifiScan},
    {"STATUS",  "",                       "Show WiFi state and saved configuration",           cmdWifiStatus},
    {"ON",      "[sta|ap|sta_ap]",        "Enable WiFi radio (STA default; AP shows password)", cmdWifiOn},
    {"OFF",     "",                       "Disable WiFi radio",                                cmdWifiOff},
    {"CONNECT", "<ssid> <password>",      "Connect to network and persist credentials",        cmdWifiConnect},
    {"TIMEOUT", "[ms]",                   "Get or set connect timeout (3000-60000 ms)",        cmdWifiTimeout},
    {"IP",      "[DHCP|STATIC <ip> <gw> <mask>]", "Get or set the IP settings of the saved network", cmdWifiIp},
    {"SECURITY", "[OPEN|WEP|WPA|WPA2|WPA3]", "Get or set the security of the saved network",   cmdWifiSecurity},
    {"FORGET",  "",                       "Clear saved WiFi configuration",                    cmdWifiForget},
    {nullptr, nullptr, nullptr, nullptr},
};
static void cmdWifi(const char* args) { dispatchSubCommand("WIFI", args, kWifiSubs); }

static const SubCommand kModuleSubs[] = {
    {"LIST",    "",        "List modules with state and errors", cmdModuleList},
    {"ENABLE",  "<name>",  "Enable a module (persistent)",       cmdModuleEnable},
    {"DISABLE", "<name>",  "Disable a module (persistent)",      cmdModuleDisable},
    {nullptr, nullptr, nullptr, nullptr},
};
static void cmdModule(const char* args) { dispatchSubCommand("MODULE", args, kModuleSubs); }

static const SubCommand kUsbSvcSubs[] = {
    {"LIST",    "",               "List USB services with state and endpoint cost", cmdUsbSvcList},
    {"ENABLE",  "<id>",           "Enable a USB service (persistent)",              cmdUsbSvcEnable},
    {"DISABLE", "<id> [CONFIRM]", "Disable a USB service (CONFIRM needed for cdc)", cmdUsbSvcDisable},
    {"UNLOCK_LIMIT", "[minutes]",     "Show or set the USB keep-unlocked limit (0 = none)", cmdUsbSvcUnlockLimit},
    {nullptr, nullptr, nullptr, nullptr},
};
static void cmdUsbSvc(const char* args) { dispatchSubCommand("USBSVC", args, kUsbSvcSubs); }

/**
 * \brief Registers all built-in serial commands.
 */
void SerialCmd::registerBuiltinCommands() {
    auto& reg = getCommandRegistry();

    reg.registerCommand({"HELP", "Show available commands", cmdHelp, "system", false});
    reg.registerCommand({"PING", "Check if device is responsive", cmdPing, "system", false});
    reg.registerCommand({"VERSION", "Show firmware version and API level", cmdVersion, "system", false});
    reg.registerCommand({"STATUS", "Show system status", cmdStatus, "system", false});
    reg.registerCommand({"MEM", "Show memory usage", cmdMem, "system", false});
    reg.registerCommand({"MEMINFO", "Show detailed memory + task info", cmdMemInfo, "system", false});
    reg.registerCommand({"CPU", "Measure aggregate CPU load (~250 ms)", cmdCpu, "system", false});
    reg.registerCommand({"ERROR_LOG", "Show error log (CLEAR to reset)", cmdErrorLog, "system", false});
    reg.registerCommand({"REBOOT", "Restart the device", cmdReboot, "system", true});
    reg.registerCommand({"BOOTLOADER", "Reboot into USB download mode (asks on the badge)", cmdBootloader, "system", true});
    reg.registerCommand({"SHIPMODE", "Enter ship mode (disconnect battery)", cmdShipMode, "system", true});
    reg.registerCommand({"PASTE", "Paste text into the active T9 input", cmdPaste, "system", true, nullptr, true});

    reg.registerCommand({"NVS", "NVS storage: LIST/READ/DEL/CLEAR", cmdNvs, "nvs", true, kNvsSubs});

    reg.registerCommand({"GET_TIME", "Show current time", cmdGetTime, "time", false});
    reg.registerCommand({"GET_DATE", "Show current date", cmdGetDate, "time", false});
    reg.registerCommand({"SET_TIME", "Set time (HH:MM:SS)", cmdSetTime, "time", false});
    reg.registerCommand({"SET_DATE", "Set date (DD.MM.YYYY or Unix timestamp)", cmdSetDate, "time", false});
    reg.registerCommand({"TZ", "Show or set the timezone offset in hours and daylight saving time (TZ [offset] | TZ DST [ON|OFF])", cmdTz, "time", true});

    reg.registerCommand({"BRIGHTNESS", "Show or set the backlight in percent (BRIGHTNESS [percent])",
                         cmdBrightness, "display", true});
    reg.registerCommand({"AUTOSLEEP", "Show or set the lock-screen sleep interval (AUTOSLEEP [minutes])",
                         cmdAutoSleep, "display", true});
    reg.registerCommand({"SET_NAME", "Set display name", cmdSetName, "display", false});
    reg.registerCommand({"SET_INFO", "Set info line 1", cmdSetInfo, "display", false});
    reg.registerCommand({"SET_INFO2", "Set info line 2", cmdSetInfo2, "display", false});

    reg.registerCommand({"PIN", "PIN management: STATUS/CHANGE/DURESS", cmdPin, "pin", true, kPinSubs, true});

    reg.registerCommand({"TR01", "TROPIC01 secure element: STATUS/INFO/SESSION/SLOTS/RMEM_*/ECC_DEL/...",
                         cmdTr01, "tr01", true, kTr01Subs});

#if FEATURE_SECURE_SERIAL
    reg.registerCommand({"AUTH", "Authenticate with PIN", cmdAuth, "auth", false, nullptr, true});
    reg.registerCommand({"LOGOUT", "End authenticated session", cmdLogout, "auth", false});
#endif

    reg.registerCommand({"WIFI", "WiFi control: SCAN/STATUS/ON/OFF/CONNECT/TIMEOUT/IP/SECURITY/FORGET",
                         cmdWifi, "wifi", true, kWifiSubs, true});

    reg.registerCommand({"MODULE", "Module control: LIST/ENABLE/DISABLE",
                         cmdModule, "module", true, kModuleSubs});

    reg.registerCommand({"USBSVC", "USB services: LIST/ENABLE/DISABLE/UNLOCK_LIMIT",
                         cmdUsbSvc, "usb", true, kUsbSvcSubs});
}

} // namespace cdc::serial
