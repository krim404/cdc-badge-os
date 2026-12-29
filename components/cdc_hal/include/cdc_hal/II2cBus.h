#pragma once

#include "cdc_core/IService.h"
#include "esp_err.h"
#include <cstddef>
#include <cstdint>

namespace cdc::hal {

// Opaque device handle
using I2cDeviceHandle = void*;

/// Memory address bytes of a 24Cxx-style EEPROM, sent most significant first.
enum class EepromAddressing : uint8_t {
    OneByte = 1,   ///< 8-bit memory address (24C01/24C02 class, 256 bytes, 8-byte pages).
    TwoBytes = 2,  ///< 16-bit memory address (24C32 and larger).
};

/// First and last 7-bit address outside the groups the I2C specification reserves.
inline constexpr uint8_t I2C_SCAN_FIRST = 0x08;
inline constexpr uint8_t I2C_SCAN_LAST = 0x77;
inline constexpr size_t I2C_SCAN_COUNT = I2C_SCAN_LAST - I2C_SCAN_FIRST + 1;

/**
 * Transactions that name the device by its 7-bit address.
 */
class II2cTransfer {
public:
    virtual ~II2cTransfer() = default;

    /**
     * Raw write transaction to a 7-bit address (no register prefix).
     */
    virtual esp_err_t writeRaw(uint8_t addr, const uint8_t* data, size_t len) = 0;

    /**
     * Raw read transaction from a 7-bit address.
     */
    virtual esp_err_t readRaw(uint8_t addr, uint8_t* data, size_t len) = 0;

    /**
     * Raw write-then-read (repeated start) transaction.
     */
    virtual esp_err_t writeReadRaw(uint8_t addr, const uint8_t* wr, size_t wr_len,
                                   uint8_t* rd, size_t rd_len) = 0;

    /**
     * Probe whether a device ACKs at the given 7-bit address.
     */
    virtual bool probe(uint8_t addr) = 0;

    /**
     * Collect the addresses 0x08..0x77 that ACK.
     * @param count In: capacity of \p found; out: number of addresses stored.
     */
    virtual esp_err_t scan(uint8_t* found, size_t* count) {
        const size_t capacity = *count;
        *count = 0;
        for (uint8_t addr = I2C_SCAN_FIRST; addr <= I2C_SCAN_LAST && *count < capacity; ++addr) {
            if (probe(addr)) found[(*count)++] = addr;
        }
        return ESP_OK;
    }
};

/**
 * I2C Bus interface
 */
class II2cBus : public core::IService, public II2cTransfer {
public:
    virtual ~II2cBus() = default;

    /**
     * Add a device to the bus
     * @param addr 7-bit I2C address
     * @param out_dev Output device handle
     */
    virtual esp_err_t addDevice(uint8_t addr, I2cDeviceHandle* out_dev) = 0;

    /**
     * Write to a device register
     */
    virtual esp_err_t writeReg(I2cDeviceHandle dev, uint8_t reg,
                               const uint8_t* data, size_t len) = 0;

    /**
     * Read from a device register
     */
    virtual esp_err_t readReg(I2cDeviceHandle dev, uint8_t reg,
                              uint8_t* data, size_t len) = 0;

    /**
     * Read from a 24Cxx-style EEPROM at a byte offset: the memory address, a
     * repeated start, then a sequential read.
     * \return ESP_ERR_INVALID_ARG if \p offset needs more address bytes than \p addressing has.
     */
    virtual esp_err_t eepromRead(uint8_t addr, EepromAddressing addressing, uint16_t offset,
                                 uint8_t* buf, size_t len) = 0;

    /**
     * Page-aware write to a 24Cxx-style EEPROM at a byte offset.
     * \return ESP_ERR_INVALID_ARG if the range needs more address bytes than \p addressing has.
     */
    virtual esp_err_t eepromWrite(uint8_t addr, EepromAddressing addressing, uint16_t offset,
                                  const uint8_t* buf, size_t len) = 0;
};

// Factory functions for the two buses
II2cBus* getI2cBus0();  // BQ25895 + TCA9535
II2cBus* getI2cBus1();  // Expansion header

/**
 * Put the Grove pins into I2C mode (GROVE_I2C_SDA_PIN, GROVE_I2C_SCL_PIN; open
 * drain, internal pull-ups on) and return the software master on them, about
 * 90 kHz. The caller holds both pins until its last transaction; resetting the
 * pins ends the mode. Each call of the master takes at most 250 ms, which is
 * about 2000 bytes, and lets other tasks run at least every 10 ms.
 * \return nullptr if the pins cannot be configured.
 */
II2cTransfer* openGroveI2c();

} // namespace cdc::hal
