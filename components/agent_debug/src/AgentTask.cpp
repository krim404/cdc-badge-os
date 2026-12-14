/**
 * \file AgentTask.cpp
 * \brief Task dbg_watch: plays DBG KEYS sequences and reports a stalled main
 *        loop.
 *
 * The task runs one priority level above the main task, so it keeps running
 * while the main task is stuck. Key steps go through the keypad injection
 * like DBG KEY, with the timing kept on the badge: T9 multi-tap presses of a
 * sequence stay within the multi-tap timeout regardless of the host.
 */

#include "AgentTask.h"

#include "DiagCommands.h"
#include "KeySpec.h"
#include "Reply.h"
#include "cdc_core/feature_flags.h"
#include "cdc_hal/IKeypad.h"
#include "cdc_log.h"

#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

#include <atomic>

#if !FEATURE_AGENT_DEBUG
#error "AgentTask.cpp requires FEATURE_AGENT_DEBUG (env cdc_badge_agent)"
#endif

static const char* TAG = "AgentDebug";

namespace cdc::agent_debug {

/** \brief Stack size of dbg_watch in bytes. */
static constexpr uint32_t kTaskStackBytes = 4096;

/** \brief Period of dbg_watch. */
static constexpr uint32_t kTaskPeriodMs = 10;

/** \brief Pause between the release of a key and the next press of a sequence. */
static constexpr uint32_t kKeyGapMs = 100;

/** \brief Steps of the sequence; written by the main task only while none plays. */
static KeySpec s_steps[kMaxKeySteps];

/** \brief Number of steps of the playing sequence, 0 while none plays. */
static std::atomic<uint8_t> s_stepCount{0};

/** \brief Next step to start. */
static std::atomic<uint8_t> s_stepIndex{0};

/** \brief Uptime at which the next step may start; set by the main task when a
 *         sequence starts, then by dbg_watch. */
static uint32_t s_nextStepMs = 0;

uint8_t keySequenceRemaining() {
    const uint8_t count = s_stepCount.load();
    return count != 0 ? static_cast<uint8_t>(count - s_stepIndex.load()) : 0;
}

/**
 * \brief Starts the next step once the previous one has finished: a wait
 *        step arms the timer, a key step presses once the keypad is free.
 * \param keypad Keypad driver.
 */
static void playKeySequence(hal::IKeypad* keypad) {
    const uint8_t count = s_stepCount.load();
    if (count == 0) return;
    const uint32_t nowMs = uptimeMs();
    if (static_cast<int32_t>(nowMs - s_nextStepMs) < 0) return;
    const uint8_t index = s_stepIndex.load();
    if (index >= count) {
        s_stepCount.store(0);
        return;
    }
    const KeySpec& step = s_steps[index];
    if (step.count == 0) {
        s_nextStepMs = nowMs + step.holdMs;
    } else {
        if (keypad->debugInjectActive() || !keypad->debugPress(step.keys, step.count, step.holdMs)) {
            return;
        }
        s_nextStepMs = nowMs + step.holdMs + kKeyGapMs;
    }
    s_stepIndex.store(index + 1);
}

static void agentTask(void* arg) {
    (void)arg;
    hal::IKeypad* keypad = hal::getKeypadInstance();
    TickType_t lastWake = xTaskGetTickCount();
    while (true) {
        vTaskDelayUntil(&lastWake, pdMS_TO_TICKS(kTaskPeriodMs));
        playKeySequence(keypad);
        watchMainLoop();
    }
}

void startAgentTask() {
    const UBaseType_t priority = uxTaskPriorityGet(nullptr) + 1;
    if (xTaskCreate(agentTask, "dbg_watch", kTaskStackBytes, nullptr, priority, nullptr) != pdPASS) {
        LOG_E(TAG, "dbg_watch task start failed");
    }
}

/**
 * \brief DBG KEYS: plays a key sequence with the timing kept on the badge.
 * \param args Steps separated by spaces, see parseKeySequence().
 */
void cmdDbgKeys(const char* args) {
    if (s_stepCount.load() != 0 || hal::getKeypadInstance()->debugInjectActive()) {
        sendError("KEYS", "busy");
        return;
    }
    uint8_t count = 0;
    if (!parseKeySequence(args, s_steps, kMaxKeySteps, count)) {
        sendError("KEYS", "bad_args");
        return;
    }
    s_stepIndex.store(0);
    s_nextStepMs = uptimeMs();
    s_stepCount.store(count);

    Reply r("KEYS");
    r.w().key("steps");
    r.w().num(count);
    r.send();
}

}  // namespace cdc::agent_debug
