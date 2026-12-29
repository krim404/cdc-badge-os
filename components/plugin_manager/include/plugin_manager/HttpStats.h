/**
 * \file HttpStats.h
 * \brief Timing of the plugin HTTP transfers, agent debug builds only.
 *
 * Covers the host_http_* calls and the ticks of the plugins that use them. In
 * the other builds the probes are empty.
 */

#pragma once

#include "cdc_core/feature_flags.h"

#include <cstddef>
#include <cstdint>

namespace cdc::plugin_manager {

/** \brief Stage of a perform. */
enum class HttpPhase : uint8_t {
    Connect,  ///< TCP and TLS handshake and sending the request.
    Headers,  ///< Waiting for and reading the response headers.
    Body,     ///< Reading the response body.
    Count,
};

#if FEATURE_AGENT_DEBUG

/** \brief Totals since the last reset; every duration in microseconds. */
struct HttpStats {
    uint32_t requests;                                      ///< Requests sent.
    uint64_t bodyBytes;                                     ///< Body bytes received from the network.
    int64_t  phaseUs[static_cast<size_t>(HttpPhase::Count)];  ///< Time per phase.
    int64_t  bodyWaitUs;                                    ///< Part of the body phase spent waiting for the socket.
    uint32_t ticks;                                         ///< Plugin ticks with a request or a body read.
    int64_t  pluginUs;                                      ///< Time of these ticks outside the phases.
    int64_t  pluginMaxUs;                                   ///< Longest such time of one tick.
    uint32_t reads;                                         ///< host_http_read_chunk calls.
    uint64_t readBytes;                                     ///< Body bytes handed to plugins.
    uint32_t tickReadsMax;                                  ///< Most reads in one tick.
    uint32_t tickBytesMax;                                  ///< Most body bytes handed out in one tick.
    int64_t  firstUs;                                       ///< Start of the first such tick, 0 without one.
    int64_t  lastUs;                                        ///< End of the last such tick.
};

/** \brief Copy of the totals; callable from any task. */
HttpStats httpStats();
/** \brief Sets the totals to zero. */
void httpStatsReset();

/** \brief Counts one received piece of a response body. */
void httpStatsBody(size_t bytes);
/** \brief Counts one host_http_read_chunk call. */
void httpStatsRead(size_t bytes);

/** \brief Adds its lifetime to a phase. */
class HttpPhaseSpan {
public:
    explicit HttpPhaseSpan(HttpPhase phase);
    ~HttpPhaseSpan();
    HttpPhaseSpan(const HttpPhaseSpan&) = delete;
    HttpPhaseSpan& operator=(const HttpPhaseSpan&) = delete;

private:
    HttpPhase phase_;
    int64_t   startUs_;
};

/** \brief Adds its lifetime, one plugin tick, if the tick used HTTP. */
class HttpTickSpan {
public:
    HttpTickSpan();
    ~HttpTickSpan();
    HttpTickSpan(const HttpTickSpan&) = delete;
    HttpTickSpan& operator=(const HttpTickSpan&) = delete;

private:
    HttpStats before_;
    int64_t   startUs_;
};

#else

inline void httpStatsBody(size_t) {}
inline void httpStatsRead(size_t) {}
struct HttpPhaseSpan {
    explicit HttpPhaseSpan(HttpPhase) {}
    ~HttpPhaseSpan() {}
};
struct HttpTickSpan {
    HttpTickSpan() {}
    ~HttpTickSpan() {}
};

#endif  // FEATURE_AGENT_DEBUG

}  // namespace cdc::plugin_manager
