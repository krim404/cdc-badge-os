#include "FeedParser.h"

#include "BrowserTextUtil.h"
#include "Url.h"

#include <cstring>

namespace cdc::browser {
using namespace util;
namespace {

constexpr size_t kNameCap = 40;
constexpr size_t kRelCap = 16;

bool isRefChar(char c)
{
    return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '#';
}

void trimTrailingSpace(char* s)
{
    size_t n = std::strlen(s);
    while (n > 0 && s[n - 1] == ' ') s[--n] = '\0';
}

}  // namespace

FeedParser::FeedParser(char* bodyBuf, size_t bodyCap, LinkRef* items, uint16_t itemsCap,
                       const char* baseUrl)
    : body_(bodyBuf), bodyCap_(bodyBuf ? bodyCap : 0), items_(items), itemsCap_(items ? itemsCap : 0),
      baseUrl_(baseUrl)
{
    if (bodyCap_) body_[0] = '\0';
}

void FeedParser::appendField(char c)
{
    switch (field_) {
        case Field::FeedTitle:
        case Field::Title: {
            char* t = field_ == Field::Title ? cur_.title : feedTitle_;
            size_t& n = field_ == Field::Title ? titleLen_ : feedTitleLen_;
            if (isWs(c)) {
                if (n > 0 && n < kTitleCap - 1 && t[n - 1] != ' ') t[n++] = ' ';
            } else if (!isControl(c) && n < kTitleCap - 1) {
                t[n++] = c;
            }
            t[n] = '\0';
            break;
        }
        case Field::Link:
            if (!isWs(c) && !isControl(c) && linkLen_ < sizeof(cur_.link) - 1) {
                cur_.link[linkLen_++] = c;
                cur_.link[linkLen_] = '\0';
            }
            break;
        case Field::Body:
            if (bodyCap_ > 0 && bodyLen_ < bodyCap_ - 1) {
                body_[bodyLen_++] = c;
                body_[bodyLen_] = '\0';
            }
            break;
        case Field::None:
            break;
    }
}

void FeedParser::flushEntity()
{
    const uint8_t n = entLen_;
    entLen_ = 0;
    for (uint8_t i = 0; i < n; ++i) appendField(ent_[i]);
}

void FeedParser::textByte(char c)
{
    if (field_ != Field::Link && field_ != Field::Body) {
        appendField(c);
        return;
    }
    if (entLen_ > 0) {
        if (c == ';') {
            uint32_t cp;
            if (decodeCharRef(ent_ + 1, entLen_ - 1u, cp)) {
                char u[core::UTF8_MAX_BYTES];
                const size_t n = core::encodeUtf8(cp, u);
                entLen_ = 0;
                for (size_t i = 0; i < n; ++i) appendField(u[i]);
                return;
            }
            flushEntity();
            appendField(c);
            return;
        }
        if (isRefChar(c) && entLen_ < kEntCap) {
            ent_[entLen_++] = c;
            return;
        }
        flushEntity();
    }
    if (c == '&') {
        ent_[entLen_++] = c;
        return;
    }
    appendField(c);
}

void FeedParser::feed(const char* bytes, size_t len)
{
    if (!bytes) return;
    for (size_t i = 0; i < len; ++i) byte(bytes[i]);
}

void FeedParser::finish()
{
    flushEntity();
    for (; cdataBrackets_ > 0; --cdataBrackets_) appendField(']');
    if (inItem_) closeItem();
    state_ = State::Text;
    field_ = Field::None;
}

void FeedParser::byte(char c)
{
    switch (state_) {
        case State::Text:
            if (c == '<') {
                flushEntity();
                state_ = State::Tag;
                tagLen_ = 0;
                tagQuote_ = 0;
            } else {
                textByte(c);
            }
            return;

        case State::Tag:
            if (tagLen_ == kCdataOpenLen && std::memcmp(tagBuf_, kCdataOpen, kCdataOpenLen) == 0) {
                state_ = State::Cdata;
                cdataBrackets_ = 0;
                byte(c);
                return;
            }
            if (tagQuote_ && tagLen_ >= kTagCap) tagQuote_ = 0;  // unclosed quote ends with the buffer
            if (tagQuote_) {
                if (c == tagQuote_) tagQuote_ = 0;
                tagBuf_[tagLen_++] = c;
                return;
            }
            if (c == '"' || c == '\'') {
                tagQuote_ = c;
                if (tagLen_ < kTagCap) tagBuf_[tagLen_++] = c;
                return;
            }
            if (c == '>') {
                onTag();
                state_ = State::Text;
                tagLen_ = 0;
                return;
            }
            if (tagLen_ < kTagCap) tagBuf_[tagLen_++] = c;
            return;

        case State::Cdata:
            if (c == ']') {
                if (cdataBrackets_ < 2) ++cdataBrackets_;
                else appendField(']');  // a third ']' makes the oldest pending one text
                return;
            }
            if (c == '>' && cdataBrackets_ == 2) {
                cdataBrackets_ = 0;
                state_ = State::Text;
                return;
            }
            for (; cdataBrackets_ > 0; --cdataBrackets_) appendField(']');
            appendField(c);
            return;
    }
}

void FeedParser::openItem()
{
    if (inItem_) closeItem();
    ++itemCount_;
    inItem_ = true;
    cur_ = FeedItem{};
    titleLen_ = 0;
    linkLen_ = 0;
    field_ = Field::None;
}

void FeedParser::closeItem()
{
    inItem_ = false;
    field_ = Field::None;
    trimTrailingSpace(cur_.title);
    if (!firstDone_) {
        first_ = cur_;
        firstDone_ = true;
    }
    if (listed_ >= itemsCap_) return;
    LinkRef& lr = items_[listed_];
    if (!cur_.link[0] || !resolveUrl(baseUrl_, cur_.link, lr.href, sizeof(lr.href))) return;
    lr.index = static_cast<uint16_t>(listed_ + 1);
    std::strncpy(lr.label, cur_.title, sizeof(lr.label) - 1);
    lr.label[sizeof(lr.label) - 1] = '\0';
    ++listed_;
}

void FeedParser::onTag()
{
    size_t i = 0;
    while (i < tagLen_ && isWs(tagBuf_[i])) ++i;
    if (i >= tagLen_) return;
    bool endTag = false;
    if (tagBuf_[i] == '/') { endTag = true; ++i; }
    if (i < tagLen_ && (tagBuf_[i] == '!' || tagBuf_[i] == '?')) return;

    char name[kNameCap];
    size_t nl = 0;
    while (i < tagLen_ && isNameChar(tagBuf_[i]) && nl < sizeof(name) - 1) {
        name[nl++] = lc(tagBuf_[i++]);
    }
    name[nl] = '\0';
    if (nl == 0) return;
    while (i < tagLen_ && isNameChar(tagBuf_[i])) ++i;  // rest of an overlong name

    const bool isItem = std::strcmp(name, "item") == 0 || std::strcmp(name, "entry") == 0;
    const bool isFull = std::strcmp(name, "content") == 0 || std::strcmp(name, "content:encoded") == 0;
    const bool isSummary = std::strcmp(name, "description") == 0 || std::strcmp(name, "summary") == 0;
    const bool isTitle = std::strcmp(name, "title") == 0;
    const bool isLink = std::strcmp(name, "link") == 0;
    const bool firstItem = inItem_ && itemCount_ == 1;

    size_t last = tagLen_;
    while (last > i && isWs(tagBuf_[last - 1])) --last;
    const bool selfClosing = last > i && tagBuf_[last - 1] == '/';

    if (endTag) {
        if (isItem) {
            if (inItem_) closeItem();
            return;
        }
        if (isTitle || isLink || isFull || isSummary) {
            if ((isFull || isSummary) && capturingFull_) {
                bodyLocked_ = true;
                capturingFull_ = false;
            }
            field_ = Field::None;
        }
        return;
    }

    if (isItem) {
        if (!selfClosing) openItem();
        return;
    }
    if (!inItem_) {
        if (isTitle && itemCount_ == 0 && !feedTitle_[0] && !selfClosing) field_ = Field::FeedTitle;
        return;
    }

    if (isTitle) {
        field_ = selfClosing ? Field::None : Field::Title;
    } else if (isLink) {
        AttrList attrs;
        attrs.text = tagBuf_ + i;
        attrs.len = tagLen_ - i;
        char rel[kRelCap] = {0};
        attrs.copy("rel", rel, sizeof(rel));
        const bool alternate = !rel[0] || std::strcmp(rel, "alternate") == 0;
        char href[kUrlCap];
        if (attrs.copy("href", href, sizeof(href)) && href[0]) {
            if (alternate && !cur_.link[0]) {
                decodeCharRefs(href);
                std::strncpy(cur_.link, href, sizeof(cur_.link) - 1);
                cur_.link[sizeof(cur_.link) - 1] = '\0';
                linkLen_ = std::strlen(cur_.link);
            }
            field_ = Field::None;
        } else {
            field_ = (selfClosing || cur_.link[0]) ? Field::None : Field::Link;  // RSS: link is element text
        }
    } else if (isFull) {
        if (firstItem && !bodyLocked_ && !selfClosing) {
            field_ = Field::Body;
            cur_.fullText = true;
            capturingFull_ = true;
            bodyLen_ = 0;
            if (bodyCap_) body_[0] = '\0';
        } else {
            field_ = Field::None;
        }
    } else if (isSummary) {
        field_ = (firstItem && !bodyLocked_ && bodyLen_ == 0 && !selfClosing) ? Field::Body : Field::None;
    }
}

bool FeedParser::getFirstItem(FeedItem& out) const
{
    if (itemCount_ == 0) return false;
    out = firstDone_ ? first_ : cur_;
    trimTrailingSpace(out.title);
    return true;
}

}  // namespace cdc::browser
