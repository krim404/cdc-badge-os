#pragma once

#include "BrowserExtractTypes.h"
#include "HtmlTokenizer.h"

#include <atomic>
#include <cstddef>
#include <cstdint>

/**
 * \file PageFetcher.h
 * \brief Streaming HTTP(S) fetch (GET/POST) with a session cookie jar.
 */

namespace cdc::browser {

/**
 * \brief Minimal per-session cookie store (name=value pairs, replace by name).
 *
 * Serves one host: a cookie from another host resets the jar. Follows RFC 6265
 * for the parts it keeps: a cookie with the `Secure` attribute is sent over
 * https only, is accepted only from an https response, and is never replaced
 * from plain http (RFC 6265bis, strict secure cookies). A host or a
 * "name=value" pair that does not fit is rejected, never cut. Other attributes
 * (Path, Domain, Expires, Max-Age) are not evaluated.
 */
struct CookieJar {
    static constexpr uint8_t kMax = 8;
    static constexpr size_t  kItemCap = 160;  ///< "name=value" length cap.
    static constexpr size_t  kHostCap = 96;

    struct Item {
        char nv[kItemCap] = {};  ///< "name=value".
        bool secure = false;     ///< Carried the `Secure` attribute.
    };

    Item    items[kMax] = {};
    uint8_t count = 0;
    char    host[kHostCap] = {};  ///< Host that set the cookies; the jar serves only it.

    void clear() { count = 0; host[0] = '\0'; }
    /// \brief Store a Set-Cookie value received from \p fromHost over https or http.
    void put(const char* fromHost, bool fromHttps, const char* setCookieValue);
    /// \brief Build a "Cookie:" header value ("a=b; c=d") into \p out for a
    ///        request to \p toHost; `Secure` cookies only when \p https.
    void header(const char* toHost, bool https, char* out, size_t cap) const;
};

/**
 * \brief Time budget and cancel flag of one browser job, shared by all its requests.
 *
 * Every blocking step of a request (connect, headers, each body read) waits at
 * most the remaining budget, so a server that sends slowly cannot hold a job
 * past it.
 */
class FetchDeadline {
public:
    /// \param budgetMs Budget from now. \param cancel Set by another task to stop the job; may be null.
    FetchDeadline(uint32_t budgetMs, const std::atomic<bool>* cancel);

    /// \brief Budget used up or cancel requested.
    bool expired() const;
    /// \brief Socket wait for the next blocking step: the remaining budget, at most \p capMs, at least 1.
    int waitMs(int capMs) const;

private:
    int64_t                  endUs_;
    const std::atomic<bool>* cancel_;
};

/// \brief How a response body is handled, by its Content-Type.
enum class BodyType : uint8_t {
    Html,       ///< text/html, application/xhtml+xml, or no Content-Type.
    PlainText,  ///< Any other text/ type.
    Feed,       ///< RSS, Atom or generic XML.
    Other,      ///< Not readable as text.
};

/// \brief Classify a Content-Type value (media type compared case-insensitively).
BodyType classifyContentType(const char* contentType);

struct FetchResult {
    bool   ok = false;           ///< Transport-level success (a response was received).
    int    status = 0;           ///< HTTP status code of the final response.
    char   contentType[64] = {0};
    char   finalUrl[kUrlCap] = {0};  ///< URL of the final response (after redirects).
    bool   bodyFed = false;      ///< Body was streamed to a sink or captured.
    size_t bytes = 0;            ///< Body bytes streamed.
    bool   truncated = false;    ///< Body cut at the scan limit or by a read error.
    bool   timedOut = false;     ///< The job's deadline passed or it was cancelled.
    bool   insecureRedirect = false;  ///< A redirect from https to http was refused.
};

/**
 * \brief Supplies the body sink once the final (post-redirect) URL and the
 *        Content-Type are known, so the caller can build its parser with the
 *        right base URL and charset. Returns nullptr to skip the body.
 */
using SinkProvider = ByteSink* (*)(void* ctx, const char* finalUrl, const char* contentType);

/**
 * \brief Fetch \p url (GET or POST a urlencoded \p body), follow up to five
 *        redirects, then stream the response body into the sink obtained from
 *        \p provide. Cookies from \p jar are sent and Set-Cookie responses
 *        captured into it.
 *
 * 301, 302 and 303 are followed as GET, 307 and 308 repeat the method and body.
 * A redirect from https to http is refused. A redirect without a usable
 * Location ends the chain; its response is the final one. With \p site set, a
 * redirect to a URL that is not \ref sameSite with it fails the fetch before
 * that URL is requested.
 *
 * When \p rawOut is non-null the raw response bytes of a textual body
 * (\ref classifyContentType other than Other) are also copied into it
 * (NUL-terminated, capped at \p rawCap-1) and the byte count written to \p rawLen.
 * Pass a null \p provide to capture the raw body only (no extraction).
 */
FetchResult fetchExtract(const char* url, bool isPost, const char* body, size_t bodyLen,
                         size_t maxBytes, CookieJar* jar, const FetchDeadline& deadline,
                         SinkProvider provide, void* ctx, char* rawOut = nullptr, size_t rawCap = 0,
                         size_t* rawLen = nullptr, const char* site = nullptr);

/// \brief GET \p url and return only the final HTTP status (no body). -1 on failure.
int probe(const char* url, const FetchDeadline& deadline, CookieJar* jar = nullptr);

}  // namespace cdc::browser
