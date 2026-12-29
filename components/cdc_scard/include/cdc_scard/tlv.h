/**
 * \file tlv.h
 * \brief Strict BER-TLV reader and writer of the Security Domain, the secure
 *        channel and the YubiHSM Auth applet.
 *
 * Tags have one or two bytes. A length has the shortest DER form of at most
 * three bytes; every other form is malformed. The reader never looks past its
 * input.
 */
#pragma once

#include <cstddef>
#include <cstdint>
#include <cstring>

namespace cdc::scard {

struct Tlv {
    uint16_t tag = 0;
    const uint8_t* value = nullptr;  ///< Not null for an element that was read, also when it is empty.
    size_t len = 0;
};

/** \brief Reads the elements of a buffer in order. A malformed element ends it for good. */
class TlvReader {
public:
    TlvReader(const uint8_t* data, size_t len) : p_(data), left_(len) {}
    explicit TlvReader(const Tlv& outer) : TlvReader(outer.value, outer.len) {}

    /** \brief `false` at the end and for a malformed element; done() tells them apart. */
    [[nodiscard]] bool next(Tlv* out) {
        if (!ok_ || left_ == 0) return false;
        ok_ = read(out);
        return ok_;
    }

    /** \brief Reads the next element, which has to carry \p tag. */
    [[nodiscard]] bool expect(uint16_t tag, Tlv* out) {
        ok_ = next(out) && out->tag == tag;
        return ok_;
    }

    /** \brief As expect(), with a value of exactly \p len bytes. */
    [[nodiscard]] bool expect(uint16_t tag, size_t len, const uint8_t** value) {
        Tlv tlv;
        ok_ = expect(tag, &tlv) && tlv.len == len;
        *value = ok_ ? tlv.value : nullptr;
        return ok_;
    }

    /** \brief Every byte was read as part of a well-formed element. */
    bool done() const { return ok_ && left_ == 0; }

private:
    bool take(uint8_t* byte) {
        if (left_ == 0) return false;
        *byte = *p_++;
        --left_;
        return true;
    }

    bool read(Tlv* out) {
        uint8_t b = 0;
        if (!take(&b)) return false;
        out->tag = b;
        if ((b & 0x1F) == 0x1F) {
            if (!take(&b) || (b & 0x80) != 0) return false;
            out->tag = static_cast<uint16_t>(out->tag << 8 | b);
        }
        if (!take(&b)) return false;
        size_t len = b;
        if (b == 0x81) {
            if (!take(&b) || b < 0x80) return false;
            len = b;
        } else if (b == 0x82) {
            uint8_t low = 0;
            if (!take(&b) || b == 0 || !take(&low)) return false;
            len = static_cast<size_t>(b) << 8 | low;
        } else if (b >= 0x80) {
            return false;
        }
        if (len > left_) return false;
        out->value = p_;
        out->len = len;
        p_ += len;
        left_ -= len;
        return true;
    }

    const uint8_t* p_;
    size_t left_;
    bool ok_ = true;
};

/** \brief Appends elements to a buffer. An element that does not fit ends it for good. */
class TlvWriter {
public:
    TlvWriter(uint8_t* buf, size_t cap) : buf_(buf), cap_(cap) {}

    void raw(const void* data, size_t len) {
        if (!ok_ || len > cap_ - len_) {
            ok_ = false;
            return;
        }
        if (len > 0) std::memcpy(buf_ + len_, data, len);
        len_ += len;
    }

    void put(uint16_t tag, const void* value, size_t len) {
        header(tag, len);
        raw(value, len);
    }

    /** \brief Tag and length of an element whose value the caller appends. */
    void header(uint16_t tag, size_t len) {
        if (tag > 0xFF) byte(static_cast<uint8_t>(tag >> 8));
        byte(static_cast<uint8_t>(tag));
        if (len > 0xFFFF) ok_ = false;
        if (len > 0xFF) {
            byte(0x82);
            byte(static_cast<uint8_t>(len >> 8));
        } else if (len >= 0x80) {
            byte(0x81);
        }
        byte(static_cast<uint8_t>(len));
    }

    bool ok() const { return ok_; }
    size_t size() const { return len_; }

private:
    void byte(uint8_t b) { raw(&b, 1); }

    uint8_t* buf_;
    size_t cap_;
    size_t len_ = 0;
    bool ok_ = true;
};

}  // namespace cdc::scard
