/**
 * \file CryptoCommands.cpp
 * \brief DBG CRYPTO: self test and run times of cdc_core/Crypto.h and Rsa.h.
 *
 * Runs the checks of CryptoChecks.h on the main task. It works on the
 * constants of CryptoVectors.h only and never reads or writes a stored key.
 */

#include "CryptoCommands.h"

#include "CryptoChecks.h"
#include "Reply.h"
#include "cdc_core/MainWatchdog.h"
#include "cdc_core/feature_flags.h"

#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

#if !FEATURE_AGENT_DEBUG
#error "CryptoCommands.cpp requires FEATURE_AGENT_DEBUG (env cdc_badge_agent)"
#endif

namespace cdc::agent_debug {

namespace {

constexpr const char* kCmd = "CRYPTO";

/** \brief Iterations of the timed key derivation. */
constexpr uint32_t kTimedIterations = 10000;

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

    uint8_t out[crypto::P384_SIG_LEN];
    auto rsa = core::psramAlloc<uint8_t>(crypto::RSA_KEY_MAX + RSA_2048.n.size());
    size_t rsaLen = 0;
    bool ok = rsa != nullptr;
    ok &= timed(w, "pbkdf2_us", [&] {
        return crypto::pbkdf2Sha256(PBKDF2_PASSWORD, PBKDF2_SALT.data(), PBKDF2_SALT.size(), kTimedIterations, out,
                                    crypto::SHA256_LEN);
    });
    ok &= timed(w, "sign_us", [&] { return crypto::p256Sign(P256_SCALAR.data(), P256_SCALAR.data(), out); });
    ok &= timed(w, "verify_us", [&] {
        return crypto::p256Verify(P256_POINT.data(), P256_SCALAR.data(), crypto::SHA256_LEN, out);
    });
    ok &= timed(w, "ecdh_us", [&] { return crypto::p256Ecdh(ECDH_SCALAR.data(), ECDH_PEER.data(), out); });
    ok &= timed(w, "p384_sign_us", [&] { return crypto::p384Sign(P384_SCALAR.data(), P384_DIGEST.data(), out); });
    ok &= timed(w, "p384_ecdh_us", [&] {
        return crypto::p384Ecdh(ECDH384_SCALAR.data(), ECDH384_PEER.data(), out);
    });
    ok &= timed(w, "x25519_us", [&] { return crypto::x25519(X25519_SCALAR.data(), X25519_PEER.data(), out); });
    ok &= timed(w, "ed25519_sign_us", [&] {
        return crypto::ed25519Sign(ED25519_SEED.data(), ED25519_MESSAGE.data(), ED25519_MESSAGE.size(), out);
    });
    ok &= timed(w, "rsa2048_import_us", [&] {
        static constexpr uint8_t E[] = {0x01, 0x00, 0x01};
        return rsa && crypto::rsaBuildKey(2048, E, sizeof(E), RSA_2048.p.data(), RSA_2048.p.size(), RSA_2048.q.data(),
                                          RSA_2048.q.size(), rsa.get(), crypto::RSA_KEY_MAX, &rsaLen);
    });
    ok &= timed(w, "rsa2048_private_us", [&] {
        return rsa && crypto::rsaPrivate(rsa.get(), rsaLen, RSA_2048.in.data(), RSA_2048.in.size(),
                                         rsa.get() + crypto::RSA_KEY_MAX);
    });

    w.key("failed");
    w.beginArray();
    Checks c([](void* json, const char* name) { static_cast<core::JsonWriter*>(json)->str(name); }, &w);
    c.isTrue("timed", ok);
    runCryptoChecks(c);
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
