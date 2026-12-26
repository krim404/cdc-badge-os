#pragma once

#include <cstddef>

/**
 * \file Url.h
 * \brief URL helpers of the browser: RFC 3986 reference resolution and the parts
 *        the fetcher needs (scheme test, host for the cookie jar, same-site test).
 *        Host-safe.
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
 * \p ref is a decoded attribute value or a header value: surrounding whitespace
 * and control bytes are stripped and tabs and newlines inside are removed.
 * Character references are not decoded. The fragment is kept.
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

/**
 * \brief True if both absolute URLs have the same host or the host of one is a
 *        subdomain of the other's; false if one has no host.
 */
bool sameSite(const char* a, const char* b);

/**
 * \brief Writes the absolute URL \p url for a line of \p room characters: the
 *        lowercase host, then port, path and query as far as they fit; a plain
 *        http URL starts with "http://". Userinfo and `https://` are left out.
 *        ".." marks a cut; a host that does not fit keeps its end.
 * \return false, with \p out empty, if \p url has no host.
 */
bool urlForLine(const char* url, size_t room, char* out, size_t cap);

}  // namespace cdc::browser
