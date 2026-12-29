/**
 * \file StripCommands.cpp
 * \brief DBG STRIP: LED strip frames under each clock lock, on battery.
 *
 * `DBG STRIP START` arms a recording of the frames a running plugin sends. It
 * begins with the first frame on battery and gives every variant kPhaseMs in
 * the order of kVariantNames; then the frames are sent as in the normal build
 * again. `DBG STRIP START NOW` begins at once, also on USB. `DBG STRIP`
 * reports the recording, which stays in RAM until the next START.
 *
 * The receiver shares the clock of the transmitter, so the read-back shows
 * wrong bits but no stretched ones; the time from the start to the last edge,
 * taken from the system timer, shows those.
 */

#include "StripCommands.h"

#include "Reply.h"
#include "StripReadback.h"
#include "cdc_hal/IPowerManager.h"
#include "plugin_manager/StripProbe.h"
#include "usb_badge/usb_cdc.h"

#include "driver/gpio.h"
#include "driver/rmt_rx.h"
#include "esp_attr.h"
#include "esp_cpu.h"
#include "esp_heap_caps.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"

#include <algorithm>
#include <atomic>
#include <cstdio>
#include <new>
#include <strings.h>

#if !FEATURE_AGENT_DEBUG
#error "StripCommands.cpp requires FEATURE_AGENT_DEBUG (env cdc_badge_agent)"
#endif

namespace cdc::agent_debug {

using plugin_manager::StripFrame;
using plugin_manager::StripProbe;

static const char* kCmd = "STRIP";

/** \brief Lock variants in recording order. */
enum Variant : size_t { CPU_MAX, APB_MAX, NO_LOCK, VARIANT_COUNT };
static constexpr const char* kVariantNames[VARIANT_COUNT] = {"cpu_max", "apb_max", "none"};

/** \brief Recording time per variant. */
static constexpr uint32_t kPhaseMs = 10000;
/** \brief Symbols the receiver holds; longer frames are not read back. */
static constexpr size_t kRxSymbols = 1024;
static constexpr uint32_t kRxMinNs = 100;
/** \brief Idle time that ends a received frame; the reset gap is longer. */
static constexpr uint32_t kRxIdleNs = 100000;
/** \brief Longest wait for the receiver after the frame. */
static constexpr uint32_t kRxWaitMs = 5;
/** \brief Text of esp_pm_dump_locks() kept per variant. */
static constexpr size_t kLockTextBytes = 1536;

struct VariantStats {
    uint32_t frames = 0;
    uint32_t sendErrors = 0;
    uint32_t badFrames = 0;    ///< Frames with a wrong or missing bit
    uint32_t wrongBits = 0;
    uint32_t firstWrong = UINT32_MAX;
    uint32_t unread = 0;       ///< Frames without a read-back
    uint32_t edgeUsMin = UINT32_MAX;
    uint32_t edgeUsMax = 0;
    uint64_t edgeUsSum = 0;
    uint32_t mhzMin = UINT32_MAX;  ///< Lowest mean CPU clock of one frame
    uint64_t cycles = 0;           ///< Of the frames whose task stayed on one core
    uint64_t cyclesUs = 0;
};

enum class State : uint8_t { IDLE, ARMED, RUNNING, DONE };
static constexpr const char* kStateNames[] = {"idle", "armed", "running", "done"};

struct Recorder {
    VariantStats stats[VARIANT_COUNT];
    char locks[VARIANT_COUNT][kLockTextBytes] = {};
    uint32_t startMs = 0;
    uint16_t pixels = 0;
    esp_err_t rxError = ESP_OK;
};

/** \brief Lives in PSRAM; allocated by the first START and kept. */
static Recorder* s_rec = nullptr;
static std::atomic<State> s_state{State::IDLE};
static bool s_onUsbToo = false;

static esp_pm_lock_handle_t s_apbLock = nullptr;
static SemaphoreHandle_t s_rxDone = nullptr;
static rmt_channel_handle_t s_rx = nullptr;
static rmt_symbol_word_t* s_rxBuffer = nullptr;
static volatile size_t s_rxCount = 0;
static volatile int64_t s_rxTimeUs = 0;

/** \brief State of the frame in flight. */
static struct {
    Variant variant;
    bool recorded;
    bool reading;
    int core;
    uint32_t cycles;
    int64_t startUs;
} s_frame;

static bool IRAM_ATTR onReceived(rmt_channel_handle_t, const rmt_rx_done_event_data_t* event, void*) {
    s_rxTimeUs = esp_timer_get_time();
    s_rxCount = event->num_symbols;
    BaseType_t woken = pdFALSE;
    xSemaphoreGiveFromISR(s_rxDone, &woken);
    return woken == pdTRUE;
}

static void closeReceiver() {
    if (s_rx) {
        rmt_disable(s_rx);
        rmt_del_channel(s_rx);
        s_rx = nullptr;
    }
    heap_caps_free(s_rxBuffer);
    s_rxBuffer = nullptr;
}

static esp_err_t openReceiver(gpio_num_t pin) {
    s_rxBuffer = static_cast<rmt_symbol_word_t*>(
        heap_caps_calloc(kRxSymbols, sizeof(rmt_symbol_word_t), MALLOC_CAP_INTERNAL | MALLOC_CAP_DMA));
    if (!s_rxBuffer) return ESP_ERR_NO_MEM;

    rmt_rx_channel_config_t config{};
    config.gpio_num = pin;
    config.clk_src = RMT_CLK_SRC_XTAL;
    config.resolution_hz = kStripTicksPerUs * 1000 * 1000;
    config.mem_block_symbols = kRxSymbols;
    config.flags.with_dma = 1;  // without DMA the driver holds the CPU at full speed
    esp_err_t err = rmt_new_rx_channel(&config, &s_rx);
    if (err != ESP_OK) return err;

    rmt_rx_event_callbacks_t callbacks{};
    callbacks.on_recv_done = onReceived;
    err = rmt_rx_register_event_callbacks(s_rx, &callbacks, nullptr);
    return err == ESP_OK ? rmt_enable(s_rx) : err;
}

static bool onBattery() {
    auto* power = hal::getPowerManagerInstance();
    return !(power && power->isUsbConnected()) && !usb_host_enumerated();
}

/** \brief Writes the lock list at the first frame of a variant. */
static void snapshotLocks(char (&out)[kLockTextBytes]) {
    if (FILE* f = fmemopen(out, sizeof(out) - 1, "w")) {
        esp_pm_dump_locks(f);
        fclose(f);
    }
}

/** \brief Starts the read-back of a frame that fits the receiver. */
static bool startReading(const StripFrame& frame) {
    if (!s_rx || !frame.rgb || stripSymbols(frame.count, frame.hasWhite) > kRxSymbols) return false;
    gpio_input_enable(static_cast<gpio_num_t>(frame.gpio));
    xSemaphoreTake(s_rxDone, 0);
    rmt_receive_config_t config{};
    config.signal_range_min_ns = kRxMinNs;
    config.signal_range_max_ns = kRxIdleNs;
    return rmt_receive(s_rx, s_rxBuffer, kRxSymbols * sizeof(rmt_symbol_word_t), &config) == ESP_OK;
}

static esp_pm_lock_handle_t beforeFrame(const StripFrame& frame, esp_pm_lock_handle_t normal) {
    s_frame.recorded = false;
    const State state = s_state.load();
    if (state == State::ARMED) {
        if (!s_onUsbToo && !onBattery()) return normal;
        s_rec->rxError = openReceiver(static_cast<gpio_num_t>(frame.gpio));
        if (s_rec->rxError != ESP_OK) closeReceiver();
        s_rec->startMs = uptimeMs();
        s_rec->pixels = frame.count;
        s_state = State::RUNNING;
    } else if (state != State::RUNNING) {
        return normal;
    }

    const size_t phase = (uptimeMs() - s_rec->startMs) / kPhaseMs;
    if (phase >= VARIANT_COUNT) {
        closeReceiver();
        s_state = State::DONE;
        return normal;
    }
    s_frame.variant = static_cast<Variant>(phase);
    s_frame.recorded = true;
    if (s_rec->stats[phase].frames == 0) snapshotLocks(s_rec->locks[phase]);
    s_frame.reading = startReading(frame);
    s_frame.core = xPortGetCoreID();
    s_frame.startUs = esp_timer_get_time();
    s_frame.cycles = esp_cpu_get_cycle_count();
    switch (s_frame.variant) {
        case APB_MAX: return s_apbLock;
        case NO_LOCK: return nullptr;
        default:      return normal;
    }
}

/** \brief Adds the mean CPU clock; the cycle counter also runs while the CPU idles. */
static void addClock(VariantStats& stats, uint32_t cycles, uint32_t us) {
    if (xPortGetCoreID() != s_frame.core || us == 0) return;
    stats.cycles += cycles;
    stats.cyclesUs += us;
    stats.mhzMin = std::min(stats.mhzMin, cycles / us);
}

static void afterFrame(const StripFrame& frame, esp_err_t err) {
    if (!s_frame.recorded) return;
    const uint32_t cycles = esp_cpu_get_cycle_count() - s_frame.cycles;
    const uint32_t us = static_cast<uint32_t>(esp_timer_get_time() - s_frame.startUs);
    VariantStats& stats = s_rec->stats[s_frame.variant];
    ++stats.frames;
    if (err != ESP_OK) ++stats.sendErrors;
    addClock(stats, cycles, us);

    if (!s_frame.reading || xSemaphoreTake(s_rxDone, pdMS_TO_TICKS(kRxWaitMs)) != pdTRUE) {
        ++stats.unread;
        if (s_frame.reading) {  // ends the reception that is still pending
            rmt_disable(s_rx);
            rmt_enable(s_rx);
        }
        return;
    }
    const uint32_t edgeUs = static_cast<uint32_t>(s_rxTimeUs - s_frame.startUs);
    stats.edgeUsMin = std::min(stats.edgeUsMin, edgeUs);
    stats.edgeUsMax = std::max(stats.edgeUsMax, edgeUs);
    stats.edgeUsSum += edgeUs;

    static_assert(sizeof(rmt_symbol_word_t) == sizeof(uint32_t));
    const StripReadback read = compareStrip(&s_rxBuffer->val, s_rxCount, frame.rgb, frame.count, frame.hasWhite);
    if (read.wrongBits == 0) return;
    ++stats.badFrames;
    stats.wrongBits += read.wrongBits;
    stats.firstWrong = std::min<uint32_t>(stats.firstWrong, read.firstWrong);
}

static constexpr StripProbe kProbe = {beforeFrame, afterFrame};

static void start(bool onUsbToo) {
    if (!plugin_manager::setStripProbe(nullptr)) { sendError(kCmd, "busy"); return; }
    closeReceiver();
    s_state = State::IDLE;
    if (!s_rxDone) s_rxDone = xSemaphoreCreateBinary();
    if (!s_apbLock) esp_pm_lock_create(ESP_PM_APB_FREQ_MAX, 0, "strip_apb", &s_apbLock);
    if (!s_rec) s_rec = core::psramAlloc<Recorder>(1).release();
    if (!s_rxDone || !s_apbLock || !s_rec) { sendError(kCmd, "no_mem"); return; }
    new (s_rec) Recorder();
    s_onUsbToo = onUsbToo;
    s_state = State::ARMED;
    if (!plugin_manager::setStripProbe(&kProbe)) { sendError(kCmd, "busy"); return; }
    Reply r(kCmd);
    r.w().key("state");
    r.w().str("armed");
    r.send();
}

static void field(core::JsonWriter& w, const char* key, int64_t value) {
    w.key(key);
    w.num(value);
}

static void writeVariant(core::JsonWriter& w, size_t variant) {
    const VariantStats& s = s_rec->stats[variant];
    const uint32_t read = s.frames - s.unread;
    w.beginObject();
    w.key("lock");
    w.str(kVariantNames[variant]);
    field(w, "frames", s.frames);
    field(w, "send_err", s.sendErrors);
    field(w, "unread", s.unread);
    field(w, "bad", s.badFrames);
    field(w, "wrong_bits", s.wrongBits);
    if (s.badFrames) field(w, "first_bit", s.firstWrong);
    if (read) {
        field(w, "edge_us_min", s.edgeUsMin);
        field(w, "edge_us_avg", static_cast<int64_t>(s.edgeUsSum / read));
        field(w, "edge_us_max", s.edgeUsMax);
    }
    if (s.cyclesUs) {
        field(w, "cpu_mhz_min", s.mhzMin);
        field(w, "cpu_mhz_avg", static_cast<int64_t>(s.cycles / s.cyclesUs));
    }
    w.key("pm_locks");
    w.str(s_rec->locks[variant]);
    w.endObject();
}

static void report() {
    Reply r(kCmd);
    auto& w = r.w();
    w.key("state");
    w.str(kStateNames[static_cast<size_t>(s_state.load())]);
    if (s_rec) {
        field(w, "leds", s_rec->pixels);
        field(w, "rx_err", s_rec->rxError);
        w.key("variants");
        w.beginArray();
        for (size_t i = 0; i < VARIANT_COUNT; ++i) writeVariant(w, i);
        w.endArray();
    }
    r.send();
}

void cmdDbgStrip(const char* args) {
    if (!args || !*args) { report(); return; }
    if (strcasecmp(args, "START") == 0) { start(false); return; }
    if (strcasecmp(args, "START NOW") == 0) { start(true); return; }
    sendError(kCmd, "bad_args");
}

}  // namespace cdc::agent_debug
