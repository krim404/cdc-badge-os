#pragma once

#include <cstddef>

/**
 * \file Url.h
 * \brief URL helpers of the browser: RFC 3986 reference resolution and the parts
 *        the fetcher needs (scheme test, host for the cookie jar). Host-safe.
 */

namespace cdc::browser {

/// \brief True if \p url is an absolute `http:` or `https:` URL with a host.
bool isWebUrl(const char* url);

/// \brief True if \p url starts with the `https:` scheme (case-insensitive).
bool isHttpsUrl(const char* url);

/**
 * \brief Resolve the reference \p ref against the absolute \p base (RFC 3986
 *        section 5.2) into \p out.
 *
 * \p ref is an attribute value or header value: surrounding whitespace and
 * control bytes are stripped, tabs and newlines inside are removed, and the
 * character references `&amp;`, `&lt;`, `&gt;`, `&quot;`, `&apos;` and numeric
 * references are decoded first. The fragment is kept.
 * \param base Absolute http(s) URL of the document; empty or nullptr resolves
 *        absolute references only.
 * \return true if the target is an http(s) URL that fits \p cap; false leaves
 *         \p out empty (other schemes, unresolvable or too long references).
 */
bool resolveUrl(const char* base, const char* ref, char* out, size_t cap);

/**
 * \brief Copy the lowercase host of the absolute URL \p url (no userinfo, no
 *        port; an IPv6 literal keeps its brackets) into \p out.
 * \return false, with \p out empty, if there is no host or it does not fit.
 */
bool urlHost(const char* url, char* out, size_t cap);

}  // namespace cdc::browser
