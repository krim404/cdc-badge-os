#pragma once

#include <cstddef>
#include <cstdint>

/**
 * \file HtmlTokenizer.h
 * \brief Streaming, allocation-free HTML tokenizer (no DOM).
 *
 * Fed bytes incrementally via feed(); emits start/end-tag and text events to a
 * TokenSink. Maintains a bounded open-tag stack (used by inside()) and treats
 * the contents of <script>/<style> as raw text that is never interpreted as
 * markup, also when the start tag is written self-closing. Comments (including
 * the empty forms `<!-->` and `<!--->`), doctypes with an internal subset and
 * processing instructions are skipped; a CDATA section is text. A quoted
 * attribute value that is never closed ends with the tag buffer. Input is UTF-8
 * unless an ISO-8859-1 or windows-1252 charset is declared (setHeaderCharset()
 * or declareMetaCharset()); such bytes are converted to UTF-8 before parsing.
 * Memory is constant: state + a fixed tag scratch + the tag stack. Host-safe
 * (standard headers only).
 */

namespace cdc::browser {

/// \brief Receiver of a streamed response body.
struct ByteSink {
    /// \brief Push a chunk of bytes.
    virtual void feed(const char* bytes, size_t len) = 0;
    virtual ~ByteSink() = default;
};

/**
 * \brief Attributes of a start tag, valid only during TokenSink::onStartTag().
 *
 * Holds the raw attribute text of the tag and parses it on lookup, so any number
 * of attributes is searchable. Of duplicate attributes the first one counts
 * (HTML Living Standard, attribute name state).
 */
struct AttrList {
    const char* text = nullptr;  ///< Raw attribute text (after the tag name), not NUL-terminated.
    size_t      len = 0;

    /// \brief Case-insensitive lookup. \return true and sets out when found.
    bool get(const char* key, const char** value, uint16_t* valueLen) const;
    /// \brief Copy a found attribute value into \p out (NUL-terminated, truncated).
    bool copy(const char* key, char* out, size_t outCap) const;
};

/// \brief Receives tokenizer events. Tag names are lowercased.
struct TokenSink {
    virtual void onStartTag(const char* name, uint16_t nameLen,
                            const AttrList& attrs, bool selfClosing) = 0;
    virtual void onEndTag(const char* name, uint16_t nameLen) = 0;
    /// \brief A raw text run (UTF-8, HTML entities NOT yet decoded).
    virtual void onText(const char* text, size_t len) = 0;
    virtual ~TokenSink() = default;
};

class HtmlTokenizer : public ByteSink {
public:
    explicit HtmlTokenizer(TokenSink& sink);

    /// \brief Push a chunk of bytes; may emit zero or more events.
    void feed(const char* bytes, size_t len) override;
    /// \brief Flush any trailing buffered text. Call once at end of input.
    void finish();

    /// \brief Treat the whole input as text (a text/plain body). Call before feeding.
    void startPlainText() { state_ = State::PlainText; }
    /// \brief Apply the charset of the Content-Type header; it overrides any meta declaration.
    void setHeaderCharset(const char* contentType);
    /// \brief Apply a `<meta>` charset declaration unless the header named a charset.
    void declareMetaCharset(const char* name, size_t len);

    /// \brief True if \p name (lowercase) is currently an open ancestor.
    bool inside(const char* name) const;
    /// \brief Current open-tag stack depth.
    uint8_t depth() const { return stackDepth_; }

private:
    enum class State : uint8_t { Text, InTag, Comment, RawText, Cdata, PlainText };

    void byte(char c);
    void putText(char c);
    void flushText();
    void emitBufferedTag();
    void pushTag(const char* name, uint16_t len);
    void popTag(const char* name, uint16_t len);

    static constexpr size_t   kTextCap  = 512;
    static constexpr size_t   kTagCap   = 1024;
    static constexpr uint8_t  kStackMax = 32;
    static constexpr uint8_t  kRawNameMax = 16;

    TokenSink& sink_;
    State      state_ = State::Text;
    bool       latin1_ = false;         ///< Convert bytes 0x80..0xFF from ISO-8859-1 to UTF-8.
    bool       headerCharset_ = false;  ///< The Content-Type header named a charset.

    char     textBuf_[kTextCap];
    size_t   textLen_ = 0;

    char     tagBuf_[kTagCap];
    size_t   tagLen_ = 0;
    char     tagQuote_ = 0;      ///< Active quote char inside a tag, 0 if none.
    uint8_t  bracketDepth_ = 0;  ///< Open '[' of a `<!...>` declaration (doctype subset).

    // Comment scanning ("-->") progress; starts at 2 so "<!-->" closes at once.
    uint8_t  commentDashes_ = 0;
    // CDATA: pending ']' that may start the "]]>" terminator.
    uint8_t  cdataBrackets_ = 0;

    // RawText: close-tag matching against rawName_ (e.g. "script").
    char     rawName_[kRawNameMax];
    uint8_t  rawNameLen_ = 0;
    uint8_t  rawClosePos_ = 0;  ///< Match progress against "</rawName_".

    // Open-tag stack: short tag names for inside()/nesting.
    char     stack_[kStackMax][kRawNameMax];
    uint8_t  stackLen_[kStackMax];
    uint8_t  stackDepth_ = 0;
};

}  // namespace cdc::browser
