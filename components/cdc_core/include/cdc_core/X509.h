/**
 * \file X509.h
 * \brief Writer for small X.509 v3 certificates (attestation, SCP11), and the
 *        fields needed to sign with a certificate or to check a chain.
 *
 * Pure DER (ITU-T X.690), no crypto: the caller signs.
 */

#pragma once

#include <cstddef>
#include <cstdint>

namespace cdc::x509 {

/** \brief A view of bytes the caller keeps alive. */
struct Span {
    const uint8_t* data = nullptr;
    size_t len = 0;
};

/**
 * \brief Writes DER from the end of a buffer to its start, so that a length
 *        is known when its header is written. Write the last element first.
 */
class DerWriter {
public:
    DerWriter(uint8_t* buf, size_t cap) : buf_(buf), cap_(cap), pos_(cap) {}

    void raw(const void* data, size_t len);
    void raw(Span s) { raw(s.data, s.len); }
    void byte(uint8_t b) { raw(&b, 1); }
    /** \brief Puts tag and length in front of everything written since size() was \p mark. */
    void wrap(uint8_t tag, size_t mark);
    /** \brief A non-negative INTEGER from a big-endian number; leading zeros are dropped. */
    void integer(const uint8_t* be, size_t len);

    /** \brief `false` once something did not fit. */
    bool ok() const { return ok_; }
    size_t size() const { return cap_ - pos_; }
    const uint8_t* data() const { return buf_ + pos_; }

private:
    uint8_t* buf_;
    size_t cap_;
    size_t pos_;
    bool ok_ = true;
};

enum class KeyType : uint8_t { Rsa, P256, P384, Ed25519, X25519 };

/** \brief A public key. */
struct PublicKey {
    KeyType type;
    Span key;            ///< Uncompressed point, RFC 7748 / RFC 8032 key, or the RSA modulus.
    Span exponent = {};  ///< RSA only.
};

struct Extension {
    Span oid;  ///< Content octets of the OBJECT IDENTIFIER.
    bool critical;
    Span value;  ///< Content of the extnValue OCTET STRING.
};

struct Certificate {
    Span serial;   ///< Big-endian, positive.
    Span issuer;   ///< DER Name.
    Span subject;  ///< DER Name.
    PublicKey key;
    const Extension* extensions;
    size_t extensionCount;
};

/// Longest signature value (RSA-4096).
inline constexpr size_t SIGNATURE_MAX = 512;

/**
 * \brief Signs \p tbs for the algorithm of \ref build() and writes the
 *        signature value: DER for ECDSA, raw for Ed25519 and RSA.
 * \param sig SIGNATURE_MAX bytes.
 */
using SignFn = bool (*)(void* ctx, const uint8_t* tbs, size_t len, uint8_t* sig, size_t* sigLen);

/** \brief Writes a Name with one commonName (UTF8String). \param[in,out] len Capacity of \p out; the length. */
[[nodiscard]] bool commonName(const char* cn, uint8_t* out, size_t* len);

/** \brief Writes the SubjectPublicKeyInfo of \p key in front of what \p w holds. */
void writePublicKeyInfo(DerWriter& w, const PublicKey& key);

/** \brief Encodes the ECDSA signature \p rs (r, s, each half of \p len bytes) as DER. */
[[nodiscard]] bool ecdsaSignature(const uint8_t* rs, size_t len, uint8_t* out, size_t* outLen);

/**
 * \brief Builds a certificate without a well-defined expiration date (RFC 5280
 *        4.1.2.5).
 * \param signer Key type of the issuer. The signature is
 *        sha256WithRSAEncryption, ecdsa-with-SHA256 or Ed25519.
 * \param[in,out] outLen Capacity of \p out; the length on success.
 * \return `false` without room or memory, for an X25519 signer or when \p sign fails.
 */
[[nodiscard]] bool build(const Certificate& cert, KeyType signer, SignFn sign, void* ctx, uint8_t* out,
                         size_t* outLen);

/** \brief Parts of a certificate, as they stand in it. */
struct View {
    Span subject;        ///< DER Name.
    Span publicKeyInfo;  ///< DER SubjectPublicKeyInfo.
    Span tbs;            ///< DER TBSCertificate, the signed bytes.
    Span serial;         ///< Content of the serial number INTEGER.
    Span tbsAlgorithm;   ///< DER AlgorithmIdentifier inside the signed bytes.
    Span algorithm;      ///< DER AlgorithmIdentifier next to the signature.
    Span signature;      ///< Content of the signature BIT STRING.
    Span optional;       ///< What follows the public key in the signed bytes; see extension().
};

/** \brief Finds the parts of one DER certificate; checks its structure, not its signature. */
[[nodiscard]] bool parse(const uint8_t* cert, size_t len, View* out);

/**
 * \brief Finds an extension of \p cert.
 * \param oid Content octets of the OBJECT IDENTIFIER.
 * \param value Content of the extnValue OCTET STRING, empty when the certificate has no such extension.
 * \return `false` when the extensions are malformed or \p oid is there twice.
 */
[[nodiscard]] bool extension(const View& cert, Span oid, Span* value);

/** \brief The point (P256_POINT_LEN bytes) of a P-256 SubjectPublicKeyInfo, null for any other key. */
const uint8_t* p256Point(Span publicKeyInfo);

/**
 * \brief The ecdsa-with-SHA256 signature of \p cert as r, s.
 * \param rs 2 * \p len bytes, big endian.
 * \return `false` for another algorithm or a malformed signature.
 */
[[nodiscard]] bool ecdsaSha256Signature(const View& cert, uint8_t* rs, size_t len);

/** \brief basicConstraints with cA TRUE. \param pathLen pathLenConstraint, UINT8_MAX without one. */
[[nodiscard]] bool isAuthority(const View& cert, uint8_t* pathLen);

}  // namespace cdc::x509
