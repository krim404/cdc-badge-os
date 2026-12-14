// Host-test shim: the SNTP calls WifiHandlers.cpp uses.
#pragma once

#include <cstdint>
#include <sys/time.h>

typedef enum { ESP_SNTP_OPMODE_POLL, ESP_SNTP_OPMODE_LISTENONLY } esp_sntp_operatingmode_t;
typedef enum {
    SNTP_SYNC_STATUS_RESET,
    SNTP_SYNC_STATUS_COMPLETED,
    SNTP_SYNC_STATUS_IN_PROGRESS,
} sntp_sync_status_t;

extern "C" {
void sntp_sync_time(struct timeval* tv);
void sntp_set_sync_status(sntp_sync_status_t status);
}
void esp_sntp_setoperatingmode(esp_sntp_operatingmode_t mode);
void esp_sntp_setservername(uint8_t idx, const char* server);
sntp_sync_status_t esp_sntp_get_sync_status();
void esp_sntp_init();
void esp_sntp_stop();
