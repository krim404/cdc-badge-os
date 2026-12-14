// Host-test shim: a clock the test advances by hand.
#pragma once

#include <cstdint>

inline int64_t g_nowUs = 0;

inline int64_t esp_timer_get_time(void) { return g_nowUs; }
