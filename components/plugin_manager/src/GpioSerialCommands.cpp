/**
 * \file GpioSerialCommands.cpp
 * \brief Native serial mini-module for direct GPIO / ADC / I2C poking.
 *
 * Same pin whitelist + hard block list as the plugin GPIO host API. No
 * capability check (the user is physically holding the badge), but firmware-
 * internal pins (TROPIC01 SPI, display SPI, charger, USB, PSRAM) are still
 * blocked at the static block list level.
 *
 * Subcommands:
 *   GPIO LIST                                  pins on the whitelist + current mode
 *   GPIO MODE <pin> in|out|out_od [pull_up|pull_down|none]
 *   GPIO WRITE <pin> 0|1
 *   GPIO READ  <pin>
 *   GPIO RELEASE <pin>
 *   ADC READ <pin>                             oneshot ADC (mV)
 *   I2C SCAN <bus>                             list 7-bit addrs that ACK
 *   SAO EEPROM_READ <off> <count>              read the add-on EEPROM (hex)
 *   SAO EEPROM_WRITE <off> <hex>               write it, read back and compare
 */

#include "cdc_hal/II2cBus.h"
#include "cdc_log.h"
#include "mod_sao/sao.h"
#include "plugin_manager/PluginGpioPolicy.h"
#include "serial_cmd/ICommandRegistry.h"
#include "serial_cmd/Console.h"
#include "serial_cmd/SubCommand.h"
#include "HexUtil.h"

#include "driver/gpio.h"
#include "driver/i2c.h"
#include "esp_adc/adc_oneshot.h"

#include <cstdarg>
#include <cstdio>
#include <cstring>

namespace cdc::plugin_manager {

static const char* TAG = "GPIO_CMD";
static const char* CMD_MODULE = "gpio";

namespace {

using cdc::serial::Console;
using cdc::serial::parseNumberArg;

/// Exclusive bound of a GPIO number.
constexpr unsigned long PIN_LIMIT = GPIO_NUM_MAX;
/// Exclusive bound of an output level (0 or 1).
constexpr unsigned long LEVEL_LIMIT = 2;
/// Exclusive bound of an I2C port number.
constexpr unsigned long I2C_BUS_LIMIT = I2C_NUM_MAX;
/// Exclusive bound of a SAO EEPROM offset (16-bit address; 8-bit parts end at 256).
constexpr unsigned long SAO_OFFSET_LIMIT = 0x10000;
/// Most bytes one SAO EEPROM_READ returns.
constexpr unsigned long SAO_READ_MAX = 256;
/// Most bytes one SAO EEPROM_WRITE takes.
constexpr size_t SAO_WRITE_MAX = 128;

inline bool is_allowed(unsigned long pin) {
    return pin < PIN_LIMIT && gpio_policy::isAllowed(static_cast<uint8_t>(pin));
}

void send(const char* line) { Console::printf("%s\r\n", line); }
void sendf(const char* fmt, ...)
{
    char buf[256];
    va_list ap;
    va_start(ap, fmt);
    std::vsnprintf(buf, sizeof(buf), fmt, ap);
    va_end(ap);
    send(buf);
}

void cmd_list()
{
    send("pin  status");
    for (size_t i = 0; i < gpio_policy::ALLOWED_COUNT; ++i) {
        sendf(" %2u  free", static_cast<unsigned>(gpio_policy::ALLOWED[i]));
    }
}

void cmd_mode(const char* args)
{
    char dir_buf[16] = {0};
    char pull_buf[16] = "none";
    unsigned long pin = 0;
    const char* rest = nullptr;
    if (!parseNumberArg(args, PIN_LIMIT, pin, &rest) ||
        std::sscanf(rest, "%15s %15s", dir_buf, pull_buf) < 1) {
        send("ERR usage_pin_mode_pull"); return;
    }
    if (!is_allowed(pin)) { send("ERR pin_not_allowed"); return; }

    gpio_mode_t mode;
    if      (std::strcmp(dir_buf, "in")     == 0) mode = GPIO_MODE_INPUT;
    else if (std::strcmp(dir_buf, "out")    == 0) mode = GPIO_MODE_OUTPUT;
    else if (std::strcmp(dir_buf, "out_od") == 0) mode = GPIO_MODE_OUTPUT_OD;
    else { send("ERR mode_in_out_out_od"); return; }

    gpio_pull_mode_t pull = GPIO_FLOATING;
    if      (std::strcmp(pull_buf, "pull_up")   == 0) pull = GPIO_PULLUP_ONLY;
    else if (std::strcmp(pull_buf, "pull_down") == 0) pull = GPIO_PULLDOWN_ONLY;

    gpio_config_t cfg{};
    cfg.pin_bit_mask = 1ULL << pin;
    cfg.intr_type    = GPIO_INTR_DISABLE;
    cfg.mode         = mode;
    cfg.pull_up_en   = pull == GPIO_PULLUP_ONLY   ? GPIO_PULLUP_ENABLE   : GPIO_PULLUP_DISABLE;
    cfg.pull_down_en = pull == GPIO_PULLDOWN_ONLY ? GPIO_PULLDOWN_ENABLE : GPIO_PULLDOWN_DISABLE;
    if (gpio_config(&cfg) != ESP_OK) { send("ERR gpio_config"); return; }
    send("OK");
}

void cmd_write(const char* args)
{
    unsigned long pin = 0;
    unsigned long level = 0;
    const char* rest = nullptr;
    if (!parseNumberArg(args, PIN_LIMIT, pin, &rest) || !parseNumberArg(rest, LEVEL_LIMIT, level)) {
        send("ERR usage_pin_level"); return;
    }
    if (!is_allowed(pin)) { send("ERR pin_not_allowed"); return; }
    if (gpio_set_level(static_cast<gpio_num_t>(pin), static_cast<uint32_t>(level)) != ESP_OK) {
        send("ERR set_level"); return;
    }
    send("OK");
}

void cmd_read(const char* args)
{
    unsigned long pin = 0;
    if (!parseNumberArg(args, PIN_LIMIT, pin)) { send("ERR usage_pin"); return; }
    if (!is_allowed(pin)) { send("ERR pin_not_allowed"); return; }
    sendf("%d", gpio_get_level(static_cast<gpio_num_t>(pin)));
}

void cmd_release(const char* args)
{
    unsigned long pin = 0;
    if (!parseNumberArg(args, PIN_LIMIT, pin)) { send("ERR usage_pin"); return; }
    if (!is_allowed(pin)) { send("ERR pin_not_allowed"); return; }
    gpio_reset_pin(static_cast<gpio_num_t>(pin));
    send("OK");
}

void gpioDispatch(const char* args)
{
    if (!args || !*args) { send("ERR missing_subcmd"); return; }
    while (*args == ' ') args++;
    const char* space = std::strchr(args, ' ');
    size_t sub_len = space ? static_cast<size_t>(space - args) : std::strlen(args);
    const char* rest = space ? space + 1 : "";

    auto eq = [&](const char* w) {
        return std::strlen(w) == sub_len && strncasecmp(args, w, sub_len) == 0;
    };

    if      (eq("LIST"))    cmd_list();
    else if (eq("MODE"))    cmd_mode(rest);
    else if (eq("WRITE"))   cmd_write(rest);
    else if (eq("READ"))    cmd_read(rest);
    else if (eq("RELEASE")) cmd_release(rest);
    else                    send("ERR unknown_subcmd");
}

// ESP32-S3 ADC1 channel mapping for the user-accessible pins.
// (ADC2 is unreliable when WiFi is active, so we expose only ADC1 here.)
struct AdcMap { uint8_t pin; adc_channel_t ch; };
constexpr AdcMap ADC1_PINS[] = {
    { 2, ADC_CHANNEL_1 }, { 3, ADC_CHANNEL_2 },
    { 4, ADC_CHANNEL_3 }, { 5, ADC_CHANNEL_4 },
    { 6, ADC_CHANNEL_5 }, { 7, ADC_CHANNEL_6 },
    { 9, ADC_CHANNEL_8 },
};

bool pin_to_adc(uint8_t pin, adc_channel_t& ch_out) {
    for (const auto& m : ADC1_PINS) {
        if (m.pin == pin) { ch_out = m.ch; return true; }
    }
    return false;
}

void adcDispatch(const char* args)
{
    if (!args || strncasecmp(args, "READ", 4) != 0) { send("ERR usage_ADC_READ_pin"); return; }
    while (*args && *args != ' ') args++;
    while (*args == ' ') args++;
    unsigned long pin = 0;
    if (!parseNumberArg(args, PIN_LIMIT, pin)) { send("ERR usage_pin"); return; }

    adc_channel_t ch;
    if (!pin_to_adc(static_cast<uint8_t>(pin), ch)) { send("ERR pin_no_adc1"); return; }

    adc_oneshot_unit_handle_t unit;
    adc_oneshot_unit_init_cfg_t unit_cfg{};
    unit_cfg.unit_id  = ADC_UNIT_1;
    unit_cfg.ulp_mode = ADC_ULP_MODE_DISABLE;
    if (adc_oneshot_new_unit(&unit_cfg, &unit) != ESP_OK) { send("ERR adc_unit"); return; }

    adc_oneshot_chan_cfg_t chan_cfg{};
    chan_cfg.atten    = ADC_ATTEN_DB_12;
    chan_cfg.bitwidth = ADC_BITWIDTH_DEFAULT;
    if (adc_oneshot_config_channel(unit, ch, &chan_cfg) != ESP_OK) {
        send("ERR adc_chan_config");
        adc_oneshot_del_unit(unit);
        return;
    }
    int raw = 0;
    if (adc_oneshot_read(unit, ch, &raw) != ESP_OK) { send("ERR adc_read"); }
    else sendf("raw=%d", raw);
    adc_oneshot_del_unit(unit);
}

void i2cDispatch(const char* args)
{
    if (!args || strncasecmp(args, "SCAN", 4) != 0) { send("ERR usage_I2C_SCAN_bus"); return; }
    while (*args && *args != ' ') args++;
    while (*args == ' ') args++;
    unsigned long bus_l = 1;
    if (*args && !parseNumberArg(args, I2C_BUS_LIMIT, bus_l)) { send("ERR usage_I2C_SCAN_bus"); return; }
    if (bus_l == 0) { send("ERR bus0_reserved"); return; }

    i2c_port_t port = static_cast<i2c_port_t>(bus_l);
    bool any = false;
    for (uint8_t addr = 0x08; addr < 0x78; ++addr) {
        i2c_cmd_handle_t cmd = i2c_cmd_link_create();
        i2c_master_start(cmd);
        i2c_master_write_byte(cmd, (addr << 1) | I2C_MASTER_WRITE, true);
        i2c_master_stop(cmd);
        esp_err_t err = i2c_master_cmd_begin(port, cmd, pdMS_TO_TICKS(20));
        i2c_cmd_link_delete(cmd);
        if (err == ESP_OK) {
            sendf("0x%02X", addr);
            any = true;
        }
    }
    if (!any) send("(none)");
}

// SAO EEPROM (24Cxx-style, I2C1 @ 0x50, 8- or 16-bit memory address) through
// the SAO module functions the plugin API uses too ----------------------------

/// Sends the answer for a failed SAO EEPROM access.
void send_sao_error(esp_err_t err)
{
    send(err == ESP_ERR_INVALID_SIZE ? "ERR range" : "ERR i2c");
}

void sao_read(const char* args)
{
    unsigned long offset = 0, count = 0;
    const char* rest = nullptr;
    if (!parseNumberArg(args, SAO_OFFSET_LIMIT, offset, &rest) ||
        !parseNumberArg(rest, SAO_READ_MAX + 1, count)) {
        send("ERR usage_offset_count"); return;
    }
    if (count == 0) { send("ERR count_1_256"); return; }

    uint8_t buf[SAO_READ_MAX] = {0};
    const esp_err_t err = sao_eeprom_read(static_cast<uint16_t>(offset), buf, count);
    if (err != ESP_OK) { send_sao_error(err); return; }

    char hex[SAO_READ_MAX * 2 + 1];
    for (size_t i = 0; i < count; ++i) std::snprintf(hex + i * 2, 3, "%02X", buf[i]);
    hex[count * 2] = '\0';
    send(hex);
}

void sao_write(const char* args)
{
    unsigned long offset = 0;
    const char* hex = nullptr;
    if (!parseNumberArg(args, SAO_OFFSET_LIMIT, offset, &hex)) {
        send("ERR usage_offset_hex"); return;
    }
    size_t hex_len = std::strlen(hex);
    if (hex_len == 0 || hex_len % 2 != 0) { send("ERR hex_len"); return; }
    size_t bytes = hex_len / 2;
    if (bytes > SAO_WRITE_MAX) { send("ERR max_128"); return; }

    uint8_t data[SAO_WRITE_MAX];
    for (size_t i = 0; i < bytes; ++i) {
        int h = hex_val(hex[i * 2]), l = hex_val(hex[i * 2 + 1]);
        if (h < 0 || l < 0) { send("ERR hex"); return; }
        data[i] = static_cast<uint8_t>((h << 4) | l);
    }

    const auto off = static_cast<uint16_t>(offset);
    esp_err_t err = sao_eeprom_write(off, data, bytes);
    if (err != ESP_OK) { send_sao_error(err); return; }
    uint8_t back[SAO_WRITE_MAX];
    err = sao_eeprom_read(off, back, bytes);
    if (err != ESP_OK) { send_sao_error(err); return; }
    if (std::memcmp(back, data, bytes) != 0) { send("ERR verify"); return; }
    send("OK");
}

void saoDispatch(const char* args)
{
    if (!args || !*args) { send("ERR missing_subcmd"); return; }
    while (*args == ' ') args++;
    const char* space = std::strchr(args, ' ');
    size_t sub_len = space ? static_cast<size_t>(space - args) : std::strlen(args);
    const char* rest = space ? space + 1 : "";

    auto eq = [&](const char* w) {
        return std::strlen(w) == sub_len && strncasecmp(args, w, sub_len) == 0;
    };

    if      (eq("EEPROM_READ"))  sao_read(rest);
    else if (eq("EEPROM_WRITE")) sao_write(rest);
    else                          send("ERR usage_SAO_EEPROM_READ_WRITE");
}

}  // namespace

void registerGpioSerialCommands()
{
    auto& reg = cdc::serial::getCommandRegistry();
    reg.registerCommand({"GPIO", "GPIO LIST/MODE/WRITE/READ/RELEASE on user pins", gpioDispatch, CMD_MODULE, true});
    reg.registerCommand({"ADC",  "ADC READ <pin>",                                  adcDispatch,  CMD_MODULE, true});
    reg.registerCommand({"I2C",  "I2C SCAN <bus>",                                  i2cDispatch,  CMD_MODULE, true});
    reg.registerCommand({"SAO",  "SAO EEPROM_READ <off> <count> | EEPROM_WRITE <off> <hex>", saoDispatch, CMD_MODULE, true});
    LOG_I(TAG, "GPIO/ADC/I2C/SAO serial commands registered");
}

}  // namespace cdc::plugin_manager
