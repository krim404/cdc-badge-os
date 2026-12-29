#include "piv_attest.h"
#include "piv_objects.h"
#include "piv_tlv.h"

#include "cdc_core/Crypto.h"
#include "cdc_core/Raii.h"
#include "cdc_core/WipedPsram.h"
#include "cdc_core/X509.h"
#include "cdc_log.h"

#include <cstdio>
#include <cstring>

namespace cdc::mod_piv {
namespace {

using x509::Span;

const char* const TAG = "PIV";

constexpr char kAuthorityName[] = "CDC Badge PIV Attestation";
constexpr size_t kNameMax = 64;
constexpr size_t kSerialLen = 16;
constexpr uint8_t kFormFactorUnknown = 0;

// Certificate object: 70 <DER certificate> 71 01 <0: not compressed> FE 00.
constexpr uint32_t kTagCertificate = 0x70;
constexpr uint32_t kTagCertInfo = 0x71;
constexpr uint32_t kTagLrc = 0xFE;
constexpr uint8_t kNotCompressed = 0;

// Content octets of the extension OIDs: X.509, and 1.3.6.1.4.1.41482.3.x.
constexpr uint8_t kOidBasicConstraints[] = {0x55, 0x1D, 0x13};
constexpr uint8_t kOidKeyUsage[] = {0x55, 0x1D, 0x0F};
#define PIV_YUBICO_OID(x) {0x2B, 0x06, 0x01, 0x04, 0x01, 0x82, 0xC4, 0x0A, 0x03, x}
constexpr uint8_t kOidVersion[] = PIV_YUBICO_OID(0x03);
constexpr uint8_t kOidSerial[] = PIV_YUBICO_OID(0x07);
constexpr uint8_t kOidPolicy[] = PIV_YUBICO_OID(0x08);
constexpr uint8_t kOidFormFactor[] = PIV_YUBICO_OID(0x09);
#undef PIV_YUBICO_OID

// cA TRUE, pathLenConstraint 0; keyCertSign.
constexpr uint8_t kCaConstraints[] = {0x30, 0x06, 0x01, 0x01, 0xFF, 0x02, 0x01, 0x00};
constexpr uint8_t kCaKeyUsage[] = {0x03, 0x02, 0x02, 0x04};

// DigestInfo of SHA-256 (RFC 8017 9.2) in front of the hash.
constexpr uint8_t kSha256DigestInfo[] = {0x30, 0x31, 0x30, 0x0D, 0x06, 0x09, 0x60, 0x86, 0x48, 0x01,
                                         0x65, 0x03, 0x04, 0x02, 0x01, 0x05, 0x00, 0x04, 0x20};

template <size_t N>
constexpr Span span(const uint8_t (&bytes)[N]) { return {bytes, N}; }

/** A DER Name on the stack. */
struct Name {
    uint8_t bytes[kNameMax];
    size_t len = sizeof(bytes);
    const bool ok;

    explicit Name(const char* cn) : ok(x509::commonName(cn, bytes, &len)) {}
    Span view() const { return {bytes, len}; }
};

/** The public key of a slot, as TLV and as X.509 sees it. */
struct PublicKey {
    uint8_t tlv[PIV_PUBLIC_KEY_MAX];
    x509::PublicKey key;
};

/** Working memory, too large for the stack of the CCID worker. */
struct Work {
    PublicKey authority;
    PublicKey attested;
    uint8_t object[PIV_OBJECT_MAX];
    size_t objectLen;
};

bool x509Type(uint8_t alg, x509::KeyType* out) {
    if (pivRsaLen(alg) != 0) {
        *out = x509::KeyType::Rsa;
        return true;
    }
    switch (alg) {
        case PIV_ALG_ECC_P256: *out = x509::KeyType::P256; return true;
        case PIV_ALG_ECC_P384: *out = x509::KeyType::P384; return true;
        case PIV_ALG_ED25519: *out = x509::KeyType::Ed25519; return true;
        case PIV_ALG_X25519: *out = x509::KeyType::X25519; return true;
        default: return false;
    }
}

bool loadPublicKey(const piv_backend_t& be, uint8_t keyRef, uint8_t alg, PublicKey* out) {
    const size_t len = be.key_public(keyRef, out->tlv, sizeof(out->tlv));
    if (len == 0 || !x509Type(alg, &out->key.type)) return false;
    out->key.exponent = {};
    if (out->key.type != x509::KeyType::Rsa) {
        return tlvFind(out->tlv, len, PIV_TAG_PUBKEY_POINT, &out->key.key.data, &out->key.key.len);
    }
    return tlvFind(out->tlv, len, PIV_TAG_RSA_MODULUS, &out->key.key.data, &out->key.key.len) &&
           tlvFind(out->tlv, len, PIV_TAG_RSA_EXPONENT, &out->key.exponent.data, &out->key.exponent.len);
}

struct Signer {
    const piv_backend_t& be;
    uint8_t alg;
};

/** x509::SignFn with the key F9. */
bool signWithF9(void* ctx, const uint8_t* tbs, size_t len, uint8_t* sig, size_t* sigLen) {
    const Signer& signer = *static_cast<const Signer*>(ctx);
    if (signer.alg == PIV_ALG_ED25519) {
        *sigLen = signer.be.key_sign(PIV_KEY_F9, tbs, len, sig);
        return *sigLen != 0;
    }
    uint8_t hash[crypto::SHA256_LEN];
    if (!crypto::sha256(tbs, len, hash)) return false;
    const size_t modulusLen = pivRsaLen(signer.alg);
    if (modulusLen != 0) {
        // EMSA-PKCS1-v1_5: 00 01 FF .. FF 00 DigestInfo. sig holds the block.
        constexpr size_t kInfoLen = sizeof(kSha256DigestInfo) + sizeof(hash);
        memset(sig, 0xFF, modulusLen);
        sig[0] = 0x00;
        sig[1] = 0x01;
        uint8_t* info = sig + modulusLen - kInfoLen;
        info[-1] = 0x00;
        memcpy(info, kSha256DigestInfo, sizeof(kSha256DigestInfo));
        memcpy(info + sizeof(kSha256DigestInfo), hash, sizeof(hash));
        *sigLen = signer.be.key_sign(PIV_KEY_F9, sig, modulusLen, sig);
        return *sigLen != 0;
    }
    // ECDSA over a digest in front of which the scalar length asks for zeros.
    uint8_t digest[PIV_ECC_KEY_MAX] = {};
    const size_t scalarLen = pivEccKeyLen(signer.alg);
    memcpy(digest + scalarLen - sizeof(hash), hash, sizeof(hash));
    *sigLen = signer.be.key_sign(PIV_KEY_F9, digest, scalarLen, sig);
    return *sigLen != 0;
}

bool buildCertificate(const piv_backend_t& be, x509::Certificate cert, uint8_t signerAlg, uint8_t* out, size_t* len) {
    uint8_t serial[kSerialLen];
    x509::KeyType signerType;
    if (!be.rng(serial, sizeof(serial)) || !x509Type(signerAlg, &signerType)) return false;
    serial[0] = (serial[0] & 0x7F) | 0x40;
    cert.serial = span(serial);
    Signer signer{be, signerAlg};
    return x509::build(cert, signerType, signWithF9, &signer, out, len);
}

/**
 * Finds the subject in the stored certificate. False when there is none that
 * belongs to the attestation key; *replaceable tells whether the badge may put
 * its own there.
 */
bool authoritySubject(const Work& w, Span* subject, bool* replaceable) {
    *replaceable = true;
    Span cert;
    Span info;
    x509::View view;
    if (!tlvFind(w.object, w.objectLen, kTagCertificate, &cert.data, &cert.len)) return false;
    if (tlvFind(w.object, w.objectLen, kTagCertInfo, &info.data, &info.len) &&
        (info.len != 1 || info.data[0] != kNotCompressed)) {
        *replaceable = false;
        return false;
    }
    if (!x509::parse(cert.data, cert.len, &view)) return false;
    auto buf = core::psramAlloc<uint8_t>(view.publicKeyInfo.len);
    if (!buf) {
        *replaceable = false;
        return false;
    }
    x509::DerWriter key(buf.get(), view.publicKeyInfo.len);
    x509::writePublicKeyInfo(key, w.authority.key);
    if (!key.ok() || key.size() != view.publicKeyInfo.len ||
        memcmp(key.data(), view.publicKeyInfo.data, key.size()) != 0) {
        return false;
    }
    *subject = view.subject;
    return true;
}

/** Builds and stores the self-signed certificate of the attestation key; w->object holds it then. */
bool issueAuthority(const piv_backend_t& be, uint8_t alg, Work* w) {
    const Name name(kAuthorityName);
    const x509::Extension extensions[] = {{span(kOidBasicConstraints), true, span(kCaConstraints)},
                                          {span(kOidKeyUsage), true, span(kCaKeyUsage)}};
    const x509::Certificate cert = {{}, name.view(), name.view(), w->authority.key, extensions, 2};
    auto der = core::psramAlloc<uint8_t>(PIV_OBJECT_MAX);
    size_t len = PIV_OBJECT_MAX;
    if (!name.ok || !der || !buildCertificate(be, cert, alg, der.get(), &len)) return false;
    w->objectLen = 0;
    return tlvWrite(w->object, sizeof(w->object), &w->objectLen, kTagCertificate, der.get(), len) &&
           tlvWrite(w->object, sizeof(w->object), &w->objectLen, kTagCertInfo, &kNotCompressed, 1) &&
           tlvWrite(w->object, sizeof(w->object), &w->objectLen, kTagLrc, nullptr, 0) &&
           be.object_store(PIV_OBJ_ATTESTATION, w->object, w->objectLen) == PIV_SW_OK;
}

/** attestationReady() that leaves the certificate object, its subject and the key in w. */
bool ensureAuthority(const piv_backend_t& be, Work* w, uint8_t* alg, Span* subject) {
    piv_key_info_t info;
    if (!be.key_info(PIV_KEY_F9, &info)) {
        const uint8_t policy[PIV_POLICY_LEN] = {PIV_PIN_POLICY_NEVER, PIV_TOUCH_POLICY_NEVER};
        if (!be.key_absent(PIV_KEY_F9) || be.key_generate(PIV_KEY_F9, PIV_ALG_ECC_P256, policy) != PIV_SW_OK ||
            !be.key_info(PIV_KEY_F9, &info))
            return false;
        LOG_I(TAG, "Attestation key generated");
    }
    *alg = info.alg;
    if (!loadPublicKey(be, PIV_KEY_F9, info.alg, &w->authority)) return false;
    const int loaded = be.object_load(PIV_OBJ_ATTESTATION, w->object, sizeof(w->object));
    w->objectLen = loaded > 0 ? static_cast<size_t>(loaded) : 0;
    bool replaceable = false;
    if (authoritySubject(*w, subject, &replaceable)) return true;
    if (!replaceable || info.origin != PIV_ORIGIN_GENERATED) {
        LOG_W(TAG, "No certificate of the attestation key");
        return false;
    }
    return issueAuthority(be, info.alg, w) && authoritySubject(*w, subject, &replaceable);
}

} // namespace

bool attestationReady(const piv_backend_t& backend) {
    auto w = core::wipedPsramAlloc<Work>();
    uint8_t alg = 0;
    Span subject;
    return w && ensureAuthority(backend, w.get(), &alg, &subject);
}

uint16_t attestKey(const piv_backend_t& backend, uint8_t keyRef, uint8_t* out, size_t* len) {
    piv_key_info_t info;
    if (!backend.key_info(keyRef, &info)) return PIV_SW_REF_NOT_FOUND;
    if (info.origin != PIV_ORIGIN_GENERATED) return PIV_SW_DATA_INVALID;
    auto w = core::wipedPsramAlloc<Work>();
    piv_state_t state;
    if (!w || !backend.state_load(&state)) return PIV_SW_MEMORY_FAILURE;
    uint8_t authorityAlg = 0;
    Span issuer;
    if (!ensureAuthority(backend, w.get(), &authorityAlg, &issuer)) return PIV_SW_CONDITIONS;
    if (!loadPublicKey(backend, keyRef, info.alg, &w->attested)) return PIV_SW_MEMORY_FAILURE;

    char cn[kNameMax / 2];
    snprintf(cn, sizeof(cn), "%s %02x", kAuthorityName, keyRef);
    const Name subject(cn);
    static constexpr uint8_t kVersion[] = {PIV_VERSION_MAJOR, PIV_VERSION_MINOR, PIV_VERSION_PATCH};
    uint8_t serialBytes[PIV_SERIAL_LEN + 3];
    x509::DerWriter serial(serialBytes, sizeof(serialBytes));
    serial.integer(state.serial, sizeof(state.serial));
    const uint8_t policy[PIV_POLICY_LEN] = {
        info.policy[PIV_POLICY_PIN] == PIV_PIN_POLICY_DEFAULT ? pivDefaultPinPolicy(keyRef)
                                                              : info.policy[PIV_POLICY_PIN],
        info.policy[PIV_POLICY_TOUCH] == PIV_TOUCH_POLICY_DEFAULT ? static_cast<uint8_t>(PIV_TOUCH_POLICY_NEVER)
                                                                  : info.policy[PIV_POLICY_TOUCH]};
    const x509::Extension extensions[] = {
        {span(kOidVersion), false, span(kVersion)},
        {span(kOidSerial), false, {serial.data(), serial.size()}},
        {span(kOidPolicy), false, span(policy)},
        {span(kOidFormFactor), false, {&kFormFactorUnknown, 1}},
    };
    const x509::Certificate cert = {{}, issuer, subject.view(), w->attested.key, extensions, 4};
    if (!subject.ok || !buildCertificate(backend, cert, authorityAlg, out, len)) return PIV_SW_MEMORY_FAILURE;
    return PIV_SW_OK;
}

} // namespace cdc::mod_piv
