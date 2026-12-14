/**
 * \file
 * \brief Minimal CBOR reader/writer helpers used by CTAP2 implementation.
 */

#include "mod_fido2/cbor_helpers.h"
#include "mod_fido2/ctap2.h"
#include "cdc_log.h"
#include <string.h>

static const char* TAG = "CBOR";

/** \brief CBOR writer implementation. */

/**
 * \brief Initializes CBOR writer state.
 * \param w Writer context.
 * \param buffer Output buffer.
 * \param size Output buffer size.
 */
void cbor_writer_init(cbor_writer_t *w, uint8_t *buffer, size_t size) {
    w->buffer = buffer;
    w->size = size;
    w->offset = 0;
    w->error = false;
}

/**
 * \brief Returns number of bytes written by CBOR writer.
 * \param w Writer context.
 * \return Current output length.
 */
size_t cbor_writer_length(const cbor_writer_t *w) {
    return w->offset;
}

/**
 * \brief Returns whether writer encountered an error.
 * \param w Writer context.
 * \return `true` if writer is in error state.
 */
bool cbor_writer_error(const cbor_writer_t *w) {
    return w->error;
}

/**
 * \brief Writes one byte to CBOR output buffer.
 * \param w Writer context.
 * \param b Byte value.
 */
static void write_byte(cbor_writer_t *w, uint8_t b) {
    if (w->error) return;
    if (w->offset >= w->size) {
        w->error = true;
        LOG_E(TAG, "Write overflow");
        return;
    }
    w->buffer[w->offset++] = b;
}

/**
 * \brief Writes byte span to CBOR output buffer.
 * \param w Writer context.
 * \param data Input byte span.
 * \param len Number of bytes to write.
 */
static void write_bytes(cbor_writer_t *w, const uint8_t *data, size_t len) {
    if (w->error) return;
    if (w->offset + len > w->size) {
        w->error = true;
        LOG_E(TAG, "Write overflow (need %zu, have %zu)", len, w->size - w->offset);
        return;
    }
    memcpy(w->buffer + w->offset, data, len);
    w->offset += len;
}

/**
 * \brief Encodes CBOR major type and value header.
 * \param w Writer context.
 * \param type CBOR major type.
 * \param value Additional value.
 */
static void write_type_value(cbor_writer_t *w, uint8_t type, uint64_t value) {
    uint8_t major = type << 5;

    if (value < 24) {
        write_byte(w, major | (uint8_t)value);
    } else if (value <= 0xFF) {
        write_byte(w, major | 24);
        write_byte(w, (uint8_t)value);
    } else if (value <= 0xFFFF) {
        write_byte(w, major | 25);
        write_byte(w, (value >> 8) & 0xFF);
        write_byte(w, value & 0xFF);
    } else if (value <= 0xFFFFFFFF) {
        write_byte(w, major | 26);
        write_byte(w, (value >> 24) & 0xFF);
        write_byte(w, (value >> 16) & 0xFF);
        write_byte(w, (value >> 8) & 0xFF);
        write_byte(w, value & 0xFF);
    } else {
        write_byte(w, major | 27);
        write_byte(w, (value >> 56) & 0xFF);
        write_byte(w, (value >> 48) & 0xFF);
        write_byte(w, (value >> 40) & 0xFF);
        write_byte(w, (value >> 32) & 0xFF);
        write_byte(w, (value >> 24) & 0xFF);
        write_byte(w, (value >> 16) & 0xFF);
        write_byte(w, (value >> 8) & 0xFF);
        write_byte(w, value & 0xFF);
    }
}

/**
 * \brief Encodes CBOR unsigned integer.
 * \param w Writer context.
 * \param value Unsigned value.
 */
void cbor_encode_uint(cbor_writer_t *w, uint64_t value) {
    write_type_value(w, CBOR_UNSIGNED, value);
}

/**
 * \brief Encodes CBOR signed integer.
 * \param w Writer context.
 * \param value Signed value.
 */
void cbor_encode_int(cbor_writer_t *w, int64_t value) {
    if (value >= 0) {
        write_type_value(w, CBOR_UNSIGNED, (uint64_t)value);
    } else {
        write_type_value(w, CBOR_NEGATIVE, (uint64_t)(-1 - value));
    }
}

/**
 * \brief Encodes CBOR byte-string.
 * \param w Writer context.
 * \param data Byte payload.
 * \param len Payload length.
 */
void cbor_encode_bytes(cbor_writer_t *w, const uint8_t *data, size_t len) {
    write_type_value(w, CBOR_BYTES, len);
    if (len > 0 && data) {
        write_bytes(w, data, len);
    }
}

/**
 * \brief Encodes CBOR text string.
 * \param w Writer context.
 * \param str Null-terminated string.
 */
void cbor_encode_text(cbor_writer_t *w, const char *str) {
    size_t len = str ? strlen(str) : 0;
    write_type_value(w, CBOR_TEXT, len);
    if (len > 0) {
        write_bytes(w, (const uint8_t *)str, len);
    }
}

/**
 * \brief Encodes CBOR text string with explicit length.
 * \param w Writer context.
 * \param str Text pointer.
 * \param len Text length.
 */
void cbor_encode_text_len(cbor_writer_t *w, const char *str, size_t len) {
    write_type_value(w, CBOR_TEXT, len);
    if (len > 0 && str) {
        write_bytes(w, (const uint8_t *)str, len);
    }
}

/**
 * \brief Encodes CBOR boolean.
 * \param w Writer context.
 * \param value Boolean value.
 */
void cbor_encode_bool(cbor_writer_t *w, bool value) {
    write_byte(w, value ? CBOR_TRUE : CBOR_FALSE);
}

/**
 * \brief Encodes CBOR null.
 * \param w Writer context.
 */
void cbor_encode_null(cbor_writer_t *w) {
    write_byte(w, CBOR_NULL);
}

/**
 * \brief Encodes CBOR array header.
 * \param w Writer context.
 * \param count Element count.
 */
void cbor_encode_array(cbor_writer_t *w, size_t count) {
    write_type_value(w, CBOR_ARRAY, count);
}

/**
 * \brief Encodes CBOR map header.
 * \param w Writer context.
 * \param count Pair count.
 */
void cbor_encode_map(cbor_writer_t *w, size_t count) {
    write_type_value(w, CBOR_MAP, count);
}

/**
 * \brief Encodes COSE P-256 public key map.
 * \param w Writer context.
 * \param x X coordinate (32 bytes).
 * \param y Y coordinate (32 bytes).
 */
void cbor_encode_cose_key_p256(cbor_writer_t *w, const uint8_t *x, const uint8_t *y) {
    // COSE_Key for P-256:
    // {
    //   1: 2,        // kty: EC2
    //   3: -7,       // alg: ES256
    //   -1: 1,       // crv: P-256
    //   -2: x,       // x coordinate (32 bytes)
    //   -3: y        // y coordinate (32 bytes)
    // }
    cbor_encode_map(w, 5);

    cbor_encode_uint(w, 1);    // kty
    cbor_encode_uint(w, 2);    // EC2

    cbor_encode_uint(w, 3);    // alg
    cbor_encode_int(w, -7);    // ES256

    cbor_encode_int(w, -1);    // crv
    cbor_encode_uint(w, 1);    // P-256

    cbor_encode_int(w, -2);    // x
    cbor_encode_bytes(w, x, 32);

    cbor_encode_int(w, -3);    // y
    cbor_encode_bytes(w, y, 32);
}

/**
 * \brief Encodes COSE Ed25519 public key map.
 * \param w Writer context.
 * \param pubkey Public key bytes (32 bytes).
 */
void cbor_encode_cose_key_ed25519(cbor_writer_t *w, const uint8_t *pubkey) {
    // COSE_Key for Ed25519 (OKP - Octet Key Pair):
    // {
    //   1: 1,        // kty: OKP
    //   3: -8,       // alg: EdDSA
    //   -1: 6,       // crv: Ed25519
    //   -2: x        // x: public key (32 bytes)
    // }
    cbor_encode_map(w, 4);

    cbor_encode_uint(w, 1);    // kty
    cbor_encode_uint(w, 1);    // OKP (Octet Key Pair)

    cbor_encode_uint(w, 3);    // alg
    cbor_encode_int(w, -8);    // EdDSA

    cbor_encode_int(w, -1);    // crv
    cbor_encode_uint(w, 6);    // Ed25519

    cbor_encode_int(w, -2);    // x (public key)
    cbor_encode_bytes(w, pubkey, 32);
}

/** \brief CBOR reader implementation. */

/**
 * \brief Initializes CBOR reader state.
 * \param r Reader context.
 * \param data Input buffer.
 * \param size Input size.
 */
void cbor_reader_init(cbor_reader_t *r, const uint8_t *data, size_t size) {
    r->data = data;
    r->size = size;
    r->offset = 0;
    r->error = false;
}

/**
 * \brief Returns whether reader is in error state.
 * \param r Reader context.
 * \return `true` when reader has failed.
 */
bool cbor_reader_error(const cbor_reader_t *r) {
    return r->error;
}

/**
 * \brief Returns whether unread data remains.
 * \param r Reader context.
 * \return `true` if more bytes can be read.
 */
bool cbor_reader_available(const cbor_reader_t *r) {
    return !r->error && r->offset < r->size;
}

/**
 * \brief Peeks major type of next CBOR item.
 * \param r Reader context.
 * \return Major type or `-1` on error.
 */
int cbor_reader_peek_type(const cbor_reader_t *r) {
    if (r->error || r->offset >= r->size) return -1;
    return r->data[r->offset] >> 5;
}

/**
 * \brief Reads one byte from CBOR reader.
 * \param r Reader context.
 * \param b Output byte.
 * \return `true` on success.
 */
static bool read_byte(cbor_reader_t *r, uint8_t *b) {
    if (r->error) return false;
    if (r->offset >= r->size) {
        r->error = true;
        LOG_E(TAG, "Read underflow");
        return false;
    }
    *b = r->data[r->offset++];
    return true;
}

/**
 * \brief Reads CBOR item header and decoded value.
 * \param r Reader context.
 * \param type Output major type.
 * \param value Output decoded additional value.
 * \return `true` on success.
 */
static bool read_type_value(cbor_reader_t *r, uint8_t *type, uint64_t *value) {
    uint8_t initial;
    if (!read_byte(r, &initial)) return false;

    *type = initial >> 5;
    uint8_t info = initial & 0x1F;

    if (info < 24) {
        *value = info;
    } else if (info == 24) {
        uint8_t b;
        if (!read_byte(r, &b)) return false;
        *value = b;
    } else if (info == 25) {
        uint8_t b[2];
        if (!read_byte(r, &b[0]) || !read_byte(r, &b[1])) return false;
        *value = ((uint16_t)b[0] << 8) | b[1];
    } else if (info == 26) {
        uint8_t b[4];
        for (int i = 0; i < 4; i++) {
            if (!read_byte(r, &b[i])) return false;
        }
        *value = ((uint32_t)b[0] << 24) | ((uint32_t)b[1] << 16) |
                 ((uint32_t)b[2] << 8) | b[3];
    } else if (info == 27) {
        uint8_t b[8];
        for (int i = 0; i < 8; i++) {
            if (!read_byte(r, &b[i])) return false;
        }
        *value = ((uint64_t)b[0] << 56) | ((uint64_t)b[1] << 48) |
                 ((uint64_t)b[2] << 40) | ((uint64_t)b[3] << 32) |
                 ((uint64_t)b[4] << 24) | ((uint64_t)b[5] << 16) |
                 ((uint64_t)b[6] << 8) | b[7];
    } else if (info == 31) {
        // Indefinite length - not supported in CTAP2
        r->error = true;
        LOG_E(TAG, "Indefinite length not supported");
        return false;
    } else {
        r->error = true;
        LOG_E(TAG, "Invalid additional info: %d", info);
        return false;
    }

    // CTAP2 canonical CBOR: integers, lengths and counts take the shortest form.
    // Simple values and floats (major type 7) have their own encodings.
    const uint64_t below = info == 24 ? 24 : info == 25 ? 0x100 : info == 26 ? 0x10000
                         : info == 27 ? 0x100000000ull : 0;
    if (*type != CBOR_SIMPLE && *value < below) {
        r->error = true;
        LOG_E(TAG, "Non-canonical length encoding");
        return false;
    }

    return true;
}

/**
 * \brief Reads next CBOR item metadata and optional inline payload pointer.
 * \param r Reader context.
 * \param item Output item descriptor.
 * \return `true` on success.
 */
bool cbor_read_item(cbor_reader_t *r, cbor_item_t *item) {
    uint8_t type;
    uint64_t value;

    if (!read_type_value(r, &type, &value)) return false;

    if (type == CBOR_TAG) {
        // CTAP2 canonical CBOR carries no tags.
        r->error = true;
        return false;
    }

    item->type = type;
    item->value = value;
    item->bytes = NULL;
    item->length = 0;

    // For bytes/text, also read the data pointer
    if (type == CBOR_BYTES || type == CBOR_TEXT) {
        if (value > r->size - r->offset) {
            r->error = true;
            return false;
        }
        item->bytes = r->data + r->offset;
        item->length = value;
        r->offset += value;
    }

    return true;
}

/**
 * \brief Reads CBOR unsigned integer.
 * \param r Reader context.
 * \param value Output value.
 * \return `true` on success.
 */
bool cbor_read_uint(cbor_reader_t *r, uint64_t *value) {
    cbor_item_t item;
    if (!cbor_read_item(r, &item)) return false;
    if (item.type != CBOR_UNSIGNED) {
        r->error = true;
        return false;
    }
    *value = item.value;
    return true;
}

/**
 * \brief Reads CBOR integer (positive or negative).
 * \param r Reader context.
 * \param value Output value.
 * \return `true` on success.
 */
bool cbor_read_int(cbor_reader_t *r, int64_t *value) {
    cbor_item_t item;
    if (!cbor_read_item(r, &item)) return false;

    if (item.type == CBOR_UNSIGNED && item.value <= INT64_MAX) {
        *value = (int64_t)item.value;
    } else if (item.type == CBOR_NEGATIVE && item.value <= INT64_MAX) {
        *value = -1 - (int64_t)item.value;
    } else {
        r->error = true;
        return false;
    }
    return true;
}

/**
 * \brief Reads a byte or text string item of the expected type.
 * \return `true` on success; a wrong type sets the reader error.
 */
static bool read_string_item(cbor_reader_t *r, uint8_t type, cbor_item_t *item) {
    if (!cbor_read_item(r, item)) return false;
    if (item->type != type) {
        r->error = true;
        return false;
    }
    return true;
}

/**
 * \brief Reads CBOR byte-string into optional output buffer.
 * \param r Reader context.
 * \param out Optional output data buffer.
 * \param max_len Output capacity.
 * \param out_len Optional output item length.
 * \return `true` on success; a string longer than `max_len` sets the reader error.
 */
bool cbor_read_bytes(cbor_reader_t *r, uint8_t *out, size_t max_len, size_t *out_len) {
    cbor_item_t item;
    if (!read_string_item(r, CBOR_BYTES, &item)) return false;
    if (item.length > max_len) {
        r->error = true;
        return false;
    }
    if (out && item.length > 0) {
        memcpy(out, item.bytes, item.length);
    }
    if (out_len) *out_len = item.length;
    return true;
}

/**
 * \brief Copies `len` bytes of text and a terminator into `out`.
 */
static void copy_text(char *out, const uint8_t *text, size_t len) {
    if (len > 0) memcpy(out, text, len);
    out[len] = '\0';
}

/**
 * \brief Reads CBOR text string into output buffer.
 * \param r Reader context.
 * \param out Output text buffer.
 * \param max_len Output capacity including terminator.
 * \param out_len Optional output text length.
 * \return `true` on success; a string that does not fit sets the reader error.
 */
bool cbor_read_text(cbor_reader_t *r, char *out, size_t max_len, size_t *out_len) {
    cbor_item_t item;
    if (max_len == 0 || !read_string_item(r, CBOR_TEXT, &item)) {
        r->error = true;
        return false;
    }
    if (item.length > max_len - 1) {
        r->error = true;
        return false;
    }
    copy_text(out, item.bytes, item.length);
    if (out_len) *out_len = item.length;
    return true;
}

/**
 * \brief Reads a CBOR text string and keeps the longest prefix that fits and
 *        ends on a UTF-8 character boundary.
 * \param r Reader context.
 * \param out Output text buffer.
 * \param max_len Output capacity including terminator.
 * \return `true` on success.
 */
bool cbor_read_text_prefix(cbor_reader_t *r, char *out, size_t max_len) {
    cbor_item_t item;
    if (max_len == 0 || !read_string_item(r, CBOR_TEXT, &item)) {
        r->error = true;
        return false;
    }
    size_t len = item.length;
    if (len > max_len - 1) {
        len = max_len - 1;
        // Back up over UTF-8 continuation bytes (10xxxxxx) to a character start.
        while (len > 0 && (item.bytes[len] & 0xC0) == 0x80) len--;
    }
    copy_text(out, item.bytes, len);
    return true;
}

/**
 * \brief Reads a text map key. A key longer than the buffer is consumed and
 *        yields an empty string, which matches no key the caller knows.
 * \param r Reader context.
 * \param out Output key buffer.
 * \param max_len Output capacity including terminator.
 * \return `true` on success.
 */
bool cbor_read_key(cbor_reader_t *r, char *out, size_t max_len) {
    cbor_item_t item;
    if (max_len == 0 || !read_string_item(r, CBOR_TEXT, &item)) {
        r->error = true;
        return false;
    }
    copy_text(out, item.bytes, item.length < max_len ? item.length : 0);
    return true;
}

/**
 * \brief Reads CBOR boolean simple value.
 * \param r Reader context.
 * \param value Output boolean.
 * \return `true` on success.
 */
bool cbor_read_bool(cbor_reader_t *r, bool *value) {
    uint8_t b;
    if (!read_byte(r, &b)) return false;

    if (b == CBOR_FALSE) {
        *value = false;
        return true;
    } else if (b == CBOR_TRUE) {
        *value = true;
        return true;
    }

    r->error = true;
    return false;
}

/** \brief Encoded items per map pair (key and value) and per array element. */
#define CBOR_ITEMS_PER_MAP_PAIR      2
#define CBOR_ITEMS_PER_ARRAY_ELEMENT 1

/**
 * \brief Reads a container header and returns its declared entry count.
 *
 * Every encoded item takes at least one byte, so a count whose entries
 * cannot fit in the unread input is malformed and sets the reader error.
 * \param r Reader context.
 * \param type Expected major type (`CBOR_MAP` or `CBOR_ARRAY`).
 * \param items_per_entry Encoded items per entry.
 * \return Entry count or `-1` on error.
 */
static int read_container_count(cbor_reader_t *r, uint8_t type, size_t items_per_entry) {
    cbor_item_t item;
    if (!cbor_read_item(r, &item)) return -1;
    if (item.type != type || item.value > (r->size - r->offset) / items_per_entry) {
        r->error = true;
        return -1;
    }
    return (int)item.value;
}

/**
 * \brief Reads CBOR map header and returns pair count.
 * \param r Reader context.
 * \return Map pair count, or `-1` on error or when the pairs cannot fit in
 *         the unread input.
 */
int cbor_read_map(cbor_reader_t *r) {
    return read_container_count(r, CBOR_MAP, CBOR_ITEMS_PER_MAP_PAIR);
}

/**
 * \brief Reads CBOR array header and returns element count.
 * \param r Reader context.
 * \return Element count, or `-1` on error or when the elements cannot fit
 *         in the unread input.
 */
int cbor_read_array(cbor_reader_t *r) {
    return read_container_count(r, CBOR_ARRAY, CBOR_ITEMS_PER_ARRAY_ELEMENT);
}

/** \brief Defensive limits for recursive container skipping. */
#define CBOR_MAX_RECURSION_DEPTH 8
#define CBOR_MAX_CONTAINER_SIZE  256

static bool cbor_skip_item_impl(cbor_reader_t *r, uint8_t depth) {
    if (depth > CBOR_MAX_RECURSION_DEPTH) {
        LOG_W(TAG, "Max recursion depth exceeded");
        r->error = true;
        return false;
    }

    cbor_item_t item;
    if (!cbor_read_item(r, &item)) return false;

    // For containers, skip all nested items with limits
    if (item.type == CBOR_ARRAY) {
        if (item.value > CBOR_MAX_CONTAINER_SIZE) {
            LOG_W(TAG, "Array too large: %llu", (unsigned long long)item.value);
            r->error = true;
            return false;
        }
        for (uint64_t i = 0; i < item.value; i++) {
            if (!cbor_skip_item_impl(r, depth + 1)) return false;
        }
    } else if (item.type == CBOR_MAP) {
        if (item.value > CBOR_MAX_CONTAINER_SIZE) {
            LOG_W(TAG, "Map too large: %llu", (unsigned long long)item.value);
            r->error = true;
            return false;
        }
        for (uint64_t i = 0; i < item.value * 2; i++) {
            if (!cbor_skip_item_impl(r, depth + 1)) return false;
        }
    }
    // Bytes/text data already consumed by read_item

    return true;
}

/**
 * \brief Skips one complete CBOR item including nested container content.
 * \param r Reader context.
 * \return `true` on success, otherwise `false`.
 */
bool cbor_skip_item(cbor_reader_t *r) {
    return cbor_skip_item_impl(r, 0);
}

/**
 * \brief Reads a platform keyAgreement COSE_Key: EC2 on P-256 with 32-byte
 *        x and y, alg ECDH-ES+HKDF-256 when present (CTAP 2.1 6.5.6).
 * \param r Reader positioned at the COSE_Key map.
 * \param x Output x coordinate.
 * \param y Output y coordinate.
 * \param valid Output: `true` when the key has the required form.
 * \return `false` on malformed CBOR.
 */
bool cbor_read_cose_key_agreement(cbor_reader_t *r, uint8_t x[32], uint8_t y[32], bool *valid) {
    const int count = cbor_read_map(r);
    if (count < 0) return false;
    int64_t kty = 0, crv = 0, alg = COSE_ALG_ECDH_ES_HKDF_256;
    size_t x_len = 0, y_len = 0;
    for (int i = 0; i < count; i++) {
        int64_t label;
        if (!cbor_read_int(r, &label)) return false;
        bool ok;
        switch (label) {
            case COSE_KEY_LABEL_KTY: ok = cbor_read_int(r, &kty); break;
            case COSE_KEY_LABEL_ALG: ok = cbor_read_int(r, &alg); break;
            case COSE_KEY_LABEL_CRV: ok = cbor_read_int(r, &crv); break;
            case COSE_KEY_LABEL_X: ok = cbor_read_bytes(r, x, 32, &x_len); break;
            case COSE_KEY_LABEL_Y: ok = cbor_read_bytes(r, y, 32, &y_len); break;
            default: ok = cbor_skip_item(r); break;
        }
        if (!ok) return false;
    }
    *valid = kty == COSE_KEY_TYPE_EC2 && crv == COSE_CRV_P256 &&
             alg == COSE_ALG_ECDH_ES_HKDF_256 && x_len == 32 && y_len == 32;
    return true;
}
