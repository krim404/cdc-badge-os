#pragma once

#include "BrowserExtractTypes.h"

/**
 * \file SourceSelector.h
 * \brief Chooses the lightest content source of a page and lists the alternatives.
 *
 * The browser loads the source selectSource() chooses in place of the page and
 * offers every source of offeredSources() as a link below the page.
 */

namespace cdc::browser {

/// \brief Kind of a content source.
enum class Source : uint8_t {
    TextMirror,   ///< Known text-only mirror host.
    Feed,         ///< Advertised RSS/Atom feed.
    Amp,          ///< Advertised AMP variant.
    MainExtract,  ///< Extract from the main page (its canonical URL when advertised).
};

struct SourceDecision {
    Source source = Source::MainExtract;
    char   fetchUrl[kUrlCap] = {0};  ///< URL of the source.
};

/// \brief Most alternative sources one page can offer (one per kind).
constexpr uint8_t kMaxSources = 3;

/**
 * \brief If \p requestUrl's host is a known text-only mirror, write the rewritten
 *        URL into \p out and return true.
 */
bool textMirrorFor(const char* requestUrl, char* out, size_t cap);

/**
 * \brief Choose the content source given the request URL and captured head signals.
 *
 * Order: text mirror, then the feed only when the page has no readable article
 * (\p hasArticle false, for example a home page), then the AMP variant, then
 * main-page extraction (the canonical URL when advertised, else \p requestUrl).
 * An https page is never replaced by an http feed or AMP variant, and no page by
 * one of another site: the hosts must be equal or one a subdomain of the other.
 * \param hasArticle ContentExtractor::hasArticle() of the page.
 */
SourceDecision selectSource(const char* requestUrl, const HeadSignals& head, bool hasArticle);

/**
 * \brief List the alternative sources of a page, lightest first: text mirror,
 *        feed, AMP variant. A source whose URL equals \p requestUrl is skipped.
 * \param requestUrl URL the page was loaded from.
 * \param head Head signals captured from the page.
 * \param out Receives up to \p cap entries.
 * \return Number of entries written.
 */
uint8_t offeredSources(const char* requestUrl, const HeadSignals& head, SourceDecision* out,
                       uint8_t cap);

}  // namespace cdc::browser
