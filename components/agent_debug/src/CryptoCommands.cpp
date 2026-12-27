/**
 * \file CryptoCommands.cpp
 * \brief DBG CRYPTO: self test and run times of cdc_core/Crypto.h.
 *
 * Runs the published vectors of CryptoVectors.h on the main task. It works on
 * these constants only and never reads or writes a stored key.
 */

#include "CryptoCommands.h"

#include "CryptoVectors.h"
#include "Reply.h"
#include "cdc_core/Crypto.h"
#include "cdc_core/MainWatchdog.h"
#include "cdc_core/feature_flags.h"

#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

#include <algorithm>
#include <array>
#include <cstring>

#if !FEATURE_AGENT_DEBUG
#error "CryptoCommands.cpp requires FEATURE_AGENT_DEBUG (env cdc_badge_agent)"
#endif

namespace cdc::agent_debug {

namespace {

namespace crypto = cdc::crypto;
using crypto::Hash;

constexpr const char* kCmd = "CRYPTO";

/** \brief Iterations of the timed key derivation. */
constexpr uint32_t kTimedIterations = 10000;

/** \brief Counts the checks and lists the names of the failed ones. */
class Checks {
public:
    explicit Checks(core::JsonWriter& w) : w_(w) {}

    void isTrue(const char* name, bool ok) {
        ++total_;
        if (ok) return;
        ++failed_;
        w_.str(name);
    }

    /** \brief The call succeeded and its output is \p expected. */
    template <size_t N>
    void equals(const char* name, bool ok, const uint8_t* got, const std::array<uint8_t, N>& expected) {
        isTrue(name, ok && memcmp(got, expected.data(), N) == 0);
    }

    int total() const { return total_; }
    int failed() const { return failed_; }

private:
    core::JsonWriter& w_;
    int total_ = 0;
    int failed_ = 0;
};

const uint8_t* bytes(const char* text) { return reinterpret_cast<const uint8_t*>(text); }

void checkHashes(Checks& c) {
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

void checkDerivation(Checks& c) {
    using namespace vectors;
    uint8_t out[HKDF_OKM.size()];
    c.equals("hkdf", crypto::hkdfSha256(HKDF_SALT.data(), HKDF_SALT.size(), HKDF_IKM.data(), HKDF_IKM.size(),
                                        HKDF_INFO.data(), HKDF_INFO.size(), out, sizeof(out)), out, HKDF_OKM);
    c.equals("hkdf_no_salt", crypto::hkdfSha256(nullptr, 0, HKDF_IKM.data(), HKDF_IKM.size(), nullptr, 0, out,
                                                sizeof(out)), out, HKDF_OKM_NO_SALT);
    c.equals("pbkdf2", crypto::pbkdf2Sha256(PBKDF2_PASSWORD, PBKDF2_SALT.data(), PBKDF2_SALT.size(),
                                            PBKDF2_ITERATIONS, out, PBKDF2_KEY.size()), out, PBKDF2_KEY);
}

void checkCiphers(Checks& c) {
    using namespace vectors;
    uint8_t out[AES_PLAIN.size()];
    c.equals("aes_ecb", crypto::aesEncryptBlock(AES_KEY.data(), AES_KEY.size(), AES_PLAIN.data(), out), out, AES_ECB);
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

    crypto::tdesEncryptBlock(TDES_KEY.data(), TDES_PLAIN.data(), out);
    c.equals("tdes", true, out, TDES_CIPHER);
}

void checkCurve(Checks& c) {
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
}

/** \brief Runs \p step and writes its duration in microseconds as \p key. */
template <typename Step>
bool timed(core::JsonWriter& w, const char* key, Step step) {
    const int64_t start = esp_timer_get_time();
    const bool ok = step();
    const int64_t us = esp_timer_get_time() - start;
    w.key(key);
    w.num(us);
    return ok;
}

}  // namespace

void cmdDbgCrypto(const char* args) {
    using namespace vectors;
    if (args && *args) {
        sendError(kCmd, "bad_args");
        return;
    }
    const core::MainWatchdogPause pause;
    Reply r(kCmd);
    core::JsonWriter& w = r.w();

    uint8_t key[crypto::SHA256_LEN];
    uint8_t digest[crypto::SHA256_LEN];
    uint8_t sig[crypto::P256_SIG_LEN];
    uint8_t shared[ECDH_SHARED_X.size()];
    const bool hashed = crypto::sha256(P256_MESSAGE, sizeof(P256_MESSAGE) - 1, digest);
    const bool derived = timed(w, "pbkdf2_us", [&] {
        return crypto::pbkdf2Sha256(PBKDF2_PASSWORD, PBKDF2_SALT.data(), PBKDF2_SALT.size(), kTimedIterations, key,
                                    sizeof(key));
    });
    const bool signedOk = timed(w, "sign_us", [&] { return crypto::p256Sign(P256_SCALAR.data(), digest, sig); });
    const bool verified = timed(w, "verify_us", [&] {
        return crypto::p256Verify(P256_POINT.data(), digest, sizeof(digest), P256_SIGNATURE.data());
    });
    const bool agreed = timed(w, "ecdh_us", [&] {
        return crypto::p256Ecdh(ECDH_SCALAR.data(), ECDH_PEER.data(), shared);
    });

    w.key("failed");
    w.beginArray();
    Checks c(w);
    checkHashes(c);
    checkDerivation(c);
    checkCiphers(c);
    checkCurve(c);
    c.isTrue("pbkdf2_timed", derived);
    c.equals("ecdsa_sign", hashed && signedOk, sig, P256_SIGNATURE);
    c.isTrue("ecdsa_verify", verified);
    sig[0] ^= 1;
    c.isTrue("ecdsa_bad_sig", !crypto::p256Verify(P256_POINT.data(), digest, sizeof(digest), sig));
    c.equals("ecdh", agreed, shared, ECDH_SHARED_X);
    w.endArray();

    w.key("checks");
    w.num(c.total());
    w.key("failures");
    w.num(c.failed());
    w.key("stack_min_free");
    w.num(uxTaskGetStackHighWaterMark(nullptr));
    r.send();
}

}  // namespace cdc::agent_debug
