/**
 * \file
 * \brief Host model of a DS3231 (Analog Devices data sheet 19-5170) on a fake
 *        I2C bus: registers 00h to 12h, a register pointer that wraps after
 *        12h, and counters of the transfers.
 */
#pragma once

#include "cdc_hal/II2cBus.h"

#include <cstring>

/** \brief DS3231 register model answering at address 68h. */
class Ds3231Model : public cdc::hal::II2cBus {
public:
    static constexpr uint8_t kAddress = 0x68;
    static constexpr uint8_t kRegCount = 0x13;
    static constexpr uint8_t kRegStatus = 0x0F;
    static constexpr uint8_t kOsf = 0x80;

    uint8_t regs[kRegCount] = {};
    bool present = true;
    bool ignoreWrites = false;  ///< Acknowledge writes without taking the data.
    unsigned reads = 0;
    unsigned writes = 0;

    /** \brief Registers after power-on: 2000-01-01 00:00:00, day 1, OSF set, 25 degC. */
    void powerOn() {
        memset(regs, 0, sizeof(regs));
        regs[0x03] = 0x01;
        regs[0x04] = 0x01;
        regs[0x05] = 0x01;
        regs[0x0E] = 0x1C;
        regs[kRegStatus] = kOsf;
        regs[0x11] = 0x19;
        reads = 0;
        writes = 0;
    }

    bool init() override { return true; }
    bool start() override { return true; }
    void stop() override {}
    cdc::core::ServiceState getState() const override {
        return cdc::core::ServiceState::INITIALIZED;
    }
    const char* getName() const override { return "fake_i2c1"; }

    esp_err_t addDevice(uint8_t, cdc::hal::I2cDeviceHandle*) override { return ESP_FAIL; }
    esp_err_t writeReg(cdc::hal::I2cDeviceHandle, uint8_t, const uint8_t*, size_t) override {
        return ESP_FAIL;
    }
    esp_err_t readReg(cdc::hal::I2cDeviceHandle, uint8_t, uint8_t*, size_t) override {
        return ESP_FAIL;
    }
    esp_err_t readRaw(uint8_t, uint8_t*, size_t) override { return ESP_FAIL; }

    esp_err_t writeRaw(uint8_t addr, const uint8_t* data, size_t len) override {
        if (!answers(addr) || len == 0) return ESP_FAIL;
        uint8_t reg = data[0];
        for (size_t i = 1; i < len && !ignoreWrites; ++i) regs[next(reg)] = data[i];
        ++writes;
        return ESP_OK;
    }
    esp_err_t writeReadRaw(uint8_t addr, const uint8_t* wr, size_t wrLen, uint8_t* rd,
                           size_t rdLen) override {
        if (!answers(addr) || wrLen != 1) return ESP_FAIL;
        uint8_t reg = wr[0];
        for (size_t i = 0; i < rdLen; ++i) rd[i] = regs[next(reg)];
        ++reads;
        return ESP_OK;
    }
    bool probe(uint8_t addr) override { return answers(addr); }
    esp_err_t eepromRead(uint8_t, cdc::hal::EepromAddressing, uint16_t, uint8_t*, size_t) override {
        return ESP_FAIL;
    }
    esp_err_t eepromWrite(uint8_t, cdc::hal::EepromAddressing, uint16_t, const uint8_t*,
                          size_t) override {
        return ESP_FAIL;
    }

private:
    bool answers(uint8_t addr) const { return present && addr == kAddress; }
    static uint8_t next(uint8_t& reg) {
        const uint8_t cur = reg;
        reg = static_cast<uint8_t>((reg + 1) % kRegCount);
        return cur;
    }
};
