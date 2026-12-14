/**
 * \file cdc_log.h (host stub)
 * \brief Logging macros that evaluate their arguments and print nothing.
 */
#pragma once

inline void cdc_log_discard(const char*, const char*, ...) {}

#define LOG_E(tag, ...) cdc_log_discard(tag, __VA_ARGS__)
#define LOG_W(tag, ...) cdc_log_discard(tag, __VA_ARGS__)
#define LOG_I(tag, ...) cdc_log_discard(tag, __VA_ARGS__)
#define LOG_D(tag, ...) cdc_log_discard(tag, __VA_ARGS__)
