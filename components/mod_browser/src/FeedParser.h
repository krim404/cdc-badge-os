#pragma once

#include "BrowserExtractTypes.h"
#include "HtmlTokenizer.h"

#include <cstddef>
#include <cstdint>

/**
 * \file FeedParser.h
 * \brief Streaming RSS/Atom scanner: the feed title, every item's title and link,
 *        and the first item's body.
 *
 * Char-driven, no XML library, constant memory. Handles CDATA sections, RSS
 * `link` as element text vs Atom `link` as an href attribute, and full-text
 * (`content:encoded` / Atom `<content>`) vs summary (`description` /
 * `<summary>`). Character references outside CDATA (the five XML names and
 * numeric references) are decoded in links and bodies; titles keep their
 * entities like extracted page text. The body keeps its inline HTML; the
 * caller runs it through the HTML text pass afterwards. A DTD is skipped and
 * never expanded. Input that ends inside an item still yields that item.
 * Host-safe.
 */

namespace cdc::browser {

struct FeedItem {
    char title[kTitleCap] = {0};
    char link[kUrlCap]    = {0};
    bool fullText = false;  ///< true if content:encoded / Atom <content> was present.
};

class FeedParser : public ByteSink {
public:
    /**
     * \brief Construct over caller buffers.
     * \param bodyBuf Receives the first item's body (NUL-terminated); may be null.
     * \param bodyCap Capacity of \p bodyBuf in bytes; 0 captures no body.
     * \param items Optional table that receives one entry per item with a link
     *        resolving against \p baseUrl: label = item title, href = target.
     * \param itemsCap Capacity of \p items.
     * \param baseUrl Absolute URL of the feed, for relative item links.
     */
    FeedParser(char* bodyBuf, size_t bodyCap, LinkRef* items = nullptr, uint16_t itemsCap = 0,
               const char* baseUrl = nullptr);

    void feed(const char* bytes, size_t len) override;
    /// \brief End of input: flushes pending text and closes an unterminated item.
    void finish();

    /// \brief Copy the first item's fields. \return true if at least one item was seen.
    bool getFirstItem(FeedItem& out) const;
    /// \brief Items seen (also those beyond the table capacity).
    uint32_t itemCount() const { return itemCount_; }
    /// \brief Entries written to the item table.
    uint16_t listedCount() const { return listed_; }
    size_t bodyLen() const { return bodyLen_; }
    /// \brief Title of the feed (channel), entities intact; empty if none.
    const char* title() const { return feedTitle_; }

private:
    enum class State : uint8_t { Text, Tag, Cdata };
    enum class Field : uint8_t { None, FeedTitle, Title, Link, Body };

    void byte(char c);
    void textByte(char c);
    void flushEntity();
    void onTag();
    void openItem();
    void closeItem();
    void appendField(char c);

    static constexpr size_t kTagCap = 256;
    static constexpr size_t kEntCap = 12;  ///< '&' plus the longest reference body.

    State  state_ = State::Text;
    Field  field_ = Field::None;

    char   tagBuf_[kTagCap];
    size_t tagLen_ = 0;
    char   tagQuote_ = 0;

    uint8_t cdataBrackets_ = 0;  // pending ']' that may start the "]]>" terminator

    char    ent_[kEntCap];  // pending "&..." of a character reference
    uint8_t entLen_ = 0;

    bool     inItem_ = false;
    bool     firstDone_ = false;
    bool     bodyLocked_ = false;    // full-text body captured; ignore summary
    bool     capturingFull_ = false; // current Body field is full-text content
    uint32_t itemCount_ = 0;

    FeedItem cur_;
    FeedItem first_;
    size_t   titleLen_ = 0;
    size_t   linkLen_ = 0;
    char     feedTitle_[kTitleCap] = {0};
    size_t   feedTitleLen_ = 0;

    char*  body_;
    size_t bodyCap_;
    size_t bodyLen_ = 0;

    LinkRef*    items_;
    uint16_t    itemsCap_;
    uint16_t    listed_ = 0;
    const char* baseUrl_;
};

}  // namespace cdc::browser
