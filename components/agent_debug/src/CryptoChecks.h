/**
 * \file CryptoChecks.h
 * \brief Known-answer checks of cdc_core/Crypto.h and cdc_core/Rsa.h.
 *
 * Runs on the badge (DBG CRYPTO) and on the host with the same crypto library
 * sources (tools/tests/test_crypto_vectors.py). It works on the constants of
 * CryptoVectors.h only.
 */

#pragma once

#include "CryptoVectors.h"
#include "cdc_core/Crypto.h"
#include "cdc_core/Raii.h"
#include "cdc_core/Rsa.h"

#include <algorithm>
#include <array>
#include <cstring>

namespace cdc::agent_debug {

namespace crypto = cdc::crypto;
using crypto::Hash;

/** \brief Counts the checks and reports the name of each failed one. */
class Checks {
public:
    using FailedFn = void (*)(void* ctx, const char* name);

    Checks(FailedFn onFailed, void* ctx) : onFailed_(onFailed), ctx_(ctx) {}

    void isTrue(const char* name, bool ok) {
        ++total_;
        if (ok) return;
        ++failed_;
        onFailed_(ctx_, name);
    }

    /** \brief The call succeeded and its output is \p expected. */
    template <size_t N>
    void equals(const char* name, bool ok, const uint8_t* got, const std::array<uint8_t, N>& expected) {
        isTrue(name, ok && memcmp(got, expected.data(), N) == 0);
    }

    int total() const { return total_; }
    int failed() const { return failed_; }

private:
    FailedFn onFailed_;
    void* ctx_;
    int total_ = 0;
    int failed_ = 0;
};

inline const uint8_t* bytes(const char* text) { return reinterpret_cast<const uint8_t*>(text); }

inline void checkHashes(Checks& c) {
    using namespace vectors;
    uint8_t out[crypto::SHA512_LEN];
    const size_t abcLen = sizeof(SHA_ABC) - 1;
    c.equals("sha1", crypto::hash(Hash::Sha1, SHA_ABC, abcLen, out), out, SHA1_ABC);
    c.equals("sha256", crypto::sha256(SHA_ABC, abcLen, out), out, SHA256_ABC);
    c.equals("sha512", crypto::hash(Hash::Sha512, SHA_ABC, abcLen, out), out, SHA512_ABC);
    c.equals("sha256_empty", crypto::sha256(nullptr, 0, out), out, SHA256_EMPTY);

    c.equals("hmac", crypto::hmac(Hash::Sha256, HMAC_KEY.data(), HMAC_KEY.size(), bytes(HMAC_DATA),
                                  sizeof(HMAC_DATA) - 1, out), out, HMAC_SHA256);
    uint8_t longKey[HMAC_LONG_KEY_LEN];
    memset(longKey, HMAC_LONG_KEY_BYTE, sizeof(longKey));
    c.equals("hmac_long_key", crypto::hmac(Hash::Sha256, longKey, sizeof(longKey), bytes(HMAC_LONG_KEY_DATA),
                                           sizeof(HMAC_LONG_KEY_DATA) - 1, out), out, HMAC_LONG_KEY_SHA256);
    c.equals("hmac_empty", crypto::hmac(Hash::Sha256, nullptr, 0, bytes(""), 0, out), out, HMAC_EMPTY_SHA256);
}

inline void checkDerivation(Checks& c) {
    using namespace vectors;
    uint8_t out[HKDF_OKM.size()];
    c.equals("hkdf", crypto::hkdfSha256(HKDF_SALT.data(), HKDF_SALT.size(), HKDF_IKM.data(), HKDF_IKM.size(),
                                        HKDF_INFO.data(), HKDF_INFO.size(), out, sizeof(out)), out, HKDF_OKM);
    c.equals("hkdf_no_salt", crypto::hkdfSha256(nullptr, 0, HKDF_IKM.data(), HKDF_IKM.size(), nullptr, 0, out,
                                                sizeof(out)), out, HKDF_OKM_NO_SALT);
    c.equals("pbkdf2", crypto::pbkdf2Sha256(PBKDF2_PASSWORD, PBKDF2_SALT.data(), PBKDF2_SALT.size(),
                                            PBKDF2_ITERATIONS, out, PBKDF2_KEY.size()), out, PBKDF2_KEY);
    uint8_t x963[X963_KEY.size()];
    c.equals("x963", crypto::x963KdfSha256(X963_SECRET.data(), X963_SECRET.size(), X963_INFO.data(), X963_INFO.size(),
                                           x963, sizeof(x963)), x963, X963_KEY);
}

inline void checkCiphers(Checks& c) {
    using namespace vectors;
    uint8_t out[AES_PLAIN.size()];
    c.equals("aes_ecb", crypto::aesEncryptBlock(AES_KEY.data(), AES_KEY.size(), AES_PLAIN.data(), out), out, AES_ECB);
    c.equals("aes192_ecb", crypto::aesEncryptBlock(AES192_KEY.data(), AES192_KEY.size(), AES_PLAIN.data(), out), out,
             AES192_ECB);
    c.equals("aes_cbc_enc", crypto::aesCbcEncrypt(AES_KEY.data(), AES_KEY.size(), AES_IV.data(), AES_PLAIN.data(),
                                                  AES_PLAIN.size(), out), out, AES_CBC);
    c.equals("aes_cbc_dec", crypto::aesCbcDecrypt(AES_KEY.data(), AES_KEY.size(), AES_IV.data(), AES_CBC.data(),
                                                  AES_CBC.size(), out), out, AES_PLAIN);

    uint8_t tag[crypto::GCM_TAG_LEN];
    const bool sealed = crypto::aesGcm256Seal(GCM_KEY.data(), GCM_IV.data(), GCM_IV.size(), nullptr, 0,
                                              GCM_PLAIN.data(), GCM_PLAIN.size(), out, tag);
    c.equals("gcm_cipher", sealed, out, GCM_CIPHER);
    c.equals("gcm_tag", sealed, tag, GCM_TAG);
    c.equals("gcm_open", crypto::aesGcm256Open(GCM_KEY.data(), GCM_IV.data(), GCM_IV.size(), nullptr, 0,
                                               GCM_CIPHER.data(), GCM_CIPHER.size(), GCM_TAG.data(), out),
             out, GCM_PLAIN);
    // Input and output in one buffer, as the secure channel of the TROPIC01 uses it.
    std::copy(GCM_PLAIN.begin(), GCM_PLAIN.end(), out);
    c.equals("gcm_seal_in_place", crypto::aesGcm256Seal(GCM_KEY.data(), GCM_IV.data(), GCM_IV.size(), nullptr, 0,
                                                        out, GCM_PLAIN.size(), out, tag), out, GCM_CIPHER);
    c.equals("gcm_open_in_place", crypto::aesGcm256Open(GCM_KEY.data(), GCM_IV.data(), GCM_IV.size(), nullptr, 0,
                                                        out, GCM_CIPHER.size(), tag, out), out, GCM_PLAIN);
    std::copy(AES_PLAIN.begin(), AES_PLAIN.end(), out);
    c.equals("cbc_enc_in_place", crypto::aesCbcEncrypt(AES_KEY.data(), AES_KEY.size(), AES_IV.data(), out,
                                                       AES_PLAIN.size(), out), out, AES_CBC);
    c.equals("cbc_dec_in_place", crypto::aesCbcDecrypt(AES_KEY.data(), AES_KEY.size(), AES_IV.data(), out,
                                                       AES_CBC.size(), out), out, AES_PLAIN);
    tag[0] ^= 1;
    c.isTrue("gcm_bad_tag", !crypto::aesGcm256Open(GCM_KEY.data(), GCM_IV.data(), GCM_IV.size(), nullptr, 0,
                                                   GCM_CIPHER.data(), GCM_CIPHER.size(), tag, out));
    c.equals("gcm_empty", crypto::aesGcm256Seal(GCM_KEY.data(), GCM_IV.data(), GCM_IV.size(), nullptr, 0,
                                                nullptr, 0, out, tag), tag, GCM_EMPTY_TAG);

    const auto cmac = [&out](size_t len) {
        return crypto::aesCmac(CMAC_KEY.data(), CMAC_KEY.size(), CMAC_MESSAGE.data(), len, out);
    };
    c.equals("cmac_0", cmac(0), out, CMAC_0);
    c.equals("cmac_16", cmac(16), out, CMAC_16);
    c.equals("cmac_40", cmac(40), out, CMAC_40);
    c.equals("cmac_64", cmac(64), out, CMAC_64);

    crypto::tdesEncryptBlock(TDES_KEY.data(), TDES_PLAIN.data(), out);
    c.equals("tdes", true, out, TDES_CIPHER);
}

inline void checkP256(Checks& c) {
    using namespace vectors;
    uint8_t point[crypto::P256_POINT_LEN];
    c.equals("p256_public", crypto::p256PublicKey(P256_SCALAR.data(), point), point, P256_POINT);

    std::array<uint8_t, crypto::P256_SCALAR_LEN> scalar{};
    c.isTrue("p256_scalar_0", !crypto::p256ValidScalar(scalar.data()));
    scalar = P256_ORDER;
    c.isTrue("p256_scalar_n", !crypto::p256ValidScalar(scalar.data()));
    scalar.back() -= 1;
    c.isTrue("p256_scalar_n_1", crypto::p256ValidScalar(scalar.data()));

    auto offCurve = P256_POINT;
    offCurve.back() ^= 1;
    uint8_t shared[ECDH_SHARED_X.size()];
    c.isTrue("p256_on_curve", crypto::p256ValidPoint(P256_POINT.data()));
    c.isTrue("p256_off_curve", !crypto::p256ValidPoint(offCurve.data()));
    c.isTrue("ecdh_off_curve", !crypto::p256Ecdh(ECDH_SCALAR.data(), offCurve.data(), shared));

    uint8_t digest[crypto::SHA256_LEN];
    uint8_t sig[crypto::P256_SIG_LEN];
    const bool hashed = crypto::sha256(P256_MESSAGE, sizeof(P256_MESSAGE) - 1, digest);
    c.equals("p256_sign", hashed && crypto::p256Sign(P256_SCALAR.data(), digest, sig), sig, P256_SIGNATURE);
    c.isTrue("p256_verify", crypto::p256Verify(P256_POINT.data(), digest, sizeof(digest), P256_SIGNATURE.data()));
    sig[0] ^= 1;
    c.isTrue("p256_bad_sig", !crypto::p256Verify(P256_POINT.data(), digest, sizeof(digest), sig));
    c.equals("p256_ecdh", crypto::p256Ecdh(ECDH_SCALAR.data(), ECDH_PEER.data(), shared), shared, ECDH_SHARED_X);
}

inline void checkP384(Checks& c) {
    using namespace vectors;
    uint8_t point[crypto::P384_POINT_LEN];
    uint8_t sig[crypto::P384_SIG_LEN];
    uint8_t shared[ECDH384_SHARED_X.size()];
    c.equals("p384_public", crypto::p384PublicKey(P384_SCALAR.data(), point), point, P384_POINT);
    c.equals("p384_sign", crypto::p384Sign(P384_SCALAR.data(), P384_DIGEST.data(), sig), sig, P384_SIGNATURE);
    c.equals("p384_ecdh", crypto::p384Ecdh(ECDH384_SCALAR.data(), ECDH384_PEER.data(), shared), shared,
             ECDH384_SHARED_X);

    std::array<uint8_t, crypto::P384_SCALAR_LEN> scalar{};
    c.isTrue("p384_scalar_0", !crypto::p384PublicKey(scalar.data(), point));
    c.isTrue("p384_scalar_n", !crypto::p384PublicKey(P384_ORDER.data(), point));
    scalar = P384_ORDER;
    scalar.back() -= 1;
    c.isTrue("p384_scalar_n_1", crypto::p384PublicKey(scalar.data(), point));
    auto offCurve = ECDH384_PEER;
    offCurve.back() ^= 1;
    c.isTrue("p384_off_curve", !crypto::p384Ecdh(ECDH384_SCALAR.data(), offCurve.data(), shared));
}

inline void checkCurve25519(Checks& c) {
    using namespace vectors;
    uint8_t out[crypto::ED25519_SIG_LEN];
    c.equals("x25519", crypto::x25519(X25519_SCALAR.data(), X25519_PEER.data(), out), out, X25519_SHARED);
    c.equals("x25519_public", crypto::x25519PublicKey(X25519_ALICE.data(), out), out, X25519_ALICE_PUBLIC);
    for (const auto& peer : {X25519_ZERO, X25519_ONE, X25519_ORDER_8}) {
        c.isTrue("x25519_small_order", !crypto::x25519(X25519_SCALAR.data(), peer.data(), out));
    }
    c.equals("ed25519_public", crypto::ed25519PublicKey(ED25519_SEED.data(), out), out, ED25519_PUBLIC);
    c.equals("ed25519_sign", crypto::ed25519Sign(ED25519_SEED.data(), ED25519_MESSAGE.data(), ED25519_MESSAGE.size(),
                                                 out), out, ED25519_SIGNATURE);
    c.equals("ed25519_empty_public", crypto::ed25519PublicKey(ED25519_EMPTY_SEED.data(), out), out,
             ED25519_EMPTY_PUBLIC);
    c.equals("ed25519_empty", crypto::ed25519Sign(ED25519_EMPTY_SEED.data(), nullptr, 0, out), out,
             ED25519_EMPTY_SIGNATURE);
}

template <size_t N>
void checkRsa(Checks& c, const vectors::RsaVector<N>& v) {
    static constexpr uint8_t E[] = {0x01, 0x00, 0x01};
    constexpr uint16_t BITS = 8 * N;
    auto work = core::psramAlloc<uint8_t>(crypto::RSA_KEY_MAX + N);
    if (!work) {
        c.isTrue("rsa_memory", false);
        return;
    }
    uint8_t* const key = work.get();
    uint8_t* const out = key + crypto::RSA_KEY_MAX;
    size_t keyLen = 0;
    size_t len = 0;
    const auto build = [&](uint16_t bits, const std::array<uint8_t, N / 2>& p) {
        return crypto::rsaBuildKey(bits, E, sizeof(E), p.data(), p.size(), v.q.data(), v.q.size(), key,
                                   crypto::RSA_KEY_MAX, &keyLen);
    };
    auto composite = v.p;
    composite.back() ^= 2;
    c.isTrue("rsa_composite", !build(BITS, composite));
    c.isTrue("rsa_other_size", !build(BITS + 1024, v.p));
    c.isTrue("rsa_build", build(BITS, v.p));
    const auto crtMatches = [&](const std::array<uint8_t, N / 2>& dp) {
        return crypto::rsaCrtMatches(key, keyLen, dp.data(), dp.size(), v.dq.data(), v.dq.size(), v.qinv.data(),
                                     v.qinv.size());
    };
    auto otherDp = v.dp;
    otherDp.back() ^= 1;
    c.isTrue("rsa_crt", crtMatches(v.dp));
    c.isTrue("rsa_crt_other", !crtMatches(otherDp));
    uint8_t e[sizeof(E)];
    size_t eLen = 0;
    c.equals("rsa_public", crypto::rsaPublicKey(key, keyLen, out, N, &len, e, sizeof(e), &eLen) && len == N, out, v.n);
    c.isTrue("rsa_exponent", eLen == sizeof(E) && memcmp(e, E, sizeof(E)) == 0);
    c.equals("rsa_private", crypto::rsaPrivate(key, keyLen, v.in.data(), N, out), out, v.out);
    c.isTrue("rsa_not_below_n", !crypto::rsaPrivate(key, keyLen, v.n.data(), N, out));
    c.isTrue("rsa_short", !crypto::rsaPrivate(key, keyLen, v.in.data(), N - 1, out));
    crypto::wipe(key, crypto::RSA_KEY_MAX);
}

/** \brief Runs every check. */
inline void runCryptoChecks(Checks& c) {
    checkHashes(c);
    checkDerivation(c);
    checkCiphers(c);
    checkP256(c);
    checkP384(c);
    checkCurve25519(c);
    checkRsa(c, vectors::RSA_1024);
    checkRsa(c, vectors::RSA_2048);
}

}  // namespace cdc::agent_debug
