/**
 * \file JsonWriter.cpp
 * \brief Minimal JSON serializer writing into a caller-supplied buffer.
 */

#include "cdc_core/JsonWriter.h"
#include "cdc_core/Cp437.h"

namespace cdc::core {

/** \brief First byte value that JSON allows unescaped inside a string. */
static constexpr unsigned char kFirstPrintable = 0x20;

/** \brief Buffer size for a decimal int64_t including sign and NUL. */
static constexpr size_t kNumBufSize = 21;

static constexpr char kHexDigits[] = "0123456789abcdef";

JsonWriter::JsonWriter(char* buf, size_t cap) : buf_(buf), cap_(cap) {
    if (cap_ > 0) {
        buf_[0] = '\0';
    } else {
        overflow_ = true;
    }
}

void JsonWriter::put(char c) {
    if (overflow_ || len_ + 1 >= cap_) {
        overflow_ = true;
        return;
    }
    buf_[len_++] = c;
    buf_[len_] = '\0';
}

void JsonWriter::raw(const char* s) {
    while (*s) put(*s++);
}

void JsonWriter::separate() {
    if (needComma_) put(',');
    needComma_ = true;
}

void JsonWriter::quoted(const char* s) {
    put('"');
    for (; *s; ++s) {
        const unsigned char c = static_cast<unsigned char>(*s);
        if (c == '"' || c == '\\') {
            put('\\');
            put(*s);
        } else if (c < kFirstPrintable) {
            raw("\\u00");
            put(kHexDigits[c >> 4]);
            put(kHexDigits[c & 0x0F]);
        } else {
            put(*s);
        }
    }
    put('"');
}

void JsonWriter::beginObject() {
    separate();
    put('{');
    needComma_ = false;
}

void JsonWriter::endObject() {
    put('}');
    needComma_ = true;
}

void JsonWriter::beginArray() {
    separate();
    put('[');
    needComma_ = false;
}

void JsonWriter::endArray() {
    put(']');
    needComma_ = true;
}

void JsonWriter::key(const char* k) {
    separate();
    quoted(k);
    put(':');
    needComma_ = false;
}

void JsonWriter::str(const char* utf8) {
    if (!utf8) {
        null();
        return;
    }
    separate();
    quoted(utf8);
}

void JsonWriter::strCp437(const char* cp437) {
    if (!cp437) {
        null();
        return;
    }
    str(cp437::toUtf8(cp437).c_str());
}

void JsonWriter::num(int64_t v) {
    char digits[kNumBufSize];
    size_t pos = sizeof(digits);
    digits[--pos] = '\0';
    uint64_t mag = (v < 0) ? (0 - static_cast<uint64_t>(v)) : static_cast<uint64_t>(v);
    do {
        digits[--pos] = static_cast<char>('0' + mag % 10);
        mag /= 10;
    } while (mag != 0);
    if (v < 0) digits[--pos] = '-';
    separate();
    raw(&digits[pos]);
}

void JsonWriter::boolean(bool v) {
    separate();
    raw(v ? "true" : "false");
}

void JsonWriter::null() {
    separate();
    raw("null");
}

}  // namespace cdc::core
