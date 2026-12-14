/**
 * \file driver/gpio.h (host stub)
 * \brief The GPIO API BQ25895Power.cpp uses; every call succeeds.
 */
#pragma once
#include "esp_err.h"
#include <cstdint>

typedef int gpio_num_t;

#define GPIO_NUM_0  0
#define GPIO_NUM_39 39

typedef enum { GPIO_MODE_INPUT } gpio_mode_t;
typedef enum { GPIO_PULLUP_DISABLE, GPIO_PULLUP_ENABLE } gpio_pullup_t;
typedef enum { GPIO_PULLDOWN_DISABLE, GPIO_PULLDOWN_ENABLE } gpio_pulldown_t;
typedef enum { GPIO_INTR_DISABLE, GPIO_INTR_NEGEDGE } gpio_int_type_t;
typedef void (*gpio_isr_t)(void* arg);

typedef struct {
    uint64_t pin_bit_mask;
    gpio_mode_t mode;
    gpio_pullup_t pull_up_en;
    gpio_pulldown_t pull_down_en;
    gpio_int_type_t intr_type;
} gpio_config_t;

inline esp_err_t gpio_config(const gpio_config_t*) { return ESP_OK; }
inline esp_err_t gpio_install_isr_service(int) { return ESP_OK; }
inline esp_err_t gpio_isr_handler_add(gpio_num_t, gpio_isr_t, void*) { return ESP_OK; }
inline int gpio_get_level(gpio_num_t) { return 1; }
inline esp_err_t gpio_intr_disable(gpio_num_t) { return ESP_OK; }
inline esp_err_t gpio_intr_enable(gpio_num_t) { return ESP_OK; }
inline esp_err_t gpio_set_intr_type(gpio_num_t, gpio_int_type_t) { return ESP_OK; }
