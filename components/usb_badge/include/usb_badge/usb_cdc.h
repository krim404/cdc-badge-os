/**
 * USB CDC Serial Interface
 *
 * Provides serial console via TinyUSB CDC.
 */

#pragma once

#include <stdint.h>
#include <stddef.h>
#include <stdbool.h>

#ifdef __cplusplus
extern "C" {
#endif

/**
 * Initialize USB subsystem with CDC serial
 * Behavior depends on CONFIG_USB_EARLY_DEBUG:
 * - If enabled: Starts USB immediately (for debug logs during boot)
 * - If disabled: Only prepares USB, call usb_cdc_start() after modules loaded
 * @return true if successful
 */
bool usb_cdc_init(void);

/**
 * Start USB stack (only needed when CONFIG_USB_EARLY_DEBUG is disabled)
 * Call this after all modules have registered their USB interfaces.
 * @return true if successful
 */
bool usb_cdc_start(void);

/**
 * Force a USB re-enumeration (disconnect then reconnect the bus pull-up).
 * Use to make the host re-attach after the device was unresponsive, e.g. when
 * USB is plugged in while the badge is in light sleep. No-op if USB is not
 * running.
 */
void usb_cdc_reenumerate(void);

/**
 * Check if USB CDC is ready for I/O
 * @return true if connected and ready
 */
bool usb_cdc_ready(void);

/**
 * Check whether a USB host has enumerated the badge
 * @return true while a host has configured the badge and the bus is not
 *         suspended; false on a pure power supply
 */
bool usb_host_enumerated(void);

/**
 * Number of times a host configured the badge since boot. Counted on the
 * TinyUSB device task before any report of the new configuration reaches an
 * interface callback, so a callback that reads it tags its data with the
 * configuration the data arrived in.
 * @return Configuration count, wraps at 2^32
 */
uint32_t usb_cdc_mount_generation(void);

/**
 * Set the function called each time a serial session ends: the host closes the
 * port (DTR goes from set to clear), suspends the bus (also a pulled cable) or
 * configures the badge anew. It runs on the TinyUSB device task before any byte
 * of the next program or host arrives, and must not block.
 * @param hook Function, or NULL for none
 */
void usb_cdc_set_session_end_hook(void (*hook)(void));

/**
 * Check whether the caller runs on the TinyUSB device task
 * @return true on the task that runs the TinyUSB class callbacks
 */
bool usb_cdc_in_device_task(void);

/**
 * Write data to USB CDC
 * Writes nothing while no terminal has the port open. A reading host receives
 * any length completely; once the host has taken no byte for 20 ms, the rest
 * is dropped.
 * @param data Data to write
 * @param len Data length
 * @return Number of bytes written, less than len when the rest was dropped
 */
size_t usb_cdc_write(const uint8_t* data, size_t len);

/**
 * Write string to USB CDC, bounded as usb_cdc_write()
 * @param str Null-terminated string
 * @return Number of bytes written
 */
size_t usb_cdc_print(const char* str);

/**
 * Read data from USB CDC (non-blocking)
 * @param data Buffer for received data
 * @param len Maximum bytes to read
 * @return Number of bytes read (0 if no data)
 */
size_t usb_cdc_read(uint8_t* data, size_t len);

/**
 * Get single character from USB CDC (non-blocking)
 * @return Character or -1 if no data
 */
int usb_cdc_getchar(void);

/**
 * Check if data is available to read
 * @return Number of bytes available
 */
size_t usb_cdc_available(void);

/**
 * Flush TX buffer (blocking)
 */
void usb_cdc_flush(void);

#ifdef __cplusplus
}
#endif
