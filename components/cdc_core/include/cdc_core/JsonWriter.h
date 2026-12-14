/**
 * \file JsonWriter.h
 * \brief Minimal JSON serializer writing into a caller-supplied buffer.
 *
 * No heap use except the temporary string of strCp437(). The output is always
 * NUL-terminated; once the buffer is full, further output is dropped and
 * overflowed() reports true.
 */

#pragma once

#include <cstddef>
#include <cstdint>

namespace cdc::core {

class JsonWriter {
public:
    /**
     * \param buf Output buffer.
     * \param cap Size of buf in bytes, including the terminating NUL.
     */
    JsonWriter(char* buf, size_t cap);

    void beginObject();
    void endObject();
    void beginArray();
    void endArray();

    /** \brief Writes an object key; the next call writes its value. */
    void key(const char* k);

    /** \brief Writes a UTF-8 string value with JSON escaping; nullptr writes null. */
    void str(const char* utf8);

    /** \brief Writes a CP437 string value converted to UTF-8; nullptr writes null. */
    void strCp437(const char* cp437);

    void num(int64_t v);
    void boolean(bool v);
    void null();

    /** \brief True if output was dropped for lack of space. */
    bool overflowed() const { return overflow_; }
    const char* c_str() const { return buf_; }
    size_t size() const { return len_; }

private:
    void put(char c);
    void raw(const char* s);
    void separate();
    void quoted(const char* s);

    char* buf_;
    size_t cap_;
    size_t len_ = 0;
    bool overflow_ = false;
    bool needComma_ = false;
};

}  // namespace cdc::core
