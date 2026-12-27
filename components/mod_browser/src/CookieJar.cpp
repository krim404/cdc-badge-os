#include "CookieJar.h"

#include "BrowserTextUtil.h"

#include <cstring>

namespace cdc::browser {
using namespace util;
namespace {

/// Cut spaces and tabs off both ends of [\p s, \p s + \p n).
void trim(const char*& s, size_t& n)
{
    while (n > 0 && (*s == ' ' || *s == '\t')) { ++s; --n; }
    while (n > 0 && (s[n - 1] == ' ' || s[n - 1] == '\t')) --n;
}

/// Split the next ';'-separated attribute of a Set-Cookie value; trims spaces and tabs.
bool nextAttribute(const char*& p, const char*& name, size_t& nameLen, const char*& value, size_t& valueLen)
{
    while (*p == ';' || *p == ' ' || *p == '\t') ++p;
    if (!*p) return false;
    name = p;
    while (*p && *p != ';' && *p != '=') ++p;
    nameLen = static_cast<size_t>(p - name);
    trim(name, nameLen);
    if (*p == '=') ++p;
    value = p;
    while (*p && *p != ';') ++p;
    valueLen = static_cast<size_t>(p - value);
    trim(value, valueLen);
    return true;
}

}  // namespace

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
    SameSite same = SameSite::Lax;
    const char* an = nullptr;
    const char* av = nullptr;
    size_t al = 0;
    size_t avl = 0;
    while (nextAttribute(p, an, al, av, avl)) {
        if (ieq(an, al, "secure")) {
            secure = true;
        } else if (ieq(an, al, "samesite")) {
            same = ieq(av, avl, "strict") ? SameSite::Strict
                   : ieq(av, avl, "none") ? SameSite::None
                                          : SameSite::Lax;
        }
    }
    if (secure && !fromHttps) return;  // RFC 6265bis: only a secure origin sets a Secure cookie
    if (same == SameSite::None && !secure) return;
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
    slot->sameSite = same;
}

void CookieJar::header(const char* toHost, bool https, bool crossSite, bool isPost, char* out,
                       size_t cap) const
{
    if (!out || cap == 0) return;
    out[0] = '\0';
    if (!toHost || std::strcmp(host, toHost) != 0) return;
    size_t pos = 0;
    for (uint8_t i = 0; i < count; ++i) {
        if (items[i].secure && !https) continue;
        if (crossSite && (items[i].sameSite == SameSite::Strict ||
                          (items[i].sameSite == SameSite::Lax && isPost))) {
            continue;
        }
        const size_t len = std::strlen(items[i].nv);
        const size_t sep = pos ? 2 : 0;
        if (pos + sep + len >= cap) break;
        if (sep) { out[pos++] = ';'; out[pos++] = ' '; }
        std::memcpy(out + pos, items[i].nv, len);
        pos += len;
    }
    out[pos] = '\0';
}

}  // namespace cdc::browser
