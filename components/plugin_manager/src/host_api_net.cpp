/**
 * \file host_api_net.cpp
 * \brief Inbound TCP listener for plugins (the server side the client socket API
 *        lacks). A plugin picks the port; the firmware binds/listens and accepts
 *        connections from the plugin tick task, handing each accepted socket to
 *        the plugin, which drives it through the existing host_socket_read/write/
 *        close (the fd is adopted into the shared socket-slot pool).
 *
 * No dedicated task: the listen socket is non-blocking and plg_net_pump()
 * (plugin tick task) accepts pending connections, enqueues them and fires the
 * plugin's action; the handler then calls host_net_accept(). The host functions
 * and the pump run under the plugin call lock. The listen socket is
 * transparently re-opened after an accept error (covering a WiFi/socket drop
 * across light sleep). One listener for all plugins. WiFi must be up
 * (host_wifi_request) for clients to reach the badge; binding does not need it.
 * The listen socket and every queued connection hold one descriptor of the
 * plugin NetBudget; a queued connection not accepted within ACCEPT_WAIT_MS is
 * closed.
 */

#include "plugin_manager/NetBudget.h"
#include "plugin_manager/host_api.h"
#include "plugin_manager/Plugin.h"
#include "plugin_manager/PluginManager.h"
#include "cdc_log.h"

#include "esp_timer.h"
#include "lwip/sockets.h"

#include <cerrno>
#include <cstring>
#include <fcntl.h>
#include <unistd.h>

namespace pm = cdc::plugin_manager;
using pm::NetBudget;

extern "C" void* plg_get_active_plugin(void);
extern "C" int   plg_socket_adopt(int fd, void* owner);

namespace {

const char* TAG = "NET";

constexpr uint8_t ACCEPT_RING = 4;
constexpr int     LISTEN_BACKLOG = 4;
constexpr int64_t US_PER_MS = 1000;
constexpr int64_t ACCEPT_WAIT_MS = 5000;   // a queued connection waits this long for host_net_accept

struct {
    void*    plugin = nullptr;
    bool     active = false;
    uint16_t port = 0;
    uint32_t action_id = 0;
    int      listen_fd = -1;
    int      ring[ACCEPT_RING];
    int64_t  ring_since_ms[ACCEPT_RING];   // when each queued connection was accepted
    uint8_t  head = 0, tail = 0;  // head=produced, tail=consumed
} net_state;

int64_t now_ms() { return esp_timer_get_time() / US_PER_MS; }

// Close a descriptor the plugins hold and return it to the budget.
void close_counted(int fd) {
    ::close(fd);
    NetBudget::give();
}

bool net_allowed() {
    auto* p = static_cast<pm::Plugin*>(plg_get_active_plugin());
    return p && p->manifest().capabilities.net_listen;
}

// Open a non-blocking listen socket on the port (INADDR_ANY). Returns the fd,
// or HOST_ERR_NO_MEMORY (no descriptor left), HOST_ERR_BUSY (port in use) or
// HOST_ERR_GENERIC.
int open_listen(uint16_t port) {
    if (!NetBudget::take()) return HOST_ERR_NO_MEMORY;
    int fd = ::socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    if (fd < 0) {
        NetBudget::give();
        return HOST_ERR_NO_MEMORY;
    }
    int one = 1;
    ::setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));

    struct sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_ANY);
    addr.sin_port = htons(port);
    if (::bind(fd, reinterpret_cast<struct sockaddr*>(&addr), sizeof(addr)) != 0) {
        const int rc = errno == EADDRINUSE ? HOST_ERR_BUSY : HOST_ERR_GENERIC;
        close_counted(fd);
        return rc;
    }
    const int flags = ::fcntl(fd, F_GETFL, 0);
    if (::listen(fd, LISTEN_BACKLOG) != 0 || flags < 0 ||
        ::fcntl(fd, F_SETFL, flags | O_NONBLOCK) != 0) {
        close_counted(fd);
        return HOST_ERR_GENERIC;
    }
    return fd;
}

// Drop the oldest queued connection.
void ring_drop() {
    close_counted(net_state.ring[net_state.tail]);
    net_state.tail = static_cast<uint8_t>((net_state.tail + 1) % ACCEPT_RING);
}

void close_listener() {
    if (net_state.listen_fd >= 0) { close_counted(net_state.listen_fd); net_state.listen_fd = -1; }
    while (net_state.tail != net_state.head) ring_drop();
}

}  // namespace

extern "C" {

int host_net_listen(uint16_t port, uint32_t action_id) {
    if (!net_allowed()) return HOST_ERR_NO_CAPABILITY;
    if (port == 0) return HOST_ERR_INVALID_ARG;
    void* plugin = plg_get_active_plugin();
    if (net_state.active) {
        if (net_state.plugin == plugin && net_state.port == port) {
            net_state.action_id = action_id;  // idempotent re-listen
            return HOST_OK;
        }
        return HOST_ERR_BUSY;  // one listener at a time (v1)
    }
    const int fd = open_listen(port);
    if (fd < 0) {
        LOG_W(TAG, "listen on port %u failed (%d)", static_cast<unsigned>(port), fd);
        return fd;
    }
    net_state = {};
    net_state.plugin = plugin;
    net_state.port = port;
    net_state.action_id = action_id;
    net_state.listen_fd = fd;
    net_state.active = true;
    LOG_I(TAG, "listening on port %u", static_cast<unsigned>(port));
    return HOST_OK;
}

int host_net_accept(void) {
    if (!net_allowed()) return HOST_ERR_NO_CAPABILITY;
    void* plugin = plg_get_active_plugin();
    if (!net_state.active || net_state.plugin != plugin) return HOST_ERR_NOT_FOUND;
    if (net_state.tail == net_state.head) return HOST_ERR_NOT_FOUND;
    int fd = net_state.ring[net_state.tail];
    net_state.tail = static_cast<uint8_t>((net_state.tail + 1) % ACCEPT_RING);
    int handle = plg_socket_adopt(fd, plugin);
    if (handle < 0) close_counted(fd);
    return handle;
}

int host_net_close(uint16_t port) {
    if (!net_allowed()) return HOST_ERR_NO_CAPABILITY;
    if (!net_state.active || net_state.plugin != plg_get_active_plugin() ||
        (port != 0 && net_state.port != port)) {
        return HOST_ERR_NOT_FOUND;
    }
    close_listener();
    net_state = {};
    net_state.listen_fd = -1;
    return HOST_OK;
}

// Plugin tick task: (re)open the listen socket, close queued connections that
// waited too long, drain pending connections into the ring, and fire the
// owner's action while connections wait.
void plg_net_pump(void) {
    if (!net_state.active) return;
    if (net_state.listen_fd < 0) {
        const int fd = open_listen(net_state.port);
        if (fd < 0) return;  // retried on the next tick
        net_state.listen_fd = fd;
        LOG_I(TAG, "listening on port %u", static_cast<unsigned>(net_state.port));
    }
    const int64_t now = now_ms();
    while (net_state.tail != net_state.head &&
           now - net_state.ring_since_ms[net_state.tail] > ACCEPT_WAIT_MS) {
        ring_drop();
    }
    for (;;) {
        int c = ::accept(net_state.listen_fd, nullptr, nullptr);
        if (c < 0) {
            if (errno == EAGAIN || errno == EWOULDBLOCK) break;  // nothing pending
            // Real error (e.g. socket dropped across sleep): reopen next tick.
            close_counted(net_state.listen_fd);
            net_state.listen_fd = -1;
            return;
        }
        uint8_t next = static_cast<uint8_t>((net_state.head + 1) % ACCEPT_RING);
        if (next == net_state.tail || !NetBudget::take()) {   // ring full or no descriptor left
            ::close(c);
            break;
        }
        net_state.ring[net_state.head] = c;
        net_state.ring_since_ms[net_state.head] = now;
        net_state.head = next;
    }
    if (net_state.tail != net_state.head && net_state.action_id && net_state.plugin) {
        pm::PluginManager::instance().dispatchActionTo(
            static_cast<pm::Plugin*>(net_state.plugin), net_state.action_id, 0, 0);
    }
}

void plg_net_on_unload(void* plugin) {
    if (net_state.active && net_state.plugin == plugin) {
        close_listener();
        net_state = {};
        net_state.listen_fd = -1;
    }
}

}  // extern "C"
