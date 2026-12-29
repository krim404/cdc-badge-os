/**
 * \file esp_partition.h (host stub)
 * \brief The partition lookup KeyStore.cpp uses.
 */
#pragma once

typedef enum { ESP_PARTITION_TYPE_DATA = 0x01 } esp_partition_type_t;
typedef enum { ESP_PARTITION_SUBTYPE_DATA_NVS = 0x02 } esp_partition_subtype_t;
typedef struct { char label[17]; } esp_partition_t;

const esp_partition_t* esp_partition_find_first(esp_partition_type_t type, esp_partition_subtype_t subtype,
                                                const char* label);
