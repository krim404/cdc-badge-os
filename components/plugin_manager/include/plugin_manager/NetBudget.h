/**
 * \file NetBudget.h
 * \brief One budget for the lwIP descriptors all plugins hold together.
 *
 * Each plugin HTTP client, client socket, the listen socket and each accepted
 * connection waiting for host_net_accept takes one descriptor. The budget
 * leaves NET_FIRMWARE_RESERVE entries of the lwIP socket and TCP connection
 * tables to the firmware's own connections (firmware check, browser).
 */

#pragma once

#include "sdkconfig.h"

#include <algorithm>
#include <atomic>

namespace cdc::plugin_manager {

/// lwIP descriptors kept free for the firmware's own connections.
inline constexpr int NET_FIRMWARE_RESERVE = 2;

/// lwIP descriptors all plugins together may hold.
inline constexpr int NET_PLUGIN_BUDGET =
    std::min(CONFIG_LWIP_MAX_SOCKETS, CONFIG_LWIP_MAX_ACTIVE_TCP) - NET_FIRMWARE_RESERVE;

static_assert(NET_PLUGIN_BUDGET > 0, "lwIP tables leave no descriptor for plugins");

class NetBudget {
public:
    /// Take one descriptor; false when the plugins hold the whole budget.
    [[nodiscard]] static bool take() noexcept
    {
        int n = used().load(std::memory_order_relaxed);
        do {
            if (n >= NET_PLUGIN_BUDGET) return false;
        } while (!used().compare_exchange_weak(n, n + 1, std::memory_order_relaxed));
        return true;
    }

    /// Return one descriptor taken with take().
    static void give() noexcept { used().fetch_sub(1, std::memory_order_relaxed); }

private:
    static std::atomic<int>& used() noexcept
    {
        static std::atomic<int> n{0};
        return n;
    }
};

}  // namespace cdc::plugin_manager
