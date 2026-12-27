/**
 * \file HttpDeadline.cpp
 * \brief Read hook that ends an expired HTTP exchange.
 *
 * esp_http_client_fetch_headers() reads until the headers are complete and
 * ignores parser errors, so endless header data keeps it running. The linker
 * routes its esp_transport_read() calls here (--wrap, see CMakeLists.txt).
 */

#include "HttpDeadline.h"

#include "esp_transport.h"

extern "C" {

int __real_esp_transport_read(esp_transport_handle_t t, char* buffer, int len, int timeout_ms);

int __wrap_esp_transport_read(esp_transport_handle_t t, char* buffer, int len, int timeout_ms)
{
    if (timeout_ms == cdc::plugin_manager::HttpDeadline::EXPIRED_TIMEOUT_MS) {
        return ERR_TCP_TRANSPORT_CONNECTION_TIMEOUT;
    }
    return __real_esp_transport_read(t, buffer, len, timeout_ms);
}

}  // extern "C"
