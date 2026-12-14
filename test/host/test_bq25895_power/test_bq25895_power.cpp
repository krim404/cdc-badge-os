/**
 * \file
 * \brief Host unit test for the BQ25895 thermal derating and write check.
 *
 * Compiles components/cdc_hal/src/BQ25895Power.cpp on the host against a
 * register model of the BQ25895 on a fake I2C bus 0. An ADC conversion
 * started with CONV_START finishes after a set number of REG02 reads and then
 * loads the next battery voltage and TS values. Covers the charge current the
 * configuration service writes for a series of TS (thermistor) values, and the
 * answer of isWriteSafe() for input power, battery voltage and ADC failures.
 */

#include "../../../components/cdc_hal/src/BQ25895Power.cpp"

#include <unity.h>

#include <cstring>
#include <vector>

using cdc::hal::BQ25895Power;
using cdc::hal::I2cDeviceHandle;
using cdc::hal::II2cBus;

/** \brief Register addresses and power-on defaults of the model (TI SLUSC88C). */
static constexpr uint8_t kRegCount = 0x15;
static constexpr uint8_t kReg00 = 0x00;
static constexpr uint8_t kReg02 = 0x02;
static constexpr uint8_t kReg03 = 0x03;
static constexpr uint8_t kReg04 = 0x04;
static constexpr uint8_t kReg06 = 0x06;
static constexpr uint8_t kReg07 = 0x07;
static constexpr uint8_t kReg0B = 0x0B;
static constexpr uint8_t kReg0E = 0x0E;
static constexpr uint8_t kReg10 = 0x10;
static constexpr uint8_t kReg14 = 0x14;
static constexpr uint8_t kPor00 = 0x48;
static constexpr uint8_t kPor02 = 0x3D;
static constexpr uint8_t kPor03 = 0x3A;
static constexpr uint8_t kPor04 = 0x20;
static constexpr uint8_t kPor06 = 0x5E;
static constexpr uint8_t kPor07 = 0x9D;
static constexpr uint8_t kPart14 = 0x39;  // PN 111 (BQ25895)

static constexpr uint8_t kConvStart = 0x80;   // REG02[7]
static constexpr uint8_t kPgStat = 0x04;      // REG0B[2]
static constexpr uint8_t kIchgMask = 0x7F;
static constexpr uint8_t kIchg1024 = 16;      // 64 mA steps
static constexpr uint8_t kIchg512 = 8;

/**
 * \brief TSPCT codes (21 % + code x 0.465 % of REGN) for board temperatures
 *        with R7 5.1 kOhm, R19 30 kOhm and TH2 10 kOhm, B 3435 K.
 */
static constexpr uint8_t kTs25C = 83;   // 59.6 %
static constexpr uint8_t kTs41C = 59;   // 48.4 %, at or above the 40 C limit
static constexpr uint8_t kTs39C = 60;   // 48.9 %, between 38 C and 40 C
static constexpr uint8_t kTs37C = 63;   // 50.3 %, below 38 C
static constexpr uint8_t kTs9C = 104;   // 69.4 %, at or below the 10 C limit
static constexpr uint8_t kTs11C = 103;  // 68.9 %, between 10 C and 12 C
static constexpr uint8_t kTs13C = 100;  // 67.5 %, above 12 C

/** \brief BATV codes (2304 mV + code x 20 mV). */
static constexpr uint8_t kBatv3404 = 55;
static constexpr uint8_t kBatv3384 = 54;
static constexpr uint8_t kBatv4004 = 85;

// ---------------------------------------------------------------------------
// BQ25895 register model on a fake I2C bus 0
// ---------------------------------------------------------------------------

struct Write {
    uint8_t reg;
    uint8_t value;
};

class FakeBus : public II2cBus {
public:
    uint8_t regs[kRegCount] = {};
    std::vector<Write> writes;
    bool failReads = false;
    /** \brief REG02 reads a conversion takes; negative never finishes. */
    int conversionReads = 1;
    int pendingReads = 0;
    uint8_t nextBatv = 0;
    uint8_t nextTs = 0;

    void powerOnReset() {
        memset(regs, 0, sizeof(regs));
        regs[kReg00] = kPor00;
        regs[kReg02] = kPor02;
        regs[kReg03] = kPor03;
        regs[kReg04] = kPor04;
        regs[kReg06] = kPor06;
        regs[kReg07] = kPor07;
        regs[kReg14] = kPart14;
    }

    /** \brief Number of conversions started since the last clear. */
    unsigned conversionsStarted() const {
        unsigned n = 0;
        for (const Write& w : writes) {
            if (w.reg == kReg02 && (w.value & kConvStart)) ++n;
        }
        return n;
    }

    /** \brief REG04 values written since the last clear. */
    std::vector<uint8_t> chargeCurrentWrites() const {
        std::vector<uint8_t> out;
        for (const Write& w : writes) {
            if (w.reg == kReg04) out.push_back(w.value & kIchgMask);
        }
        return out;
    }

    bool init() override { return true; }
    bool start() override { return true; }
    void stop() override {}
    cdc::core::ServiceState getState() const override {
        return cdc::core::ServiceState::INITIALIZED;
    }
    const char* getName() const override { return "fake_i2c0"; }

    esp_err_t addDevice(uint8_t, I2cDeviceHandle* out) override {
        *out = this;
        return ESP_OK;
    }
    esp_err_t writeReg(I2cDeviceHandle, uint8_t reg, const uint8_t* data, size_t len) override {
        if (len != 1 || reg >= kRegCount) return ESP_FAIL;
        regs[reg] = data[0];
        writes.push_back({reg, data[0]});
        if (reg == kReg02 && (data[0] & kConvStart)) pendingReads = conversionReads;
        return ESP_OK;
    }
    esp_err_t readReg(I2cDeviceHandle, uint8_t reg, uint8_t* data, size_t len) override {
        if (failReads || len != 1 || reg >= kRegCount) return ESP_FAIL;
        if (reg == kReg02 && (regs[kReg02] & kConvStart) && pendingReads >= 0 &&
            pendingReads-- == 0) {
            regs[kReg02] &= ~kConvStart;
            regs[kReg0E] = nextBatv;
            regs[kReg10] = nextTs;
        }
        data[0] = regs[reg];
        return ESP_OK;
    }
    esp_err_t writeRaw(uint8_t, const uint8_t*, size_t) override { return ESP_FAIL; }
    esp_err_t readRaw(uint8_t, uint8_t*, size_t) override { return ESP_FAIL; }
    esp_err_t writeReadRaw(uint8_t, const uint8_t*, size_t, uint8_t*, size_t) override {
        return ESP_FAIL;
    }
    bool probe(uint8_t) override { return true; }
    esp_err_t eepromRead(uint8_t, cdc::hal::EepromAddressing, uint16_t, uint8_t*, size_t) override { return ESP_FAIL; }
    esp_err_t eepromWrite(uint8_t, cdc::hal::EepromAddressing, uint16_t, const uint8_t*, size_t) override { return ESP_FAIL; }
};

static FakeBus s_bus;

namespace cdc::hal {
II2cBus* getI2cBus0() { return &s_bus; }
}  // namespace cdc::hal

namespace cdc::core {
EventBus& EventBus::instance() {
    static EventBus bus;
    return bus;
}
bool EventBus::publish(EventType, uint32_t) { return true; }
}  // namespace cdc::core

// ---------------------------------------------------------------------------
// Platform stubs
// ---------------------------------------------------------------------------

static esp_timer_create_args_t s_timerArgs;

static int64_t s_nowUs = 0;

int64_t esp_timer_get_time(void) { return s_nowUs; }

esp_err_t esp_timer_create(const esp_timer_create_args_t* args, esp_timer_handle_t* out) {
    s_timerArgs = *args;
    *out = reinterpret_cast<esp_timer_handle_t>(&s_timerArgs);
    return ESP_OK;
}

esp_err_t esp_timer_start_periodic(esp_timer_handle_t, uint64_t) { return ESP_OK; }
esp_err_t esp_timer_delete(esp_timer_handle_t) { return ESP_OK; }
const char* esp_err_to_name(esp_err_t) { return "error"; }
void vTaskDelay(TickType_t) {}
extern "C" void log_write(log_level_t, const char*, const char*, ...) {}

// ---------------------------------------------------------------------------
// Helpers
// ---------------------------------------------------------------------------

/** \brief Runs one pass of the periodic esp_timer service. */
static void runService() {
    TEST_ASSERT_NOT_NULL(s_timerArgs.callback);
    s_timerArgs.callback(s_timerArgs.arg);
}

/** \brief Charge current code the chip holds. */
static uint8_t chargeCurrent() { return s_bus.regs[kReg04] & kIchgMask; }

/** \brief Initializes \p pm with input power present and the board at \p ts. */
static void initWithInput(BQ25895Power& pm, uint8_t ts) {
    s_bus.regs[kReg0B] = kPgStat;
    s_bus.nextTs = ts;
    TEST_ASSERT_TRUE(pm.init());
}

void setUp() {
    s_bus.powerOnReset();
    s_bus.writes.clear();
    s_bus.failReads = false;
    s_bus.conversionReads = 1;
    s_bus.pendingReads = 0;
    s_bus.nextBatv = kBatv4004;
    s_bus.nextTs = kTs25C;
    s_timerArgs = {};
    s_nowUs = 0;
}

void tearDown() {}

// ---------------------------------------------------------------------------
// Input power state
// ---------------------------------------------------------------------------

void test_input_loss_seen_without_interrupt() {
    BQ25895Power pm;
    initWithInput(pm, kTs25C);
    TEST_ASSERT_TRUE(pm.isUsbConnected());

    // USB removed, and its INT pulse never reached the firmware.
    s_bus.regs[kReg0B] = 0;
    s_nowUs = 1000000;
    pm.update();
    TEST_ASSERT_TRUE(pm.isUsbConnected());
    s_nowUs = 6000000;
    pm.update();
    TEST_ASSERT_FALSE(pm.isUsbConnected());
}

// ---------------------------------------------------------------------------
// Thermal derating
// ---------------------------------------------------------------------------

void test_full_charge_current_inside_band() {
    BQ25895Power pm;
    initWithInput(pm, kTs25C);
    TEST_ASSERT_EQUAL_UINT8(kIchg1024, chargeCurrent());
}

void test_charge_current_follows_ts_values_with_hysteresis() {
    BQ25895Power pm;
    initWithInput(pm, kTs25C);
    s_bus.writes.clear();

    struct Step {
        uint8_t ts;
        uint8_t ichg;
    };
    const Step series[] = {
        {kTs41C, kIchg512}, {kTs39C, kIchg512}, {kTs37C, kIchg1024}, {kTs9C, kIchg512},
        {kTs11C, kIchg512}, {kTs13C, kIchg1024}, {kTs25C, kIchg1024},
    };
    for (const Step& step : series) {
        s_bus.nextTs = step.ts;
        runService();
        TEST_ASSERT_EQUAL_UINT8(step.ichg, chargeCurrent());
    }

    const std::vector<uint8_t> expected = {kIchg512, kIchg1024, kIchg512, kIchg1024};
    TEST_ASSERT_TRUE(expected == s_bus.chargeCurrentWrites());
}

void test_failed_ts_measurement_derates() {
    BQ25895Power pm;
    initWithInput(pm, kTs25C);
    s_bus.conversionReads = -1;
    runService();
    TEST_ASSERT_EQUAL_UINT8(kIchg512, chargeCurrent());

    s_bus.conversionReads = 1;
    s_bus.regs[kReg02] &= ~kConvStart;
    runService();
    TEST_ASSERT_EQUAL_UINT8(kIchg1024, chargeCurrent());
}

void test_no_ts_measurement_without_input_power() {
    BQ25895Power pm;
    TEST_ASSERT_TRUE(pm.init());
    s_bus.writes.clear();
    s_bus.nextTs = kTs41C;
    runService();
    TEST_ASSERT_EQUAL_UINT(0, s_bus.conversionsStarted());
    TEST_ASSERT_EQUAL_UINT8(kIchg1024, chargeCurrent());
}

// ---------------------------------------------------------------------------
// Write check
// ---------------------------------------------------------------------------

void test_write_safe_with_input_power_without_conversion() {
    BQ25895Power pm;
    initWithInput(pm, kTs25C);
    s_bus.writes.clear();
    s_bus.nextBatv = kBatv3384;
    TEST_ASSERT_TRUE(pm.isWriteSafe());
    TEST_ASSERT_EQUAL_UINT(0, s_bus.conversionsStarted());
}

void test_write_check_on_battery_uses_fresh_voltage_and_threshold() {
    BQ25895Power pm;
    TEST_ASSERT_TRUE(pm.init());
    s_bus.conversionReads = 3;

    s_bus.nextBatv = kBatv3404;
    TEST_ASSERT_TRUE(pm.isWriteSafe());

    s_bus.nextBatv = kBatv3384;
    TEST_ASSERT_FALSE(pm.isWriteSafe());
    TEST_ASSERT_EQUAL_UINT16(3384, pm.getBatteryVoltage());
}

void test_write_refused_on_adc_or_i2c_failure() {
    BQ25895Power pm;
    TEST_ASSERT_TRUE(pm.init());
    s_bus.regs[kReg0E] = kBatv4004;
    s_bus.conversionReads = -1;
    TEST_ASSERT_FALSE(pm.isWriteSafe());

    s_bus.conversionReads = 1;
    s_bus.regs[kReg02] &= ~kConvStart;
    s_bus.regs[kReg0B] = kPgStat;
    s_bus.failReads = true;
    TEST_ASSERT_FALSE(pm.isWriteSafe());
}

int main(int, char**) {
    UNITY_BEGIN();
    RUN_TEST(test_input_loss_seen_without_interrupt);
    RUN_TEST(test_full_charge_current_inside_band);
    RUN_TEST(test_charge_current_follows_ts_values_with_hysteresis);
    RUN_TEST(test_failed_ts_measurement_derates);
    RUN_TEST(test_no_ts_measurement_without_input_power);
    RUN_TEST(test_write_safe_with_input_power_without_conversion);
    RUN_TEST(test_write_check_on_battery_uses_fresh_voltage_and_threshold);
    RUN_TEST(test_write_refused_on_adc_or_i2c_failure);
    return UNITY_END();
}
