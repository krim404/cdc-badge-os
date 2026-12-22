/**
 * \file
 * \brief Logging and console I/O implementation with optional hook transports.
 */
#include "cdc_log.h"
#include <stdlib.h>
#include <string.h>
#include <atomic>
#include "sdkconfig.h"
#if CONFIG_ESP_CONSOLE_UART
#include <fcntl.h>
#include <unistd.h>
#endif
#include "esp_timer.h"
#include "esp_attr.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/semphr.h"

#if CONFIG_TINYUSB_CDC_ENABLED
#include "tusb.h"
#include "usb_badge/usb_cdc.h"
#endif

/** \brief Longest formatted log line without its newline. */
static constexpr size_t LOG_LINE_MAX = 300;
/** \brief Bytes of a hex dump written per log line. */
static constexpr size_t LOG_HEX_ROW_BYTES = 32;
/** \brief Bytes of a hex dump between two spaces. */
static constexpr size_t LOG_HEX_GROUP_BYTES = 4;

static log_level_t s_log_level = CDC_LOG_LEVEL_DEBUG;
static bool s_initialized = false;

/** \brief Optional console output hook for an additional transport (for example BLE), called from any logging task. */
static std::atomic<console_output_hook_t> s_output_hook{nullptr};
#if FEATURE_AGENT_DEBUG
static bool s_uart_output = true;
#endif
/** \brief Input transports in polling order. */
static constexpr uint8_t kInputRoutes[] = {CONSOLE_ROUTE_USB, CONSOLE_ROUTE_HOOK, CONSOLE_ROUTE_UART};
static constexpr size_t kInputRouteCount = sizeof(kInputRoutes);
static size_t s_next_input = 0;  ///< Index into kInputRoutes polled first.
static uint8_t s_last_input_route = CONSOLE_ROUTE_USB;
static uint8_t s_output_route = CONSOLE_ROUTE_ALL;
static console_input_available_hook_t s_input_avail_hook = nullptr;
static std::atomic<log_authgate_hook_t> s_authgate_hook{nullptr};
/** \brief Transports that receive no log line. */
static std::atomic<uint8_t> s_muted_routes{0};
static console_input_getchar_hook_t s_input_getchar_hook = nullptr;

static const char* level_str[] = {
    "",      // NONE
    "E",     // ERROR
    "W",     // WARN
    "I",     // INFO
    "D",     // DEBUG
    "V"      // VERBOSE
};

/** \brief PSRAM-backed error/warn ring log storage (no heap allocation). */
EXT_RAM_BSS_ATTR static error_log_entry_t s_error_log[ERROR_LOG_MAX_ENTRIES];
static size_t s_error_log_head = 0;  // Next write position
static size_t s_error_log_count = 0; // Number of entries

/**
 * \brief Adds warning/error entry to PSRAM-backed ring log.
 * \param level Log level.
 * \param message Formatted message text.
 */
static void error_log_add(log_level_t level, const char* message) {
    if (level != CDC_LOG_LEVEL_ERROR && level != CDC_LOG_LEVEL_WARN) return;
    if (!message) return;

    // Write to current position (overwrites oldest if full)
    error_log_entry_t* entry = &s_error_log[s_error_log_head];
    entry->timestamp_ms = (uint32_t)(esp_timer_get_time() / 1000);
    entry->level = level;
    strncpy(entry->message, message, ERROR_LOG_LINE_LEN - 1);
    entry->message[ERROR_LOG_LINE_LEN - 1] = '\0';

    // Advance head (ring buffer)
    s_error_log_head = (s_error_log_head + 1) % ERROR_LOG_MAX_ENTRIES;
    if (s_error_log_count < ERROR_LOG_MAX_ENTRIES) {
        s_error_log_count++;
    }
}

/**
 * \brief Copies stored error-log entries in chronological order.
 * \param entries Output entry buffer.
 * \param max_entries Maximum writable entries.
 * \return Number of copied entries.
 */
size_t error_log_get_entries(error_log_entry_t* entries, size_t max_entries) {
    if (!entries || max_entries == 0) return 0;

    size_t count = 0;
    // Calculate start position (oldest entry)
    size_t start = (s_error_log_head + ERROR_LOG_MAX_ENTRIES - s_error_log_count) % ERROR_LOG_MAX_ENTRIES;

    for (size_t i = 0; i < s_error_log_count && count < max_entries; i++) {
        size_t idx = (start + i) % ERROR_LOG_MAX_ENTRIES;
        entries[count++] = s_error_log[idx];
    }
    return count;
}

/**
 * \brief Returns number of buffered error-log entries.
 * \return Entry count.
 */
size_t error_log_get_count(void) {
    return s_error_log_count;
}

/**
 * \brief Clears error-log ring buffer state.
 */
void error_log_clear(void) {
    s_error_log_head = 0;
    s_error_log_count = 0;
}

/**
 * \brief Dumps buffered error-log entries to console.
 */
void error_log_dump(void) {
    if (s_error_log_count == 0) {
        console_printf("Error log: (empty)\r\n");
        return;
    }

    console_printf("Error log (%zu entries):\r\n", s_error_log_count);

    size_t start = (s_error_log_head + ERROR_LOG_MAX_ENTRIES - s_error_log_count) % ERROR_LOG_MAX_ENTRIES;
    for (size_t i = 0; i < s_error_log_count; i++) {
        size_t idx = (start + i) % ERROR_LOG_MAX_ENTRIES;
        error_log_entry_t* e = &s_error_log[idx];

        uint32_t secs = e->timestamp_ms / 1000;
        uint32_t mins = secs / 60;
        uint32_t hours = mins / 60;
        console_printf("[%02lu:%02lu:%02lu][%s] %s\r\n",
                       hours % 24, mins % 60, secs % 60,
                       e->level == CDC_LOG_LEVEL_ERROR ? "E" : "W",
                       e->message);
    }
}

/** \brief Logging API implementation. */

/**
 * \brief Initializes logging subsystem and console backend.
 */
void log_init(void) {
    console_init();
}

/**
 * \brief Sets runtime log verbosity threshold.
 * \param level New log level.
 */
void log_set_level(log_level_t level) {
    s_log_level = level;
}

/**
 * \brief Returns current log verbosity threshold.
 * \return Active log level.
 */
log_level_t log_get_level(void) {
    return s_log_level;
}

static void console_write(const char* data, size_t len, uint8_t route);

/**
 * \brief Replaces ASCII control characters so a message cannot move the
 *        cursor or start a terminal escape sequence.
 * \param text Null-terminated text, changed in place.
 */
static void replace_control_chars(char* text) {
    for (char* p = text; *p; ++p) {
        const unsigned char c = static_cast<unsigned char>(*p);
        if (c < 0x20 || c == 0x7F) *p = '?';
    }
}

/**
 * \brief Writes formatted tagged log line with optional suppression.
 *
 * ERROR and WARN reach every console route. INFO, DEBUG and VERBOSE reach
 * UART0 and the routes the auth-gate hook reports, and only UART0 while no
 * hook is installed. Muted routes (log_set_muted_routes()) receive no line.
 * \param level Log level.
 * \param tag Log tag.
 * \param fmt Printf-style format string.
 */
void log_write(log_level_t level, const char* tag, const char* fmt, ...) {
    // Always capture ERROR/WARN to error log
    bool capture = (level == CDC_LOG_LEVEL_ERROR || level == CDC_LOG_LEVEL_WARN);

    // Format message
    char buf[256];
    va_list args;
    va_start(args, fmt);
    vsnprintf(buf, sizeof(buf), fmt, args);
    va_end(args);
    replace_control_chars(buf);

    // Format with prefix, one byte left for the newline
    char line[LOG_LINE_MAX + 1];
    snprintf(line, LOG_LINE_MAX, "[%s][%s] %s",
             level_str[level], tag ? tag : "???", buf);

    // Capture to error log (before suppression check)
    if (capture) {
        error_log_add(level, line);
    }

    if (level > s_log_level) return;

    uint8_t route = s_output_route;
    if (level > CDC_LOG_LEVEL_WARN) {
        const log_authgate_hook_t gate = s_authgate_hook.load();
        const uint8_t open = gate ? gate() : 0;
        route &= open | CONSOLE_ROUTE_UART;
    }
    route &= static_cast<uint8_t>(~s_muted_routes.load());

    size_t len = strlen(line);
    line[len++] = '\n';
    console_write(line, len, route);
}

/**
 * \brief Writes untagged raw formatted text to console.
 * \param fmt Printf-style format string.
 */
void log_raw(const char* fmt, ...) {
    char buf[256];
    va_list args;
    va_start(args, fmt);
    vsnprintf(buf, sizeof(buf), fmt, args);
    va_end(args);
    console_print(buf);
}

/**
 * \brief Logs binary buffer as grouped hexadecimal bytes.
 * \param tag Log tag.
 * \param label Data label.
 * \param data Input byte buffer.
 * \param len Buffer length.
 */
void log_hex(const char* tag, const char* label, const uint8_t* data, size_t len) {
    log_write(CDC_LOG_LEVEL_DEBUG, tag ? tag : "HEX", "%s (%zu bytes):", label ? label : "data", len);

    // Two hex digits per byte, a space between groups.
    char row[LOG_HEX_ROW_BYTES * 2 + LOG_HEX_ROW_BYTES / LOG_HEX_GROUP_BYTES + 1];
    for (size_t offset = 0; offset < len; offset += LOG_HEX_ROW_BYTES) {
        size_t pos = 0;
        for (size_t i = offset; i < len && i < offset + LOG_HEX_ROW_BYTES; i++) {
            if (i > offset && (i - offset) % LOG_HEX_GROUP_BYTES == 0) row[pos++] = ' ';
            snprintf(&row[pos], sizeof(row) - pos, "%02X", data[i]);
            pos += 2;
        }
        row[pos] = '\0';
        log_write(CDC_LOG_LEVEL_DEBUG, tag ? tag : "HEX", "  %s", row);
    }
}

/**
 * \brief Initializes console I/O transport state.
 */
void console_init(void) {
    if (s_initialized) return;

#if CONFIG_ESP_CONSOLE_UART
    // Set stdin to non-blocking for UART fallback
    int flags = fcntl(STDIN_FILENO, F_GETFL, 0);
    if (flags >= 0) {
        fcntl(STDIN_FILENO, F_SETFL, flags | O_NONBLOCK);
    }
#endif

    s_initialized = true;
}

/**
 * \brief Returns whether any console input source has pending data.
 * \return `true` if input is available.
 */
bool console_available(void) {
    if (!s_initialized) return false;

#if CONFIG_TINYUSB_CDC_ENABLED
    if (tud_cdc_connected() && tud_cdc_available() > 0) {
        return true;
    }
#endif

    // Check input hook (e.g., BLE)
    if (s_input_avail_hook && s_input_avail_hook()) {
        return true;
    }

    return false;
}

/**
 * \brief Reads one character from one console input transport.
 * \param route CONSOLE_ROUTE_* bit of the transport.
 * \return Character value or `-1` when that transport has no data.
 */
static int read_input(uint8_t route) {
    switch (route) {
#if CONFIG_TINYUSB_CDC_ENABLED
        case CONSOLE_ROUTE_USB:
            return (tud_cdc_connected() && tud_cdc_available()) ? static_cast<int>(tud_cdc_read_char()) : -1;
#endif
        case CONSOLE_ROUTE_HOOK:
            return s_input_getchar_hook ? s_input_getchar_hook() : -1;
#if CONFIG_ESP_CONSOLE_UART
        case CONSOLE_ROUTE_UART: {
            const int c = getchar();
            return c != EOF ? c : -1;
        }
#endif
        default:
            return -1;
    }
}

/**
 * \brief Reads one character from the console input transports in turn, so
 *        a transport that sends without pause never starves the others.
 * \return Character value or `-1` when no data is available.
 */
int console_getchar(void) {
    if (!s_initialized) return -1;

    for (size_t i = 0; i < kInputRouteCount; i++) {
        const size_t index = (s_next_input + i) % kInputRouteCount;
        const int c = read_input(kInputRoutes[index]);
        if (c >= 0) {
            s_last_input_route = kInputRoutes[index];
            s_next_input = (index + 1) % kInputRouteCount;
            return c;
        }
    }
    return -1;
}

uint8_t console_input_route(void) {
    return s_last_input_route;
}

#if FEATURE_AGENT_DEBUG
void console_set_uart_output(bool enabled) {
    s_uart_output = enabled;
}
#endif

void log_set_muted_routes(uint8_t mask) {
    s_muted_routes.store(mask);
}

void console_set_output_route(uint8_t mask) {
    s_output_route = mask;
}

#if CONFIG_TINYUSB_CDC_ENABLED
/** \brief Set while the USB host leaves console output unread. */
static std::atomic<bool> s_usb_stalled{false};

/**
 * \brief Writes bytes to USB CDC, if connected.
 *
 * usb_cdc_write() drops the rest once the host has taken no byte for a short
 * timeout. After such a drop the host counts as stalled: while the TX buffer
 * stays full, further output is dropped without waiting, so a terminal that
 * keeps the port open without reading loses output but never slows the
 * calling task down. The first free byte in the TX buffer ends the stall.
 * \param data Bytes to write.
 * \param len Number of bytes.
 */
static void usb_console_write(const char* data, size_t len) {
    if (s_usb_stalled.load() && tud_cdc_write_available() == 0) return;
    const size_t written = usb_cdc_write(reinterpret_cast<const uint8_t*>(data), len);
    s_usb_stalled.store(written < len && tud_cdc_connected());
}
#endif

/**
 * \brief Returns the recursive mutex that keeps console output of one task in
 *        one piece.
 */
static SemaphoreHandle_t console_mutex() {
    static StaticSemaphore_t storage;
    static const SemaphoreHandle_t mutex = xSemaphoreCreateRecursiveMutexStatic(&storage);
    return mutex;
}

bool console_lock(void) {
    if (xPortInIsrContext()) return false;
#if CONFIG_TINYUSB_CDC_ENABLED
    const TickType_t wait = usb_cdc_in_device_task() ? 0 : portMAX_DELAY;
#else
    const TickType_t wait = portMAX_DELAY;
#endif
    return xSemaphoreTakeRecursive(console_mutex(), wait) == pdTRUE;
}

void console_unlock(void) {
    xSemaphoreGiveRecursive(console_mutex());
}

/**
 * \brief Writes bytes to the selected console outputs as one piece.
 * \param data Bytes to write, NUL bytes included.
 * \param len Number of bytes.
 * \param route Bitmask of CONSOLE_ROUTE_* transports.
 */
static void console_write(const char* data, size_t len, uint8_t route) {
    const bool locked = console_lock();
#if CONFIG_ESP_CONSOLE_UART
#if FEATURE_AGENT_DEBUG
    if (!s_uart_output) route &= ~CONSOLE_ROUTE_UART;
#endif
    if (route & CONSOLE_ROUTE_UART) {
        fwrite(data, 1, len, stdout);
        fflush(stdout);
    }
#endif

#if CONFIG_TINYUSB_CDC_ENABLED
    if (s_initialized && (route & CONSOLE_ROUTE_USB)) {
        usb_console_write(data, len);
    }
#endif

    // Also send to output hook (e.g., BLE)
    const console_output_hook_t hook = s_output_hook.load();
    if (hook && (route & CONSOLE_ROUTE_HOOK)) {
        hook(data, len);
    }
    if (locked) console_unlock();
}

#if FEATURE_AGENT_DEBUG
void console_write_route(const char* data, size_t len, uint8_t route) {
    console_write(data, len, route);
}
#endif

/**
 * \brief Writes string to the active console route.
 * \param str Null-terminated string.
 */
void console_print(const char* str) {
    if (!str) return;
    console_write(str, strlen(str), s_output_route);
}

/**
 * \brief Formatted write helper for console output.
 * \param fmt Printf-style format string.
 */
void console_printf(const char* fmt, ...) {
    if (!fmt) return;

    char buf[256];
    va_list args;
    va_start(args, fmt);
    va_list args_copy;
    va_copy(args_copy, args);
    int len = vsnprintf(buf, sizeof(buf), fmt, args);
    va_end(args);
    if (len > 0 && static_cast<size_t>(len) >= sizeof(buf)) {
        char* heap = static_cast<char*>(malloc(static_cast<size_t>(len) + 1));
        if (heap) {
            vsnprintf(heap, static_cast<size_t>(len) + 1, fmt, args_copy);
            console_print(heap);
            free(heap);
            va_end(args_copy);
            return;
        }
    }
    va_end(args_copy);
    console_print(buf);
}

/**
 * \brief Writes single character to the active console route.
 * \param c Character to output, NUL included.
 */
void console_putchar(char c) {
    console_write(&c, 1, s_output_route);
}

/**
 * \brief Flushes buffered console output transports.
 */
void console_flush(void) {
#if CONFIG_TINYUSB_CDC_ENABLED
    if (s_initialized && tud_cdc_connected()) {
        tud_cdc_write_flush();
    }
#endif
    fflush(stdout);
}

/** \brief Console hook registration API. */
/**
 * \brief Registers optional additional output transport hook.
 * \param hook Output callback.
 */
void console_register_output_hook(console_output_hook_t hook) {
    s_output_hook = hook;
}

/**
 * \brief Registers optional additional input transport hooks.
 * \param avail_hook Input-available callback.
 * \param getchar_hook Character-read callback.
 */
void console_register_input_hook(console_input_available_hook_t avail_hook,
                                  console_input_getchar_hook_t getchar_hook) {
    s_input_avail_hook = avail_hook;
    s_input_getchar_hook = getchar_hook;
}

/**
 * \brief Installs the auth-gate hook that selects the console routes for
 *        INFO/DEBUG/VERBOSE output.
 * \param hook Callback returning the CONSOLE_ROUTE_* transports with an open
 *             session. NULL drops those levels on every route.
 */
void log_register_authgate_hook(log_authgate_hook_t hook) {
    s_authgate_hook = hook;
}
