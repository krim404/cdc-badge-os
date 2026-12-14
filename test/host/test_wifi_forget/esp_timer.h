// Host-test shim: monotonic time in microseconds.
#pragma once

#include <cstdint>

int64_t esp_timer_get_time();
