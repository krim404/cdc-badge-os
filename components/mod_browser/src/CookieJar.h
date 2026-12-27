#pragma once

#include <cstddef>
#include <cstdint>

/**
 * \file CookieJar.h
 * \brief Session cookies of the browser.
 */

namespace cdc::browser {

/**
 * \brief Minimal per-session cookie store (name=value pairs, replace by name).
 *
 * Serves one host: a cookie from another host resets the jar. Follows RFC 6265
 * for the parts it keeps: a cookie with the `Secure` attribute is sent over
 * https only, is accepted only from an https response, and is never replaced
 * from plain http (RFC 6265bis, strict secure cookies). `SameSite` limits the
 * requests another site starts: Strict cookies are never sent with them, Lax
 * ones, the default, only with a GET. None needs `Secure`. A host or a
 * "name=value" pair that does not fit is rejected, never cut. Other attributes
 * (Path, Domain, Expires, Max-Age) are not evaluated.
 */
struct CookieJar {
    static constexpr uint8_t kMax = 8;
    static constexpr size_t  kItemCap = 160;  ///< "name=value" length cap.
    static constexpr size_t  kHostCap = 96;

    enum class SameSite : uint8_t { Lax, Strict, None };

    struct Item {
        char     nv[kItemCap] = {};  ///< "name=value".
        bool     secure = false;     ///< Carried the `Secure` attribute.
        SameSite sameSite = SameSite::Lax;
    };

    Item    items[kMax] = {};
    uint8_t count = 0;
    char    host[kHostCap] = {};  ///< Host that set the cookies; the jar serves only it.

    void clear() { count = 0; host[0] = '\0'; }
    /// \brief Store a Set-Cookie value received from \p fromHost over https or http.
    void put(const char* fromHost, bool fromHttps, const char* setCookieValue);
    /// \brief Build a "Cookie:" header value ("a=b; c=d") into \p out for a
    ///        request to \p toHost; `Secure` cookies only when \p https.
    ///        \p crossSite: a page of another site started the request.
    void header(const char* toHost, bool https, bool crossSite, bool isPost, char* out, size_t cap) const;
};

}  // namespace cdc::browser
