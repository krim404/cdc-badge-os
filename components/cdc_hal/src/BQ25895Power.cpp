/**
 * BQ25895 Power Manager HAL Implementation
 * Based on cdc-badge-os-legacy/components/cdc_badge/power_management.cpp
 *
 * Holds the charger in host mode with its I2C watchdog disabled and one
 * configuration: charge current 1024 mA (the limit for the 1200 mAh LiPo),
 * ILIM pin limit enabled, no input source detection, HVDCP or MaxCharge.
 * The input current limit is 500 mA once a USB host has enumerated the badge
 * and until USB input power is lost, also while that host suspends the bus.
 * Input power present for kUsbEnumerationTimeoutUs without an enumeration
 * (charger, power bank) raises it to 1500 mA. USB suspend and unplug look the
 * same to the USB controller, so the loss of input power reported by the
 * charger (PG_STAT) ends a host session and publishes POWER_USB_DISCONNECTED.
 * Before deep sleep the limit returns to 500 mA.
 * The chip falls back to its power-on defaults (charge current 2048 mA) after
 * a power-on reset or a register reset. A periodic esp_timer service restores
 * the configuration independent of the main loop; every wakeup and a watchdog
 * fault restore it as well.
 * While input power is present the service also reads the thermistor TH2,
 * which sits on the board next to the cell, and lowers the charge current to
 * 512 mA while the board is outside 10 to 40 degrees C. The chip itself
 * suspends charging outside about 2 to 45 degrees C.
 * isWriteSafe() reports whether the supply carries a flash or secure element
 * write: input power is present or the battery holds at least 3400 mV.
 */

#include "cdc_hal/IPowerManager.h"
#include "cdc_hal/II2cBus.h"
#include "cdc_core/EventBus.h"
#include "cdc_core/feature_flags.h"
#include "cdc_hal/hw_config.h"
#include "cdc_log.h"
#include "esp_attr.h"
#include "esp_timer.h"
#include "driver/gpio.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

#include <atomic>
#include <mutex>

static const char* TAG = "BQ25895";

namespace cdc::hal {

/**
 * \brief BQ25895 register map constants.
 */
static constexpr uint8_t BQ_REG_INPUT_CTRL   = 0x00;  // Input source control
static constexpr uint8_t BQ_REG_ADC_CTRL     = 0x02;  // ADC control
static constexpr uint8_t BQ_REG_CHG_CTRL     = 0x03;  // Charge control (SYS_MIN, OTG)
static constexpr uint8_t BQ_REG_FAST_CHG     = 0x04;  // Fast charge current
static constexpr uint8_t BQ_REG_VREG         = 0x06;  // Charge voltage
static constexpr uint8_t BQ_REG_TIMER        = 0x07;  // Watchdog and charge timer
static constexpr uint8_t BQ_REG_MISC         = 0x09;  // Misc (BATFET_DIS)
static constexpr uint8_t BQ_REG_SYS_STATUS   = 0x0B;  // System status
static constexpr uint8_t BQ_REG_FAULT        = 0x0C;  // Fault status
static constexpr uint8_t BQ_REG_BATV         = 0x0E;  // Battery voltage ADC
static constexpr uint8_t BQ_REG_SYSV         = 0x0F;  // System voltage ADC
static constexpr uint8_t BQ_REG_TS           = 0x10;  // TS ADC
static constexpr uint8_t BQ_REG_VBUS         = 0x11;  // VBUS voltage ADC
static constexpr uint8_t BQ_REG_ICHG         = 0x12;  // Charge current ADC
static constexpr uint8_t BQ_REG_VINDPM       = 0x13;  // VINDPM threshold
static constexpr uint8_t BQ_REG_VENDOR       = 0x14;  // Vendor/Part info

/**
 * \brief Register fields (TI SLUSC88C, tables 8-8 to 8-20).
 */
static constexpr uint8_t BQ_EN_ILIM          = 1 << 6;  // REG00: ILIM pin limit enabled
static constexpr uint8_t BQ_IINLIM_MASK      = 0x3F;    // REG00[5:0]
static constexpr uint8_t BQ_CONV_START       = 1 << 7;  // REG02: start one ADC conversion
static constexpr uint8_t BQ_HVDCP_EN         = 1 << 3;  // REG02
static constexpr uint8_t BQ_MAXC_EN          = 1 << 2;  // REG02
static constexpr uint8_t BQ_AUTO_DPDM_EN     = 1 << 0;  // REG02: input source detection on D+/D-
static constexpr uint8_t BQ_OTG_CONFIG       = 1 << 5;  // REG03
static constexpr uint8_t BQ_CHG_CONFIG       = 1 << 4;  // REG03: charging enabled
static constexpr uint8_t BQ_SYS_MIN_MASK     = 0x0E;    // REG03[3:1]
static constexpr uint8_t BQ_SYS_MIN_SHIFT    = 1;
static constexpr uint8_t BQ_ICHG_MASK        = 0x7F;    // REG04[6:0]
static constexpr uint8_t BQ_VREG_MASK        = 0xFC;    // REG06[7:2]
static constexpr uint8_t BQ_VREG_SHIFT       = 2;
static constexpr uint8_t BQ_WATCHDOG_MASK    = 0x30;    // REG07[5:4], 00 = watchdog disabled
static constexpr uint8_t BQ_PG_STAT          = 1 << 2;  // REG0B: input power good
static constexpr uint8_t BQ_FAULT_WATCHDOG   = 1 << 7;  // REG0C: watchdog expired, chip in default mode
static constexpr uint8_t BQ_TSPCT_MASK       = 0x7F;    // REG10[6:0]

/**
 * \brief Register scales: value = offset + code * step.
 */
static constexpr uint16_t BQ_IINLIM_OFFSET_MA  = 100;
static constexpr uint16_t BQ_IINLIM_STEP_MA    = 50;
static constexpr uint16_t BQ_SYS_MIN_OFFSET_MV = 3000;
static constexpr uint16_t BQ_SYS_MIN_STEP_MV   = 100;
static constexpr uint16_t BQ_VREG_OFFSET_MV    = 3840;
static constexpr uint16_t BQ_VREG_STEP_MV      = 16;
static constexpr uint32_t BQ_TSPCT_OFFSET_MILLIPCT = 21000;  // TS voltage in 0.001 % of REGN
static constexpr uint32_t BQ_TSPCT_STEP_MILLIPCT   = 465;

/**
 * \brief Charge current and safety threshold constants.
 */
static constexpr uint8_t  BQ_ICHG_STEP_MA = 64;       // REG04[6:0] step size
static constexpr uint16_t BQ_ICHG_MA      = 1024;     // Charge current, 0.85 C for the 1200 mAh LiPo
static constexpr uint16_t BQ_ICHG_DERATED_MA = 512;   // Charge current outside the board temperature band
static constexpr uint16_t BQ_WRITE_MIN_BATTERY_MV = 3400;  // Lowest battery voltage that carries a write
static constexpr uint16_t BQ_SYS_MIN_MV   = 3300;     // Minimum system voltage
static constexpr uint16_t BQ_VREG_MV      = 4208;     // Charge voltage (chip default)

/**
 * \brief Input current limits; both survive a watchdog expiry.
 */
static constexpr uint16_t BQ_IINLIM_USB_HOST_MA = 500;   // USB 2.0 port after enumeration
static constexpr uint16_t BQ_IINLIM_CHARGER_MA  = 1500;  // ILIM pin caps the input at about 1.61 A

/**
 * \brief Battery voltage thresholds for state estimation.
 * LiPo battery characteristics (3.7V nominal, 4.2V max).
 */
static constexpr uint16_t BATTERY_MIN_MV   = 2800;  // Minimum usable voltage
static constexpr uint16_t BATTERY_EMPTY_MV = 3200;  // 0% calculation point
static constexpr uint16_t BATTERY_FULL_MV  = 4200;  // 100% calculation point
static constexpr uint16_t BATTERY_MAX_MV   = 4250;  // Maximum safe voltage
static constexpr uint16_t BATTERY_USB_PASSTHRU_MIN_MV = 4000;  // No-battery USB-passthrough range
static constexpr uint16_t BATTERY_USB_PASSTHRU_MAX_MV = BATTERY_MAX_MV;

/**
 * \brief Hold duration on the power/flash button that triggers ship mode.
 */
static constexpr uint32_t kPowerButtonLongPressMs = 3000;
// Interval of the status re-read that update() runs without a charger interrupt.
static constexpr uint32_t kStatusPollMs = 5000;

/**
 * \brief Period of the esp_timer service that restores the charger configuration.
 */
static constexpr uint64_t kConfigServiceIntervalUs = 10ULL * 1000 * 1000;
#if FEATURE_AGENT_DEBUG
static constexpr int64_t kUsPerSecond = 1000 * 1000;
#endif

/**
 * \brief Time with input power and without a USB enumeration after which the
 *        source counts as a charger.
 */
static constexpr int64_t kUsbEnumerationTimeoutUs = 10LL * 1000 * 1000;

/**
 * \brief Board temperature band for the full charge current, as TS voltage in
 *        0.001 % of REGN. Network: R7 5.1 kOhm to REGN, R19 30 kOhm parallel to
 *        TH2 (10 kOhm, B 3435 K) to GND. A lower ratio is a warmer board.
 *        Derating starts at the Enter value and ends at the Leave value.
 */
static constexpr uint32_t kTsWarmEnterMilliPct = 48650;  // 40 degrees C
static constexpr uint32_t kTsWarmLeaveMilliPct = 50120;  // 38 degrees C
static constexpr uint32_t kTsColdEnterMilliPct = 69110;  // 10 degrees C
static constexpr uint32_t kTsColdLeaveMilliPct = 67950;  // 12 degrees C

/**
 * \brief Poll interval and upper bound (tCONV max, SLUSC88C 7.6) of one ADC
 *        conversion started with CONV_START.
 */
static constexpr uint32_t kAdcPollMs = 2;
static constexpr uint32_t kAdcConversionMaxMs = 1000;

/**
 * \brief Charger IRQ flag set by ISR and consumed in `update()`.
 */
static volatile bool charger_irq_pending = false;

/**
 * \brief GPIO interrupt handler for the charger IRQ pin.
 * \param arg Unused ISR argument.
 * \return void
 */
static void IRAM_ATTR charger_isr(void* arg) {
    (void)arg;
    charger_irq_pending = true;
}

/**
 * BQ25895 Power Manager Implementation
 */
class BQ25895Power : public IPowerManager {
public:
    BQ25895Power() = default;

    /**
     * \name IService implementation
     * \{
     */
    bool init() override;
    bool start() override;
    void stop() override;
    core::ServiceState getState() const override { return state_; }
    const char* getName() const override { return "power"; }
    /** \} */

    /**
     * \name IPowerManager implementation
     * \{
     */
    uint16_t getBatteryVoltage() const override;
    uint8_t getBatteryPercent() const override;
    bool isUsbConnected() const override;
    PowerSource getPowerSource() const override;
    ChargeStatus getChargeStatus() const override;
    bool isBatteryLow() const override;
    bool isBatteryCritical() const override;
    bool isBatteryPresent() const override;
    bool isWriteSafe() const override;
    void setChargingEnabled(bool enabled) override;
    void notifyUsbHostEnumerated() override;
    void prepareForDeepSleep() override;
    void enterShipMode() override;
    bool disconnectBattery() override;
    void setPreShipModeCallback(PreShipModeCallback cb) override { preShipModeCb_ = cb; }
    void update() override;
    void refresh() override;
    void prepareForSleep() override;
    void recoverFromSleep() override;
#if FEATURE_AGENT_DEBUG
    bool debugReadRegs(uint8_t first, uint8_t count, uint8_t* out) const override;
    void debugHoldConfig(uint32_t seconds) override;
    uint32_t debugHoldRemainingS() const override;
#endif
    /** \} */

private:
    /** \brief I2C register access helpers. */
    bool readReg(uint8_t reg, uint8_t* value) const;
    bool writeReg(uint8_t reg, uint8_t value);
    bool modifyReg(uint8_t reg, uint8_t mask, uint8_t value, bool* written);

    /** \brief Internal helper methods. */
    void readChargerStatus();
    bool convertAdc() const;
    void updateThermalDerating();
    uint16_t inputCurrentLimitMa() const;
    bool startConfigService();
    bool applyConfig(uint8_t* rewritten, uint16_t* switchedInputLimitMa);
    void serviceConfig();
    static void onConfigServiceTimer(void* arg);

    core::ServiceState state_ = core::ServiceState::UNINITIALIZED;

    /** \brief I2C device handles. */
    II2cBus* bus_ = nullptr;
    I2cDeviceHandle device_ = nullptr;

    /** \brief Serializes read-modify-write sequences across tasks. */
    mutable std::mutex regMutex_;

    /** \brief Periodic configuration service, runs in the esp_timer task. */
    esp_timer_handle_t configTimer_ = nullptr;
#if FEATURE_AGENT_DEBUG
    /** \brief Uptime in us until which the periodic service skips its runs. */
    std::atomic<int64_t> debugHoldUntilUs_{0};
#endif

    /** \brief Configuration inputs, guarded by regMutex_. */
    bool chargingEnabled_ = true;
    bool inputPresent_ = false;
    int64_t inputPresentSinceUs_ = 0;
    bool usbHostEnumerated_ = false;
    bool deepSleepPending_ = false;
    bool thermalDerated_ = false;
    uint16_t inputLimitMa_ = 0;

    /** \brief Power-button long-press tracking for ship-mode entry. */
    bool powerButtonHeld_ = false;
    uint32_t powerButtonHoldStartMs_ = 0;
    uint32_t lastStatusPollMs_ = 0;

    /** \brief Callback run before the battery is disconnected. */
    PreShipModeCallback preShipModeCb_ = nullptr;

    /** \brief Cached charger state updated in `update()`. */
    mutable uint16_t cachedBatteryMv_ = 0;
    mutable ChargeStatus cachedChargeStatus_ = ChargeStatus::NOT_CHARGING;
    mutable bool cachedUsbConnected_ = false;
    mutable bool cachedBatteryPresent_ = false;

    /** \brief Previous status values for change-detection logging. */
    ChargeStatus prevChargeStatus_ = ChargeStatus::NOT_CHARGING;
    bool prevUsbConnected_ = false;
    bool prevBatteryPresent_ = false;
};

/**
 * \brief Reads one BQ25895 register.
 * \param reg Register address.
 * \param value Output register byte.
 * \return `true` on successful I2C read.
 */
bool BQ25895Power::readReg(uint8_t reg, uint8_t* value) const {
    if (!device_ || !value) return false;
    return bus_->readReg(device_, reg, value, 1) == ESP_OK;
}

/**
 * \brief Writes one BQ25895 register.
 * \param reg Register address.
 * \param value Register value.
 * \return `true` on successful I2C write.
 */
bool BQ25895Power::writeReg(uint8_t reg, uint8_t value) {
    if (!device_) return false;
    return bus_->writeReg(device_, reg, &value, 1) == ESP_OK;
}

/**
 * \brief Sets masked register bits, preserving the others; writes only on a
 *        difference. The caller holds regMutex_.
 * \param reg Register address.
 * \param mask Bit mask to update.
 * \param value New masked value.
 * \param written Set to `true` if the register was written.
 * \return `true` if the register holds the value afterwards.
 */
bool BQ25895Power::modifyReg(uint8_t reg, uint8_t mask, uint8_t value, bool* written) {
    *written = false;
    uint8_t current = 0;
    if (!readReg(reg, &current)) return false;

    const uint8_t newVal = (current & ~mask) | (value & mask);
    if (newVal == current) return true;
    if (!writeReg(reg, newVal)) return false;
    *written = true;
    return true;
}

/**
 * \brief Returns the input current limit for the current USB state. The
 *        caller holds regMutex_.
 * \return BQ_IINLIM_CHARGER_MA once input power has been present for
 *         kUsbEnumerationTimeoutUs without a USB host enumeration and no deep
 *         sleep is pending, otherwise BQ_IINLIM_USB_HOST_MA.
 */
uint16_t BQ25895Power::inputCurrentLimitMa() const {
    const bool chargerOnly = !deepSleepPending_ && inputPresent_ && !usbHostEnumerated_ &&
                             esp_timer_get_time() - inputPresentSinceUs_ >= kUsbEnumerationTimeoutUs;
    return chargerOnly ? BQ_IINLIM_CHARGER_MA : BQ_IINLIM_USB_HOST_MA;
}

/**
 * \brief Writes every configuration field that differs from the chip.
 *
 * REG07 comes first, so every later write finds the watchdog disabled.
 *
 * \param rewritten Receives the number of registers written.
 * \param switchedInputLimitMa Receives the new input current limit if it
 *        differs from the one of the previous call, otherwise 0.
 * \return `true` if every register holds its configuration afterwards.
 */
bool BQ25895Power::applyConfig(uint8_t* rewritten, uint16_t* switchedInputLimitMa) {
    struct Field {
        uint8_t reg;
        uint8_t mask;
        uint8_t value;
    };
    std::lock_guard<std::mutex> lock(regMutex_);
    const uint16_t inputLimitMa = inputCurrentLimitMa();
    const Field fields[] = {
        {BQ_REG_TIMER, BQ_WATCHDOG_MASK, 0},
        {BQ_REG_INPUT_CTRL, BQ_EN_ILIM | BQ_IINLIM_MASK,
         static_cast<uint8_t>(BQ_EN_ILIM | ((inputLimitMa - BQ_IINLIM_OFFSET_MA) / BQ_IINLIM_STEP_MA))},
        {BQ_REG_ADC_CTRL, BQ_HVDCP_EN | BQ_MAXC_EN | BQ_AUTO_DPDM_EN, 0},
        {BQ_REG_CHG_CTRL, BQ_OTG_CONFIG | BQ_CHG_CONFIG | BQ_SYS_MIN_MASK,
         static_cast<uint8_t>((chargingEnabled_ ? BQ_CHG_CONFIG : 0) |
                              (((BQ_SYS_MIN_MV - BQ_SYS_MIN_OFFSET_MV) / BQ_SYS_MIN_STEP_MV) << BQ_SYS_MIN_SHIFT))},
        {BQ_REG_FAST_CHG, BQ_ICHG_MASK,
         static_cast<uint8_t>((thermalDerated_ ? BQ_ICHG_DERATED_MA : BQ_ICHG_MA) / BQ_ICHG_STEP_MA)},
        {BQ_REG_VREG, BQ_VREG_MASK,
         ((BQ_VREG_MV - BQ_VREG_OFFSET_MV) / BQ_VREG_STEP_MV) << BQ_VREG_SHIFT},
    };
    *rewritten = 0;
    *switchedInputLimitMa = 0;
    for (const Field& f : fields) {
        bool written = false;
        if (!modifyReg(f.reg, f.mask, f.value, &written)) return false;
        if (written) ++*rewritten;
    }
    if (inputLimitMa != inputLimitMa_) {
        inputLimitMa_ = inputLimitMa;
        *switchedInputLimitMa = inputLimitMa;
    }
    return true;
}

/**
 * \brief Runs one ADC conversion and waits until the chip clears CONV_START.
 *        A conversion already running counts as this one.
 * \return `true` if the ADC registers hold the result of a finished conversion.
 */
bool BQ25895Power::convertAdc() const {
    bool started = false;
    {
        std::lock_guard<std::mutex> lock(regMutex_);
        if (!const_cast<BQ25895Power*>(this)->modifyReg(BQ_REG_ADC_CTRL, BQ_CONV_START,
                                                        BQ_CONV_START, &started)) {
            return false;
        }
    }
    for (uint32_t waitedMs = 0; waitedMs < kAdcConversionMaxMs; waitedMs += kAdcPollMs) {
        vTaskDelay(pdMS_TO_TICKS(kAdcPollMs));
        uint8_t ctrl = 0;
        if (!readReg(BQ_REG_ADC_CTRL, &ctrl)) return false;
        if ((ctrl & BQ_CONV_START) == 0) return true;
    }
    LOG_W(TAG, "ADC conversion did not finish");
    return false;
}

/**
 * \brief Decides from the TS voltage whether the charge current is derated.
 *
 * Measures only while input power is present. A failed measurement counts as
 * a board outside the temperature band.
 */
void BQ25895Power::updateThermalDerating() {
    bool derated = false;
    {
        std::lock_guard<std::mutex> lock(regMutex_);
        if (!inputPresent_) return;
        derated = thermalDerated_;
    }
    bool outside = true;
    uint8_t ts = 0;
    if (convertAdc() && readReg(BQ_REG_TS, &ts)) {
        const uint32_t ratio = BQ_TSPCT_OFFSET_MILLIPCT + (ts & BQ_TSPCT_MASK) * BQ_TSPCT_STEP_MILLIPCT;
        outside = derated ? (ratio < kTsWarmLeaveMilliPct || ratio > kTsColdLeaveMilliPct)
                          : (ratio <= kTsWarmEnterMilliPct || ratio >= kTsColdEnterMilliPct);
    }
    if (outside == derated) return;
    {
        std::lock_guard<std::mutex> lock(regMutex_);
        thermalDerated_ = outside;
    }
    LOG_W(TAG, "Board temperature %s the charge band, charge current %u mA (TS code %u)",
          outside ? "outside" : "inside", outside ? BQ_ICHG_DERATED_MA : BQ_ICHG_MA, ts);
}

/**
 * \brief Updates the thermal derating, applies the charger configuration and
 *        logs an input current limit switch, a repair or an I2C error.
 */
void BQ25895Power::serviceConfig() {
    updateThermalDerating();
    uint8_t rewritten = 0;
    uint16_t switchedInputLimitMa = 0;
    if (!applyConfig(&rewritten, &switchedInputLimitMa)) {
        LOG_E(TAG, "Charger configuration check failed");
    } else if (switchedInputLimitMa != 0) {
        LOG_I(TAG, "Input current limit %u mA", switchedInputLimitMa);
    } else if (rewritten != 0) {
        LOG_W(TAG, "Charger configuration restored (%u registers)", rewritten);
    }
}

/**
 * \brief esp_timer callback of the periodic configuration service.
 * \param arg The BQ25895Power instance.
 */
void BQ25895Power::onConfigServiceTimer(void* arg) {
    auto* self = static_cast<BQ25895Power*>(arg);
#if FEATURE_AGENT_DEBUG
    if (esp_timer_get_time() < self->debugHoldUntilUs_.load()) return;
#endif
    self->serviceConfig();
}

/**
 * \brief Starts the periodic configuration service in the esp_timer task once.
 * \return `true` if the timer runs.
 */
bool BQ25895Power::startConfigService() {
    if (configTimer_) return true;
    const esp_timer_create_args_t args = {
        .callback = onConfigServiceTimer,
        .arg = this,
        .dispatch_method = ESP_TIMER_TASK,
        .name = "chg_config",
        .skip_unhandled_events = true,
    };
    esp_err_t err = esp_timer_create(&args, &configTimer_);
    if (err == ESP_OK) {
        err = esp_timer_start_periodic(configTimer_, kConfigServiceIntervalUs);
    }
    if (err != ESP_OK) {
        LOG_E(TAG, "Charger configuration service failed: %s", esp_err_to_name(err));
        if (configTimer_) {
            esp_timer_delete(configTimer_);
            configTimer_ = nullptr;
        }
        return false;
    }
    return true;
}

/**
 * \brief Initializes charger hardware and applies the charger configuration.
 *
 * The configuration service runs from the moment the chip is detected, also
 * when the first configuration attempt fails. Every failure leaves the state
 * ERROR; a later call repeats the initialization and reuses the I2C device
 * and the configuration service.
 *
 * \return `true` if initialization succeeded.
 */
bool BQ25895Power::init() {
    if (state_ != core::ServiceState::UNINITIALIZED && state_ != core::ServiceState::ERROR) {
        return state_ == core::ServiceState::INITIALIZED ||
               state_ == core::ServiceState::STARTED;
    }

    LOG_I(TAG, "Initializing BQ25895 power management");

    // Get I2C bus
    bus_ = getI2cBus0();
    if (!bus_ || bus_->getState() != core::ServiceState::INITIALIZED) {
        LOG_E(TAG, "I2C bus not initialized");
        state_ = core::ServiceState::ERROR;
        return false;
    }

    // Add BQ25895 to I2C bus
    if (!device_ && bus_->addDevice(BQ25895_ADDR, &device_) != ESP_OK) {
        LOG_E(TAG, "Failed to add BQ25895 to I2C0");
        state_ = core::ServiceState::ERROR;
        return false;
    }

    // Verify chip ID (REG14[5:3] should be 0b111 for BQ25895)
    uint8_t vendor = 0;
    if (!readReg(BQ_REG_VENDOR, &vendor)) {
        LOG_E(TAG, "Failed to read vendor register");
        state_ = core::ServiceState::ERROR;
        return false;
    }
    uint8_t partNumber = (vendor >> 3) & 0x07;
    if (partNumber != 7) {
        LOG_E(TAG, "BQ25895 not detected (got part=%d)", partNumber);
        state_ = core::ServiceState::ERROR;
        return false;
    }
    LOG_I(TAG, "BQ25895 detected (REG14=0x%02X)", vendor);

    if (!startConfigService()) {
        state_ = core::ServiceState::ERROR;
        return false;
    }
    uint8_t rewritten = 0;
    uint16_t inputLimitMa = 0;
    if (!applyConfig(&rewritten, &inputLimitMa)) {
        LOG_E(TAG, "Charger configuration failed");
        state_ = core::ServiceState::ERROR;
        return false;
    }
    LOG_I(TAG, "Charger configured (%u registers written, input limit %u mA)", rewritten,
          inputLimitMa);

    // Configure charger IRQ (active-low, open-drain)
    gpio_config_t io_conf = {};
    io_conf.pin_bit_mask = (1ULL << CHG_IRQ_PIN);
    io_conf.mode = GPIO_MODE_INPUT;
    io_conf.pull_up_en = GPIO_PULLUP_ENABLE;
    io_conf.pull_down_en = GPIO_PULLDOWN_DISABLE;
    io_conf.intr_type = GPIO_INTR_NEGEDGE;
    esp_err_t err = gpio_config(&io_conf);

    // Install ISR service (may already be installed by another driver)
    if (err == ESP_OK) {
        err = gpio_install_isr_service(0);
        if (err == ESP_ERR_INVALID_STATE) err = ESP_OK;
    }
    if (err == ESP_OK) {
        err = gpio_isr_handler_add(CHG_IRQ_PIN, charger_isr, nullptr);
    }
    if (err != ESP_OK) {
        LOG_E(TAG, "Charger IRQ setup failed: %s", esp_err_to_name(err));
        state_ = core::ServiceState::ERROR;
        return false;
    }

    // Configure power/flash button as input (active-low), polled in update()
    // for the ship-mode long-press.
    gpio_config_t btn_conf = {};
    btn_conf.pin_bit_mask = (1ULL << FLASH_BTN_PIN);
    btn_conf.mode = GPIO_MODE_INPUT;
    btn_conf.pull_up_en = GPIO_PULLUP_ENABLE;
    btn_conf.pull_down_en = GPIO_PULLDOWN_DISABLE;
    btn_conf.intr_type = GPIO_INTR_DISABLE;
    err = gpio_config(&btn_conf);
    if (err != ESP_OK) {
        LOG_E(TAG, "Power button setup failed: %s", esp_err_to_name(err));
        state_ = core::ServiceState::ERROR;
        return false;
    }

    // Read initial status (clears any stale IRQ flags)
    readChargerStatus();

    state_ = core::ServiceState::INITIALIZED;
    LOG_I(TAG, "BQ25895 initialized");
    return true;
}

/**
 * \brief Starts power manager service state.
 * \return `true` if service is started after the call.
 */
bool BQ25895Power::start() {
    if (state_ == core::ServiceState::INITIALIZED ||
        state_ == core::ServiceState::STOPPED) {
        state_ = core::ServiceState::STARTED;
        return true;
    }
    return state_ == core::ServiceState::STARTED;
}

/**
 * \brief Stops power manager service state.
 */
void BQ25895Power::stop() {
    if (state_ == core::ServiceState::STARTED) {
        state_ = core::ServiceState::STOPPED;
    }
}

/**
 * \brief Reads charger status/fault registers and refreshes cached state.
 */
void BQ25895Power::readChargerStatus() {
    uint8_t reg0b = 0, reg0c = 0;
    uint8_t chrgStat = 0;

    if (readReg(BQ_REG_SYS_STATUS, &reg0b)) {
        chrgStat = (reg0b >> 3) & 0x03;
        bool pgStat = (reg0b >> 2) & 0x01;
        // REG0B[0] VSYS_STAT: 1 = chip in VSYSMIN regulation (battery missing or
        // below VSYSMIN), 0 = battery is supplying VBAT >= VSYSMIN.
        bool vsysMinRegulation = (reg0b & 0x01) != 0;

        // Update cached status
        cachedUsbConnected_ = pgStat;

        bool inputChanged = false;
        {
            std::lock_guard<std::mutex> lock(regMutex_);
            if (pgStat != inputPresent_) {
                inputChanged = true;
                inputPresent_ = pgStat;
                inputPresentSinceUs_ = esp_timer_get_time();
                if (!pgStat) usbHostEnumerated_ = false;
            }
        }
        if (inputChanged) serviceConfig();
        if (inputChanged && !pgStat &&
            !core::EventBus::instance().publish(core::EventType::POWER_USB_DISCONNECTED)) {
            LOG_E(TAG, "Event queue full, USB disconnect lost");
        }

        switch (chrgStat) {
            case 0: cachedChargeStatus_ = ChargeStatus::NOT_CHARGING; break;
            case 1: cachedChargeStatus_ = ChargeStatus::PRE_CHARGE; break;
            case 2: cachedChargeStatus_ = ChargeStatus::FAST_CHARGE; break;
            case 3: cachedChargeStatus_ = ChargeStatus::CHARGE_DONE; break;
        }

        uint16_t vbat = getBatteryVoltage();
        uint8_t ichgr = 0;
        readReg(BQ_REG_ICHG, &ichgr);
        // ICHGR = (REG12[6:0]) * 50mA

        // Primary battery presence signal: VSYS_STAT bit.
        // Active charging (pre/fast) also implies a battery (overrides VSYS_STAT
        // during a charge cycle).
        if (cachedChargeStatus_ == ChargeStatus::FAST_CHARGE ||
            cachedChargeStatus_ == ChargeStatus::PRE_CHARGE) {
            cachedBatteryPresent_ = true;
        } else if (cachedUsbConnected_) {
            // With USB powering the system the battery is present iff the chip
            // is NOT in VSYSMIN regulation. CHARGE_DONE without battery keeps
            // VSYS_STAT=1; CHARGE_DONE with full battery keeps VSYS_STAT=0.
            cachedBatteryPresent_ = !vsysMinRegulation;
        } else {
            // On battery only (no USB): trust VBAT range and VSYS_STAT together.
            cachedBatteryPresent_ = !vsysMinRegulation &&
                                    (vbat >= BATTERY_MIN_MV && vbat <= BATTERY_MAX_MV);
        }

        // Correct "charge done" to "not charging" if no battery connected
        if (cachedChargeStatus_ == ChargeStatus::CHARGE_DONE && !cachedBatteryPresent_) {
            cachedChargeStatus_ = ChargeStatus::NOT_CHARGING;
        }

        // Only log on status change to avoid spam
        bool statusChanged = (cachedChargeStatus_ != prevChargeStatus_) ||
                             (cachedUsbConnected_ != prevUsbConnected_) ||
                             (cachedBatteryPresent_ != prevBatteryPresent_);

        if (statusChanged) {
            const char* chrgText[] = {"Not charging", "Pre-charge", "Fast charging", "Charge done"};
            uint16_t chargeMa = (ichgr & 0x7F) * 50;
            if (!cachedBatteryPresent_ && cachedUsbConnected_) {
                LOG_I(TAG, "USB connected, no battery (VBAT=%dmV, ICHG=%dmA)", vbat, chargeMa);
            } else {
                LOG_I(TAG, "Status: %s, USB=%d, VBAT=%dmV, ICHG=%dmA",
                      chrgText[static_cast<int>(cachedChargeStatus_)],
                      cachedUsbConnected_, vbat, chargeMa);
            }

            prevChargeStatus_ = cachedChargeStatus_;
            prevUsbConnected_ = cachedUsbConnected_;
            prevBatteryPresent_ = cachedBatteryPresent_;
        }
    }

    if (readReg(BQ_REG_FAULT, &reg0c)) {
        if (reg0c & BQ_FAULT_WATCHDOG) {
            serviceConfig();
        }
        if (reg0c & ~BQ_FAULT_WATCHDOG) {
            LOG_W(TAG, "Fault: 0x%02X", reg0c);
            cachedChargeStatus_ = ChargeStatus::FAULT;
        }
    }
}

/**
 * \brief Returns measured battery voltage in millivolts.
 * \return Battery voltage in mV, or `0` on read failure or an ADC conversion
 *         that does not finish (on battery only below SYS_MIN).
 */
uint16_t BQ25895Power::getBatteryVoltage() const {
    uint8_t batv = 0;
    if (!convertAdc() || !readReg(BQ_REG_BATV, &batv)) {
        return 0;
    }

    // Formula: VBAT = 2304mV + (BATV[6:0] * 20mV)
    uint8_t code = batv & 0x7F;
    cachedBatteryMv_ = 2304 + (code * 20);
    return cachedBatteryMv_;
}

/**
 * \brief Estimates battery percentage from measured voltage.
 * \return Battery level in percent.
 */
uint8_t BQ25895Power::getBatteryPercent() const {
    uint16_t mv = getBatteryVoltage();
    if (mv == 0) return 0;

    // Linear approximation: BATTERY_EMPTY_MV=0%, BATTERY_FULL_MV=100%
    if (mv <= BATTERY_EMPTY_MV) return 0;
    if (mv >= BATTERY_FULL_MV) return 100;

    return (uint8_t)(((uint32_t)(mv - BATTERY_EMPTY_MV) * 100) /
                     (BATTERY_FULL_MV - BATTERY_EMPTY_MV));
}

/**
 * \brief Returns cached USB power presence.
 * \return `true` when USB input is detected.
 */
bool BQ25895Power::isUsbConnected() const {
    // Use cached value (updated in update())
    return cachedUsbConnected_;
}

/**
 * \brief Returns current active power source.
 * \return `PowerSource::USB` or `PowerSource::BATTERY`.
 */
PowerSource BQ25895Power::getPowerSource() const {
    return cachedUsbConnected_ ? PowerSource::USB : PowerSource::BATTERY;
}

/**
 * \brief Returns cached charge-state machine value.
 * \return Current charge status enum.
 */
ChargeStatus BQ25895Power::getChargeStatus() const {
    return cachedChargeStatus_;
}

/**
 * \brief Indicates low-battery threshold state.
 * \return `true` if a fresh battery reading is below FEATURE_BATTERY_LOW_MV.
 */
bool BQ25895Power::isBatteryLow() const {
    return getBatteryVoltage() < FEATURE_BATTERY_LOW_MV;
}

/**
 * \brief Indicates critical-battery threshold state.
 * \return `true` if a fresh battery reading is below FEATURE_BATTERY_CRITICAL_MV.
 */
bool BQ25895Power::isBatteryCritical() const {
    return getBatteryVoltage() < FEATURE_BATTERY_CRITICAL_MV;
}

/**
 * \brief Returns whether a battery is considered present.
 * \return `true` if battery presence is detected.
 */
bool BQ25895Power::isBatteryPresent() const {
    return cachedBatteryPresent_;
}

/**
 * \brief Reads input power and, without it, a fresh battery voltage.
 * \return `true` if input power is present or the battery holds at least
 *         BQ_WRITE_MIN_BATTERY_MV; `false` on an I2C or ADC failure.
 */
bool BQ25895Power::isWriteSafe() const {
    uint8_t status = 0;
    if (!readReg(BQ_REG_SYS_STATUS, &status)) return false;
    if (status & BQ_PG_STAT) return true;
    return getBatteryVoltage() >= BQ_WRITE_MIN_BATTERY_MV;
}

/**
 * \brief Enables or disables charging through CHG_CONFIG in REG03.
 * \param enabled Desired charging enable state.
 */
void BQ25895Power::setChargingEnabled(bool enabled) {
    {
        std::lock_guard<std::mutex> lock(regMutex_);
        chargingEnabled_ = enabled;
    }
    uint8_t rewritten = 0;
    uint16_t switchedInputLimitMa = 0;
    if (!applyConfig(&rewritten, &switchedInputLimitMa)) {
        LOG_E(TAG, "Charger configuration failed");
        return;
    }
    LOG_I(TAG, "Charging %s", enabled ? "enabled" : "disabled");
}

/**
 * \brief Holds the USB host input current limit until input power is lost.
 */
void BQ25895Power::notifyUsbHostEnumerated() {
    {
        std::lock_guard<std::mutex> lock(regMutex_);
        usbHostEnumerated_ = true;
    }
    serviceConfig();
}

/**
 * \brief Holds the USB host input current limit until the next boot.
 */
void BQ25895Power::prepareForDeepSleep() {
    {
        std::lock_guard<std::mutex> lock(regMutex_);
        deepSleepPending_ = true;
    }
    serviceConfig();
}

/**
 * \brief Requests battery ship mode via BATFET disconnect.
 */
void BQ25895Power::enterShipMode() {
    // Show the ship-mode screen and let it fully render before cutting power.
    if (preShipModeCb_) {
        preShipModeCb_();
    }
    if (disconnectBattery()) {
        LOG_I(TAG, "Entered shipping mode");
    }
}

/**
 * \brief Sets BATFET_DIS (REG09[5]) to disconnect the battery.
 * \return `false` if REG09 could not be read or written.
 */
bool BQ25895Power::disconnectBattery() {
    // System will only run from USB after this.
    // User must press PW ON / RESET to wake.
    uint8_t current = 0;
    if (!readReg(BQ_REG_MISC, &current)) {
        LOG_E(TAG, "Failed to read REG09");
        return false;
    }

    if (!writeReg(BQ_REG_MISC, current | (1 << 5))) {
        LOG_E(TAG, "Failed to set BATFET_DIS");
        return false;
    }
    return true;
}

/**
 * \brief Periodic power-manager update handling the power button and IRQ-driven refresh.
 *
 * The power button is polled only after a successful init() configured its pin.
 */
void BQ25895Power::update() {
    uint32_t nowMs = (uint32_t)(esp_timer_get_time() / 1000);
    const bool buttonConfigured = state_ != core::ServiceState::UNINITIALIZED &&
                                  state_ != core::ServiceState::ERROR;

    // Power-button long-press enters ship mode (FLASH_BTN is active-low)
    if (buttonConfigured && gpio_get_level(FLASH_BTN_PIN) == 0) {
        if (!powerButtonHeld_) {
            powerButtonHeld_ = true;
            powerButtonHoldStartMs_ = nowMs;
        } else if ((nowMs - powerButtonHoldStartMs_) >= kPowerButtonLongPressMs) {
            powerButtonHeld_ = false;
            LOG_W(TAG, "Power button long-press, entering ship mode");
            enterShipMode();
        }
    } else {
        powerButtonHeld_ = false;
    }

    // Charger IRQ, or the periodic status re-read
    if (charger_irq_pending || nowMs - lastStatusPollMs_ >= kStatusPollMs) {
        charger_irq_pending = false;
        lastStatusPollMs_ = nowMs;
        readChargerStatus();
    }
}

/**
 * \brief Forces a synchronous re-read of charger status registers.
 */
void BQ25895Power::refresh() {
    readChargerStatus();
}

/**
 * \brief Disables the charger IRQ before light sleep.
 *
 * The sleep controller arms a level-triggered wakeup on the same pin; the
 * edge-triggered active-mode interrupt is disabled here to mirror the keypad.
 */
void BQ25895Power::prepareForSleep() {
    gpio_intr_disable(CHG_IRQ_PIN);
}

/**
 * \brief Restores the charger configuration, IRQ handling and status after wakeup.
 *
 * Drops any stale IRQ flag, restores the charger configuration, re-reads
 * charger status (so cached USB presence is current), and re-arms the edge
 * trigger.
 */
void BQ25895Power::recoverFromSleep() {
    gpio_intr_disable(CHG_IRQ_PIN);
    charger_irq_pending = false;
    serviceConfig();
    readChargerStatus();
    gpio_set_intr_type(CHG_IRQ_PIN, GPIO_INTR_NEGEDGE);
    gpio_intr_enable(CHG_IRQ_PIN);
}

#if FEATURE_AGENT_DEBUG
/**
 * \brief Reads consecutive registers within REG00 to REG14.
 * \param first First register address.
 * \param count Number of registers.
 * \param out Receives count bytes.
 * \return `true` if every register was read.
 */
bool BQ25895Power::debugReadRegs(uint8_t first, uint8_t count, uint8_t* out) const {
    if (!out || first + count > BQ_REG_VENDOR + 1) return false;
    for (uint8_t i = 0; i < count; ++i) {
        if (!readReg(first + i, &out[i])) return false;
    }
    return true;
}

/**
 * \brief Lets the periodic configuration service skip its runs.
 * \param seconds Pause from now; 0 resumes the service at its next run.
 */
void BQ25895Power::debugHoldConfig(uint32_t seconds) {
    debugHoldUntilUs_ = seconds ? esp_timer_get_time() + seconds * kUsPerSecond : 0;
}

/**
 * \brief Remaining pause of the periodic configuration service.
 * \return Seconds, rounded up; 0 while the service runs.
 */
uint32_t BQ25895Power::debugHoldRemainingS() const {
    const int64_t leftUs = debugHoldUntilUs_.load() - esp_timer_get_time();
    return leftUs > 0 ? static_cast<uint32_t>((leftUs + kUsPerSecond - 1) / kUsPerSecond) : 0;
}
#endif

/**
 * \brief Singleton power manager instance.
 */
static BQ25895Power g_powerManager;

/**
 * \brief Returns the singleton power manager instance.
 * \return Pointer to the global `IPowerManager` implementation.
 */
IPowerManager* getPowerManagerInstance() {
    return &g_powerManager;
}

} // namespace cdc::hal
