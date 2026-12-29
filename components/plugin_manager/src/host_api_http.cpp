/**
 * \file host_api_http.cpp
 * \brief HTTP client wrapper over esp_http_client.
 *
 * Holds up to 4 simultaneous in-flight requests in a fixed slot table so the
 * WAMR-WASM side can identify them by integer handle. host_http_perform sends
 * the request with esp_http_client_open/write, reads the response headers with
 * esp_http_client_fetch_headers and buffers the whole body in PSRAM;
 * host_http_read_chunk then hands it out sequentially from that buffer, so
 * reads are chunked but not streamed. The status of a response is taken only
 * from headers read by the current perform. A body longer than
 * MAX_HTTP_BODY_BYTES fails the perform with HOST_ERR_NO_MEMORY, a body the
 * connection ends before its announced end fails it with HOST_ERR_GENERIC (or
 * HOST_ERR_TIMEOUT); the bytes read so far stay readable. The read cursor is
 * one-way (a body cannot be re-read); Content-Type is not exposed.
 * The plugin timeout, capped at NET_MAX_TIMEOUT_MS, bounds each network
 * operation and is shortened to the time left until HTTP_REQUEST_DEADLINE_US
 * after the perform started; a perform that reaches that deadline returns
 * HOST_ERR_TIMEOUT.
 * Redirects (301, 302, 303, 307, 308) are followed only to the origin of the
 * request, at most HTTP_MAX_REDIRECTS times; any other redirect ends the
 * perform with its status, and host_http_location returns its target.
 * Connections are kept alive in a small pool and reused for the same plugin
 * and origin while the responses allow it; an idempotent request that fails
 * before its response on a reused connection is sent once more on a new one; a slot borrows a pooled connection (returned to the pool on
 * close) or, when the pool is full, owns a transient client freed on close.
 * Request headers belong to the slot: they are removed from a pooled client
 * when the slot closes, and a client whose Host or User-Agent header the
 * plugin replaced is closed instead of pooled. A perform that fails closes
 * its client. Every client holds one descriptor of the plugin NetBudget; a
 * pooled client idle for HTTP_POOL_IDLE_US is closed by plg_http_pump.
 */

#include "HttpDeadline.h"
#include "PluginCallGuard.h"
#include "plugin_manager/HttpStats.h"
#include "plugin_manager/NetBudget.h"
#include "plugin_manager/NetTimeout.h"
#include "plugin_manager/Plugin.h"
#include "plugin_manager/Raii.h"
#include "plugin_manager/SlotTable.h"
#include "plugin_manager/host_api.h"
#include "cdc_log.h"
#include "esp_http_client.h"
#include "cdc_hal/TlsTrust.h"
#include "esp_err.h"
#include "esp_timer.h"

#include <algorithm>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <string>
#include <strings.h>
#include <type_traits>
#include <vector>

extern "C" void* plg_get_active_plugin(void);

namespace {

using cdc::plugin_manager::HttpPhase;
using cdc::plugin_manager::HttpPhaseSpan;
using cdc::plugin_manager::NetBudget;

// Frees a client and returns its NetBudget descriptor.
struct EspHttpClientDeleter {
    void operator()(esp_http_client_handle_t h) const noexcept
    {
        if (!h) return;
        esp_http_client_cleanup(h);
        NetBudget::give();
    }
};

using EspHttpClient = std::unique_ptr<
    std::remove_pointer_t<esp_http_client_handle_t>, EspHttpClientDeleter>;
using HttpBody      = cdc::plugin_manager::CStdUniquePtr<char>;

struct HttpSlot {
    bool          used        = false;
    void*         owner       = nullptr;  // plugin that opened the request
    // The client used for this request: either borrowed from the connection pool
    // (`pool_idx >= 0`) or, when the pool is full, a transient client owned by
    // `owned` (`pool_idx < 0`).
    esp_http_client_handle_t client = nullptr;
    int           pool_idx    = -1;
    EspHttpClient owned;
    std::string   origin;                  // "scheme://host[:port]" of the request URL
    // Request body copied out of plugin memory: WAMR may move linear memory on
    // memory.grow, so the client must never keep a pointer into it.
    cdc::plugin_manager::PsramUniquePtr<uint8_t> post_body;
    size_t        post_len    = 0;
    std::vector<std::string> header_names;  // set via host_http_set_header
    HttpBody      body;
    size_t        body_len    = 0;
    size_t        body_cap    = 0;
    size_t        body_cursor = 0;
    int           status      = 0;  // 0 until the current perform read response headers
    size_t        content_length = 0;
    std::string   location;          // Location header of the last response
    bool          conn_close  = false;  // last response carried "Connection: close"
    bool          framed      = false;  // last response carried Content-Length or chunked coding
    bool          warm        = false;  // client keeps the connection of an earlier response
    esp_http_client_method_t method = HTTP_METHOD_GET;
    int           timeout_ms  = 0;  // per-operation timeout, already clamped
    int64_t       deadline_us = 0;  // esp_timer time at which perform gives up
};

constexpr size_t MAX_HTTP_SLOTS = 4;
constexpr size_t MAX_HTTP_HEADERS = 16;  // distinct request header names per slot
constexpr size_t MAX_HTTP_BODY_BYTES = 1 * 1024 * 1024;  // request and response body, each
constexpr size_t HTTP_BODY_INITIAL_CAP = 4096;
constexpr int    HTTP_READ_CHUNK = 4096;  // bytes per esp_http_client_read call
constexpr int    HTTP_MAX_REDIRECTS = 10;
constexpr int64_t US_PER_MS = 1000;
constexpr int64_t HTTP_REQUEST_DEADLINE_US = 60 * 1000 * US_PER_MS;
cdc::plugin_manager::SlotTable<HttpSlot, MAX_HTTP_SLOTS> s_slots{};

// Keep-alive connection pool: clients are kept open across requests and reused
// per plugin and origin, so only the first request to a host pays the TCP+TLS
// handshake. Plugin host calls are serialised by the PluginManager call mutex,
// so the `s_active_slot` redirect below is safe (no concurrent perform), but
// several slots may be open at once (different origins), hence a pool rather
// than one shared client.
struct PoolConn {
    EspHttpClient client;
    std::string   origin;          // "scheme://host[:port]" this client is bound to
    void*         owner = nullptr;  // plugin whose requests may reuse this client
    bool          in_use = false;  // currently checked out by an open request
    bool          warm = false;    // keeps the connection of an earlier response
    int64_t       idle_since_us = 0;  // esp_timer time the last request returned it
};

constexpr int64_t HTTP_POOL_IDLE_US = 10 * 1000 * US_PER_MS;

constexpr size_t MAX_HTTP_CONNS = MAX_HTTP_SLOTS;
PoolConn  s_pool[MAX_HTTP_CONNS];
cdc::plugin_manager::HttpDeadline s_deadline;  // limit of the current perform
HttpSlot* s_active_slot = nullptr;  // slot whose perform the event handler serves

// Origin key ("scheme://host[:port]") used to match a pooled connection to a URL.
std::string originKey(const char* url)
{
    std::string u(url ? url : "");
    size_t scheme = u.find("://");
    if (scheme == std::string::npos) return u;
    size_t path = u.find('/', scheme + 3);
    return path == std::string::npos ? u : u.substr(0, path);
}

// RFC 9110 token character (header field names).
bool isTokenChar(unsigned char c)
{
    if (c >= '0' && c <= '9') return true;
    if ((c | 0x20) >= 'a' && (c | 0x20) <= 'z') return true;
    return c != '\0' && std::strchr("!#$%&'*+-.^_`|~", c) != nullptr;
}

bool isValidHeaderName(const char* name)
{
    if (!*name) return false;
    for (const char* p = name; *p; ++p) {
        if (!isTokenChar(static_cast<unsigned char>(*p))) return false;
    }
    return true;
}

// Header field values carry no control characters except horizontal tab.
bool isValidHeaderValue(const char* value)
{
    for (const char* p = value; *p; ++p) {
        const unsigned char c = static_cast<unsigned char>(*p);
        if ((c < 0x20 && c != '\t') || c == 0x7F) return false;
    }
    return true;
}

// Headers esp_http_client sets on a new client; a pooled client loses them when
// the plugin's replacement is removed.
bool isClientManagedHeader(const std::string& name)
{
    return strcasecmp(name.c_str(), "Host") == 0 || strcasecmp(name.c_str(), "User-Agent") == 0;
}

bool deadlinePassed(const HttpSlot& slot)
{
    return esp_timer_get_time() >= slot.deadline_us;
}

// Bound the I/O timeout of the next network operation by the time left until
// the deadline.
void applyTimeout(HttpSlot& slot)
{
    int64_t left_ms = (slot.deadline_us - esp_timer_get_time()) / US_PER_MS;
    esp_http_client_set_timeout_ms(
        slot.client,
        static_cast<int>(std::clamp<int64_t>(left_ms, cdc::plugin_manager::HttpDeadline::EXPIRED_TIMEOUT_MS, slot.timeout_ms)));
}

// Every event of a perform passes here: response headers the host acts on are
// recorded, and the I/O timeout is bounded by the deadline.
esp_err_t http_event_handler(esp_http_client_event_t* evt)
{
    // The client is reused across requests, so the target is the slot
    // currently performing, not a fixed init-time user_data pointer.
    HttpSlot* slot = s_active_slot;
    // esp_http_client_close dispatches DISCONNECTED; it needs no action.
    if (!slot || evt->event_id == HTTP_EVENT_DISCONNECTED) return ESP_OK;
    if (evt->event_id == HTTP_EVENT_ON_HEADER && evt->header_key && evt->header_value) {
        if (strcasecmp(evt->header_key, "Location") == 0) {
            slot->location = evt->header_value;
        } else if (strcasecmp(evt->header_key, "Connection") == 0 &&
                   strcasecmp(evt->header_value, "close") == 0) {
            slot->conn_close = true;
        } else if (strcasecmp(evt->header_key, "Content-Length") == 0 ||
                   (strcasecmp(evt->header_key, "Transfer-Encoding") == 0 &&
                    strcasecmp(evt->header_value, "chunked") == 0)) {
            slot->framed = true;
        }
    }
    applyTimeout(*slot);
    return ESP_OK;
}

// Handles are valid only for the plugin that opened them.
HttpSlot* slotFor(int handle)
{
    HttpSlot* s = s_slots.lookup(handle);
    return (s && s->owner == plg_get_active_plugin()) ? s : nullptr;
}

bool httpAllowed()
{
    auto* p = static_cast<cdc::plugin_manager::Plugin*>(plg_get_active_plugin());
    return p && p->manifest().capabilities.http;
}

// Release a slot: return a borrowed pool connection to the pool (a transient
// client is freed by the slot reset) and clear the slot. Shared by
// host_http_close and the plugin-unload sweep.
void closeSlot(HttpSlot& slot)
{
    if (slot.pool_idx >= 0 && static_cast<size_t>(slot.pool_idx) < MAX_HTTP_CONNS) {
        PoolConn& conn = s_pool[slot.pool_idx];
        if (std::any_of(slot.header_names.begin(), slot.header_names.end(), isClientManagedHeader)) {
            conn = PoolConn{};
        } else {
            // The pooled client outlives the slot: drop the headers it set.
            for (const std::string& name : slot.header_names) {
                esp_http_client_delete_header(slot.client, name.c_str());
            }
            conn.in_use = false;
            conn.warm = slot.warm;
            conn.idle_since_us = esp_timer_get_time();
        }
    }
    slot = HttpSlot{};
}

// Close one idle pooled connection; false if every pooled connection is in use.
bool evictIdlePoolConn()
{
    for (PoolConn& c : s_pool) {
        if (c.client && !c.in_use) {
            c = PoolConn{};
            return true;
        }
    }
    return false;
}

// Discard the slot's client, pooled or transient, so the next request to this
// origin starts from a fresh connection.
void dropClient(HttpSlot& slot)
{
    if (slot.pool_idx >= 0 && static_cast<size_t>(slot.pool_idx) < MAX_HTTP_CONNS) {
        s_pool[slot.pool_idx] = PoolConn{};
    } else {
        slot.owned.reset();
    }
    slot.client   = nullptr;
    slot.pool_idx = -1;
}

bool mapMethod(uint8_t m, esp_http_client_method_t& out)
{
    switch (m) {
        case HTTP_GET:    out = HTTP_METHOD_GET;    return true;
        case HTTP_POST:   out = HTTP_METHOD_POST;   return true;
        case HTTP_PUT:    out = HTTP_METHOD_PUT;    return true;
        case HTTP_DELETE: out = HTTP_METHOD_DELETE; return true;
        default:          return false;
    }
}

esp_http_client_handle_t makeClient(esp_http_client_method_t method, const char* url, int timeout_ms)
{
    esp_http_client_config_t cfg{};
    cfg.url            = url;
    cfg.method         = method;
    cfg.timeout_ms     = timeout_ms;
    cfg.event_handler  = http_event_handler;
    cfg.disable_auto_redirect = true;
    cfg.crt_bundle_attach     = cdc::hal::attachTlsTrust;
    cfg.keep_alive_enable     = true;
    cfg.buffer_size           = 4096;
    cfg.buffer_size_tx        = 1024;
    esp_http_client_handle_t h = esp_http_client_init(&cfg);
    if (!h) LOG_E("HTTP", "esp_http_client_init failed");
    return h;
}

// Error code of a failed network operation.
int ioFailure(const HttpSlot& slot)
{
    return deadlinePassed(slot) ? HOST_ERR_TIMEOUT : HOST_ERR_GENERIC;
}

// Send the request and read the response headers.
int sendRequest(HttpSlot& slot)
{
    if (deadlinePassed(slot)) return HOST_ERR_TIMEOUT;
    applyTimeout(slot);
    const int len = static_cast<int>(slot.post_len);
    {
        const HttpPhaseSpan span(HttpPhase::Connect);
        if (esp_http_client_open(slot.client, len) != ESP_OK) return ioFailure(slot);
        if (len > 0 &&
            esp_http_client_write(slot.client, reinterpret_cast<const char*>(slot.post_body.get()), len) != len) {
            return ioFailure(slot);
        }
    }
    const HttpPhaseSpan span(HttpPhase::Headers);
    applyTimeout(slot);
    int64_t length = esp_http_client_fetch_headers(slot.client);
    if (length == -ESP_ERR_HTTP_EAGAIN) return HOST_ERR_TIMEOUT;
    if (length < 0) return ioFailure(slot);
    slot.status         = esp_http_client_get_status_code(slot.client);
    slot.content_length = static_cast<size_t>(std::min<uint64_t>(static_cast<uint64_t>(length), SIZE_MAX));
    return HOST_OK;
}

// Make room for the next read; false when the body cap is reached or the
// buffer cannot grow.
bool reserveBody(HttpSlot& slot, size_t want)
{
    const size_t needed = slot.body_len + want;
    if (needed <= slot.body_cap) return true;
    size_t new_cap = slot.body_cap ? slot.body_cap : HTTP_BODY_INITIAL_CAP;
    while (new_cap < needed) new_cap *= 2;
    new_cap = std::min(new_cap, MAX_HTTP_BODY_BYTES);
    char* raw = slot.body.release();
    char* grown = static_cast<char*>(std::realloc(raw, new_cap));
    if (!grown) {
        slot.body.reset(raw);
        return false;
    }
    slot.body.reset(grown);
    slot.body_cap = new_cap;
    return true;
}

// Read the whole response body into the slot buffer.
int readBody(HttpSlot& slot)
{
    const HttpPhaseSpan span(HttpPhase::Body);
    for (;;) {
        if (deadlinePassed(slot)) return HOST_ERR_TIMEOUT;
        const size_t room = std::min(MAX_HTTP_BODY_BYTES - slot.body_len,
                                     static_cast<size_t>(HTTP_READ_CHUNK));
        if (room && !reserveBody(slot, room)) return HOST_ERR_NO_MEMORY;
        char probe = 0;  // one byte past the cap tells a full body from a longer one
        char* dst = room ? slot.body.get() + slot.body_len : &probe;
        applyTimeout(slot);
        int n = esp_http_client_read(slot.client, dst, room ? static_cast<int>(room) : 1);
        if (n > 0) {
            if (!room) return HOST_ERR_NO_MEMORY;
            slot.body_len += static_cast<size_t>(n);
            cdc::plugin_manager::httpStatsBody(static_cast<size_t>(n));
            continue;
        }
        if (esp_http_client_is_complete_data_received(slot.client)) return HOST_OK;
        return n == -ESP_ERR_HTTP_EAGAIN ? HOST_ERR_TIMEOUT : ioFailure(slot);
    }
}

bool isRedirect(int status)
{
    return status == 301 || status == 302 || status == 303 || status == 307 || status == 308;
}

// A Location on the request's origin: an absolute path, or an absolute URL
// whose "scheme://host[:port]" equals the origin.
bool isSameOrigin(const std::string& location, const std::string& origin)
{
    if (location.size() >= 1 && location[0] == '/') return location.size() == 1 || location[1] != '/';
    return location.find("://") != std::string::npos && originKey(location.c_str()) == origin;
}

// Point the client at a same-origin redirect target; false when the response
// is final for the plugin.
bool followRedirect(HttpSlot& slot)
{
    if (!isRedirect(slot.status) || !isSameOrigin(slot.location, slot.origin)) return false;
    if (esp_http_client_set_url(slot.client, slot.location.c_str()) != ESP_OK) return false;
    if (slot.status == 303) {
        if (esp_http_client_set_method(slot.client, HTTP_METHOD_GET) != ESP_OK) return false;
        slot.method = HTTP_METHOD_GET;
        slot.post_body.reset();
        slot.post_len = 0;
    }
    return true;
}

// RFC 9110 9.2.2 idempotent methods among those the host sends.
bool isIdempotent(esp_http_client_method_t method)
{
    return method == HTTP_METHOD_GET || method == HTTP_METHOD_PUT || method == HTTP_METHOD_DELETE;
}

// Whether the connection may carry the next request (RFC 9112 6.3, 9.3): the
// response length came from its header and the server did not close.
bool connectionReusable(const HttpSlot& slot)
{
    constexpr int HTTP_NO_CONTENT = 204;
    constexpr int HTTP_NOT_MODIFIED = 304;
    return !slot.conn_close &&
           (slot.framed || slot.status == HTTP_NO_CONTENT || slot.status == HTTP_NOT_MODIFIED);
}

// Request/response exchanges of one perform, following same-origin redirects.
int performExchange(HttpSlot& slot)
{
    for (int redirects = 0;; ++redirects) {
        slot.status         = 0;
        slot.content_length = 0;
        slot.body_len       = 0;
        slot.body_cursor    = 0;
        slot.location.clear();
        slot.conn_close     = false;
        slot.framed         = false;
        int rc = sendRequest(slot);
        if (rc == HOST_ERR_GENERIC && slot.warm && isIdempotent(slot.method)) {
            // RFC 9112 9.3.1: the server may have closed the kept-alive
            // connection; an idempotent request goes once more on a new one.
            esp_http_client_close(slot.client);
            slot.warm = false;
            rc = sendRequest(slot);
        }
        if (rc == HOST_OK) rc = readBody(slot);
        if (rc != HOST_OK) return rc;
        slot.warm = connectionReusable(slot);
        if (!slot.warm) esp_http_client_close(slot.client);
        if (redirects == HTTP_MAX_REDIRECTS || !followRedirect(slot)) return HOST_OK;
    }
}

}  // namespace

extern "C" {

int host_http_open(uint8_t method, const char* url, uint32_t timeout_ms)
{
    if (!url) return HOST_ERR_INVALID_ARG;
    if (!httpAllowed()) return HOST_ERR_NO_CAPABILITY;
    esp_http_client_method_t m;
    if (!mapMethod(method, m)) return HOST_ERR_INVALID_ARG;
    int slot_id = 0;
    HttpSlot* slot = s_slots.allocate(slot_id);
    if (!slot) return HOST_ERR_NO_MEMORY;

    void* plugin = plg_get_active_plugin();
    *slot            = HttpSlot{};
    slot->used       = true;
    slot->owner      = plugin;
    slot->timeout_ms = static_cast<int>(cdc::plugin_manager::clampNetTimeout(timeout_ms));
    slot->origin     = originKey(url);

    // 1) Reuse an idle pooled connection of this plugin for the same origin.
    for (size_t i = 0; i < MAX_HTTP_CONNS; ++i) {
        PoolConn& c = s_pool[i];
        if (c.client && !c.in_use && c.owner == plugin && c.origin == slot->origin) {
            if (esp_http_client_set_url(c.client.get(), url) != ESP_OK ||
                esp_http_client_set_method(c.client.get(), m) != ESP_OK) {
                *slot = HttpSlot{};
                return HOST_ERR_INVALID_ARG;
            }
            c.in_use         = true;
            slot->warm       = c.warm;
            slot->method     = m;
            slot->pool_idx   = static_cast<int>(i);
            slot->client     = c.client.get();
            return slot_id;
        }
    }

    // 2) Build a fresh keep-alive client for this origin; an idle pooled
    //    connection gives way when the plugins hold the whole NetBudget.
    if (!NetBudget::take() && !(evictIdlePoolConn() && NetBudget::take())) {
        *slot = HttpSlot{};
        return HOST_ERR_NO_MEMORY;
    }
    slot->method = m;
    esp_http_client_handle_t h = makeClient(m, url, slot->timeout_ms);
    if (!h) {
        NetBudget::give();
        *slot = HttpSlot{};
        return HOST_ERR_GENERIC;
    }

    // 3) Park it in the pool: prefer an empty entry, else evict an idle one.
    int idx = -1;
    for (size_t i = 0; i < MAX_HTTP_CONNS; ++i) {
        if (!s_pool[i].client) { idx = static_cast<int>(i); break; }
    }
    if (idx < 0) {
        for (size_t i = 0; i < MAX_HTTP_CONNS; ++i) {
            if (!s_pool[i].in_use) { idx = static_cast<int>(i); break; }
        }
    }
    if (idx >= 0) {
        s_pool[idx].client.reset(h);
        s_pool[idx].origin = slot->origin;
        s_pool[idx].owner  = plugin;
        s_pool[idx].in_use = true;
        slot->pool_idx     = idx;
        slot->client       = h;
    } else {
        // All pooled connections are in flight: use a transient, slot-owned client.
        slot->owned.reset(h);
        slot->pool_idx = -1;
        slot->client   = h;
    }
    return slot_id;
}

int host_http_set_header(int handle, const char* key, const char* value)
{
    auto* slot = slotFor(handle);
    if (!slot || !slot->client || !key || !value) return HOST_ERR_INVALID_ARG;
    if (!isValidHeaderName(key) || !isValidHeaderValue(value)) return HOST_ERR_INVALID_ARG;
    const bool known = std::any_of(slot->header_names.begin(), slot->header_names.end(),
                                   [key](const std::string& n) { return strcasecmp(n.c_str(), key) == 0; });
    if (!known && slot->header_names.size() >= MAX_HTTP_HEADERS) return HOST_ERR_NO_MEMORY;
    if (esp_http_client_set_header(slot->client, key, value) != ESP_OK) return HOST_ERR_GENERIC;
    if (!known) slot->header_names.emplace_back(key);
    return HOST_OK;
}

int host_http_set_body(int handle, const uint8_t* body, size_t len)
{
    auto* slot = slotFor(handle);
    if (!slot || !slot->client) return HOST_ERR_INVALID_ARG;
    if (len && !body) return HOST_ERR_INVALID_ARG;
    if (len > MAX_HTTP_BODY_BYTES) return HOST_ERR_NO_MEMORY;
    auto copy = cdc::plugin_manager::psramAlloc<uint8_t>(len ? len : 1);
    if (!copy) return HOST_ERR_NO_MEMORY;
    if (len) std::memcpy(copy.get(), body, len);
    slot->post_body = std::move(copy);
    slot->post_len  = len;
    return HOST_OK;
}

int host_http_perform(int handle)
{
    const cdc::plugin_manager::PluginCallWait wait;
    auto* slot = slotFor(handle);
    if (!slot || !slot->client) return HOST_ERR_INVALID_ARG;
    slot->deadline_us = esp_timer_get_time() + HTTP_REQUEST_DEADLINE_US;
    if (!s_deadline.arm(slot->client, slot->deadline_us)) return HOST_ERR_NO_MEMORY;
    s_active_slot = slot;
    int rc = performExchange(*slot);
    s_active_slot = nullptr;
    s_deadline.disarm();
    if (rc != HOST_OK) {
        LOG_W("HTTP", "perform failed: %d (status=%d)", rc, slot->status);
        dropClient(*slot);
        return rc;
    }
    LOG_I("HTTP", "status=%d content_length=%zu", slot->status, slot->content_length);
    return HOST_OK;
}

int host_http_status(int handle)
{
    auto* slot = slotFor(handle);
    return slot ? slot->status : HOST_ERR_INVALID_ARG;
}

int host_http_location(int handle, char* out, size_t out_size)
{
    auto* slot = slotFor(handle);
    if (!slot || !out) return HOST_ERR_INVALID_ARG;
    if (slot->location.size() >= out_size) return HOST_ERR_NO_MEMORY;
    std::memcpy(out, slot->location.c_str(), slot->location.size() + 1);
    return static_cast<int>(slot->location.size());
}

int host_http_read_chunk(int handle, uint8_t* buf, size_t buf_size, size_t* out_len)
{
    auto* slot = slotFor(handle);
    if (!slot || !buf || !out_len) return HOST_ERR_INVALID_ARG;
    size_t remaining = slot->body_len - slot->body_cursor;
    size_t n = remaining < buf_size ? remaining : buf_size;
    if (n) std::memcpy(buf, slot->body.get() + slot->body_cursor, n);
    slot->body_cursor += n;
    *out_len = n;
    cdc::plugin_manager::httpStatsRead(n);
    return HOST_OK;
}

size_t host_http_content_length(int handle)
{
    auto* slot = slotFor(handle);
    return slot ? slot->content_length : 0;
}

int host_http_close(int handle)
{
    auto* slot = slotFor(handle);
    if (!slot) return HOST_ERR_INVALID_ARG;
    closeSlot(*slot);  // RAII frees the transient client (if any) + body buffer
    return HOST_OK;
}

void plg_http_on_unload(void* plugin)
{
    if (!plugin) return;
    for (size_t i = 0; i < MAX_HTTP_SLOTS; ++i) {
        HttpSlot& slot = s_slots.slots[i];
        if (!slot.used || slot.owner != plugin) continue;
        LOG_W("HTTP", "force-closing leaked HTTP slot %u", static_cast<unsigned>(i + 1));
        if (s_active_slot == &slot) s_active_slot = nullptr;
        closeSlot(slot);
    }
    for (PoolConn& c : s_pool) {
        if (c.owner == plugin) c = PoolConn{};
    }
}

// Plugin tick task: close pooled connections idle for HTTP_POOL_IDLE_US.
void plg_http_pump(void)
{
    const int64_t now = esp_timer_get_time();
    for (PoolConn& c : s_pool) {
        if (c.client && !c.in_use && now - c.idle_since_us > HTTP_POOL_IDLE_US) c = PoolConn{};
    }
}

}  // extern "C"
