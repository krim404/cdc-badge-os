/**
 * \file GpioSerialCommands.cpp
 * \brief Native serial mini-module for hardware debugging on the user pins:
 *        GPIO, a level probe, ADC, I2C, UART, SPI and the SAO EEPROM.
 *
 * Same pin whitelist + hard block list as the plugin GPIO host API. No
 * capability check (the user is physically holding the badge), but firmware-
 * internal pins (TROPIC01 SPI, display SPI, charger, USB, PSRAM) are still
 * blocked at the static block list level.
 *
 * UART and SPI open their pins through the GPIO matrix. They, and I2C on the
 * Grove port for one command, hold their pins in the plugin pin lock table, so
 * they refuse a pin a plugin holds and no plugin can take one of theirs. The
 * shell UART is UART2, the plugin UART is UART1; the shell SPI transfer borrows
 * the plugin bus (SPI3) only while no plugin owns it.
 *
 * Subcommands (<addr> and <count> take decimal or 0x hex, `-` is no pin):
 *   GPIO LIST                                  whitelist pins: level and pad configuration
 *   GPIO MODE <pin> in|out|out_od [pull_up|pull_down|none]
 *   GPIO WRITE <pin> 0|1
 *   GPIO READ  <pin>
 *   GPIO RELEASE <pin>
 *   GPIO PROBE <pin> [ms]                      sample the level: high/low share,
 *                                              edges, shortest pulse, baud estimate
 *   ADC READ <pin>                             oneshot ADC (mV)
 *   I2C SCAN [1]                               list 7-bit addrs that ACK on bus 1
 *   I2C READ <addr> <count>                    read bytes (hex)
 *   I2C WRITE <addr> <hex>                     write bytes
 *   I2C WRREAD <addr> <hex> <count>            write, repeated start, read
 *   I2C GROVE SCAN|READ|WRITE|WRREAD ...       the same on the Grove port (SDA GPIO 3, SCL GPIO 2)
 *   UART OPEN <tx|-> <rx|-> <baud> [8N1]       open the shell UART; tx == rx is single-wire
 *   UART WRITE <hex> | UART TEXT <text>        send bytes or text
 *   UART READ [count] [wait_ms]                received bytes (hex and ASCII)
 *   UART CLOSE
 *   SPI XFER <sclk> <mosi|-> <miso|-> <cs|-> <mode> <hz> <hex>
 *                                              one full-duplex transfer, read bytes in hex
 *   SAO EEPROM_READ <off> <count>              read the add-on EEPROM (hex)
 *   SAO EEPROM_WRITE <off> <hex>               write it, read back and compare
 */

#include "cdc_hal/II2cBus.h"
#include "cdc_hal/hw_config.h"
#include "cdc_log.h"
#include "mod_sao/sao.h"
#include "plugin_manager/PluginGpioPolicy.h"
#include "plugin_manager/host_api.h"
#include "serial_cmd/ICommandRegistry.h"
#include "serial_cmd/Console.h"
#include "serial_cmd/SubCommand.h"
#include "HexUtil.h"

#include "driver/gpio.h"
#include "driver/i2c_types.h"
#include "driver/uart.h"
#include "esp_adc/adc_oneshot.h"
#include "esp_private/gpio.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "soc/gpio_sig_map.h"

#include <algorithm>
#include <cctype>
#include <cstdarg>
#include <cstdio>
#include <cstring>
#include <iterator>

namespace cdc::plugin_manager {

static const char* TAG = "GPIO_CMD";
static const char* CMD_MODULE = "gpio";

extern "C" bool plg_gpio_in_use(uint8_t pin);
extern "C" bool plg_gpio_shell_claim(uint8_t pin);
extern "C" void plg_gpio_shell_release(uint8_t pin);
extern "C" int  plg_uart_send(int port, const uint8_t* data, size_t len, uint32_t timeout_ms);
extern "C" int  plg_spi_shell_transfer(uint8_t sclk, uint8_t mosi, uint8_t miso, uint8_t cs,
                                       uint8_t mode, uint32_t freq_hz, const uint8_t* tx,
                                       uint8_t* rx, size_t len);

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
/// Most bytes one I2C, UART or SPI command sends or returns; 64 bytes are 128
/// hex digits and keep a command within the 255-character line.
constexpr size_t BUS_DATA_MAX = 64;
/// Exclusive bound of a 7-bit I2C address.
constexpr unsigned long I2C_ADDR_LIMIT = 0x80;

/// GPIO PROBE sampling window in milliseconds: default and largest.
constexpr unsigned long PROBE_DEFAULT_MS = 200;
constexpr unsigned long PROBE_MAX_MS = 1000;
/// GPIO PROBE yields for one tick after this many microseconds of sampling.
constexpr int64_t PROBE_YIELD_US = 50000;
/// A GPIO PROBE sample that took longer than this was interrupted; an edge
/// seen in it has no reliable time.
constexpr int64_t PROBE_SAMPLE_GAP_US = 5;
constexpr int64_t US_PER_MS = 1000;
constexpr int64_t US_PER_S = 1000000;
constexpr int PERCENT = 100;

/// The shell UART; the plugin UART is UART_NUM_1.
constexpr uart_port_t SHELL_UART = UART_NUM_2;
constexpr int SHELL_UART_RX_BUFFER = 1024;
/// Largest wait of UART READ, and the send limit of UART WRITE and TEXT, in ms.
constexpr unsigned long UART_WAIT_MAX_MS = 1000;
constexpr unsigned long BAUD_LIMIT = HOST_UART_BAUD_MAX + 1;
#if defined(CONFIG_ESP_CONSOLE_UART_NUM)
static_assert(CONFIG_ESP_CONSOLE_UART_NUM != SHELL_UART, "the shell UART must not be the console UART");
#endif

/// SPI XFER limits.
constexpr unsigned long SPI_MODE_LIMIT = 4;
constexpr unsigned long SPI_FREQ_LIMIT = HOST_SPI_FREQ_MAX + 1;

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

/// Parses `hex` (an even number of hex digits) into at most `max` bytes.
/// \return The byte count, or -1 for bad input or more than `max` bytes.
int parse_hex(const char* hex, uint8_t* out, size_t max)
{
    const size_t len = std::strlen(hex);
    if (len == 0 || len % 2 != 0 || len / 2 > max) return -1;
    for (size_t i = 0; i < len / 2; ++i) {
        const int h = hex_val(hex[i * 2]), l = hex_val(hex[i * 2 + 1]);
        if (h < 0 || l < 0) return -1;
        out[i] = static_cast<uint8_t>((h << 4) | l);
    }
    return static_cast<int>(len / 2);
}

/// Sends `data` as one line of hex digits, "(none)" when empty.
void send_hex(const uint8_t* data, size_t len)
{
    if (len == 0) { send("(none)"); return; }
    char hex[SAO_READ_MAX * 2 + 1];
    len = std::min<size_t>(len, SAO_READ_MAX);
    for (size_t i = 0; i < len; ++i) std::snprintf(hex + i * 2, 3, "%02X", data[i]);
    hex[len * 2] = '\0';
    send(hex);
}

/// Copies the next space-separated token of `p` into `buf` and advances `p`.
bool next_token(const char*& p, char* buf, size_t cap)
{
    while (*p == ' ' || *p == '\t') ++p;
    size_t n = 0;
    while (*p && *p != ' ' && *p != '\t') {
        if (n + 1 >= cap) return false;
        buf[n++] = *p++;
    }
    buf[n] = '\0';
    return n > 0;
}

/// Parses a decimal or 0x-prefixed hex number below `limit`.
bool parse_value(const char* text, unsigned long limit, unsigned long& value)
{
    if (!text || !*text) return false;
    const bool hex = text[0] == '0' && (text[1] == 'x' || text[1] == 'X');
    char* end = nullptr;
    value = std::strtoul(hex ? text + 2 : text, &end, hex ? 16 : 10);
    return end && *end == '\0' && end != (hex ? text + 2 : text) && value < limit;
}

/// Next token as a number below `limit` (decimal or 0x hex).
bool next_value(const char*& p, unsigned long limit, unsigned long& value)
{
    char buf[16];
    return next_token(p, buf, sizeof(buf)) && parse_value(buf, limit, value);
}

/// Next token as a pin for UART or SPI: `-` for none, otherwise a whitelist
/// pin. Sends the error and returns false otherwise.
bool next_bus_pin(const char*& p, uint8_t& pin)
{
    char buf[8];
    if (!next_token(p, buf, sizeof(buf))) { send("ERR usage"); return false; }
    if (std::strcmp(buf, "-") == 0) { pin = HOST_PIN_NONE; return true; }
    unsigned long v = 0;
    if (!parse_value(buf, PIN_LIMIT, v) || !is_allowed(v)) { send("ERR pin_not_allowed"); return false; }
    pin = static_cast<uint8_t>(v);
    return true;
}

/// Gives back the used pins of `pins`, each once.
void release_bus_pins(const uint8_t* pins, size_t count)
{
    for (size_t i = 0; i < count; ++i) {
        if (pins[i] == HOST_PIN_NONE || std::find(pins, pins + i, pins[i]) != pins + i) continue;
        plg_gpio_shell_release(pins[i]);
    }
}

/// Holds the used pins of `pins` (a repeated pin once) for the shell. On a
/// pin someone else holds, sends the error and holds nothing.
bool claim_bus_pins(const uint8_t* pins, size_t count)
{
    for (size_t i = 0; i < count; ++i) {
        if (pins[i] == HOST_PIN_NONE || std::find(pins, pins + i, pins[i]) != pins + i) continue;
        if (!plg_gpio_shell_claim(pins[i])) {
            release_bus_pins(pins, i);
            send("ERR pin_held");
            return false;
        }
    }
    return true;
}

void cmd_list()
{
    send("pin lvl ie oe od pu pd func  plugin");
    for (size_t i = 0; i < gpio_policy::ALLOWED_COUNT; ++i) {
        const uint8_t pin = gpio_policy::ALLOWED[i];
        if (!gpio_policy::isAllowed(pin)) continue;
        gpio_io_config_t io{};
        if (gpio_get_io_config(static_cast<gpio_num_t>(pin), &io) != ESP_OK) {
            sendf(" %2u  ERR io_config", static_cast<unsigned>(pin));
            continue;
        }
        const bool periph = io.oe && io.sig_out != SIG_GPIO_OUT_IDX;
        sendf(" %2u  %d   %d  %d  %d  %d  %d  %-5s %s", static_cast<unsigned>(pin),
              gpio_get_level(static_cast<gpio_num_t>(pin)), io.ie, io.oe, io.od, io.pu, io.pd,
              periph ? "periph" : "gpio", plg_gpio_in_use(pin) ? "held" : "-");
    }
}

/// Level statistics GPIO PROBE gathers.
struct ProbeStats {
    int64_t high_us = 0;
    int64_t low_us = 0;
    unsigned edges = 0;
    int64_t min_pulse_us = INT64_MAX;
};

// Samples `pin` for `window_us`. A pulse only counts when both of its edges
// were seen in samples without a gap (an interrupt, a yield), so their times
// are exact to one sample.
ProbeStats probe_pin(gpio_num_t pin, int64_t window_us)
{
    ProbeStats st;
    int level = gpio_get_level(pin);
    int64_t t_prev = esp_timer_get_time();
    const int64_t end = t_prev + window_us;
    int64_t next_yield = t_prev + PROBE_YIELD_US;
    int64_t last_edge = -1;
    while (t_prev < end) {
        const int now_level = gpio_get_level(pin);
        const int64_t t = esp_timer_get_time();
        (level ? st.high_us : st.low_us) += t - t_prev;
        if (now_level != level) {
            ++st.edges;
            const bool exact = t - t_prev <= PROBE_SAMPLE_GAP_US;
            if (exact && last_edge >= 0) st.min_pulse_us = std::min(st.min_pulse_us, t - last_edge);
            last_edge = exact ? t : -1;
            level = now_level;
        }
        t_prev = t;
        if (t >= next_yield) {
            vTaskDelay(1);
            level = gpio_get_level(pin);
            t_prev = esp_timer_get_time();
            next_yield = t_prev + PROBE_YIELD_US;
            last_edge = -1;
        }
    }
    return st;
}

void cmd_probe(const char* args)
{
    const char* p = args;
    unsigned long pin = 0, ms = PROBE_DEFAULT_MS;
    if (!next_value(p, PIN_LIMIT, pin)) { send("ERR usage_pin_ms"); return; }
    if (*p && !next_value(p, PROBE_MAX_MS + 1, ms)) { send("ERR ms_1_1000"); return; }
    if (ms == 0) { send("ERR ms_1_1000"); return; }
    if (!is_allowed(pin)) { send("ERR pin_not_allowed"); return; }

    const auto io = static_cast<gpio_num_t>(pin);
    if (gpio_input_enable(io) != ESP_OK) { send("ERR input_enable"); return; }
    const ProbeStats st = probe_pin(io, static_cast<int64_t>(ms) * US_PER_MS);
    const int64_t total = std::max<int64_t>(st.high_us + st.low_us, 1);
    char pulse[48] = "min_pulse_us=- baud~-";
    if (st.min_pulse_us != INT64_MAX && st.min_pulse_us > 0) {
        std::snprintf(pulse, sizeof(pulse), "min_pulse_us=%lld baud~%lld",
                      static_cast<long long>(st.min_pulse_us),
                      static_cast<long long>(US_PER_S / st.min_pulse_us));
    }
    sendf("level=%d high=%lld%% low=%lld%% edges=%u %s", gpio_get_level(io),
          static_cast<long long>(st.high_us * PERCENT / total),
          static_cast<long long>(st.low_us * PERCENT / total), st.edges, pulse);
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
    else if (eq("PROBE"))   cmd_probe(rest);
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

/// The expansion bus with its driver installed, or nullptr.
cdc::hal::II2cBus* expansion_bus()
{
    auto* bus = cdc::hal::getI2cBus1();
    return (bus && bus->init()) ? bus : nullptr;
}

void i2c_scan(cdc::hal::II2cTransfer& bus, const char* args)
{
    unsigned long bus_l = HOST_I2C_BUS_EXPANSION;
    if (*args && !parseNumberArg(args, I2C_BUS_LIMIT, bus_l)) { send("ERR usage_I2C_SCAN_bus"); return; }
    if (bus_l != HOST_I2C_BUS_EXPANSION) { send("ERR bus0_reserved"); return; }
    uint8_t found[cdc::hal::I2C_SCAN_COUNT];
    size_t count = sizeof(found);
    if (bus.scan(found, &count) != ESP_OK) { send("ERR i2c_bus"); return; }
    for (size_t i = 0; i < count; ++i) sendf("0x%02X", found[i]);
    if (count == 0) send("(none)");
}

void i2c_read(cdc::hal::II2cTransfer& bus, const char* p)
{
    unsigned long addr = 0, count = 0;
    if (!next_value(p, I2C_ADDR_LIMIT, addr) || !next_value(p, BUS_DATA_MAX + 1, count) || count == 0) {
        send("ERR usage_addr_count"); return;
    }
    uint8_t buf[BUS_DATA_MAX];
    if (bus.readRaw(static_cast<uint8_t>(addr), buf, count) != ESP_OK) { send("ERR nack"); return; }
    send_hex(buf, count);
}

void i2c_write(cdc::hal::II2cTransfer& bus, const char* p)
{
    unsigned long addr = 0;
    char hex[BUS_DATA_MAX * 2 + 1];
    uint8_t data[BUS_DATA_MAX];
    int n = -1;
    if (next_value(p, I2C_ADDR_LIMIT, addr) && next_token(p, hex, sizeof(hex))) n = parse_hex(hex, data, BUS_DATA_MAX);
    if (n < 0) { send("ERR usage_addr_hex"); return; }
    if (bus.writeRaw(static_cast<uint8_t>(addr), data, n) != ESP_OK) { send("ERR nack"); return; }
    send("OK");
}

void i2c_write_read(cdc::hal::II2cTransfer& bus, const char* p)
{
    unsigned long addr = 0, count = 0;
    char hex[BUS_DATA_MAX * 2 + 1];
    uint8_t wr[BUS_DATA_MAX];
    int n = -1;
    if (next_value(p, I2C_ADDR_LIMIT, addr) && next_token(p, hex, sizeof(hex))) n = parse_hex(hex, wr, BUS_DATA_MAX);
    if (n < 0 || !next_value(p, BUS_DATA_MAX + 1, count) || count == 0) { send("ERR usage_addr_hex_count"); return; }
    uint8_t rd[BUS_DATA_MAX];
    if (bus.writeReadRaw(static_cast<uint8_t>(addr), wr, n, rd, count) != ESP_OK) { send("ERR nack"); return; }
    send_hex(rd, count);
}

/// Runs one I2C subcommand. \p bus is nullptr when the bus did not open.
void i2c_run(cdc::hal::II2cTransfer* bus, const char* args)
{
    const char* space = std::strchr(args, ' ');
    size_t sub_len = space ? static_cast<size_t>(space - args) : std::strlen(args);
    const char* rest = space ? space + 1 : "";
    auto eq = [&](const char* w) {
        return std::strlen(w) == sub_len && strncasecmp(args, w, sub_len) == 0;
    };

    if (!bus) { send("ERR i2c_bus"); return; }
    if      (eq("SCAN"))   i2c_scan(*bus, rest);
    else if (eq("READ"))   i2c_read(*bus, rest);
    else if (eq("WRITE"))  i2c_write(*bus, rest);
    else if (eq("WRREAD")) i2c_write_read(*bus, rest);
    else                   send("ERR usage_I2C_SCAN_READ_WRITE_WRREAD");
}

void i2cDispatch(const char* args)
{
    if (!args || !*args) { send("ERR missing_subcmd"); return; }
    while (*args == ' ') args++;
    const char* p = args;
    char first[sizeof("GROVE")];
    if (!next_token(p, first, sizeof(first)) || strcasecmp(first, "GROVE") != 0) {
        i2c_run(expansion_bus(), args);
        return;
    }
    while (*p == ' ') p++;
    constexpr uint8_t pins[] = { GROVE_I2C_SCL_PIN, GROVE_I2C_SDA_PIN };
    if (!claim_bus_pins(pins, std::size(pins))) return;
    i2c_run(cdc::hal::openGroveI2c(), p);
    release_bus_pins(pins, std::size(pins));
}

// Shell UART (UART2) ----------------------------------------------------------

constexpr size_t UART_PIN_COUNT = 2;
bool    s_uart_open = false;
uint8_t s_uart_pins[UART_PIN_COUNT] = { HOST_PIN_NONE, HOST_PIN_NONE };  // TX, RX

/// Parses a line setting such as 8N1 into `cfg`.
bool parse_line_setting(const char* text, uart_config_t& cfg)
{
    if (std::strlen(text) != 3) return false;
    switch (text[0]) {
        case '5': cfg.data_bits = UART_DATA_5_BITS; break;
        case '6': cfg.data_bits = UART_DATA_6_BITS; break;
        case '7': cfg.data_bits = UART_DATA_7_BITS; break;
        case '8': cfg.data_bits = UART_DATA_8_BITS; break;
        default: return false;
    }
    switch (std::toupper(static_cast<unsigned char>(text[1]))) {
        case 'N': cfg.parity = UART_PARITY_DISABLE; break;
        case 'E': cfg.parity = UART_PARITY_EVEN; break;
        case 'O': cfg.parity = UART_PARITY_ODD; break;
        default: return false;
    }
    switch (text[2]) {
        case '1': cfg.stop_bits = UART_STOP_BITS_1; break;
        case '2': cfg.stop_bits = UART_STOP_BITS_2; break;
        default: return false;
    }
    return true;
}

void uart_close_shell()
{
    if (!s_uart_open) return;
    uart_driver_delete(SHELL_UART);
    release_bus_pins(s_uart_pins, UART_PIN_COUNT);
    s_uart_pins[0] = s_uart_pins[1] = HOST_PIN_NONE;
    s_uart_open = false;
}

void uart_open(const char* p)
{
    uint8_t tx = HOST_PIN_NONE, rx = HOST_PIN_NONE;
    if (!next_bus_pin(p, tx) || !next_bus_pin(p, rx)) return;
    unsigned long baud = 0;
    if (!next_value(p, BAUD_LIMIT, baud) || baud < HOST_UART_BAUD_MIN) { send("ERR baud"); return; }
    if (tx == HOST_PIN_NONE && rx == HOST_PIN_NONE) { send("ERR no_pin"); return; }

    uart_config_t cfg{};
    cfg.baud_rate  = static_cast<int>(baud);
    cfg.data_bits  = UART_DATA_8_BITS;
    cfg.parity     = UART_PARITY_DISABLE;
    cfg.stop_bits  = UART_STOP_BITS_1;
    cfg.flow_ctrl  = UART_HW_FLOWCTRL_DISABLE;
    cfg.source_clk = UART_SCLK_XTAL;  // unaffected by frequency scaling, which halves the APB clock
    char setting[8];
    if (next_token(p, setting, sizeof(setting)) && !parse_line_setting(setting, cfg)) {
        send("ERR setting_like_8N1"); return;
    }

    uart_close_shell();
    const uint8_t pins[UART_PIN_COUNT] = { tx, rx };
    if (!claim_bus_pins(pins, UART_PIN_COUNT)) return;
    if (uart_driver_install(SHELL_UART, SHELL_UART_RX_BUFFER, 0, 0, nullptr, 0) != ESP_OK) {
        release_bus_pins(pins, UART_PIN_COUNT);
        send("ERR driver"); return;
    }
    s_uart_open = true;
    s_uart_pins[0] = tx;
    s_uart_pins[1] = rx;
    const int tx_io = tx == HOST_PIN_NONE ? UART_PIN_NO_CHANGE : tx;
    const int rx_io = rx == HOST_PIN_NONE ? UART_PIN_NO_CHANGE : rx;
    esp_err_t err = uart_param_config(SHELL_UART, &cfg);
    if (err == ESP_OK) err = uart_set_pin(SHELL_UART, tx_io, rx_io, UART_PIN_NO_CHANGE, UART_PIN_NO_CHANGE);
    if (err == ESP_OK && tx == rx) {
        err = gpio_od_enable(static_cast<gpio_num_t>(tx));
        if (err == ESP_OK) err = gpio_pullup_en(static_cast<gpio_num_t>(tx));
    }
    if (err != ESP_OK) { uart_close_shell(); send("ERR config"); return; }
    send("OK");
}

void uart_send(const uint8_t* data, size_t len)
{
    if (!s_uart_open) { send("ERR not_open"); return; }
    if (s_uart_pins[0] == HOST_PIN_NONE) { send("ERR no_tx"); return; }
    const int sent = plg_uart_send(SHELL_UART, data, len, UART_WAIT_MAX_MS);
    if (sent < 0) { send("ERR write"); return; }
    if (static_cast<size_t>(sent) < len) { sendf("ERR timeout sent=%d", sent); return; }
    send("OK");
}

void uart_read(const char* p)
{
    if (!s_uart_open) { send("ERR not_open"); return; }
    unsigned long count = BUS_DATA_MAX, wait_ms = 0;
    if (*p && (!next_value(p, BUS_DATA_MAX + 1, count) || count == 0)) { send("ERR count_1_64"); return; }
    if (*p && !next_value(p, UART_WAIT_MAX_MS + 1, wait_ms)) { send("ERR wait_0_1000"); return; }
    uint8_t buf[BUS_DATA_MAX];
    const int n = uart_read_bytes(SHELL_UART, buf, count, pdMS_TO_TICKS(wait_ms));
    if (n < 0) { send("ERR read"); return; }
    char ascii[BUS_DATA_MAX + 1];
    for (int i = 0; i < n; ++i) ascii[i] = std::isprint(buf[i]) ? static_cast<char>(buf[i]) : '.';
    ascii[n] = '\0';
    sendf("n=%d |%s|", n, ascii);
    send_hex(buf, static_cast<size_t>(n));
}

void uartDispatch(const char* args)
{
    if (!args || !*args) { send("ERR missing_subcmd"); return; }
    while (*args == ' ') args++;
    const char* space = std::strchr(args, ' ');
    size_t sub_len = space ? static_cast<size_t>(space - args) : std::strlen(args);
    const char* rest = space ? space + 1 : "";
    auto eq = [&](const char* w) {
        return std::strlen(w) == sub_len && strncasecmp(args, w, sub_len) == 0;
    };

    if (eq("OPEN")) { uart_open(rest); return; }
    if (eq("CLOSE")) { uart_close_shell(); send("OK"); return; }
    if (eq("READ")) { uart_read(rest); return; }
    if (eq("TEXT")) { uart_send(reinterpret_cast<const uint8_t*>(rest), std::strlen(rest)); return; }
    if (eq("WRITE")) {
        uint8_t data[BUS_DATA_MAX];
        const int n = parse_hex(rest, data, BUS_DATA_MAX);
        if (n < 0) { send("ERR hex_max_64"); return; }
        uart_send(data, static_cast<size_t>(n));
        return;
    }
    send("ERR usage_UART_OPEN_WRITE_TEXT_READ_CLOSE");
}

// Shell SPI transfer ----------------------------------------------------------

void spiDispatch(const char* args)
{
    if (!args || strncasecmp(args, "XFER", 4) != 0) { send("ERR usage_SPI_XFER"); return; }
    const char* p = args + 4;
    uint8_t sclk = 0, mosi = 0, miso = 0, cs = 0;
    if (!next_bus_pin(p, sclk) || !next_bus_pin(p, mosi) || !next_bus_pin(p, miso) || !next_bus_pin(p, cs)) return;
    unsigned long mode = 0, hz = 0;
    char hex[BUS_DATA_MAX * 2 + 1];
    uint8_t tx[BUS_DATA_MAX];
    int n = -1;
    if (next_value(p, SPI_MODE_LIMIT, mode) && next_value(p, SPI_FREQ_LIMIT, hz) && next_token(p, hex, sizeof(hex))) {
        n = parse_hex(hex, tx, BUS_DATA_MAX);
    }
    if (n < 0) { send("ERR usage_mode_hz_hex"); return; }

    const uint8_t pins[] = { sclk, mosi, miso, cs };
    if (!claim_bus_pins(pins, sizeof(pins))) return;
    uint8_t rx[BUS_DATA_MAX] = {0};
    const int rc = plg_spi_shell_transfer(sclk, mosi, miso, cs, static_cast<uint8_t>(mode),
                                          static_cast<uint32_t>(hz), tx, rx, static_cast<size_t>(n));
    release_bus_pins(pins, sizeof(pins));
    if (rc == HOST_ERR_BUSY) { send("ERR bus_held_by_plugin"); return; }
    if (rc != HOST_OK) { sendf("ERR spi %d", rc); return; }
    if (miso == HOST_PIN_NONE) { send("OK"); return; }
    send_hex(rx, static_cast<size_t>(n));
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

    send_hex(buf, count);
}

void sao_write(const char* args)
{
    unsigned long offset = 0;
    const char* hex = nullptr;
    if (!parseNumberArg(args, SAO_OFFSET_LIMIT, offset, &hex)) {
        send("ERR usage_offset_hex"); return;
    }
    uint8_t data[SAO_WRITE_MAX];
    const int parsed = parse_hex(hex, data, SAO_WRITE_MAX);
    if (parsed < 0) { send("ERR hex_max_128"); return; }
    const auto bytes = static_cast<size_t>(parsed);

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
    reg.registerCommand({"GPIO", "GPIO LIST/MODE/WRITE/READ/RELEASE/PROBE on user pins", gpioDispatch, CMD_MODULE, true});
    reg.registerCommand({"ADC",  "ADC READ <pin>",                                  adcDispatch,  CMD_MODULE, true});
    reg.registerCommand({"I2C",  "I2C [GROVE] SCAN | READ <addr> <n> | WRITE <addr> <hex> | WRREAD <addr> <hex> <n>", i2cDispatch, CMD_MODULE, true});
    reg.registerCommand({"UART", "UART OPEN <tx> <rx> <baud> [8N1] | WRITE <hex> | TEXT <t> | READ [n] [ms] | CLOSE", uartDispatch, CMD_MODULE, true});
    reg.registerCommand({"SPI",  "SPI XFER <sclk> <mosi> <miso> <cs> <mode> <hz> <hex>", spiDispatch, CMD_MODULE, true});
    reg.registerCommand({"SAO",  "SAO EEPROM_READ <off> <count> | EEPROM_WRITE <off> <hex>", saoDispatch, CMD_MODULE, true});
    LOG_I(TAG, "GPIO/ADC/I2C/UART/SPI/SAO serial commands registered");
}

}  // namespace cdc::plugin_manager
