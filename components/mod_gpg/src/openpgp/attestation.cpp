#include "attestation.h"
#include "trng.h"

#include "cdc_core/Bytes.h"
#include "cdc_core/Raii.h"
#include "cdc_scard/mgmt.h"

#include <cstdio>
#include <cstring>

namespace cdc::mod_gpg {
namespace {

using x509::DerWriter;
using x509::Span;

constexpr char AUTHORITY_NAME[] = "CDC Badge OpenPGP Attestation";
constexpr size_t CN_MAX = 64;
constexpr size_t SERIAL_LEN = 16;
constexpr uint8_t SOURCE_GENERATED = 1;
constexpr uint8_t FORM_FACTOR_UNSPECIFIED = 0;

constexpr uint8_t TAG_OCTET_STRING = 0x04;
constexpr uint8_t TAG_UTF8_STRING = 0x0C;

// Content octets of the extension OIDs.
constexpr uint8_t OID_BASIC_CONSTRAINTS[] = {0x55, 0x1D, 0x13};
constexpr uint8_t OID_KEY_USAGE[] = {0x55, 0x1D, 0x0F};
constexpr uint8_t OID_STATEMENT[] = {0x2B, 0x06, 0x01, 0x04, 0x01, 0x82, 0xC4, 0x0A, 0x05};  // 1.3.6.1.4.1.41482.5

// cA TRUE, pathLenConstraint 0; keyCertSign.
constexpr uint8_t CA_CONSTRAINTS[] = {0x30, 0x06, 0x01, 0x01, 0xFF, 0x02, 0x01, 0x00};
constexpr uint8_t CA_KEY_USAGE[] = {0x03, 0x02, 0x02, 0x04};

// DigestInfo of SHA-256 (RFC 8017 9.2) in front of the hash.
constexpr uint8_t SHA256_DIGEST_INFO[] = {0x30, 0x31, 0x30, 0x0D, 0x06, 0x09, 0x60, 0x86, 0x48, 0x01,
                                          0x65, 0x03, 0x04, 0x02, 0x01, 0x05, 0x00, 0x04, 0x20};

template <size_t N>
constexpr Span span(const uint8_t (&bytes)[N]) { return {bytes, N}; }

/** A DER Name on the stack. */
struct Name {
    uint8_t bytes[CN_MAX];
    size_t len = sizeof(bytes);
    const bool ok;

    explicit Name(const char* cn) : ok(x509::commonName(cn, bytes, &len)) {}
    Span view() const { return {bytes, len}; }
};

/** The extensions of a statement with room for their OIDs and values; starts zeroed. */
struct Statement {
    static constexpr size_t MAX = 9;
    static constexpr size_t OID_LEN = sizeof(OID_STATEMENT) + 1;
    uint8_t oids[MAX][OID_LEN];
    uint8_t values[MAX][64];
    x509::Extension list[MAX];
    size_t count;
    bool overflow;

    /** Adds extension .5.\p id; \p write fills in its value. */
    template <typename Write>
    void add(uint8_t id, Write write) {
        std::memcpy(oids[count], OID_STATEMENT, sizeof(OID_STATEMENT));
        oids[count][OID_LEN - 1] = id;
        DerWriter w(values[count], sizeof(values[count]));
        write(w);
        overflow = overflow || !w.ok();
        list[count] = {span(oids[count]), false, {w.data(), w.size()}};
        ++count;
    }
    void addBytes(uint8_t id, uint8_t tag, const void* data, size_t len) {
        add(id, [&](DerWriter& w) {
            w.raw(data, len);
            w.wrap(tag, 0);
        });
    }
    void addNumber(uint8_t id, const uint8_t* be, size_t len) {
        add(id, [&](DerWriter& w) { w.integer(be, len); });
    }
};

/** x509::SignFn with the attestation key. */
bool signTbs(void* ctx, const uint8_t* tbs, size_t len, uint8_t* sig, size_t* sigLen) {
    const SoftKey& key = *static_cast<const SoftKey*>(ctx);
    uint8_t info[sizeof(SHA256_DIGEST_INFO) + crypto::SHA256_LEN];
    std::memcpy(info, SHA256_DIGEST_INFO, sizeof(SHA256_DIGEST_INFO));
    uint8_t* hash = info + sizeof(SHA256_DIGEST_INFO);
    if (!crypto::sha256(tbs, len, hash)) return false;
    if (key.alg == SoftAlg::Rsa) {
        return crypto::rsaSign(key.secret, key.secretLen, info, sizeof(info), sig, x509::SIGNATURE_MAX, sigLen);
    }
    uint8_t rs[SOFT_SIG_MAX];
    const size_t rsLen = softEcdsaSign(key, hash, crypto::SHA256_LEN, rs);
    *sigLen = x509::SIGNATURE_MAX;
    return rsLen != 0 && x509::ecdsaSignature(rs, rsLen, sig, sigLen);
}

bool issue(const SoftKey& authority, x509::Certificate cert, uint8_t* out, size_t* len) {
    uint8_t serial[SERIAL_LEN];
    if (!gpg_trng_random(serial, sizeof(serial))) return false;
    serial[0] = (serial[0] & 0x7F) | 0x40;
    cert.serial = span(serial);
    const x509::KeyType signer = authority.alg == SoftAlg::Rsa    ? x509::KeyType::Rsa
                                 : authority.alg == SoftAlg::P384 ? x509::KeyType::P384
                                                                  : x509::KeyType::P256;
    return x509::build(cert, signer, signTbs, const_cast<SoftKey*>(&authority), out, len);
}

}  // namespace

bool attestationCertMatches(const uint8_t* cert, size_t len, const SoftKey& authority, Span* subject) {
    x509::View view;
    if (!x509::parse(cert, len, &view)) return false;
    auto rsa = core::wipedPsramAlloc<SoftRsaPublic>();
    auto buf = core::psramAlloc<uint8_t>(view.publicKeyInfo.len);
    x509::PublicKey key;
    if (!rsa || !buf || !softPublicKey(authority, rsa.get(), &key)) return false;
    DerWriter w(buf.get(), view.publicKeyInfo.len);
    x509::writePublicKeyInfo(w, key);
    if (!w.ok() || w.size() != view.publicKeyInfo.len ||
        std::memcmp(w.data(), view.publicKeyInfo.data, w.size()) != 0) {
        return false;
    }
    *subject = view.subject;
    return true;
}

bool attestationIssueAuthority(const SoftKey& authority, uint8_t* out, size_t* len) {
    const Name name(AUTHORITY_NAME);
    const x509::Extension extensions[] = {{span(OID_BASIC_CONSTRAINTS), true, span(CA_CONSTRAINTS)},
                                          {span(OID_KEY_USAGE), true, span(CA_KEY_USAGE)}};
    auto rsa = core::wipedPsramAlloc<SoftRsaPublic>();
    x509::PublicKey key;
    if (!name.ok || !rsa || !softPublicKey(authority, rsa.get(), &key)) return false;
    return issue(authority, {{}, name.view(), name.view(), key, extensions, 2}, out, len);
}

bool attestationIssue(const SoftKey& authority, Span issuer, const AttestedKey& key, uint8_t* out, size_t* len) {
    char cn[CN_MAX / 2 + 8];
    std::snprintf(cn, sizeof(cn), "%s %s", AUTHORITY_NAME, key.role);
    const Name subject(cn);
    static constexpr uint8_t VERSION[] = {SCARD_YK_VERSION_MAJOR, SCARD_YK_VERSION_MINOR, SCARD_YK_VERSION_PATCH};
    auto st = core::wipedPsramAlloc<Statement>();
    if (!subject.ok || !st) return false;
    st->addBytes(1, TAG_UTF8_STRING, key.cardholder, std::strlen(key.cardholder));
    st->addNumber(2, &SOURCE_GENERATED, 1);
    st->addBytes(3, TAG_OCTET_STRING, VERSION, sizeof(VERSION));
    st->addBytes(4, TAG_OCTET_STRING, key.fingerprint, OPENPGP_FINGERPRINT_SIZE);
    st->addBytes(5, TAG_OCTET_STRING, key.generated, 4);
    if (key.signatures) {
        uint8_t counter[4];
        core::writeBe32(counter, *key.signatures);
        st->addNumber(6, counter, sizeof(counter));
    }
    st->addNumber(7, key.serial, 4);
    st->addBytes(8, TAG_OCTET_STRING, &key.uif, 1);
    st->addBytes(9, TAG_OCTET_STRING, &FORM_FACTOR_UNSPECIFIED, 1);
    return !st->overflow && issue(authority, {{}, issuer, subject.view(), key.key, st->list, st->count}, out, len);
}

}  // namespace cdc::mod_gpg
