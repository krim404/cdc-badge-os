/**
 * \brief SAO (Standardized Add-On) binary descriptor parser for the badge.team
 *        SAO standard (https://badge.team/docs/standards/sao/binary_descriptor/).
 */

#include "mod_sao/sao.h"
#include "cdc_core/Cp437.h"
#include "cdc_core/StringUtils.h"
#include "cdc_hal/II2cBus.h"
#include "cdc_log.h"
#include <algorithm>
#include <cstdarg>
#include <cstdio>
#include <cstring>

static const char* TAG = "SAO";

/// Magic at EEPROM offset 0.
static constexpr uint8_t kSaoMagic[] = {'L', 'I', 'F', 'E'};

/// Magic followed by the four length bytes: name, driver name, driver data, extra drivers.
struct __attribute__((packed)) SaoHeader {
    uint8_t magic[sizeof(kSaoMagic)];
    uint8_t name_len;
    uint8_t driver_name_len;
    uint8_t driver_data_len;
    uint8_t extra_driver_count;
};

/// Length bytes in front of each extra driver: name, data.
struct __attribute__((packed)) SaoExtraHeader {
    uint8_t name_len;
    uint8_t data_len;
};

/// Size of the address space with an 8-bit memory address (24C01/24C02 class).
static constexpr uint32_t kSaoAddressSpace8 = 0x100;
/// Size of the address space with a 16-bit memory address.
static constexpr uint32_t kSaoAddressSpace16 = 0x10000;
/// Bytes compared per window of the address width detection.
static constexpr size_t kSaoProbeLen = 16;

/// One read covers a driver name and the kept driver data; a length byte is at most UINT8_MAX.
static constexpr size_t kSaoBlockMax = UINT8_MAX + SAO_MAX_DRIVER_DATA_LEN;

static sao_descriptor_t g_sao_descriptor;
static bool g_sao_detected = false;
static bool g_sao_initialized = false;
static cdc::hal::II2cBus* g_sao_bus = nullptr;
static uint8_t g_sao_block[kSaoBlockMax];

using cdc::hal::EepromAddressing;

/** \brief Size of the address space reachable with \p addressing. */
static uint32_t sao_address_space(EepromAddressing addressing) {
    return addressing == EepromAddressing::OneByte ? kSaoAddressSpace8 : kSaoAddressSpace16;
}

/** \brief `true` if all \p len bytes at \p p are equal. */
static bool sao_all_equal(const uint8_t* p, size_t len) {
    for (size_t i = 1; i < len; i++) {
        if (p[i] != p[0]) return false;
    }
    return true;
}

/**
 * \brief Detects the memory address width of the SAO EEPROM with reads only.
 *
 * For a window at the 8-bit offset o, A is read with the one address byte o,
 * then B with the two address bytes o and A[0]. An 8-bit EEPROM takes o as its
 * address and A[0] as a data byte for o, which already holds A[0], so its
 * content stays the same even if the part kept that byte; the read after the
 * repeated start returns the bytes from o or o + 1, so B equals A or A moved
 * by one byte. A 16-bit EEPROM returns the bytes at (o << 8) | A[0] instead,
 * which differ from A unless the content repeats there. A window whose bytes
 * are all equal reads the same with both widths and decides nothing; the next
 * window is tried, up to the end of the 8-bit address space.
 * \return The detected width; two address bytes when no window decides or a read fails.
 */
static EepromAddressing sao_detect_addressing() {
    uint8_t a[kSaoProbeLen];
    uint8_t b[kSaoProbeLen];
    for (uint32_t o = 0; o < kSaoAddressSpace8; o += kSaoProbeLen) {
        const auto probe = static_cast<uint16_t>(o << 8);
        if (g_sao_bus->eepromRead(SAO_EEPROM_ADDR, EepromAddressing::OneByte, static_cast<uint16_t>(o),
                                  a, sizeof(a)) != ESP_OK ||
            g_sao_bus->eepromRead(SAO_EEPROM_ADDR, EepromAddressing::TwoBytes, probe | a[0], b,
                                  sizeof(b)) != ESP_OK) {
            break;
        }
        const bool aligned = memcmp(a, b, sizeof(a)) == 0 || memcmp(a + 1, b, sizeof(a) - 1) == 0;
        if (!aligned) return EepromAddressing::TwoBytes;
        if (!sao_all_equal(a, sizeof(a))) return EepromAddressing::OneByte;
    }
    return EepromAddressing::TwoBytes;
}

/**
 * \brief Reads bytes from the SAO EEPROM in one bus transaction.
 * \param addressing Memory address width of the EEPROM.
 * \param offset Start address in EEPROM.
 * \param data Output buffer receiving the bytes.
 * \param len Number of bytes to read.
 * \return ESP error code; ESP_ERR_INVALID_SIZE past the address space.
 */
static esp_err_t sao_read_eeprom(EepromAddressing addressing, uint32_t offset, uint8_t* data, size_t len) {
    if (!g_sao_bus) return ESP_FAIL;
    if (len == 0) return ESP_OK;
    if (offset + len > sao_address_space(addressing)) return ESP_ERR_INVALID_SIZE;
    return g_sao_bus->eepromRead(SAO_EEPROM_ADDR, addressing, static_cast<uint16_t>(offset), data, len);
}

/**
 * \brief Copies a text field of the descriptor, cut to its buffer.
 */
static void sao_copy_text(char* dst, size_t dst_size, const uint8_t* src, size_t len) {
    const size_t n = std::min(len, dst_size - 1);
    memcpy(dst, src, n);
    dst[n] = '\0';
}

/**
 * \brief Reads a driver name and its data in one transaction.
 * \param addressing Memory address width of the EEPROM.
 * \param offset EEPROM address of the driver name.
 * \param name_len Driver name length from the descriptor.
 * \param data_len Driver data length from the descriptor.
 * \param out Output driver.
 * \return `true` on success.
 */
static bool sao_read_driver(EepromAddressing addressing, uint32_t offset, uint8_t name_len,
                            uint8_t data_len, sao_driver_info_t* out) {
    const uint8_t kept_data = std::min<uint8_t>(data_len, SAO_MAX_DRIVER_DATA_LEN);
    if (sao_read_eeprom(addressing, offset, g_sao_block, name_len + kept_data) != ESP_OK) return false;
    sao_copy_text(out->name, sizeof(out->name), g_sao_block, name_len);
    memcpy(out->data, g_sao_block + name_len, kept_data);
    out->data_len = kept_data;
    return true;
}

/**
 * \brief Parses the SAO binary descriptor from EEPROM content.
 *
 * Layout: SaoHeader, the name, the driver name, the driver data, then each
 * extra driver as SaoExtraHeader, its name and its data. Texts and data are
 * cut to the descriptor limits; at most SAO_MAX_EXTRA_DRIVERS extra drivers
 * are read, and extra_driver_count is the number read.
 * \param desc Output descriptor structure.
 * \return `true` if the magic matched and the name and primary driver were read.
 */
static bool sao_parse_descriptor(sao_descriptor_t* desc) {
    if (!desc) return false;
    memset(desc, 0, sizeof(sao_descriptor_t));

    const EepromAddressing addressing = sao_detect_addressing();
    SaoHeader header = {};
    if (sao_read_eeprom(addressing, 0, reinterpret_cast<uint8_t*>(&header), sizeof(header)) != ESP_OK) {
        LOG_D(TAG, "Failed to read descriptor header");
        return false;
    }
    if (memcmp(header.magic, kSaoMagic, sizeof(kSaoMagic)) != 0) {
        LOG_D(TAG, "Invalid magic: %02X %02X %02X %02X",
              header.magic[0], header.magic[1], header.magic[2], header.magic[3]);
        return false;
    }

    uint32_t offset = sizeof(header);
    const uint8_t kept_name = std::min<uint8_t>(header.name_len, SAO_MAX_NAME_LEN);
    if (sao_read_eeprom(addressing, offset, g_sao_block, kept_name) != ESP_OK) return false;
    sao_copy_text(desc->name, sizeof(desc->name), g_sao_block, kept_name);
    offset += header.name_len;

    if (!sao_read_driver(addressing, offset, header.driver_name_len, header.driver_data_len, &desc->primary_driver)) {
        return false;
    }
    offset += header.driver_name_len + header.driver_data_len;

    const uint8_t extras = std::min<uint8_t>(header.extra_driver_count, SAO_MAX_EXTRA_DRIVERS);
    for (uint8_t i = 0; i < extras; i++) {
        SaoExtraHeader extra = {};
        if (sao_read_eeprom(addressing, offset, reinterpret_cast<uint8_t*>(&extra), sizeof(extra)) != ESP_OK) break;
        offset += sizeof(extra);
        if (!sao_read_driver(addressing, offset, extra.name_len, extra.data_len, &desc->extra_drivers[i])) break;
        offset += extra.name_len + extra.data_len;
        desc->extra_driver_count = static_cast<uint8_t>(i + 1);
    }
    return true;
}

bool sao_init(void) {
    if (g_sao_initialized) return true;

    g_sao_bus = cdc::hal::getI2cBus1();
    if (!g_sao_bus) {
        LOG_E(TAG, "I2C1 bus not available");
        return false;
    }

    if (g_sao_bus->getState() == cdc::core::ServiceState::UNINITIALIZED) {
        if (!g_sao_bus->init()) {
            LOG_E(TAG, "I2C1 init failed");
            return false;
        }
    }
    if (g_sao_bus->getState() == cdc::core::ServiceState::INITIALIZED) {
        g_sao_bus->start();
    }

    memset(&g_sao_descriptor, 0, sizeof(g_sao_descriptor));
    g_sao_detected = false;
    g_sao_initialized = true;
    LOG_I(TAG, "SAO module initialized");
    return true;
}

bool sao_scan(void) {
    if (!g_sao_initialized) {
        if (!sao_init()) return false;
    }

    g_sao_detected = false;
    memset(&g_sao_descriptor, 0, sizeof(g_sao_descriptor));

    if (sao_parse_descriptor(&g_sao_descriptor)) {
        g_sao_detected = true;
        char name[SAO_MAX_NAME_LEN + 1];
        char driver[SAO_MAX_DRIVER_NAME_LEN + 1];
        cdc::core::copyTerminalSafe(g_sao_descriptor.name, name, sizeof(name));
        cdc::core::copyTerminalSafe(g_sao_descriptor.primary_driver.name, driver, sizeof(driver));
        LOG_I(TAG, "SAO detected: %s (driver: %s)", name, driver);
        return true;
    }

    LOG_D(TAG, "No SAO detected");
    return false;
}

esp_err_t sao_eeprom_read(uint16_t offset, uint8_t* buf, size_t len) {
    if (!buf) return ESP_ERR_INVALID_ARG;
    if (!sao_init()) return ESP_FAIL;
    return sao_read_eeprom(sao_detect_addressing(), offset, buf, len);
}

esp_err_t sao_eeprom_write(uint16_t offset, const uint8_t* buf, size_t len) {
    if (!buf || len == 0) return ESP_ERR_INVALID_ARG;
    if (!sao_init()) return ESP_FAIL;
    const EepromAddressing addressing = sao_detect_addressing();
    if (offset + len > sao_address_space(addressing)) return ESP_ERR_INVALID_SIZE;
    return g_sao_bus->eepromWrite(SAO_EEPROM_ADDR, addressing, offset, buf, len);
}

bool sao_read_descriptor(sao_descriptor_t* desc) {
    if (!desc) return false;
    if (!g_sao_detected) {
        memset(desc, 0, sizeof(sao_descriptor_t));
        return false;
    }
    memcpy(desc, &g_sao_descriptor, sizeof(sao_descriptor_t));
    return true;
}

bool sao_is_detected(void) {
    return g_sao_detected;
}

const char* sao_get_name(void) {
    if (!g_sao_detected) return "";
    return g_sao_descriptor.name;
}

const char* sao_get_driver_name(void) {
    if (!g_sao_detected) return "";
    return g_sao_descriptor.primary_driver.name;
}

/**
 * \brief Appends formatted text to a buffer, cut to its size.
 * \param buf Output buffer.
 * \param len Buffer size.
 * \param pos In/out: used bytes, never beyond `len - 1`.
 * \param fmt printf format.
 */
static void sao_appendf(char* buf, size_t len, size_t* pos, const char* fmt, ...) {
    if (*pos + 1 >= len) return;
    va_list args;
    va_start(args, fmt);
    const int n = vsnprintf(buf + *pos, len - *pos, fmt, args);
    va_end(args);
    if (n > 0) *pos = std::min(*pos + static_cast<size_t>(n), len - 1);
}

void sao_get_info_string(char* buf, size_t len, const sao_info_labels_t* labels) {
    if (!buf || len == 0) return;
    buf[0] = '\0';

    if (!g_sao_detected || !labels) return;

    char text[SAO_MAX_NAME_LEN + 1];
    size_t pos = 0;
    cdc::core::cp437::displaySafe(g_sao_descriptor.name, text, sizeof(text));
    sao_appendf(buf, len, &pos, "%s: %s\n", labels->sao, text[0] ? text : labels->none);
    cdc::core::cp437::displaySafe(g_sao_descriptor.primary_driver.name, text, sizeof(text));
    sao_appendf(buf, len, &pos, "%s: %s\n", labels->driver, text[0] ? text : labels->none);

    if (g_sao_descriptor.primary_driver.data_len > 0) {
        sao_appendf(buf, len, &pos, "%s:", labels->driver_data);
        for (uint8_t i = 0; i < g_sao_descriptor.primary_driver.data_len; i++) {
            sao_appendf(buf, len, &pos, " %02X", g_sao_descriptor.primary_driver.data[i]);
        }
        sao_appendf(buf, len, &pos, "\n");
    }

    if (g_sao_descriptor.extra_driver_count > 0) {
        sao_appendf(buf, len, &pos, "%s: %u\n", labels->extra_drivers, g_sao_descriptor.extra_driver_count);
        for (uint8_t i = 0; i < g_sao_descriptor.extra_driver_count; i++) {
            cdc::core::cp437::displaySafe(g_sao_descriptor.extra_drivers[i].name, text, sizeof(text));
            sao_appendf(buf, len, &pos, " - %s\n", text);
        }
    }
}
