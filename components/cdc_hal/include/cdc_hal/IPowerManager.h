#pragma once

#include "cdc_core/IService.h"
#include <cstdint>

namespace cdc::hal {

/**
 * Charging status
 */
enum class ChargeStatus : uint8_t {
    NOT_CHARGING,
    PRE_CHARGE,
    FAST_CHARGE,
    CHARGE_DONE,
    FAULT
};

/**
 * Power source
 */
enum class PowerSource : uint8_t {
    BATTERY,
    USB,
    UNKNOWN
};

/**
 * Power Manager interface (BQ25895)
 */
class IPowerManager : public core::IService {
public:
    /**
     * Callback invoked just before ship mode disconnects the battery. Lets the
     * UI render a transition screen so the user sees how to re-enable the badge.
     */
    using PreShipModeCallback = void (*)();

    virtual ~IPowerManager() = default;

    /**
     * Get battery voltage in mV
     */
    virtual uint16_t getBatteryVoltage() const = 0;

    /**
     * Get battery percentage (0-100)
     */
    virtual uint8_t getBatteryPercent() const = 0;

    /**
     * Check if USB is connected
     */
    virtual bool isUsbConnected() const = 0;

    /**
     * Get current power source
     */
    virtual PowerSource getPowerSource() const = 0;

    /**
     * Get charging status
     */
    virtual ChargeStatus getChargeStatus() const = 0;

    /**
     * Check if a fresh battery reading is below FEATURE_BATTERY_LOW_MV, the
     * LOW threshold of the battery policy. Reported to plugins.
     */
    virtual bool isBatteryLow() const = 0;

    /**
     * Check if a fresh battery reading is below FEATURE_BATTERY_CRITICAL_MV,
     * the CRITICAL threshold of the battery policy. Reported to plugins.
     */
    virtual bool isBatteryCritical() const = 0;

    /**
     * Check if battery is physically connected
     */
    virtual bool isBatteryPresent() const = 0;

    /**
     * \brief Checks whether the supply carries a flash or secure element write
     *        to its end.
     *
     * Reads the charger: USB input power present, or without it a fresh
     * battery voltage of at least 3400 mV. Takes one ADC conversion (typically
     * 8 ms, at most 1 s) without input power.
     *
     * \return `false` below the threshold or on an I2C or ADC failure.
     */
    virtual bool isWriteSafe() const = 0;

    /**
     * Enable/disable charging
     */
    virtual void setChargingEnabled(bool enabled) = 0;

    /**
     * Report that a USB host configured the badge. The input current limit
     * stays at the USB 2.0 value of 500 mA until USB input power is lost.
     */
    virtual void notifyUsbHostEnumerated() = 0;

    /**
     * Set the input current limit to the USB 2.0 value of 500 mA for the rest
     * of this boot. Called before deep sleep, during which the firmware does
     * not follow cable changes.
     */
    virtual void prepareForDeepSleep() = 0;

    /**
     * Enable ship mode (deep power off)
     */
    virtual void enterShipMode() = 0;

    /**
     * Disconnect the battery (BATFET_DIS) without running the pre-ship-mode
     * callback. Without USB input power the system loses power at once; USB
     * input power or the PW ON button reconnects it.
     * \return false if the charger did not take the write.
     */
    virtual bool disconnectBattery() = 0;

    /**
     * Register a callback run immediately before ship mode disconnects the
     * battery. Pass nullptr to clear.
     */
    virtual void setPreShipModeCallback(PreShipModeCallback cb) = 0;

    /**
     * Update power status (poll from main loop)
     */
    virtual void update() = 0;

    /**
     * Force a synchronous re-read of charger status registers. Bypasses the
     * IRQ-driven cache so the caller observes the current hardware state.
     * Intended for paths that need an up-to-date reading on demand, e.g. the
     * lock-screen refresh.
     */
    virtual void refresh() = 0;

    /**
     * Arm the charger IRQ line as a light-sleep wakeup source
     * Disables the active-mode interrupt; the sleep controller configures the
     * level-triggered wakeup on the same pin.
     */
    virtual void prepareForSleep() = 0;

    /**
     * Restore charger IRQ handling after sleep wakeup
     * Restores the charger configuration, refreshes the cached charger status
     * (so USB presence is up to date) and re-arms the edge-triggered interrupt.
     */
    virtual void recoverFromSleep() = 0;

#if FEATURE_AGENT_DEBUG
    /**
     * \brief Reads consecutive charger registers; writes nothing and leaves
     *        the cached driver state untouched.
     *
     * Reading the fault register REG0C clears latched faults in the chip.
     *
     * \param first First register address.
     * \param count Number of registers.
     * \param out Receives count bytes.
     * \return false on an I2C error or a range outside the register map.
     */
    virtual bool debugReadRegs(uint8_t first, uint8_t count, uint8_t* out) const {
        (void)first;
        (void)count;
        (void)out;
        return false;
    }

    /**
     * \brief Pauses the periodic charger configuration service; the runs on
     *        input changes, USB enumeration, wakeup, a watchdog fault and
     *        before deep sleep continue.
     * \param seconds Pause from now; 0 resumes the service.
     */
    virtual void debugHoldConfig(uint32_t seconds) { (void)seconds; }

    /** \brief Remaining pause of the periodic configuration service in seconds. */
    virtual uint32_t debugHoldRemainingS() const { return 0; }
#endif
};

// Factory function to get power manager instance
IPowerManager* getPowerManagerInstance();

} // namespace cdc::hal
