#include "PageFetcher.h"

#include "BrowserTextUtil.h"
#include "Url.h"

#include "cdc_hal/TlsTrust.h"
#include "esp_http_client.h"
#include "esp_timer.h"

#include "cdc_log.h"

#include <cstring>

namespace cdc::browser {
using namespace util;
namespace {

static constexpr const char* TAG = "BROWSER-HTTP";
static constexpr int kMaxRedirects = 5;
static constexpr int kTimeoutMs = 8000;      ///< Longest single socket wait.
static constexpr int kRxBufferBytes = 4096;  ///< Response header and read buffer.
static constexpr int kTxBufferBytes = 1024;  ///< Request header buffer.
static constexpr size_t kReadChunk = 1024;
static constexpr int64_t kUsPerMs = 1000;
static constexpr int kMinWaitMs = 1;

/// State of the request in flight, passed to the event handler as user data.
struct RequestCtx {
    CookieJar*           jar = nullptr;
    const FetchDeadline* deadline = nullptr;
    char                 host[CookieJar::kHostCap] = {};
    bool                 hostOk = false;
    bool                 https = false;
    char                 location[kHrefCap] = {};  ///< Location of the current response.

    void setOrigin(const char* url)
    {
        hostOk = urlHost(url, host, sizeof(host));
        https = isHttpsUrl(url);
    }
};

bool isRedirect(int status)
{
    return status == 301 || status == 302 || status == 303 || status == 307 || status == 308;
}

/// Bound the next socket wait of \p h by the job's remaining budget.
void clampWait(esp_http_client_handle_t h, const FetchDeadline& deadline)
{
    esp_http_client_set_timeout_ms(h, deadline.waitMs(kTimeoutMs));
}

esp_err_t eventHandler(esp_http_client_event_t* evt)
{
    auto* ctx = static_cast<RequestCtx*>(evt->user_data);
    if (!ctx) return ESP_OK;
    // Runs inside each blocking read: a slow sender meets the deadline here too.
    if (ctx->deadline) clampWait(evt->client, *ctx->deadline);
    if (evt->event_id != HTTP_EVENT_ON_HEADER || !evt->header_key || !evt->header_value) return ESP_OK;
    if (strcasecmp(evt->header_key, "Set-Cookie") == 0) {
        if (ctx->jar && ctx->hostOk) ctx->jar->put(ctx->host, ctx->https, evt->header_value);
    } else if (strcasecmp(evt->header_key, "Location") == 0) {
        const size_t n = std::strlen(evt->header_value);
        if (n < sizeof(ctx->location)) {
            std::memcpy(ctx->location, evt->header_value, n + 1);
        } else {
            ctx->location[0] = '\0';  // too long to follow
        }
    }
    return ESP_OK;
}

// Issue the request on an open handle as GET or POST, attaching cookies.
bool doOpen(esp_http_client_handle_t h, bool isPost, const char* body, size_t bodyLen,
            const RequestCtx& ctx)
{
    esp_http_client_set_method(h, isPost ? HTTP_METHOD_POST : HTTP_METHOD_GET);
    if (ctx.jar && ctx.jar->count) {
        char cookie[CookieJar::kMax * CookieJar::kItemCap + 16];
        cookie[0] = '\0';
        if (ctx.hostOk) ctx.jar->header(ctx.host, ctx.https, cookie, sizeof(cookie));
        // An empty value clears a header left over from the previous hop.
        esp_http_client_set_header(h, "Cookie", cookie[0] ? cookie : nullptr);
    }
    if (isPost) {
        esp_http_client_set_header(h, "Content-Type", "application/x-www-form-urlencoded");
        if (esp_http_client_open(h, static_cast<int>(bodyLen)) != ESP_OK) return false;
        if (body && bodyLen) {
            int w = esp_http_client_write(h, body, static_cast<int>(bodyLen));
            if (w < 0) return false;
        }
    } else if (esp_http_client_open(h, 0) != ESP_OK) {
        return false;
    }
    return true;
}

void release(esp_http_client_handle_t h)
{
    esp_http_client_close(h);
    esp_http_client_cleanup(h);
}

/// Open \p url with the given method, following redirects. Returns the handle with
/// headers fetched, or nullptr on failure. Fills status, content type and final URL.
/// \p site, when set, is the only site redirects may lead to.
esp_http_client_handle_t openFollowing(const char* url, bool isPost, const char* body,
                                       size_t bodyLen, RequestCtx& ctx, FetchResult& r,
                                       const char* site = nullptr)
{
    if (!isWebUrl(url) || std::strlen(url) >= sizeof(r.finalUrl)) return nullptr;
    std::strcpy(r.finalUrl, url);

    esp_http_client_config_t cfg{};
    cfg.url = url;
    cfg.method = isPost ? HTTP_METHOD_POST : HTTP_METHOD_GET;
    cfg.timeout_ms = ctx.deadline->waitMs(kTimeoutMs);
    cfg.crt_bundle_attach = hal::attachTlsTrust;
    cfg.disable_auto_redirect = true;  // followed here, so every hop is checked
    cfg.buffer_size = kRxBufferBytes;
    cfg.buffer_size_tx = kTxBufferBytes;
    cfg.event_handler = eventHandler;
    cfg.user_data = &ctx;

    esp_http_client_handle_t h = esp_http_client_init(&cfg);
    if (!h) return nullptr;

    bool post = isPost;
    for (int redirect = 0;; ++redirect) {
        ctx.setOrigin(r.finalUrl);
        ctx.location[0] = '\0';
        if (ctx.deadline->expired()) {
            r.timedOut = true;
            break;
        }
        clampWait(h, *ctx.deadline);
        if (!doOpen(h, post, body, bodyLen, ctx)) break;
        clampWait(h, *ctx.deadline);
        if (esp_http_client_fetch_headers(h) < 0) {
            r.timedOut = ctx.deadline->expired();
            break;
        }
        r.status = esp_http_client_get_status_code(h);
        if (!isRedirect(r.status) || redirect >= kMaxRedirects || !ctx.location[0]) {
            if (ctx.deadline->expired()) {
                r.timedOut = true;
                break;
            }
            char* ct = nullptr;
            if (esp_http_client_get_header(h, "Content-Type", &ct) == ESP_OK && ct) {
                std::strncpy(r.contentType, ct, sizeof(r.contentType) - 1);
                r.contentType[sizeof(r.contentType) - 1] = '\0';
            }
            r.ok = true;
            return h;
        }
        char next[kUrlCap];
        if (!resolveUrl(r.finalUrl, ctx.location, next, sizeof(next))) {
            r.ok = true;  // unusable Location: this 3xx is the final response
            return h;
        }
        if (isHttpsUrl(r.finalUrl) && !isHttpsUrl(next)) {
            r.insecureRedirect = true;
            break;
        }
        if (site && !sameSite(site, next)) break;
        esp_http_client_close(h);
        if (esp_http_client_set_url(h, next) != ESP_OK) break;
        std::strcpy(r.finalUrl, next);
        if (post && r.status != 307 && r.status != 308) {  // 301/302/303 continue as GET
            post = false;
            if (esp_http_client_delete_header(h, "Content-Type") != ESP_OK) break;
        }
    }
    esp_http_client_cleanup(h);
    return nullptr;
}

void streamBody(esp_http_client_handle_t h, const FetchDeadline& deadline, ByteSink* sink,
                size_t maxBytes, char* rawOut, size_t rawCap, size_t* rawLen, FetchResult& r)
{
    if (rawLen) *rawLen = 0;
    const bool raw = rawOut && rawCap && classifyContentType(r.contentType) != BodyType::Other;
    if (!sink && !raw) return;
    r.bodyFed = true;
    char buf[kReadChunk];
    size_t rawPos = 0;
    while (r.bytes < maxBytes) {
        if (deadline.expired()) {
            r.timedOut = true;
            break;
        }
        clampWait(h, deadline);
        int n = esp_http_client_read(h, buf, sizeof(buf));
        if (n < 0) r.truncated = true;  // read error or silence: keep what arrived
        if (n <= 0) break;
        if (sink) sink->feed(buf, static_cast<size_t>(n));
        if (raw && rawPos < rawCap - 1) {
            size_t room = rawCap - 1 - rawPos;
            size_t c = (static_cast<size_t>(n) < room) ? static_cast<size_t>(n) : room;
            std::memcpy(rawOut + rawPos, buf, c);
            rawPos += c;
        }
        r.bytes += static_cast<size_t>(n);
    }
    if (raw) rawOut[rawPos] = '\0';
    if (rawLen) *rawLen = rawPos;
    if (r.bytes >= maxBytes) r.truncated = true;
}

/// Split the next ';'-separated attribute of a Set-Cookie value; trims spaces and tabs.
bool nextAttribute(const char*& p, const char*& name, size_t& nameLen)
{
    while (*p == ';' || *p == ' ' || *p == '\t') ++p;
    if (!*p) return false;
    name = p;
    while (*p && *p != ';' && *p != '=') ++p;
    nameLen = static_cast<size_t>(p - name);
    while (nameLen > 0 && (name[nameLen - 1] == ' ' || name[nameLen - 1] == '\t')) --nameLen;
    while (*p && *p != ';') ++p;
    return true;
}

}  // namespace

FetchDeadline::FetchDeadline(uint32_t budgetMs, const std::atomic<bool>* cancel)
    : endUs_(esp_timer_get_time() + static_cast<int64_t>(budgetMs) * kUsPerMs), cancel_(cancel)
{
}

bool FetchDeadline::expired() const
{
    return (cancel_ && cancel_->load(std::memory_order_acquire)) || esp_timer_get_time() >= endUs_;
}

int FetchDeadline::waitMs(int capMs) const
{
    if (expired()) return kMinWaitMs;
    const int64_t left = (endUs_ - esp_timer_get_time()) / kUsPerMs;
    if (left < kMinWaitMs) return kMinWaitMs;
    return left < capMs ? static_cast<int>(left) : capMs;
}

BodyType classifyContentType(const char* ct)
{
    if (!ct) return BodyType::Html;
    while (*ct == ' ' || *ct == '\t') ++ct;
    size_t n = 0;
    while (ct[n] && ct[n] != ';' && ct[n] != ' ' && ct[n] != '\t') ++n;
    if (n == 0) return BodyType::Html;  // unknown: attempt as HTML
    if (ieq(ct, n, "text/html") || ieq(ct, n, "application/xhtml+xml")) return BodyType::Html;
    if (ieq(ct, n, "application/rss+xml") || ieq(ct, n, "application/atom+xml") ||
        ieq(ct, n, "application/xml") || ieq(ct, n, "text/xml")) {
        return BodyType::Feed;
    }
    if (istartsWith(ct, "text/")) return BodyType::PlainText;
    return BodyType::Other;
}

void CookieJar::put(const char* fromHost, bool fromHttps, const char* v)
{
    if (!v || !v[0] || !fromHost || !fromHost[0]) return;
    size_t hostLen = std::strlen(fromHost);
    if (hostLen >= sizeof(host)) return;
    if (std::strcmp(host, fromHost) != 0) {
        clear();
        std::memcpy(host, fromHost, hostLen + 1);
    }
    // "name=value" up to the first ';'.
    size_t n = 0;
    while (v[n] && v[n] != ';') ++n;
    while (n > 0 && (v[n - 1] == ' ' || v[n - 1] == '\t')) --n;
    const char* eq = static_cast<const char*>(std::memchr(v, '=', n));
    if (!eq || eq == v || n >= kItemCap) return;
    const size_t nameLen = static_cast<size_t>(eq - v);

    bool secure = false;
    const char* p = v + n;
    const char* an = nullptr;
    size_t al = 0;
    while (nextAttribute(p, an, al)) {
        if (ieq(an, al, "secure")) secure = true;
    }
    if (secure && !fromHttps) return;  // RFC 6265bis: only a secure origin sets a Secure cookie
    // RFC 6265bis cookie name prefixes; the jar serves one host, so __Host- adds nothing.
    if (!secure && (istartsWith(v, "__Secure-") || istartsWith(v, "__Host-"))) return;

    Item* slot = nullptr;
    for (uint8_t i = 0; i < count; ++i) {
        if (std::strncmp(items[i].nv, v, nameLen) == 0 && items[i].nv[nameLen] == '=') {
            if (items[i].secure && !fromHttps) return;  // strict secure cookies
            slot = &items[i];
            break;
        }
    }
    if (!slot) {
        if (count >= kMax) return;
        slot = &items[count++];
    }
    std::memcpy(slot->nv, v, n);
    slot->nv[n] = '\0';
    slot->secure = secure;
}

void CookieJar::header(const char* toHost, bool https, char* out, size_t cap) const
{
    if (!out || cap == 0) return;
    out[0] = '\0';
    if (!toHost || std::strcmp(host, toHost) != 0) return;
    size_t pos = 0;
    for (uint8_t i = 0; i < count; ++i) {
        if (items[i].secure && !https) continue;
        const size_t len = std::strlen(items[i].nv);
        const size_t sep = pos ? 2 : 0;
        if (pos + sep + len >= cap) break;
        if (sep) { out[pos++] = ';'; out[pos++] = ' '; }
        std::memcpy(out + pos, items[i].nv, len);
        pos += len;
    }
    out[pos] = '\0';
}

FetchResult fetchExtract(const char* url, bool isPost, const char* body, size_t bodyLen,
                         size_t maxBytes, CookieJar* jar, const FetchDeadline& deadline,
                         SinkProvider provide, void* ctx, char* rawOut, size_t rawCap, size_t* rawLen,
                         const char* site)
{
    FetchResult r;
    RequestCtx req;
    req.jar = jar;
    req.deadline = &deadline;
    esp_http_client_handle_t h = openFollowing(url, isPost, body, bodyLen, req, r, site);
    if (!h) {
        LOG_W(TAG, "%s failed (timeout %d, insecure redirect %d)", isPost ? "POST" : "GET",
              r.timedOut, r.insecureRedirect);
        return r;
    }
    ByteSink* sink = provide ? provide(ctx, r.finalUrl, r.contentType) : nullptr;
    streamBody(h, deadline, sink, maxBytes, rawOut, rawCap, rawLen, r);
    release(h);
    return r;
}

int probe(const char* url, const FetchDeadline& deadline, CookieJar* jar)
{
    FetchResult r;
    RequestCtx req;
    req.jar = jar;
    req.deadline = &deadline;
    esp_http_client_handle_t h = openFollowing(url, false, nullptr, 0, req, r);
    if (!h) return -1;
    release(h);
    return r.status;
}

}  // namespace cdc::browser
