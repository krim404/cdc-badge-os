/**
 * \file
 * \brief Host unit test for the SAO binary descriptor parser and EEPROM access.
 *
 * Compiles components/mod_sao/src/sao.cpp against a model of a 24Cxx EEPROM
 * behind the real II2cBus interface. The model sees the address bytes as they
 * go over the wire and answers like a part with an 8-bit (24C02) or a 16-bit
 * (24C32) memory address. Covers the address width detection, the badge.team
 * descriptor layout, the number of bus reads, extra drivers, bounds of the info
 * text and the removal of control characters from it.
 */

#include <cstdint>
#include <cstring>
#include <string>
#include <vector>

#include "cdc_hal/II2cBus.h"

#include "../../../components/cdc_core/src/Cp437.cpp"
#include "../../../components/mod_sao/src/sao.cpp"

#include <unity.h>

namespace {

using cdc::hal::EepromAddressing;

/// Size of the modelled 24C32.
constexpr size_t kSize16 = 4096;
/// Size of the modelled 24C02.
constexpr size_t kSize8 = 256;
/// Write page of the modelled 24C02.
constexpr size_t kPage8 = 8;

/**
 * \brief 24Cxx EEPROM at 0x50 as seen on the wire; every other call fails.
 *
 * A 16-bit part takes two address bytes; with only one it either loads it as
 * the low address byte or keeps its address pointer. An 8-bit part takes the
 * first byte as its address and a second one as a data byte, which it may keep
 * (commit) and which may advance its pointer.
 */
struct EepromBus : cdc::hal::II2cBus {
    uint8_t image[kSize16] = {};
    size_t size = kSize16;
    EepromAddressing width = EepromAddressing::TwoBytes;
    bool singleByteSetsLow = true;  ///< 16-bit part: one address byte loads the low byte.
    bool commitsDataByte = true;    ///< 8-bit part: a data byte before a repeated start is written.
    bool dataByteAdvances = true;   ///< 8-bit part: a data byte advances the pointer.
    uint32_t pointer = 0;
    int reads = 0;
    int failAt = -1;

    bool init() override { return true; }
    bool start() override { return true; }
    void stop() override {}
    cdc::core::ServiceState getState() const override { return cdc::core::ServiceState::STARTED; }
    const char* getName() const override { return "eeprom"; }
    esp_err_t addDevice(uint8_t, cdc::hal::I2cDeviceHandle*) override { return ESP_FAIL; }
    esp_err_t writeReg(cdc::hal::I2cDeviceHandle, uint8_t, const uint8_t*, size_t) override { return ESP_FAIL; }
    esp_err_t readReg(cdc::hal::I2cDeviceHandle, uint8_t, uint8_t*, size_t) override { return ESP_FAIL; }
    esp_err_t writeRaw(uint8_t, const uint8_t*, size_t) override { return ESP_FAIL; }
    esp_err_t readRaw(uint8_t, uint8_t*, size_t) override { return ESP_FAIL; }
    esp_err_t writeReadRaw(uint8_t, const uint8_t*, size_t, uint8_t*, size_t) override { return ESP_FAIL; }
    bool probe(uint8_t) override { return true; }

    /** \brief Address bytes and data of one write transaction, as the part receives them. */
    void receive(const std::vector<uint8_t>& bytes, bool stop) {
        if (width == EepromAddressing::TwoBytes) {
            if (bytes.size() == 1) {
                if (singleByteSetsLow) pointer = bytes[0];
                return;
            }
            pointer = static_cast<uint32_t>(bytes[0] << 8 | bytes[1]) % size;
            for (size_t i = 2; i < bytes.size(); i++) image[(pointer++) % size] = bytes[i];
            return;
        }
        pointer = bytes[0];
        const uint32_t page = pointer - pointer % kPage8;
        for (size_t i = 1; i < bytes.size(); i++) {
            if (stop || commitsDataByte) image[page + pointer % kPage8] = bytes[i];
            if (stop || dataByteAdvances) pointer = page + (pointer + 1) % kPage8;
        }
    }

    static std::vector<uint8_t> frame(EepromAddressing addressing, uint16_t offset) {
        if (addressing == EepromAddressing::OneByte) return {static_cast<uint8_t>(offset)};
        return {static_cast<uint8_t>(offset >> 8), static_cast<uint8_t>(offset)};
    }

    esp_err_t eepromRead(uint8_t addr, EepromAddressing addressing, uint16_t offset, uint8_t* buf,
                         size_t len) override {
        if (addr != SAO_EEPROM_ADDR) return ESP_FAIL;
        if (reads++ == failAt) return ESP_FAIL;
        receive(frame(addressing, offset), false);
        for (size_t i = 0; i < len; i++) buf[i] = image[(pointer++) % size];
        return ESP_OK;
    }

    esp_err_t eepromWrite(uint8_t addr, EepromAddressing addressing, uint16_t offset, const uint8_t* buf,
                          size_t len) override {
        if (addr != SAO_EEPROM_ADDR) return ESP_FAIL;
        std::vector<uint8_t> bytes = frame(addressing, offset);
        bytes.insert(bytes.end(), buf, buf + len);
        receive(bytes, true);
        return ESP_OK;
    }
};

EepromBus s_bus;

/** \brief Makes the model a blank part of the given width with \p bytes at offset 0. */
void flash(const std::vector<uint8_t>& bytes, EepromAddressing width = EepromAddressing::TwoBytes) {
    s_bus.width = width;
    s_bus.size = width == EepromAddressing::OneByte ? kSize8 : kSize16;
    s_bus.pointer = 0;
    std::memset(s_bus.image, 0xFF, sizeof(s_bus.image));
    std::memcpy(s_bus.image, bytes.data(), bytes.size());
}

/** \brief Appends a text without terminator. */
void put(std::vector<uint8_t>& out, const char* text) {
    out.insert(out.end(), text, text + std::strlen(text));
}

bool scan() {
    s_bus.reads = 0;
    return sao_scan();
}

}  // namespace

namespace cdc::hal {
II2cBus* getI2cBus1() { return &s_bus; }
}

extern "C" void log_write(log_level_t, const char*, const char*, ...) {}

void setUp() {
    s_bus.failAt = -1;
    s_bus.singleByteSetsLow = true;
    s_bus.commitsDataByte = true;
    s_bus.dataByteAdvances = true;
}

/// Reads of the address width detection when the first window decides.
constexpr int kDetectReads = 2;

/// The badge.team example descriptor.
const std::vector<uint8_t> kExample = {0x4C, 0x49, 0x46, 0x45, 5, 4, 3, 0, 'H', 'E', 'L', 'L',
                                       'O', 't', 'e', 's', 't', 1, 2, 3};

/// English labels of the info text, as SaoModule registers them.
const sao_info_labels_t kEnglishLabels = {"SAO", "Driver", "Driver data", "Extra drivers", "(none)"};

void tearDown() {}

/** \brief The example of the badge.team page is recognised in three reads after the detection. */
static void test_standard_example() {
    flash(kExample);
    TEST_ASSERT_TRUE(scan());
    TEST_ASSERT_EQUAL(kDetectReads + 3, s_bus.reads);
    TEST_ASSERT_EQUAL_STRING("HELLO", sao_get_name());
    TEST_ASSERT_EQUAL_STRING("test", sao_get_driver_name());
    sao_descriptor_t desc = {};
    TEST_ASSERT_TRUE(sao_read_descriptor(&desc));
    TEST_ASSERT_EQUAL_UINT8(3, desc.primary_driver.data_len);
    const uint8_t data[] = {1, 2, 3};
    TEST_ASSERT_EQUAL_MEMORY(data, desc.primary_driver.data, sizeof(data));
    TEST_ASSERT_EQUAL_UINT8(0, desc.extra_driver_count);
}

/** \brief Only the standard magic counts. */
static void test_other_magic_rejected() {
    flash({0x53, 0x41, 0x4F, 0x31, 5, 'H', 'E', 'L', 'L', 'O', 4, 't', 'e', 's', 't', 3, 1, 2, 3, 0});
    TEST_ASSERT_FALSE(scan());
    TEST_ASSERT_FALSE(sao_is_detected());
    TEST_ASSERT_EQUAL_STRING("", sao_get_name());
}

/** \brief Extra drivers follow the primary one; long fields are cut, offsets stay right. */
static void test_extra_drivers_and_long_fields() {
    std::vector<uint8_t> d = {0x4C, 0x49, 0x46, 0x45, 200, 40, 70, 6};
    d.insert(d.end(), 200, 'N');
    d.insert(d.end(), 40, 'D');
    d.insert(d.end(), 70, 0xAB);
    d.push_back(3);
    d.push_back(2);
    put(d, "one");
    d.push_back(0x11);
    d.push_back(0x22);
    d.push_back(3);
    d.push_back(0);
    put(d, "two");
    flash(d);

    TEST_ASSERT_TRUE(scan());
    sao_descriptor_t desc = {};
    TEST_ASSERT_TRUE(sao_read_descriptor(&desc));
    TEST_ASSERT_EQUAL(SAO_MAX_NAME_LEN, std::strlen(desc.name));
    TEST_ASSERT_EQUAL(SAO_MAX_DRIVER_NAME_LEN, std::strlen(desc.primary_driver.name));
    TEST_ASSERT_EQUAL_UINT8(SAO_MAX_DRIVER_DATA_LEN, desc.primary_driver.data_len);
    TEST_ASSERT_EQUAL_STRING("one", desc.extra_drivers[0].name);
    TEST_ASSERT_EQUAL_UINT8(2, desc.extra_drivers[0].data_len);
    TEST_ASSERT_EQUAL_HEX8(0x22, desc.extra_drivers[0].data[1]);
    TEST_ASSERT_EQUAL_STRING("two", desc.extra_drivers[1].name);
    // 6 announced, at most SAO_MAX_EXTRA_DRIVERS read; bytes after "two" are 0xFF.
    TEST_ASSERT_EQUAL_UINT8(SAO_MAX_EXTRA_DRIVERS, desc.extra_driver_count);
    TEST_ASSERT_TRUE(s_bus.reads <= kDetectReads + 3 + 2 * SAO_MAX_EXTRA_DRIVERS);
}

/** \brief A failed read of an extra driver leaves only the drivers read. */
static void test_extra_driver_read_failure() {
    std::vector<uint8_t> d = {0x4C, 0x49, 0x46, 0x45, 1, 1, 0, 2, 'S', 'd', 1, 0, 'x', 1, 0, 'y'};
    flash(d);
    s_bus.failAt = kDetectReads + 5;
    TEST_ASSERT_TRUE(scan());
    sao_descriptor_t desc = {};
    TEST_ASSERT_TRUE(sao_read_descriptor(&desc));
    TEST_ASSERT_EQUAL_UINT8(1, desc.extra_driver_count);
    TEST_ASSERT_EQUAL_STRING("x", desc.extra_drivers[0].name);
}

/** \brief The info text stays inside any buffer and carries no control characters. */
static void test_info_text_bounded_and_printable() {
    std::vector<uint8_t> d = {0x4C, 0x49, 0x46, 0x45, 12, 4, 0, 0};
    put(d, "A\r\n[E] fake\x1b");
    put(d, "drv\x07");
    flash(d);
    TEST_ASSERT_TRUE(scan());

    char info[256];
    sao_get_info_string(info, sizeof(info), &kEnglishLabels);
    TEST_ASSERT_EQUAL_STRING("SAO: A[E] fake\nDriver: drv\n", info);

    for (size_t len = 1; len < 24; len++) {
        std::vector<char> small(len + 1, '#');
        sao_get_info_string(small.data(), len, &kEnglishLabels);
        TEST_ASSERT_TRUE(std::strlen(small.data()) < len);
        TEST_ASSERT_EQUAL_CHAR('#', small[len]);
    }
}

/** \brief The info text takes every label from the caller, also for an empty name. */
static void test_info_text_uses_given_labels() {
    std::vector<uint8_t> d = {0x4C, 0x49, 0x46, 0x45, 0, 2, 1, 1, 'd', 'v', 0x7F, 1, 0, 'x'};
    flash(d);
    TEST_ASSERT_TRUE(scan());

    const sao_info_labels_t german = {"SAO", "Treiber", "Treiberdaten", "Weitere Treiber", "(keiner)"};
    char info[256];
    sao_get_info_string(info, sizeof(info), &german);
    TEST_ASSERT_EQUAL_STRING("SAO: (keiner)\nTreiber: dv\nTreiberdaten: 7F\nWeitere Treiber: 1\n - x\n", info);
}

/** \brief A 24C02 is read with one address byte, and the detection leaves its content as it was. */
static void test_8bit_part_detected_unchanged() {
    for (int variant = 0; variant < 4; variant++) {
        flash(kExample, EepromAddressing::OneByte);
        s_bus.image[0x80] = 0x5A;
        s_bus.commitsDataByte = (variant & 1) != 0;
        s_bus.dataByteAdvances = (variant & 2) != 0;
        uint8_t before[kSize8];
        std::memcpy(before, s_bus.image, sizeof(before));

        TEST_ASSERT_TRUE(scan());
        TEST_ASSERT_EQUAL(kDetectReads + 3, s_bus.reads);
        TEST_ASSERT_EQUAL_STRING("HELLO", sao_get_name());
        uint8_t b = 0;
        TEST_ASSERT_EQUAL(ESP_OK, sao_eeprom_read(0x80, &b, 1));
        TEST_ASSERT_EQUAL_HEX8(0x5A, b);
        TEST_ASSERT_EQUAL_MEMORY(before, s_bus.image, sizeof(before));
    }
}

/** \brief A 24C32 is read with two address bytes, whatever it does with a single one. */
static void test_16bit_part_detected() {
    for (int variant = 0; variant < 2; variant++) {
        flash(kExample);
        s_bus.singleByteSetsLow = variant == 0;
        s_bus.pointer = 0x123;
        s_bus.image[0x180] = 0xA5;
        TEST_ASSERT_TRUE(scan());
        TEST_ASSERT_EQUAL_STRING("HELLO", sao_get_name());
        uint8_t b = 0;
        TEST_ASSERT_EQUAL(ESP_OK, sao_eeprom_read(0x180, &b, 1));
        TEST_ASSERT_EQUAL_HEX8(0xA5, b);
        const uint8_t w[] = {1, 2, 3};
        TEST_ASSERT_EQUAL(ESP_OK, sao_eeprom_write(0x200, w, sizeof(w)));
        TEST_ASSERT_EQUAL_MEMORY(w, s_bus.image + 0x200, sizeof(w));
    }
}

/** \brief Equal bytes at the start decide nothing; a later window of a 24C02 does. */
static void test_8bit_part_with_blank_start() {
    flash({}, EepromAddressing::OneByte);
    s_bus.image[0x47] = 0x11;
    const uint8_t w[] = {0xC0, 0xDE};
    TEST_ASSERT_EQUAL(ESP_OK, sao_eeprom_write(0x10, w, sizeof(w)));
    TEST_ASSERT_EQUAL_MEMORY(w, s_bus.image + 0x10, sizeof(w));
    uint8_t b[2] = {};
    TEST_ASSERT_EQUAL(ESP_OK, sao_eeprom_read(0x10, b, sizeof(b)));
    TEST_ASSERT_EQUAL_MEMORY(w, b, sizeof(w));
}

/**
 * \brief A blank part is addressed with two bytes: right for a 24C32; a blank
 *        24C02 holds the data once the same write is repeated.
 */
static void test_blank_parts() {
    const uint8_t magic[] = {0x4C, 0x49, 0x46, 0x45};
    flash({});
    TEST_ASSERT_EQUAL(ESP_OK, sao_eeprom_write(0, magic, sizeof(magic)));
    TEST_ASSERT_EQUAL_MEMORY(magic, s_bus.image, sizeof(magic));

    flash({}, EepromAddressing::OneByte);
    TEST_ASSERT_EQUAL(ESP_OK, sao_eeprom_write(0, magic, sizeof(magic)));
    uint8_t back[sizeof(magic)] = {};
    TEST_ASSERT_EQUAL(ESP_OK, sao_eeprom_read(0, back, sizeof(back)));
    TEST_ASSERT_TRUE(std::memcmp(magic, back, sizeof(magic)) != 0);
    TEST_ASSERT_EQUAL(ESP_OK, sao_eeprom_write(0, magic, sizeof(magic)));
    TEST_ASSERT_EQUAL(ESP_OK, sao_eeprom_read(0, back, sizeof(back)));
    TEST_ASSERT_EQUAL_MEMORY(magic, back, sizeof(magic));
}

/** \brief An 8-bit part has 256 bytes; a 16-bit part the full 16-bit range. */
static void test_address_space_limits() {
    uint8_t buf[16] = {};
    flash(kExample, EepromAddressing::OneByte);
    TEST_ASSERT_EQUAL(ESP_ERR_INVALID_SIZE, sao_eeprom_read(250, buf, 10));
    TEST_ASSERT_EQUAL(ESP_ERR_INVALID_SIZE, sao_eeprom_write(255, buf, 2));
    TEST_ASSERT_EQUAL(ESP_OK, sao_eeprom_read(246, buf, 10));
    flash(kExample);
    TEST_ASSERT_EQUAL(ESP_OK, sao_eeprom_read(250, buf, 10));
    TEST_ASSERT_EQUAL(ESP_ERR_INVALID_SIZE, sao_eeprom_read(0xFFF8, buf, 16));
}

int main(int, char**) {
    UNITY_BEGIN();
    RUN_TEST(test_standard_example);
    RUN_TEST(test_other_magic_rejected);
    RUN_TEST(test_extra_drivers_and_long_fields);
    RUN_TEST(test_extra_driver_read_failure);
    RUN_TEST(test_info_text_bounded_and_printable);
    RUN_TEST(test_info_text_uses_given_labels);
    RUN_TEST(test_8bit_part_detected_unchanged);
    RUN_TEST(test_16bit_part_detected);
    RUN_TEST(test_8bit_part_with_blank_start);
    RUN_TEST(test_blank_parts);
    RUN_TEST(test_address_space_limits);
    return UNITY_END();
}
