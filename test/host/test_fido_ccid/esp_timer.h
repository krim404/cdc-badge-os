/**
 * \file esp_timer.h (host stub)
 * \brief Clock the test sets.
 */
#pragma once
#include <atomic>
#include <cstdint>

extern std::atomic<int64_t> g_now_us;
inline int64_t esp_timer_get_time(void) { return g_now_us.load(); }
