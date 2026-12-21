/**
 * \file host_api_spi.cpp
 * \brief Plugin SPI host API: one SPI master bus with one device on pins the
 *        manifest grants.
 *
 * The plugin bus is SPI3_HOST, routed through the GPIO matrix; the display and
 * the TROPIC01 use SPI2_HOST on pins plugins can never claim. One plugin owns
 * the bus at a time, and its pins are taken through the GPIO pin lock. The
 * driver copies buffers outside DMA-capable memory (plugin linear memory) into
 * temporary DMA buffers per transfer. Host calls and the unload hook run under
 * the plugin call lock.
 */

#include "plugin_manager/host_api.h"
#include "plugin_manager/Plugin.h"
#include "cdc_hal/ISpiBus.h"
#include "cdc_log.h"

#include "driver/spi_master.h"

#include <array>

namespace pm = cdc::plugin_manager;

extern "C" void* plg_get_active_plugin(void);
extern "C" int   plg_gpio_acquire(uint8_t pin);
extern "C" void  plg_gpio_release(uint8_t pin);

namespace {

constexpr const char*       TAG          = "plg_spi";
constexpr spi_host_device_t HOST         = SPI3_HOST;
constexpr uint8_t           SPI_MODE_MAX = 3;
constexpr size_t            BITS_PER_BYTE = 8;
constexpr int               QUEUE_DEPTH  = 1;

enum PinRole : size_t { SCLK, MOSI, MISO, CS, ROLE_COUNT };
using Pins = std::array<uint8_t, ROLE_COUNT>;

struct SpiState {
    void*               owner  = nullptr;
    spi_device_handle_t device = nullptr;
    Pins                pins{ HOST_PIN_NONE, HOST_PIN_NONE, HOST_PIN_NONE, HOST_PIN_NONE };
};
SpiState s_spi;

bool manifest_allows()
{
    auto* p = static_cast<pm::Plugin*>(plg_get_active_plugin());
    return p && p->manifest().capabilities.spi;
}

bool caller_owns()
{
    return s_spi.owner && s_spi.owner == plg_get_active_plugin();
}

int to_io(uint8_t pin)
{
    return pin == HOST_PIN_NONE ? -1 : pin;
}

void release_pins(const Pins& pins)
{
    for (uint8_t pin : pins) if (pin != HOST_PIN_NONE) plg_gpio_release(pin);
}

// Claims every used pin for the caller. On failure nothing stays claimed.
int acquire_pins(const Pins& pins)
{
    for (size_t i = 0; i < pins.size(); ++i) {
        if (pins[i] == HOST_PIN_NONE) continue;
        const int rc = plg_gpio_acquire(pins[i]);
        if (rc != HOST_OK) {
            for (size_t j = 0; j < i; ++j) if (pins[j] != HOST_PIN_NONE) plg_gpio_release(pins[j]);
            return rc;
        }
    }
    return HOST_OK;
}

// True when no used pin appears twice.
bool pins_distinct(const Pins& pins)
{
    for (size_t i = 0; i < pins.size(); ++i) {
        if (pins[i] == HOST_PIN_NONE) continue;
        for (size_t j = i + 1; j < pins.size(); ++j) if (pins[i] == pins[j]) return false;
    }
    return true;
}

void close_spi()
{
    if (!s_spi.owner) return;
    if (s_spi.device) {
        spi_bus_remove_device(s_spi.device);
        spi_bus_free(HOST);
    }
    release_pins(s_spi.pins);
    s_spi = SpiState{};
}

// Initialises the bus and adds the device. On failure nothing stays
// initialised, so a non-null `device` always means the caller owns the bus.
int open_bus(const Pins& pins, uint8_t mode, uint32_t freq_hz, spi_device_handle_t& device)
{
    spi_bus_config_t bus{};
    bus.sclk_io_num     = to_io(pins[SCLK]);
    bus.mosi_io_num     = to_io(pins[MOSI]);
    bus.miso_io_num     = to_io(pins[MISO]);
    bus.quadwp_io_num   = -1;
    bus.quadhd_io_num   = -1;
    bus.max_transfer_sz = HOST_SPI_TRANSFER_MAX;
    esp_err_t err = spi_bus_initialize(HOST, &bus, SPI_DMA_CH_AUTO);
    if (err != ESP_OK) {
        LOG_W(TAG, "bus init failed: %s", esp_err_to_name(err));
        return err == ESP_ERR_INVALID_STATE ? HOST_ERR_BUSY : HOST_ERR_GENERIC;
    }

    spi_device_interface_config_t dev{};
    dev.mode           = mode;
    dev.clock_speed_hz = static_cast<int>(freq_hz);
    dev.spics_io_num   = to_io(pins[CS]);
    dev.queue_size     = QUEUE_DEPTH;
    err = spi_bus_add_device(HOST, &dev, &device);
    if (err != ESP_OK) {
        LOG_W(TAG, "device add failed: %s", esp_err_to_name(err));
        device = nullptr;
        spi_bus_free(HOST);
        return HOST_ERR_GENERIC;
    }
    return HOST_OK;
}

// One full-duplex transfer of `len` bytes; a null buffer skips its phase.
int transfer(spi_device_handle_t device, const uint8_t* tx, uint8_t* rx, size_t len)
{
    spi_transaction_t t{};
    t.length    = len * BITS_PER_BYTE;
    t.rxlength  = rx ? len * BITS_PER_BYTE : 0;
    t.tx_buffer = tx;
    t.rx_buffer = rx;
    const esp_err_t err = spi_device_transmit(device, &t);
    if (err == ESP_OK) return HOST_OK;
    if (err == ESP_ERR_NO_MEM) return HOST_ERR_NO_MEMORY;
    LOG_W(TAG, "transfer failed: %s", esp_err_to_name(err));
    return HOST_ERR_GENERIC;
}

// Settings check shared by the plugin and the shell open.
bool valid_settings(const Pins& pins, uint8_t mode, uint32_t freq_hz)
{
    return pins[SCLK] != HOST_PIN_NONE &&
           (pins[MOSI] != HOST_PIN_NONE || pins[MISO] != HOST_PIN_NONE) &&
           pins_distinct(pins) && mode <= SPI_MODE_MAX &&
           freq_hz >= HOST_SPI_FREQ_MIN && freq_hz <= HOST_SPI_FREQ_MAX;
}

}  // namespace

extern "C" {

int host_spi_open(uint8_t sclk_pin, uint8_t mosi_pin, uint8_t miso_pin, uint8_t cs_pin,
                  uint8_t mode, uint32_t freq_hz)
{
    if (!manifest_allows()) return HOST_ERR_NO_CAPABILITY;
    if (s_spi.owner && !caller_owns()) return HOST_ERR_BUSY;
    // The display and secure element bus is never a plugin bus.
    if (HOST == cdc::hal::getSharedSpiHost()) return HOST_ERR_NOT_SUPPORTED;

    const Pins pins{ sclk_pin, mosi_pin, miso_pin, cs_pin };
    if (!valid_settings(pins, mode, freq_hz)) return HOST_ERR_INVALID_ARG;

    close_spi();
    int rc = acquire_pins(pins);
    if (rc != HOST_OK) return rc;
    s_spi.owner = plg_get_active_plugin();
    s_spi.pins  = pins;

    rc = open_bus(pins, mode, freq_hz, s_spi.device);
    if (rc != HOST_OK) close_spi();
    return rc;
}

int host_spi_transfer(const uint8_t* tx, size_t tx_len, uint8_t* rx, size_t rx_len)
{
    if (!manifest_allows()) return HOST_ERR_NO_CAPABILITY;
    if (!caller_owns()) return HOST_ERR_NOT_FOUND;
    if ((!tx && tx_len) || (!rx && rx_len)) return HOST_ERR_INVALID_ARG;
    if (tx_len && rx_len && tx_len != rx_len) return HOST_ERR_INVALID_ARG;
    const size_t len = tx_len ? tx_len : rx_len;
    if (len == 0 || len > HOST_SPI_TRANSFER_MAX) return HOST_ERR_INVALID_ARG;
    if (tx_len && s_spi.pins[MOSI] == HOST_PIN_NONE) return HOST_ERR_INVALID_ARG;
    if (rx_len && s_spi.pins[MISO] == HOST_PIN_NONE) return HOST_ERR_INVALID_ARG;

    return transfer(s_spi.device, tx_len ? tx : nullptr, rx_len ? rx : nullptr, len);
}

int host_spi_close(void)
{
    if (!manifest_allows()) return HOST_ERR_NO_CAPABILITY;
    if (!caller_owns()) return HOST_ERR_NOT_FOUND;
    close_spi();
    return HOST_OK;
}

/// Serial shell: open the plugin bus on `pins` (HOST_PIN_NONE for an unused
/// line), run one transfer of `len` bytes and free the bus again. The caller
/// checks the pins against the pin policy. HOST_ERR_BUSY while a plugin owns
/// the bus.
int plg_spi_shell_transfer(uint8_t sclk, uint8_t mosi, uint8_t miso, uint8_t cs, uint8_t mode,
                           uint32_t freq_hz, const uint8_t* tx, uint8_t* rx, size_t len)
{
    if (s_spi.owner) return HOST_ERR_BUSY;
    const Pins pins{ sclk, mosi, miso, cs };
    if (!valid_settings(pins, mode, freq_hz)) return HOST_ERR_INVALID_ARG;
    if (len == 0 || len > HOST_SPI_TRANSFER_MAX) return HOST_ERR_INVALID_ARG;
    if (HOST == cdc::hal::getSharedSpiHost()) return HOST_ERR_NOT_SUPPORTED;

    spi_device_handle_t device = nullptr;
    int rc = open_bus(pins, mode, freq_hz, device);
    if (rc != HOST_OK) return rc;
    rc = transfer(device, mosi != HOST_PIN_NONE ? tx : nullptr,
                  miso != HOST_PIN_NONE ? rx : nullptr, len);
    spi_bus_remove_device(device);
    spi_bus_free(HOST);
    return rc;
}

/// Close the SPI bus of a plugin that is being unloaded.
void plg_spi_on_unload(void* plugin)
{
    if (s_spi.owner == plugin) close_spi();
}

}  // extern "C"
