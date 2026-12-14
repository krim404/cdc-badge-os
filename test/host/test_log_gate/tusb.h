/**
 * \file tusb.h (host stub of the TinyUSB CDC device calls used by cdc_log)
 *
 * The test sets s_fakeCdcConnected and s_fakeCdcWriteAvailable.
 */
#pragma once
#include <cstdint>

inline bool s_fakeCdcConnected = false;
inline uint32_t s_fakeCdcWriteAvailable = 0;

inline bool tud_cdc_connected(void) { return s_fakeCdcConnected; }
inline uint32_t tud_cdc_available(void) { return 0; }
inline int32_t tud_cdc_read_char(void) { return -1; }
inline uint32_t tud_cdc_write_available(void) { return s_fakeCdcWriteAvailable; }
inline uint32_t tud_cdc_write_flush(void) { return 0; }
