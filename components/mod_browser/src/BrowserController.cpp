#include "BrowserController.h"

#include "Bookmarks.h"
#include "BrowserExtractTypes.h"
#include "BrowserPageView.h"
#include "BrowserTextUtil.h"
#include "ContentExtractor.h"
#include "FeedParser.h"
#include "HtmlTokenizer.h"
#include "PageFetcher.h"
#include "SourceSelector.h"
#include "Url.h"

#include "cdc_core/Cp437.h"
#include "cdc_core/ModuleRegistry.h"
#include "cdc_hal/IWifiController.h"
#include "cdc_os_ui/WifiHandlers.h"
#include "cdc_ui/I18n.h"
#include "cdc_ui/ViewStack.h"
#include "cdc_views/ConfirmView.h"
#include "cdc_views/KeyCodes.h"
#include "cdc_views/ListView.h"
#include "cdc_views/MarkdownView.h"
#include "cdc_views/RenderHelpers.h"
#include "cdc_views/T9InputView.h"
#include "cdc_views/ToastView.h"
#include "cdc_log.h"

#include "cdc_core/Raii.h"

#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

#include "esp_attr.h"

#include <atomic>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <mutex>
#include <new>
#include <utility>

namespace cdc::browser {
namespace {

static constexpr const char* TAG = "BROWSER";

static constexpr uint8_t  kMaxHistory = 8;
static constexpr size_t   kRawCap = 60u * 1024u;
static constexpr size_t   kScanCap = 512u * 1024u;
static constexpr size_t   kPostBodyCap = 4u * 1024u;
static constexpr size_t   kFeedBodyCap = 16u * 1024u;  ///< First feed item's body.
static constexpr uint32_t kJobBudgetMs = 30000;        ///< Whole job: every request and redirect.
static constexpr UBaseType_t kWorkerPriority = 5;
static constexpr size_t   kMinUrlLen = 4;
static constexpr size_t   kStatusMsgCap = 96;
static constexpr int      kFirstErrorStatus = 400;
static constexpr int      kNoContentStatus = 204;

// Captive-portal detection probe (HTTP; behind a portal it redirects to the portal).
static constexpr const char* kCaptiveProbeUrl =
    "http://connectivitycheck.gstatic.com/generate_204";

enum class NavMode : uint8_t { Fresh, Forward, Back, Reload };
enum class Job : uint8_t { LoadPage, Captive, Probe, Submit, Source };

// ListItem userData sentinels (distinct from bookmark indices 1..N and the
// nullptr "open webpage" entry).
static constexpr intptr_t kCaptiveItem = 1000;

void cancelFromToast();

/// \brief "Loading" overlay: N (short or long) cancels the running job.
class LoadingToast : public ui::ToastView {
public:
    ui::InputResult onKey(char key) override
    {
        if (key != ui::KEY_NO) return ui::InputResult::IGNORED;
        cancelFromToast();
        return ui::InputResult::CONSUMED;
    }
};

// Views (shared, single-instance).
ui::ListView     s_homeList;
ui::ListView     s_linksList;
ui::ListView     s_pageMenu;
ui::ListView     s_bmMenu;
ui::T9InputView  s_urlInput;
BrowserPageView  s_pageView;
LoadingToast     s_loadingToast;

/// Link and form tables of one page.
struct PageTables {
    cdc::core::PsramUniquePtr<LinkRef>  links;
    cdc::core::PsramUniquePtr<FormSpec> forms;
    uint16_t linkCount = 0;
    uint8_t  formCount = 0;
    uint8_t  formLines = 0;  ///< Form control lines at the end of the display source.
    uint16_t exactFrom = 0;  ///< Links from this index on load their target without source selection.

    bool alloc()
    {
        if (!links) links = cdc::core::psramAlloc<LinkRef>(kMaxLinks);
        if (!forms) forms = cdc::core::psramAlloc<FormSpec>(kMaxForms);
        return links && forms;
    }
    void clear() { linkCount = 0; formCount = 0; formLines = 0; exactFrom = 0; }
    void release()
    {
        links.reset();
        forms.reset();
        clear();
    }
};

// Async job handshake between the UI task and the persistent fetch worker. The UI
// task writes s_job and s_postBody before it notifies the worker; the worker writes
// s_result, s_next, s_raw and s_disp and publishes them with kDone. Only the UI task
// moves the state back to kIdle.
enum : uint8_t { kIdle = 0, kLoading = 1, kDone = 2 };
std::atomic<uint8_t> s_state{kIdle};
std::atomic<bool>    s_cancel{false};   ///< Worker: stop at the next step.
std::atomic<bool>    s_discard{false};  ///< UI: drop the result of the running job.
TaskHandle_t         s_worker = nullptr;

struct JobSpec {
    Job     kind;
    NavMode mode;
    bool    fullMode;
    bool    autoSource;  ///< LoadPage: load the source selectSource() chooses in place of the page.
    size_t  postLen;
    char    url[kUrlCap];
    char    initiator[kUrlCap];  ///< Page whose link or form starts the job; empty for the user.
};

struct JobResult {
    const char* msg;  ///< Non-null: show this message instead of content.
    char        msgBuf[kStatusMsgCap];
    char        finalUrl[kUrlCap];
    char        title[kTitleCap];
    bool        portal;  ///< Probe: a captive portal answered.
};

EXT_RAM_BSS_ATTR JobSpec   s_job;
EXT_RAM_BSS_ATTR JobResult s_result;

/// A navigation request from any task, started by the UI tick.
struct NavRequest {
    bool valid;
    char url[kUrlCap];
};
std::mutex                  s_requestLock;
EXT_RAM_BSS_ATTR NavRequest s_request;

EXT_RAM_BSS_ATTR CookieJar s_jar;  // fetch worker only: session cookies for the captive/login flow
bool s_captiveDetected = false;    // last probe saw a portal -> show the login entry
bool s_fullMode = false;           // full-page view: extraction filter disabled
bool s_heldWifi = false;           // a WiFi hold is taken for the running job

// The fetch worker's stack lives in PSRAM (internal RAM is scarce); its TCB is a
// small internal static. The worker is created once and serves every job.
constexpr size_t kWorkerStackBytes = 24u * 1024u;
EXT_RAM_BSS_ATTR StackType_t s_workerStack[kWorkerStackBytes / sizeof(StackType_t)];
StaticTask_t s_workerTcb;

// Menu item arrays (pointers stored by ListView; must outlive the list).
EXT_RAM_BSS_ATTR ui::ListItem s_homeItems[kMaxBookmarks + 2];
EXT_RAM_BSS_ATTR ui::ListItem s_linkItems[kMaxLinks];
ui::ListItem s_pageMenuItems[7];
ui::ListItem s_bmMenuItems[1];
uint8_t      s_homeCount = 0;

// PSRAM working buffers, allocated on first use and released once the browser is closed.
cdc::core::PsramUniquePtr<char> s_raw;        // extractor UTF-8 output
cdc::core::PsramUniquePtr<char> s_disp;       // CP437 source for MarkdownView
cdc::core::PsramUniquePtr<char> s_labels;     // CP437 link labels
cdc::core::PsramUniquePtr<char> s_postBody;   // urlencoded body for a form submit
cdc::core::PsramUniquePtr<char> s_localHtml;  // retained source of the current local file
PageTables s_page;  // UI task: the page on screen
PageTables s_next;  // fetch worker: the page being loaded, swapped in on success

EXT_RAM_BSS_ATTR char s_curUrl[kUrlCap];
char s_curTitle[kTitleCap] = {0};

EXT_RAM_BSS_ATTR char s_hist[kMaxHistory][kUrlCap];
uint8_t s_histDepth = 0;
uint8_t s_pendingBmIndex = 0;
bool    s_localReturn = false;        // back from a link should restore the local file
char    s_localTitle[kTitleCap] = {0};

void copyStr(char* dst, const char* src, size_t cap)
{
    if (!src) { dst[0] = '\0'; return; }
    size_t n = std::strlen(src);
    if (n >= cap) n = cap - 1;
    std::memcpy(dst, src, n);
    dst[n] = '\0';
}

bool busy() { return s_state.load(std::memory_order_acquire) != kIdle; }

bool ensureBuffers()
{
    if (!s_raw) s_raw = cdc::core::psramAlloc<char>(kRawCap);
    if (!s_disp) s_disp = cdc::core::psramAlloc<char>(kRawCap);
    if (!s_labels) s_labels = cdc::core::psramAlloc<char>(static_cast<size_t>(kMaxLinks) * kLabelCap);
    if (!s_postBody) s_postBody = cdc::core::psramAlloc<char>(kPostBodyCap);
    return s_raw && s_disp && s_labels && s_postBody && s_page.alloc() && s_next.alloc();
}

void releaseBuffers()
{
    s_raw.reset();
    s_disp.reset();
    s_labels.reset();
    s_postBody.reset();
    s_localHtml.reset();
    s_page.release();
    s_next.release();
}

// ---- Display text -----------------------------------------------------------

bool isWhitespaceControl(uint8_t b) { return b >= '\t' && b <= '\r'; }

/**
 * Convert extractor output (UTF-8 with entities, kLinkStart/kLinkEnd markers and
 * '\n' structure when \p structured) to CP437 display text. A byte that is not
 * part of valid UTF-8 is read as ISO-8859-1 (pages without a charset declaration).
 * Page text can produce no control byte, so no marker and no line break: a
 * reference or character that maps to one becomes a space (whitespace) or '?', as
 * does any character without a CP437 glyph. A ']' directly followed by '(' gets a space between, so page text
 * never forms an inline Markdown link. \return Bytes written (\p out NUL-terminated).
 */
size_t toDisplay(const char* in, char* out, size_t cap, bool structured)
{
    if (!out || cap == 0) return 0;
    size_t w = 0;
    char last = 0;
    auto put = [&](uint8_t b) {
        if (b < 0x20 || b == 0x7F) b = isWhitespaceControl(b) ? ' ' : '?';
        const char c = static_cast<char>(b);
        if (c == '(' && last == ']' && w + 1 < cap) out[w++] = ' ';
        if (w + 1 < cap) out[w++] = c;
        last = c;
    };
    const auto* r = reinterpret_cast<const unsigned char*>(in ? in : "");
    while (*r && w + 1 < cap) {
        const char c = static_cast<char>(*r);
        if (structured && (c == kLinkStart || c == kLinkEnd || c == '\n')) {
            out[w++] = c;
            last = c;
            ++r;
            continue;
        }
        if (c == '&') {
            const unsigned char* semi = r + 1;
            while (*semi && *semi != ';' && static_cast<size_t>(semi - r) <= util::kMaxCharRefLen) ++semi;
            if (*semi == ';') {
                char ent[util::kMaxCharRefLen + 3];
                const size_t n = static_cast<size_t>(semi - r) + 1;
                std::memcpy(ent, r, n);
                ent[n] = '\0';
                char dec[sizeof(ent)];
                ui::render::decodeWebText(ent, dec, sizeof(dec), ui::render::DisplayTarget::Cp437);
                if (std::strcmp(dec, ent) != 0) {  // a reference: decoded, or dropped as unmappable
                    if (!dec[0]) put('?');
                    for (const char* d = dec; *d; ++d) put(static_cast<uint8_t>(*d));
                    r = semi + 1;
                    continue;
                }
            }
        }
        const unsigned char lead = *r;
        uint32_t cp = util::utf8Decode(r);
        if (cp == util::kInvalidCp) cp = lead;  // not UTF-8: read the byte as ISO-8859-1
        if (cp < 0x80) {
            put(static_cast<uint8_t>(cp));
        } else {
            const uint8_t b = core::cp437::fromUnicode(cp);
            put(b ? b : '?');
        }
    }
    out[w] = '\0';
    return w;
}

/// Append a CP437 string to the display source at \p pos (kept NUL-terminated).
void putDisp(size_t& pos, const char* s)
{
    char* d = s_disp.get();
    size_t n = std::strlen(s);
    if (pos + n > kRawCap - 1) n = (pos < kRawCap - 1) ? (kRawCap - 1 - pos) : 0;
    std::memcpy(d + pos, s, n);
    pos += n;
    d[pos] = '\0';
}

/// Append \p utf8 (page text) as one display line fragment.
void putDispText(size_t& pos, const char* utf8)
{
    char line[kLabelCap * 2];
    toDisplay(utf8, line, sizeof(line), false);
    putDisp(pos, line);
}

/// Add a link to \p page and its marked text to the display source.
bool appendLink(PageTables& page, size_t& pos, const char* labelUtf8, const char* href)
{
    if (page.linkCount >= kMaxLinks || kRawCap - 1 - pos < kLabelCap * 2 + 8) return false;
    LinkRef& lr = page.links.get()[page.linkCount];
    lr.index = static_cast<uint16_t>(page.linkCount + 1);
    copyStr(lr.label, labelUtf8, sizeof(lr.label));
    copyStr(lr.href, href, sizeof(lr.href));
    ++page.linkCount;
    const char mark[] = {kLinkStart, '\0'};
    const char end[] = {kLinkEnd, '\0'};
    putDisp(pos, "- ");
    putDisp(pos, mark);
    putDispText(pos, labelUtf8);
    putDisp(pos, end);
    putDisp(pos, "\n");
    return true;
}

// ---- Page building ----------------------------------------------------------

/// Parser objects of one load; they live in PSRAM, not on the worker's stack.
struct ParseEngine {
    cdc::core::PsramUniquePtr<uint8_t> exMem;
    cdc::core::PsramUniquePtr<uint8_t> tokMem;
    cdc::core::PsramUniquePtr<uint8_t> feedMem;
    cdc::core::PsramUniquePtr<char>    feedBody;
    ContentExtractor* ex = nullptr;
    HtmlTokenizer*    tok = nullptr;
    FeedParser*       feed = nullptr;
    BodyType          type = BodyType::Other;

    void destroy()
    {
        if (tok) { tok->~HtmlTokenizer(); tok = nullptr; }
        if (ex) { ex->~ContentExtractor(); ex = nullptr; }
        if (feed) { feed->~FeedParser(); feed = nullptr; }
    }

    /// HTML (or plain text) into \p outBuf and the given tables.
    bool makeHtml(const ExtractConfig& cfg, const char* baseUrl, char* outBuf, size_t outCap,
                  LinkRef* links, uint16_t linksCap, FormSpec* forms, uint8_t formsCap)
    {
        destroy();
        if (!exMem) exMem = cdc::core::psramAlloc<uint8_t>(sizeof(ContentExtractor));
        if (!tokMem) tokMem = cdc::core::psramAlloc<uint8_t>(sizeof(HtmlTokenizer));
        if (!exMem || !tokMem) return false;
        ex = new (exMem.get()) ContentExtractor(cfg, baseUrl, outBuf, outCap, links, linksCap, forms,
                                                formsCap);
        tok = new (tokMem.get()) HtmlTokenizer(*ex);
        ex->setTokenizer(tok);
        return true;
    }

    bool makeFeed(const char* baseUrl, LinkRef* links, uint16_t linksCap)
    {
        destroy();
        if (!feedMem) feedMem = cdc::core::psramAlloc<uint8_t>(sizeof(FeedParser));
        if (!feedBody) feedBody = cdc::core::psramAlloc<char>(kFeedBodyCap);
        if (!feedMem || !feedBody) return false;
        feed = new (feedMem.get()) FeedParser(feedBody.get(), kFeedBodyCap, links, linksCap, baseUrl);
        return true;
    }

    ~ParseEngine() { destroy(); }
};

ExtractConfig makeConfig(bool fullMode)
{
    ExtractConfig cfg;
    cfg.keepAll = fullMode;  // full-page view keeps every block
    return cfg;
}

/// Fetch worker: builds the parser for the response once its final URL and type are known.
ByteSink* sinkFor(void* ctx, const char* finalUrl, const char* contentType)
{
    auto* eng = static_cast<ParseEngine*>(ctx);
    copyStr(s_result.finalUrl, finalUrl, kUrlCap);  // stable base for relative links
    eng->type = classifyContentType(contentType);
    switch (eng->type) {
        case BodyType::Html:
        case BodyType::PlainText:
            if (!eng->makeHtml(makeConfig(s_job.fullMode), s_result.finalUrl, s_raw.get(), kRawCap,
                               s_next.links.get(), kMaxLinks, s_next.forms.get(), kMaxForms)) {
                return nullptr;
            }
            eng->tok->setHeaderCharset(contentType);
            if (eng->type == BodyType::PlainText) eng->tok->startPlainText();
            return eng->tok;
        case BodyType::Feed:
            if (!eng->makeFeed(s_result.finalUrl, s_next.links.get(), kMaxLinks)) return nullptr;
            return eng->feed;
        case BodyType::Other:
            break;
    }
    return nullptr;
}

void pickTitle(const HeadSignals& head, const char* url, char* out)
{
    const char* t = head.title[0] ? head.title : (head.ogTitle[0] ? head.ogTitle : url);
    char disp[kTitleCap];
    toDisplay(t, disp, sizeof(disp), false);
    copyStr(out, disp, kTitleCap);
}

/// Encode \p s as application/x-www-form-urlencoded into \p dst.
void appendEnc(char* dst, size_t cap, size_t& pos, const char* s)
{
    static const char* kHex = "0123456789ABCDEF";
    for (; s && *s && pos + 3 < cap; ++s) {
        char c = *s;
        bool unreserved = (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') ||
                          (c >= '0' && c <= '9') || c == '-' || c == '_' || c == '.' || c == '~';
        if (unreserved) {
            dst[pos++] = c;
        } else if (c == ' ') {
            dst[pos++] = '+';
        } else {
            dst[pos++] = '%';
            dst[pos++] = kHex[(c >> 4) & 0xF];
            dst[pos++] = kHex[c & 0xF];
        }
    }
}

/**
 * Append the first form of \p page as interactive CP437 lines to the display
 * source: "[ ]"/"[x]" per checkbox, then a "[>]" submit. \p always forces
 * emission (captive portals); otherwise only accept-style forms (with a
 * checkbox) are shown so a plain search box does not add a stray submit. The
 * lines are always the last of the page; their count is kept in formLines.
 */
void appendFormControls(PageTables& page, size_t& pos, bool always)
{
    page.formLines = 0;
    if (page.formCount == 0) return;
    const FormSpec& f = page.forms.get()[0];
    bool hasCheck = false;
    const FormField* submit = nullptr;
    for (uint8_t i = 0; i < f.fieldCount; ++i) {
        if (f.fields[i].kind == FormField::Kind::Checkbox) hasCheck = true;
        else if (f.fields[i].kind == FormField::Kind::Submit && !submit) submit = &f.fields[i];
    }
    if (!submit) return;
    if (!always && !hasCheck) return;

    auto putLabel = [&](const char* utf8, const char* fallback) {
        putDispText(pos, (utf8 && utf8[0]) ? utf8 : fallback);
    };
    putDisp(pos, "\n\n");
    for (uint8_t i = 0; i < f.fieldCount; ++i) {
        const FormField& fld = f.fields[i];
        if (fld.kind != FormField::Kind::Checkbox) continue;
        putDisp(pos, fld.checked ? "[x] " : "[ ] ");
        putLabel(fld.name, ui::tr("mod_browser.accept"));
        putDisp(pos, "\n");
        ++page.formLines;
    }
    putDisp(pos, "[>] ");
    putLabel(submit->value[0] ? submit->value : submit->name, ui::tr("mod_browser.submit"));
    putDisp(pos, "\n");
    ++page.formLines;
}

/// Offer each alternative source of the page as a link below it.
void appendSources(PageTables& page, size_t& pos, const char* pageUrl, const HeadSignals& head)
{
    SourceDecision src[kMaxSources];
    const uint8_t n = offeredSources(pageUrl, head, src, kMaxSources);
    if (n == 0) return;
    putDisp(pos, "\n\n");
    for (uint8_t i = 0; i < n; ++i) {
        const char* label = ui::tr("mod_browser.src_amp");
        if (src[i].source == Source::TextMirror) label = ui::tr("mod_browser.src_mirror");
        else if (src[i].source == Source::Feed) label = ui::tr("mod_browser.src_feed");
        appendLink(page, pos, label, src[i].fetchUrl);
    }
}

/// Turn finished HTML extraction into the display source of \p page.
/// \return false if nothing readable was found.
bool buildHtmlPage(ParseEngine& eng, PageTables& page, const char* pageUrl, bool captive,
                   bool truncated, char* titleOut)
{
    eng.tok->finish();
    eng.ex->finalize();
    page.linkCount = eng.ex->linkCount();
    page.formCount = eng.ex->formCount();
    pickTitle(eng.ex->head(), pageUrl, titleOut);
    if (eng.ex->kind() == SourceKind::Empty && !(captive && page.formCount)) return false;
    size_t pos = toDisplay(s_raw.get(), s_disp.get(), kRawCap, true);
    if (truncated || eng.ex->truncated()) {
        putDisp(pos, "\n\n");
        putDispText(pos, ui::tr("mod_browser.truncated"));
    }
    page.exactFrom = page.linkCount;
    if (pageUrl[0]) appendSources(page, pos, pageUrl, eng.ex->head());
    appendFormControls(page, pos, captive);
    return true;
}

/// Feed: the item list, then the first item's body.
bool buildFeedPage(ParseEngine& eng, PageTables& page, const char* pageUrl, char* titleOut)
{
    FeedParser& fp = *eng.feed;
    fp.finish();
    if (fp.itemCount() == 0) return false;
    const uint16_t items = fp.listedCount();
    LinkRef* links = page.links.get();
    for (uint16_t i = 0; i < items; ++i) {
        if (!links[i].label[0]) urlHost(links[i].href, links[i].label, sizeof(links[i].label));
    }
    FeedItem first;
    fp.getFirstItem(first);
    const char* title = fp.title()[0] ? fp.title() : (first.title[0] ? first.title : pageUrl);
    char disp[kTitleCap];
    toDisplay(title, disp, sizeof(disp), false);
    copyStr(titleOut, disp, kTitleCap);

    // Item list as extractor-style output (UTF-8): one marked link per line.
    char* raw = s_raw.get();
    size_t len = 0;
    for (uint16_t i = 0; i < items && len + kLabelCap + 8 < kRawCap; ++i) {
        len += static_cast<size_t>(std::snprintf(raw + len, kRawCap - len, "- %c%s%c\n", kLinkStart,
                                                 links[i].label, kLinkEnd));
    }
    if (len + 2 < kRawCap) {
        raw[len++] = '\n';
        raw[len] = '\0';
    }
    uint16_t bodyLinks = 0;
    if (fp.bodyLen() > 0) {
        char* body = eng.feedBody.get();
        if (!eng.makeHtml(makeConfig(true), pageUrl, raw + len, kRawCap - len, links + items,
                          static_cast<uint16_t>(kMaxLinks - items), nullptr, 0)) {
            return false;
        }
        eng.tok->feed(body, std::strlen(body));
        eng.tok->finish();
        eng.ex->finalize();
        bodyLinks = eng.ex->linkCount();
    }
    page.linkCount = static_cast<uint16_t>(items + bodyLinks);
    page.formCount = 0;
    page.formLines = 0;
    page.exactFrom = 0;
    toDisplay(raw, s_disp.get(), kRawCap, true);
    return true;
}

void setStatusMessage(int status)
{
    std::snprintf(s_result.msgBuf, sizeof(s_result.msgBuf), "%s %d", ui::tr("mod_browser.err_status"),
                  status);
    s_result.msg = s_result.msgBuf;
}

bool isRedirectStatus(int status) { return status >= 300 && status < 400; }

/// Fetch worker: load a page (GET, or POST a urlencoded body) into s_next and s_disp.
/// \p captive accepts any status (portals answer 200, 302 or 511) and always shows the form.
/// \p pick, when set, receives selectSource() of a built HTML page.
/// \p site, when set, is the only site redirects may lead to.
/// \return true when the page was built; false with s_result.msg set otherwise.
bool runPageJob(const char* url, bool isPost, const char* body, size_t bodyLen, bool captive,
                const FetchDeadline& deadline, SourceDecision* pick = nullptr, const char* site = nullptr)
{
    const char* initiator = site ? site : s_job.initiator;
    s_result.msg = nullptr;
    s_result.title[0] = '\0';
    s_next.clear();
    ParseEngine eng;
    FetchResult fr = fetchExtract(url, isPost, body, bodyLen, kScanCap, &s_jar, deadline, sinkFor, &eng,
                                  nullptr, 0, nullptr, site, initiator);
    if (fr.finalUrl[0]) copyStr(s_result.finalUrl, fr.finalUrl, kUrlCap);
    if (fr.timedOut) { s_result.msg = ui::tr("mod_browser.err_timeout"); return false; }
    if (fr.insecureRedirect) { s_result.msg = ui::tr("mod_browser.err_insecure"); return false; }
    if (!fr.ok) { s_result.msg = ui::tr("mod_browser.err_net"); return false; }
    if (captive && fr.status == kNoContentStatus) { s_result.msg = ui::tr("mod_browser.connected"); return false; }
    if (!captive && isRedirectStatus(fr.status)) { s_result.msg = ui::tr("mod_browser.err_redirect"); return false; }
    if (!captive && fr.status >= kFirstErrorStatus) { setStatusMessage(fr.status); return false; }
    if (!fr.bodyFed || (!eng.tok && !eng.feed)) { s_result.msg = ui::tr("mod_browser.err_type"); return false; }
    const bool isFeed = eng.type == BodyType::Feed;
    const bool built = isFeed ? buildFeedPage(eng, s_next, s_result.finalUrl, s_result.title)
                              : buildHtmlPage(eng, s_next, s_result.finalUrl, captive, fr.truncated,
                                              s_result.title);
    if (!built) {
        s_result.msg = ui::tr("mod_browser.err_empty");
        return false;
    }
    if (pick && !isFeed) *pick = selectSource(s_result.finalUrl, eng.ex->head(), eng.ex->hasArticle());
    return true;
}

/**
 * Fetch worker: load s_job.url, or with autoSource the source selectSource()
 * chooses for it. A text mirror is known from the URL and replaces the page
 * request; an AMP variant, or the feed of a page without a readable article,
 * is loaded after the page that advertises it, without redirects to another site.
 * When the source fails, the page itself is shown. The result keeps the page's
 * final URL, so history, bookmarks and reload refer to the page.
 */
void runLoadJob(const FetchDeadline& deadline)
{
    const char* url = s_job.url;
    if (!s_job.autoSource) {
        runPageJob(url, false, nullptr, 0, false, deadline);
        return;
    }
    SourceDecision pick;
    if (textMirrorFor(url, pick.fetchUrl, sizeof(pick.fetchUrl))) {
        if (runPageJob(pick.fetchUrl, false, nullptr, 0, false, deadline)) {
            copyStr(s_result.finalUrl, url, kUrlCap);
            return;
        }
        if (deadline.expired()) return;
    }
    if (!runPageJob(url, false, nullptr, 0, false, deadline, &pick)) return;
    // MainExtract: the page is loaded. TextMirror: the mirror was tried first.
    if (pick.source == Source::MainExtract || pick.source == Source::TextMirror ||
        std::strcmp(pick.fetchUrl, s_result.finalUrl) == 0) {
        return;
    }
    char pageUrl[kUrlCap];
    copyStr(pageUrl, s_result.finalUrl, kUrlCap);
    if (!runPageJob(pick.fetchUrl, false, nullptr, 0, false, deadline, nullptr, pageUrl)) {
        if (deadline.expired()) return;
        if (!runPageJob(url, false, nullptr, 0, false, deadline)) return;
    }
    copyStr(s_result.finalUrl, pageUrl, kUrlCap);
}

/// Runs on the fetch worker task. Touches no view-stack/UI state.
void doFetchWork()
{
    s_result.msg = nullptr;
    s_result.finalUrl[0] = '\0';
    s_result.title[0] = '\0';
    s_result.portal = false;
    s_next.clear();
    const FetchDeadline deadline(kJobBudgetMs, &s_cancel);
    switch (s_job.kind) {
        case Job::Probe: {  // captive detection (silent; verdict applied in pollLoad)
            const int st = probe(kCaptiveProbeUrl, deadline);  // plain http: never carries the jar
            s_result.portal = (st > 0 && st != kNoContentStatus);
            return;
        }
        case Job::Submit:
            runPageJob(s_job.url, true, s_postBody.get(), s_job.postLen, false, deadline);
            return;
        case Job::Source: {  // re-fetch the current URL and keep the raw bytes
            size_t rawLen = 0;
            FetchResult fr = fetchExtract(s_job.url, false, nullptr, 0, kScanCap, &s_jar, deadline,
                                          nullptr, nullptr, s_raw.get(), kRawCap, &rawLen);
            if (fr.timedOut) s_result.msg = ui::tr("mod_browser.err_timeout");
            else if (fr.insecureRedirect) s_result.msg = ui::tr("mod_browser.err_insecure");
            else if (!fr.ok) s_result.msg = ui::tr("mod_browser.err_net");
            else if (!fr.bodyFed) s_result.msg = ui::tr("mod_browser.err_type");
            return;
        }
        case Job::Captive:
            s_jar.clear();
            runPageJob(kCaptiveProbeUrl, false, nullptr, 0, true, deadline);
            return;
        case Job::LoadPage:
            runLoadJob(deadline);
            return;
    }
}

void fetchWorker(void*)
{
    for (;;) {
        ulTaskNotifyTake(pdTRUE, portMAX_DELAY);
        doFetchWork();
        s_state.store(kDone, std::memory_order_release);
    }
}

// ---- History and page display -------------------------------------------------

void pushHistory(const char* url)
{
    if (!url || !url[0]) return;
    if (s_histDepth < kMaxHistory) {
        copyStr(s_hist[s_histDepth++], url, kUrlCap);
    } else {
        for (uint8_t i = 1; i < kMaxHistory; ++i) std::memcpy(s_hist[i - 1], s_hist[i], kUrlCap);
        copyStr(s_hist[kMaxHistory - 1], url, kUrlCap);
    }
}

bool popHistory(char* out)
{
    if (s_histDepth == 0) return false;
    copyStr(out, s_hist[--s_histDepth], kUrlCap);
    return true;
}

void applyNav(const char* url, NavMode mode)
{
    if (mode == NavMode::Fresh) {
        s_histDepth = 0;
        s_localReturn = false;
    } else if (mode == NavMode::Forward) {
        if (s_curUrl[0] == '\0') s_localReturn = true;  // leaving a local file via a link
        pushHistory(s_curUrl);
    }
    copyStr(s_curUrl, url, kUrlCap);
}

bool isBrowserView(const ui::IView* v)
{
    return v == &s_pageView || v == &s_linksList || v == &s_pageMenu || v == &s_homeList ||
           v == &s_urlInput || v == &s_bmMenu;
}

bool inStack(const ui::IView* view)
{
    auto& vs = ui::ViewStack::instance();
    for (uint8_t i = 0; i < vs.depth(); ++i) {
        if (vs.at(i) == view) return true;
    }
    return false;
}

void showPageInternal(const char* title, const char* src, size_t len, const char* url)
{
    s_pageView.loadDoc(title, src, len, url, s_page.formLines);
    auto& vs = ui::ViewStack::instance();
    if (vs.current() == &s_pageView) {
        s_pageView.markDirty();
    } else if (inStack(&s_pageView)) {
        vs.popToAnchor(&s_pageView);
        s_pageView.markDirty();
    } else {
        vs.push(&s_pageView);
    }
}

/// Show \p msg as the page; the previous page's links and forms are gone.
void showMessage(const char* msg)
{
    static char s_msgBuf[256];
    std::snprintf(s_msgBuf, sizeof(s_msgBuf), "%s", msg ? msg : "");
    s_page.clear();
    showPageInternal(ui::tr("mod_browser.title"), s_msgBuf, std::strlen(s_msgBuf), s_curUrl);
}

// Forward decls (referenced before their definitions).
void startCaptive();
void refreshHome();
void initHomeList();
void maybePromptCaptive();

// Render the retained local HTML file (no network) as an interactive page.
void renderLocalPage()
{
    if (busy() || !s_localHtml || !s_localHtml.get()[0] || !ensureBuffers()) return;
    s_fullMode = false;
    s_next.clear();
    ParseEngine eng;
    if (!eng.makeHtml(makeConfig(false), "", s_raw.get(), kRawCap, s_next.links.get(), kMaxLinks,
                      s_next.forms.get(), kMaxForms)) {
        return;
    }
    eng.tok->feed(s_localHtml.get(), std::strlen(s_localHtml.get()));
    char title[kTitleCap];
    if (!buildHtmlPage(eng, s_next, "", false, false, title)) {
        s_disp.get()[0] = '\0';
        s_next.clear();
    }
    std::swap(s_page, s_next);
    s_curUrl[0] = '\0';  // local file: no URL
    copyStr(s_curTitle, s_localTitle, kTitleCap);
    showPageInternal(s_curTitle, s_disp.get(), std::strlen(s_disp.get()), "");
}

// ---- Jobs ---------------------------------------------------------------------

void releaseWifiHold()
{
    if (!s_heldWifi) return;
    ui::WifiHandlers::instance().release();
    s_heldWifi = false;
}

/// Finish a job that could not start (UI task).
void failStart(Job job, const char* url, NavMode mode, const char* msg)
{
    releaseWifiHold();
    ui::ViewStack::instance().removeModal(&s_loadingToast);
    s_state.store(kIdle, std::memory_order_release);
    if (job == Job::Probe) return;
    applyNav(url, mode);
    showMessage(msg);
}

/// Begin an async job on the UI task: optionally show the "loading" toast and wake the worker.
/// \p initiator is the page whose link or form starts the job, null for the user.
void startJob(Job job, const char* url, NavMode mode, bool modal, bool autoSource = false,
              const char* initiator = nullptr)
{
    uint8_t expected = kIdle;
    if (!s_state.compare_exchange_strong(expected, kLoading, std::memory_order_acq_rel)) return;
    if (!url || std::strlen(url) >= kUrlCap) url = "";
    if (job != Job::Probe && job != Job::Captive && !isWebUrl(url)) {
        failStart(job, url, mode, ui::tr("mod_browser.err_url"));
        return;
    }
    if (!ensureBuffers()) {
        failStart(job, url, mode, ui::tr("mod_browser.err_mem"));
        return;
    }
    auto* wifi = hal::getWifiControllerInstance();
    if (!wifi || !wifi->isConnected()) {
        failStart(job, url, mode, ui::tr("mod_browser.offline"));
        return;
    }
    // A page job holds WiFi up; the short background probe does not.
    if (job != Job::Probe) {
        if (!ui::WifiHandlers::instance().acquire()) {
            failStart(job, url, mode, ui::tr("mod_browser.offline"));
            return;
        }
        s_heldWifi = true;
    }
    s_job.kind = job;
    s_job.mode = mode;
    s_job.fullMode = s_fullMode;
    s_job.autoSource = autoSource;
    copyStr(s_job.url, url, kUrlCap);
    copyStr(s_job.initiator, initiator ? initiator : "", kUrlCap);
    s_cancel.store(false, std::memory_order_relaxed);
    s_discard.store(false, std::memory_order_relaxed);
    if (!s_worker) {
        s_worker = xTaskCreateStatic(fetchWorker, "browser_fetch",
                                     sizeof(s_workerStack) / sizeof(StackType_t), nullptr,
                                     kWorkerPriority, s_workerStack, &s_workerTcb);
    }
    if (!s_worker) {
        failStart(job, url, mode, ui::tr("mod_browser.err_mem"));
        return;
    }
    if (modal) {
        s_loadingToast.init(ui::tr("mod_browser.loading"), ui::ToastView::Icon::TASK, 0, false);
        ui::ViewStack::instance().showModal(&s_loadingToast);
    }
    xTaskNotifyGive(s_worker);
}

/// \p exact loads \p url itself; otherwise the chosen source replaces it outside full-page mode.
void startLoad(const char* url, NavMode mode, bool exact = false, const char* initiator = nullptr)
{
    if (mode != NavMode::Reload) s_fullMode = false;  // a fresh navigation resets full-page mode
    startJob(Job::LoadPage, url, mode, true, !exact && !s_fullMode, initiator);
}

/// Apply a finished page job to the screen (UI task).
void completePage()
{
    const Job job = s_job.kind;
    const char* url = s_result.finalUrl[0] ? s_result.finalUrl : s_job.url;
    if (job == Job::Source) {  // raw HTML in s_raw -> CP437 (no entity decode) -> plain view
        if (s_result.msg) {
            showMessage(s_result.msg);
            return;
        }
        size_t n = std::strlen(s_raw.get());
        if (n >= kRawCap) n = kRawCap - 1;
        std::memcpy(s_disp.get(), s_raw.get(), n);
        s_disp.get()[n] = '\0';
        ui::render::utf8ToCp437Inplace(s_disp.get());
        ui::showPlainText(s_curTitle[0] ? s_curTitle : ui::tr("mod_browser.title"), s_disp.get(),
                          std::strlen(s_disp.get()));
        return;
    }
    applyNav(url, s_job.mode);
    if (s_result.msg) {
        showMessage(s_result.msg);
        return;
    }
    std::swap(s_page, s_next);
    copyStr(s_curTitle, s_result.title, kTitleCap);
    showPageInternal(s_curTitle, s_disp.get(), std::strlen(s_disp.get()), s_curUrl);
}

/// Start a queued navigation request once no job runs (UI task).
void takeRequest()
{
    NavRequest req;
    {
        std::lock_guard<std::mutex> lock(s_requestLock);
        if (!s_request.valid) return;
        if (busy()) {
            // A background probe gives way to a page the user asked for.
            if (s_job.kind == Job::Probe) {
                s_cancel.store(true, std::memory_order_release);
                s_discard.store(true, std::memory_order_release);
            }
            return;
        }
        req = s_request;
        s_request.valid = false;
    }
    if (core::ModuleRegistry::instance().isLocked()) return;
    auto& vs = ui::ViewStack::instance();
    if (vs.current() == &s_pageView) {
        startLoad(req.url, NavMode::Forward);
        return;
    }
    if (inStack(&s_homeList)) {
        vs.popToAnchor(&s_homeList);
    } else {
        initHomeList();
        vs.push(&s_homeList);
    }
    startLoad(req.url, NavMode::Fresh);
}

/// Release the working buffers once the browser is closed and no job runs.
void releaseIfClosed()
{
    if (!s_raw || busy()) return;
    auto& vs = ui::ViewStack::instance();
    for (uint8_t i = 0; i < vs.depth(); ++i) {
        if (isBrowserView(vs.at(i))) return;
    }
    releaseBuffers();
}

// Runs on the UI task (module onTick). Completes a finished job.
void pollLoad()
{
    if (s_state.load(std::memory_order_acquire) != kDone) return;
    releaseWifiHold();
    const bool discard = s_discard.exchange(false, std::memory_order_acq_rel);
    if (!discard) {
        if (s_job.kind == Job::Probe) {
            const bool was = s_captiveDetected;
            s_captiveDetected = s_result.portal;
            if (ui::ViewStack::instance().current() == &s_homeList) refreshHome();
            if (s_captiveDetected && !was) maybePromptCaptive();  // freshly detected -> ask to log in
        } else {
            ui::ViewStack::instance().removeModal(&s_loadingToast);
            // Only into an open browser: never over the lock screen or another app.
            if (isBrowserView(ui::ViewStack::instance().current())) completePage();
        }
    }
    s_state.store(kIdle, std::memory_order_release);
}

// ---- URL entry -----------------------------------------------------------

void onUrlEntered(const char* text)
{
    if (!text || std::strlen(text) < kMinUrlLen) return;
    bool onPage = (ui::ViewStack::instance().current() == &s_pageView);
    startLoad(text, onPage ? NavMode::Forward : NavMode::Fresh);
}

void openWebpagePrompt()
{
    s_urlInput.init(ui::tr("mod_browser.open_webpage"), "https://", 255);
    s_urlInput.setOnSave(onUrlEntered);
    ui::ViewStack::instance().push(&s_urlInput);
}

// ---- Home / bookmarks list ------------------------------------------------

void buildHomeItems()
{
    uint8_t n = 0;
    s_homeItems[n++] = {ui::tr("mod_browser.open_webpage"), 0, false, nullptr};
    if (s_captiveDetected) {  // only when a captive portal was detected
        s_homeItems[n++] = {ui::tr("mod_browser.captive_login"), 0, false,
                            reinterpret_cast<void*>(kCaptiveItem)};
    }
    auto& bm = Bookmarks::instance();
    for (uint8_t i = 0; i < bm.count() && n < kMaxBookmarks + 2; ++i) {
        s_homeItems[n++] = {bm.at(i).label, 0, false,
                            reinterpret_cast<void*>(static_cast<intptr_t>(i + 1))};
    }
    s_homeCount = n;
}

void refreshHome()
{
    buildHomeItems();
    s_homeList.preservePosition();
    s_homeList.init(ui::tr("mod_browser.title"), s_homeItems, s_homeCount);
    s_homeList.markDirty();
}

void onHomeSelect(uint16_t, void* ud)
{
    if (ud == nullptr) {
        openWebpagePrompt();
        return;
    }
    intptr_t v = reinterpret_cast<intptr_t>(ud);
    if (v == kCaptiveItem) {
        startCaptive();
        return;
    }
    uint8_t bi = static_cast<uint8_t>(v - 1);
    auto& bm = Bookmarks::instance();
    if (bi < bm.count()) startLoad(bm.at(bi).url, NavMode::Fresh);
}

void onBmMenuSelect(uint16_t, void*)
{
    const bool removed = Bookmarks::instance().removeAt(s_pendingBmIndex);
    ui::ViewStack::instance().pop();  // close the delete menu
    refreshHome();
    if (!removed) ui::showToastError(ui::tr("core.plugin_confirm_failed"));
}

void onHomeMenu(uint16_t, void*)
{
    const ui::ListItem* sel = s_homeList.getSelectedItem();
    // "Open webpage" and "Captive portal login" are no bookmarks, nothing to delete.
    if (!sel || sel->userData == nullptr || reinterpret_cast<intptr_t>(sel->userData) == kCaptiveItem) {
        return;
    }
    s_pendingBmIndex = static_cast<uint8_t>(reinterpret_cast<intptr_t>(sel->userData) - 1);
    s_bmMenuItems[0] = {ui::tr("mod_browser.delete_bookmark"), 0, false, nullptr};
    s_bmMenu.init(ui::tr("mod_browser.bookmark"), s_bmMenuItems, 1);
    s_bmMenu.setOnSelect(onBmMenuSelect);
    ui::ViewStack::instance().push(&s_bmMenu);
}

// ---- Links list -----------------------------------------------------------

void onLinkSelect(uint16_t, void* ud)
{
    uint16_t li = static_cast<uint16_t>(reinterpret_cast<intptr_t>(ud));
    if (busy() || li >= s_page.linkCount) return;
    ui::ViewStack::instance().pop();  // close the links list -> back to page
    browserFollowLink(li);
}

// ---- Form fill / submit ---------------------------------------------------

/// Submit the first form of the page: POST the body, or GET the action with it as query.
void submitForm()
{
    if (busy() || s_page.formCount == 0 || !s_postBody) return;
    const FormSpec& f = s_page.forms.get()[0];
    char* body = s_postBody.get();
    size_t pos = 0;
    bool first = true;
    bool submitUsed = false;
    for (uint8_t i = 0; i < f.fieldCount; ++i) {
        const FormField& fld = f.fields[i];
        const char* val = fld.value;
        bool include = false;
        if (fld.kind == FormField::Kind::Hidden) {
            include = (fld.name[0] != 0);
        } else if (fld.kind == FormField::Kind::Checkbox) {
            include = fld.checked && fld.name[0];
            if (!fld.value[0]) val = "on";
        } else {  // Submit: include only the first named submit button
            include = (!submitUsed && fld.name[0]);
            if (include) submitUsed = true;
        }
        if (!include) continue;
        if (!first && pos + 1 < kPostBodyCap) body[pos++] = '&';
        first = false;
        appendEnc(body, kPostBodyCap, pos, fld.name);
        if (pos + 1 < kPostBodyCap) body[pos++] = '=';
        appendEnc(body, kPostBodyCap, pos, val);
    }
    body[pos < kPostBodyCap ? pos : kPostBodyCap - 1] = '\0';
    if (f.post) {
        s_job.postLen = pos;
        startJob(Job::Submit, f.action, NavMode::Forward, true, false, s_curUrl);  // submitted inline
        return;
    }
    // GET: the form data replaces the query of the action (HTML Living Standard, "mutate action URL").
    char target[kUrlCap];
    size_t base = std::strcspn(f.action, "?#");
    const int w = std::snprintf(target, sizeof(target), "%.*s?%s", static_cast<int>(base), f.action, body);
    if (w < 0 || static_cast<size_t>(w) >= sizeof(target)) {
        applyNav(f.action, NavMode::Forward);
        showMessage(ui::tr("mod_browser.err_url"));
        return;
    }
    startLoad(target, NavMode::Forward, false, s_curUrl);
}

void startCaptive() { startJob(Job::Captive, kCaptiveProbeUrl, NavMode::Fresh, true); }

void startProbe() { startJob(Job::Probe, kCaptiveProbeUrl, NavMode::Fresh, false); }

// View the current page's raw HTML source (re-fetches the URL).
void startSource()
{
    if (s_curUrl[0]) startJob(Job::Source, s_curUrl, NavMode::Reload, true);
}

// Toggle the readable/full extraction mode and reload the current page in place.
void toggleFullPage()
{
    if (!s_curUrl[0] || busy()) return;
    s_fullMode = !s_fullMode;
    startLoad(s_curUrl, NavMode::Reload);
}

// Y on the captive prompt: load the portal page from the browser home.
void onCaptiveYes(void*)
{
    auto& vs = ui::ViewStack::instance();  // the confirm modal already hid itself
    if (inStack(&s_homeList)) {
        vs.popToAnchor(&s_homeList);
    } else {
        initHomeList();
        vs.push(&s_homeList);
    }
    startCaptive();
}

// Ask whether to log in to a freshly-detected captive portal. Only on the browser
// home, never while a modal is up or the device is locked.
void maybePromptCaptive()
{
    auto& vs = ui::ViewStack::instance();
    if (vs.hasModal() || vs.current() != &s_homeList || core::ModuleRegistry::instance().isLocked()) {
        return;
    }
    ui::showConfirm(ui::tr("mod_browser.captive_prompt"), onCaptiveYes, nullptr,
                    ui::ConfirmView::Icon::QUESTION, nullptr);
}

// ---- Page context menu ----------------------------------------------------

void bookmarkCurrent()
{
    if (s_curUrl[0] && !Bookmarks::instance().add(s_curUrl, s_curTitle)) {
        ui::showToastError(ui::tr("core.plugin_confirm_failed"));
    }
}

void onPageMenuSelect(uint16_t, void* ud)
{
    int action = static_cast<int>(reinterpret_cast<intptr_t>(ud));
    ui::ViewStack::instance().pop();  // close the context menu -> back to page
    switch (action) {
        case 2: browserOpenLinks(); break;
        case 3: bookmarkCurrent(); break;
        case 7: startSource(); break;
        case 8: toggleFullPage(); break;
        default: break;
    }
}

void cancelFromToast() { browserCancel(); }

void initHomeList()
{
    buildHomeItems();
    s_homeList.init(ui::tr("mod_browser.title"), s_homeItems, s_homeCount);
    s_homeList.setOnSelect(onHomeSelect);
    s_homeList.setOnMenu(onHomeMenu);
}

}  // namespace

// ---- Public hooks ---------------------------------------------------------

ui::IView* browserEntryView()
{
    initHomeList();
    startProbe();  // check for a captive portal on every opening; refreshes the list when done
    return &s_homeList;
}

void browserOpenUrl(const char* url)
{
    if (!url) return;
    const size_t n = std::strlen(url);
    if (n < kMinUrlLen || n >= kUrlCap) return;
    std::lock_guard<std::mutex> lock(s_requestLock);
    std::memcpy(s_request.url, url, n + 1);
    s_request.valid = true;
}

void browserOpenLinks()
{
    if (busy() || !s_labels) return;
    uint16_t cap = s_page.linkCount < kMaxLinks ? s_page.linkCount : kMaxLinks;
    for (uint16_t i = 0; i < cap; ++i) {
        char* lab = s_labels.get() + static_cast<size_t>(i) * kLabelCap;
        toDisplay(s_page.links.get()[i].label, lab, kLabelCap, false);
        s_linkItems[i] = {lab, 0, false, reinterpret_cast<void*>(static_cast<intptr_t>(i))};
    }
    s_linksList.init(ui::tr("mod_browser.links"), s_linkItems, cap);
    s_linksList.setOnSelect(onLinkSelect);
    s_linksList.setEmptyText(ui::tr("mod_browser.no_links"));
    ui::ViewStack::instance().push(&s_linksList);
}

void browserOpenPageMenu()
{
    uint8_t n = 0;
    s_pageMenuItems[n++] = {ui::tr("mod_browser.links"), 0, false,
                            reinterpret_cast<void*>(static_cast<intptr_t>(2))};
    // Source / full-page / bookmark need a real URL; a local file has none.
    if (s_curUrl[0]) {
        s_pageMenuItems[n++] = {ui::tr("mod_browser.view_source"), 0, false,
                                reinterpret_cast<void*>(static_cast<intptr_t>(7))};
        s_pageMenuItems[n++] = {s_fullMode ? ui::tr("mod_browser.view_readable")
                                           : ui::tr("mod_browser.view_full"),
                                0, false, reinterpret_cast<void*>(static_cast<intptr_t>(8))};
        if (!Bookmarks::instance().contains(s_curUrl)) {
            s_pageMenuItems[n++] = {ui::tr("mod_browser.bookmark"), 0, false,
                                    reinterpret_cast<void*>(static_cast<intptr_t>(3))};
        }
    }
    s_pageMenu.init(ui::tr("mod_browser.menu"), s_pageMenuItems, n);
    s_pageMenu.setOnSelect(onPageMenuSelect);
    ui::ViewStack::instance().push(&s_pageMenu);
}

bool browserHistoryBack()
{
    if (busy()) return true;  // the loading toast owns the keys; nothing to do meanwhile
    char prev[kUrlCap];
    if (popHistory(prev)) {
        startLoad(prev, NavMode::Back);
        return true;
    }
    if (s_localReturn) {  // came from a local file via a link -> restore it
        s_localReturn = false;
        renderLocalPage();
        return true;
    }
    return false;
}

uint16_t browserLinkCount() { return s_page.linkCount; }

bool browserLinkInfo(uint16_t idx, char* labelOut, size_t labelCap, char* hrefOut, size_t hrefCap)
{
    if (busy() || idx >= s_page.linkCount || !s_page.links) return false;
    const LinkRef& lr = s_page.links.get()[idx];
    if (labelOut && labelCap) toDisplay(lr.label, labelOut, labelCap, false);
    if (hrefOut && hrefCap) toDisplay(lr.href, hrefOut, hrefCap, false);
    return true;
}

bool browserFormAction(char* out, size_t cap)
{
    if (!out || cap == 0 || busy() || s_page.formCount == 0) return false;
    toDisplay(s_page.forms.get()[0].action, out, cap, false);
    return true;
}

void browserFollowLink(uint16_t idx)
{
    if (busy() || idx >= s_page.linkCount || !s_page.links) return;
    char href[kUrlCap];
    copyStr(href, s_page.links.get()[idx].href, kUrlCap);
    startLoad(href, NavMode::Forward, idx >= s_page.exactFrom, s_curUrl);
}

void browserSetFormCheckbox(uint16_t ordinal, bool checked)
{
    if (busy() || !s_page.forms || s_page.formCount == 0) return;
    FormSpec& f = s_page.forms.get()[0];
    uint16_t k = 0;
    for (uint8_t i = 0; i < f.fieldCount; ++i) {
        if (f.fields[i].kind != FormField::Kind::Checkbox) continue;
        if (k == ordinal) { f.fields[i].checked = checked; return; }
        ++k;
    }
}

void browserSubmitForm() { submitForm(); }

void exitBrowser()
{
    // Pop every browser-owned view, returning to wherever we were entered from
    // (the Tools menu, or the file explorer for a local HTML file).
    auto& vs = ui::ViewStack::instance();
    browserCancel();
    while (isBrowserView(vs.current()) && vs.pop()) {
    }
    releaseIfClosed();
}

void browserPoll()
{
    pollLoad();
    takeRequest();
    releaseIfClosed();
}

void browserCancel()
{
    ui::ViewStack::instance().removeModal(&s_loadingToast);
    {
        std::lock_guard<std::mutex> lock(s_requestLock);
        s_request.valid = false;
    }
    if (!busy()) return;
    s_cancel.store(true, std::memory_order_release);
    s_discard.store(true, std::memory_order_release);
}

void browserShowLocalHtml(const char* title, const char* html, size_t len)
{
    if (!html) return;
    if (busy()) return;  // a fetch owns the buffers
    if (!ensureBuffers()) return;
    if (!s_localHtml) s_localHtml = cdc::core::psramAlloc<char>(kRawCap);
    if (!s_localHtml) return;
    size_t n = len < kRawCap - 1 ? len : kRawCap - 1;
    std::memcpy(s_localHtml.get(), html, n);
    s_localHtml.get()[n] = '\0';
    toDisplay(title ? title : "", s_localTitle, sizeof(s_localTitle), false);
    s_histDepth = 0;  // fresh local session
    s_localReturn = false;
    renderLocalPage();
}

}  // namespace cdc::browser
