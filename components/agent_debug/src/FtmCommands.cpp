/**
 * \file FtmCommands.cpp
 * \brief DBG FTM: WiFi FTM responder and initiator for ranging tests.
 *
 * `DBG FTM` reports the responder state and the last session.
 * `DBG FTM RESP <ssid>` starts the responder soft-AP, `DBG FTM RESP OFF`
 * stops it. `DBG FTM RUN <bssid> <channel> [frames]` runs one initiator
 * session and waits for its report; with WiFi off it enables STA mode first.
 */

#include "FtmCommands.h"

#include "Reply.h"
#include "cdc_core/feature_flags.h"
#include "cdc_hal/IWifiController.h"
#include "serial_cmd/SubCommand.h"

#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

#include <cstdio>
#include <cstring>
#include <strings.h>

#if !FEATURE_AGENT_DEBUG
#error "FtmCommands.cpp requires FEATURE_AGENT_DEBUG (env cdc_badge_agent)"
#endif

namespace cdc::agent_debug {

using hal::FtmResult;
using hal::IWifiController;

static const char* kCmd = "FTM";

/** \brief Longest wait for the report of one session. */
static constexpr uint32_t kFtmWaitMs = 5000;
/** \brief Poll period while waiting for the report. */
static constexpr uint32_t kFtmPollMs = 10;
/** \brief Exclusive bound of a 2.4 GHz channel number. */
static constexpr unsigned long kChannelLimit = 15;
/** \brief Exclusive bound of the frame count argument. */
static constexpr unsigned long kFramesLimit = 256;
/** \brief Text length of a MAC as "aa:bb:cc:dd:ee:ff" including the NUL. */
static constexpr size_t kMacTextBytes = 18;
static constexpr size_t kMacBytes = 6;

static const char* statusName(FtmResult::Status status) {
    switch (status) {
        case FtmResult::Status::IDLE:    return "idle";
        case FtmResult::Status::PENDING: return "pending";
        case FtmResult::Status::OK:      return "ok";
        case FtmResult::Status::FAILED:  return "failed";
    }
    return "unknown";
}

static void formatMac(const uint8_t* mac, char (&out)[kMacTextBytes]) {
    snprintf(out, sizeof(out), "%02x:%02x:%02x:%02x:%02x:%02x",
             mac[0], mac[1], mac[2], mac[3], mac[4], mac[5]);
}

/**
 * \brief Parses "aa:bb:cc:dd:ee:ff" at the start of the text.
 * \param rest Receives the text after the MAC and the blanks that follow.
 */
static bool parseMac(const char* text, uint8_t* mac, const char*& rest) {
    unsigned values[kMacBytes];
    int used = 0;
    if (sscanf(text, "%2x:%2x:%2x:%2x:%2x:%2x%n", &values[0], &values[1], &values[2],
               &values[3], &values[4], &values[5], &used) != static_cast<int>(kMacBytes)) {
        return false;
    }
    if (text[used] != '\0' && text[used] != ' ') return false;
    for (size_t i = 0; i < kMacBytes; ++i) mac[i] = static_cast<uint8_t>(values[i]);
    rest = text + used;
    while (*rest == ' ') ++rest;
    return true;
}

static void writeResult(core::JsonWriter& w, const FtmResult& r) {
    w.key("status");
    w.str(statusName(r.status));
    w.key("driver_status");
    w.num(r.driverStatus);
    w.key("dist_cm");
    w.num(r.distCm);
    w.key("rtt_ns");
    w.num(r.rttNs);
    w.key("rssi");
    w.num(r.rssi);
    w.key("frames");
    w.num(r.frames);
}

static void cmdStatus(IWifiController& wifi) {
    Reply r(kCmd);
    r.w().key("responder");
    r.w().boolean(wifi.isFtmResponderActive());
    r.w().key("wifi_mode");
    r.w().num(static_cast<int64_t>(wifi.getMode()));
    writeResult(r.w(), wifi.getFtmResult());
    r.send();
}

static void cmdResponder(IWifiController& wifi, const char* args) {
    if (!*args) {
        sendError(kCmd, "bad_args");
        return;
    }
    if (strcasecmp(args, "OFF") == 0) {
        wifi.stopFtmResponder();
        cmdStatus(wifi);
        return;
    }
    uint8_t bssid[kMacBytes] = {};
    uint8_t channel = 0;
    if (!wifi.startFtmResponder(args, bssid, channel)) {
        sendError(kCmd, wifi.isFtmResponderActive() ? "busy" : "responder_failed");
        return;
    }
    char mac[kMacTextBytes];
    formatMac(bssid, mac);
    Reply r(kCmd);
    r.w().key("responder");
    r.w().boolean(true);
    r.w().key("bssid");
    r.w().str(mac);
    r.w().key("channel");
    r.w().num(channel);
    r.send();
}

static void cmdRun(IWifiController& wifi, const char* args) {
    uint8_t bssid[kMacBytes] = {};
    const char* rest = nullptr;
    unsigned long channel = 0;
    unsigned long frames = 0;
    if (!parseMac(args, bssid, rest) ||
        !serial::parseNumberArg(rest, kChannelLimit, channel, &rest) ||
        (*rest && !serial::parseNumberArg(rest, kFramesLimit, frames))) {
        sendError(kCmd, "bad_args");
        return;
    }
    if (!wifi.isEnabled() && !wifi.enable(hal::WifiMode::STA)) {
        sendError(kCmd, "wifi_failed");
        return;
    }
    const TickType_t start = xTaskGetTickCount();
    if (!wifi.startFtm(bssid, static_cast<uint8_t>(channel), static_cast<uint8_t>(frames))) {
        sendError(kCmd, "start_failed");
        return;
    }
    FtmResult result = wifi.getFtmResult();
    while (result.status == FtmResult::Status::PENDING &&
           xTaskGetTickCount() - start < pdMS_TO_TICKS(kFtmWaitMs)) {
        vTaskDelay(pdMS_TO_TICKS(kFtmPollMs));
        result = wifi.getFtmResult();
    }
    Reply r(kCmd);
    writeResult(r.w(), result);
    r.w().key("ms");
    r.w().num(static_cast<int64_t>(pdTICKS_TO_MS(xTaskGetTickCount() - start)));
    r.send();
}

void cmdDbgFtm(const char* args) {
    IWifiController* wifi = hal::getWifiControllerInstance();
    if (!wifi) {
        sendError(kCmd, "unsupported");
        return;
    }
    const char* sub = nullptr;
    size_t subLen = 0;
    const char* rest = nullptr;
    serial::parseSubCommand(args ? args : "", sub, subLen, rest);
    if (subLen == 0) {
        cmdStatus(*wifi);
    } else if (subLen == 4 && strncasecmp(sub, "RESP", subLen) == 0) {
        cmdResponder(*wifi, rest);
    } else if (subLen == 3 && strncasecmp(sub, "RUN", subLen) == 0) {
        cmdRun(*wifi, rest);
    } else {
        sendError(kCmd, "bad_args");
    }
}

}  // namespace cdc::agent_debug
