/**
 * \file esp_random.h (host stub)
 */
#pragma once
#include <cstddef>
#include <cstdint>

uint32_t esp_random(void);
void esp_fill_random(void* out, size_t len);
