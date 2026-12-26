// Host unit tests for the browser engine: HTML tokenizer, jusText-lite content
// extractor, URL resolution (RFC 3986), RSS/Atom feed parser, and source selector.
// Run with: pio test -e native

#include <unity.h>

#include <cstring>
#include <string>

#include "../../../components/mod_browser/src/Url.cpp"
#include "../../../components/mod_browser/src/HtmlTokenizer.cpp"
#include "../../../components/mod_browser/src/ContentExtractor.cpp"
#include "../../../components/mod_browser/src/FeedParser.cpp"
#include "../../../components/mod_browser/src/SourceSelector.cpp"

using namespace cdc::browser;

void setUp(void) {}
void tearDown(void) {}

// ---------------------------------------------------------------------------
// Tokenizer
// ---------------------------------------------------------------------------

namespace {
struct RecSink : TokenSink {
    std::string log;
    void onStartTag(const char* n, uint16_t l, const AttrList&, bool) override {
        log += "S:" + std::string(n, l) + ";";
    }
    void onEndTag(const char* n, uint16_t l) override { log += "E:" + std::string(n, l) + ";"; }
    void onText(const char* t, size_t l) override { log += "T:" + std::string(t, l) + ";"; }
};

std::string tokenize(const char* html, size_t chunk) {
    RecSink s;
    HtmlTokenizer tok(s);
    size_t n = std::strlen(html);
    if (chunk == 0) {
        tok.feed(html, n);
    } else {
        for (size_t i = 0; i < n; i += chunk) {
            size_t c = (i + chunk <= n) ? chunk : (n - i);
            tok.feed(html + i, c);
        }
    }
    tok.finish();
    return s.log;
}
}  // namespace

void test_tokenizer_basic(void) {
    std::string log = tokenize("<p>Hello <b>world</b></p>", 0);
    TEST_ASSERT_NOT_NULL(std::strstr(log.c_str(), "S:p;"));
    TEST_ASSERT_NOT_NULL(std::strstr(log.c_str(), "S:b;"));
    TEST_ASSERT_NOT_NULL(std::strstr(log.c_str(), "E:b;"));
    TEST_ASSERT_NOT_NULL(std::strstr(log.c_str(), "E:p;"));
    TEST_ASSERT_NOT_NULL(std::strstr(log.c_str(), "T:world;"));
}

void test_tokenizer_script_suppressed(void) {
    // The '<p>' inside the script must NOT be tokenized as a start tag.
    std::string log = tokenize("<script>var x = '<p>inner</p>';</script><p>hi</p>", 0);
    TEST_ASSERT_NOT_NULL(std::strstr(log.c_str(), "S:script;"));
    TEST_ASSERT_NOT_NULL(std::strstr(log.c_str(), "E:script;"));
    // Exactly one real <p> start (the one after the script).
    const char* first = std::strstr(log.c_str(), "S:p;");
    TEST_ASSERT_NOT_NULL(first);
    TEST_ASSERT_NULL(std::strstr(first + 1, "S:p;"));
    TEST_ASSERT_NULL(std::strstr(log.c_str(), "inner"));
}

void test_tokenizer_split_chunk_invariance(void) {
    const char* html =
        "<div class=\"x\"><a href=\"/y\">link</a> text &amp; more</div><!-- c --><span>z</span>";
    TEST_ASSERT_EQUAL_STRING(tokenize(html, 0).c_str(), tokenize(html, 1).c_str());
    TEST_ASSERT_EQUAL_STRING(tokenize(html, 0).c_str(), tokenize(html, 3).c_str());
}

void test_tokenizer_malformed_no_crash(void) {
    // Unbalanced and mis-nested tags must not crash or hang.
    std::string log = tokenize("<div><b>bad</div></p><i>x", 0);
    TEST_ASSERT_NOT_NULL(std::strstr(log.c_str(), "T:bad;"));
    TEST_ASSERT_NOT_NULL(std::strstr(log.c_str(), "T:x;"));
}

void test_tokenizer_comment_with_gt(void) {
    // A comment containing '>' must be fully skipped.
    std::string log = tokenize("a<!-- b > c -->d<p>e</p>", 0);
    TEST_ASSERT_NULL(std::strstr(log.c_str(), "T: b > c "));
    TEST_ASSERT_NOT_NULL(std::strstr(log.c_str(), "S:p;"));
    TEST_ASSERT_NOT_NULL(std::strstr(log.c_str(), "T:e;"));
}

// ---------------------------------------------------------------------------
// Content extractor
// ---------------------------------------------------------------------------

namespace {
struct Extract {
    std::string out;
    HeadSignals head;
    uint16_t links = 0;
    SourceKind kind = SourceKind::Empty;
    bool article = false;
    LinkRef linkArr[kMaxLinks];
};

void runExtract(const char* html, const char* base, Extract& r) {
    static char outBuf[70000];
    ExtractConfig cfg;
    ContentExtractor ex(cfg, base, outBuf, sizeof(outBuf), r.linkArr, kMaxLinks);
    HtmlTokenizer tok(ex);
    ex.setTokenizer(&tok);
    tok.feed(html, std::strlen(html));
    tok.finish();
    ex.finalize();
    r.out = std::string(outBuf, ex.sourceLen());
    r.head = ex.head();
    r.links = ex.linkCount();
    r.kind = ex.kind();
    r.article = ex.hasArticle();
}
}  // namespace

void test_extract_article_drops_chrome(void) {
    const char* html =
        "<html><head><title>My Article</title></head><body>"
        "<nav><a href=\"/home\">Home</a> <a href=\"/x\">Contact</a></nav>"
        "<article><h1>My Article</h1>"
        "<p>This is the first paragraph of the article body with more than enough prose "
        "to clear the length threshold so the extractor keeps it as real content.</p>"
        "<p>See <a href=\"/related\">related story</a> for the second paragraph which also "
        "carries a fair amount of genuine text and should be retained as content.</p>"
        "</article>"
        "<footer><a href=\"/tos\">Terms</a></footer></body></html>";
    Extract r;
    runExtract(html, "https://example.com/page", r);
    TEST_ASSERT_EQUAL(SourceKind::MainExtract, r.kind);
    TEST_ASSERT_NOT_NULL(std::strstr(r.out.c_str(), "first paragraph"));
    TEST_ASSERT_NOT_NULL(std::strstr(r.out.c_str(), "second paragraph"));
    TEST_ASSERT_NOT_NULL(std::strstr(r.out.c_str(), "# My Article"));
    TEST_ASSERT_NULL(std::strstr(r.out.c_str(), "Contact"));  // nav dropped
    TEST_ASSERT_NULL(std::strstr(r.out.c_str(), "Terms"));    // footer dropped
    // The article link was collected and resolved absolute.
    TEST_ASSERT_TRUE(r.links >= 1);
    bool found = false;
    for (uint16_t i = 0; i < r.links; ++i) {
        if (std::strcmp(r.linkArr[i].href, "https://example.com/related") == 0) found = true;
    }
    TEST_ASSERT_TRUE(found);
    // The link label is kept inline (delimited by the hidden link markers).
    TEST_ASSERT_NOT_NULL(std::strstr(r.out.c_str(), "related story"));
    TEST_ASSERT_NOT_NULL(std::strstr(r.out.c_str(), "\x10"));  // link-start delimiter present
}

void test_extract_links_match_markers(void) {
    // A link-dense block that is NOT inside <nav> gets dropped by link density.
    // The links it carried must be discarded too, so every collected link keeps a
    // matching kLinkStart/kLinkEnd pair in the rendered text (in-view selection
    // can find it).
    const char* html =
        "<html><body>"
        "<article><p>Real article paragraph with plenty of genuine prose text so "
        "this block is comfortably kept as the main content by the extractor here.</p>"
        "<p>Body two also has a real inline <a href=\"/inline\">inline link</a> and "
        "enough surrounding prose text to remain classified as readable content.</p>"
        "</article>"
        "<div><a href=\"/m1\">Menu One</a> <a href=\"/m2\">Menu Two</a> "
        "<a href=\"/m3\">Menu Three</a></div>"
        "</body></html>";
    Extract r;
    runExtract(html, "https://example.com/page", r);
    // Only the in-content link survives; the link-dense menu block is dropped.
    TEST_ASSERT_EQUAL_UINT16(1, r.links);
    TEST_ASSERT_EQUAL_STRING("https://example.com/inline", r.linkArr[0].href);
    TEST_ASSERT_NULL(std::strstr(r.out.c_str(), "Menu One"));
    TEST_ASSERT_NOT_NULL(std::strstr(r.out.c_str(), "inline link"));  // kept link label
}

void test_extract_keepall(void) {
    // Full-page mode (keepAll) keeps the link-dense menu block, so its links survive.
    const char* html =
        "<html><body>"
        "<article><p>Real article paragraph with plenty of genuine prose text so "
        "this block is comfortably kept as the main content by the extractor here.</p></article>"
        "<div><a href=\"/m1\">Menu One</a> <a href=\"/m2\">Menu Two</a></div>"
        "</body></html>";
    static char outBuf[70000];
    LinkRef links[kMaxLinks];
    ExtractConfig cfg;
    cfg.keepAll = true;
    ContentExtractor ex(cfg, "https://example.com/page", outBuf, sizeof(outBuf), links, kMaxLinks);
    HtmlTokenizer tok(ex);
    ex.setTokenizer(&tok);
    tok.feed(html, std::strlen(html));
    tok.finish();
    ex.finalize();
    TEST_ASSERT_EQUAL_UINT16(2, ex.linkCount());
    TEST_ASSERT_NOT_NULL(std::strstr(outBuf, "Menu One"));
}

void test_extract_head_signals(void) {
    const char* html =
        "<html><head><title>T</title>"
        "<meta property=\"og:title\" content=\"OG T\">"
        "<meta property=\"og:description\" content=\"OG D\">"
        "<meta name=\"description\" content=\"Meta D\">"
        "<link rel=\"canonical\" href=\"/canon\">"
        "<link rel=\"amphtml\" href=\"/amp\">"
        "<link rel=\"alternate\" type=\"application/rss+xml\" href=\"/feed.xml\">"
        "</head><body><p>x</p></body></html>";
    Extract r;
    runExtract(html, "https://example.com/page", r);
    TEST_ASSERT_EQUAL_STRING("T", r.head.title);
    TEST_ASSERT_EQUAL_STRING("OG T", r.head.ogTitle);
    TEST_ASSERT_EQUAL_STRING("OG D", r.head.ogDescription);
    TEST_ASSERT_EQUAL_STRING("Meta D", r.head.metaDescription);
    TEST_ASSERT_EQUAL_STRING("https://example.com/canon", r.head.canonical);
    TEST_ASSERT_EQUAL_STRING("https://example.com/amp", r.head.amphtml);
    TEST_ASSERT_EQUAL_STRING("https://example.com/feed.xml", r.head.feedUrl);
}

void test_extract_og_fallback(void) {
    const char* html =
        "<html><head><title>SPA</title>"
        "<meta property=\"og:title\" content=\"SPA Title\">"
        "<meta property=\"og:description\" content=\"SPA description text here.\">"
        "</head><body><div id=\"root\"></div><script>app()</script></body></html>";
    Extract r;
    runExtract(html, "https://example.com/", r);
    TEST_ASSERT_EQUAL(SourceKind::OgCard, r.kind);
    TEST_ASSERT_NOT_NULL(std::strstr(r.out.c_str(), "SPA Title"));
    TEST_ASSERT_NOT_NULL(std::strstr(r.out.c_str(), "SPA description"));
}

void test_extract_empty(void) {
    const char* html = "<html><head></head><body><div></div></body></html>";
    Extract r;
    runExtract(html, "https://example.com/", r);
    TEST_ASSERT_EQUAL(SourceKind::Empty, r.kind);
}

// ---------------------------------------------------------------------------
// Feed parser
// ---------------------------------------------------------------------------

namespace {
void runFeed(const char* xml, FeedItem& item, uint16_t& count, size_t& bodyLen,
             std::string& body) {
    static char bodyBuf[16000];
    FeedParser fp(bodyBuf, sizeof(bodyBuf));
    fp.feed(xml, std::strlen(xml));
    fp.finish();
    fp.getFirstItem(item);
    count = fp.itemCount();
    bodyLen = fp.bodyLen();
    body = std::string(bodyBuf, fp.bodyLen());
}
}  // namespace

void test_feed_rss_fulltext(void) {
    const char* xml =
        "<?xml version=\"1.0\"?><rss version=\"2.0\"><channel><title>Feed</title>"
        "<item><title>Item One</title><link>https://ex.com/1</link>"
        "<description>Summary text</description>"
        "<content:encoded><![CDATA[<p>Full body content here.</p>]]></content:encoded></item>"
        "<item><title>Item Two</title><link>https://ex.com/2</link></item>"
        "</channel></rss>";
    FeedItem item;
    uint16_t count;
    size_t bodyLen;
    std::string body;
    runFeed(xml, item, count, bodyLen, body);
    TEST_ASSERT_EQUAL_UINT16(2, count);
    TEST_ASSERT_EQUAL_STRING("Item One", item.title);
    TEST_ASSERT_EQUAL_STRING("https://ex.com/1", item.link);
    TEST_ASSERT_TRUE(item.fullText);
    TEST_ASSERT_NOT_NULL(std::strstr(body.c_str(), "Full body content here."));
}

void test_feed_atom(void) {
    const char* xml =
        "<?xml version=\"1.0\"?><feed xmlns=\"http://www.w3.org/2005/Atom\"><title>AF</title>"
        "<entry><title>Atom Item</title><link href=\"https://ex.com/a1\" rel=\"alternate\"/>"
        "<content type=\"html\">Atom body text</content></entry></feed>";
    FeedItem item;
    uint16_t count;
    size_t bodyLen;
    std::string body;
    runFeed(xml, item, count, bodyLen, body);
    TEST_ASSERT_EQUAL_UINT16(1, count);
    TEST_ASSERT_EQUAL_STRING("Atom Item", item.title);
    TEST_ASSERT_EQUAL_STRING("https://ex.com/a1", item.link);
    TEST_ASSERT_TRUE(item.fullText);
    TEST_ASSERT_NOT_NULL(std::strstr(body.c_str(), "Atom body text"));
}

void test_feed_summary_only(void) {
    const char* xml =
        "<rss><channel><item><title>S</title><link>https://ex.com/s</link>"
        "<description>Only summary</description></item></channel></rss>";
    FeedItem item;
    uint16_t count;
    size_t bodyLen;
    std::string body;
    runFeed(xml, item, count, bodyLen, body);
    TEST_ASSERT_EQUAL_UINT16(1, count);
    TEST_ASSERT_FALSE(item.fullText);
    TEST_ASSERT_NOT_NULL(std::strstr(body.c_str(), "Only summary"));
}

// ---------------------------------------------------------------------------
// Source selector
// ---------------------------------------------------------------------------

void test_selector_feed(void) {
    HeadSignals h;
    std::strcpy(h.feedUrl, "https://ex.com/feed");
    SourceDecision d[kMaxSources];
    TEST_ASSERT_EQUAL_UINT8(1, offeredSources("https://blog.example.org/post", h, d, kMaxSources));
    TEST_ASSERT_EQUAL(Source::Feed, d[0].source);
    TEST_ASSERT_EQUAL_STRING("https://ex.com/feed", d[0].fetchUrl);
}

void test_selector_amp(void) {
    HeadSignals h;
    std::strcpy(h.amphtml, "https://ex.com/amp");
    SourceDecision d[kMaxSources];
    TEST_ASSERT_EQUAL_UINT8(1, offeredSources("https://blog.example.org/post", h, d, kMaxSources));
    TEST_ASSERT_EQUAL(Source::Amp, d[0].source);
    TEST_ASSERT_EQUAL_STRING("https://ex.com/amp", d[0].fetchUrl);
}

void test_selector_order_and_self(void) {
    // Lightest first (feed before AMP); a source that is the page itself is not offered.
    HeadSignals h;
    std::strcpy(h.feedUrl, "https://ex.com/feed");
    std::strcpy(h.amphtml, "https://ex.com/amp");
    SourceDecision d[kMaxSources];
    TEST_ASSERT_EQUAL_UINT8(2, offeredSources("https://ex.com/post", h, d, kMaxSources));
    TEST_ASSERT_EQUAL(Source::Feed, d[0].source);
    TEST_ASSERT_EQUAL(Source::Amp, d[1].source);
    TEST_ASSERT_EQUAL_UINT8(1, offeredSources("https://ex.com/amp", h, d, kMaxSources));
    TEST_ASSERT_EQUAL_UINT8(0, offeredSources("https://ex.com/post", HeadSignals{}, d, kMaxSources));
}

void test_select_source_order(void) {
    // Text mirror, then feed (only without a readable article), then AMP, then the main page.
    HeadSignals h;
    std::strcpy(h.feedUrl, "https://www.cnn.com/feed");
    std::strcpy(h.amphtml, "https://www.cnn.com/amp");
    std::strcpy(h.canonical, "https://www.cnn.com/canon");
    for (bool article : {false, true}) {
        SourceDecision d = selectSource("https://www.cnn.com/2026/story.html", h, article);
        TEST_ASSERT_EQUAL(Source::TextMirror, d.source);
        TEST_ASSERT_EQUAL_STRING("https://lite.cnn.com/2026/story.html", d.fetchUrl);
    }
    SourceDecision d = selectSource("https://m.www.cnn.com/", h, false);
    TEST_ASSERT_EQUAL(Source::Feed, d.source);
    TEST_ASSERT_EQUAL_STRING("https://www.cnn.com/feed", d.fetchUrl);
    d = selectSource("https://m.www.cnn.com/post", h, true);
    TEST_ASSERT_EQUAL(Source::Amp, d.source);
    TEST_ASSERT_EQUAL_STRING("https://www.cnn.com/amp", d.fetchUrl);
    h.feedUrl[0] = '\0';
    d = selectSource("https://m.www.cnn.com/", h, false);
    TEST_ASSERT_EQUAL(Source::Amp, d.source);
    TEST_ASSERT_EQUAL_STRING("https://www.cnn.com/amp", d.fetchUrl);
}

void test_select_source_never_leaves_https(void) {
    HeadSignals h;
    std::strcpy(h.feedUrl, "http://ex.com/feed");
    std::strcpy(h.amphtml, "http://ex.com/amp");
    TEST_ASSERT_EQUAL(Source::MainExtract, selectSource("https://ex.com/", h, false).source);
    TEST_ASSERT_EQUAL(Source::Feed, selectSource("http://ex.com/", h, false).source);
    SourceDecision d[kMaxSources];
    TEST_ASSERT_EQUAL_UINT8(2, offeredSources("https://ex.com/", h, d, kMaxSources));
}

void test_select_source_stays_on_the_site(void) {
    // Same host, or one a subdomain of the other; every other source stays a link.
    const struct { const char* page; const char* source; bool automatic; } cases[] = {
        {"http://ex.com/", "http://EX.com:8080/amp", true},
        {"http://ex.com/", "http://amp.ex.com/", true},
        {"http://www.ex.com/", "http://ex.com/amp", true},
        {"http://www.ex.com/", "http://amp.ex.com/", false},
        {"http://ex.com/", "http://evilex.com/", false},
        {"http://ex.com/", "http://ex.com.evil.org/", false},
        {"http://ex.com/", "http://ex.com@192.168.1.1/", false},
        {"http://ex.com/", "http://192.168.1.1/reboot", false},
    };
    for (const auto& c : cases) {
        TEST_ASSERT_EQUAL_MESSAGE(c.automatic, sameSite(c.page, c.source), c.source);
        HeadSignals h;
        std::strcpy(h.amphtml, c.source);
        TEST_ASSERT_EQUAL_MESSAGE(c.automatic ? Source::Amp : Source::MainExtract,
                                  selectSource(c.page, h, true).source, c.source);
        SourceDecision d[kMaxSources];
        TEST_ASSERT_EQUAL_UINT8(1, offeredSources(c.page, h, d, kMaxSources));
    }
}

void test_select_source_feed_only_without_article(void) {
    // An article page that advertises its site feed stays the page; the feed stays a link.
    const char* article =
        "<html><head><title>Story</title>"
        "<link rel=\"alternate\" type=\"application/rss+xml\" href=\"/feed\"></head><body>"
        "<nav><a href=\"/\">Home</a> <a href=\"/world\">World</a></nav>"
        "<article><h1>Story</h1>"
        "<p>The first paragraph of the story carries a long run of genuine prose, well past "
        "the length a teaser line on an index page would have, so the extractor sees article "
        "text here and keeps it as the main content of the page, the way a real news "
        "story reads from its first line to its last.</p>"
        "</article></body></html>";
    // A home page: section headings, link lists and short teasers, no long prose block.
    const char* home =
        "<html><head><title>Example News</title>"
        "<link rel=\"alternate\" type=\"application/rss+xml\" href=\"/feed\"></head><body>"
        "<main><h2>Top stories</h2>"
        "<ul><li><a href=\"/a\">First headline of the day</a></li>"
        "<li><a href=\"/b\">Second headline of the day</a></li></ul>"
        "<p>A short teaser line about the first story.</p>"
        "<h2>World news and analysis</h2>"
        "<p>Another short teaser line, still well below the long-block length.</p>"
        "</main></body></html>";

    Extract a;
    runExtract(article, "https://news.example/story", a);
    TEST_ASSERT_TRUE(a.article);
    TEST_ASSERT_EQUAL_STRING("https://news.example/feed", a.head.feedUrl);
    SourceDecision d = selectSource("https://news.example/story", a.head, a.article);
    TEST_ASSERT_EQUAL(Source::MainExtract, d.source);
    SourceDecision offered[kMaxSources];
    TEST_ASSERT_EQUAL_UINT8(1, offeredSources("https://news.example/story", a.head, offered, kMaxSources));
    TEST_ASSERT_EQUAL(Source::Feed, offered[0].source);

    Extract h;
    runExtract(home, "https://news.example/", h);
    TEST_ASSERT_FALSE(h.article);
    TEST_ASSERT_EQUAL(SourceKind::MainExtract, h.kind);  // headings and teasers are still shown
    d = selectSource("https://news.example/", h.head, h.article);
    TEST_ASSERT_EQUAL(Source::Feed, d.source);
    TEST_ASSERT_EQUAL_STRING("https://news.example/feed", d.fetchUrl);
}

void test_select_source_main_page(void) {
    // Without a lighter source: the canonical URL when advertised, else the request URL.
    HeadSignals h;
    std::strcpy(h.canonical, "https://ex.com/canon");
    SourceDecision d = selectSource("https://blog.example.org/post", h, true);
    TEST_ASSERT_EQUAL(Source::MainExtract, d.source);
    TEST_ASSERT_EQUAL_STRING("https://ex.com/canon", d.fetchUrl);
    d = selectSource("https://blog.example.org/post", HeadSignals{}, false);
    TEST_ASSERT_EQUAL(Source::MainExtract, d.source);
    TEST_ASSERT_EQUAL_STRING("https://blog.example.org/post", d.fetchUrl);
}

void test_selector_text_mirror(void) {
    HeadSignals h;
    SourceDecision d[kMaxSources];
    TEST_ASSERT_EQUAL_UINT8(
        1, offeredSources("https://www.cnn.com/2026/06/18/story/index.html", h, d, kMaxSources));
    TEST_ASSERT_EQUAL(Source::TextMirror, d[0].source);
    TEST_ASSERT_EQUAL_STRING("https://lite.cnn.com/2026/06/18/story/index.html", d[0].fetchUrl);
}

// ---------------------------------------------------------------------------
// Form capture
// ---------------------------------------------------------------------------

namespace {
struct ExtractF {
    uint8_t  forms = 0;
    LinkRef  linkArr[kMaxLinks];
    FormSpec formArr[kMaxForms];
};

void runExtractForms(const char* html, const char* base, ExtractF& r) {
    static char outBuf[70000];
    ExtractConfig cfg;
    ContentExtractor ex(cfg, base, outBuf, sizeof(outBuf), r.linkArr, kMaxLinks, r.formArr,
                        kMaxForms);
    HtmlTokenizer tok(ex);
    ex.setTokenizer(&tok);
    tok.feed(html, std::strlen(html));
    tok.finish();
    ex.finalize();
    r.forms = ex.formCount();
}
}  // namespace

void test_form_capture_hidden_checkbox_submit(void) {
    const char* html =
        "<html><body><p>x</p>"
        "<form method=\"post\" action=\"/login\">"
        "<input type=\"hidden\" name=\"sid\" value=\"abc123\">"
        "<input type=\"checkbox\" name=\"agree\" value=\"yes\">"
        "<input type=\"submit\" name=\"action\" value=\"Connect\">"
        "</form></body></html>";
    ExtractF r;
    runExtractForms(html, "http://1.2.3.4/portal", r);
    TEST_ASSERT_EQUAL_UINT8(1, r.forms);
    const FormSpec& f = r.formArr[0];
    TEST_ASSERT_TRUE(f.post);
    TEST_ASSERT_EQUAL_STRING("http://1.2.3.4/login", f.action);
    TEST_ASSERT_EQUAL_UINT8(3, f.fieldCount);
    TEST_ASSERT_EQUAL_INT((int)FormField::Kind::Hidden, (int)f.fields[0].kind);
    TEST_ASSERT_EQUAL_STRING("sid", f.fields[0].name);
    TEST_ASSERT_EQUAL_STRING("abc123", f.fields[0].value);
    TEST_ASSERT_EQUAL_INT((int)FormField::Kind::Checkbox, (int)f.fields[1].kind);
    TEST_ASSERT_EQUAL_STRING("agree", f.fields[1].name);
    TEST_ASSERT_FALSE(f.fields[1].checked);
    TEST_ASSERT_EQUAL_INT((int)FormField::Kind::Submit, (int)f.fields[2].kind);
}

void test_form_checkbox_checked_and_button(void) {
    const char* html =
        "<form action=\"https://gw/connect\">"
        "<input type='checkbox' name='tos' checked>"
        "<button type='submit'>I agree</button>"
        "</form>";
    ExtractF r;
    runExtractForms(html, "http://gw/", r);
    TEST_ASSERT_EQUAL_UINT8(1, r.forms);
    const FormSpec& f = r.formArr[0];
    TEST_ASSERT_FALSE(f.post);  // method defaults to GET
    TEST_ASSERT_EQUAL_STRING("https://gw/connect", f.action);
    TEST_ASSERT_EQUAL_UINT8(2, f.fieldCount);
    TEST_ASSERT_EQUAL_INT((int)FormField::Kind::Checkbox, (int)f.fields[0].kind);
    TEST_ASSERT_TRUE(f.fields[0].checked);
    TEST_ASSERT_EQUAL_INT((int)FormField::Kind::Submit, (int)f.fields[1].kind);
}


// ---------------------------------------------------------------------------
// Tokenizer edge cases (HTML Living Standard behaviour the reader relies on)
// ---------------------------------------------------------------------------

void test_tokenizer_empty_comments(void) {
    std::string log = tokenize("<!-->a<!--->b<p>c</p>", 0);
    TEST_ASSERT_NOT_NULL(std::strstr(log.c_str(), "T:a;"));
    TEST_ASSERT_NOT_NULL(std::strstr(log.c_str(), "T:b;"));
    TEST_ASSERT_NOT_NULL(std::strstr(log.c_str(), "T:c;"));
}

void test_tokenizer_script_self_closing_is_raw(void) {
    std::string log = tokenize("<script src=a.js />var s='<p>no</p>';</script><p>yes</p>", 0);
    TEST_ASSERT_NULL(std::strstr(log.c_str(), "no"));
    TEST_ASSERT_NOT_NULL(std::strstr(log.c_str(), "T:yes;"));
}

void test_tokenizer_cdata_and_doctype_subset(void) {
    std::string log = tokenize("<!DOCTYPE html [ <!ENTITY a \"b\"> ]><![CDATA[ x > y ]]]><p>z</p>", 1);
    TEST_ASSERT_NULL(std::strstr(log.c_str(), "]>"));
    TEST_ASSERT_NOT_NULL(std::strstr(log.c_str(), " x > y ]"));
    TEST_ASSERT_NOT_NULL(std::strstr(log.c_str(), "T:z;"));
}

void test_tokenizer_unclosed_quote_is_bounded(void) {
    std::string tail(2000, 'q');
    std::string html = "<a title=\"oops href=/x>" + tail + "><p>kept</p>";
    std::string log = tokenize(html.c_str(), 0);
    TEST_ASSERT_NOT_NULL(std::strstr(log.c_str(), "T:kept;"));
}

namespace {
struct AttrSink : TokenSink {
    std::string href;
    bool found = false;
    void onStartTag(const char* n, uint16_t l, const AttrList& a, bool) override {
        if (std::string(n, l) != "a") return;
        char buf[64];
        found = a.copy("href", buf, sizeof(buf));
        href = buf;
    }
    void onEndTag(const char*, uint16_t) override {}
    void onText(const char*, size_t) override {}
};
}  // namespace

void test_tokenizer_attributes(void) {
    std::string many;
    for (int i = 0; i < 100; ++i) many += "x" + std::to_string(i) + "=1 ";
    std::string html = "<a " + many + "href=/late>t</a>";
    AttrSink s1;
    HtmlTokenizer t1(s1);
    t1.feed(html.c_str(), html.size());
    TEST_ASSERT_TRUE(s1.found);
    TEST_ASSERT_EQUAL_STRING("/late", s1.href.c_str());

    AttrSink s2;  // first of duplicate attributes counts; a valueless attribute is empty
    HtmlTokenizer t2(s2);
    const char* dup = "<a href=/first href=/second>d</a><a href>e</a>";
    t2.feed(dup, std::strlen(dup));
    TEST_ASSERT_TRUE(s2.found);
    TEST_ASSERT_EQUAL_STRING("", s2.href.c_str());
    AttrSink s3;
    HtmlTokenizer t3(s3);
    t3.feed(dup, 30);
    TEST_ASSERT_EQUAL_STRING("/first", s3.href.c_str());
}

void test_tokenizer_latin1(void) {
    const char* latin = "<p>Gr\xFC\xDF" "e</p>";
    RecSink a;
    HtmlTokenizer ta(a);
    ta.setHeaderCharset("text/html; charset=ISO-8859-1");
    ta.feed(latin, std::strlen(latin));
    ta.finish();
    TEST_ASSERT_NOT_NULL(std::strstr(a.log.c_str(), "Gr\xC3\xBC\xC3\x9F" "e"));

    // A meta declaration applies unless the header named a charset.
    std::string meta = "<meta charset=\"windows-1252\"><p>K\xF6ln " + std::string(100, 'k') + "</p>";
    Extract r;
    runExtract(meta.c_str(), "https://example.com/", r);
    TEST_ASSERT_NOT_NULL(std::strstr(r.out.c_str(), "K\xC3\xB6ln"));
    RecSink b;
    HtmlTokenizer tb(b);
    tb.setHeaderCharset("text/html; charset=utf-8");
    tb.declareMetaCharset("latin1", 6);
    tb.feed("\xC3\xB6", 2);
    tb.finish();
    TEST_ASSERT_NOT_NULL(std::strstr(b.log.c_str(), "T:\xC3\xB6;"));
}

// ---------------------------------------------------------------------------
// Extractor: link table and markers stay in step with hostile page text
// ---------------------------------------------------------------------------

namespace {
size_t countByte(const std::string& s, char c) {
    size_t n = 0;
    for (char x : s) n += (x == c);
    return n;
}
}  // namespace

void test_extract_markers_unforgeable(void) {
    std::string p(120, 'w');
    std::string html = "<article><p>" + p + " raw\x10x\x11y\x12 and <a href=\"/one\">ONE</a> "
                       "<a href=\"mailto:a@b.c\">mail</a> <a href=\"javascript:x()\">js</a> "
                       "<a href=\"/two?a=1&amp;b=2\">TWO</a></p></article>";
    Extract r;
    runExtract(html.c_str(), "https://site.example/dir/page?x=1", r);
    TEST_ASSERT_EQUAL_UINT16(2, r.links);
    TEST_ASSERT_EQUAL_STRING("https://site.example/one", r.linkArr[0].href);
    TEST_ASSERT_EQUAL_STRING("https://site.example/two?a=1&b=2", r.linkArr[1].href);
    TEST_ASSERT_EQUAL(2u, countByte(r.out, kLinkStart));
    TEST_ASSERT_EQUAL(2u, countByte(r.out, kLinkEnd));
    TEST_ASSERT_EQUAL(0u, countByte(r.out, '\x12'));
}

void test_extract_markers_at_full_block(void) {
    // A link that starts when the block buffer is (nearly) full is dropped with its marker.
    for (size_t fill : {8189u, 8190u, 8191u, 8192u, 9000u}) {
        std::string html = "<p>" + std::string(fill, 'a') + "<a href=\"/x\">L</a> <a href=\"/y\">M</a></p>";
        Extract r;
        runExtract(html.c_str(), "https://e.example/", r);
        TEST_ASSERT_EQUAL(static_cast<size_t>(r.links), countByte(r.out, kLinkStart));
    }
}

void test_extract_output_cap_keeps_links_in_step(void) {
    // Output smaller than the page: whole blocks are dropped together with their links.
    std::string html;
    for (int i = 0; i < 40; ++i) {
        html += "<p>" + std::string(150, 'b') + " <a href=\"/l" + std::to_string(i) + "\">L</a></p>";
    }
    static char out[2048];
    LinkRef links[kMaxLinks];
    ExtractConfig cfg;
    ContentExtractor ex(cfg, "https://e.example/", out, sizeof(out), links, kMaxLinks);
    HtmlTokenizer tok(ex);
    ex.setTokenizer(&tok);
    tok.feed(html.c_str(), html.size());
    tok.finish();
    ex.finalize();
    TEST_ASSERT_TRUE(ex.truncated());
    TEST_ASSERT_EQUAL(static_cast<size_t>(ex.linkCount()), countByte(std::string(out), kLinkStart));
}

// ---------------------------------------------------------------------------
// URL resolution: RFC 3986 section 5.4 examples
// ---------------------------------------------------------------------------

namespace {
std::string resolve(const char* base, const char* ref) {
    char out[kUrlCap];
    return resolveUrl(base, ref, out, sizeof(out)) ? std::string(out) : std::string("<none>");
}
}  // namespace

void test_url_rfc3986_examples(void) {
    const char* base = "http://a/b/c/d;p?q";
    const char* cases[][2] = {
        {"g", "http://a/b/c/g"},          {"./g", "http://a/b/c/g"},
        {"g/", "http://a/b/c/g/"},        {"/g", "http://a/g"},
        {"//g", "http://g"},              {"?y", "http://a/b/c/d;p?y"},
        {"g?y", "http://a/b/c/g?y"},      {"#s", "http://a/b/c/d;p?q#s"},
        {"g#s", "http://a/b/c/g#s"},      {"g?y#s", "http://a/b/c/g?y#s"},
        {";x", "http://a/b/c/;x"},        {"g;x", "http://a/b/c/g;x"},
        {"g;x?y#s", "http://a/b/c/g;x?y#s"}, {"", "http://a/b/c/d;p?q"},
        {".", "http://a/b/c/"},           {"./", "http://a/b/c/"},
        {"..", "http://a/b/"},            {"../", "http://a/b/"},
        {"../g", "http://a/b/g"},         {"../..", "http://a/"},
        {"../../", "http://a/"},          {"../../g", "http://a/g"},
        {"../../../g", "http://a/g"},     {"../../../../g", "http://a/g"},
        {"/./g", "http://a/g"},           {"/../g", "http://a/g"},
        {"g.", "http://a/b/c/g."},        {".g", "http://a/b/c/.g"},
        {"g..", "http://a/b/c/g.."},      {"..g", "http://a/b/c/..g"},
        {"./../g", "http://a/b/g"},       {"./g/.", "http://a/b/c/g/"},
        {"g/./h", "http://a/b/c/g/h"},    {"g/../h", "http://a/b/c/h"},
        {"g;x=1/./y", "http://a/b/c/g;x=1/y"}, {"g;x=1/../y", "http://a/b/c/y"},
        {"g?y/./x", "http://a/b/c/g?y/./x"},   {"g?y/../x", "http://a/b/c/g?y/../x"},
        {"g#s/./x", "http://a/b/c/g#s/./x"},   {"g#s/../x", "http://a/b/c/g#s/../x"},
        {"http:g", "<none>"},             {"HTTPS://Other.example/x", "https://Other.example/x"},
    };
    for (auto& c : cases) {
        TEST_ASSERT_EQUAL_STRING_MESSAGE(c[1], resolve(base, c[0]).c_str(), c[0]);
    }
}

void test_url_schemes_and_limits(void) {
    const char* base = "https://site.example/a/b?q=1";
    TEST_ASSERT_EQUAL_STRING("<none>", resolve(base, "mailto:a@b.c").c_str());
    TEST_ASSERT_EQUAL_STRING("<none>", resolve(base, "javascript:alert(1)").c_str());
    TEST_ASSERT_EQUAL_STRING("<none>", resolve(base, "data:text/html,x").c_str());
    TEST_ASSERT_EQUAL_STRING("https://site.example/a/go?next=http://other/x",
                             resolve(base, "go?next=http://other/x").c_str());
    TEST_ASSERT_EQUAL_STRING("https://site.example/a/x", resolve(base, "  x\t\n ").c_str());
    // Character references belong to HTML attributes; a header value keeps them as text.
    TEST_ASSERT_EQUAL_STRING("https://site.example/&#47;other.example/",
                             resolve(base, "/&#47;other.example/").c_str());
    // A local document has no base: only absolute web URLs resolve.
    TEST_ASSERT_EQUAL_STRING("<none>", resolve("", "page2.html").c_str());
    TEST_ASSERT_EQUAL_STRING("http://h.example/p", resolve("", "http://h.example/p").c_str());
    // Too long for the URL buffer: rejected, never cut.
    std::string longRef = "/" + std::string(kUrlCap, 'x');
    TEST_ASSERT_EQUAL_STRING("<none>", resolve(base, longRef.c_str()).c_str());

    char host[16];
    TEST_ASSERT_TRUE(urlHost("https://User@Ex.Example:8443/p", host, sizeof(host)));
    TEST_ASSERT_EQUAL_STRING("ex.example", host);
    TEST_ASSERT_TRUE(urlHost("http://[2001:db8::1]:80/", host, sizeof(host)));
    TEST_ASSERT_EQUAL_STRING("[2001:db8::1]", host);
    TEST_ASSERT_FALSE(urlHost("http://a-very-long-host.example/", host, sizeof(host)));
}

void test_url_for_line_keeps_the_host_end(void) {
    char out[32];
    auto line = [&](const char* url, size_t room) {
        urlForLine(url, room, out, sizeof(out));
        return out;
    };
    TEST_ASSERT_EQUAL_STRING("ex.example/a?b", line("https://Ex.Example/a?b", 19));
    TEST_ASSERT_EQUAL_STRING("ex.example/long-p..", line("https://ex.example/long-path/x", 19));
    TEST_ASSERT_EQUAL_STRING("ex.example", line("https://ex.example/long-path/x", 11));
    TEST_ASSERT_EQUAL_STRING("http://ex.example/", line("http://ex.example/", 19));
    TEST_ASSERT_EQUAL_STRING("evil.example/", line("https://www.bank.example@evil.example/", 19));
    TEST_ASSERT_EQUAL_STRING("..om.attacker.example", line("https://www.bank.com.attacker.example/notice", 21));
    TEST_ASSERT_EQUAL_STRING("http://..acker.example", line("http://www.bank.com.attacker.example/", 22));
    TEST_ASSERT_FALSE(urlForLine("notes.html", 19, out, sizeof(out)));
}

// ---------------------------------------------------------------------------
// Feed parser: hostile input
// ---------------------------------------------------------------------------

void test_feed_items_and_unterminated(void) {
    // No closing elements at all: the parser ends and reports the open item.
    const char* xml =
        "<rss><channel><title>News &amp; more</title>"
        "<item><title>A</title><link>/a?x=1&amp;y=2</link></item>"
        "<item><title>B</title><link !href=\"x\"/><link>https://ex.com/b</link>"
        "<item><title>C</title><link>https://ex.com/c";
    static char body[64];
    LinkRef items[kMaxLinks];
    FeedParser fp(body, sizeof(body), items, kMaxLinks, "https://ex.com/feed.xml");
    fp.feed(xml, std::strlen(xml));
    fp.finish();
    TEST_ASSERT_EQUAL_UINT32(3, fp.itemCount());
    TEST_ASSERT_EQUAL_UINT16(3, fp.listedCount());
    TEST_ASSERT_EQUAL_STRING("News &amp; more", fp.title());
    TEST_ASSERT_EQUAL_STRING("https://ex.com/a?x=1&y=2", items[0].href);
    TEST_ASSERT_EQUAL_STRING("B", items[1].label);
    TEST_ASSERT_EQUAL_STRING("https://ex.com/x", items[1].href);  // first alternate link wins
    TEST_ASSERT_EQUAL_STRING("https://ex.com/c", items[2].href);
}

void test_feed_body_bounds(void) {
    // Body capacity 0 and an oversized body never write past the buffer.
    std::string big = "<rss><item><description>" + std::string(5000, 'z') + "</description></item></rss>";
    char guard[8] = {'G', 'G', 'G', 'G', 'G', 'G', 'G', 'G'};
    static char small[16 + 8];
    std::memcpy(small + 16, guard, sizeof(guard));
    FeedParser a(small, 16);
    a.feed(big.c_str(), big.size());
    a.finish();
    TEST_ASSERT_EQUAL(15u, a.bodyLen());
    TEST_ASSERT_EQUAL_MEMORY(guard, small + 16, sizeof(guard));
    FeedParser b(small, 0);
    b.feed(big.c_str(), big.size());
    b.finish();
    TEST_ASSERT_EQUAL(0u, b.bodyLen());

    // CDATA keeps every ']' except the terminator.
    std::string cdata = "<rss><item><description><![CDATA[" + std::string(300, ']') + "]]></description></item></rss>";
    static char body[1024];
    FeedParser c(body, sizeof(body));
    c.feed(cdata.c_str(), cdata.size());
    c.finish();
    TEST_ASSERT_EQUAL(300u, c.bodyLen());
}

int main(int, char**) {
    UNITY_BEGIN();
    RUN_TEST(test_tokenizer_basic);
    RUN_TEST(test_tokenizer_script_suppressed);
    RUN_TEST(test_tokenizer_split_chunk_invariance);
    RUN_TEST(test_tokenizer_malformed_no_crash);
    RUN_TEST(test_tokenizer_comment_with_gt);
    RUN_TEST(test_tokenizer_empty_comments);
    RUN_TEST(test_tokenizer_script_self_closing_is_raw);
    RUN_TEST(test_tokenizer_cdata_and_doctype_subset);
    RUN_TEST(test_tokenizer_unclosed_quote_is_bounded);
    RUN_TEST(test_tokenizer_attributes);
    RUN_TEST(test_tokenizer_latin1);
    RUN_TEST(test_extract_article_drops_chrome);
    RUN_TEST(test_extract_links_match_markers);
    RUN_TEST(test_extract_keepall);
    RUN_TEST(test_extract_head_signals);
    RUN_TEST(test_extract_og_fallback);
    RUN_TEST(test_extract_empty);
    RUN_TEST(test_extract_markers_unforgeable);
    RUN_TEST(test_extract_markers_at_full_block);
    RUN_TEST(test_extract_output_cap_keeps_links_in_step);
    RUN_TEST(test_url_rfc3986_examples);
    RUN_TEST(test_url_schemes_and_limits);
    RUN_TEST(test_url_for_line_keeps_the_host_end);
    RUN_TEST(test_feed_rss_fulltext);
    RUN_TEST(test_feed_atom);
    RUN_TEST(test_feed_summary_only);
    RUN_TEST(test_feed_items_and_unterminated);
    RUN_TEST(test_feed_body_bounds);
    RUN_TEST(test_selector_feed);
    RUN_TEST(test_selector_amp);
    RUN_TEST(test_selector_order_and_self);
    RUN_TEST(test_selector_text_mirror);
    RUN_TEST(test_select_source_order);
    RUN_TEST(test_select_source_never_leaves_https);
    RUN_TEST(test_select_source_stays_on_the_site);
    RUN_TEST(test_select_source_feed_only_without_article);
    RUN_TEST(test_select_source_main_page);
    RUN_TEST(test_form_capture_hidden_checkbox_submit);
    RUN_TEST(test_form_checkbox_checked_and_button);
    return UNITY_END();
}
