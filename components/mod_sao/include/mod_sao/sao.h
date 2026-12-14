#pragma once

#include <cstdint>
#include <cstddef>

#include "esp_err.h"

// SAO (Standardized Add-On) Binary Descriptor Parser
// Implements the badge.team SAO standard:
// https://badge.team/docs/standards/sao/binary_descriptor/
// The descriptor starts with the magic "LIFE" at offset 0 of the EEPROM at
// SAO_EEPROM_ADDR on I2C bus 1. The EEPROM has an 8-bit (24C01/24C02 class)
// or a 16-bit (24C32 and larger) memory address; every access detects which
// one first (see sao.cpp). Names and driver data longer than the limits below
// are cut; text fields are untrusted bytes.

// SAO Binary Descriptor Constants
#define SAO_EEPROM_ADDR         0x50
#define SAO_MAX_NAME_LEN        63
#define SAO_MAX_DRIVER_NAME_LEN 31
#define SAO_MAX_DRIVER_DATA_LEN 64
#define SAO_MAX_EXTRA_DRIVERS   4

#ifdef __DOXYGEN__
namespace cdc::mod_sao {
#endif

// SAO Driver Information
typedef struct {
    char name[SAO_MAX_DRIVER_NAME_LEN + 1];
    uint8_t data[SAO_MAX_DRIVER_DATA_LEN];
    uint8_t data_len;
} sao_driver_info_t;

// SAO Descriptor (parsed from EEPROM)
typedef struct {
    char name[SAO_MAX_NAME_LEN + 1];                    // SAO Name
    sao_driver_info_t primary_driver;                   // Primary driver
    sao_driver_info_t extra_drivers[SAO_MAX_EXTRA_DRIVERS];
    uint8_t extra_driver_count;
} sao_descriptor_t;

#ifdef __DOXYGEN__
} // namespace cdc::mod_sao
#endif

// Initialize SAO module (call after i2c bus is ready)
bool sao_init(void);

// Scan for SAO device and parse descriptor (the address width detection, then
// one header read, one read for the name, one per driver plus one per extra
// driver header)
// Returns true if SAO with valid descriptor found
bool sao_scan(void);

// Get the parsed descriptor (only valid if sao_scan returned true)
bool sao_read_descriptor(sao_descriptor_t* desc);

// Quick check if SAO is currently detected
bool sao_is_detected(void);

// Get SAO name (empty string if not detected)
const char* sao_get_name(void);

// Get primary driver name (empty string if not detected)
const char* sao_get_driver_name(void);

// Labels of the SAO info string, in the UI language
typedef struct {
    const char* sao;            // label of the SAO name
    const char* driver;         // label of the primary driver name
    const char* driver_data;    // label of the primary driver data bytes
    const char* extra_drivers;  // label of the extra driver count
    const char* none;           // text for an empty name
} sao_info_labels_t;

// Format SAO info string for UI display (empty string if not detected); one
// "<label>: <value>" line per field
void sao_get_info_string(char* buf, size_t len, const sao_info_labels_t* labels);

// Read the SAO EEPROM at a byte offset with the detected address width (16-bit
// when the width cannot be told apart). The SAO module, the SAO shell command
// and the plugin API use these two functions.
// Returns ESP_ERR_INVALID_SIZE if the range leaves the EEPROM's address space
// (256 bytes with an 8-bit address), ESP_FAIL without an I2C bus.
esp_err_t sao_eeprom_read(uint16_t offset, uint8_t* buf, size_t len);

// Write the SAO EEPROM page by page, same addressing and errors as sao_eeprom_read.
esp_err_t sao_eeprom_write(uint16_t offset, const uint8_t* buf, size_t len);
