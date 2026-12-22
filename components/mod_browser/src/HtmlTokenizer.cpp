#include "HtmlTokenizer.h"

#include "BrowserTextUtil.h"

#include <cstring>

namespace cdc::browser {
using namespace util;
namespace {

constexpr size_t kCommentOpenLen = 3;  // "!--"

bool isVoid(const char* name, uint16_t len)
{
    static const char* kVoid[] = {"area", "base",  "br",   "col",  "embed", "hr",
                                  "img",  "input", "link", "meta", "param", "source",
                                  "track", "wbr"};
    for (const char* v : kVoid) {
        if (ieq(name, len, v)) return true;
    }
    return false;
}

}  // namespace

bool AttrList::get(const char* key, const char** value, uint16_t* valueLen) const
{
    const char* t = text;
    size_t i = 0;
    while (t && i < len) {
        while (i < len && isWs(t[i])) ++i;
        if (i >= len) break;
        if (!isNameChar(t[i])) { ++i; continue; }  // '/', stray quotes and other bytes

        const size_t nameStart = i;
        while (i < len && isNameChar(t[i])) ++i;
        const size_t nameLen = i - nameStart;

        const char* v = t + i;  // a valueless attribute has an empty value
        size_t vl = 0;
        while (i < len && isWs(t[i])) ++i;
        if (i < len && t[i] == '=') {
            ++i;
            while (i < len && isWs(t[i])) ++i;
            if (i < len && (t[i] == '"' || t[i] == '\'')) {
                const char q = t[i++];
                const size_t vs = i;
                while (i < len && t[i] != q) ++i;
                v = t + vs;
                vl = i - vs;
                if (i < len) ++i;  // closing quote
            } else {
                const size_t vs = i;
                while (i < len && !isWs(t[i])) ++i;
                v = t + vs;
                vl = i - vs;
            }
        }
        if (ieq(t + nameStart, nameLen, key)) {
            if (value) *value = v;
            if (valueLen) *valueLen = static_cast<uint16_t>(vl);
            return true;
        }
    }
    return false;
}

bool AttrList::copy(const char* key, char* out, size_t outCap) const
{
    if (!out || outCap == 0) return false;
    const char* v = nullptr;
    uint16_t vl = 0;
    if (!get(key, &v, &vl)) { out[0] = '\0'; return false; }
    const size_t n = (vl < outCap - 1) ? vl : outCap - 1;
    if (n) std::memcpy(out, v, n);
    out[n] = '\0';
    return true;
}

HtmlTokenizer::HtmlTokenizer(TokenSink& sink) : sink_(sink) { rawName_[0] = '\0'; }

void HtmlTokenizer::setHeaderCharset(const char* contentType)
{
    char cs[kCharsetCap];
    if (!charsetParam(contentType, cs, sizeof(cs))) return;
    headerCharset_ = true;
    latin1_ = isLatin1Charset(cs, std::strlen(cs));
}

void HtmlTokenizer::declareMetaCharset(const char* name, size_t len)
{
    if (headerCharset_ || !name || len == 0) return;
    latin1_ = isLatin1Charset(name, len);
}

void HtmlTokenizer::feed(const char* bytes, size_t len)
{
    if (!bytes) return;
    for (size_t i = 0; i < len; ++i) {
        const auto b = static_cast<unsigned char>(bytes[i]);
        if (latin1_ && b >= 0x80) {
            char u[core::UTF8_MAX_BYTES];
            const size_t n = core::encodeUtf8(b, u);
            for (size_t k = 0; k < n; ++k) byte(u[k]);
        } else {
            byte(bytes[i]);
        }
    }
}

void HtmlTokenizer::finish()
{
    for (; cdataBrackets_ > 0; --cdataBrackets_) putText(']');
    flushText();
}

void HtmlTokenizer::flushText()
{
    if (textLen_) {
        sink_.onText(textBuf_, textLen_);
        textLen_ = 0;
    }
}

void HtmlTokenizer::putText(char c)
{
    if (textLen_ >= kTextCap) flushText();
    textBuf_[textLen_++] = c;
}

void HtmlTokenizer::byte(char c)
{
    switch (state_) {
        case State::PlainText:
            putText(c);
            return;

        case State::Text:
            if (c == '<') {
                flushText();
                state_ = State::InTag;
                tagLen_ = 0;
                tagQuote_ = 0;
                bracketDepth_ = 0;
            } else {
                putText(c);
            }
            return;

        case State::InTag:
            if (tagLen_ == kCommentOpenLen && std::memcmp(tagBuf_, "!--", kCommentOpenLen) == 0) {
                state_ = State::Comment;
                commentDashes_ = 2;  // the opener's dashes: "<!-->" and "<!--->" end at once
                byte(c);
                return;
            }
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
            if (tagLen_ > 0 && tagBuf_[0] == '!') {
                if (c == '[') ++bracketDepth_;
                else if (c == ']' && bracketDepth_ > 0) --bracketDepth_;
            }
            if (c == '>' && bracketDepth_ == 0) {
                emitBufferedTag();
                if (state_ == State::InTag) state_ = State::Text;  // emit may switch to RawText
                tagLen_ = 0;
                return;
            }
            if (tagLen_ < kTagCap) tagBuf_[tagLen_++] = c;
            return;

        case State::Comment:
            if (c == '-') {
                if (commentDashes_ < 2) commentDashes_++;
            } else if (c == '>' && commentDashes_ >= 2) {
                state_ = State::Text;
                tagLen_ = 0;
                commentDashes_ = 0;
            } else {
                commentDashes_ = 0;
            }
            return;

        case State::Cdata:
            if (c == ']') {
                if (cdataBrackets_ < 2) ++cdataBrackets_;
                else putText(']');  // a third ']' makes the oldest pending one text
                return;
            }
            if (c == '>' && cdataBrackets_ == 2) {
                cdataBrackets_ = 0;
                state_ = State::Text;
                return;
            }
            for (; cdataBrackets_ > 0; --cdataBrackets_) putText(']');
            putText(c);
            return;

        case State::RawText: {
            const uint16_t targetLen = static_cast<uint16_t>(2 + rawNameLen_);
            char want;
            if (rawClosePos_ == 0) want = '<';
            else if (rawClosePos_ == 1) want = '/';
            else want = rawName_[rawClosePos_ - 2];

            if (rawClosePos_ < targetLen) {
                if (lc(c) == lc(want)) {
                    rawClosePos_++;
                } else {
                    rawClosePos_ = (c == '<') ? 1 : 0;
                }
                return;
            }
            // Matched "</name": require a tag terminator.
            if (c == '>') {
                popTag(rawName_, rawNameLen_);
                sink_.onEndTag(rawName_, rawNameLen_);
                state_ = State::Text;
                tagLen_ = 0;
                rawClosePos_ = 0;
            } else if (isWs(c) || c == '/') {
                // stay matched, swallow until '>'
            } else {
                rawClosePos_ = (c == '<') ? 1 : 0;
            }
            return;
        }
    }
}

void HtmlTokenizer::emitBufferedTag()
{
    size_t i = 0;
    while (i < tagLen_ && isWs(tagBuf_[i])) ++i;
    if (i >= tagLen_) return;

    bool endTag = false;
    if (tagBuf_[i] == '/') { endTag = true; ++i; }
    if (i < tagLen_ && (tagBuf_[i] == '!' || tagBuf_[i] == '?')) return;  // doctype/PI/bogus comment

    size_t nameStart = i;
    while (i < tagLen_ && isNameChar(tagBuf_[i])) {
        tagBuf_[i] = lc(tagBuf_[i]);
        ++i;
    }
    uint16_t nameLen = static_cast<uint16_t>(i - nameStart);
    if (nameLen == 0) return;
    const char* name = &tagBuf_[nameStart];

    if (endTag) {
        popTag(name, nameLen);
        sink_.onEndTag(name, nameLen);
        return;
    }

    size_t last = tagLen_;
    while (last > i && isWs(tagBuf_[last - 1])) --last;
    bool selfClosing = last > i && tagBuf_[last - 1] == '/';

    AttrList attrs;
    attrs.text = &tagBuf_[i];
    attrs.len = tagLen_ - i;

    const bool voidEl = isVoid(name, nameLen);
    const bool raw = ieq(name, nameLen, "script") || ieq(name, nameLen, "style");
    if (raw) selfClosing = false;  // a self-closing flag on a non-void HTML element is ignored
    if (!voidEl && !selfClosing) pushTag(name, nameLen);

    sink_.onStartTag(name, nameLen, attrs, selfClosing);

    if (raw) {
        state_ = State::RawText;
        rawClosePos_ = 0;
        rawNameLen_ = (nameLen < kRawNameMax - 1) ? static_cast<uint8_t>(nameLen) : (kRawNameMax - 1);
        std::memcpy(rawName_, name, rawNameLen_);
        rawName_[rawNameLen_] = '\0';
    }
}

void HtmlTokenizer::pushTag(const char* name, uint16_t len)
{
    if (stackDepth_ >= kStackMax) return;
    uint8_t n = (len < kRawNameMax - 1) ? static_cast<uint8_t>(len) : (kRawNameMax - 1);
    std::memcpy(stack_[stackDepth_], name, n);
    stack_[stackDepth_][n] = '\0';
    stackLen_[stackDepth_] = n;
    stackDepth_++;
}

void HtmlTokenizer::popTag(const char* name, uint16_t len)
{
    // Lenient: pop down to and including the nearest matching open tag.
    for (int d = stackDepth_ - 1; d >= 0; --d) {
        if (stackLen_[d] == len && ieq(name, len, stack_[d])) {
            stackDepth_ = static_cast<uint8_t>(d);
            return;
        }
    }
}

bool HtmlTokenizer::inside(const char* name) const
{
    for (int d = 0; d < stackDepth_; ++d) {
        if (ieq(stack_[d], stackLen_[d], name)) return true;
    }
    return false;
}

}  // namespace cdc::browser
