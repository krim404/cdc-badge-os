/**
 * \file host_api_wifi.cpp
 * \brief WiFi host API - hold-counted acquire/release.
 *
 * Plugins call host_wifi_request() to ask the host to establish a connection,
 * and host_wifi_release() to give it back. Every plugin counts its own holds:
 * it can release only those, and unloading it returns the rest. WifiHandlers
 * tracks outstanding
 * holders (plugin code + PluginManager prerequisites) and the user/system
 * WiFi intent, so concurrent users don't tear down a connection another holder
 * or the user still needs.
 *
 * The prerequisite system also acquires a hold for a plugin that declares
 * `wifi_connected`, so such a plugin gets WiFi up before `plugin_on_enter`
 * without calling host_wifi_request itself. host_wifi_request_radio takes the
 * same kind of hold but only switches the radio on.
 *
 * The FTM responder belongs to the plugin that started it; unloading that
 * plugin stops it before its holds are returned.
 */

#include "PluginCallGuard.h"
#include "cdc_hal/IWifiController.h"
#include "cdc_os_ui/WifiHandlers.h"
#include "plugin_manager/Plugin.h"
#include "plugin_manager/PluginUiState.h"
#include "plugin_manager/host_api.h"

#include <cstring>

extern "C" void plg_log_warn(const char* msg);
extern "C" void* plg_get_active_plugin(void);

namespace {

cdc::hal::IWifiController* wifi() {
    return cdc::hal::getWifiControllerInstance();
}

cdc::plugin_manager::Plugin* caller() {
    return static_cast<cdc::plugin_manager::Plugin*>(plg_get_active_plugin());
}

bool wifiAllowed() {
    auto* p = caller();
    return p && p->manifest().capabilities.wifi;
}

/// Plugin that started the FTM responder, or nullptr.
void* s_responderOwner = nullptr;

/// Highest 2.4 GHz channel number.
constexpr uint8_t WIFI_MAX_CHANNEL = 14;

uint8_t ftmStatusCode(cdc::hal::FtmResult::Status status) {
    using Status = cdc::hal::FtmResult::Status;
    switch (status) {
        case Status::IDLE:    return HOST_FTM_IDLE;
        case Status::PENDING: return HOST_FTM_PENDING;
        case Status::OK:      return HOST_FTM_OK;
        case Status::FAILED:  return HOST_FTM_FAILED;
    }
    return HOST_FTM_FAILED;
}

}  // namespace

extern "C" {

int host_wifi_request(uint32_t timeout_ms)
{
    const cdc::plugin_manager::PluginCallWait wait;
    if (!wifiAllowed()) return HOST_ERR_NO_CAPABILITY;
    const bool mayShowUi = cdc::plugin_manager::PluginUiState::callerMayUseUi();
    if (!cdc::ui::WifiHandlers::instance().acquire(timeout_ms, mayShowUi)) return HOST_ERR_TIMEOUT;
    ++caller()->wifi_holds;
    return HOST_OK;
}

int host_wifi_release(void)
{
    auto* p = caller();
    if (!p || p->wifi_holds == 0) return HOST_ERR_NOT_FOUND;
    --p->wifi_holds;
    cdc::ui::WifiHandlers::instance().release();
    return HOST_OK;
}

/// Stop the FTM responder of a plugin that is being unloaded and return its WiFi holds.
void plg_wifi_on_unload(void* plugin)
{
    if (plugin && plugin == s_responderOwner) {
        s_responderOwner = nullptr;
        if (auto* w = wifi()) w->stopFtmResponder();
    }
    auto* p = static_cast<cdc::plugin_manager::Plugin*>(plugin);
    for (; p->wifi_holds > 0; --p->wifi_holds) cdc::ui::WifiHandlers::instance().release();
}

bool host_wifi_is_connected(void)
{
    return cdc::ui::WifiHandlers::instance().isConnected();
}

int host_wifi_ssid(char* out, size_t out_size)
{
    if (!out || out_size == 0) return HOST_ERR_INVALID_ARG;
    if (!wifiAllowed()) return HOST_ERR_NO_CAPABILITY;
    auto* w = wifi();
    if (!w) return HOST_ERR_NOT_FOUND;
    // The IWifiController contract does not guarantee a non-null SSID, so never
    // hand a NULL source to strncpy.
    const char* ssid = w->getCurrentSsid();
    std::strncpy(out, ssid ? ssid : "", out_size - 1);
    out[out_size - 1] = '\0';
    return HOST_OK;
}

int host_wifi_ip(char* out, size_t out_size)
{
    if (!out || out_size == 0) return HOST_ERR_INVALID_ARG;
    if (!wifiAllowed()) return HOST_ERR_NO_CAPABILITY;
    auto* w = wifi();
    if (!w) return HOST_ERR_NOT_FOUND;
    return w->getIpAddress(out, out_size) ? HOST_OK : HOST_ERR_GENERIC;
}

int8_t host_wifi_rssi(void)
{
    auto* w = wifiAllowed() ? wifi() : nullptr;
    return w ? w->getRssi() : 0;
}

int host_wifi_mac(uint8_t* out)
{
    if (!out) return HOST_ERR_INVALID_ARG;
    if (!wifiAllowed()) return HOST_ERR_NO_CAPABILITY;
    auto* w = wifi();
    if (!w) return HOST_ERR_NOT_FOUND;
    return w->getMacAddress(out) ? HOST_OK : HOST_ERR_GENERIC;
}

int host_wifi_start_scan(void)
{
    if (!wifiAllowed()) return HOST_ERR_NO_CAPABILITY;
    auto* w = wifi();
    if (!w) return HOST_ERR_NOT_FOUND;
    return w->startScan() ? HOST_OK : HOST_ERR_GENERIC;
}

int host_wifi_start_scan_channel(uint8_t channel)
{
    if (!wifiAllowed()) return HOST_ERR_NO_CAPABILITY;
    if (channel > WIFI_MAX_CHANNEL) return HOST_ERR_INVALID_ARG;
    auto* w = wifi();
    if (!w) return HOST_ERR_NOT_FOUND;
    return w->startScan(channel) ? HOST_OK : HOST_ERR_GENERIC;
}

int host_wifi_request_radio(void)
{
    if (!wifiAllowed()) return HOST_ERR_NO_CAPABILITY;
    if (!cdc::ui::WifiHandlers::instance().acquireRadio()) return HOST_ERR_GENERIC;
    ++caller()->wifi_holds;
    return HOST_OK;
}

int host_wifi_ftm_responder_start(const char* ssid, uint8_t* bssid_out, uint8_t* channel_out)
{
    if (!wifiAllowed()) return HOST_ERR_NO_CAPABILITY;
    if (!ssid || !bssid_out || !channel_out) return HOST_ERR_INVALID_ARG;
    auto* w = wifi();
    if (!w) return HOST_ERR_NOT_FOUND;
    if (s_responderOwner || w->isFtmResponderActive()) return HOST_ERR_BUSY;
    if (!w->isEnabled()) return HOST_ERR_GENERIC;
    if (!w->startFtmResponder(ssid, bssid_out, *channel_out)) return HOST_ERR_GENERIC;
    s_responderOwner = caller();
    return HOST_OK;
}

int host_wifi_ftm_responder_stop(void)
{
    if (!wifiAllowed()) return HOST_ERR_NO_CAPABILITY;
    if (!s_responderOwner || s_responderOwner != caller()) return HOST_ERR_NOT_FOUND;
    s_responderOwner = nullptr;
    if (auto* w = wifi()) w->stopFtmResponder();
    return HOST_OK;
}

int host_wifi_ftm_start(const uint8_t* bssid, uint8_t channel, uint8_t frames)
{
    if (!wifiAllowed()) return HOST_ERR_NO_CAPABILITY;
    if (!bssid || channel == 0 || channel > WIFI_MAX_CHANNEL ||
        !cdc::hal::isValidFtmFrameCount(frames)) {
        return HOST_ERR_INVALID_ARG;
    }
    auto* w = wifi();
    if (!w) return HOST_ERR_NOT_FOUND;
    return w->startFtm(bssid, channel, frames) ? HOST_OK : HOST_ERR_GENERIC;
}

int host_wifi_ftm_result(host_ftm_result_t* out)
{
    if (!wifiAllowed()) return HOST_ERR_NO_CAPABILITY;
    if (!out) return HOST_ERR_INVALID_ARG;
    auto* w = wifi();
    if (!w) return HOST_ERR_NOT_FOUND;
    const cdc::hal::FtmResult r = w->getFtmResult();
    *out = {};
    out->status = ftmStatusCode(r.status);
    out->rssi = r.rssi;
    out->frames = r.frames;
    out->dist_cm = r.distCm;
    return HOST_OK;
}

bool host_wifi_scan_done(void)
{
    auto* w = wifi();
    return w ? w->isScanComplete() : false;
}

int host_wifi_scan_results(wifi_scan_result_t* out, size_t* count)
{
    if (!wifiAllowed()) return HOST_ERR_NO_CAPABILITY;
    if (!out || !count) return HOST_ERR_INVALID_ARG;
    auto* w = wifi();
    if (!w) return HOST_ERR_NOT_FOUND;
    constexpr uint8_t MAX_SCAN = cdc::hal::IWifiController::MAX_SCAN_RESULTS;
    uint8_t cap = (*count > MAX_SCAN) ? MAX_SCAN : static_cast<uint8_t>(*count);
    cdc::hal::WifiScanResult tmp[MAX_SCAN];
    uint8_t n = w->getScanResults(tmp, cap);
    for (uint8_t i = 0; i < n; ++i) {
        std::memcpy(out[i].ssid, tmp[i].ssid, sizeof(out[i].ssid));
        std::memcpy(out[i].bssid, tmp[i].bssid, sizeof(out[i].bssid));
        out[i].rssi = tmp[i].rssi;
        out[i].channel = tmp[i].channel;
        out[i].auth_mode = static_cast<uint8_t>(tmp[i].security);
    }
    *count = n;
    return HOST_OK;
}

}  // extern "C"
