/**
 * \file BootGuard.cpp
 * \brief Crash-loop escape into the ROM download mode.
 *
 * Every boot is counted in RTC memory until its first main loop pass, or until
 * the main loop enters the SystemLock lockdown, which ends the boot on
 * purpose. A boot that panics, hits a watchdog or hangs never gets there. After
 * kMaxFailedBoots such boots in a row, the next boot sets
 * RTC_CNTL_FORCE_DOWNLOAD_BOOT and restarts into the ROM download mode
 * before anything else runs, so the host can flash without a key press.
 * A hang is ended by the RTC watchdog, armed with kBootDeadlineMs from the
 * start of app_main until the first main loop pass.
 */

#include "BootGuard.h"

#include "BootCount.h"
#include "Reply.h"
#include "agent_debug/AgentDebug.h"
#include "cdc_core/feature_flags.h"
#include "cdc_hal/IDisplay.h"
#include "cdc_log.h"
#include "serial_cmd/SubCommand.h"

#include "esp_attr.h"
#include "esp_log.h"
#include "esp_system.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "hal/wdt_hal.h"
#include "soc/rtc.h"
#include "soc/rtc_cntl_reg.h"

#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <cstring>

#if !FEATURE_AGENT_DEBUG
#error "BootGuard.cpp requires FEATURE_AGENT_DEBUG (env cdc_badge_agent)"
#endif

static const char* TAG = "BootGuard";

namespace cdc::agent_debug {

/**
 * \brief Time from the start of app_main to the first main loop pass after
 *        which the RTC watchdog resets the chip. Covers the slowest regular
 *        boot: the first one after a build profile change, which erases all
 *        512 R-Memory and 32 ECC slots of the secure element unconditionally;
 *        each erase is one command whose response is polled every 25 ms. A
 *        wipe that overruns the deadline counts as a failed boot and starts
 *        over at the next boot. The watchdog counts the RC slow clock at its
 *        nominal frequency, so the real time deviates from this value.
 */
static constexpr uint32_t kBootDeadlineMs = 180000;

static constexpr uint32_t kMsPerSecond = 1000;

RTC_NOINIT_ATTR static BootCountStore s_bootCount;

/** \brief Validity marker of BootStageStore ("BSTG"). */
static constexpr uint32_t kBootStageMagic = 0x42535447;

/** \brief Longest kept step name, terminator included. */
static constexpr size_t kBootStageLen = 24;

/** \brief Step recorded once the main loop runs. */
static constexpr const char* kStageLoop = "loop";

struct BootStageStore {
    uint32_t magic;
    char current[kBootStageLen];  ///< Step of this boot.
    char stuck[kBootStageLen];    ///< Last step of the previous boot, empty if it was kStageLoop.
};

RTC_NOINIT_ATTR static BootStageStore s_stage;

static std::atomic<bool> s_mainLoopSeen{false};

/** \brief Time after the start of app_main at which a boot still short of its
 *        main loop shows its current step on the splash. */
static constexpr uint32_t kBootWatchMs = 30000;
static constexpr uint32_t kBootWatchStackBytes = 4096;
static constexpr UBaseType_t kBootWatchPriority = 5;

/** \brief Splash subtitle buffer size. */
static constexpr size_t kBootWatchTextLen = 40;

/** \brief Arms the RTC watchdog to reset the system after kBootDeadlineMs. */
static void armBootDeadline() {
    wdt_hal_context_t rtc = RWDT_HAL_CONTEXT_DEFAULT();
    wdt_hal_init(&rtc, WDT_RWDT, 0, false);
    const auto ticks = static_cast<uint32_t>(static_cast<uint64_t>(kBootDeadlineMs) *
                                             rtc_clk_slow_freq_get_hz() / kMsPerSecond);
    wdt_hal_write_protect_disable(&rtc);
    wdt_hal_config_stage(&rtc, WDT_STAGE0, ticks, WDT_STAGE_ACTION_RESET_SYSTEM);
    wdt_hal_enable(&rtc);
    wdt_hal_write_protect_enable(&rtc);
}

static void disarmBootDeadline() {
    wdt_hal_context_t rtc = RWDT_HAL_CONTEXT_DEFAULT();
    wdt_hal_write_protect_disable(&rtc);
    wdt_hal_disable(&rtc);
    wdt_hal_write_protect_enable(&rtc);
}

/** \brief Keeps \p last as the previous boot's step unless it is kStageLoop. */
static void keepStuck(const char* last) {
    if (last[0] == '\0' || strcmp(last, kStageLoop) == 0) {
        s_stage.stuck[0] = '\0';
    } else {
        strlcpy(s_stage.stuck, last, kBootStageLen);
    }
}

/** \brief Takes the previous boot's step from RTC memory when it survived. */
static void bootStageStart() {
    const bool valid = s_stage.magic == kBootStageMagic &&
                       memchr(s_stage.current, '\0', kBootStageLen) != nullptr;
    keepStuck(valid ? s_stage.current : "");
    s_stage.magic = kBootStageMagic;
    s_stage.current[0] = '\0';
}

void bootStage(const char* name) {
    strlcpy(s_stage.current, name ? name : "", kBootStageLen);
}

const char* stuckBootStage() {
    return s_stage.stuck[0] != '\0' ? s_stage.stuck : nullptr;
}

/**
 * \brief Task that draws "stuck: <step>" on the splash once kBootWatchMs pass
 *        without a main loop pass, if the display is started; it blocks with
 *        a display that does not answer.
 */
static void bootWatchTask(void*) {
    vTaskDelay(pdMS_TO_TICKS(kBootWatchMs));
    hal::IDisplay* display = hal::getDisplayInstance();
    if (!s_mainLoopSeen.load() && display && display->getState() == core::ServiceState::STARTED) {
        char text[kBootWatchTextLen];
        snprintf(text, sizeof(text), "stuck: %s", s_stage.current);
        display->showSplash(text);
    }
    vTaskDelete(nullptr);
}

void bootGuardStart() {
    bootStageStart();
    if (xTaskCreate(bootWatchTask, "boot_watch", kBootWatchStackBytes, nullptr, kBootWatchPriority,
                    nullptr) != pdPASS) {
        ESP_LOGW(TAG, "Boot watch task not started");
    }
    if (bootCountStart(s_bootCount)) {
        ESP_LOGE(TAG, "%u boots did not reach the main loop, entering ROM download mode",
                 static_cast<unsigned>(kMaxFailedBoots));
        REG_WRITE(RTC_CNTL_OPTION1_REG, RTC_CNTL_FORCE_DOWNLOAD_BOOT);
        esp_restart();
    }
    armBootDeadline();
}

void bootGuardMainLoop() {
    if (s_mainLoopSeen.exchange(true)) return;
    switch (bootCountReached(s_bootCount)) {
        case BootFail::None:
            disarmBootDeadline();
            bootStage(kStageLoop);
            return;
        case BootFail::Panic:
            LOG_W(TAG, "DBG BOOTFAIL armed: panic at the first main loop pass");
            abort();
        case BootFail::Hang:
            LOG_W(TAG, "DBG BOOTFAIL armed: hang at the first main loop pass until the deadline");
            while (true) vTaskDelay(portMAX_DELAY);
    }
}

/**
 * \brief DBG BOOTFAIL: arms a failure for every following boot until the
 *        crash-loop escape fires, or disarms it.
 * \param args "PANIC", "HANG" or "OFF".
 */
void cmdDbgBootFail(const char* args) {
    struct Mode {
        const char* name;
        BootFail fail;
    };
    static constexpr Mode kModes[] = {
        {"OFF", BootFail::None}, {"PANIC", BootFail::Panic}, {"HANG", BootFail::Hang}};
    const size_t argLen = strlen(args);
    for (const Mode& mode : kModes) {
        if (!serial::subCommandEquals(args, argLen, mode.name)) continue;
        s_bootCount.armed = static_cast<uint8_t>(mode.fail);
        if (mode.fail != BootFail::None) LOG_W(TAG, "DBG BOOTFAIL %s armed", mode.name);
        Reply r("BOOTFAIL");
        core::JsonWriter& w = r.w();
        w.key("armed");
        w.str(mode.name);
        w.key("max_failed_boots");
        w.num(kMaxFailedBoots);
        w.key("deadline_ms");
        w.num(kBootDeadlineMs);
        r.send();
        return;
    }
    sendError("BOOTFAIL", "bad_args");
}

}  // namespace cdc::agent_debug
