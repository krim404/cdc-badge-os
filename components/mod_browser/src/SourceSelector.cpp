#include "SourceSelector.h"

#include "BrowserTextUtil.h"
#include "Url.h"

#include <cstdio>
#include <cstring>

namespace cdc::browser {
namespace {

struct Mirror {
    const char* host;
    const char* mirror;
};

constexpr Mirror kTextMirrorMap[] = {
    {"cnn.com", "lite.cnn.com"},
    {"www.cnn.com", "lite.cnn.com"},
    {"npr.org", "text.npr.org"},
    {"www.npr.org", "text.npr.org"},
};

constexpr size_t kHostCap = 128;

/// Offset in \p url where the path begins (after scheme and authority).
size_t pathOffset(const char* url)
{
    const char* schemeEnd = std::strstr(url, "://");
    const char* e = schemeEnd ? schemeEnd + 3 : url;
    while (*e && *e != '/' && *e != '?' && *e != '#') ++e;
    return static_cast<size_t>(e - url);
}

bool add(const char* requestUrl, Source kind, const char* url, SourceDecision* out, uint8_t cap,
         uint8_t& n)
{
    if (!url || !url[0] || n >= cap) return false;
    if (requestUrl && std::strcmp(url, requestUrl) == 0) return false;
    out[n].source = kind;
    std::snprintf(out[n].fetchUrl, sizeof(out[n].fetchUrl), "%s", url);
    ++n;
    return true;
}

/// Whether \p host is \p domain or a subdomain of it.
bool withinDomain(const char* host, const char* domain)
{
    const size_t hostLen = std::strlen(host);
    const size_t domainLen = std::strlen(domain);
    if (hostLen < domainLen || std::strcmp(host + hostLen - domainLen, domain) != 0) return false;
    return hostLen == domainLen || host[hostLen - domainLen - 1] == '.';
}

/// Whether both URLs have the same host or the host of one is a subdomain of the other's.
bool sameSite(const char* a, const char* b)
{
    char hostA[kHostCap];
    char hostB[kHostCap];
    return urlHost(a, hostA, sizeof(hostA)) && urlHost(b, hostB, sizeof(hostB)) &&
           (withinDomain(hostA, hostB) || withinDomain(hostB, hostA));
}

/// Whether \p url may replace the page \p requestUrl unasked: advertised, on
/// the site of the page, and https for an https page.
bool replacesPage(const char* requestUrl, const char* url)
{
    return url[0] && (!isHttpsUrl(requestUrl) || isHttpsUrl(url)) && sameSite(requestUrl, url);
}

}  // namespace

bool textMirrorFor(const char* requestUrl, char* out, size_t cap)
{
    if (!requestUrl || !out || cap == 0) return false;
    char host[kHostCap];
    if (!util::istartsWith(requestUrl, "http") || !urlHost(requestUrl, host, sizeof(host))) {
        return false;
    }
    for (const Mirror& m : kTextMirrorMap) {
        if (std::strcmp(host, m.host) == 0) {
            const int w = std::snprintf(out, cap, "https://%s%s", m.mirror, requestUrl + pathOffset(requestUrl));
            return w > 0 && static_cast<size_t>(w) < cap;
        }
    }
    return false;
}

SourceDecision selectSource(const char* requestUrl, const HeadSignals& head, bool hasArticle)
{
    SourceDecision d;
    if (textMirrorFor(requestUrl, d.fetchUrl, sizeof(d.fetchUrl))) {
        d.source = Source::TextMirror;
        return d;
    }
    if (!hasArticle && replacesPage(requestUrl, head.feedUrl)) {
        d.source = Source::Feed;
        std::snprintf(d.fetchUrl, sizeof(d.fetchUrl), "%s", head.feedUrl);
        return d;
    }
    if (replacesPage(requestUrl, head.amphtml)) {
        d.source = Source::Amp;
        std::snprintf(d.fetchUrl, sizeof(d.fetchUrl), "%s", head.amphtml);
        return d;
    }
    const char* u = head.canonical[0] ? head.canonical : requestUrl;
    std::snprintf(d.fetchUrl, sizeof(d.fetchUrl), "%s", u ? u : "");
    return d;
}

uint8_t offeredSources(const char* requestUrl, const HeadSignals& head, SourceDecision* out,
                       uint8_t cap)
{
    uint8_t n = 0;
    if (!out) return 0;
    char mirror[kUrlCap];
    if (textMirrorFor(requestUrl, mirror, sizeof(mirror))) {
        add(requestUrl, Source::TextMirror, mirror, out, cap, n);
    }
    add(requestUrl, Source::Feed, head.feedUrl, out, cap, n);
    add(requestUrl, Source::Amp, head.amphtml, out, cap, n);
    return n;
}

}  // namespace cdc::browser
