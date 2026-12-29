/**
 * \file QueryCommands.cpp
 * \brief DBG subcommands for BLE, secure element, USB and plugin state.
 *
 * All of them only read. DBG SE reports the length of every used R-Memory
 * slot and which ECC slots hold a key, never slot content.
 */

#include "QueryCommands.h"

#include "Reply.h"
#include "cdc_core/Feedback.h"
#include "cdc_core/Raii.h"
#include "cdc_core/UsbManager.h"
#include "cdc_core/UsbServiceManager.h"
#include "cdc_core/feature_flags.h"
#include "cdc_hal/IBluetoothController.h"
#include "cdc_hal/IDisplay.h"
#include "cdc_hal/ISecureElement.h"
#include "cdc_scard/ccid_debug.h"
#include "plugin_manager/PluginManager.h"
#include "plugin_manager/GpioTrigger.h"
#include "plugin_manager/HttpStats.h"
#include "plugin_manager/UartTrigger.h"

#include "mbedtls/platform_util.h"
#include "driver/gpio.h"
#include "soc/gpio_periph.h"
#include "soc/gpio_reg.h"
#include "soc/rtc_cntl_reg.h"

#include <string>
#include <strings.h>
#include <utility>
#include <vector>

#if !FEATURE_AGENT_DEBUG
#error "QueryCommands.cpp requires FEATURE_AGENT_DEBUG (env cdc_badge_agent)"
#endif

namespace cdc::agent_debug {

using hal::ISecureElement;
using hal::SeResult;

/** \brief Most R-Memory slots one DBG SE request reads. */
static constexpr uint32_t kSeSlotsPerRequest = 32;

/**
 * \brief DBG BLE: radio state and per connection role, MTU, link security,
 *        key size and CCCD subscriptions.
 * \param args Unused command arguments.
 */
void cmdDbgBle(const char* args) {
    (void)args;
    const hal::IBluetoothController* ble = hal::getBluetoothControllerInstance();
    if (!ble) {
        sendError("BLE", "unsupported");
        return;
    }
    Reply r("BLE");
    ble->debugDescribe(r.w());
    r.send();
}

static const char* seResultName(SeResult result) {
    switch (result) {
        case SeResult::OK:               return "ok";
        case SeResult::ERROR:            return "error";
        case SeResult::SESSION_REQUIRED: return "session_required";
        case SeResult::SLOT_EMPTY:       return "empty";
        case SeResult::SLOT_OCCUPIED:    return "occupied";
        case SeResult::INVALID_PARAM:    return "invalid_param";
        case SeResult::ALARM_MODE:       return "alarm";
        case SeResult::NOT_SUPPORTED:    return "not_supported";
    }
    return "unknown";
}

/**
 * \brief DBG SE: used R-Memory slots of a range with their stored length,
 *        and the ECC slots that hold a key.
 * \param args "[first [count]]": first R-Memory slot (default 0) and number
 *        of slots, 1 to kSeSlotsPerRequest (default kSeSlotsPerRequest).
 */
void cmdDbgSe(const char* args) {
    uint32_t first = 0;
    uint32_t count = kSeSlotsPerRequest;
    const char* rest = "";
    if (args && *args && (!parseNumber(args, first, &rest) || (*rest && !parseNumber(rest, count)))) {
        sendError("SE", "bad_args");
        return;
    }
    if (count == 0 || count > kSeSlotsPerRequest || first >= ISecureElement::RMEM_SLOT_COUNT ||
        count > ISecureElement::RMEM_SLOT_COUNT - first) {
        sendError("SE", "bad_args");
        return;
    }
    ISecureElement* se = hal::getSecureElementInstance();
    if (!se || !se->isSessionActive()) {
        sendError("SE", "no_session");
        return;
    }
    auto slotBuf = core::psramAlloc<uint8_t>(ISecureElement::RMEM_SLOT_SIZE_MAX);
    if (!slotBuf) {
        sendError("SE", "no_mem");
        return;
    }

    Reply r("SE");
    core::JsonWriter& w = r.w();
    w.key("slot_size");
    w.num(se->getRmemSlotSize());
    w.key("first");
    w.num(first);
    w.key("count");
    w.num(count);
    w.key("rmem");
    w.beginArray();
    for (uint32_t slot = first; slot < first + count; ++slot) {
        uint16_t len = 0;
        const SeResult result = se->rmemRead(static_cast<uint16_t>(slot), slotBuf.get(),
                                             ISecureElement::RMEM_SLOT_SIZE_MAX, &len);
        if (result == SeResult::SLOT_EMPTY) continue;
        w.beginObject();
        w.key("slot");
        w.num(slot);
        if (result == SeResult::OK) {
            w.key("len");
            w.num(len);
        } else {
            w.key("err");
            w.str(seResultName(result));
        }
        w.endObject();
    }
    w.endArray();
    mbedtls_platform_zeroize(slotBuf.get(), ISecureElement::RMEM_SLOT_SIZE_MAX);

    w.key("ecc");
    w.beginArray();
    for (uint8_t slot = 0; slot < ISecureElement::ECC_SLOT_COUNT; ++slot) {
        if (se->eccSlotUsed(slot)) w.num(slot);
    }
    w.endArray();
    r.send();
}

/**
 * \brief DBG USB: USB services with state and endpoint cost, endpoint usage,
 *        whether a replug is pending, and the CCID bulk pipe with the
 *        controller registers of its endpoints.
 * \param args Unused command arguments.
 */
void cmdDbgUsb(const char* args) {
    (void)args;
    const core::UsbServiceManager& mgr = core::UsbServiceManager::instance();
    Reply r("USB");
    core::JsonWriter& w = r.w();
    w.key("services");
    w.beginArray();
    for (uint8_t i = 0; i < mgr.count(); ++i) {
        const core::UsbServiceDesc* desc = mgr.at(i);
        if (!desc) continue;
        w.beginObject();
        w.key("id");
        w.str(desc->id);
        w.key("state");
        w.str(core::UsbServiceManager::stateName(mgr.state(i)));
        w.key("in_eps");
        w.num(desc->cost.in_eps);
        w.key("out_eps");
        w.num(desc->cost.out_eps);
        w.endObject();
    }
    w.endArray();
    const usb_ep_usage_t usage = mgr.usage();
    w.key("in_eps");
    w.num(usage.in_eps);
    w.key("in_max");
    w.num(USB_EP_BUDGET_MAX_IN);
    w.key("out_eps");
    w.num(usage.out_eps);
    w.key("out_max");
    w.num(USB_EP_BUDGET_MAX_OUT);
    w.key("needs_replug");
    w.boolean(core::UsbManager::instance().needsReplug());
    w.key("ccid");
    w.beginObject();
    ccid_driver_debug_describe(w);
    w.endObject();
    r.send();
}

/**
 * \brief DBG PLUGINS: installed plugins with version and run state, and the
 *        foreground plugin.
 * \param args Unused command arguments.
 */
void cmdDbgPlugins(const char* args) {
    (void)args;
    const plugin_manager::PluginManager& pm = plugin_manager::PluginManager::instance();
    const std::vector<std::string> ids = pm.listInstalledIds();
    const std::string active = pm.activePluginId();
    Reply r("PLUGINS");
    core::JsonWriter& w = r.w();
    w.key("active");
    if (active.empty()) {
        w.null();
    } else {
        w.str(active.c_str());
    }
    w.key("plugins");
    w.beginArray();
    for (const std::string& id : ids) {
        const auto manifest = pm.getManifest(id);
        w.beginObject();
        w.key("id");
        w.str(id.c_str());
        w.key("name");
        w.str(pm.displayName(id).c_str());
        w.key("version");
        if (manifest) {
            w.str(manifest->version.c_str());
        } else {
            w.null();
        }
        w.key("disabled");
        w.boolean(pm.isPluginDisabled(id));
        w.key("loaded");
        w.boolean(pm.isLoaded(id));
        w.key("background");
        w.boolean(pm.isRunningInBackground(id));
        w.endObject();
    }
    w.endArray();
    r.send();
}

/** \brief Writes the state of one plugin trigger as the members of an object. */
static void writeTrigger(core::JsonWriter& w, plugin_manager::PluginTrigger& trigger) {
    const auto state = trigger.debugState();
    w.key("owner");
    if (state.owner.empty()) {
        w.null();
    } else {
        w.str(state.owner.c_str());
    }
    w.key("pin");
    w.num(state.pin);
    w.key("listening");
    w.boolean(state.listening);
    w.key("resting");
    w.boolean(state.resting);
    w.key("waiting");
    w.boolean(state.waiting);
    w.key("events");
    w.num(state.events);
    w.key("wakes");
    w.num(state.wakes);
}

/**
 * \brief DBG TRIGGER: state of the plugin triggers. Lengths and counts only,
 *        never a byte of a frame.
 * \param args Unused command arguments.
 */
void cmdDbgTrigger(const char* args) {
    (void)args;
    auto& uart = plugin_manager::UartTrigger::instance();
    Reply r("TRIGGER");
    core::JsonWriter& w = r.w();
    w.key("uart");
    w.beginObject();
    writeTrigger(w, uart);
    w.key("last_len");
    w.num(static_cast<int64_t>(uart.debugLastFrameBytes()));
    w.endObject();
    w.key("gpio");
    w.beginObject();
    writeTrigger(w, plugin_manager::GpioTrigger::instance());
    w.endObject();
    r.send();
}

/**
 * \brief DBG NET: totals of the plugin HTTP transfers since the last reset.
 * \param args "RESET" sets the totals to zero after the reply is built.
 */
void cmdDbgNet(const char* args) {
    const bool reset = args && strcasecmp(args, "RESET") == 0;
    if (args && *args && !reset) {
        sendError("NET", "bad_args");
        return;
    }
    using plugin_manager::HttpPhase;
    static constexpr int64_t kUsPerMs = 1000;
    const plugin_manager::HttpStats s = plugin_manager::httpStats();
    const auto phase = [&s](HttpPhase p) { return s.phaseUs[static_cast<size_t>(p)]; };
    const int64_t network = phase(HttpPhase::Connect) + phase(HttpPhase::Headers) + phase(HttpPhase::Body);
    const int64_t wall = s.lastUs - s.firstUs;
    const std::pair<const char*, int64_t> times[] = {
        {"wall_ms", wall},
        {"connect_ms", phase(HttpPhase::Connect)},
        {"headers_ms", phase(HttpPhase::Headers)},
        {"body_ms", phase(HttpPhase::Body)},
        {"body_wait_ms", s.bodyWaitUs},
        {"body_tls_ms", phase(HttpPhase::Body) - s.bodyWaitUs},
        {"plugin_ms", s.pluginUs},
        {"idle_ms", wall - network - s.pluginUs},
        {"tick_max_ms", s.pluginMaxUs},
    };
    const std::pair<const char*, uint64_t> counts[] = {
        {"requests", s.requests},
        {"body_bytes", s.bodyBytes},
        {"ticks", s.ticks},
        {"reads", s.reads},
        {"read_bytes", s.readBytes},
        {"tick_reads_max", s.tickReadsMax},
        {"tick_bytes_max", s.tickBytesMax},
    };
    Reply r("NET");
    core::JsonWriter& w = r.w();
    for (const auto& [name, us] : times) {
        w.key(name);
        w.num(us / kUsPerMs);
    }
    for (const auto& [name, count] : counts) {
        w.key(name);
        w.num(static_cast<int64_t>(count));
    }
    if (reset) plugin_manager::httpStatsReset();
    r.send();
}

/**
 * \brief Writes the feedback trace: one entry per report with its fate and
 *        the times it was reported, handed to the main task, drawn, shown by
 *        a completed panel refresh and finished (0 = not reached), and the
 *        count of reports kept silent within a host session.
 */
void cmdDbgToasts(const char* args) {
    (void)args;
    static const char* const kStates[] = {
        "queued", "taken", "drawn", "refreshed", "done", "coalesced", "dropped", "summarized",
        "silent",
    };
    auto entries = core::psramAlloc<core::FeedbackTraceEntry>(core::Feedback::kTraceMax);
    if (!entries) {
        sendError("TOASTS", "no_mem");
        return;
    }
    const size_t count = core::Feedback::instance().trace(entries.get());
    Reply r("TOASTS");
    core::JsonWriter& w = r.w();
    w.key("rtc_lost");
    w.num(core::Feedback::instance().rtcLost());
    w.key("silent");
    w.num(core::Feedback::instance().silent());
    w.key("toasts");
    w.beginArray();
    for (size_t i = 0; i < count; i++) {
        const core::FeedbackTraceEntry& e = entries.get()[i];
        w.beginObject();
        w.key("seq");       w.num(e.seq);
        w.key("svc");       w.num(e.service);
        w.key("op");        w.num(e.op);
        w.key("res");       w.num(e.result);
        w.key("rem");       w.num(e.remaining);
        w.key("crit");      w.boolean(e.critical);
        w.key("restart");   w.boolean(e.beforeRestart);
        w.key("task");      w.str(e.task);
        w.key("state");     w.str(kStates[static_cast<size_t>(e.state)]);
        w.key("ref");       w.num(e.refSeq);
        w.key("report_ms"); w.num(e.reportMs);
        w.key("taken_ms");  w.num(e.takenMs);
        w.key("drawn_ms");  w.num(e.drawnMs);
        w.key("shown_ms");  w.num(e.refreshedMs);
        w.key("done_ms");   w.num(e.doneMs);
        w.endObject();
    }
    w.endArray();
    r.send();
}

/**
 * \brief DBG EPD: resolved panel refreshes per mode since boot, the non-full
 *        refreshes since the last FULL with the settle threshold, and the
 *        newest refreshes as [uptime ms, requested, resolved, since_full].
 */
void cmdDbgEpd(const char* args) {
    (void)args;
    static const char* const kModes[] = {"full", "fast", "partial", "light"};
    auto snap = core::psramAlloc<hal::RefreshTraceSnapshot>(1);
    if (!snap) {
        sendError("EPD", "no_mem");
        return;
    }
    hal::RefreshTraceSnapshot& t = snap[0];
    if (!hal::getDisplayInstance()->debugRefreshTrace(t)) {
        sendError("EPD", "no_trace");
        return;
    }
    Reply r("EPD");
    core::JsonWriter& w = r.w();
    w.key("since_full");   w.num(t.sinceFull);
    w.key("settle_after"); w.num(t.settleAfter);
    w.key("counts");
    w.beginObject();
    for (size_t m = 0; m < 4; m++) {
        w.key(kModes[m]);
        w.num(t.perMode[m]);
    }
    w.endObject();
    w.key("trace");
    w.beginArray();
    for (size_t i = 0; i < t.count; i++) {
        const hal::RefreshTraceEntry& e = t.entries[i];
        w.beginArray();
        w.num(e.ms);
        w.str(kModes[static_cast<size_t>(e.requested)]);
        w.str(kModes[static_cast<size_t>(e.resolved)]);
        w.num(e.sinceFull);
        w.endArray();
    }
    w.endArray();
    r.send();
}

/** \brief Pads read by DBG PADS: backlight, SPI bus, TROPIC01 CS, e-paper CS/BUSY/DC/RST. */
static constexpr gpio_num_t kDebugPads[] = {GPIO_NUM_8,  GPIO_NUM_10, GPIO_NUM_11, GPIO_NUM_12, GPIO_NUM_13,
                                            GPIO_NUM_41, GPIO_NUM_42, GPIO_NUM_45, GPIO_NUM_46};

/**
 * \brief DBG PADS: input level, IO_MUX register, output enable, output level
 *        and GPIO matrix output selection of the display and SPI pads, plus the
 *        RTC pad hold and isolation registers. Read only.
 * \param args Unused command arguments.
 */
void cmdDbgPads(const char* args) {
    (void)args;
    const uint32_t enable[2] = {REG_READ(GPIO_ENABLE_REG), REG_READ(GPIO_ENABLE1_REG)};
    const uint32_t out[2] = {REG_READ(GPIO_OUT_REG), REG_READ(GPIO_OUT1_REG)};
    Reply r("PADS");
    core::JsonWriter& w = r.w();
    w.key("pads");
    w.beginArray();
    for (gpio_num_t pad : kDebugPads) {
        const uint32_t n = static_cast<uint32_t>(pad);
        w.beginArray();
        w.num(n);
        w.num(gpio_get_level(pad));
        w.num(REG_READ(GPIO_PIN_MUX_REG[n]));
        w.num((enable[n / 32] >> (n % 32)) & 1u);
        w.num((out[n / 32] >> (n % 32)) & 1u);
        w.num(REG_READ(GPIO_FUNC0_OUT_SEL_CFG_REG + 4 * n));
        w.endArray();
    }
    w.endArray();
    w.key("dig_pad_hold");
    w.num(REG_READ(RTC_CNTL_DIG_PAD_HOLD_REG));
    w.key("rtc_pad_hold");
    w.num(REG_READ(RTC_CNTL_PAD_HOLD_REG));
    w.key("dig_iso");
    w.num(REG_READ(RTC_CNTL_DIG_ISO_REG));
    r.send();
}

}  // namespace cdc::agent_debug
