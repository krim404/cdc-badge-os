/**
 * \file esp_heap_caps.h (host stub)
 * \brief Declarations of the heap calls cdc_core/Raii.h names; the test
 *        implements them with malloc().
 */
#pragma once
#include <cstddef>
#include <cstdint>

#define MALLOC_CAP_8BIT   (1 << 2)
#define MALLOC_CAP_SPIRAM (1 << 10)

void* heap_caps_malloc(size_t size, uint32_t caps);
void heap_caps_free(void* ptr);
