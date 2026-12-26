#include "Url.h"

#include "BrowserExtractTypes.h"
#include "BrowserTextUtil.h"

#include <algorithm>
#include <cstdio>
#include <cstring>

namespace cdc::browser {
using namespace util;
namespace {

constexpr size_t kRefCap = 2 * kUrlCap;  ///< Longest cleaned reference accepted.
constexpr size_t kSiteHostCap = 128;     ///< Longest host sameSite() compares.
constexpr char kCut[] = "..";            ///< Marks cut text of urlForLine().
constexpr size_t kCutLen = sizeof(kCut) - 1;

struct Span {
    const char* p = nullptr;
    size_t n = 0;
    bool present = false;
};

/// The five components of a URI reference (RFC 3986 section 3).
struct Parts {
    Span scheme, authority, path, query, fragment;
};

bool isSchemeChar(char c, bool first)
{
    const bool alpha = (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z');
    if (first) return alpha;
    return alpha || (c >= '0' && c <= '9') || c == '+' || c == '-' || c == '.';
}

/// Split a reference per the regular expression of RFC 3986 appendix B.
Parts split(const char* s)
{
    Parts r;
    const size_t len = std::strlen(s);
    size_t i = 0;
    size_t j = 0;
    while (j < len && isSchemeChar(s[j], j == 0)) ++j;
    if (j > 0 && j < len && s[j] == ':') {
        r.scheme = {s, j, true};
        i = j + 1;
    }
    if (i + 1 < len && s[i] == '/' && s[i + 1] == '/') {
        const size_t a = i + 2;
        size_t e = a;
        while (e < len && s[e] != '/' && s[e] != '?' && s[e] != '#') ++e;
        r.authority = {s + a, e - a, true};
        i = e;
    }
    const size_t p = i;
    while (i < len && s[i] != '?' && s[i] != '#') ++i;
    r.path = {s + p, i - p, true};
    if (i < len && s[i] == '?') {
        const size_t q = ++i;
        while (i < len && s[i] != '#') ++i;
        r.query = {s + q, i - q, true};
    }
    if (i < len && s[i] == '#') r.fragment = {s + i + 1, len - i - 1, true};
    return r;
}

/// Bounded string builder; `ok` drops to false once anything did not fit.
struct Builder {
    char* buf;
    size_t cap;
    size_t n = 0;
    bool ok = true;

    void put(const char* s, size_t len)
    {
        if (!ok || n + len >= cap) { ok = false; return; }
        std::memcpy(buf + n, s, len);
        n += len;
        buf[n] = '\0';
    }
    void put(const Span& s) { put(s.p, s.n); }
    void put(const char* s) { put(s, std::strlen(s)); }
};

/// remove_dot_segments (RFC 3986 section 5.2.4) of \p in, appended to \p out.
void removeDotSegments(const char* in, size_t len, Builder& out)
{
    const size_t start = out.n;
    auto pop = [&]() {  // step C: drop the last output segment and its preceding '/'
        while (out.n > start && out.buf[out.n - 1] != '/') --out.n;
        if (out.n > start) --out.n;
    };
    auto is = [](const char* s, const char* e, const char* lit) {
        const size_t l = std::strlen(lit);
        return static_cast<size_t>(e - s) >= l && std::memcmp(s, lit, l) == 0;
    };
    const char* s = in;
    const char* e = in + len;
    while (s < e) {
        const size_t rem = static_cast<size_t>(e - s);
        if (is(s, e, "../")) {
            s += 3;
        } else if (is(s, e, "./")) {
            s += 2;
        } else if (is(s, e, "/./")) {
            s += 2;
        } else if (rem == 2 && is(s, e, "/.")) {
            e = s + 1;
        } else if (is(s, e, "/../")) {
            s += 3;
            pop();
        } else if (rem == 3 && is(s, e, "/..")) {
            e = s + 1;
            pop();
        } else if ((rem == 1 && *s == '.') || (rem == 2 && is(s, e, ".."))) {
            s = e;
        } else {
            const char* q = (*s == '/') ? s + 1 : s;
            while (q < e && *q != '/') ++q;
            out.put(s, static_cast<size_t>(q - s));
            s = q;
        }
    }
    if (out.ok) out.buf[out.n] = '\0';
}

bool isWebScheme(const Span& s)
{
    return s.present && (ieq(s.p, s.n, "http") || ieq(s.p, s.n, "https"));
}

/// Strip surrounding whitespace and controls, drop tabs and newlines.
bool cleanRef(const char* ref, char* out, size_t cap)
{
    while (*ref && (isControl(*ref) || *ref == ' ')) ++ref;
    size_t n = 0;
    for (; *ref; ++ref) {
        if (*ref == '\t' || *ref == '\n' || *ref == '\r') continue;
        if (n + 1 >= cap) return false;
        out[n++] = *ref;
    }
    while (n > 0 && (isControl(out[n - 1]) || out[n - 1] == ' ')) --n;
    out[n] = '\0';
    return true;
}

/// Host of the absolute URL \p url without userinfo and port; empty if there is none.
Span hostOf(const char* url)
{
    if (!url) return {};
    const Parts p = split(url);
    if (!p.authority.present) return {};
    const char* h = p.authority.p;
    const char* end = h + p.authority.n;
    for (const char* q = end; q > h; --q) {
        if (q[-1] == '@') { h = q; break; }
    }
    const char* hostEnd = end;
    if (h < end && *h == '[') {
        const char* close = static_cast<const char*>(std::memchr(h, ']', static_cast<size_t>(end - h)));
        if (!close) return {};
        hostEnd = close + 1;
    } else {
        const char* colon = static_cast<const char*>(std::memchr(h, ':', static_cast<size_t>(end - h)));
        if (colon) hostEnd = colon;
    }
    return {h, static_cast<size_t>(hostEnd - h), true};
}

/// Whether \p host is \p domain or a subdomain of it.
bool withinDomain(const char* host, const char* domain)
{
    const size_t hostLen = std::strlen(host);
    const size_t domainLen = std::strlen(domain);
    if (hostLen < domainLen || std::strcmp(host + hostLen - domainLen, domain) != 0) return false;
    return hostLen == domainLen || host[hostLen - domainLen - 1] == '.';
}

}  // namespace

bool isWebUrl(const char* url)
{
    if (!url) return false;
    const Parts p = split(url);
    return isWebScheme(p.scheme) && p.authority.present && p.authority.n > 0;
}

bool isHttpsUrl(const char* url) { return url && istartsWith(url, "https:"); }

bool resolveUrl(const char* base, const char* ref, char* out, size_t cap)
{
    if (!out || cap == 0) return false;
    out[0] = '\0';
    if (!ref) return false;
    char clean[kRefCap];
    if (!cleanRef(ref, clean, sizeof(clean))) return false;

    const Parts r = split(clean);
    const Parts b = split(base ? base : "");
    const bool baseOk = isWebScheme(b.scheme) && b.authority.present && b.authority.n > 0;
    Builder t{out, cap};
    char lower[8];

    // RFC 3986 section 5.2.2, with the scheme of the target written in lowercase.
    const Span* scheme;
    if (r.scheme.present) {
        scheme = &r.scheme;
    } else {
        if (!baseOk) return false;
        scheme = &b.scheme;
    }
    if (!isWebScheme(*scheme)) return false;
    for (size_t i = 0; i < scheme->n; ++i) lower[i] = lc(scheme->p[i]);
    t.put(lower, scheme->n);
    t.put(":");

    const Parts& src = r.scheme.present || r.authority.present ? r : b;
    if (!src.authority.present || src.authority.n == 0) { out[0] = '\0'; return false; }
    t.put("//");
    t.put(src.authority);

    const Span* query = nullptr;
    if (r.scheme.present || r.authority.present) {
        removeDotSegments(r.path.p, r.path.n, t);
        if (r.query.present) query = &r.query;
    } else if (r.path.n == 0) {
        t.put(b.path);
        query = r.query.present ? &r.query : (b.query.present ? &b.query : nullptr);
    } else {
        char merged[kRefCap];
        Builder m{merged, sizeof(merged)};
        if (r.path.p[0] == '/') {
            m.put(r.path);
        } else if (b.path.n == 0) {
            m.put("/");
            m.put(r.path);
        } else {
            size_t keep = b.path.n;
            while (keep > 0 && b.path.p[keep - 1] != '/') --keep;
            m.put(b.path.p, keep);
            m.put(r.path);
        }
        if (!m.ok) { out[0] = '\0'; return false; }
        removeDotSegments(merged, m.n, t);
        if (r.query.present) query = &r.query;
    }
    if (query) {
        t.put("?");
        t.put(*query);
    }
    if (r.fragment.present) {
        t.put("#");
        t.put(r.fragment);
    }
    if (!t.ok) {
        out[0] = '\0';
        return false;
    }
    return true;
}

bool urlHost(const char* url, char* out, size_t cap)
{
    if (!out || cap == 0) return false;
    out[0] = '\0';
    const Span host = hostOf(url);
    if (host.n == 0 || host.n >= cap) return false;
    for (size_t i = 0; i < host.n; ++i) out[i] = lc(host.p[i]);
    out[host.n] = '\0';
    return true;
}

bool sameSite(const char* a, const char* b)
{
    char hostA[kSiteHostCap];
    char hostB[kSiteHostCap];
    return urlHost(a, hostA, sizeof(hostA)) && urlHost(b, hostB, sizeof(hostB)) &&
           (withinDomain(hostA, hostB) || withinDomain(hostB, hostA));
}

bool urlForLine(const char* url, size_t room, char* out, size_t cap)
{
    if (!out || cap == 0) return false;
    out[0] = '\0';
    const Span host = hostOf(url);
    if (host.n == 0) return false;
    room = std::min(room, cap - 1);
    const char* scheme = isHttpsUrl(url) ? "" : "http://";
    const size_t schemeLen = std::strlen(scheme);
    const size_t hostEnd = schemeLen + host.n;
    if (hostEnd > room) {
        const size_t fixed = schemeLen + kCutLen;
        const size_t keep = room > fixed ? room - fixed : 0;
        std::snprintf(out, room + 1, "%s%s%.*s", scheme, kCut, static_cast<int>(keep), host.p + host.n - keep);
    } else {
        const char* rest = host.p + host.n;
        const size_t left = room - hostEnd;
        const bool cut = std::strlen(rest) > left;
        const size_t restLen = !cut ? left : (left > kCutLen ? left - kCutLen : 0);
        std::snprintf(out, room + 1, "%s%.*s%.*s%s", scheme, static_cast<int>(host.n), host.p,
                      static_cast<int>(restLen), rest, cut && left >= kCutLen ? kCut : "");
    }
    for (size_t i = 0; i < hostEnd && out[i]; ++i) out[i] = lc(out[i]);
    return true;
}

}  // namespace cdc::browser
