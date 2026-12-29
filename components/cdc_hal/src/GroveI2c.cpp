/**
 * \file GroveI2c.cpp
 * \brief I2C master in software on the Grove port. Both I2C controllers of the
 *        ESP32-S3 serve other buses (hw_config.h).
 */

#include "SoftI2c.h"
#include "cdc_hal/II2cBus.h"
#include "cdc_hal/hw_config.h"
#include "cdc_log.h"

#include "driver/gpio.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

#include <initializer_list>

namespace cdc::hal {

namespace {

constexpr const char* TAG = "GroveI2c";

/// The Grove lines, for one call.
class GrovePins {
public:
    void setSda(bool level) { (void)gpio_set_level(GROVE_I2C_SDA_PIN, level); }
    void setScl(bool level) { (void)gpio_set_level(GROVE_I2C_SCL_PIN, level); }
    bool sda() const { return gpio_get_level(GROVE_I2C_SDA_PIN) != 0; }
    bool scl() const { return gpio_get_level(GROVE_I2C_SCL_PIN) != 0; }
    int64_t now() const { return esp_timer_get_time(); }

    /// Lets tasks of lower priority run after BUSY_MAX_US without a pause.
    void relax()
    {
        if (now() - busy_since_ < BUSY_MAX_US) return;
        vTaskDelay(PAUSE_TICKS);
        busy_since_ = now();
    }

private:
    static constexpr int64_t BUSY_MAX_US = 10000;
    static constexpr TickType_t PAUSE_TICKS = 2;  // at least one whole tick
    int64_t busy_since_ = esp_timer_get_time();
};

using Master = SoftI2c<GrovePins>;

esp_err_t toEspErr(Master::Result result)
{
    switch (result) {
        case Master::Result::Ok:   return ESP_OK;
        case Master::Result::Nack: return ESP_ERR_NOT_FOUND;
        default:
            LOG_W(TAG, "timeout (SDA=%d, SCL=%d)", gpio_get_level(GROVE_I2C_SDA_PIN),
                  gpio_get_level(GROVE_I2C_SCL_PIN));
            return ESP_ERR_TIMEOUT;
    }
}

class GroveI2c : public II2cTransfer {
public:
    esp_err_t writeRaw(uint8_t addr, const uint8_t* data, size_t len) override
    {
        if (!data && len > 0) return ESP_ERR_INVALID_ARG;
        return transfer(addr, data, len, nullptr, 0);
    }

    esp_err_t readRaw(uint8_t addr, uint8_t* data, size_t len) override
    {
        return writeReadRaw(addr, nullptr, 0, data, len);
    }

    esp_err_t writeReadRaw(uint8_t addr, const uint8_t* wr, size_t wr_len,
                           uint8_t* rd, size_t rd_len) override
    {
        if ((!wr && wr_len > 0) || !rd || rd_len == 0) return ESP_ERR_INVALID_ARG;
        return transfer(addr, wr, wr_len, rd, rd_len);
    }

    bool probe(uint8_t addr) override { return writeRaw(addr, nullptr, 0) == ESP_OK; }

    esp_err_t scan(uint8_t* found, size_t* count) override
    {
        GrovePins pins;
        return toEspErr(Master(pins).scan(found, count));
    }

private:
    static esp_err_t transfer(uint8_t addr, const uint8_t* wr, size_t wr_len, uint8_t* rd, size_t rd_len)
    {
        GrovePins pins;
        return toEspErr(Master(pins).transfer(addr, wr, wr_len, rd, rd_len));
    }
};

}  // namespace

II2cTransfer* openGroveI2c()
{
    static GroveI2c s_bus;
    for (const gpio_num_t pin : {GROVE_I2C_SDA_PIN, GROVE_I2C_SCL_PIN}) {
        gpio_config_t cfg{};
        cfg.pin_bit_mask = 1ULL << pin;
        cfg.mode = GPIO_MODE_INPUT_OUTPUT_OD;
        cfg.pull_up_en = GPIO_PULLUP_ENABLE;
        cfg.pull_down_en = GPIO_PULLDOWN_DISABLE;
        cfg.intr_type = GPIO_INTR_DISABLE;
        if (gpio_reset_pin(pin) != ESP_OK || gpio_set_level(pin, 1) != ESP_OK || gpio_config(&cfg) != ESP_OK) {
            return nullptr;
        }
    }
    return &s_bus;
}

}  // namespace cdc::hal
