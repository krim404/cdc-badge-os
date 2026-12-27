/**
 * I2C bus implementation on the ESP-IDF I2C master driver.
 */

#include "cdc_hal/II2cBus.h"
#include "cdc_hal/hw_config.h"
#include "driver/i2c_master.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "cdc_log.h"

#include <mutex>

static const char* TAG = "I2cBus";

namespace cdc::hal {

/** \brief I2C bus timing configuration constants. */
static constexpr uint32_t I2C_FREQ_HZ = 100000;  // 100kHz standard mode
static constexpr int I2C_TIMEOUT_MS = 100;
static constexpr int I2C_PROBE_TIMEOUT_MS = 20;
static constexpr uint8_t I2C_GLITCH_FILTER_CYCLES = 7;
static constexpr uint8_t I2C_ADDR_MASK = 0x7F;  // The bus sends seven address bits.

/**
 * Internal device structure
 */
struct I2cDevice {
    i2c_master_dev_handle_t handle;
};

/**
 * One hardware I2C bus. mutex_ serializes the transactions: the driver changes
 * bus state before it takes its own lock, and raw_ changes its address per call.
 */
class I2cBusImpl : public II2cBus {
public:
    I2cBusImpl(i2c_port_num_t port, gpio_num_t sda, gpio_num_t scl, const char* name)
        : port_(port), sda_(sda), scl_(scl), name_(name) {}

    // IService implementation
    bool init() override;
    bool start() override;
    void stop() override;
    core::ServiceState getState() const override { return state_; }
    const char* getName() const override { return name_; }

    // II2cBus implementation
    esp_err_t addDevice(uint8_t addr, I2cDeviceHandle* out_dev) override;
    esp_err_t writeReg(I2cDeviceHandle dev, uint8_t reg,
                       const uint8_t* data, size_t len) override;
    esp_err_t readReg(I2cDeviceHandle dev, uint8_t reg,
                      uint8_t* data, size_t len) override;
    esp_err_t writeRaw(uint8_t addr, const uint8_t* data, size_t len) override;
    esp_err_t readRaw(uint8_t addr, uint8_t* data, size_t len) override;
    esp_err_t writeReadRaw(uint8_t addr, const uint8_t* wr, size_t wr_len,
                           uint8_t* rd, size_t rd_len) override;
    bool probe(uint8_t addr) override;
    esp_err_t eepromRead(uint8_t addr, EepromAddressing addressing, uint16_t offset,
                         uint8_t* buf, size_t len) override;
    esp_err_t eepromWrite(uint8_t addr, EepromAddressing addressing, uint16_t offset,
                          const uint8_t* buf, size_t len) override;

private:
    /// \brief Creates a driver device; \p addr may change later.
    esp_err_t newDevice(uint8_t addr, i2c_master_dev_handle_t* out);
    /// \brief Points raw_ to \p addr. Caller holds mutex_.
    esp_err_t selectRaw(uint8_t addr);

    std::mutex mutex_;
    i2c_master_bus_handle_t bus_ = nullptr;
    i2c_master_dev_handle_t raw_ = nullptr;  ///< For the transactions that name an address.
    i2c_port_num_t port_;
    gpio_num_t sda_;
    gpio_num_t scl_;
    const char* name_;
    core::ServiceState state_ = core::ServiceState::UNINITIALIZED;

    // Static device pool (avoid heap allocation)
    static constexpr size_t MAX_DEVICES = 4;
    I2cDevice devices_[MAX_DEVICES] = {};
    size_t deviceCount_ = 0;
};

/**
 * \brief Initializes hardware I2C controller and driver once.
 * \return `true` if the bus is initialized or started.
 */
bool I2cBusImpl::init() {
    if (state_ != core::ServiceState::UNINITIALIZED) {
        return state_ == core::ServiceState::INITIALIZED || state_ == core::ServiceState::STARTED;
    }

    // The driver logs a missing ACK as an error; callers probe for absent devices.
    esp_log_level_set("i2c.master", ESP_LOG_NONE);

    i2c_master_bus_config_t conf = {};
    conf.i2c_port = port_;
    conf.sda_io_num = sda_;
    conf.scl_io_num = scl_;
    conf.clk_source = I2C_CLK_SRC_DEFAULT;
    conf.glitch_ignore_cnt = I2C_GLITCH_FILTER_CYCLES;
    conf.flags.enable_internal_pullup = true;

    esp_err_t err = i2c_new_master_bus(&conf, &bus_);
    if (err == ESP_OK) err = newDevice(0, &raw_);
    if (err != ESP_OK) {
        LOG_E(TAG, "%s: I2C master setup failed: %d", name_, err);
        if (bus_) (void)i2c_del_master_bus(bus_);
        bus_ = nullptr;
        state_ = core::ServiceState::ERROR;
        return false;
    }

    state_ = core::ServiceState::INITIALIZED;
    LOG_I(TAG, "%s initialized (SDA=%d, SCL=%d)", name_, sda_, scl_);
    return true;
}

esp_err_t I2cBusImpl::newDevice(uint8_t addr, i2c_master_dev_handle_t* out) {
    i2c_device_config_t conf = {};
    conf.dev_addr_length = I2C_ADDR_BIT_LEN_7;
    conf.device_address = addr;
    conf.scl_speed_hz = I2C_FREQ_HZ;
    return i2c_master_bus_add_device(bus_, &conf, out);
}

esp_err_t I2cBusImpl::selectRaw(uint8_t addr) {
    if (!raw_) return ESP_ERR_INVALID_STATE;
    // The driver keeps the bus locked when it refuses an address above seven bits.
    return i2c_master_device_change_address(raw_, addr & I2C_ADDR_MASK, I2C_TIMEOUT_MS);
}

/**
 * \brief Marks an initialized bus as started; the driver stays installed.
 * \return `true` if the bus is started.
 */
bool I2cBusImpl::start() {
    if (state_ == core::ServiceState::INITIALIZED) state_ = core::ServiceState::STARTED;
    return state_ == core::ServiceState::STARTED;
}

/** \brief Returns a started bus to initialized; the driver stays installed. */
void I2cBusImpl::stop() {
    if (state_ == core::ServiceState::STARTED) state_ = core::ServiceState::INITIALIZED;
}

/**
 * \brief Registers an I2C target device in static device pool.
 * \param addr 7-bit device address.
 * \param out_dev Output handle for registered device.
 * \return ESP-IDF status code.
 */
esp_err_t I2cBusImpl::addDevice(uint8_t addr, I2cDeviceHandle* out_dev) {
    std::lock_guard<std::mutex> lock(mutex_);
    if (!bus_) return ESP_ERR_INVALID_STATE;
    if (deviceCount_ >= MAX_DEVICES) {
        LOG_E(TAG, "%s: device pool full", name_);
        return ESP_ERR_NO_MEM;
    }

    I2cDevice* dev = &devices_[deviceCount_];
    const esp_err_t err = newDevice(addr, &dev->handle);
    if (err != ESP_OK) return err;
    ++deviceCount_;
    *out_dev = dev;

    LOG_I(TAG, "%s: added device at 0x%02X", name_, addr);
    return ESP_OK;
}

/**
 * \brief Writes bytes to a register of an I2C device.
 * \param handle Device handle.
 * \param reg Register address.
 * \param data Data buffer.
 * \param len Number of bytes to write.
 * \return ESP-IDF status code.
 */
esp_err_t I2cBusImpl::writeReg(I2cDeviceHandle handle, uint8_t reg,
                               const uint8_t* data, size_t len) {
    auto* dev = static_cast<I2cDevice*>(handle);
    if (!dev) return ESP_ERR_INVALID_ARG;

    i2c_master_transmit_multi_buffer_info_t parts[2] = {};
    parts[0].write_buffer = &reg;
    parts[0].buffer_size = 1;
    parts[1].write_buffer = data;
    parts[1].buffer_size = len;
    std::lock_guard<std::mutex> lock(mutex_);
    return i2c_master_multi_buffer_transmit(dev->handle, parts, data && len > 0 ? 2 : 1, I2C_TIMEOUT_MS);
}

/**
 * \brief Reads bytes from a register of an I2C device.
 * \param handle Device handle.
 * \param reg Register address.
 * \param data Output data buffer.
 * \param len Number of bytes to read.
 * \return ESP-IDF status code.
 */
esp_err_t I2cBusImpl::readReg(I2cDeviceHandle handle, uint8_t reg,
                              uint8_t* data, size_t len) {
    auto* dev = static_cast<I2cDevice*>(handle);
    if (!dev || !data || len == 0) return ESP_ERR_INVALID_ARG;

    std::lock_guard<std::mutex> lock(mutex_);
    return i2c_master_transmit_receive(dev->handle, &reg, 1, data, len, I2C_TIMEOUT_MS);
}

esp_err_t I2cBusImpl::writeRaw(uint8_t addr, const uint8_t* data, size_t len) {
    if (!data && len > 0) return ESP_ERR_INVALID_ARG;
    std::lock_guard<std::mutex> lock(mutex_);
    // An empty write only addresses the device, which is what a probe does.
    if (len == 0) return bus_ ? i2c_master_probe(bus_, addr, I2C_TIMEOUT_MS) : ESP_ERR_INVALID_STATE;
    const esp_err_t err = selectRaw(addr);
    return err != ESP_OK ? err : i2c_master_transmit(raw_, data, len, I2C_TIMEOUT_MS);
}

esp_err_t I2cBusImpl::readRaw(uint8_t addr, uint8_t* data, size_t len) {
    if (!data || len == 0) return ESP_ERR_INVALID_ARG;
    std::lock_guard<std::mutex> lock(mutex_);
    const esp_err_t err = selectRaw(addr);
    return err != ESP_OK ? err : i2c_master_receive(raw_, data, len, I2C_TIMEOUT_MS);
}

esp_err_t I2cBusImpl::writeReadRaw(uint8_t addr, const uint8_t* wr, size_t wr_len,
                                   uint8_t* rd, size_t rd_len) {
    if ((!wr && wr_len > 0) || !rd || rd_len == 0) return ESP_ERR_INVALID_ARG;
    if (wr_len == 0) return readRaw(addr, rd, rd_len);
    std::lock_guard<std::mutex> lock(mutex_);
    const esp_err_t err = selectRaw(addr);
    return err != ESP_OK ? err : i2c_master_transmit_receive(raw_, wr, wr_len, rd, rd_len, I2C_TIMEOUT_MS);
}

bool I2cBusImpl::probe(uint8_t addr) {
    std::lock_guard<std::mutex> lock(mutex_);
    return bus_ && i2c_master_probe(bus_, addr, I2C_PROBE_TIMEOUT_MS) == ESP_OK;
}

/// Size of the memory address space of an EEPROM with one address byte.
static constexpr uint32_t EEPROM_ONE_BYTE_SPACE = 0x100;
/// Write page of an EEPROM with one address byte (24C01/24C02); a write must not cross it.
static constexpr size_t EEPROM_PAGE_ONE_BYTE = 8;
/// Write page used with two address bytes (24C32 has 32, larger parts more; 16 divides them).
static constexpr size_t EEPROM_PAGE_MAX = 16;

static constexpr size_t eepromPage(EepromAddressing addressing) {
    return addressing == EepromAddressing::OneByte ? EEPROM_PAGE_ONE_BYTE : EEPROM_PAGE_MAX;
}

/**
 * \brief Writes the memory address of \p offset, most significant byte first.
 * \return Address bytes written.
 */
static size_t eepromAddress(EepromAddressing addressing, uint16_t offset, uint8_t* out) {
    if (addressing == EepromAddressing::OneByte) {
        out[0] = static_cast<uint8_t>(offset);
        return 1;
    }
    out[0] = static_cast<uint8_t>(offset >> 8);
    out[1] = static_cast<uint8_t>(offset & 0xff);
    return 2;
}

/** \brief `true` if the range [offset, offset + len) fits the address space of \p addressing. */
static bool eepromRangeOk(EepromAddressing addressing, uint16_t offset, size_t len) {
    return addressing != EepromAddressing::OneByte ||
           static_cast<uint32_t>(offset) + len <= EEPROM_ONE_BYTE_SPACE;
}

esp_err_t I2cBusImpl::eepromRead(uint8_t addr, EepromAddressing addressing, uint16_t offset,
                                 uint8_t* buf, size_t len) {
    if (!buf || len == 0 || !eepromRangeOk(addressing, offset, len)) return ESP_ERR_INVALID_ARG;
    uint8_t reg[2];
    const size_t regLen = eepromAddress(addressing, offset, reg);
    return writeReadRaw(addr, reg, regLen, buf, len);
}

esp_err_t I2cBusImpl::eepromWrite(uint8_t addr, EepromAddressing addressing, uint16_t offset,
                                  const uint8_t* buf, size_t len) {
    if (!buf || len == 0 || !eepromRangeOk(addressing, offset, len)) return ESP_ERR_INVALID_ARG;
    const size_t page = eepromPage(addressing);
    size_t written = 0;
    while (written < len) {
        uint16_t cur = static_cast<uint16_t>(offset + written);
        size_t room = page - (cur % page);
        size_t chunk = (len - written < room) ? (len - written) : room;
        uint8_t frame[2 + EEPROM_PAGE_MAX];
        const size_t regLen = eepromAddress(addressing, cur, frame);
        for (size_t i = 0; i < chunk; ++i) frame[regLen + i] = buf[written + i];
        esp_err_t err = writeRaw(addr, frame, regLen + chunk);
        if (err != ESP_OK) return err;
        vTaskDelay(pdMS_TO_TICKS(5));  // EEPROM self-timed write cycle
        written += chunk;
    }
    return ESP_OK;
}

/** \brief Singleton instances for both hardware I2C ports. */
static I2cBusImpl g_i2c0(I2C_NUM_0, I2C0_SDA_PIN, I2C0_SCL_PIN, "i2c0");
static I2cBusImpl g_i2c1(I2C_NUM_1, I2C1_SDA_PIN, I2C1_SCL_PIN, "i2c1");

/**
 * \brief Returns singleton instance of I2C bus 0.
 * \return Pointer to `II2cBus` instance.
 */
II2cBus* getI2cBus0() { return &g_i2c0; }
/**
 * \brief Returns singleton instance of I2C bus 1.
 * \return Pointer to `II2cBus` instance.
 */
II2cBus* getI2cBus1() { return &g_i2c1; }

} // namespace cdc::hal
