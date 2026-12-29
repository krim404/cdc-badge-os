/**
 * \file HttpStats.cpp
 * \brief Timing of the plugin HTTP transfers, agent debug builds only.
 *
 * The linker routes esp_transport_poll_read() and mbedtls_net_recv() here
 * (--wrap, see CMakeLists.txt), so the wait for the socket is told apart from
 * the TLS processing.
 */

#include "plugin_manager/HttpStats.h"

#if !FEATURE_AGENT_DEBUG
#error "HttpStats.cpp requires FEATURE_AGENT_DEBUG (env cdc_badge_agent)"
#endif

#include "esp_timer.h"
#include "esp_transport.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

#include <algorithm>
#include <atomic>

namespace cdc::plugin_manager {

namespace {

portMUX_TYPE s_lock = portMUX_INITIALIZER_UNLOCKED;
HttpStats s_stats{};

/// Task inside a body phase; only its socket waits count.
std::atomic<TaskHandle_t> s_bodyTask{nullptr};

template <typename F>
void update(F&& change)
{
    portENTER_CRITICAL(&s_lock);
    change(s_stats);
    portEXIT_CRITICAL(&s_lock);
}

int64_t phaseTotal(const HttpStats& s)
{
    int64_t total = 0;
    for (int64_t us : s.phaseUs) total += us;
    return total;
}

/// Adds its lifetime to the socket wait of the body phase.
class WaitSpan {
public:
    WaitSpan() : counted_(s_bodyTask.load() == xTaskGetCurrentTaskHandle()), startUs_(esp_timer_get_time()) {}
    ~WaitSpan()
    {
        if (!counted_) return;
        const int64_t us = esp_timer_get_time() - startUs_;
        update([us](HttpStats& s) { s.bodyWaitUs += us; });
    }
    WaitSpan(const WaitSpan&) = delete;
    WaitSpan& operator=(const WaitSpan&) = delete;

private:
    bool    counted_;
    int64_t startUs_;
};

}  // namespace

HttpStats httpStats()
{
    HttpStats copy;
    update([&copy](HttpStats& s) { copy = s; });
    return copy;
}

void httpStatsReset()
{
    update([](HttpStats& s) { s = HttpStats{}; });
}

void httpStatsBody(size_t bytes)
{
    update([bytes](HttpStats& s) { s.bodyBytes += bytes; });
}

void httpStatsRead(size_t bytes)
{
    update([bytes](HttpStats& s) {
        ++s.reads;
        s.readBytes += bytes;
    });
}

HttpPhaseSpan::HttpPhaseSpan(HttpPhase phase) : phase_(phase), startUs_(esp_timer_get_time())
{
    if (phase == HttpPhase::Body) s_bodyTask = xTaskGetCurrentTaskHandle();
}

HttpPhaseSpan::~HttpPhaseSpan()
{
    if (phase_ == HttpPhase::Body) s_bodyTask = nullptr;
    const int64_t us = esp_timer_get_time() - startUs_;
    update([this, us](HttpStats& s) {
        s.phaseUs[static_cast<size_t>(phase_)] += us;
        if (phase_ == HttpPhase::Connect) ++s.requests;
    });
}

HttpTickSpan::HttpTickSpan() : before_(httpStats()), startUs_(esp_timer_get_time()) {}

HttpTickSpan::~HttpTickSpan()
{
    const int64_t end = esp_timer_get_time();
    update([this, end](HttpStats& s) {
        // Totals below the ones at the start of the tick: they were reset during it.
        if (s.requests < before_.requests || s.reads < before_.reads) return;
        const uint32_t reads = s.reads - before_.reads;
        if (reads == 0 && s.requests == before_.requests) return;
        const int64_t plugin = end - startUs_ - (phaseTotal(s) - phaseTotal(before_));
        ++s.ticks;
        s.pluginUs += plugin;
        s.pluginMaxUs = std::max(s.pluginMaxUs, plugin);
        s.tickReadsMax = std::max(s.tickReadsMax, reads);
        s.tickBytesMax = std::max(s.tickBytesMax, static_cast<uint32_t>(s.readBytes - before_.readBytes));
        if (s.firstUs == 0) s.firstUs = startUs_;
        s.lastUs = end;
    });
}

}  // namespace cdc::plugin_manager

extern "C" {

int __real_esp_transport_poll_read(esp_transport_handle_t t, int timeout_ms);
int __real_mbedtls_net_recv(void* ctx, unsigned char* buf, size_t len);

int __wrap_esp_transport_poll_read(esp_transport_handle_t t, int timeout_ms)
{
    cdc::plugin_manager::WaitSpan span;
    return __real_esp_transport_poll_read(t, timeout_ms);
}

int __wrap_mbedtls_net_recv(void* ctx, unsigned char* buf, size_t len)
{
    cdc::plugin_manager::WaitSpan span;
    return __real_mbedtls_net_recv(ctx, buf, len);
}

}  // extern "C"
