/**
 * \file esp_partition.h (host stub)
 * \brief The partition calls FactoryReset.cpp uses, implemented by the test's
 *        partition model. Type and subtype values match ESP-IDF.
 */
#pragma once
#include <cstddef>
#include <cstdint>
#include "esp_err.h"

typedef enum { ESP_PARTITION_TYPE_DATA = 0x01 } esp_partition_type_t;
typedef enum {
    ESP_PARTITION_SUBTYPE_DATA_NVS      = 0x02,
    ESP_PARTITION_SUBTYPE_DATA_COREDUMP = 0x03,
    ESP_PARTITION_SUBTYPE_DATA_FAT      = 0x81,
} esp_partition_subtype_t;

typedef struct {
    esp_partition_type_t type;
    esp_partition_subtype_t subtype;
    uint32_t address;
    uint32_t size;
    char label[17];
} esp_partition_t;

const esp_partition_t* esp_partition_find_first(esp_partition_type_t type,
                                                esp_partition_subtype_t subtype,
                                                const char* label);
esp_err_t esp_partition_erase_range(const esp_partition_t* partition, size_t offset, size_t size);
