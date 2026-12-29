/**
 * \file AgentDebug.cpp
 * \brief DBG serial command: screen capture, key injection and state queries.
 *
 * Every reply is one line of JSON starting with {"dbg":1. The command is
 * accepted from USB CDC only. All queries are read-only; the actions are key
 * injection through the keypad driver, the lock-screen sleep request and the
 * pause of the charger configuration service.
 */

#include "agent_debug/AgentDebug.h"

#include "AgentTask.h"
#include "BootGuard.h"
#include "CryptoCommands.h"
#include "DiagCommands.h"
#include "FrameCodec.h"
#include "FtmCommands.h"
#include "KeySpec.h"
#include "QueryCommands.h"
#include "Reply.h"
#include "StripCommands.h"
#include "cdc_core/JsonWriter.h"
#include "cdc_core/PinManager.h"
#include "cdc_core/pin_storage_c.h"
#include "cdc_core/Raii.h"
#include "cdc_core/Cp437.h"
#include "cdc_core/StringUtils.h"
#include "cdc_core/feature_flags.h"
#include "cdc_hal/IDisplay.h"
#include "cdc_hal/IKeypad.h"
#include "cdc_log.h"
#include "cdc_os_ui/AppUi.h"
#include "cdc_os_ui/Onboarding.h"
#include "cdc_ui/KeyboardInput.h"
#include "cdc_ui/ViewStack.h"
#include "cdc_views/FrameSequencer.h"
#include "serial_cmd/SerialCmd.h"
#include "serial_cmd/SubCommand.h"

#include "esp_heap_caps.h"
#include "esp_rom_crc.h"
#include "esp_system.h"
#include "esp_timer.h"
#include "mbedtls/base64.h"

#include <cstdlib>
#include <cstring>
#include <string>
#include <strings.h>

#if !FEATURE_AGENT_DEBUG
#error "AgentDebug.cpp requires FEATURE_AGENT_DEBUG (env cdc_badge_agent)"
#endif

static const char* TAG = "AgentDebug";

namespace cdc::agent_debug {

using serial::Console;
using serial::SubCommand;

/** \brief Protocol version reported by DBG HELLO. */
static constexpr int kProtoVersion = 1;

/** \brief Buffer size of an error reply line. */
static constexpr size_t kErrorLineBytes = 128;

/** \brief Buffer size of the request copy (shell line limit). */
static constexpr size_t kRequestBytes = serial::SerialCmd::CMD_BUFFER_SIZE;

/** \brief Reply output piece size; each piece is one console write. */
static constexpr size_t kPrintChunkBytes = 192;

/** \brief Base64 text size of one frame including the terminating NUL. */
static constexpr size_t kFrameB64Bytes = (kFrameBytes + 2) / 3 * 4 + 1;

/** \brief Buffer size of the CRC32 hex string. */
static constexpr size_t kCrcHexBytes = 9;

/** \brief Quiet time after the last panel refresh before the UI counts as settled. */
static constexpr uint32_t kSettleQuietMs = 250;

/** \brief Marker for a request without "#<id>". */
static constexpr long kNoRequestId = -1;

/** \brief Id of the request being handled, or kNoRequestId. */
static long s_requestId = kNoRequestId;

uint32_t uptimeMs() {
    return static_cast<uint32_t>(esp_timer_get_time() / 1000);
}

/**
 * \brief Prints one reply line in pieces of kPrintChunkBytes to USB CDC and
 *        the output hook under the console lock, so no other output lands
 *        inside it; the UART0 copy is off while the line is printed.
 * \param line Reply text without line ending.
 * \param len Length of line in bytes.
 */
void printLine(const char* line, size_t len) {
    char piece[kPrintChunkBytes + 1];
    const bool locked = console_lock();
    console_set_uart_output(false);
    for (size_t pos = 0; pos < len; pos += kPrintChunkBytes) {
        const size_t n = (len - pos < kPrintChunkBytes) ? (len - pos) : kPrintChunkBytes;
        memcpy(piece, line + pos, n);
        piece[n] = '\0';
        Console::print(piece);
    }
    Console::print("\r\n");
    console_set_uart_output(true);
    if (locked) console_unlock();
}

/** \brief Opens the reply object and writes the common leading fields. */
void writeHeader(core::JsonWriter& w, const char* cmd, bool ok) {
    w.beginObject();
    w.key("dbg");
    w.num(1);
    if (s_requestId != kNoRequestId) {
        w.key("id");
        w.num(s_requestId);
    }
    w.key("cmd");
    w.str(cmd);
    w.key("ok");
    w.boolean(ok);
}

/** \brief Formats the CRC32 of data as 8 lower-case hex digits. */
static void crcHex(const void* data, size_t len, char out[kCrcHexBytes]) {
    snprintf(out, kCrcHexBytes, "%08lx",
             static_cast<unsigned long>(
                 esp_rom_crc32_le(0, static_cast<const uint8_t*>(data), len)));
}

void closeLine(core::JsonWriter& w) {
    char crc[kCrcHexBytes];
    crcHex(w.c_str(), w.size(), crc);
    w.key("crc");
    w.str(crc);
    w.endObject();
}

/**
 * \brief Sends an error reply.
 * \param cmd Subcommand name.
 * \param code Error code, e.g. "bad_args".
 */
void sendError(const char* cmd, const char* code) {
    char line[kErrorLineBytes];
    core::JsonWriter w(line, sizeof(line));
    writeHeader(w, cmd, false);
    w.key("err");
    w.str(code);
    closeLine(w);
    printLine(w.c_str(), w.size());
}

const char* resetReasonName(esp_reset_reason_t reason) {
    switch (reason) {
        case ESP_RST_POWERON:   return "POWERON";
        case ESP_RST_EXT:       return "EXT";
        case ESP_RST_SW:        return "SW";
        case ESP_RST_PANIC:     return "PANIC";
        case ESP_RST_INT_WDT:   return "INT_WDT";
        case ESP_RST_TASK_WDT:  return "TASK_WDT";
        case ESP_RST_WDT:       return "WDT";
        case ESP_RST_DEEPSLEEP: return "DEEPSLEEP";
        case ESP_RST_BROWNOUT:  return "BROWNOUT";
        case ESP_RST_SDIO:      return "SDIO";
        default:                return "UNKNOWN";
    }
}

/**
 * \brief DBG HELLO: protocol version, capabilities, framebuffer format, reset
 *        reason and boot counter.
 * \param args Unused command arguments.
 */
static void cmdDbgHello(const char* args) {
    (void)args;
    Reply r("HELLO");
    core::JsonWriter& w = r.w();
    w.key("proto");
    w.num(kProtoVersion);
    w.key("fw");
    w.str(APP_VERSION);
    w.key("caps");
    w.beginArray();
    w.str("screen");
    w.str("view");
    w.str("key");
    w.str("sync");
    w.str("state");
    w.str("events");
    w.str("crash");
    w.str("log");
    w.str("charger");
    w.str("sleep");
    w.str("tasks");
    w.str("mem");
    w.str("bootfail");
    w.str("keys");
    w.str("spans");
    w.str("stall");
    w.str("holdcfg");
    w.str("ble");
    w.str("se");
    w.str("usb");
    w.str("plugins");
    w.str("toasts");
    w.str("epd");
    w.str("pads");
    w.str("strace");
    w.str("backstop");
    w.str("kbd");
    w.str("ftm");
    w.str("crypto");
    w.endArray();
    w.key("fb");
    w.beginObject();
    w.key("w");
    w.num(kFrameWidth);
    w.key("h");
    w.num(kFrameHeight);
    w.key("stride");
    w.num(kFrameStride);
    w.key("bpp");
    w.num(1);
    w.key("msb_first");
    w.boolean(true);
    w.key("white");
    w.num(1);
    w.endObject();
    w.key("reset");
    w.str(resetReasonName(esp_reset_reason()));
    w.key("boot");
    w.num(eventRing().boot);
    w.key("uptime_ms");
    w.num(uptimeMs());
    r.send();
}

/**
 * \brief DBG SCREEN: last frame sent to the panel as base64 with CRC32.
 * \param args Unused command arguments.
 */
static void cmdDbgScreen(const char* args) {
    (void)args;
    auto scratch = core::psramAlloc<uint8_t>(2 * kFrameBytes + kFrameB64Bytes);
    if (!scratch) {
        sendError("SCREEN", "no_mem");
        return;
    }
    uint8_t* phys = scratch.get();
    uint8_t* logical = phys + kFrameBytes;
    unsigned char* b64 = logical + kFrameBytes;

    uint32_t seq = 0;
    if (!hal::getDisplayInstance()->debugCopyFrame(phys, kFrameBytes, kLockTimeoutMs, &seq)) {
        sendError("SCREEN", "frame_busy");
        return;
    }
    if (seq == 0) {
        sendError("SCREEN", "no_frame");
        return;
    }
    toLogical(phys, logical);

    size_t b64Len = 0;
    if (mbedtls_base64_encode(b64, kFrameB64Bytes, &b64Len, logical, kFrameBytes) != 0) {
        sendError("SCREEN", "too_large");
        return;
    }

    char frameCrc[kCrcHexBytes];
    crcHex(logical, kFrameBytes, frameCrc);

    Reply r("SCREEN");
    core::JsonWriter& w = r.w();
    w.key("frame");
    w.num(seq);
    w.key("w");
    w.num(kFrameWidth);
    w.key("h");
    w.num(kFrameHeight);
    w.key("stride");
    w.num(kFrameStride);
    w.key("enc");
    w.str("b64");
    w.key("len");
    w.num(static_cast<int64_t>(kFrameBytes));
    w.key("crc32");
    w.str(frameCrc);
    w.key("data");
    w.str(reinterpret_cast<const char*>(b64));
    r.send();
}

/**
 * \brief DBG VIEW: view stack and description of the top modal or view.
 * \param args Unused command arguments.
 */
static void cmdDbgView(const char* args) {
    (void)args;
    Reply r("VIEW");
    if (!ui::ViewStack::instance().describe(r.w(), kLockTimeoutMs, true)) {
        sendError("VIEW", "viewstack_busy");
        return;
    }
    r.send();
}

/**
 * \brief DBG KEY: injects one key press, long press or chord.
 * \param args Key specification, see parseKeySpec().
 */
static void cmdDbgKey(const char* args) {
    KeySpec spec;
    if (!parseKeySpec(args, spec)) {
        sendError("KEY", "bad_args");
        return;
    }
    if (keySequenceRemaining() != 0 ||
        !hal::getKeypadInstance()->debugPress(spec.keys, spec.count, spec.holdMs)) {
        sendError("KEY", "busy");
        return;
    }
    Reply r("KEY");
    core::JsonWriter& w = r.w();
    w.key("keys");
    w.str(args);
    w.key("hold_ms");
    w.num(spec.holdMs);
    w.key("release_ms");
    w.num(uptimeMs() + spec.holdMs);
    r.send();
}

/** \brief Names of the DBG KBD keys and their keyboard events. */
struct KbdKeyName {
    const char* name;
    ui::KeyboardEvent::Kind kind;
};

static constexpr KbdKeyName kKbdKeys[] = {
    {"ENTER", ui::KeyboardEvent::Kind::ENTER},       {"ESC", ui::KeyboardEvent::Kind::ESCAPE},
    {"CANCEL", ui::KeyboardEvent::Kind::CANCEL},     {"BS", ui::KeyboardEvent::Kind::BACKSPACE},
    {"DEL", ui::KeyboardEvent::Kind::DELETE},        {"LEFT", ui::KeyboardEvent::Kind::LEFT},
    {"RIGHT", ui::KeyboardEvent::Kind::RIGHT},       {"UP", ui::KeyboardEvent::Kind::UP},
    {"DOWN", ui::KeyboardEvent::Kind::DOWN},         {"HOME", ui::KeyboardEvent::Kind::HOME},
    {"END", ui::KeyboardEvent::Kind::END},
};

/**
 * \brief DBG KBD: stands in for an external keyboard. `ON` and `OFF` set
 *        whether a keyboard counts as connected, `TEXT <text>` queues one
 *        character event per character (the shell line is CP437),
 *        `KEY <name>[+SHIFT]` queues an editing key.
 * \param args Sub-command and its argument.
 */
static void cmdDbgKbd(const char* args) {
    auto& kbd = ui::KeyboardInput::instance();
    if (!args) args = "";
    Reply r("KBD");
    core::JsonWriter& w = r.w();
    if (strcasecmp(args, "ON") == 0 || strcasecmp(args, "OFF") == 0) {
        kbd.setConnected(strcasecmp(args, "ON") == 0);
    } else if (strncasecmp(args, "TEXT ", 5) == 0) {
        const std::string utf8 = core::cp437::toUtf8(args + 5);
        unsigned queued = 0;
        for (size_t i = 0; i < utf8.size();) {
            size_t n = 1;
            while (i + n < utf8.size() && core::isUtf8Continuation(utf8[i + n])) ++n;
            ui::KeyboardEvent ev;
            if (n >= sizeof(ev.text)) break;
            std::memcpy(ev.text, utf8.data() + i, n);
            if (!kbd.post(ev)) break;
            ++queued;
            i += n;
        }
        w.key("queued");
        w.num(queued);
    } else if (strncasecmp(args, "KEY ", 4) == 0) {
        const char* name = args + 4;
        const char* plus = strchr(name, '+');
        const size_t len = plus ? static_cast<size_t>(plus - name) : strlen(name);
        ui::KeyboardEvent ev;
        bool found = false;
        for (const auto& k : kKbdKeys) {
            if (strlen(k.name) == len && strncasecmp(k.name, name, len) == 0) {
                ev.kind = k.kind;
                found = true;
            }
        }
        ev.shift = plus && strcasecmp(plus + 1, "SHIFT") == 0;
        if (!found || (plus && !ev.shift)) {
            sendError("KBD", "bad_args");
            return;
        }
        if (!kbd.post(ev)) {
            sendError("KBD", "busy");
            return;
        }
    } else {
        sendError("KBD", "bad_args");
        return;
    }
    w.key("connected");
    w.boolean(kbd.isConnected());
    r.send();
}

/**
 * \brief DBG SYNC: reports whether injection (including a DBG KEYS sequence),
 *        key dispatch, rendering and panel refresh have all finished.
 * \param args Unused command arguments.
 */
/**
 * \brief DBG ONBOARDING: starts the first-start onboarding at its prompt over
 *        the lock screen or the unlocked screen, whatever the offered flag;
 *        the run leaves the flag unchanged.
 */
static void cmdDbgOnboarding(const char* args) {
    (void)args;
    if (!ui::debugRequestOnboarding()) {
        sendError("ONBOARDING", "not_home");
        return;
    }
    Reply r("ONBOARDING");
    r.send();
}

static void cmdDbgSync(const char* args) {
    (void)args;
    bool viewDirty = false;
    if (!ui::ViewStack::instance().debugNeedsRender(kLockTimeoutMs, viewDirty)) {
        sendError("SYNC", "viewstack_busy");
        return;
    }
    hal::IKeypad* keypad = hal::getKeypadInstance();
    const uint8_t keysLeft = keySequenceRemaining();
    const bool inject = keysLeft != 0 || keypad->debugInjectActive();
    const bool keysPending = keypad->hasKey();
    const hal::DisplayDebugInfo info = hal::getDisplayInstance()->debugInfo();
    const uint32_t quietMs = info.refreshing ? 0 : uptimeMs() - info.lastDoneMs;
    const bool padlockAnim = ui::FrameSequencer::anyRunning();
    const bool settled = !inject && !keysPending && !viewDirty && !padlockAnim && !info.pending &&
                         !info.refreshing && quietMs >= kSettleQuietMs;

    Reply r("SYNC");
    core::JsonWriter& w = r.w();
    w.key("settled");
    w.boolean(settled);
    w.key("frame");
    w.num(info.frameSeq);
    w.key("inject");
    w.boolean(inject);
    w.key("keys_left");
    w.num(keysLeft);
    w.key("keys_pending");
    w.boolean(keysPending);
    w.key("view_dirty");
    w.boolean(viewDirty);
    w.key("padlock_anim");
    w.boolean(padlockAnim);
    w.key("render_pending");
    w.boolean(info.pending);
    w.key("refreshing");
    w.boolean(info.refreshing);
    w.key("quiet_ms");
    w.num(quietMs);
    r.send();
}

/**
 * \brief DBG STATE: view stack names, PIN counters, heap, uptime, reset reason,
 *        boot counter and main loop period.
 * \param args Unused command arguments.
 */
static void cmdDbgState(const char* args) {
    (void)args;
    Reply r("STATE");
    core::JsonWriter& w = r.w();
    if (!ui::ViewStack::instance().describe(w, kLockTimeoutMs, false)) {
        sendError("STATE", "viewstack_busy");
        return;
    }

    const core::PinManager& pm = core::PinManager::instance();
    w.key("pin");
    w.beginObject();
    w.key("retries");
    w.num(pm.getBadgeRetries());
    w.key("remote_retries");
    w.num(pm.getRemoteRetries());
    w.key("set");
    w.boolean(pm.isPinSet());
    w.key("openpgp_pw1_retries");
    w.num(pin_storage_openpgp_pw1_retries());
    w.key("openpgp_pw3_retries");
    w.num(pin_storage_openpgp_pw3_retries());
    w.endObject();

    hal::IDisplay* display = hal::getDisplayInstance();
    w.key("backlight");
    w.beginObject();
    w.key("on");
    w.boolean(display && display->isBacklightOn());
    w.key("duty");
    w.num(hal::appliedBacklightDuty());
    w.endObject();

    w.key("heap_free");
    w.num(static_cast<int64_t>(heap_caps_get_free_size(MALLOC_CAP_INTERNAL)));
    w.key("heap_min");
    w.num(static_cast<int64_t>(heap_caps_get_minimum_free_size(MALLOC_CAP_INTERNAL)));
    w.key("psram_free");
    w.num(static_cast<int64_t>(heap_caps_get_free_size(MALLOC_CAP_SPIRAM)));
    w.key("uptime_ms");
    w.num(uptimeMs());
    w.key("reset");
    w.str(resetReasonName(esp_reset_reason()));
    w.key("boot");
    w.num(eventRing().boot);
    w.key("loop_ms");
    w.num(lastLoopPeriodMs());
    w.key("loop_max_ms");
    w.num(eventRing().loopMaxMs);
    r.send();
}

static const SubCommand kDbgSubs[] = {
    {"HELLO",  "",                   "Protocol version, capabilities, reset reason", cmdDbgHello},
    {"SCREEN", "",                   "Last panel frame as base64 1-bit bitmap",      cmdDbgScreen},
    {"VIEW",   "",                   "View stack and description of the top view",   cmdDbgView},
    {"KEY",    "<key>[+<key>][:L|:ms]", "Inject a key press, long press or chord",   cmdDbgKey},
    {"KEYS",   "<step> [<step>...]", "Play keys and waits (~ms) with badge-side timing", cmdDbgKeys},
    {"KBD",    "ON|OFF|TEXT <text>|KEY <name>[+SHIFT]", "Stand in for an external keyboard", cmdDbgKbd},
    {"SYNC",   "",                   "Report whether the UI has settled",            cmdDbgSync},
    {"ONBOARDING", "",               "Start the onboarding prompt; the offered flag stays", cmdDbgOnboarding},
    {"STATE",  "",                   "View stack, PIN, heap, uptime and reset state", cmdDbgState},
    {"EVENTS", "",                   "Event ring from RTC memory: boot, sleep, charger", cmdDbgEvents},
    {"CRASH",  "",                   "Summary of the core dump stored in flash",     cmdDbgCrash},
    {"LOG",    "[count]",            "Newest entries of the warning and error log",  cmdDbgLog},
    {"CHARGER", "[FAULT|WATCH <s>|HOLDCFG <s>]", "BQ25895 registers (read-only); FAULT also reads REG0C", cmdDbgCharger},
    {"SLEEP",  "<seconds> [FORCE]",  "Lock-screen light sleep with a timer wakeup",  cmdDbgSleep},
    {"DEEPSLEEP", "[seconds]",       "Deep sleep now; key wakeup, plus a timer wakeup after seconds", cmdDbgDeepSleep},
    {"STRACE", "",                   "Lock-screen sleep stage trace from RTC memory", cmdDbgStrace},
    {"BACKSTOP", "<seconds>|OFF",    "Arm the sleep backstop (RTC watchdog system reset) without feeding it", cmdDbgBackstop},
    {"TASKS",  "",                   "Task list with stack low-water marks",         cmdDbgTasks},
    {"MEM",    "",                   "Heap regions",                                 cmdDbgMem},
    {"SPANS",  "",                   "Timing probes: count, last and longest duration", cmdDbgSpans},
    {"CRYPTO", "",                   "Self test and run times of the crypto layer", cmdDbgCrypto},
    {"BLE",    "",                   "BLE radio, connections, link security, subscriptions", cmdDbgBle},
    {"FTM",    "[RESP <ssid>|RESP OFF|RUN <bssid> <ch> [frames]]", "WiFi FTM responder and one initiator session", cmdDbgFtm},
    {"STRIP",  "[START [NOW]]",      "LED strip frames on battery under each clock lock", cmdDbgStrip},
    {"SE",     "[first [count]]",    "Used R-Memory slots with length, used ECC slots", cmdDbgSe},
    {"USB",    "",                   "USB services, endpoint usage, replug state",   cmdDbgUsb},
    {"PADS",   "",                   "Display and SPI pad levels and configuration, pad hold registers", cmdDbgPads},
    {"PLUGINS", "",                  "Installed plugins with run state",             cmdDbgPlugins},
    {"TRIGGER", "",                  "Plugin triggers: owner, pin, events, wakeups; no content", cmdDbgTrigger},
    {"NET",    "[RESET]",            "Plugin HTTP transfers: bytes, time per stage, reads per tick", cmdDbgNet},
    {"TOASTS", "",                   "Feedback trace: report, display and refresh times per toast", cmdDbgToasts},
    {"EPD",    "",                   "Panel refreshes per mode, count since the last FULL, newest refresh trace", cmdDbgEpd},
    {"BOOTFAIL", "PANIC|HANG|OFF",   "Fail every boot before the main loop until the crash-loop escape fires", cmdDbgBootFail},
    {nullptr, nullptr, nullptr, nullptr},
};

/**
 * \brief Removes a trailing "#<id>" from the request and stores the id.
 * \param line Mutable request text; trailing whitespace is removed as well.
 */
static void takeRequestId(char* line) {
    s_requestId = kNoRequestId;
    char* hash = strrchr(line, '#');
    if (hash && (hash == line || hash[-1] == ' ') && hash[1] >= '0' && hash[1] <= '9') {
        char* end = nullptr;
        const long id = strtol(hash + 1, &end, kDecimalBase);
        if (*end == '\0') {
            s_requestId = id;
            *hash = '\0';
        }
    }
    size_t len = strlen(line);
    while (len > 0 && line[len - 1] == ' ') line[--len] = '\0';
}

/**
 * \brief DBG dispatcher: `DBG <SUB> [args] [#<id>]`.
 * \param args Text after the command name.
 */
static void cmdDbg(const char* args) {
    char line[kRequestBytes];
    strlcpy(line, args ? args : "", sizeof(line));
    takeRequestId(line);

    if (!serial::SerialCmd::lineFromUsb()) {
        sendError("DBG", "not_usb");
        return;
    }

    const char* sub = nullptr;
    size_t subLen = 0;
    const char* rest = nullptr;
    serial::parseSubCommand(line, sub, subLen, rest);
    for (const SubCommand* e = kDbgSubs; e->name; ++e) {
        if (serial::subCommandEquals(sub, subLen, e->name)) {
            e->handler(rest);
            return;
        }
    }
    if (subLen == 0 || serial::subCommandEquals(sub, subLen, "HELP")) {
        serial::printSubCommandHelp("DBG", kDbgSubs);
        return;
    }
    sendError("DBG", "unknown_sub");
}

void registerAgentDebugCommands() {
    diagInit();
    startAgentTask();
    if (!serial::getCommandRegistry().registerCommand(
            {"DBG", "Agent debug interface (agent build only)", cmdDbg, "debug", true, kDbgSubs, true})) {
        LOG_E(TAG, "DBG command registration failed");
    }
}

}  // namespace cdc::agent_debug
