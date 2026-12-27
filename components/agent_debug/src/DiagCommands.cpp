/**
 * \file DiagCommands.cpp
 * \brief DBG subcommands for reset, crash, log, charger, sleep, task, heap
 *        and timing diagnostics, and the main loop stall report.
 *
 * The handlers, the main loop hook and the sleep callbacks run on the main
 * task; watchMainLoop() runs on dbg_watch. The event ring is shared between
 * both under s_ringLock. The charger is only read, never written.
 */

#include "DiagCommands.h"
#include "cdc_hal/WakeCause.h"

#include "BootGuard.h"
#include "ChargerDecode.h"
#include "Reply.h"
#include "agent_debug/AgentDebug.h"
#include "cdc_core/DebugProbe.h"
#include "cdc_core/MainWatchdog.h"
#include "cdc_core/SleepBackstop.h"
#include "cdc_core/SleepTrace.h"
#include "cdc_core/SystemLock.h"
#include "cdc_core/feature_flags.h"
#include "cdc_hal/IDisplay.h"
#include "cdc_hal/IPowerManager.h"
#include "cdc_hal/ISleepController.h"
#include "cdc_log.h"
#include "cdc_os_ui/SleepManager.h"
#include "cdc_ui/ViewStack.h"
#include "plugin_manager/PluginManager.h"
#include "serial_cmd/SubCommand.h"
#include "usb_badge/usb_cdc.h"

#include "esp_app_desc.h"
#include "esp_attr.h"
#include "esp_core_dump.h"
#include "esp_heap_caps.h"
#include "esp_sleep.h"
#include "esp_private/esp_sleep_internal.h"
#include "soc/rtc.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

#include <algorithm>
#include <atomic>
#include <cstdlib>
#include <cstring>
#include <ctime>

#if !FEATURE_AGENT_DEBUG
#error "DiagCommands.cpp requires FEATURE_AGENT_DEBUG (env cdc_badge_agent)"
#endif

static const char* TAG = "AgentDebug";

namespace cdc::agent_debug {

/** \brief Bounds of the DBG SLEEP duration in seconds. */
static constexpr uint32_t kMinDebugSleepS = 5;
static constexpr uint32_t kMaxDebugSleepS = 300;

/** \brief Longest timer wakeup of DBG DEEPSLEEP, in seconds (one day). */
static constexpr uint32_t kMaxDebugDeepSleepS = 86400;

/** \brief Time the reply of DBG DEEPSLEEP gets to leave over USB, in ms. */
static constexpr uint32_t kDeepSleepReplyDrainMs = 200;

/** \brief Bounds of the DBG BACKSTOP timeout in seconds. */
static constexpr uint32_t kMinBackstopS = 5;
static constexpr uint32_t kMaxBackstopS = 600;

/** \brief Bounds of the DBG CHARGER WATCH period in seconds; 0 turns it off. */
static constexpr uint32_t kMinWatchS = 5;
static constexpr uint32_t kMaxWatchS = 3600;

/** \brief Longest pause of the charger configuration service by DBG CHARGER HOLDCFG. */
static constexpr uint32_t kMaxHoldCfgS = 120;

/** \brief Time without a main loop pass after which dbg_watch reports a stall. */
static constexpr uint32_t kMainStallMs = 3000;

/** \brief Buffer size of the main_stall event line. */
static constexpr size_t kStallLineBytes = 256;

static constexpr uint64_t kUsPerSecond = 1000000ULL;
static constexpr uint32_t kMsPerSecond = 1000;

/** \brief Entries returned by DBG LOG without an argument. */
static constexpr uint32_t kLogDefaultEntries = 20;

/** \brief Buffer size of the panic reason text. */
static constexpr size_t kPanicReasonBytes = 200;

/** \brief Spare task slots for tasks created before the snapshot is taken. */
static constexpr UBaseType_t kTaskListMargin = 4;

/** \brief Owner name and priority of the sleep callbacks. */
static constexpr const char* kSleepCallbackOwner = "agent_debug";
static constexpr uint8_t kSleepCallbackPriority = 128;

RTC_NOINIT_ATTR static EventRingStore s_ring;
static portMUX_TYPE s_ringLock = portMUX_INITIALIZER_UNLOCKED;
/** \brief Whether this boot validated the ring and recorded its BOOT event. */
static bool s_ringBooted = false;

/** \brief Uptime of the previous main loop pass; valid once s_loopSeen is set. */
static std::atomic<uint32_t> s_lastLoopMs{0};
static std::atomic<bool> s_loopSeen{false};
static uint32_t s_loopPeriodMs = 0;

/** \brief Set from the pre-sleep callback until the wakeup or the next loop pass. */
static std::atomic<bool> s_asleep{false};

/** \brief Charger watch period in ms; 0 while the watch is off. */
static uint32_t s_watchPeriodMs = 0;
static uint32_t s_watchLastMs = 0;

/** \brief Last charger sample written to the ring. */
static ChargerSample s_lastSample = {};
static bool s_haveSample = false;

/** \brief Duration of the pending DBG SLEEP in seconds; 0 without a request. */
static uint32_t s_sleepRequestS = 0;
static uint32_t s_sleepEnterMs = 0;

/** \brief Whether both sleep callbacks are registered; DBG SLEEP needs them. */
static bool s_sleepCallbacksReady = false;

/** \brief Set by the pre-sleep callback; the next main loop pass records the MainLoop stage. */
static bool s_mainLoopStagePending = false;

/** \brief How long after a sleep the USB watch waits for a host to configure the badge. */
static constexpr uint32_t kUsbMountWatchMs = 15000;
/** \brief Largest elapsed time the UsbMount stage carries in its upper 16 bits. */
static constexpr uint32_t kUsbMountElapsedMax = 0xFFFF;
/** \brief USB watch after a sleep: runs from the MainLoop stage until UsbMount and
 *         compares the mount generation with the one before the sleep. */
static bool s_usbWatch = false;
static uint32_t s_usbWatchStartMs = 0;
static uint32_t s_usbWatchGeneration = 0;

const EventRingStore& eventRing() {
    return s_ring;
}

uint32_t lastLoopPeriodMs() {
    return s_loopPeriodMs;
}

/** \brief Appends one event to the ring under s_ringLock. */
static void appendEvent(uint32_t atMs, DbgEventType type, uint8_t a8, uint32_t a, uint32_t b) {
    portENTER_CRITICAL(&s_ringLock);
    eventRingAppend(s_ring, atMs, type, a8, a, b);
    portEXIT_CRITICAL(&s_ringLock);
}

bool parseNumber(const char* text, uint32_t& out, const char** rest) {
    if (!text || *text < '0' || *text > '9') return false;
    char* end = nullptr;
    const unsigned long long v = strtoull(text, &end, kDecimalBase);
    if (v > UINT32_MAX || (*end != '\0' && (!rest || *end != ' '))) return false;
    while (*end == ' ') ++end;
    if (rest) *rest = end;
    out = static_cast<uint32_t>(v);
    return true;
}

/**
 * \brief Reads REG00 to REG14 into regs; REG0C only if withFault is set.
 * \return false on an I2C error.
 */
static bool readChargerRegs(uint8_t* regs, bool withFault) {
    const hal::IPowerManager* power = hal::getPowerManagerInstance();
    const uint8_t afterFault = kChargerFaultReg + 1;
    regs[kChargerFaultReg] = 0;
    if (!power->debugReadRegs(0, kChargerFaultReg, regs)) return false;
    if (!power->debugReadRegs(afterFault, kChargerRegCount - afterFault, regs + afterFault)) {
        return false;
    }
    return !withFault || power->debugReadRegs(kChargerFaultReg, 1, regs + kChargerFaultReg);
}

/**
 * \brief Reads the charger (without REG0C) and appends a ring event.
 * \param phase Origin stored with the event.
 * \param always Append even if nothing changed since the last appended sample.
 */
static void sampleCharger(ChargerSamplePhase phase, bool always) {
    uint8_t regs[kChargerRegCount];
    if (!readChargerRegs(regs, false)) {
        LOG_W(TAG, "Charger sample: register read failed");
        return;
    }
    const ChargerSample sample = packChargerSample(regs);
    if (!always && s_haveSample && !chargerSampleChanged(s_lastSample, sample)) return;
    s_lastSample = sample;
    s_haveSample = true;
    appendEvent(uptimeMs(), DbgEventType::ChargerSample, static_cast<uint8_t>(phase),
                sample.a, sample.b);
}

/** \brief Arms the light-sleep wakeup timer with the firmware interval. */
static void restoreSleepTimer() {
    const uint32_t intervalS = hal::getSleepControllerInstance()->getLightSleepInterval();
    const esp_err_t err = intervalS > 0
        ? esp_sleep_enable_timer_wakeup(intervalS * kUsPerSecond)
        : esp_sleep_disable_wakeup_source(ESP_SLEEP_WAKEUP_TIMER);
    if (err != ESP_OK) LOG_E(TAG, "Sleep timer restore failed: %s", esp_err_to_name(err));
}

/**
 * \brief Pre-sleep callback: arms the timer and the backstop of a DBG SLEEP
 *        request and records the SleepEnter event. A charger sample is
 *        recorded for a DBG SLEEP request and while the charger watch is on.
 */
static void onPreSleep(void* context) {
    (void)context;
    const bool requested = s_sleepRequestS != 0;
    uint32_t timerS = hal::getSleepControllerInstance()->getLightSleepInterval();
    if (requested) {
        timerS = s_sleepRequestS;
        const esp_err_t err = esp_sleep_enable_timer_wakeup(timerS * kUsPerSecond);
        if (err != ESP_OK) LOG_E(TAG, "Sleep timer arm failed: %s", esp_err_to_name(err));
        core::sleepBackstopArmForTimer(err == ESP_OK ? timerS : 0);
    }
    if (requested || s_watchPeriodMs != 0) {
        sampleCharger(ChargerSamplePhase::BeforeSleep, requested);
    }
    s_sleepEnterMs = uptimeMs();
    s_usbWatchGeneration = usb_cdc_mount_generation();
    s_asleep = true;
    appendEvent(s_sleepEnterMs, DbgEventType::SleepEnter, requested ? 1 : 0, timerS, 0);
    s_mainLoopStagePending = true;
}

/**
 * \brief Wakeup callback: records the Wake event and ends a DBG SLEEP request.
 *        A charger sample is recorded for a DBG SLEEP request and while the
 *        charger watch is on.
 */
static void onWake(void* context) {
    (void)context;
    const uint32_t nowMs = uptimeMs();
    appendEvent(nowMs, DbgEventType::Wake, static_cast<uint8_t>(cdc::hal::wakeCause()),
                nowMs - s_sleepEnterMs, 0);
    const bool requested = s_sleepRequestS != 0;
    if (requested || s_watchPeriodMs != 0) {
        sampleCharger(ChargerSamplePhase::AfterWake, requested);
    }
    if (requested) {
        s_sleepRequestS = 0;
        restoreSleepTimer();
    }
    s_lastLoopMs = uptimeMs();
    s_asleep = false;
}

/**
 * \brief Validates the ring and records the BOOT event, once per boot.
 */
static void bootEventRing() {
    if (s_ringBooted) return;
    s_ringBooted = true;
    const uint32_t nowMs = uptimeMs();
    portENTER_CRITICAL(&s_ringLock);
    const bool kept = eventRingBoot(s_ring, nowMs, static_cast<uint8_t>(esp_reset_reason()));
    portEXIT_CRITICAL(&s_ringLock);
    if (!kept) LOG_I(TAG, "Event ring created");
}

void diagInit() {
    bootEventRing();
    if (!core::sleepTraceBoot()) LOG_I(TAG, "Sleep trace created");
    if (core::sleepBackstopBoot()) CDC_SLEEP_STAGE(BackstopReset, 0);
    uint32_t stalledMs = 0;
    if (core::mainWatchdogBoot(&stalledMs)) {
        appendEvent(uptimeMs(), DbgEventType::MainWatchdog, 0, stalledMs, 0);
    }
    hal::ISleepController* sleep = hal::getSleepControllerInstance();
    s_sleepCallbacksReady =
        sleep->registerPreSleepCallback(
            {kSleepCallbackOwner, onPreSleep, nullptr, kSleepCallbackPriority}) &&
        sleep->registerWakeupCallback(
            {kSleepCallbackOwner, onWake, nullptr, kSleepCallbackPriority});
    if (!s_sleepCallbacksReady) LOG_E(TAG, "Sleep callback registration failed");
}

/**
 * \brief USB watch after a sleep: records UsbMount once a host has configured
 *        the badge since the sleep began, or kUsbMountWatchMs after MainLoop
 *        without one.
 */
static void watchUsbMount(uint32_t nowMs) {
    if (!s_usbWatch) return;
    const uint32_t elapsed = nowMs - s_usbWatchStartMs;
    const bool mounted = usb_cdc_mount_generation() != s_usbWatchGeneration;
    if (!mounted && elapsed < kUsbMountWatchMs) return;
    s_usbWatch = false;
    CDC_SLEEP_STAGE(UsbMount, (mounted ? 1u : 0u) | (std::min(elapsed, kUsbMountElapsedMax) << 16));
}

void onMainLoop() {
    bootGuardMainLoop();
    const uint32_t nowMs = uptimeMs();
    s_loopPeriodMs = s_loopSeen ? nowMs - s_lastLoopMs : 0;
    s_lastLoopMs = nowMs;
    s_loopSeen = true;
    s_asleep = false;
    portENTER_CRITICAL(&s_ringLock);
    eventRingBeat(s_ring, nowMs, s_loopPeriodMs);
    portEXIT_CRITICAL(&s_ringLock);

    if (s_sleepRequestS != 0) {
        s_sleepRequestS = 0;
        ui::SleepManager::instance().debugCancelSleep();
    }

    if (s_mainLoopStagePending) {
        s_mainLoopStagePending = false;
        CDC_SLEEP_STAGE(MainLoop, 0);
        s_usbWatch = true;
        s_usbWatchStartMs = nowMs;
    }
    watchUsbMount(nowMs);

    if (s_watchPeriodMs != 0 && nowMs - s_watchLastMs >= s_watchPeriodMs) {
        s_watchLastMs = nowMs;
        sampleCharger(ChargerSamplePhase::Watch, false);
    }
}

void onLockdown() {
    bootEventRing();
    const core::SystemLock& lock = core::SystemLock::instance();
    appendEvent(uptimeMs(), DbgEventType::Lockdown, static_cast<uint8_t>(lock.getReason()),
                static_cast<uint32_t>(reinterpret_cast<uintptr_t>(lock.getDetail())), 0);
    bootGuardMainLoop();
}

void onBootSleep() {
    bootGuardMainLoop();
    bootStage("battery_sleep");
}

/**
 * \brief DBG EVENTS: boot counter and the event ring, oldest event first.
 * \param args Unused command arguments.
 */
void cmdDbgEvents(const char* args) {
    (void)args;
    EventRingStore copy;
    portENTER_CRITICAL(&s_ringLock);
    copy = s_ring;
    portEXIT_CRITICAL(&s_ringLock);
    Reply r("EVENTS");
    writeEventsJson(r.w(), copy);
    r.send();
}

/**
 * \brief Records a main loop stall in the ring and sends the main_stall
 *        event line to USB CDC, naming the tasks that hold the view stack,
 *        plugin call and panel locks.
 * \param sinceMs Time since the last main loop pass.
 */
static void reportMainStall(uint32_t sinceMs) {
    const hal::IDisplay* display = hal::getDisplayInstance();
    const struct {
        const char* key;
        uint8_t bit;
        const char* holder;
    } locks[] = {
        {"viewstack", kStallHolderViewStack, ui::ViewStack::instance().debugMutexHolder()},
        {"plugin_call", kStallHolderPluginCall,
         plugin_manager::PluginManager::instance().debugCallHolder()},
        {"panel", kStallHolderPanel, display ? display->debugPanelHolder() : nullptr},
    };
    char line[kStallLineBytes];
    core::JsonWriter w(line, sizeof(line));
    w.beginObject();
    w.key("dbg");
    w.num(1);
    w.key("evt");
    w.str("main_stall");
    w.key("ms");
    w.num(sinceMs);
    w.key("holders");
    w.beginObject();
    uint8_t held = 0;
    for (const auto& lock : locks) {
        w.key(lock.key);
        if (lock.holder) {
            held |= lock.bit;
            w.str(lock.holder);
        } else {
            w.null();
        }
    }
    w.endObject();
    closeLine(w);
    appendEvent(uptimeMs(), DbgEventType::MainStall, held, sinceMs, 0);
    if (!w.overflowed()) {
        const bool locked = console_lock();
        console_write_route(w.c_str(), w.size(), CONSOLE_ROUTE_USB);
        console_write_route("\r\n", 2, CONSOLE_ROUTE_USB);
        if (locked) console_unlock();
    }
}

void watchMainLoop() {
    static bool reported = false;
    if (!s_loopSeen || s_asleep) {
        reported = false;
        return;
    }
    const uint32_t lastMs = s_lastLoopMs;
    const uint32_t sinceMs = uptimeMs() - lastMs;
    if (sinceMs < kMainStallMs) {
        reported = false;
        return;
    }
    if (!reported) {
        reported = true;
        reportMainStall(sinceMs);
    }
}

/**
 * \brief DBG SPANS: count, last and longest duration of every timing probe.
 * \param args Unused command arguments.
 */
void cmdDbgSpans(const char* args) {
    (void)args;
    core::DebugSpanStats spans[core::kDebugSpanCapacity];
    uint32_t dropped = 0;
    const size_t count = core::debugSpanSnapshot(spans, dropped);
    Reply r("SPANS");
    core::JsonWriter& w = r.w();
    w.key("spans");
    w.beginArray();
    for (size_t i = 0; i < count; ++i) {
        w.beginObject();
        w.key("name");
        w.str(spans[i].name);
        w.key("count");
        w.num(spans[i].count);
        w.key("last_us");
        w.num(spans[i].lastUs);
        w.key("max_us");
        w.num(spans[i].maxUs);
        w.endObject();
    }
    w.endArray();
    w.key("dropped");
    w.num(dropped);
    r.send();
}

/**
 * \brief DBG CRASH: reset reason and the summary of the core dump in flash.
 *
 * "present" is false for a missing partition (ESP_ERR_NOT_FOUND) and for a
 * blank partition or a size word outside it (ESP_ERR_INVALID_SIZE). A stored
 * dump that fails the check has "present" true and "check" other than ESP_OK.
 *
 * \param args Unused command arguments.
 */
void cmdDbgCrash(const char* args) {
    (void)args;
    auto summary = core::psramAlloc<esp_core_dump_summary_t>(1);
    if (!summary) {
        sendError("CRASH", "no_mem");
        return;
    }
    Reply r("CRASH");
    core::JsonWriter& w = r.w();
    w.key("reset");
    w.str(resetReasonName(esp_reset_reason()));
    w.key("boot");
    w.num(s_ring.boot);

    char fwSha[APP_ELF_SHA256_SZ] = {};
    (void)esp_app_get_elf_sha256(fwSha, sizeof(fwSha));
    w.key("fw_elf_sha");
    w.str(fwSha);

    const esp_err_t check = esp_core_dump_image_check();
    w.key("present");
    w.boolean(check != ESP_ERR_NOT_FOUND && check != ESP_ERR_INVALID_SIZE);
    w.key("check");
    w.str(esp_err_to_name(check));
    const bool haveSummary = check == ESP_OK && esp_core_dump_get_summary(summary.get()) == ESP_OK;
    w.key("summary");
    w.boolean(haveSummary);
    if (haveSummary) {
        const esp_core_dump_summary_t& s = *summary.get();
        char task[sizeof(s.exc_task) + 1] = {};
        memcpy(task, s.exc_task, sizeof(s.exc_task));
        char dumpSha[APP_ELF_SHA256_SZ] = {};
        memcpy(dumpSha, s.app_elf_sha256, sizeof(dumpSha) - 1);
        w.key("task");
        w.str(task);
        w.key("dump_elf_sha");
        w.str(dumpSha);
        w.key("pc");
        w.num(s.exc_pc);
        w.key("exc_cause");
        w.num(s.ex_info.exc_cause);
        w.key("exc_vaddr");
        w.num(s.ex_info.exc_vaddr);
        w.key("bt_corrupted");
        w.boolean(s.exc_bt_info.corrupted);
        w.key("bt");
        w.beginArray();
        const size_t btCap = sizeof(s.exc_bt_info.bt) / sizeof(s.exc_bt_info.bt[0]);
        for (size_t i = 0; i < s.exc_bt_info.depth && i < btCap; ++i) w.num(s.exc_bt_info.bt[i]);
        w.endArray();

        char reason[kPanicReasonBytes] = {};
        if (esp_core_dump_get_panic_reason(reason, sizeof(reason)) == ESP_OK) {
            w.key("reason");
            w.str(reason);
        }
    }
    r.send();
}

/**
 * \brief DBG LOG: newest entries of the warning and error log.
 * \param args Optional maximum number of entries.
 */
void cmdDbgLog(const char* args) {
    uint32_t want = kLogDefaultEntries;
    if (args && *args && (!parseNumber(args, want) || want == 0)) {
        sendError("LOG", "bad_args");
        return;
    }
    auto entries = core::psramAlloc<error_log_entry_t>(ERROR_LOG_MAX_ENTRIES);
    if (!entries) {
        sendError("LOG", "no_mem");
        return;
    }
    const size_t count = error_log_get_entries(entries.get(), ERROR_LOG_MAX_ENTRIES);
    Reply r("LOG");
    core::JsonWriter& w = r.w();
    w.key("count");
    w.num(static_cast<int64_t>(count));
    w.key("entries");
    w.beginArray();
    for (size_t i = count > want ? count - want : 0; i < count; ++i) {
        const error_log_entry_t& e = entries.get()[i];
        w.beginObject();
        w.key("t");
        w.num(e.timestamp_ms);
        w.key("level");
        w.str(e.level == CDC_LOG_LEVEL_ERROR ? "E" : "W");
        w.key("msg");
        w.str(e.message);
        w.endObject();
    }
    w.endArray();
    r.send();
}

/**
 * \brief DBG CHARGER: raw and decoded BQ25895 registers.
 * \param args Empty, "FAULT" to include REG0C, "WATCH <seconds>" or
 *        "HOLDCFG <seconds>".
 */
void cmdDbgCharger(const char* args) {
    const char* sub = nullptr;
    size_t subLen = 0;
    const char* rest = nullptr;
    serial::parseSubCommand(args ? args : "", sub, subLen, rest);

    hal::IPowerManager* power = hal::getPowerManagerInstance();
    if (serial::subCommandEquals(sub, subLen, "HOLDCFG")) {
        uint32_t seconds = 0;
        if (!parseNumber(rest, seconds) || seconds > kMaxHoldCfgS) {
            sendError("CHARGER", "bad_args");
            return;
        }
        power->debugHoldConfig(seconds);
        if (seconds != 0) {
            LOG_W(TAG, "Charger configuration service paused for %lu s",
                  static_cast<unsigned long>(seconds));
        }
        Reply r("CHARGER");
        r.w().key("hold_s");
        r.w().num(seconds);
        r.send();
        return;
    }

    if (serial::subCommandEquals(sub, subLen, "WATCH")) {
        uint32_t seconds = 0;
        if (!parseNumber(rest, seconds) || seconds > kMaxWatchS ||
            (seconds != 0 && seconds < kMinWatchS)) {
            sendError("CHARGER", "bad_args");
            return;
        }
        s_watchPeriodMs = seconds * kMsPerSecond;
        s_watchLastMs = uptimeMs();
        if (seconds != 0) sampleCharger(ChargerSamplePhase::Watch, false);
        Reply r("CHARGER");
        r.w().key("watch_s");
        r.w().num(seconds);
        r.send();
        return;
    }

    const bool withFault = serial::subCommandEquals(sub, subLen, "FAULT");
    if (subLen != 0 && !withFault) {
        sendError("CHARGER", "bad_args");
        return;
    }
    uint8_t regs[kChargerRegCount];
    if (!readChargerRegs(regs, withFault)) {
        sendError("CHARGER", "charger_io");
        return;
    }
    Reply r("CHARGER");
    writeChargerJson(r.w(), regs, withFault);
    r.w().key("watch_s");
    r.w().num(s_watchPeriodMs / kMsPerSecond);
    r.w().key("hold_s");
    r.w().num(power->debugHoldRemainingS());
    r.send();
}

/**
 * \brief DBG SLEEP: requests one lock-screen light sleep with a timer wakeup.
 *
 * Refused unless debugSleepGuard() allows it for the charger registers read
 * here; FORCE skips that check.
 *
 * \param args Duration in seconds, kMinDebugSleepS to kMaxDebugSleepS,
 *             optionally followed by "FORCE".
 */
void cmdDbgSleep(const char* args) {
    uint32_t seconds = 0;
    const char* rest = "";
    const bool parsed = parseNumber(args, seconds, &rest);
    const bool force = serial::subCommandEquals(rest, strlen(rest), "FORCE");
    if (!parsed || seconds < kMinDebugSleepS || (*rest != '\0' && !force)) {
        sendError("SLEEP", "bad_args");
        return;
    }
    if (seconds > kMaxDebugSleepS) {
        sendError("SLEEP", "too_large");
        return;
    }
    if (!s_sleepCallbacksReady) {
        sendError("SLEEP", "unsupported");
        return;
    }
    if (ui::ViewStack::instance().depth() != 1) {
        sendError("SLEEP", "not_lockscreen");
        return;
    }
    ui::SleepManager& sleepManager = ui::SleepManager::instance();
    if (sleepManager.isSleepInhibited()) {
        sendError("SLEEP", "busy");
        return;
    }
    uint8_t regs[kChargerRegCount];
    const bool readable = readChargerRegs(regs, false);
    switch (debugSleepGuard(readable ? regs : nullptr, force)) {
        case SleepGuard::ChargerUnreadable:
            sendError("SLEEP", "charger_io");
            return;
        case SleepGuard::InputNotLimited:
            sendError("SLEEP", "input_not_limited");
            return;
        case SleepGuard::Allowed:
            break;
    }
    if (force) {
        LOG_W(TAG, "DBG SLEEP %lu forced, input current limit not checked",
              static_cast<unsigned long>(seconds));
    }
    s_sleepRequestS = seconds;
    sleepManager.debugRequestSleep();
    Reply r("SLEEP");
    r.w().key("sleep_s");
    r.w().num(seconds);
    r.w().key("forced");
    r.w().boolean(force);
    r.send();
}

void cmdDbgDeepSleep(const char* args) {
    uint32_t seconds = 0;
    if (args && *args && (!parseNumber(args, seconds) || seconds > kMaxDebugDeepSleepS)) {
        sendError("DEEPSLEEP", "bad_args");
        return;
    }
    hal::ISleepController* sleep = hal::getSleepControllerInstance();
    if (!sleep || !s_sleepCallbacksReady) {
        sendError("DEEPSLEEP", "unsupported");
        return;
    }
    if (ui::ViewStack::instance().depth() != 1) {
        sendError("DEEPSLEEP", "not_lockscreen");
        return;
    }
    Reply r("DEEPSLEEP");
    r.w().key("timer_s");
    r.w().num(seconds);
    r.send();
    console_flush();
    vTaskDelay(pdMS_TO_TICKS(kDeepSleepReplyDrainMs));
    LOG_W(TAG, "DBG DEEPSLEEP, timer %lu s", static_cast<unsigned long>(seconds));
    if (seconds > 0) sleep->setWakeupTime(time(nullptr) + static_cast<time_t>(seconds));
    ui::SleepManager::instance().enterDeepSleep();
}

static const char* sleepStageName(uint8_t stage) {
    using core::SleepStage;
    switch (static_cast<SleepStage>(stage)) {
        case SleepStage::LoopEnter:     return "LOOP_ENTER";
        case SleepStage::IconRendered:  return "ICON_RENDERED";
        case SleepStage::TimerArmed:    return "TIMER_ARMED";
        case SleepStage::PreCallbacks:  return "PRE_CALLBACKS";
        case SleepStage::GpioPrepared:  return "GPIO_PREPARED";
        case SleepStage::GpioArmed:     return "GPIO_ARMED";
        case SleepStage::SleepStart:    return "SLEEP_START";
        case SleepStage::SleepReturn:   return "SLEEP_RETURN";
        case SleepStage::KeypadSampled: return "KEYPAD_SAMPLED";
        case SleepStage::GpioRecovered: return "GPIO_RECOVERED";
        case SleepStage::WakeCallbacks: return "WAKE_CALLBACKS";
        case SleepStage::Decided:       return "DECIDED";
        case SleepStage::Refreshed:     return "REFRESHED";
        case SleepStage::LoopExit:      return "LOOP_EXIT";
        case SleepStage::Reenumerated:  return "REENUMERATED";
        case SleepStage::MainLoop:      return "MAIN_LOOP";
        case SleepStage::BackstopArmed: return "BACKSTOP_ARMED";
        case SleepStage::BackstopReset: return "BACKSTOP_RESET";
        case SleepStage::BeaconWindow:  return "BEACON_WINDOW";
        case SleepStage::UsbMount:      return "USB_MOUNT";
    }
    return "UNKNOWN";
}

/**
 * \brief DBG STRACE: the lock-screen sleep stage trace from RTC memory,
 *        oldest stage first, as [uptime ms, boot, stage, arg].
 * \param args Unused command arguments.
 */
void cmdDbgStrace(const char* args) {
    (void)args;
    static core::SleepTraceSnapshot snap;
    core::sleepTraceSnapshot(snap);
    Reply r("STRACE");
    r.w().key("boot");
    r.w().num(snap.boot);
    r.w().key("total");
    r.w().num(snap.total);
    r.w().key("backstop_arms");
    r.w().num(snap.backstopArms);
    r.w().key("backstop_armed");
    r.w().boolean(snap.backstopArmed);
    r.w().key("slow_clk");
    r.w().num(static_cast<int64_t>(rtc_clk_slow_src_get()));
    r.w().key("rc_fast_in_sleep");
    r.w().num(esp_sleep_sub_mode_dump_config(nullptr)[ESP_SLEEP_RTC_USE_RC_FAST_MODE]);
    r.w().key("rc_fast_kept_by_init");
    r.w().boolean(hal::getSleepControllerInstance()->debugRcFastKeptByInit());
    r.w().key("trace");
    r.w().beginArray();
    for (size_t i = 0; i < snap.count; ++i) {
        const core::SleepTraceEntry& e = snap.entries[i];
        r.w().beginArray();
        r.w().num(e.uptimeMs);
        r.w().num(e.boot);
        r.w().str(sleepStageName(e.stage));
        r.w().num(e.arg);
        r.w().endArray();
    }
    r.w().endArray();
    r.send();
}

/**
 * \brief DBG BACKSTOP: arms the sleep backstop, counting in sleep too, so it
 *        resets the badge after the timeout unless disarmed or re-armed by a
 *        sleep; OFF disarms it.
 * \param args Timeout in seconds, kMinBackstopS to kMaxBackstopS, or "OFF".
 */
void cmdDbgBackstop(const char* args) {
    if (serial::subCommandEquals(args, strlen(args), "OFF")) {
        core::sleepBackstopDisarm();
    } else {
        uint32_t seconds = 0;
        if (!parseNumber(args, seconds, nullptr) || seconds < kMinBackstopS ||
            seconds > kMaxBackstopS) {
            sendError("BACKSTOP", "bad_args");
            return;
        }
        core::sleepBackstopArm(seconds, true);
    }
    Reply r("BACKSTOP");
    r.w().key("armed");
    r.w().boolean(core::sleepBackstopArmed());
    r.send();
}

static const char* taskStateName(eTaskState state) {
    switch (state) {
        case eRunning:   return "RUN";
        case eReady:     return "RDY";
        case eBlocked:   return "BLK";
        case eSuspended: return "SUS";
        case eDeleted:   return "DEL";
        default:         return "INV";
    }
}

/**
 * \brief DBG TASKS: name, priority, stack low-water mark and state per task,
 *        all from one uxTaskGetSystemState() snapshot.
 * \param args Unused command arguments.
 */
void cmdDbgTasks(const char* args) {
    (void)args;
#if CONFIG_FREERTOS_USE_TRACE_FACILITY
    const UBaseType_t capacity = uxTaskGetNumberOfTasks() + kTaskListMargin;
    auto tasks = core::psramAlloc<TaskStatus_t>(capacity);
    if (!tasks) {
        sendError("TASKS", "no_mem");
        return;
    }
    const UBaseType_t count = uxTaskGetSystemState(tasks.get(), capacity, nullptr);
    if (count == 0) {
        sendError("TASKS", "busy");
        return;
    }
    Reply r("TASKS");
    core::JsonWriter& w = r.w();
    w.key("tasks");
    w.beginArray();
    for (UBaseType_t i = 0; i < count; ++i) {
        const TaskStatus_t& t = tasks.get()[i];
        w.beginObject();
        w.key("name");
        w.str(t.pcTaskName);
        w.key("prio");
        w.num(t.uxCurrentPriority);
        w.key("stack_min_free");
        w.num(t.usStackHighWaterMark);
        w.key("state");
        w.str(taskStateName(t.eCurrentState));
        w.endObject();
    }
    w.endArray();
    r.send();
#else
    sendError("TASKS", "unsupported");
#endif
}

/**
 * \brief DBG MEM: free, allocated, largest block and low-water mark per heap region.
 * \param args Unused command arguments.
 */
void cmdDbgMem(const char* args) {
    (void)args;
    static const struct {
        const char* name;
        uint32_t caps;
    } kRegions[] = {
        {"internal", MALLOC_CAP_INTERNAL},
        {"dma", MALLOC_CAP_DMA},
        {"psram", MALLOC_CAP_SPIRAM},
        {"rtc", MALLOC_CAP_RTCRAM},
    };
    Reply r("MEM");
    core::JsonWriter& w = r.w();
    w.key("regions");
    w.beginArray();
    for (const auto& region : kRegions) {
        multi_heap_info_t info;
        heap_caps_get_info(&info, region.caps);
        w.beginObject();
        w.key("name");
        w.str(region.name);
        w.key("free");
        w.num(static_cast<int64_t>(info.total_free_bytes));
        w.key("allocated");
        w.num(static_cast<int64_t>(info.total_allocated_bytes));
        w.key("largest");
        w.num(static_cast<int64_t>(info.largest_free_block));
        w.key("min_free");
        w.num(static_cast<int64_t>(info.minimum_free_bytes));
        w.endObject();
    }
    w.endArray();
    r.send();
}

}  // namespace cdc::agent_debug
