// Host-test shim: clock tree query.
#pragma once

#include <cstdint>
#include "esp_err.h"

typedef enum { SOC_MOD_CLK_RTC_SLOW } soc_module_clk_t;
typedef enum { ESP_CLK_TREE_SRC_FREQ_PRECISION_CACHED } esp_clk_tree_src_freq_precision_t;

inline esp_err_t esp_clk_tree_src_get_freq_hz(soc_module_clk_t, esp_clk_tree_src_freq_precision_t,
                                              uint32_t* hz) {
    *hz = 0;
    return ESP_OK;
}
