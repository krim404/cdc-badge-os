#include "cdc_core/X509.h"

#include "cdc_core/Raii.h"

#include <cstring>

namespace cdc::x509 {
namespace {

constexpr uint8_t BOOLEAN = 0x01;
constexpr uint8_t INTEGER = 0x02;
constexpr uint8_t BIT_STRING = 0x03;
constexpr uint8_t OCTET_STRING = 0x04;
constexpr uint8_t UTF8_STRING = 0x0C;
constexpr uint8_t SEQUENCE = 0x30;
constexpr uint8_t SET = 0x31;
constexpr uint8_t VERSION = 0xA0;     // [0] EXPLICIT
constexpr uint8_t EXTENSIONS = 0xA3;  // [3] EXPLICIT

constexpr uint8_t CRITICAL[] = {0x01, 0x01, 0xFF};
constexpr uint8_t VERSION_3[] = {VERSION, 0x03, INTEGER, 0x01, 0x02};
constexpr uint8_t OID_BASIC_CONSTRAINTS[] = {0x55, 0x1D, 0x13};
constexpr uint8_t OID_COMMON_NAME[] = {0x06, 0x03, 0x55, 0x04, 0x03};

// UTCTime 260101000000Z to GeneralizedTime 99991231235959Z.
constexpr uint8_t VALIDITY[] = {SEQUENCE, 0x20, 0x17, 0x0D, '2', '6', '0', '1', '0', '1', '0', '0',
                                '0',      '0',  '0',  '0',  'Z', 0x18, 0x0F, '9', '9', '9', '9', '1',
                                '2',      '3',  '1',  '2',  '3', '5', '9', '5', '9', 'Z'};

// AlgorithmIdentifier of public keys (RFC 8017, 5480, 8410).
constexpr uint8_t KEY_RSA[] = {0x30, 0x0D, 0x06, 0x09, 0x2A, 0x86, 0x48, 0x86, 0xF7, 0x0D, 0x01, 0x01, 0x01, 0x05, 0x00};
constexpr uint8_t KEY_P256[] = {0x30, 0x13, 0x06, 0x07, 0x2A, 0x86, 0x48, 0xCE, 0x3D, 0x02, 0x01,
                                0x06, 0x08, 0x2A, 0x86, 0x48, 0xCE, 0x3D, 0x03, 0x01, 0x07};
constexpr uint8_t KEY_P384[] = {0x30, 0x10, 0x06, 0x07, 0x2A, 0x86, 0x48, 0xCE, 0x3D,
                                0x02, 0x01, 0x06, 0x05, 0x2B, 0x81, 0x04, 0x00, 0x22};
constexpr uint8_t KEY_X25519[] = {0x30, 0x05, 0x06, 0x03, 0x2B, 0x65, 0x6E};
constexpr uint8_t KEY_ED25519[] = {0x30, 0x05, 0x06, 0x03, 0x2B, 0x65, 0x70};

// AlgorithmIdentifier of signatures (RFC 8017, 5758, 8410).
constexpr uint8_t SIG_RSA[] = {0x30, 0x0D, 0x06, 0x09, 0x2A, 0x86, 0x48, 0x86, 0xF7, 0x0D, 0x01, 0x01, 0x0B, 0x05, 0x00};
constexpr uint8_t SIG_ECDSA[] = {0x30, 0x0A, 0x06, 0x08, 0x2A, 0x86, 0x48, 0xCE, 0x3D, 0x04, 0x03, 0x02};

template <size_t N>
constexpr Span span(const uint8_t (&bytes)[N]) { return {bytes, N}; }

Span keyAlgorithm(KeyType type) {
    switch (type) {
        case KeyType::Rsa: return span(KEY_RSA);
        case KeyType::P256: return span(KEY_P256);
        case KeyType::P384: return span(KEY_P384);
        case KeyType::Ed25519: return span(KEY_ED25519);
        case KeyType::X25519: return span(KEY_X25519);
    }
    return {};
}

/** Empty for a key type that does not sign. */
Span signatureAlgorithm(KeyType type) {
    switch (type) {
        case KeyType::Rsa: return span(SIG_RSA);
        case KeyType::P256:
        case KeyType::P384: return span(SIG_ECDSA);
        case KeyType::Ed25519: return span(KEY_ED25519);
        case KeyType::X25519: break;
    }
    return {};
}

/** Turns everything written since \p mark into a BIT STRING of whole bytes. */
void wrapBits(DerWriter& w, size_t mark) {
    w.byte(0);
    w.wrap(BIT_STRING, mark);
}

void writeExtension(DerWriter& w, const Extension& ext) {
    const size_t mark = w.size();
    w.raw(ext.value);
    w.wrap(OCTET_STRING, mark);
    if (ext.critical) w.raw(span(CRITICAL));
    const size_t oid = w.size();
    w.raw(ext.oid);
    w.wrap(0x06, oid);
    w.wrap(SEQUENCE, mark);
}

/** The TBSCertificate, last field first. */
void writeTbs(DerWriter& w, const Certificate& cert, Span signature) {
    if (cert.extensionCount > 0) {
        for (size_t i = cert.extensionCount; i-- > 0;) writeExtension(w, cert.extensions[i]);
        w.wrap(SEQUENCE, 0);
        w.wrap(EXTENSIONS, 0);
    }
    writePublicKeyInfo(w, cert.key);
    w.raw(cert.subject);
    w.raw(span(VALIDITY));
    w.raw(cert.issuer);
    w.raw(signature);
    w.integer(cert.serial.data, cert.serial.len);
    w.raw(span(VERSION_3));
    w.wrap(SEQUENCE, 0);
}

/** Reads the element at the start of \p in and removes it. \p whole includes the header. */
bool readElement(Span& in, uint8_t tag, Span* whole, Span* content) {
    if (in.len < 2 || in.data[0] != tag) return false;
    size_t header = 2;
    size_t len = in.data[1];
    if (len >= 0x80) {
        const size_t count = len & 0x7F;
        if (count == 0 || count > 2 || in.len < 2 + count) return false;
        len = 0;
        for (size_t i = 0; i < count; ++i) len = len << 8 | in.data[2 + i];
        header += count;
    }
    if (len > in.len - header) return false;
    if (whole) *whole = {in.data, header + len};
    if (content) *content = {in.data + header, len};
    in = {in.data + header + len, in.len - header - len};
    return true;
}

bool equal(Span a, Span b) { return a.len == b.len && std::memcmp(a.data, b.data, a.len) == 0; }

/** Reads a non-negative INTEGER into \p len bytes, big endian. */
bool readUnsigned(Span& in, uint8_t* out, size_t len) {
    Span value;
    if (!readElement(in, INTEGER, nullptr, &value) || value.len == 0 || (value.data[0] & 0x80)) return false;
    while (value.len > 0 && value.data[0] == 0) value = {value.data + 1, value.len - 1};
    if (value.len > len) return false;
    std::memset(out, 0, len - value.len);
    std::memcpy(out + len - value.len, value.data, value.len);
    return true;
}

}  // namespace

void DerWriter::raw(const void* data, size_t len) {
    if (!ok_ || len > pos_) {
        ok_ = false;
        return;
    }
    pos_ -= len;
    if (len > 0) std::memcpy(buf_ + pos_, data, len);
}

void DerWriter::wrap(uint8_t tag, size_t mark) {
    const size_t len = size() - mark;
    if (len > 0xFFFF) {
        ok_ = false;
        return;
    }
    byte(static_cast<uint8_t>(len));
    if (len > 0xFF) byte(static_cast<uint8_t>(len >> 8));
    if (len >= 0x80) byte(len > 0xFF ? 0x82 : 0x81);
    byte(tag);
}

void DerWriter::integer(const uint8_t* be, size_t len) {
    const size_t mark = size();
    while (len > 0 && be[0] == 0) {
        ++be;
        --len;
    }
    raw(be, len);
    if (len == 0 || (be[0] & 0x80)) byte(0);
    wrap(INTEGER, mark);
}

bool commonName(const char* cn, uint8_t* out, size_t* len) {
    DerWriter w(out, *len);
    w.raw(cn, std::strlen(cn));
    w.wrap(UTF8_STRING, 0);
    w.raw(span(OID_COMMON_NAME));
    w.wrap(SEQUENCE, 0);
    w.wrap(SET, 0);
    w.wrap(SEQUENCE, 0);
    if (!w.ok()) return false;
    *len = w.size();
    std::memmove(out, w.data(), w.size());
    return true;
}

void writePublicKeyInfo(DerWriter& w, const PublicKey& key) {
    const size_t mark = w.size();
    if (key.type == KeyType::Rsa) {
        w.integer(key.exponent.data, key.exponent.len);
        w.integer(key.key.data, key.key.len);
        w.wrap(SEQUENCE, mark);
    } else {
        w.raw(key.key);
    }
    wrapBits(w, mark);
    w.raw(keyAlgorithm(key.type));
    w.wrap(SEQUENCE, mark);
}

bool ecdsaSignature(const uint8_t* rs, size_t len, uint8_t* out, size_t* outLen) {
    DerWriter w(out, *outLen);
    w.integer(rs + len / 2, len / 2);
    w.integer(rs, len / 2);
    w.wrap(SEQUENCE, 0);
    if (!w.ok()) return false;
    *outLen = w.size();
    std::memmove(out, w.data(), w.size());
    return true;
}

bool build(const Certificate& cert, KeyType signer, SignFn sign, void* ctx, uint8_t* out, size_t* outLen) {
    const Span algorithm = signatureAlgorithm(signer);
    if (algorithm.len == 0) return false;
    auto work = core::psramAlloc<uint8_t>(SIGNATURE_MAX + *outLen);
    if (!work) return false;
    uint8_t* sig = work.get();
    DerWriter tbs(sig + SIGNATURE_MAX, *outLen);
    writeTbs(tbs, cert, algorithm);
    size_t sigLen = 0;
    if (!tbs.ok() || !sign(ctx, tbs.data(), tbs.size(), sig, &sigLen)) return false;

    DerWriter w(out, *outLen);
    w.raw(sig, sigLen);
    wrapBits(w, 0);
    w.raw(algorithm);
    w.raw(tbs.data(), tbs.size());
    w.wrap(SEQUENCE, 0);
    if (!w.ok()) return false;
    *outLen = w.size();
    std::memmove(out, w.data(), w.size());
    return true;
}

bool parse(const uint8_t* cert, size_t len, View* out) {
    Span in{cert, len};
    Span body;
    Span tbs;
    if (!readElement(in, SEQUENCE, nullptr, &body) || in.len != 0 || !readElement(body, SEQUENCE, &out->tbs, &tbs) ||
        !readElement(body, SEQUENCE, &out->algorithm, nullptr) ||
        !readElement(body, BIT_STRING, nullptr, &out->signature) || body.len != 0) {
        return false;
    }
    (void)readElement(tbs, VERSION, nullptr, nullptr);  // absent in v1
    const bool ok = readElement(tbs, INTEGER, nullptr, &out->serial) &&
                    readElement(tbs, SEQUENCE, &out->tbsAlgorithm, nullptr) &&
                    readElement(tbs, SEQUENCE, nullptr, nullptr) &&  // issuer
                    readElement(tbs, SEQUENCE, nullptr, nullptr) &&  // validity
                    readElement(tbs, SEQUENCE, &out->subject, nullptr) &&
                    readElement(tbs, SEQUENCE, &out->publicKeyInfo, nullptr);
    out->optional = tbs;
    return ok;
}

bool extension(const View& cert, Span oid, Span* value) {
    *value = {};
    if (cert.optional.len == 0) return true;
    Span in = cert.optional;
    Span wrapper;
    Span list;
    if (!readElement(in, EXTENSIONS, nullptr, &wrapper) || in.len != 0 ||
        !readElement(wrapper, SEQUENCE, nullptr, &list) || wrapper.len != 0) {
        return false;
    }
    while (list.len > 0) {
        Span entry;
        Span id;
        Span content;
        if (!readElement(list, SEQUENCE, nullptr, &entry) || !readElement(entry, 0x06, nullptr, &id)) return false;
        (void)readElement(entry, BOOLEAN, nullptr, nullptr);  // critical, absent when false
        if (!readElement(entry, OCTET_STRING, nullptr, &content) || entry.len != 0) return false;
        if (!equal(id, oid)) continue;
        if (value->data) return false;
        *value = content;
    }
    return true;
}

const uint8_t* p256Point(Span publicKeyInfo) {
    constexpr size_t POINT_LEN = 65;
    Span body;
    Span algorithm;
    Span bits;
    if (!readElement(publicKeyInfo, SEQUENCE, nullptr, &body) || !readElement(body, SEQUENCE, &algorithm, nullptr) ||
        !readElement(body, BIT_STRING, nullptr, &bits) || body.len != 0 || !equal(algorithm, span(KEY_P256)) ||
        bits.len != 1 + POINT_LEN || bits.data[0] != 0) {
        return nullptr;
    }
    return bits.data + 1;
}

bool ecdsaSha256Signature(const View& cert, uint8_t* rs, size_t len) {
    if (!equal(cert.algorithm, span(SIG_ECDSA)) || !equal(cert.tbsAlgorithm, span(SIG_ECDSA)) ||
        cert.signature.len < 1 || cert.signature.data[0] != 0) {
        return false;
    }
    Span in{cert.signature.data + 1, cert.signature.len - 1};
    Span body;
    return readElement(in, SEQUENCE, nullptr, &body) && in.len == 0 && readUnsigned(body, rs, len) &&
           readUnsigned(body, rs + len, len) && body.len == 0;
}

bool isAuthority(const View& cert, uint8_t* pathLen) {
    Span value;
    Span body;
    Span ca;
    if (!extension(cert, span(OID_BASIC_CONSTRAINTS), &value) || !readElement(value, SEQUENCE, nullptr, &body) ||
        value.len != 0 || !readElement(body, BOOLEAN, nullptr, &ca) || ca.len != 1 || ca.data[0] != 0xFF) {
        return false;
    }
    *pathLen = UINT8_MAX;
    return body.len == 0 || (readUnsigned(body, pathLen, 1) && body.len == 0);
}

}  // namespace cdc::x509
