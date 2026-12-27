/**
 * \file HttpDeadline.h
 * \brief Total time limit of an esp_http_client exchange.
 */
#pragma once

#include "esp_http_client.h"
#include "esp_timer.h"

#include <algorithm>
#include <cstdint>
#include <mutex>

namespace cdc::plugin_manager {

/**
 * \brief Ends the blocking calls of one HTTP client at a deadline.
 *
 * esp_http_client applies its timeout to every single read, and one call loops
 * over reads for as long as bytes arrive. At the deadline a timer cuts that
 * timeout to EXPIRED_TIMEOUT_MS, which HttpDeadline.cpp answers with a timeout
 * before any further read, also while data keeps arriving. An instance is reused
 * and never destroyed while armed.
 */
class HttpDeadline {
public:
    /// I/O timeout of a client past its deadline. A read with it means
    /// "expired" to every caller, the browser's FetchDeadline included.
    static constexpr int EXPIRED_TIMEOUT_MS = 1;

    HttpDeadline() = default;
    HttpDeadline(const HttpDeadline&) = delete;
    HttpDeadline& operator=(const HttpDeadline&) = delete;

    /**
     * \brief Starts the limit for \p client; disarm() before the client is freed.
     * \param deadlineUs esp_timer time of the deadline.
     * \return false if no timer is available.
     */
    bool arm(esp_http_client_handle_t client, int64_t deadlineUs)
    {
        disarm();
        if (!timer_) {
            esp_timer_create_args_t args{};
            args.callback = &onTimer;
            args.arg = this;
            args.name = "http_deadline";
            if (esp_timer_create(&args, &timer_) != ESP_OK) return false;
        }
        {
            std::lock_guard<std::mutex> lock(mutex_);
            client_ = client;
            deadlineUs_ = deadlineUs;
        }
        const int64_t left = std::max<int64_t>(deadlineUs - esp_timer_get_time(), 0);
        if (esp_timer_start_once(timer_, static_cast<uint64_t>(left)) == ESP_OK) return true;
        disarm();
        return false;
    }

    /// \brief Ends the limit; the client is not touched any more on return.
    void disarm()
    {
        {
            std::lock_guard<std::mutex> lock(mutex_);
            client_ = nullptr;
        }
        if (timer_) (void)esp_timer_stop(timer_);
    }

private:
    static void onTimer(void* arg)
    {
        auto* self = static_cast<HttpDeadline*>(arg);
        std::lock_guard<std::mutex> lock(self->mutex_);
        if (self->client_ && esp_timer_get_time() >= self->deadlineUs_) {
            esp_http_client_set_timeout_ms(self->client_, EXPIRED_TIMEOUT_MS);
        }
    }

    std::mutex mutex_;
    esp_timer_handle_t timer_ = nullptr;
    esp_http_client_handle_t client_ = nullptr;
    int64_t deadlineUs_ = 0;
};

}  // namespace cdc::plugin_manager
