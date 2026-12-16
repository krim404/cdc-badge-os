/**
 * \file
 * \brief Host model of IPowerManager for tests of code that asks whether the
 *        supply carries a write. The test defines getPowerManagerInstance().
 */
#pragma once

#include "cdc_hal/IPowerManager.h"

/** \brief Answers isWriteSafe() as set by the test and counts the calls. */
class PowerManagerModel : public cdc::hal::IPowerManager {
public:
    bool writeSafe = true;
    mutable unsigned writeChecks = 0;

    bool isWriteSafe() const override {
        ++writeChecks;
        return writeSafe;
    }

    bool init() override { return true; }
    bool start() override { return true; }
    void stop() override {}
    cdc::core::ServiceState getState() const override { return cdc::core::ServiceState{}; }
    const char* getName() const override { return "power_model"; }
    uint16_t getBatteryVoltage() const override { return 0; }
    uint8_t getBatteryPercent() const override { return 0; }
    bool isUsbConnected() const override { return false; }
    cdc::hal::PowerSource getPowerSource() const override { return cdc::hal::PowerSource::BATTERY; }
    cdc::hal::ChargeStatus getChargeStatus() const override {
        return cdc::hal::ChargeStatus::NOT_CHARGING;
    }
    bool isBatteryLow() const override { return false; }
    bool isBatteryCritical() const override { return false; }
    bool isBatteryPresent() const override { return true; }
    void setChargingEnabled(bool) override {}
    void notifyUsbHostEnumerated() override {}
    void prepareForDeepSleep() override {}
    void enterShipMode() override {}
    bool disconnectBattery() override { return false; }
    void setPreShipModeCallback(PreShipModeCallback) override {}
    void update() override {}
    void refresh() override {}
    void prepareForSleep() override {}
    void recoverFromSleep() override {}
};
