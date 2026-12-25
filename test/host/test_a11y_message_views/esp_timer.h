/**
 * \file esp_timer.h (host stub)
 */
#pragma once
#include <cstdint>

inline int64_t s_fakeTimeUs = 0;
inline int64_t esp_timer_get_time(void) { return s_fakeTimeUs; }
