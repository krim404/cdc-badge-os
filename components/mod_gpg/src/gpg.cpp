#include "mod_gpg/gpg.h"
#include "mod_gpg/GpgStorage.h"
#include "mod_gpg/openpgp/openpgp.h"
#include "mod_gpg/openpgp/constants.h"
#include "mod_gpg/GpgKeyPayload.h"
#include "cdc_core/KeyFingerprint.h"
#include "cdc_hal/ISecureElement.h"
#include "cdc_log.h"
#include <mbedtls/base64.h>
#include <cstring>

namespace {

constexpr const char* TAG = "GPG";

// Sizes provided by mod_gpg/openpgp/constants.h:
// MPI_HEADER_SIZE, ED25519_PUBKEY_SIZE, P256_PUBKEY_SIZE,
// P256_PUBKEY_BITS, MPI_FULL_SIZE_ED25519, MPI_FULL_SIZE_P256

char s_pending_user_id[GPG_USER_ID_MAX] = {};

// TROPIC01 writes a fixed 64-byte buffer for both Ed25519 (first 32 bytes used)
// and P-256 (raw X||Y, no leading 0x04 indicator). Callers receive 64 bytes for
// P-256 and 32 bytes for Ed25519; any 0x04 SEC1 prefix must be added by the
// consumer.
bool se_get_pubkey(uint8_t slot, uint8_t* pubkey, size_t max_len, uint8_t* curve_out) {
    auto* se = cdc::hal::getSecureElementInstance();
    if (!se || !pubkey) return false;
    if (max_len < P256_RAW_PUBKEY_SIZE) {
        LOG_E(TAG, "se_get_pubkey: buffer too small (slot=%u max_len=%zu)", slot, max_len);
        return false;
    }
    cdc::hal::EccCurve curve = cdc::hal::EccCurve::P256;
    auto res = se->eccGetPublicKey(slot, pubkey, &curve);
    if (res != cdc::hal::SeResult::OK) {
        LOG_E(TAG, "se_get_pubkey: slot=%u failed (%d)", slot, static_cast<int>(res));
        return false;
    }
    if (curve_out) {
        *curve_out = (curve == cdc::hal::EccCurve::ED25519) ? CDC_CURVE_ED25519
                                                             : CDC_CURVE_P256;
    }
    return true;
}

}  // namespace

bool gpg_init(void) {
    s_pending_user_id[0] = '\0';
    return gpg_storage_ready();
}

bool gpg_is_initialized(void) {
    return openpgp_has_any_key();
}

bool gpg_get_status(gpg_status_t *status) {
    if (!status) return false;
    memset(status, 0, sizeof(*status));
    if (!openpgp_has_any_key()) return false;

    status->initialized = true;

    uint8_t fp[GPG_FINGERPRINT_LEN] = {0};
    if (openpgp_get_fingerprint(KEY_SIG, fp)) {
        memcpy(status->fingerprint, fp, sizeof(status->fingerprint));
    }
    status->created_at = openpgp_get_gen_time(KEY_SIG);
    status->sign_count = openpgp_get_sig_count();
    status->rsa_bits = openpgp_rsa_sig_bits();
    // Read the actual SIG-key curve from the secure element so EdDSA/ECDSA
    // labelling and the v4 fingerprint body match the on-card key.
    uint8_t sig_pub[64] = {0};
    uint8_t sig_curve = CDC_CURVE_ED25519;
    if (status->rsa_bits == 0 && openpgp_get_curve(KEY_SIG) == CDC_CURVE_P384) {
        status->curve = CDC_CURVE_P384;
    } else {
        status->curve = status->rsa_bits == 0 &&
                                se_get_pubkey(gpg_storage_sig_slot(), sig_pub, sizeof(sig_pub),
                                              &sig_curve)
                            ? sig_curve
                            : CDC_CURVE_ED25519;
    }

    openpgp_get_user_id(status->user_id, sizeof(status->user_id));
    return true;
}

bool gpg_set_pending_user_id(const char *user_id) {
    if (!user_id) return false;
    const size_t len = strnlen(user_id, sizeof(s_pending_user_id));
    if (len >= sizeof(s_pending_user_id) ||
        !::cdc::mod_gpg::gpgUserIdPrintable(user_id, len)) {
        return false;
    }
    memcpy(s_pending_user_id, user_id, len + 1);
    return true;
}

bool gpg_has_pending_user_id(void) {
    return s_pending_user_id[0] != '\0';
}

bool gpg_generate_key(uint8_t curve) {
    if (!gpg_has_pending_user_id() && !openpgp_has_any_key()) {
        LOG_E(TAG, "generate: missing user-id");
        return false;
    }
    if (!openpgp_generate_keys(curve, s_pending_user_id)) {
        LOG_E(TAG, "generate: failed");
        return false;
    }
    s_pending_user_id[0] = '\0';
    LOG_I(TAG, "generate: success");
    return true;
}

bool gpg_reset(void) {
    if (!gpg_storage_ready()) return false;
    const bool ok = openpgp_factory_reset();
    s_pending_user_id[0] = '\0';
    return ok;
}

bool gpg_export_pubkey_pem(char *buf, size_t size, size_t *out_len) {
    if (!buf || size < 256 || !out_len) {
        LOG_W(TAG, "export: bad args");
        return false;
    }
    if (!openpgp_has_any_key() || !gpg_storage_ready()) {
        LOG_W(TAG, "export: no key configured");
        return false;
    }

    uint8_t pubkey[P256_RAW_PUBKEY_SIZE] = {0};
    uint8_t curve = CDC_CURVE_P256;
    if (!se_get_pubkey(gpg_storage_sig_slot(), pubkey, sizeof(pubkey), &curve)) {
        return false;
    }

    if (curve == CDC_CURVE_ED25519) {
        static const uint8_t ed25519_prefix[] = {
            0x30, 0x2a,
            0x30, 0x05,
            0x06, 0x03, 0x2b, 0x65, 0x70,
            0x03, 0x21, 0x00
        };

        uint8_t der[sizeof(ed25519_prefix) + 32];
        memcpy(der, ed25519_prefix, sizeof(ed25519_prefix));
        memcpy(der + sizeof(ed25519_prefix), pubkey, 32);

        size_t b64_len = 0;
        char b64[128];
        if (mbedtls_base64_encode(reinterpret_cast<unsigned char*>(b64), sizeof(b64),
                                   &b64_len, der, sizeof(der)) != 0) {
            return false;
        }

        int written = snprintf(buf, size,
                               "-----BEGIN PUBLIC KEY-----\n%s\n-----END PUBLIC KEY-----\n",
                               b64);
        if (written < 0 || static_cast<size_t>(written) >= size) return false;
        *out_len = static_cast<size_t>(written);
        return true;
    }

    static const uint8_t p256_prefix[] = {
        0x30, 0x59,
        0x30, 0x13,
        0x06, 0x07, 0x2a, 0x86, 0x48, 0xce, 0x3d, 0x02, 0x01,
        0x06, 0x08, 0x2a, 0x86, 0x48, 0xce, 0x3d, 0x03, 0x01, 0x07,
        0x03, 0x42, 0x00
    };
    uint8_t der[sizeof(p256_prefix) + 65];
    memcpy(der, p256_prefix, sizeof(p256_prefix));
    der[sizeof(p256_prefix)] = 0x04;
    memcpy(der + sizeof(p256_prefix) + 1, pubkey, 64);

    size_t b64_len = 0;
    char b64[200];
    if (mbedtls_base64_encode(reinterpret_cast<unsigned char*>(b64), sizeof(b64),
                               &b64_len, der, sizeof(der)) != 0) {
        return false;
    }
    int written = snprintf(buf, size,
                           "-----BEGIN PUBLIC KEY-----\n%s\n-----END PUBLIC KEY-----\n",
                           b64);
    if (written < 0 || static_cast<size_t>(written) >= size) return false;
    *out_len = static_cast<size_t>(written);
    return true;
}

bool gpg_get_dec_pubkey(uint8_t *pub65) {
    return openpgp_get_dec_pubkey(pub65);
}

bool gpg_alchemy_fingerprint(char *buf, size_t len) {
    if (!buf || len < KEY_FINGERPRINT_MAX_LEN) {
        return false;
    }
    return key_fingerprint_generate(gpg_storage_sig_slot(), buf, len);
}
