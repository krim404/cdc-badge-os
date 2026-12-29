/**
 * \file
 * \brief CTAP2/FIDO2 command processing and ClientPIN implementation.
 */

#include "mod_fido2/ctap2.h"
#include "mod_fido2/cbor_helpers.h"
#include "mod_fido2/CtapExtensions.h"
#include "mod_fido2/fido2.h"
#include "mod_fido2/fido2_storage.h"
#include "mod_fido2/fido2_common.h"
#include "mod_fido2/LargeBlobStore.h"
#include "mod_fido2/u2f.h"
#include "cdc_log.h"
#include "cdc_core/Crypto.h"
#include "cdc_core/NvsSpace.h"
#include "cdc_core/PinManager.h"
#include "cdc_core/usb_applet_lock.h"
#include "cdc_hal/ISecureElement.h"
#include <esp_system.h>
#include <esp_random.h>
#include <esp_timer.h>
#include <mbedtls/platform_util.h>
#include "cdc_core/pin_storage_c.h"
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>
#include <esp_attr.h>
#include <string.h>
#include <atomic>

namespace crypto = cdc::crypto;
using cdc::mod_fido2::sha256;
using cdc::mod_fido2::sha256_str;
using cdc::mod_fido2::ExtensionOutputs;
using cdc::mod_fido2::HmacSecretInput;
using cdc::mod_fido2::kExtensionOutputsMax;
using cdc::mod_fido2::kHmacSecretEncMax;
using cdc::mod_fido2::kHmacSecretSaltLen;
using cdc::mod_fido2::kHmacSecretSaltsMax;

static const char* TAG = "CTAP2";
static const char* TAG_PIN = "PIN";

/** \brief Debug configuration flags (overrideable via build flags). */
#ifndef CTAP2_DEBUG
#define CTAP2_DEBUG                 0   // Verbose CBOR/response dumps
#endif
#ifndef CTAP2_DEBUG_COMMANDS
#define CTAP2_DEBUG_COMMANDS        0   // Command logging
#endif

/** \brief Authenticator Attestation GUID for this authenticator model. */
static const uint8_t AAGUID[16] = {
    0xCD, 0xCB, 0xAD, 0x6E,  // "CDCBAD6E"
    0x39, 0xC3,              // 39C3
    0x00, 0x01,              // Version 1
    0xBA, 0xD6, 0xE0, 0x01,  // "BADGE01"
    0x00, 0x00, 0x00, 0x01   // Device type
};

/**
 * \brief Longest rpId accepted, terminator included. rpIdHash is always taken
 *        over the full rpId; only the stored copy is shortened (CTAP 2.1 6.8.7).
 */
#define CTAP2_RP_ID_INPUT_MAX   256

/** \brief Device info strings reported by `authenticatorGetInfo`. */
static const char *INFO_TRANSPORTS[] = {"usb"};

#define USER_PRESENCE_TIMEOUT_MS    30000   // 30 seconds for user to respond

/** \brief Global CTAP2 runtime state. */

/** \brief Host of the running request (ctap2_begin_request), used on the fido2 task only. */
static struct {
    const ctap_transport_t *transport;
    uint32_t session;
    uint32_t channel;
} s_host = {};

static struct {
    bool initialized;

    // For getNextAssertion
    uint8_t assertion_creds[FIDO2_MAX_CREDENTIALS];
    uint8_t assertion_count;
    uint8_t assertion_index;
    uint8_t assertion_rp_id_hash[32];
    uint8_t assertion_client_data_hash[32];
    uint8_t assertion_flags;        // authData flags of the getAssertion (UP, UV)
    bool assertion_include_user;
    bool assertion_large_blob_key;  // the getAssertion asked for largeBlobKey
} g_ctap2 = {};

/** \brief The continuation a stateful command allows next (CTAP 2.1 section 6). */
enum class Continuation : uint8_t {
    NONE,
    NEXT_ASSERTION,     // authenticatorGetNextAssertion
    NEXT_RP,            // credentialManagement enumerateRPsGetNextRP
    NEXT_CREDENTIAL,    // credentialManagement enumerateCredentialsGetNextCredential
};

/** \brief Time a continuation may follow the previous call of its sequence. */
static constexpr int64_t STATEFUL_TIMEOUT_US = 30LL * 1000 * 1000;

/**
 * \brief State of the running stateful command: its continuation, the session
 *        and channel it belongs to, the time of its last call and the
 *        pinUvAuthToken that authenticated it (issue time, 0 without token).
 */
static struct {
    Continuation next;
    uint32_t session;
    uint32_t channel;
    int64_t last_us;
    int64_t token_issued_us;
} g_stateful = {};

/** \brief ClientPIN constants and state for PIN protocol support. */

#define PIN_TOKEN_SIZE          32
#define PIN_AUTH_BLOCK_MISMATCHES 3     // consecutive mismatches until power cycle
#define PIN_HASH_SIZE           16      // LEFT(SHA-256(PIN), 16)
#define PIN_PADDED_SIZE         64      // paddedNewPin
#define PIN_SECRET_KEY_SIZE     32
#define PIN_P1_AUTH_SIZE        16      // protocol 1 authenticate(): LEFT(HMAC, 16)

/** \brief credProtect level userVerificationRequired. */

/** \brief ClientPIN subcommand identifiers. */
#define PIN_CMD_GET_RETRIES         0x01
#define PIN_CMD_GET_KEY_AGREEMENT   0x02
#define PIN_CMD_SET_PIN             0x03
#define PIN_CMD_CHANGE_PIN          0x04
#define PIN_CMD_GET_PIN_TOKEN       0x05
#define PIN_CMD_GET_PIN_UV_TOKEN    0x09

/** \brief pinUvAuthToken permission flags (CTAP 2.1). */
#define PIN_PERM_MAKE_CREDENTIAL    0x01    // mc
#define PIN_PERM_GET_ASSERTION      0x02    // ga
#define PIN_PERM_CRED_MGMT          0x04    // cm
#define PIN_PERM_BIO_ENROLLMENT     0x08    // be
#define PIN_PERM_LARGE_BLOB_WRITE   0x10    // lbw
#define PIN_PERM_AUTHN_CONFIG       0x20    // acfg
#define PIN_PERM_DEFINED            0x3F    // every permission bit CTAP 2.1 defines

static struct {
    // Key agreement key pair: generated on first use, regenerated before the
    // next use after any badge PIN mismatch (see client_pin_init_ecdh)
    uint8_t ecdh_scalar[crypto::P256_SCALAR_LEN];
    uint8_t ecdh_point[crypto::P256_POINT_LEN];     // 0x04 || X || Y
    bool ecdh_valid;
    uint32_t ecdh_mismatch_mark;    // PinManager::badgeMismatchCount() at generation

    // pinUvAuthToken: issued by getPinToken / getPinUvAuthTokenUsingPinWithPermissions,
    // usable while token_usable() holds
    uint8_t pin_token[PIN_TOKEN_SIZE];
    bool pin_token_valid;
    uint32_t token_session;         // session the token was issued to
    int64_t token_issued_us;        // esp_timer_get_time() at issue
    bool token_used;                // verified at least once
    uint32_t token_mismatch_mark;   // PinManager::badgeMismatchCount() at issue
    uint32_t token_change_mark;     // PinManager::badgePinChangeCount() at issue
    uint32_t token_lock_mark;       // s_lock_count at issue

    // Token permissions (CTAP 2.1)
    uint8_t token_permissions;
    uint8_t token_rp_id_hash[32];   // permissions RP ID, bound at issue or on first mc/ga use
    bool token_rp_id_set;

    // Consecutive ClientPIN mismatches since power-up; PIN_AUTH_BLOCK_MISMATCHES
    // blocks PIN operations until power cycle. pinRetries is the remote badge PIN counter.
    uint8_t pin_mismatches;
} g_client_pin = {};

/**
 * \brief Decrypted hmac-secret salts and the AES key of the shared secret that
 *        encrypts the outputs, kept for the getNextAssertion responses of the
 *        getAssertion that carried them (CTAP 2.1 12.5).
 */
struct HmacSecretState {
    bool active;
    uint8_t protocol;
    uint8_t aes_key[PIN_SECRET_KEY_SIZE];
    uint8_t salts[kHmacSecretSaltsMax];
    size_t salts_len;
};

/** \brief hmac-secret state of the running getAssertion, wiped when the stateful command ends. */
static HmacSecretState g_hmac_secret = {};

/** \brief Zeroizes an hmac-secret state. */
static void hmac_secret_wipe(HmacSecretState *state) {
    mbedtls_platform_zeroize(state, sizeof(*state));
}

/** \brief pinUvAuthToken lifetime (CTAP 2.1 usage timer, USB values): first use within 30 s, at most 10 min. */
static constexpr int64_t TOKEN_INITIAL_USAGE_US = 30LL * 1000 * 1000;
static constexpr int64_t TOKEN_MAX_USAGE_US = 600LL * 1000 * 1000;

/** \brief Number of badge locks since boot; a lock revokes the token (set from the main task). */
static std::atomic<uint32_t> s_lock_count{0};

void ctap2_revoke_token(void) {
    s_lock_count.fetch_add(1);
}

/** \brief Number of fido2_factory_reset() calls since boot, and the value the running request started with. */
static std::atomic<uint32_t> s_reset_count{0};
static uint32_t s_reset_seen = 0;

void ctap2_drop_state(void) {
    s_reset_count.fetch_add(1);
}

/** \brief Whether a factory reset ended the state the running request started from. */
static bool state_dropped(void) {
    return s_reset_count.load() != s_reset_seen;
}

/**
 * \brief Discards the pinUvAuthToken.
 */
static void token_invalidate(void) {
    mbedtls_platform_zeroize(g_client_pin.pin_token, sizeof(g_client_pin.pin_token));
    g_client_pin.pin_token_valid = false;
    g_client_pin.token_permissions = 0;
    g_client_pin.token_rp_id_set = false;
}

/**
 * \brief Issues a fresh pinUvAuthToken (CTAP 2.1 resetPinUvAuthToken and
 *        beginUsingPinUvAuthToken) without permissions or permissions RP ID.
 */
static void token_begin_use(void);

/**
 * \brief Whether the pinUvAuthToken may still be used.
 *
 * The token ends when it was not used within TOKEN_INITIAL_USAGE_US, after
 * TOKEN_MAX_USAGE_US, after a wrong badge PIN or a badge PIN change on any
 * path and when the badge locks; an ended token is discarded. A token of
 * another session is not usable and stays.
 *
 * \return `true` while the token is usable.
 */
static bool token_usable(void) {
    if (!g_client_pin.pin_token_valid || g_client_pin.token_session != s_host.session) return false;
    const int64_t age = esp_timer_get_time() - g_client_pin.token_issued_us;
    const bool expired = age >= TOKEN_MAX_USAGE_US ||
                         (!g_client_pin.token_used && age >= TOKEN_INITIAL_USAGE_US);
    if (expired ||
        g_client_pin.token_mismatch_mark != cdc::core::PinManager::instance().badgeMismatchCount() ||
        g_client_pin.token_change_mark != cdc::core::PinManager::instance().badgePinChangeCount() ||
        g_client_pin.token_lock_mark != s_lock_count.load()) {
        token_invalidate();
        return false;
    }
    return true;
}

/** \brief Discards the state of a stateful command and the hmac-secret salts it kept. */
static void stateful_end(void) {
    g_stateful = {};
    hmac_secret_wipe(&g_hmac_secret);
}

/**
 * \brief Records a stateful command whose continuation may follow.
 * \param next Continuation allowed next.
 * \param with_token The command was authenticated by the current pinUvAuthToken.
 */
static void stateful_begin(Continuation next, bool with_token) {
    g_stateful.next = next;
    g_stateful.session = s_host.session;
    g_stateful.channel = s_host.channel;
    g_stateful.last_us = esp_timer_get_time();
    g_stateful.token_issued_us = with_token ? g_client_pin.token_issued_us : 0;
}

/**
 * \brief Whether a continuation may run: it is the one the state allows, on the
 *        same session and channel, within 30 s of the previous call, and the token that
 *        authenticated the state is still usable. Otherwise the state is
 *        discarded.
 * \param next Continuation requested.
 */
static bool stateful_continue(Continuation next) {
    const int64_t now = esp_timer_get_time();
    if (g_stateful.next != next || g_stateful.session != s_host.session ||
        g_stateful.channel != s_host.channel ||
        now - g_stateful.last_us > STATEFUL_TIMEOUT_US ||
        (g_stateful.token_issued_us != 0 &&
         (!token_usable() || g_client_pin.token_issued_us != g_stateful.token_issued_us))) {
        stateful_end();
        return false;
    }
    g_stateful.last_us = now;
    return true;
}

/**
 * \brief Whether the token may serve the RP: it is unbound or bound to this RP.
 * \param rp_id_hash SHA-256 of the request rpId.
 */
static bool token_rp_allows(const uint8_t *rp_id_hash) {
    return !g_client_pin.token_rp_id_set ||
           memcmp(g_client_pin.token_rp_id_hash, rp_id_hash, sizeof(g_client_pin.token_rp_id_hash)) == 0;
}

/**
 * \brief Marks the token used after a verified mc or ga request and binds an
 *        unbound token to the request RP (CTAP 2.1 6.5.5.7: permissions RP ID
 *        set on first use).
 * \param rp_id_hash SHA-256 of the request rpId.
 */
static void token_note_rp_use(const uint8_t *rp_id_hash) {
    g_client_pin.token_used = true;
    if (!g_client_pin.token_rp_id_set) {
        memcpy(g_client_pin.token_rp_id_hash, rp_id_hash, sizeof(g_client_pin.token_rp_id_hash));
        g_client_pin.token_rp_id_set = true;
    }
}

/** \brief Keys derived from the ClientPIN shared secret (protocol 1: both are SHA-256(Z)),
 *         zeroized when they go out of scope. */
struct ClientPinSecret {
    uint8_t hmac_key[PIN_SECRET_KEY_SIZE];
    uint8_t aes_key[PIN_SECRET_KEY_SIZE];

    ~ClientPinSecret() {
        mbedtls_platform_zeroize(hmac_key, sizeof(hmac_key));
        mbedtls_platform_zeroize(aes_key, sizeof(aes_key));
    }
};

/** \brief Credential management constants and enumeration state. */
#define CRED_MGMT_GET_CREDS_METADATA            0x01
#define CRED_MGMT_ENUMERATE_RPS_BEGIN           0x02
#define CRED_MGMT_ENUMERATE_RPS_GET_NEXT        0x03
#define CRED_MGMT_ENUMERATE_CREDS_BEGIN         0x04
#define CRED_MGMT_ENUMERATE_CREDS_GET_NEXT      0x05
#define CRED_MGMT_DELETE_CREDENTIAL             0x06
#define CRED_MGMT_UPDATE_USER_INFORMATION       0x07

static struct {
    // RP enumeration state
    uint8_t rp_slots[FIDO2_MAX_CREDENTIALS];    // Slots with unique RPs
    uint8_t rp_count;                            // Number of unique RPs
    uint8_t rp_index;                            // Current enumeration index

    // Credential enumeration state
    uint8_t cred_slots[FIDO2_MAX_CREDENTIALS];  // Slots for current RP
    uint8_t cred_count;                          // Number of credentials for RP
    uint8_t cred_index;                          // Current enumeration index
    uint8_t current_rp_id_hash[32];              // RP being enumerated
} g_cred_mgmt = {};

/**
 * \brief Fills a buffer with cryptographically secure random bytes.
 * \param out Destination buffer.
 * \param len Number of random bytes to generate.
 */
static void secure_random_fill(uint8_t* out, size_t len) {
    auto* se = cdc::hal::getSecureElementInstance();
    if (se && se->isSessionActive() && se->getRandom(out, static_cast<uint16_t>(len))) {
        return;
    }
    esp_fill_random(out, len);
}

static void token_begin_use(void) {
    secure_random_fill(g_client_pin.pin_token, PIN_TOKEN_SIZE);
    g_client_pin.pin_token_valid = true;
    g_client_pin.token_session = s_host.session;
    g_client_pin.token_issued_us = esp_timer_get_time();
    g_client_pin.token_used = false;
    g_client_pin.token_mismatch_mark = cdc::core::PinManager::instance().badgeMismatchCount();
    g_client_pin.token_change_mark = cdc::core::PinManager::instance().badgePinChangeCount();
    g_client_pin.token_lock_mark = s_lock_count.load();
    g_client_pin.token_permissions = 0;
    g_client_pin.token_rp_id_set = false;
}

static uint8_t build_authenticator_data(
    const uint8_t *rp_id_hash,
    uint8_t flags,
    uint32_t sign_count,
    const uint8_t *attested_cred_data,
    uint16_t attested_cred_len,
    const uint8_t *ext_data,
    uint16_t ext_len,
    uint8_t *out,
    uint16_t *out_len
);

/** \brief authData without attested credential data and extensions: rpIdHash, flags, signCount. */
static constexpr size_t AUTH_DATA_FIXED_LEN = 32 + 1 + 4;

static uint8_t hmac_secret_begin(const HmacSecretInput &in, HmacSecretState *state);
static bool hmac_secret_output(const HmacSecretState &state, uint8_t slot, bool uv,
                               uint8_t out[kHmacSecretEncMax], size_t *out_len);

/**
 * \brief crypto::RandomFn on the TROPIC01 TRNG with ESP32 fallback.
 * \param out Destination buffer.
 * \param len Number of random bytes.
 * \return Always returns `true`.
 */
static bool ctap2_random(uint8_t *out, size_t len) {
    secure_random_fill(out, len);
    return true;
}

/**
 * \brief Builds attested credential data (AAGUID, credential ID, COSE key).
 * \param cred_id Credential ID bytes.
 * \param cred_id_len Length of `cred_id`.
 * \param pubkey Public key bytes.
 * \param curve Public-key curve identifier.
 * \param out Destination buffer.
 * \param out_size Capacity of `out` in bytes.
 * \param out_len Output length of encoded structure.
 * \return `true` on success, otherwise `false`.
 */
static bool ctap2_build_attested_cred(const uint8_t *cred_id,
                                      uint16_t cred_id_len,
                                      const uint8_t *pubkey,
                                      uint8_t curve,
                                      uint8_t *out,
                                      size_t out_size,
                                      uint16_t *out_len) {
    if (!out || !out_len) return false;

    const size_t fixed_prefix = 16 + 2 + cred_id_len;
    if (out_size < fixed_prefix) return false;

    uint16_t off = 0;

    memcpy(out + off, AAGUID, 16);
    off += 16;

    out[off++] = (cred_id_len >> 8) & 0xFF;
    out[off++] = cred_id_len & 0xFF;

    memcpy(out + off, cred_id, cred_id_len);
    off += cred_id_len;

    cbor_writer_t cose_w;
    cbor_writer_init(&cose_w, out + off, out_size - off);
    if (curve == CDC_CURVE_ED25519) {
        cbor_encode_cose_key_ed25519(&cose_w, pubkey);
    } else {
        cbor_encode_cose_key_p256(&cose_w, pubkey, pubkey + 32);
    }
    off += cbor_writer_length(&cose_w);

    *out_len = off;
    return !cbor_writer_error(&cose_w);
}

/**
 * \brief Builds authenticator data for makeCredential with its extension outputs.
 * \param rp_id_hash SHA-256 hash of RP ID.
 * \param attested_cred Encoded attested credential data.
 * \param attested_len Length of `attested_cred`.
 * \param ext Extension outputs (credProtect, hmac-secret, minPinLength, hmac-secret-mc).
 * \param uv_verified `true` when this request carried a verified pinUvAuthParam.
 * \param auth_data Destination buffer for authenticator data.
 * \param auth_data_len Output length.
 * \return `true` on success, otherwise `false`.
 */
static bool ctap2_build_auth_data_for_cred(const uint8_t *rp_id_hash,
                                           const uint8_t *attested_cred,
                                           uint16_t attested_len,
                                           const ExtensionOutputs &ext,
                                           bool uv_verified,
                                           uint8_t *auth_data,
                                           uint16_t *auth_data_len) {
    // Flags: UP=0x01, UV=0x04, AT=0x40, ED=0x80
    uint8_t flags = 0x01 | 0x40;  // UP=1, AT=1
    LOG_I(TAG, "Building authData: uv=%d, cred_protect=%u", uv_verified, ext.cred_protect);
    if (uv_verified) {
        flags |= 0x04;  // UV=1 when PIN was verified
        LOG_I(TAG, "UV flag SET -> flags=0x%02X", flags);
    }

    uint8_t ext_data[kExtensionOutputsMax];
    const size_t ext_len = cdc::mod_fido2::encodeExtensionOutputs(ext, ext_data, sizeof(ext_data));
    const bool has_ext = ext.cred_protect != 0 || ext.hmac_secret_created || ext.min_pin_length != 0 || ext.hmac_secret_mc;
    if (has_ext && ext_len == 0) return false;

    return build_authenticator_data(rp_id_hash, flags, 0,
                                    attested_cred, attested_len,
                                    ext_len > 0 ? ext_data : NULL, static_cast<uint16_t>(ext_len),
                                    auth_data, auth_data_len) == CTAP2_OK;
}

/**
 * \brief Builds packed-attestation makeCredential response CBOR payload.
 * \param auth_data Authenticator data bytes.
 * \param auth_data_len Length of `auth_data`.
 * \param sig Attestation signature bytes.
 * \param sig_len Length of `sig`.
 * \param cert Optional attestation certificate.
 * \param cert_len Length of `cert`.
 * \param enterprise The attestation is an enterprise attestation (epAtt true).
 * \param large_blob_key largeBlobKey (0x05) of the credential, or `nullptr` to omit it.
 * \param response Destination CTAP2 response buffer.
 * \param response_len In/out response buffer length.
 * \return CTAP2 status code.
 */
static uint8_t ctap2_build_make_credential_response_packed(const uint8_t *auth_data,
                                                            uint16_t auth_data_len,
                                                            const uint8_t *sig,
                                                            uint8_t sig_len,
                                                            const uint8_t *cert,
                                                            uint16_t cert_len,
                                                            bool enterprise,
                                                            const uint8_t *large_blob_key,
                                                            uint8_t *response,
                                                            uint16_t *response_len) {
    cbor_writer_t w;
    cbor_writer_init(&w, response + 1, *response_len - 1);

    cbor_encode_map(&w, 3 + enterprise + (large_blob_key != nullptr));

    // fmt
    cbor_encode_uint(&w, CTAP2_MC_RESP_FMT);
    if (sig_len == 0 && (cert == NULL || cert_len == 0)) {
        // None attestation
        cbor_encode_text(&w, "none");
    } else {
        cbor_encode_text(&w, "packed");
    }

    // authData
    cbor_encode_uint(&w, CTAP2_MC_RESP_AUTH_DATA);
    cbor_encode_bytes(&w, auth_data, auth_data_len);

    // attStmt
    cbor_encode_uint(&w, CTAP2_MC_RESP_ATT_STMT);
    if (sig_len == 0 && (cert == NULL || cert_len == 0)) {
        // None attestation - empty map
        cbor_encode_map(&w, 0);
    } else if (cert && cert_len > 0) {
        // Basic attestation with certificate
        cbor_encode_map(&w, 3);
        cbor_encode_text(&w, "alg");
        cbor_encode_int(&w, COSE_ALG_ES256);
        cbor_encode_text(&w, "sig");
        cbor_encode_bytes(&w, sig, sig_len);
        cbor_encode_text(&w, "x5c");
        cbor_encode_array(&w, 1);  // Array with single certificate
        cbor_encode_bytes(&w, cert, cert_len);
    } else {
        // Self attestation (no certificate)
        cbor_encode_map(&w, 2);
        cbor_encode_text(&w, "alg");
        cbor_encode_int(&w, COSE_ALG_ES256);
        cbor_encode_text(&w, "sig");
        cbor_encode_bytes(&w, sig, sig_len);
    }

    if (enterprise) {
        cbor_encode_uint(&w, CTAP2_MC_RESP_EP_ATT);
        cbor_encode_bool(&w, true);
    }

    if (large_blob_key) {
        cbor_encode_uint(&w, CTAP2_MC_RESP_LARGE_BLOB_KEY);
        cbor_encode_bytes(&w, large_blob_key, FIDO2_LARGE_BLOB_KEY_LEN);
    }

    if (cbor_writer_error(&w)) {
        response[0] = CTAP2_ERR_OTHER;
        *response_len = 1;
        return CTAP2_ERR_OTHER;
    }

    response[0] = CTAP2_OK;
    *response_len = 1 + cbor_writer_length(&w);
    return CTAP2_OK;
}

/**
 * \brief Generates ephemeral P-256 key pair and exports 64-byte `X||Y` public key.
 * \param scalar Destination private key; the caller wipes it.
 * \param pubkey Destination buffer for public key coordinates.
 * \return `true` on success, otherwise `false`.
 */
static bool ctap2_generate_ephemeral_keypair(uint8_t scalar[crypto::P256_SCALAR_LEN], uint8_t pubkey[64]) {
    uint8_t point[crypto::P256_POINT_LEN];
    if (!crypto::p256Generate(ctap2_random, scalar, point)) return false;
    memcpy(pubkey, point + 1, 64);
    return true;
}

/**
 * \brief Signs a message with a P-256 private key (ECDSA over SHA-256).
 * \param scalar Private key.
 * \param msg Message bytes to hash and sign.
 * \param msg_len Length of `msg`.
 * \param sig Destination of the DER signature, FIDO2_SIG_MAX_SIZE bytes.
 * \param sig_len Output signature length.
 * \return `true` on success, otherwise `false`.
 */
static bool ctap2_sign_with_scalar(const uint8_t scalar[crypto::P256_SCALAR_LEN],
                                   const uint8_t *msg, size_t msg_len,
                                   uint8_t *sig, size_t *sig_len) {
    uint8_t hash[crypto::SHA256_LEN];
    uint8_t raw_sig[FIDO2_SIG_SIZE];
    if (!sha256(msg, msg_len, hash) || !crypto::p256Sign(scalar, hash, raw_sig)) return false;
    *sig_len = fido2_der_signature(raw_sig, sig);
    return true;
}

/**
 * \brief Builds raw authenticatorData structure.
 * \param rp_id_hash SHA-256 hash of RP ID.
 * \param flags Authenticator data flags.
 * \param sign_count Signature counter value.
 * \param attested_cred_data Optional attested credential block.
 * \param attested_cred_len Length of `attested_cred_data`.
 * \param ext_data Optional extension CBOR bytes.
 * \param ext_len Length of `ext_data`.
 * \param out Destination buffer.
 * \param out_len Output length.
 * \return CTAP2 status code.
 */
static uint8_t build_authenticator_data(
    const uint8_t *rp_id_hash,
    uint8_t flags,
    uint32_t sign_count,
    const uint8_t *attested_cred_data,
    uint16_t attested_cred_len,
    const uint8_t *ext_data,
    uint16_t ext_len,
    uint8_t *out,
    uint16_t *out_len
) {
    uint16_t offset = 0;

    // RP ID hash (32 bytes)
    memcpy(out + offset, rp_id_hash, 32);
    offset += 32;

    // Flags (1 byte)
    if (ext_data && ext_len > 0) {
        flags |= 0x80;  // ED
    }
    out[offset++] = flags;

    // Sign count (4 bytes, big endian)
    out[offset++] = (sign_count >> 24) & 0xFF;
    out[offset++] = (sign_count >> 16) & 0xFF;
    out[offset++] = (sign_count >> 8) & 0xFF;
    out[offset++] = sign_count & 0xFF;

    // Attested credential data (if present)
    if (attested_cred_data && attested_cred_len > 0) {
        memcpy(out + offset, attested_cred_data, attested_cred_len);
        offset += attested_cred_len;
    }

    if (ext_data && ext_len > 0) {
        memcpy(out + offset, ext_data, ext_len);
        offset += ext_len;
    }

    *out_len = offset;
    return CTAP2_OK;
}

/**
 * \brief Requests user-presence confirmation through platform callback.
 * \param rp_id RP ID shown to user.
 * \param action Requested user action type.
 * \param user_name Optional user name shown for registration.
 * \param timeout_status Status of a prompt that timed out; makeCredential and
 *        getAssertion deny (CTAP 2.1 6.1.2 step 14, 6.2.2 step 9),
 *        authenticatorReset (6.6) and authenticatorSelection (6.9) report the
 *        timeout.
 * \param identifies_badge The registration returns an enterprise attestation.
 * \return `CTAP2_OK` when approved, `CTAP2_ERR_KEEPALIVE_CANCEL` when the host
 *         cancelled the request (CTAP 2.1 11.2.9.1.5), `timeout_status` on a
 *         timeout, otherwise `CTAP2_ERR_OPERATION_DENIED`.
 */
static uint8_t wait_for_user_presence(const char *rp_id, fido2_action_t action, const char *user_name,
                                      uint8_t timeout_status = CTAP2_ERR_OPERATION_DENIED,
                                      bool identifies_badge = false) {
    LOG_I(TAG, "User presence required for %s at %s",
          action == FIDO2_ACTION_REGISTER ? "registration" : "authentication",
          rp_id ? rp_id : "unknown");

    // Send keepalive to signal user presence is needed
    ctap2_send_keepalive(CTAP_STATUS_UPNEEDED);

    // Request user presence via callback
    fido2_user_presence_result_t result = fido2_request_user_presence(rp_id, action, user_name, identifies_badge);
    if (result == FIDO2_UP_APPROVED && !state_dropped()) {
        LOG_I(TAG, "User presence approved");
        return CTAP2_OK;
    }
    if (ctap2_is_cancelled()) {
        LOG_I(TAG, "User presence cancelled by the host");
        return CTAP2_ERR_KEEPALIVE_CANCEL;
    }
    LOG_I(TAG, "User presence not given: %d", result);
    return result == FIDO2_UP_TIMEOUT ? timeout_status : CTAP2_ERR_OPERATION_DENIED;
}

/**
 * \brief Reported maximum message size for `authenticatorGetInfo`: the
 *        message buffer of each transport, which holds every request and response.
 */
static constexpr uint64_t CTAP2_INFO_MAX_MSG_SIZE_VALUE = CTAP_MAX_MSG_SIZE;
/** \brief Reported maxCredentialCountInList for `authenticatorGetInfo`. */
static constexpr uint64_t CTAP2_INFO_MAX_CRED_LIST_COUNT_VALUE = 8;

/**
 * \brief Encodes the supported FIDO/U2F versions into the getInfo CBOR map;
 *        U2F is disabled while alwaysUv is on (CTAP 2.1 7.2.4).
 */
static void encode_info_versions(cbor_writer_t *w) {
    const bool u2f = !fido2_storage_get_always_uv();
    cbor_encode_uint(w, CTAP2_INFO_VERSIONS);
    cbor_encode_array(w, u2f ? 3 : 2);
    cbor_encode_text(w, "FIDO_2_0");
    cbor_encode_text(w, "FIDO_2_1");
    if (u2f) cbor_encode_text(w, "U2F_V2");
}

/** \brief Encodes the supported CTAP extensions. */
static void encode_info_extensions(cbor_writer_t *w) {
    cbor_encode_uint(w, CTAP2_INFO_EXTENSIONS);
    cbor_encode_array(w, 5);
    cbor_encode_text(w, "credProtect");
    cbor_encode_text(w, "hmac-secret");
    cbor_encode_text(w, "hmac-secret-mc");
    cbor_encode_text(w, "largeBlobKey");
    cbor_encode_text(w, "minPinLength");
}

/** \brief Encodes the authenticator AAGUID into the getInfo CBOR map. */
static void encode_info_aaguid(cbor_writer_t *w) {
    cbor_encode_uint(w, CTAP2_INFO_AAGUID);
    cbor_encode_bytes(w, AAGUID, 16);
}

/** \brief Encodes the supported authenticator options, keys sorted by length. */
static void encode_info_options(cbor_writer_t *w) {
    // No "uv": the badge has no built-in user verification (CTAP 2.1 6.4).
    const bool always_uv = fido2_storage_get_always_uv();
    cbor_encode_uint(w, CTAP2_INFO_OPTIONS);
    const bool ep_capable = u2f_ep_rp_list_set();
    cbor_encode_map(w, ep_capable ? 12 : 11);
    if (ep_capable) {
        cbor_encode_text(w, "ep");           // 2 chars
        cbor_encode_bool(w, fido2_storage_get_enterprise_attestation());
    }
    cbor_encode_text(w, "rk");               // 2 chars
    cbor_encode_bool(w, true);
    cbor_encode_text(w, "up");               // 2 chars
    cbor_encode_bool(w, true);
    cbor_encode_text(w, "plat");             // 4 chars
    cbor_encode_bool(w, false);
    cbor_encode_text(w, "alwaysUv");         // 8 chars
    cbor_encode_bool(w, always_uv);
    cbor_encode_text(w, "credMgmt");         // 8 chars
    cbor_encode_bool(w, true);
    cbor_encode_text(w, "authnrCfg");        // 9 chars
    cbor_encode_bool(w, true);
    cbor_encode_text(w, "clientPin");        // 9 chars
    cbor_encode_bool(w, pin_storage_is_set());
    cbor_encode_text(w, "largeBlobs");       // 10 chars
    cbor_encode_bool(w, true);
    cbor_encode_text(w, "pinUvAuthToken");   // 14 chars
    cbor_encode_bool(w, true);
    cbor_encode_text(w, "setMinPINLength");  // 15 chars
    cbor_encode_bool(w, true);
    cbor_encode_text(w, "makeCredUvNotRqd"); // 16 chars
    cbor_encode_bool(w, !always_uv);
}

/** \brief Encodes the maxMsgSize entry into the getInfo CBOR map. */
static void encode_info_max_msg_size(cbor_writer_t *w) {
    cbor_encode_uint(w, CTAP2_INFO_MAX_MSG_SIZE);
    cbor_encode_uint(w, CTAP2_INFO_MAX_MSG_SIZE_VALUE);
}

/** \brief Encodes the supported pinUvAuthProtocols list. */
static void encode_info_pin_uv_auth_protocols(cbor_writer_t *w) {
    cbor_encode_uint(w, CTAP2_INFO_PIN_UV_AUTH_PROTOCOLS);
    cbor_encode_array(w, 2);              // decreasing preference
    cbor_encode_uint(w, PIN_PROTOCOL_TWO);
    cbor_encode_uint(w, PIN_PROTOCOL_ONE);
}

/** \brief Encodes the maxCredentialCountInList entry. */
static void encode_info_max_cred_count(cbor_writer_t *w) {
    cbor_encode_uint(w, CTAP2_INFO_MAX_CRED_COUNT_IN_LIST);
    cbor_encode_uint(w, CTAP2_INFO_MAX_CRED_LIST_COUNT_VALUE);
}

/** \brief Encodes the maxCredentialIdLength entry. */
static void encode_info_max_cred_id_length(cbor_writer_t *w) {
    cbor_encode_uint(w, CTAP2_INFO_MAX_CRED_ID_LENGTH);
    cbor_encode_uint(w, FIDO2_CRED_ID_LEN);
}

/** \brief Encodes the supported transports list. */
static void encode_info_transports(cbor_writer_t *w) {
    cbor_encode_uint(w, CTAP2_INFO_TRANSPORTS);
    cbor_encode_array(w, 1);
    cbor_encode_text(w, INFO_TRANSPORTS[0]);
}

/** \brief Encodes the supported algorithms array (PublicKeyCredentialParameters). */
static void encode_info_algorithms(cbor_writer_t *w) {
    cbor_encode_uint(w, CTAP2_INFO_ALGORITHMS);
    cbor_encode_array(w, 2);
    // ES256 (P-256/ECDSA) - keys sorted by length: "alg" (3) < "type" (4)
    cbor_encode_map(w, 2);
    cbor_encode_text(w, "alg");
    cbor_encode_int(w, COSE_ALG_ES256);
    cbor_encode_text(w, "type");
    cbor_encode_text(w, "public-key");
    // EdDSA (Ed25519)
    cbor_encode_map(w, 2);
    cbor_encode_text(w, "alg");
    cbor_encode_int(w, COSE_ALG_EDDSA);
    cbor_encode_text(w, "type");
    cbor_encode_text(w, "public-key");
}

/** \brief Encodes the maxSerializedLargeBlobArray entry. */
static void encode_info_max_large_blob(cbor_writer_t *w) {
    cbor_encode_uint(w, CTAP2_INFO_MAX_SERIALIZED_LARGE_BLOB_ARRAY);
    cbor_encode_uint(w, cdc::mod_fido2::kLargeBlobMaxArray);
}

/** \brief Encodes forcePINChange: token issue waits for a badge PIN change. */
static void encode_info_force_pin_change(cbor_writer_t *w) {
    cbor_encode_uint(w, CTAP2_INFO_FORCE_PIN_CHANGE);
    cbor_encode_bool(w, cdc::core::PinManager::instance().isBadgePinChangeRequired());
}

/** \brief Encodes the current minPINLength policy floor. */
static void encode_info_min_pin_length(cbor_writer_t *w) {
    cbor_encode_uint(w, CTAP2_INFO_MIN_PIN_LENGTH);
    cbor_encode_uint(w, pin_storage_get_min_pin_floor());
}

/** \brief Encodes maxRPIDsForSetMinPINLength, remainingDiscoverableCredentials and maxPINLength. */
static void encode_info_limits(cbor_writer_t *w) {
    cbor_encode_uint(w, CTAP2_INFO_MAX_RPIDS_FOR_MIN_PIN);
    cbor_encode_uint(w, FIDO2_MIN_PIN_RPIDS_MAX);
    cbor_encode_uint(w, CTAP2_INFO_REMAINING_DISC_CREDS);
    cbor_encode_uint(w, fido2_storage_free_count());
    cbor_encode_uint(w, CTAP2_INFO_MAX_PIN_LENGTH);
    cbor_encode_uint(w, cdc::core::PinManager::BADGE_PIN_MAX);
}

#if CTAP2_DEBUG
/** \brief Hex-dumps a getInfo response buffer to the debug log. */
static void dump_get_info_response(const uint8_t *response, uint16_t len) {
    LOG_I(TAG, "getInfo response len=%u", len);
    for (uint16_t offset = 0; offset < len; offset += 16) {
        char hex[50] = {0};
        int dump_len = ((len - offset) < 16) ? (len - offset) : 16;
        for (int i = 0; i < dump_len; i++) {
            sprintf(hex + (i * 3), "%02X ", response[offset + i]);
        }
        LOG_D(TAG, "%03u: %s", offset, hex);
    }
}
#endif

/**
 * \brief Handles CTAP2 `authenticatorGetInfo` (`0x04`).
 * \param response Output response buffer.
 * \param response_len In/out response length.
 * \return CTAP2 status code.
 */
uint8_t ctap2_get_info(uint8_t *response, uint16_t *response_len) {
    cbor_writer_t w;
    cbor_writer_init(&w, response + 1, *response_len - 1);

    // Response is a map of 16 entries (CTAP 2.1 getInfo and maxPINLength)
    cbor_encode_map(&w, 16);
    encode_info_versions(&w);
    encode_info_extensions(&w);
    encode_info_aaguid(&w);
    encode_info_options(&w);
    encode_info_max_msg_size(&w);
    encode_info_pin_uv_auth_protocols(&w);
    encode_info_max_cred_count(&w);
    encode_info_max_cred_id_length(&w);
    encode_info_transports(&w);
    encode_info_algorithms(&w);
    encode_info_max_large_blob(&w);   // 0x0B
    encode_info_force_pin_change(&w); // 0x0C
    encode_info_min_pin_length(&w);   // 0x0D
    encode_info_limits(&w);           // 0x10, 0x14, 0x1D

    if (cbor_writer_error(&w)) {
        response[0] = CTAP2_ERR_OTHER;
        *response_len = 1;
        return CTAP2_ERR_OTHER;
    }

    response[0] = CTAP2_OK;
    *response_len = 1 + cbor_writer_length(&w);

#if CTAP2_DEBUG
    dump_get_info_response(response, *response_len);
#endif

    return CTAP2_OK;
}

#ifdef __DOXYGEN__
namespace cdc::mod_fido2 {
#endif

/**
 * \brief Parses one PublicKeyCredentialDescriptor and extracts its credential ID.
 * \param r CBOR reader positioned at one descriptor map.
 * \param cred_id Output credential ID buffer.
 * \param cred_id_len Output credential ID length.
 * \return `true` on success, otherwise `false`.
 */
static bool parse_credential_descriptor(cbor_reader_t *r, uint8_t *cred_id,
                                           size_t *cred_id_len) {
    int cred_map = cbor_read_map(r);
    if (cred_map < 0) {
        return false;
    }

    *cred_id_len = 0;
    bool have_id = false;

    for (int k = 0; k < cred_map; k++) {
        char cred_key[16];
        if (!cbor_read_key(r, cred_key, sizeof(cred_key))) {
            return false;
        }
        if (strcmp(cred_key, "id") == 0) {
            // A credential ID of another length was not issued by this badge.
            cbor_item_t id;
            if (!cbor_read_item(r, &id) || id.type != CBOR_BYTES) {
                return false;
            }
            if (id.length == FIDO2_CRED_ID_LEN) {
                memcpy(cred_id, id.bytes, FIDO2_CRED_ID_LEN);
                *cred_id_len = FIDO2_CRED_ID_LEN;
                have_id = true;
            }
        } else if (!cbor_skip_item(r)) {
            return false;
        }
    }

    return have_id;
}

/**
 * \brief Parses a list of PublicKeyCredentialDescriptors (allowList, excludeList)
 *        into the slots of the stored credentials it names.
 * \param r CBOR reader positioned at the array.
 * \param slots Output slots, FIDO2_MAX_CREDENTIALS entries, without duplicates.
 * \param count Output number of slots.
 * \return CTAP2_ERR_INVALID_CBOR on malformed CBOR, otherwise CTAP2_OK.
 */
static uint8_t parse_credential_list(cbor_reader_t *r, uint8_t *slots, uint8_t *count) {
    int list_count = cbor_read_array(r);
    if (list_count < 0) {
        return CTAP2_ERR_INVALID_CBOR;
    }

    for (int j = 0; j < list_count; j++) {
        uint8_t cred_id[FIDO2_CRED_ID_LEN];
        size_t cred_id_len = 0;

        if (!parse_credential_descriptor(r, cred_id, &cred_id_len)) {
            if (cbor_reader_error(r)) return CTAP2_ERR_INVALID_CBOR;
            continue;
        }

        int8_t slot = fido2_storage_find_slot_by_cred_id(cred_id, cred_id_len);
        if (slot < 0) {
            continue;
        }

        // Avoid duplicates
        bool exists = false;
        for (uint8_t m = 0; m < *count; m++) {
            if (slots[m] == (uint8_t)slot) {
                exists = true;
                break;
            }
        }
        if (!exists && *count < FIDO2_MAX_CREDENTIALS) {
            slots[(*count)++] = (uint8_t)slot;
        }
    }

    return cbor_reader_error(r) ? CTAP2_ERR_INVALID_CBOR : CTAP2_OK;
}

/** \brief The PublicKeyCredentialUserEntity fields the badge stores. */
struct UserEntity {
    uint8_t id[FIDO2_USER_ID_MAX_LEN];
    uint8_t id_len;
    bool has_id;
    char name[FIDO2_USER_NAME_MAX_LEN];     // empty when absent
    char display_name[FIDO2_USER_NAME_MAX_LEN];
    bool too_long;                          // a name was cut to its buffer
};

/** \brief Parsed parameters for `authenticatorMakeCredential`. */
struct MakeCredentialParams {
    uint8_t client_data_hash[32];
    char rp_id[CTAP2_RP_ID_INPUT_MAX];
    uint8_t rp_id_hash[32];
    UserEntity user;
    bool rk;
    uint8_t cred_protect;
    bool has_large_blob_key;        // extension largeBlobKey present
    bool large_blob_key;            // its value
    bool hmac_secret;               // extension hmac-secret: true
    bool has_hmac_secret_mc;        // extension hmac-secret-mc present
    HmacSecretInput hmac_secret_mc; // its input
    bool min_pin_length;            // extension minPinLength: true
    bool has_enterprise;            // enterpriseAttestation present
    uint64_t enterprise;            // its value
    bool enterprise_attested;       // the response carries the enterprise attestation
    bool uv_verified;
    int alg;
    bool option_uv;
    bool option_up;
    uint8_t pin_uv_auth_param[64];
    size_t pin_uv_auth_param_len;
    bool has_pin_uv_auth_param;
    uint64_t pin_uv_auth_protocol;
    bool has_pin_uv_auth_protocol;
    bool has_client_data;
    bool has_rp;
    bool has_cred_params;           // pubKeyCredParams was present
    bool has_alg;                   // it named a supported algorithm
    uint8_t exclude_slots[FIDO2_MAX_CREDENTIALS];   // stored credentials the excludeList names
    uint8_t exclude_count;

    void clear() {
        memset(this, 0, sizeof(*this));
        option_up = true;  // Default: UP required
    }
};

/**
 * \brief Parses the RP map from a makeCredential CBOR request.
 * \param r CBOR reader positioned at the RP map.
 * \param p Output parameter structure to fill.
 * \return `true` on success, otherwise `false`.
 */
static bool parse_rp_map(cbor_reader_t *r, MakeCredentialParams *p) {
    int rp_count = cbor_read_map(r);
    if (rp_count < 0) return false;

    for (int j = 0; j < rp_count; j++) {
        char rp_key[16];
        if (!cbor_read_key(r, rp_key, sizeof(rp_key))) {
            return false;
        }
        if (strcmp(rp_key, "id") == 0) {
            size_t id_len;
            if (!cbor_read_text(r, p->rp_id, sizeof(p->rp_id), &id_len)) return false;
            if (!sha256_str(p->rp_id, p->rp_id_hash)) return false;
            p->has_rp = true;
        } else if (!cbor_skip_item(r)) {
            return false;
        }
    }
    return !cbor_reader_error(r);
}

/**
 * \brief Parses a PublicKeyCredentialUserEntity map (makeCredential, updateUserInformation).
 * \param r CBOR reader positioned at the user map.
 * \param u Output, zero-initialised by the caller.
 * \return `true` on success, otherwise `false`.
 */
static bool parse_user_map(cbor_reader_t *r, UserEntity *u) {
    int user_count = cbor_read_map(r);
    if (user_count < 0) return false;

    for (int j = 0; j < user_count; j++) {
        char user_key[16];
        if (!cbor_read_key(r, user_key, sizeof(user_key))) {
            return false;
        }
        if (strcmp(user_key, "id") == 0) {
            size_t id_len = 0;
            if (!cbor_read_bytes(r, u->id, sizeof(u->id), &id_len)) return false;
            u->id_len = static_cast<uint8_t>(id_len);
            u->has_id = true;
        } else if (strcmp(user_key, "name") == 0 || strcmp(user_key, "displayName") == 0) {
            // A name is kept up to its buffer, cut on a character boundary.
            char *out = user_key[0] == 'n' ? u->name : u->display_name;
            cbor_reader_t probe = *r;
            cbor_item_t text;
            if (cbor_read_item(&probe, &text) && text.length >= FIDO2_USER_NAME_MAX_LEN) u->too_long = true;
            if (!cbor_read_text_prefix(r, out, FIDO2_USER_NAME_MAX_LEN)) return false;
        } else if (!cbor_skip_item(r)) {
            return false;
        }
    }
    return !cbor_reader_error(r);
}

/**
 * \brief Parses `pubKeyCredParams` and selects a supported algorithm.
 * \param r CBOR reader positioned at the params array.
 * \param p Output parameter structure to fill.
 * \return `true` on success, otherwise `false`.
 */
static bool parse_pubkey_cred_params(cbor_reader_t *r, MakeCredentialParams *p) {
    int params_count = cbor_read_array(r);
    if (params_count < 0) return false;

    p->has_cred_params = true;
    for (int j = 0; j < params_count; j++) {
        int param_count = cbor_read_map(r);
        if (param_count < 0) return false;
        int64_t param_alg = 0;
        bool public_key = false;
        for (int k = 0; k < param_count; k++) {
            char param_key[8];
            if (!cbor_read_key(r, param_key, sizeof(param_key))) {
                return false;
            }
            if (strcmp(param_key, "alg") == 0) {
                if (!cbor_read_int(r, &param_alg)) return false;
            } else if (strcmp(param_key, "type") == 0) {
                char type[16];
                if (!cbor_read_key(r, type, sizeof(type))) return false;
                public_key = strcmp(type, "public-key") == 0;
            } else if (!cbor_skip_item(r)) {
                return false;
            }
        }
        // We support ES256 (P-256/ECDSA) and EdDSA (Ed25519)
        if (!p->has_alg && public_key && (param_alg == COSE_ALG_ES256 || param_alg == COSE_ALG_EDDSA)) {
            p->alg = param_alg;
            p->has_alg = true;
        }
    }
    return !cbor_reader_error(r);
}

/**
 * \brief Parses makeCredential extensions map from CBOR.
 * \param r CBOR reader positioned at the extensions map.
 * \param p Output parameter structure to fill.
 * \return `true` on success, otherwise `false`.
 */
static bool parse_extensions_map(cbor_reader_t *r, MakeCredentialParams *p) {
    int ext_count = cbor_read_map(r);
    if (ext_count < 0) return false;

    for (int j = 0; j < ext_count; j++) {
        char ext_key[16];
        if (!cbor_read_key(r, ext_key, sizeof(ext_key))) {
            return false;
        }
        if (strcmp(ext_key, "credProtect") == 0) {
            uint64_t level;
            if (!cbor_read_uint(r, &level)) return false;
            if (level >= 1 && level <= 3) {
                p->cred_protect = (uint8_t)level;
                LOG_I(TAG, "credProtect requested: level=%u", p->cred_protect);
            }
        } else if (strcmp(ext_key, "largeBlobKey") == 0) {
            if (!cbor_read_bool(r, &p->large_blob_key)) return false;
            p->has_large_blob_key = true;
        } else if (strcmp(ext_key, "hmac-secret") == 0) {
            if (!cbor_read_bool(r, &p->hmac_secret)) return false;
        } else if (strcmp(ext_key, "minPinLength") == 0) {
            if (!cbor_read_bool(r, &p->min_pin_length)) return false;
        } else if (strcmp(ext_key, "hmac-secret-mc") == 0) {
            if (!cdc::mod_fido2::hmacSecretParse(r, &p->hmac_secret_mc)) return false;
            p->has_hmac_secret_mc = true;
        } else if (!cbor_skip_item(r)) {
            return false;
        }
    }
    return !cbor_reader_error(r);
}

/**
 * \brief Parses makeCredential options map from CBOR.
 * \param r CBOR reader positioned at the options map.
 * \param p Output parameter structure to fill.
 * \return `true` on success, otherwise `false`.
 */
static bool parse_options_map(cbor_reader_t *r, MakeCredentialParams *p) {
    int opt_count = cbor_read_map(r);
    if (opt_count < 0) return false;

    for (int j = 0; j < opt_count; j++) {
        char opt_key[8];
        if (!cbor_read_key(r, opt_key, sizeof(opt_key))) {
            return false;
        }
        if (strcmp(opt_key, "rk") == 0) {
            cbor_read_bool(r, &p->rk);
        } else if (strcmp(opt_key, "uv") == 0) {
            cbor_read_bool(r, &p->option_uv);
        } else if (strcmp(opt_key, "up") == 0) {
            cbor_read_bool(r, &p->option_up);
        } else if (!cbor_skip_item(r)) {
            return false;
        }
    }
    return !cbor_reader_error(r);
}

/**
 * \brief Parses complete makeCredential request map from CBOR payload.
 * \param data CBOR request payload.
 * \param data_len Length of `data`.
 * \param p Output parameter structure.
 * \return CTAP2 status code.
 */
static uint8_t parse_make_credential_params(const uint8_t *data, uint16_t data_len,
                                            MakeCredentialParams *p) {
    cbor_reader_t r;
    cbor_reader_init(&r, data, data_len);
    p->clear();

    int map_count = cbor_read_map(&r);
    if (map_count < 0) {
        return CTAP2_ERR_INVALID_CBOR;
    }

    for (int i = 0; i < map_count; i++) {
        uint64_t key;
        if (!cbor_read_uint(&r, &key)) {
            return CTAP2_ERR_INVALID_CBOR;
        }

        switch (key) {
            case CTAP2_MC_CLIENT_DATA_HASH: {
                size_t len;
                if (!cbor_read_bytes(&r, p->client_data_hash, 32, &len) || len != 32) {
                    return CTAP2_ERR_INVALID_CBOR;
                }
                p->has_client_data = true;
                break;
            }
            case CTAP2_MC_RP:
                if (!parse_rp_map(&r, p)) return CTAP2_ERR_INVALID_CBOR;
                break;
            case CTAP2_MC_USER:
                if (!parse_user_map(&r, &p->user)) return CTAP2_ERR_INVALID_CBOR;
                break;
            case CTAP2_MC_PUB_KEY_CRED_PARAMS:
                if (!parse_pubkey_cred_params(&r, p)) return CTAP2_ERR_INVALID_CBOR;
                break;
            case CTAP2_MC_EXTENSIONS:
                if (!parse_extensions_map(&r, p)) return CTAP2_ERR_INVALID_CBOR;
                break;
            case CTAP2_MC_OPTIONS:
                if (!parse_options_map(&r, p)) return CTAP2_ERR_INVALID_CBOR;
                break;
            case CTAP2_MC_EXCLUDE_LIST: {
                const uint8_t st = parse_credential_list(&r, p->exclude_slots, &p->exclude_count);
                if (st != CTAP2_OK) return st;
                break;
            }
            case CTAP2_MC_PIN_UV_AUTH_PARAM:
                if (!cbor_read_bytes(&r, p->pin_uv_auth_param, sizeof(p->pin_uv_auth_param),
                                     &p->pin_uv_auth_param_len)) {
                    return CTAP2_ERR_INVALID_CBOR;
                }
                p->has_pin_uv_auth_param = true;
                break;
            case CTAP2_MC_PIN_UV_AUTH_PROTOCOL:
                if (!cbor_read_uint(&r, &p->pin_uv_auth_protocol)) {
                    return CTAP2_ERR_INVALID_CBOR;
                }
                p->has_pin_uv_auth_protocol = true;
                break;
            case CTAP2_MC_ENTERPRISE_ATTESTATION:
                if (!cbor_read_uint(&r, &p->enterprise)) return CTAP2_ERR_INVALID_CBOR;
                p->has_enterprise = true;
                break;
            default:
                cbor_skip_item(&r);
                break;
        }
    }
    if (cbor_reader_error(&r)) {
        return CTAP2_ERR_INVALID_CBOR;
    }

    // Validate required parameters (CTAP 2.1 6.1.2 step 3)
    if (!p->has_client_data || !p->has_rp || !p->user.has_id || !p->has_cred_params) {
        return CTAP2_ERR_MISSING_PARAMETER;
    }
    if (!p->has_alg) {
        return CTAP2_ERR_UNSUPPORTED_ALGORITHM;
    }

    return CTAP2_OK;
}

/**
 * \brief Whether a pinUvAuthProtocol value is one the badge implements (1 or 2).
 */
static bool pin_protocol_supported(uint64_t protocol) {
    return protocol == PIN_PROTOCOL_ONE || protocol == PIN_PROTOCOL_TWO;
}

/**
 * \brief CTAP 2.1 verify(): whether `param` is HMAC-SHA-256(key, msg), its
 *        first 16 bytes for protocol 1 and all 32 bytes for protocol 2.
 *        Compares in constant time and clears the computed MAC.
 */
static bool pin_uv_mac_matches(const uint8_t *key, size_t key_len, uint64_t protocol,
                               const uint8_t *msg, size_t msg_len,
                               const uint8_t *param, size_t param_len) {
    uint8_t mac[32];
    const size_t mac_len = (protocol == PIN_PROTOCOL_ONE) ? PIN_P1_AUTH_SIZE : sizeof(mac);
    const bool ok = param_len == mac_len &&
                    crypto::hmac(crypto::Hash::Sha256, key, key_len, msg, msg_len, mac) &&
                    crypto::equalConstTime(param, mac, mac_len);
    mbedtls_platform_zeroize(mac, sizeof(mac));
    return ok;
}

/** \brief Message a pinUvAuthParam covers: at most 34 bytes in front of the subCommandParams of a request. */
EXT_RAM_BSS_ATTR static uint8_t g_auth_msg[34 + CTAP_MAX_MSG_SIZE];

/**
 * \brief Checks a pinUvAuthParam made with the pinUvAuthToken over `msg`.
 *
 * The one check of every command that takes a pinUvAuthParam. The permissions
 * RP ID is checked by the caller, which knows the RP of the request.
 *
 * \param msg Message the platform authenticated.
 * \param msg_len Length of `msg`.
 * \param has_protocol Whether the request carried pinUvAuthProtocol.
 * \param protocol pinUvAuthProtocol of the request.
 * \param param pinUvAuthParam.
 * \param param_len Length of `param`.
 * \param required_perm Permission bit the token must carry.
 * \return CTAP2_ERR_PUAT_REQUIRED without pinUvAuthParam, CTAP2_ERR_MISSING_PARAMETER
 *         without protocol, CTAP1_ERR_INVALID_PARAMETER for an unsupported one, CTAP2_ERR_PIN_AUTH_INVALID for an unusable token,
 *         a missing permission or a wrong MAC, otherwise CTAP2_OK.
 */
static uint8_t verify_token_param(const uint8_t *msg, size_t msg_len, bool has_protocol,
                                  uint64_t protocol, const uint8_t *param, size_t param_len,
                                  uint8_t required_perm) {
    if (param_len == 0) return CTAP2_ERR_PUAT_REQUIRED;
    if (!has_protocol) return CTAP2_ERR_MISSING_PARAMETER;
    if (!pin_protocol_supported(protocol)) return CTAP1_ERR_INVALID_PARAMETER;
    if (!token_usable() || !(g_client_pin.token_permissions & required_perm) ||
        !pin_uv_mac_matches(g_client_pin.pin_token, sizeof(g_client_pin.pin_token), protocol,
                            msg, msg_len, param, param_len)) {
        return CTAP2_ERR_PIN_AUTH_INVALID;
    }
    g_client_pin.token_used = true;
    return CTAP2_OK;
}

/**
 * \brief CTAP 2.1 step 1 of makeCredential and getAssertion: a zero-length
 *        pinUvAuthParam asks for a touch and whether a PIN is set.
 * \param rp_id RP ID of the request.
 * \return CTAP2_ERR_PIN_INVALID with a badge PIN, CTAP2_ERR_PIN_NOT_SET without,
 *         or the status of a denied touch.
 */
static uint8_t zero_length_pin_param(const char *rp_id) {
    const uint8_t status = wait_for_user_presence(rp_id, FIDO2_ACTION_SELECT, NULL);
    if (status != CTAP2_OK) return status;
    return pin_storage_is_set() ? CTAP2_ERR_PIN_INVALID : CTAP2_ERR_PIN_NOT_SET;
}

/**
 * \brief Status of step 2: the pinUvAuthProtocol that goes with a pinUvAuthParam.
 */
static uint8_t pin_protocol_status(bool has_protocol, uint64_t protocol) {
    if (!has_protocol) return CTAP2_ERR_MISSING_PARAMETER;
    return pin_protocol_supported(protocol) ? CTAP2_OK : CTAP1_ERR_INVALID_PARAMETER;
}

/**
 * \brief Verifies `pinUvAuthParam` for makeCredential and binds an unbound token to the RP.
 * \param p Parsed makeCredential parameters.
 * \return CTAP2 status code.
 */
static uint8_t verify_pin_uv_auth(MakeCredentialParams *p) {
    if (!token_rp_allows(p->rp_id_hash)) {
        LOG_W(TAG, "makeCredential: pinUvAuthToken bound to another rpId");
        return CTAP2_ERR_PIN_AUTH_INVALID;
    }
    const uint8_t status = verify_token_param(p->client_data_hash, sizeof(p->client_data_hash), true,
                                              p->pin_uv_auth_protocol, p->pin_uv_auth_param,
                                              p->pin_uv_auth_param_len, PIN_PERM_MAKE_CREDENTIAL);
    if (status != CTAP2_OK) {
        LOG_W(TAG, "makeCredential: pinUvAuthParam not accepted: 0x%02X", status);
        return status;
    }
    LOG_I(TAG, "makeCredential: pinUvAuthParam verified - UV=1");
    p->uv_verified = true;
    token_note_rp_use(p->rp_id_hash);
    return CTAP2_OK;
}

/**
 * \brief Handles the browser probe RP IDs `.dummy` and `make.me.blink`: after a
 *        touch on the device-selection prompt it returns a self-attested
 *        response of a throwaway key; no slot is used, nothing is stored.
 * \param p Parsed makeCredential parameters.
 * \param response Output response buffer.
 * \param response_len In/out response length.
 * \return CTAP2 status code.
 */
static uint8_t handle_browser_probe(const MakeCredentialParams *p,
                                    uint8_t *response, uint16_t *response_len) {
    LOG_I(TAG, "Browser probe request (%s) - waiting for user selection", p->rp_id);

    const uint8_t up_status = wait_for_user_presence(p->rp_id, FIDO2_ACTION_SELECT, NULL);
    if (up_status != CTAP2_OK) {
        response[0] = up_status;
        *response_len = 1;
        return up_status;
    }

    // Generate dummy credential for probe response
    uint8_t dummy_pubkey[64];
    uint8_t dummy_cred_id[FIDO2_CRED_ID_LEN];
    if (!ctap2_random(dummy_cred_id, sizeof(dummy_cred_id))) {
        response[0] = CTAP2_ERR_OTHER;
        *response_len = 1;
        return CTAP2_ERR_OTHER;
    }

    uint8_t attested_cred[256];
    uint16_t attested_len = 0;
    uint8_t auth_data[256];
    uint16_t auth_data_len = 0;

    // Large buffer in PSRAM to save stack space
    EXT_RAM_BSS_ATTR static uint8_t to_sign[512];
    uint8_t signature[FIDO2_SIG_MAX_SIZE];
    size_t sig_len = 0;

    uint8_t ephemeral_key[crypto::P256_SCALAR_LEN];
    if (!ctap2_generate_ephemeral_keypair(ephemeral_key, dummy_pubkey)) {
        response[0] = CTAP2_ERR_OTHER;
        *response_len = 1;
        return CTAP2_ERR_OTHER;
    }

    if (!ctap2_build_attested_cred(dummy_cred_id, FIDO2_CRED_ID_LEN, dummy_pubkey,
                                   CDC_CURVE_P256, attested_cred, sizeof(attested_cred),
                                   &attested_len)) {
        mbedtls_platform_zeroize(ephemeral_key, sizeof(ephemeral_key));
        response[0] = CTAP2_ERR_OTHER;
        *response_len = 1;
        return CTAP2_ERR_OTHER;
    }

    if (!ctap2_build_auth_data_for_cred(p->rp_id_hash, attested_cred, attested_len,
                                        ExtensionOutputs{}, p->uv_verified, auth_data, &auth_data_len)) {
        mbedtls_platform_zeroize(ephemeral_key, sizeof(ephemeral_key));
        response[0] = CTAP2_ERR_OTHER;
        *response_len = 1;
        return CTAP2_ERR_OTHER;
    }

    if (auth_data_len + 32 > sizeof(to_sign)) {
        mbedtls_platform_zeroize(ephemeral_key, sizeof(ephemeral_key));
        response[0] = CTAP2_ERR_OTHER;
        *response_len = 1;
        return CTAP2_ERR_OTHER;
    }

    memcpy(to_sign, auth_data, auth_data_len);
    memcpy(to_sign + auth_data_len, p->client_data_hash, 32);
    uint16_t to_sign_len = auth_data_len + 32;

    if (!ctap2_sign_with_scalar(ephemeral_key, to_sign, to_sign_len, signature, &sig_len)) {
        mbedtls_platform_zeroize(ephemeral_key, sizeof(ephemeral_key));
        response[0] = CTAP2_ERR_OTHER;
        *response_len = 1;
        return CTAP2_ERR_OTHER;
    }
    mbedtls_platform_zeroize(ephemeral_key, sizeof(ephemeral_key));

    LOG_I(TAG, "User selected this authenticator");
    uint8_t status = ctap2_build_make_credential_response_packed(
        auth_data, auth_data_len, signature, (uint8_t)sig_len,
        NULL, 0, false, nullptr, response, response_len);
    LOG_I(TAG, "Probe makeCredential status=0x%02X resp_len=%u", status, *response_len);
    return status;
}

/**
 * \brief Detects known browser probe RP IDs.
 * \param rp_id RP ID string to test.
 * \return `true` if this RP ID is treated as a probe, otherwise `false`.
 */
static bool is_browser_probe(const char *rp_id) {
    return strcmp(rp_id, "make.me.blink") == 0 || strcmp(rp_id, ".dummy") == 0;
}

/**
 * \brief Shortens an rpId for storage as CTAP 2.1 6.8.7 describes: an rpId that
 *        does not fit keeps its scheme prefix up to the first ':' (if any),
 *        then U+2026, then as much of its end as fits.
 * \param rp_id Full rpId.
 * \param out Stored form, FIDO2_RP_ID_MAX_LEN bytes.
 */
static void stored_rp_id(const char *rp_id, char out[FIDO2_RP_ID_MAX_LEN]) {
    static constexpr char kEllipsis[] = "\xE2\x80\xA6";
    static constexpr size_t kEllipsisLen = sizeof(kEllipsis) - 1;
    static constexpr size_t kMax = FIDO2_RP_ID_MAX_LEN - 1;
    const size_t len = strlen(rp_id);
    if (len <= kMax) {
        memcpy(out, rp_id, len + 1);
        return;
    }
    const char *colon = strchr(rp_id, ':');
    size_t prefix = colon ? static_cast<size_t>(colon - rp_id) + 1 : 0;
    if (prefix + kEllipsisLen >= kMax) prefix = 0;
    size_t tail = len - (kMax - prefix - kEllipsisLen);
    while (tail < len && (static_cast<uint8_t>(rp_id[tail]) & 0xC0) == 0x80) tail++;  // UTF-8 character start
    memcpy(out, rp_id, prefix);
    memcpy(out + prefix, kEllipsis, kEllipsisLen);
    memcpy(out + prefix + kEllipsisLen, rp_id + tail, len - tail + 1);
}

/**
 * \brief Deletes a just-created credential and reports `CTAP2_ERR_OTHER`.
 * \param slot Credential slot to roll back.
 * \param response Output response buffer.
 * \param response_len In/out response length.
 * \return `CTAP2_ERR_OTHER`.
 */
static uint8_t mc_rollback_credential(uint8_t slot, uint8_t *response,
                                      uint16_t *response_len) {
    fido2_storage_delete_credential(slot);
    response[0] = CTAP2_ERR_OTHER;
    *response_len = 1;
    return CTAP2_ERR_OTHER;
}

/**
 * \brief Creates credential, signs attestation statement, and builds response.
 * \param p Parsed makeCredential parameters.
 * \param curve Selected key curve.
 * \param replaced Slot of the credential the new one replaces, or -1; it is
 *        deleted only once the new credential and its response are complete.
 * \param hmac Decrypted hmac-secret-mc salts, inactive without the extension.
 * \param response Output response buffer.
 * \param response_len In/out response length.
 * \return CTAP2 status code.
 */
static uint8_t create_credential_and_respond(const MakeCredentialParams *p,
                                             uint8_t curve, int8_t replaced,
                                             const HmacSecretState &hmac,
                                             uint8_t *response, uint16_t *response_len) {
    // Send KEEPALIVE before long operation (key generation takes ~200-500ms)
    ctap2_send_keepalive(CTAP_STATUS_PROCESSING);

    // Create credential
    uint8_t slot;
    uint8_t cred_id[FIDO2_CRED_ID_LEN];
    uint8_t pubkey[64];  // P-256: X||Y, Ed25519: 32 bytes (only first half used)

    char rp_id[FIDO2_RP_ID_MAX_LEN];
    stored_rp_id(p->rp_id, rp_id);
    if (!fido2_storage_create_credential(
            rp_id, p->rp_id_hash, p->user.id, p->user.id_len, p->user.name, p->user.display_name,
            p->rk, p->cred_protect, curve, &slot, cred_id, pubkey)) {
        // CTAP 2.1 6.1.2 step 17.4: KEY_STORE_FULL only for lack of storage.
        const uint8_t status = fido2_storage_free_count() == 0 ? CTAP2_ERR_KEY_STORE_FULL : CTAP2_ERR_OTHER;
        response[0] = status;
        *response_len = 1;
        return status;
    }

    // hmac-secret-mc outputs with the CredRandom the UV flag of the response selects (CTAP 2.2 12.8).
    uint8_t hmac_mc[kHmacSecretEncMax];
    size_t hmac_mc_len = 0;
    if (hmac.active && !hmac_secret_output(hmac, slot, p->uv_verified, hmac_mc, &hmac_mc_len)) {
        return mc_rollback_credential(slot, response, response_len);
    }
    ExtensionOutputs ext = {};
    ext.cred_protect = p->cred_protect;
    ext.hmac_secret_created = p->hmac_secret;
    ext.hmac_secret_mc = hmac.active ? hmac_mc : nullptr;
    ext.hmac_secret_mc_len = hmac_mc_len;
    // minPinLength (CTAP 2.1 12.4): only an RP on the setMinPINLength list learns the value.
    if (p->min_pin_length && fido2_storage_min_pin_rp_listed(p->rp_id_hash)) {
        ext.min_pin_length = pin_storage_get_min_pin_floor();
    }

    uint8_t attested_cred[256];
    uint16_t attested_len = 0;
    uint8_t auth_data[AUTH_DATA_FIXED_LEN + sizeof(attested_cred) + kExtensionOutputsMax];
    uint16_t auth_data_len = 0;

    if (!ctap2_build_attested_cred(cred_id, FIDO2_CRED_ID_LEN, pubkey, curve,
                                   attested_cred, sizeof(attested_cred),
                                   &attested_len) ||
        !ctap2_build_auth_data_for_cred(p->rp_id_hash, attested_cred, attested_len,
                                        ext, p->uv_verified, auth_data, &auth_data_len)) {
        return mc_rollback_credential(slot, response, response_len);
    }

    // Large buffer in PSRAM to save stack space
    EXT_RAM_BSS_ATTR static uint8_t mc_to_sign[512];
    if (auth_data_len + 32 > sizeof(mc_to_sign)) {
        return mc_rollback_credential(slot, response, response_len);
    }
    memcpy(mc_to_sign, auth_data, auth_data_len);
    memcpy(mc_to_sign + auth_data_len, p->client_data_hash, 32);
    uint16_t to_sign_len = auth_data_len + 32;

    // Sign with attestation key for basic attestation
    uint8_t signature[128];
    uint8_t sig_len = 0;
    EXT_RAM_BSS_ATTR static uint8_t att_cert[U2F_MAX_ATT_CERT_SIZE];
    uint16_t att_cert_len = 0;

    // Use packed attestation with FIDO2-compliant certificate
    if (!u2f_get_attestation_cert(att_cert, sizeof(att_cert), &att_cert_len)) {
        LOG_E(TAG, "Attestation certificate not initialized");
        return mc_rollback_credential(slot, response, response_len);
    }

    // Send KEEPALIVE before signing (TROPIC01 ECDSA takes ~100ms)
    ctap2_send_keepalive(CTAP_STATUS_PROCESSING);

    if (!u2f_attestation_sign(mc_to_sign, to_sign_len, signature, &sig_len)) {
        LOG_E(TAG, "Attestation signing failed");
        return mc_rollback_credential(slot, response, response_len);
    }
    LOG_I(TAG, "Using basic attestation (cert=%u, sig=%u)", att_cert_len, sig_len);

    uint8_t large_blob_key[FIDO2_LARGE_BLOB_KEY_LEN];
    if (p->large_blob_key && !fido2_storage_get_large_blob_key(slot, large_blob_key)) {
        return mc_rollback_credential(slot, response, response_len);
    }

    uint8_t status = ctap2_build_make_credential_response_packed(
        auth_data, auth_data_len, signature, sig_len,
        att_cert, att_cert_len, p->enterprise_attested,
        p->large_blob_key ? large_blob_key : nullptr, response, response_len);

    // A factory reset meanwhile covers the new credential as well.
    if (status != CTAP2_OK || state_dropped()) {
        return mc_rollback_credential(slot, response, response_len);
    }
    LOG_I(TAG, "Created credential for %s (slot %d)", p->rp_id, slot);
    if (replaced >= 0 && !fido2_storage_delete_credential(static_cast<uint8_t>(replaced))) {
        LOG_E(TAG, "Replaced credential in slot %d not deleted", replaced);
    }

#if CTAP2_DEBUG
    LOG_I(TAG, "makeCredential status=0x%02X resp_len=%u", status, *response_len);
    for (uint16_t offset = 0; offset < *response_len; offset += 16) {
        char hex[50] = {0};
        int dump_len = ((*response_len - offset) < 16) ? (*response_len - offset) : 16;
        for (int i = 0; i < dump_len; i++) {
            sprintf(hex + (i * 3), "%02X ", response[offset + i]);
        }
        LOG_D(TAG, "%03u: %s", offset, hex);
    }
#endif

    return status;
}

/**
 * \brief makeCredential from the excludeList check (CTAP 2.1 6.1.2 step 12)
 *        on: the part the user sees on the badge.
 * \param p Parsed and verified makeCredential parameters.
 * \param curve Selected key curve.
 * \param response Output response buffer.
 * \param response_len In/out response length.
 * \return CTAP2 status code.
 */
static uint8_t mc_register(const MakeCredentialParams *p, uint8_t curve,
                           uint8_t *response, uint16_t *response_len) {
    // Step 12: a stored credential of this RP in the excludeList ends the
    // request with CREDENTIAL_EXCLUDED after a touch, unless credProtect hides it.
    for (uint8_t i = 0; i < p->exclude_count; i++) {
        fido2_credential_info_t info;
        if (!fido2_storage_get_credential(p->exclude_slots[i], &info) ||
            memcmp(info.rp_id_hash, p->rp_id_hash, sizeof(p->rp_id_hash)) != 0 ||
            (info.cred_protect >= FIDO2_CRED_PROTECT_UV_REQUIRED && !p->uv_verified)) {
            continue;
        }
        uint8_t status = wait_for_user_presence(p->rp_id, FIDO2_ACTION_SELECT, NULL);
        if (status != CTAP2_ERR_KEEPALIVE_CANCEL) status = CTAP2_ERR_CREDENTIAL_EXCLUDED;
        response[0] = status;
        *response_len = 1;
        return status;
    }

    // A discoverable credential replaces the discoverable one of the same RP and user.
    const int8_t replaced = p->rk ? fido2_storage_find_by_rp_user(p->rp_id_hash, p->user.id, p->user.id_len) : -1;
    const fido2_action_t up_action = (replaced >= 0) ? FIDO2_ACTION_OVERWRITE : FIDO2_ACTION_REGISTER;

    // No touch for a registration that cannot be attested.
    if (!u2f_init_attestation()) {
        LOG_E(TAG, "Attestation certificate not initialized");
        response[0] = CTAP2_ERR_OTHER;
        *response_len = 1;
        return CTAP2_ERR_OTHER;
    }

    const uint8_t up_status = wait_for_user_presence(p->rp_id, up_action, p->user.name,
                                                     CTAP2_ERR_OPERATION_DENIED, p->enterprise_attested);
    if (up_status != CTAP2_OK) {
        response[0] = up_status;
        *response_len = 1;
        return up_status;
    }

    LOG_I(TAG, "User presence OK, creating credential (curve=%d)...", curve);

    // hmac-secret-mc: shared secret, saltAuth and salts after user presence,
    // as for hmac-secret in getAssertion (CTAP 2.1 12.5).
    HmacSecretState hmac = {};
    if (p->has_hmac_secret_mc) {
        const uint8_t status = hmac_secret_begin(p->hmac_secret_mc, &hmac);
        if (status != CTAP2_OK) {
            response[0] = status;
            *response_len = 1;
            return status;
        }
    }

    const uint8_t status = create_credential_and_respond(p, curve, replaced, hmac, response, response_len);
    hmac_secret_wipe(&hmac);
    return status;
}

/**
 * \brief Handles CTAP2 `authenticatorMakeCredential` (`0x01`).
 * \param params CBOR request payload.
 * \param params_len Length of `params`.
 * \param response Output response buffer.
 * \param response_len In/out response length.
 * \return CTAP2 status code.
 */
uint8_t ctap2_make_credential(const uint8_t *params, uint16_t params_len,
                               uint8_t *response, uint16_t *response_len) {
    MakeCredentialParams p;

    // Parse all CBOR parameters
    uint8_t status = parse_make_credential_params(params, params_len, &p);
    if (status != CTAP2_OK) {
        response[0] = status;
        *response_len = 1;
        return status;
    }

    LOG_I(TAG, "makeCredential rp_id=%s rk=%d uv=%d up=%d alg=%d pinProto=%llu pinAuthLen=%zu",
          p.rp_id[0] ? p.rp_id : "(none)", p.rk, p.option_uv, p.option_up, p.alg,
          (unsigned long long)p.pin_uv_auth_protocol, p.pin_uv_auth_param_len);

    // CTAP 2.1 6.1.2 step 1: a zero-length pinUvAuthParam asks for a touch and
    // whether a PIN is set.
    if (p.has_pin_uv_auth_param && p.pin_uv_auth_param_len == 0) {
        status = zero_length_pin_param(p.rp_id);
        response[0] = status;
        *response_len = 1;
        return status;
    }

    // Step 2: pinUvAuthProtocol of a pinUvAuthParam.
    if (p.has_pin_uv_auth_param) {
        status = pin_protocol_status(p.has_pin_uv_auth_protocol, p.pin_uv_auth_protocol);
        if (status != CTAP2_OK) {
            response[0] = status;
            *response_len = 1;
            return status;
        }
    }

    // Step 3: curve from the selected algorithm
    uint8_t curve;
    if (p.alg == COSE_ALG_ES256) {
        curve = CDC_CURVE_P256;
    } else if (p.alg == COSE_ALG_EDDSA) {
        curve = CDC_CURVE_ED25519;
    } else {
        response[0] = CTAP2_ERR_UNSUPPORTED_ALGORITHM;
        *response_len = 1;
        return CTAP2_ERR_UNSUPPORTED_ALGORITHM;
    }

    // Step 5: options. "uv" is ignored next to a pinUvAuthParam; without one
    // it needs built-in user verification, which the badge does not have.
    if ((p.option_uv && !p.has_pin_uv_auth_param) || !p.option_up) {
        response[0] = CTAP2_ERR_INVALID_OPTION;
        *response_len = 1;
        return CTAP2_ERR_INVALID_OPTION;
    }

    // largeBlobKey (CTAP 2.1 12.3): only true, and only for a discoverable credential.
    if (p.has_large_blob_key && (!p.large_blob_key || !p.rk)) {
        response[0] = CTAP2_ERR_INVALID_OPTION;
        *response_len = 1;
        return CTAP2_ERR_INVALID_OPTION;
    }

    // hmac-secret-mc (CTAP 2.2 12.8): only next to "hmac-secret": true, with a complete input.
    if (p.has_hmac_secret_mc) {
        status = p.hmac_secret ? cdc::mod_fido2::hmacSecretCheck(p.hmac_secret_mc) : CTAP2_ERR_MISSING_PARAMETER;
        if (status != CTAP2_OK) {
            response[0] = status;
            *response_len = 1;
            return status;
        }
    }

    // Step 9, enterpriseAttestation (7.1): vendor facilitated only, so 1 and 2
    // ask for the same and only an RP on the list of the badge gets it.
    if (p.has_enterprise) {
        status = !u2f_ep_rp_list_set() || !fido2_storage_get_enterprise_attestation() ? CTAP1_ERR_INVALID_PARAMETER
                 : p.enterprise != 1 && p.enterprise != 2                             ? CTAP2_ERR_INVALID_OPTION
                                                                                      : CTAP2_OK;
        if (status != CTAP2_OK) {
            response[0] = status;
            *response_len = 1;
            return status;
        }
        p.enterprise_attested = u2f_ep_rp_listed(p.rp_id);
    }

    // Browser probes select the badge with a touch; nothing is stored.
    if (is_browser_probe(p.rp_id)) {
        return handle_browser_probe(&p, response, response_len);
    }

    // Steps 6 to 8: without a pinUvAuthParam, alwaysUv refuses every
    // credential and a set PIN refuses discoverable ones (makeCredUvNotRqd).
    if (!p.has_pin_uv_auth_param &&
        (fido2_storage_get_always_uv() || (p.rk && pin_storage_is_set()))) {
        response[0] = CTAP2_ERR_PUAT_REQUIRED;
        *response_len = 1;
        return CTAP2_ERR_PUAT_REQUIRED;
    }

    // Step 11: verify the pinUvAuthParam.
    if (p.has_pin_uv_auth_param) {
        status = verify_pin_uv_auth(&p);
        if (status != CTAP2_OK) {
            response[0] = status;
            *response_len = 1;
            return status;
        }
    }

    status = mc_register(&p, curve, response, response_len);
    fido2_report(FEEDBACK_OP_REGISTER, status == CTAP2_OK, p.rp_id);
    return status;
}

/** \brief Parsed parameters for `authenticatorGetAssertion`. */
struct GetAssertionParams {
    char rp_id[CTAP2_RP_ID_INPUT_MAX];
    uint8_t rp_id_hash[32];
    uint8_t client_data_hash[32];
    bool has_rp;
    bool has_client_data;

    // Allow list
    bool allow_list_present;
    uint8_t allow_list_slots[FIDO2_MAX_CREDENTIALS];
    uint8_t allow_list_count;

    // Options
    bool option_uv;
    bool option_up;

    // Extension largeBlobKey: present, and its value
    bool has_large_blob_key;
    bool large_blob_key;

    // Extension hmac-secret: present, and its input
    bool has_hmac_secret;
    HmacSecretInput hmac_secret;

    // PIN/UV auth
    uint8_t pin_uv_auth_param[64];
    size_t pin_uv_auth_param_len;
    bool has_pin_uv_auth_param;
    uint64_t pin_uv_auth_protocol;
    bool has_pin_uv_auth_protocol;
};

/** \brief Credential-selection result used to build assertion responses. */
struct AssertionCredentials {
    uint8_t slots[FIDO2_MAX_CREDENTIALS];
    uint8_t count;
    bool include_user;
};

#ifdef __DOXYGEN__
} // namespace cdc::mod_fido2
#endif


/**
 * \brief Parses getAssertion `allowList` (map key `0x03`).
 * \param r CBOR reader positioned at the allowList value.
 * \param p Output getAssertion parameter structure.
 * \return CTAP2 status code.
 */
static uint8_t ga_parse_allow_list(cbor_reader_t *r, GetAssertionParams *p) {
    // An empty allowList counts as absent (CTAP 2.1 6.2: a platform omits it).
    cbor_reader_t probe = *r;
    p->allow_list_present = cbor_read_array(&probe) > 0;
    return parse_credential_list(r, p->allow_list_slots, &p->allow_list_count);
}

/**
 * \brief Parses getAssertion options (map key `0x05`).
 * \param r CBOR reader positioned at the options value.
 * \param p Output getAssertion parameter structure.
 * \return CTAP2 status code.
 */
static uint8_t ga_parse_options(cbor_reader_t *r, GetAssertionParams *p) {
    int opt_count = cbor_read_map(r);
    if (opt_count < 0) {
        return CTAP2_ERR_INVALID_CBOR;
    }

    for (int j = 0; j < opt_count; j++) {
        char opt_key[8];
        if (!cbor_read_key(r, opt_key, sizeof(opt_key))) {
            return CTAP2_ERR_INVALID_CBOR;
        }
        if (strcmp(opt_key, "uv") == 0) {
            cbor_read_bool(r, &p->option_uv);
        } else if (strcmp(opt_key, "up") == 0) {
            cbor_read_bool(r, &p->option_up);
        } else {
            cbor_skip_item(r);
        }
    }

    return cbor_reader_error(r) ? CTAP2_ERR_INVALID_CBOR : CTAP2_OK;
}

/**
 * \brief Parses getAssertion extensions (map key `0x04`); largeBlobKey and
 *        hmac-secret are processed, others are skipped.
 * \param r CBOR reader positioned at the extensions value.
 * \param p Output getAssertion parameter structure.
 * \return CTAP2 status code.
 */
static uint8_t ga_parse_extensions(cbor_reader_t *r, GetAssertionParams *p) {
    const int ext_count = cbor_read_map(r);
    if (ext_count < 0) {
        return CTAP2_ERR_INVALID_CBOR;
    }
    for (int j = 0; j < ext_count; j++) {
        char ext_key[16];
        if (!cbor_read_key(r, ext_key, sizeof(ext_key))) {
            return CTAP2_ERR_INVALID_CBOR;
        }
        if (strcmp(ext_key, "largeBlobKey") == 0) {
            if (!cbor_read_bool(r, &p->large_blob_key)) return CTAP2_ERR_INVALID_CBOR;
            p->has_large_blob_key = true;
        } else if (strcmp(ext_key, "hmac-secret") == 0) {
            if (!cdc::mod_fido2::hmacSecretParse(r, &p->hmac_secret)) return CTAP2_ERR_INVALID_CBOR;
            p->has_hmac_secret = true;
        } else if (!cbor_skip_item(r)) {
            return CTAP2_ERR_INVALID_CBOR;
        }
    }
    return cbor_reader_error(r) ? CTAP2_ERR_INVALID_CBOR : CTAP2_OK;
}

/**
 * \brief Parses complete getAssertion request map from CBOR payload.
 * \param params CBOR request payload.
 * \param params_len Length of `params`.
 * \param p Output parameter structure.
 * \return CTAP2 status code.
 */
static uint8_t ga_parse_params(const uint8_t *params, uint16_t params_len,
                               GetAssertionParams *p) {
    memset(p, 0, sizeof(*p));
    p->option_up = true;  // Default: user presence required

    cbor_reader_t r;
    cbor_reader_init(&r, params, params_len);

    int map_count = cbor_read_map(&r);
    if (map_count < 0) {
        return CTAP2_ERR_INVALID_CBOR;
    }

    for (int i = 0; i < map_count; i++) {
        uint64_t key;
        if (!cbor_read_uint(&r, &key)) {
            return CTAP2_ERR_INVALID_CBOR;
        }

        uint8_t status = CTAP2_OK;

        switch (key) {
            case CTAP2_GA_RP_ID:
                {
                    size_t len;
                    if (!cbor_read_text(&r, p->rp_id, sizeof(p->rp_id), &len)) {
                        return CTAP2_ERR_INVALID_CBOR;
                    }
                    if (!sha256_str(p->rp_id, p->rp_id_hash)) return CTAP2_ERR_OTHER;
                    p->has_rp = true;
                }
                break;

            case CTAP2_GA_CLIENT_DATA_HASH:
                {
                    size_t len;
                    if (!cbor_read_bytes(&r, p->client_data_hash, 32, &len) || len != 32) {
                        return CTAP2_ERR_INVALID_CBOR;
                    }
                    p->has_client_data = true;
                }
                break;

            case CTAP2_GA_ALLOW_LIST:
                status = ga_parse_allow_list(&r, p);
                if (status != CTAP2_OK) return status;
                break;

            case CTAP2_GA_EXTENSIONS:
                status = ga_parse_extensions(&r, p);
                if (status != CTAP2_OK) return status;
                break;

            case CTAP2_GA_OPTIONS:
                status = ga_parse_options(&r, p);
                if (status != CTAP2_OK) return status;
                break;

            case CTAP2_GA_PIN_UV_AUTH_PARAM:
                if (!cbor_read_bytes(&r, p->pin_uv_auth_param, sizeof(p->pin_uv_auth_param),
                                     &p->pin_uv_auth_param_len)) {
                    return CTAP2_ERR_INVALID_CBOR;
                }
                p->has_pin_uv_auth_param = true;
                break;

            case CTAP2_GA_PIN_UV_AUTH_PROTOCOL:
                if (!cbor_read_uint(&r, &p->pin_uv_auth_protocol)) {
                    return CTAP2_ERR_INVALID_CBOR;
                }
                p->has_pin_uv_auth_protocol = true;
                break;

            default:
                cbor_skip_item(&r);
                break;
        }
    }

    return cbor_reader_error(&r) ? CTAP2_ERR_INVALID_CBOR : CTAP2_OK;
}

/**
 * \brief Verifies getAssertion `pinUvAuthParam` via HMAC.
 * \param p Parsed getAssertion parameters.
 * \param uv_verified Output flag set to UV verification result.
 * \return CTAP2 status code.
 */
static uint8_t ga_verify_pin_auth(const GetAssertionParams *p, bool *uv_verified) {
    *uv_verified = false;

    if (!p->has_pin_uv_auth_param) {
        return CTAP2_OK;  // No PIN auth provided, continue without UV
    }
    if (!token_rp_allows(p->rp_id_hash)) {
        LOG_W(TAG, "getAssertion: pinUvAuthToken bound to another rpId");
        return CTAP2_ERR_PIN_AUTH_INVALID;
    }
    const uint8_t status = verify_token_param(p->client_data_hash, sizeof(p->client_data_hash), true,
                                              p->pin_uv_auth_protocol, p->pin_uv_auth_param,
                                              p->pin_uv_auth_param_len, PIN_PERM_GET_ASSERTION);
    if (status != CTAP2_OK) {
        LOG_W(TAG, "getAssertion: pinUvAuthParam not accepted: 0x%02X", status);
        return status;
    }

    LOG_I(TAG, "pinUvAuthParam verified - UV=1");
    *uv_verified = true;
    token_note_rp_use(p->rp_id_hash);
    return CTAP2_OK;
}

/**
 * \brief Applies the credProtect policy of one credential to this request.
 * \param slot Credential slot.
 * \param uv_verified `true` when the request carried a verified pinUvAuthParam.
 * \param allow_list `true` when the request named the credential in allowList.
 * \return `true` if the credential may be used for this request.
 */
static bool ga_cred_protect_allows(uint8_t slot, bool uv_verified, bool allow_list) {
    fido2_credential_info_t info;
    if (!fido2_storage_get_credential(slot, &info)) return false;
    if (info.cred_protect >= 3 && !uv_verified) return false;               // userVerificationRequired
    if (info.cred_protect == 2 && !uv_verified && !allow_list) return false; // ...OptionalWithCredentialIDList
    return true;
}

/**
 * \brief Finds the credentials of the request RP, from allowList or the discoverable ones.
 *
 * While the badge is locked, a silent request (up=false) without allowList
 * and without a verified pinUvAuthParam finds none.
 * \param p Parsed getAssertion parameters.
 * \param creds Output credential selection result.
 * \param uv_verified `true` when the request carried a verified pinUvAuthParam.
 */
static void ga_find_credentials(const GetAssertionParams *p, AssertionCredentials *creds,
                                bool uv_verified) {
    memset(creds, 0, sizeof(*creds));

    if (p->allow_list_present) {
        // Filter allowList by RP ID hash; no match ends with NO_CREDENTIALS
        uint8_t filtered = 0;
        for (uint8_t i = 0; i < p->allow_list_count; i++) {
            fido2_credential_info_t info;
            if (fido2_storage_get_credential(p->allow_list_slots[i], &info) &&
                memcmp(info.rp_id_hash, p->rp_id_hash, 32) == 0) {
                creds->slots[filtered++] = p->allow_list_slots[i];
            }
        }
        creds->count = filtered;
        creds->include_user = false;

        LOG_I(TAG, "getAssertion using allowList, matches=%u", creds->count);
    } else if (p->option_up || uv_verified || !usb_applets_locked()) {
        // No allowList - only discoverable (resident) credentials of this RP
        creds->count = fido2_storage_find_by_rp_resident(p->rp_id_hash, creds->slots,
                                                          FIDO2_MAX_CREDENTIALS);
        creds->include_user = true;

        LOG_I(TAG, "getAssertion using resident RP creds, matches=%u", creds->count);
    }

    const bool allow_list = p->allow_list_present;
    uint8_t kept = 0;
    for (uint8_t i = 0; i < creds->count; i++) {
        if (ga_cred_protect_allows(creds->slots[i], uv_verified, allow_list)) {
            creds->slots[kept++] = creds->slots[i];
        }
    }
    if (kept != creds->count) {
        LOG_I(TAG, "credProtect hid %u credential(s)", creds->count - kept);
    }
    creds->count = kept;
}

/**
 * \brief Signature counter of an assertion.
 *
 * An assertion with user presence increments and persists the counter first;
 * a silent one (up=false) reports the stored value and writes nothing.
 *
 * \param slot Credential slot.
 * \param user_present Whether user presence was tested.
 * \param stored Current counter of the credential.
 * \return Counter for authData; `0` with user presence when it could not be persisted.
 */
static uint32_t assertion_sign_count(uint8_t slot, bool user_present, uint32_t stored) {
    return user_present ? fido2_storage_increment_sign_count(slot) : stored;
}

/**
 * \brief Signs assertion message (`authData || clientDataHash`) for one credential slot.
 * \param slot Credential slot index.
 * \param auth_data Authenticator data bytes.
 * \param auth_data_len Length of `auth_data`.
 * \param client_data_hash ClientDataHash bytes.
 * \param signature Destination signature buffer.
 * \param sig_len Output signature length.
 * \return CTAP2 status code.
 */
static uint8_t ga_sign_assertion(uint8_t slot, const uint8_t *auth_data,
                                 uint16_t auth_data_len, const uint8_t *client_data_hash,
                                 uint8_t *signature, uint8_t *sig_len) {
    // Prepare data to sign: authData || clientDataHash
    uint8_t to_sign[AUTH_DATA_FIXED_LEN + kExtensionOutputsMax + 32];
    if (auth_data_len > sizeof(to_sign) - 32) {
        LOG_E(TAG, "auth_data too large: %u", auth_data_len);
        return CTAP2_ERR_OTHER;
    }

    memcpy(to_sign, auth_data, auth_data_len);
    memcpy(to_sign + auth_data_len, client_data_hash, 32);
    uint16_t to_sign_len = auth_data_len + 32;

    if (!fido2_storage_sign(slot, to_sign, to_sign_len, signature, sig_len)) {
        return CTAP2_ERR_OTHER;
    }

    return CTAP2_OK;
}

/**
 * \brief Encodes the PublicKeyCredentialUserEntity of a credential.
 * \param with_names Whether name and displayName, when stored, are included.
 */
static void encode_user(cbor_writer_t *w, const fido2_credential_info_t *cred, bool with_names) {
    const bool name = with_names && cred->user_name[0] != '\0';
    const bool display_name = with_names && cred->display_name[0] != '\0';
    cbor_encode_map(w, 1 + name + display_name);
    cbor_encode_text(w, "id");
    cbor_encode_bytes(w, cred->user_id, cred->user_id_len);
    if (name) {
        cbor_encode_text(w, "name");
        cbor_encode_text(w, cred->user_name);
    }
    if (display_name) {
        cbor_encode_text(w, "displayName");
        cbor_encode_text(w, cred->display_name);
    }
}

/**
 * \brief Builds CBOR response payload for getAssertion/getNextAssertion.
 * \param cred_id Credential ID bytes.
 * \param auth_data Authenticator data bytes.
 * \param auth_data_len Length of `auth_data`.
 * \param signature Assertion signature bytes.
 * \param sig_len Length of `signature`.
 * \param cred Credential metadata record.
 * \param include_user Whether to include user entity map.
 * \param include_user_name Whether the user entity carries the names; only
 *        after user verification (CTAP 2.1 6.2.2 step 12.3).
 * \param total_creds numberOfCredentials, omitted unless above 1.
 * \param large_blob_key largeBlobKey (0x07) of the credential, or `nullptr` to omit it.
 * \param response Output response buffer.
 * \param response_len In/out response length.
 * \return CTAP2 status code.
 */
static uint8_t ga_build_response(const uint8_t *cred_id, const uint8_t *auth_data,
                                 uint16_t auth_data_len, const uint8_t *signature,
                                 uint8_t sig_len, const fido2_credential_info_t *cred,
                                 bool include_user, bool include_user_name, uint8_t total_creds,
                                 const uint8_t *large_blob_key,
                                 uint8_t *response, uint16_t *response_len) {
    cbor_writer_t w;
    cbor_writer_init(&w, response + 1, *response_len - 1);

    int resp_fields = 3;  // credential, authData, signature
    if (include_user) resp_fields++;
    if (total_creds > 1) resp_fields++;
    if (large_blob_key) resp_fields++;

    cbor_encode_map(&w, resp_fields);

    // credential descriptor
    cbor_encode_uint(&w, CTAP2_GA_RESP_CREDENTIAL);
    cbor_encode_map(&w, 2);
    // Canonical order: "id" (len 2) before "type" (len 4)
    cbor_encode_text(&w, "id");
    cbor_encode_bytes(&w, cred_id, FIDO2_CRED_ID_LEN);
    cbor_encode_text(&w, "type");
    cbor_encode_text(&w, "public-key");

    // authData
    cbor_encode_uint(&w, CTAP2_GA_RESP_AUTH_DATA);
    cbor_encode_bytes(&w, auth_data, auth_data_len);

    // signature
    cbor_encode_uint(&w, CTAP2_GA_RESP_SIGNATURE);
    cbor_encode_bytes(&w, signature, sig_len);

    // user (only for discoverable credentials)
    if (include_user) {
        cbor_encode_uint(&w, CTAP2_GA_RESP_USER);
        encode_user(&w, cred, include_user_name);
    }

    // numberOfCredentials (if multiple)
    if (total_creds > 1) {
        cbor_encode_uint(&w, CTAP2_GA_RESP_NUMBER_OF_CREDS);
        cbor_encode_uint(&w, total_creds);
    }

    if (large_blob_key) {
        cbor_encode_uint(&w, CTAP2_GA_RESP_LARGE_BLOB_KEY);
        cbor_encode_bytes(&w, large_blob_key, FIDO2_LARGE_BLOB_KEY_LEN);
    }

    if (cbor_writer_error(&w)) {
        return CTAP2_ERR_OTHER;
    }

    response[0] = CTAP2_OK;
    *response_len = 1 + cbor_writer_length(&w);
    return CTAP2_OK;
}

/**
 * \brief Signs and answers for one credential of the remembered getAssertion.
 *
 * Uses the flags, clientDataHash and user rules of the getAssertion, for the
 * first credential and every getNextAssertion alike.
 *
 * \param slot Credential slot.
 * \param total_creds numberOfCredentials for the response, 0 to omit it.
 * \param response Output response buffer.
 * \param response_len In/out response length.
 * \return CTAP2 status code.
 */
static uint8_t ga_respond(uint8_t slot, uint8_t total_creds,
                          uint8_t *response, uint16_t *response_len) {
    const bool user_present = (g_ctap2.assertion_flags & 0x01) != 0;
    const bool uv = (g_ctap2.assertion_flags & 0x04) != 0;

    // Counter write and signature take the secure element a while.
    ctap2_send_keepalive(CTAP_STATUS_PROCESSING);

    fido2_credential_info_t cred;
    if (!fido2_storage_get_credential(slot, &cred)) {
        return CTAP2_ERR_OTHER;
    }

    const uint32_t sign_count = assertion_sign_count(slot, user_present, cred.sign_count);
    if (sign_count == 0 && user_present) {
        return CTAP2_ERR_OTHER;
    }

    // hmac-secret outputs with the CredRandom the UV flag selects (CTAP 2.1 12.5).
    uint8_t hmac_out[kHmacSecretEncMax];
    size_t hmac_out_len = 0;
    if (g_hmac_secret.active && !hmac_secret_output(g_hmac_secret, slot, uv, hmac_out, &hmac_out_len)) {
        return CTAP2_ERR_OTHER;
    }
    ExtensionOutputs ext = {};
    ext.hmac_secret = g_hmac_secret.active ? hmac_out : nullptr;
    ext.hmac_secret_len = hmac_out_len;
    uint8_t ext_data[kExtensionOutputsMax];
    const size_t ext_len = cdc::mod_fido2::encodeExtensionOutputs(ext, ext_data, sizeof(ext_data));
    if (g_hmac_secret.active && ext_len == 0) {
        return CTAP2_ERR_OTHER;
    }

    uint8_t auth_data[AUTH_DATA_FIXED_LEN + kExtensionOutputsMax];
    uint16_t auth_data_len;
    uint8_t status = build_authenticator_data(g_ctap2.assertion_rp_id_hash, g_ctap2.assertion_flags,
                                              sign_count, NULL, 0, ext_len > 0 ? ext_data : NULL,
                                              static_cast<uint16_t>(ext_len), auth_data, &auth_data_len);
    if (status != CTAP2_OK) {
        return status;
    }

    uint8_t signature[128];
    uint8_t sig_len;
    status = ga_sign_assertion(slot, auth_data, auth_data_len, g_ctap2.assertion_client_data_hash,
                               signature, &sig_len);
    if (status != CTAP2_OK) {
        return status;
    }

    uint8_t cred_id[FIDO2_CRED_ID_LEN];
    if (!fido2_storage_get_cred_id(slot, cred_id)) {
        LOG_E(TAG, "Failed to get credential ID for slot %d", slot);
        return CTAP2_ERR_OTHER;
    }

    uint8_t large_blob_key[FIDO2_LARGE_BLOB_KEY_LEN];
    // The key is returned only with user presence or user verification.
    const bool with_key = g_ctap2.assertion_large_blob_key && (g_ctap2.assertion_flags & (0x01 | 0x04)) != 0 &&  // UP or UV
                          fido2_storage_get_large_blob_key(slot, large_blob_key);

    return ga_build_response(cred_id, auth_data, auth_data_len, signature, sig_len, &cred,
                             g_ctap2.assertion_include_user, uv, total_creds,
                             with_key ? large_blob_key : nullptr, response, response_len);
}

/**
 * \brief getAssertion from the user presence check on: the part the user
 *        sees on the badge.
 * \param p Parsed and verified getAssertion parameters.
 * \param creds Matching credentials, at least one.
 * \param uv_verified The request carried a verified pinUvAuthParam.
 * \param response Output response buffer.
 * \param response_len In/out response length.
 * \return CTAP2 status code.
 */
static uint8_t ga_assert(const GetAssertionParams *p, const AssertionCredentials *creds, bool uv_verified,
                         uint8_t *response, uint16_t *response_len) {
    // Step 5: Request user presence (if required)
    if (p->option_up) {
        const uint8_t up_status = wait_for_user_presence(p->rp_id, FIDO2_ACTION_AUTHENTICATE, NULL);
        if (up_status != CTAP2_OK) {
            response[0] = up_status;
            *response_len = 1;
            return up_status;
        }
    }

    // hmac-secret: shared secret, saltAuth and salts after user presence (CTAP 2.1 12.5).
    if (p->has_hmac_secret) {
        const uint8_t status = hmac_secret_begin(p->hmac_secret, &g_hmac_secret);
        if (status != CTAP2_OK) {
            response[0] = status;
            *response_len = 1;
            return status;
        }
    }

    // Remember the request; getNextAssertion answers for the other credentials.
    memcpy(g_ctap2.assertion_creds, creds->slots, creds->count);
    g_ctap2.assertion_count = creds->count;
    g_ctap2.assertion_index = 0;
    g_ctap2.assertion_include_user = creds->include_user;
    g_ctap2.assertion_large_blob_key = p->large_blob_key;
    memcpy(g_ctap2.assertion_rp_id_hash, p->rp_id_hash, 32);
    memcpy(g_ctap2.assertion_client_data_hash, p->client_data_hash, 32);
    g_ctap2.assertion_flags = static_cast<uint8_t>((p->option_up ? 0x01 : 0x00) | (uv_verified ? 0x04 : 0x00));

    const uint8_t status = ga_respond(g_ctap2.assertion_creds[0], g_ctap2.assertion_count, response, response_len);
    if (status != CTAP2_OK) {
        hmac_secret_wipe(&g_hmac_secret);
        response[0] = status;
        *response_len = 1;
        return status;
    }
    if (g_ctap2.assertion_count > 1) {
        stateful_begin(Continuation::NEXT_ASSERTION, uv_verified);
    } else {
        hmac_secret_wipe(&g_hmac_secret);
    }

    LOG_I(TAG, "Assertion for %s (slot %d)", p->rp_id, g_ctap2.assertion_creds[0]);
    return CTAP2_OK;
}

/**
 * \brief Handles CTAP2 `authenticatorGetAssertion` (`0x02`).
 * \param params CBOR request payload.
 * \param params_len Length of `params`.
 * \param response Output response buffer.
 * \param response_len In/out response length.
 * \return CTAP2 status code.
 */
uint8_t ctap2_get_assertion(const uint8_t *params, uint16_t params_len,
                             uint8_t *response, uint16_t *response_len) {
    // Step 1: Parse CBOR parameters
    GetAssertionParams p;
    uint8_t status = ga_parse_params(params, params_len, &p);
    if (status != CTAP2_OK) {
        response[0] = status;
        *response_len = 1;
        return status;
    }

    LOG_I(TAG, "getAssertion rp_id=%s allowList=%d count=%u uv=%d up=%d",
          p.rp_id[0] ? p.rp_id : "(none)", p.allow_list_present ? 1 : 0,
          p.allow_list_count, p.option_uv, p.option_up);

    // Step 2: Validate required parameters
    if (!p.has_rp || !p.has_client_data) {
        response[0] = CTAP2_ERR_MISSING_PARAMETER;
        *response_len = 1;
        return CTAP2_ERR_MISSING_PARAMETER;
    }

    // CTAP 2.1 6.2.2 step 1: zero-length pinUvAuthParam
    if (p.has_pin_uv_auth_param && p.pin_uv_auth_param_len == 0) {
        status = zero_length_pin_param(p.rp_id);
        response[0] = status;
        *response_len = 1;
        return status;
    }

    // Step 2: pinUvAuthProtocol of a pinUvAuthParam
    if (p.has_pin_uv_auth_param) {
        status = pin_protocol_status(p.has_pin_uv_auth_protocol, p.pin_uv_auth_protocol);
        if (status != CTAP2_OK) {
            response[0] = status;
            *response_len = 1;
            return status;
        }
    }

    // "uv" is ignored next to a pinUvAuthParam; without one it needs built-in
    // user verification, which the badge does not have. largeBlobKey may only be true.
    if ((p.option_uv && !p.has_pin_uv_auth_param) || (p.has_large_blob_key && !p.large_blob_key)) {
        response[0] = CTAP2_ERR_INVALID_OPTION;
        *response_len = 1;
        return CTAP2_ERR_INVALID_OPTION;
    }

    // hmac-secret (CTAP 2.1 12.5): only with user presence, and with a complete input.
    if (p.has_hmac_secret) {
        status = p.option_up ? cdc::mod_fido2::hmacSecretCheck(p.hmac_secret) : CTAP2_ERR_UNSUPPORTED_OPTION;
        if (status != CTAP2_OK) {
            response[0] = status;
            *response_len = 1;
            return status;
        }
    }

    // Step 3: Verify PIN/UV auth if provided
    bool uv_verified = false;
    status = ga_verify_pin_auth(&p, &uv_verified);
    if (status != CTAP2_OK) {
        response[0] = status;
        *response_len = 1;
        return status;
    }

    // alwaysUv (authenticatorConfig, CTAP 2.1 6.2.2 step 5): an assertion with
    // user presence needs user verification; a silent one (up=false) does not.
    if (fido2_storage_get_always_uv() && p.option_up && !uv_verified) {
        response[0] = CTAP2_ERR_PUAT_REQUIRED;
        *response_len = 1;
        return CTAP2_ERR_PUAT_REQUIRED;
    }

    // Step 4: Find matching credentials
    AssertionCredentials creds;
    ga_find_credentials(&p, &creds, uv_verified);

    if (creds.count == 0) {
        response[0] = CTAP2_ERR_NO_CREDENTIALS;
        *response_len = 1;
        return CTAP2_ERR_NO_CREDENTIALS;
    }

    // An assertion with user presence is a sign-in the user confirmed on the badge.
    status = ga_assert(&p, &creds, uv_verified, response, response_len);
    if (p.option_up) fido2_report(FEEDBACK_OP_AUTHENTICATE, status == CTAP2_OK, p.rp_id);
    return status;
}

/**
 * \brief Handles CTAP2 `authenticatorGetNextAssertion` (`0x08`).
 *
 * Answers for the next credential of the getAssertion that directly preceded
 * it on the same channel within 30 s (CTAP 2.1 6.3); the state ends after the
 * last credential and on any error.
 *
 * \param response Output response buffer.
 * \param response_len In/out response length.
 * \return CTAP2 status code.
 */
uint8_t ctap2_get_next_assertion(uint8_t *response, uint16_t *response_len) {
    if (!stateful_continue(Continuation::NEXT_ASSERTION) ||
        g_ctap2.assertion_index + 1 >= g_ctap2.assertion_count) {
        stateful_end();
        response[0] = CTAP2_ERR_NOT_ALLOWED;
        *response_len = 1;
        return CTAP2_ERR_NOT_ALLOWED;
    }

    g_ctap2.assertion_index++;
    const uint8_t status = ga_respond(g_ctap2.assertion_creds[g_ctap2.assertion_index], 0,
                                      response, response_len);
    if (status != CTAP2_OK || g_ctap2.assertion_index + 1 >= g_ctap2.assertion_count) {
        stateful_end();
    }
    if (status != CTAP2_OK) {
        response[0] = status;
        *response_len = 1;
    }
    return status;
}

/** \brief ClientPIN command implementation helpers. */

/** \brief Discards the ClientPIN key agreement key pair. */
static void client_pin_wipe_ecdh(void) {
    g_client_pin.ecdh_valid = false;
    mbedtls_platform_zeroize(g_client_pin.ecdh_scalar, sizeof(g_client_pin.ecdh_scalar));
    mbedtls_platform_zeroize(g_client_pin.ecdh_point, sizeof(g_client_pin.ecdh_point));
}

/**
 * \brief Provides the ClientPIN key agreement key pair.
 *
 * Generates a fresh pair (CTAP 2.1 regenerate()) when none exists or when a
 * badge PIN mismatch happened on any input path since the current pair was
 * generated. A request built for a replaced key then fails the PIN comparison,
 * so a recorded request cannot be replayed after a wrong guess.
 *
 * \return `true` on success, otherwise `false` (no key pair is valid).
 */
static bool client_pin_init_ecdh(void) {
    const uint32_t mismatches = cdc::core::PinManager::instance().badgeMismatchCount();
    if (g_client_pin.ecdh_valid && g_client_pin.ecdh_mismatch_mark == mismatches) return true;

    client_pin_wipe_ecdh();
    if (!crypto::p256Generate(ctap2_random, g_client_pin.ecdh_scalar, g_client_pin.ecdh_point)) {
        LOG_E(TAG_PIN, "ECDH key generation failed");
        return false;
    }

    g_client_pin.ecdh_valid = true;
    g_client_pin.ecdh_mismatch_mark = mismatches;
    LOG_I(TAG_PIN, "ECDH key pair generated");
    return true;
}

/**
 * \brief HKDF-SHA-256 with a salt of 32 zero bytes and one 32-byte output block.
 * \param ikm 32-byte input key material.
 * \param info Context string.
 * \param out Output key.
 * \return `true` on success.
 */
static bool hkdf_sha256_zero_salt(const uint8_t *ikm, const char *info, uint8_t *out) {
    return crypto::hkdfSha256(nullptr, 0, ikm, 32, reinterpret_cast<const uint8_t *>(info), strlen(info),
                              out, PIN_SECRET_KEY_SIZE);
}

/**
 * \brief Computes ClientPIN shared secret from platform ECDH public key.
 *
 * Needs a key pair handed out by getKeyAgreement. A pair made stale by a
 * badge PIN mismatch is replaced first (client_pin_init_ecdh).
 *
 * \param platform_key_x Platform public key X coordinate.
 * \param platform_key_y Platform public key Y coordinate.
 * \param pin_protocol PIN protocol version.
 * \param secret Output HMAC and AES keys of the protocol.
 * \return `true` on success, otherwise `false`.
 */
static bool client_pin_compute_shared_secret(const uint8_t *platform_key_x,
                                              const uint8_t *platform_key_y,
                                              uint8_t pin_protocol,
                                              ClientPinSecret *secret) {
    if (!g_client_pin.ecdh_valid || !client_pin_init_ecdh()) return false;

    uint8_t platform_point[crypto::P256_POINT_LEN];
    platform_point[0] = 0x04;
    memcpy(platform_point + 1, platform_key_x, 32);
    memcpy(platform_point + 33, platform_key_y, 32);

    // Z = (platformPubKey * authenticatorPrivKey).x
    uint8_t ecdh_z[32];
    bool ok = crypto::p256Ecdh(g_client_pin.ecdh_scalar, platform_point, ecdh_z);
    if (!ok) {
        LOG_E(TAG_PIN, "ECDH compute failed");
    } else if (pin_protocol == PIN_PROTOCOL_ONE) {
        // Protocol 1: sharedSecret = SHA256(Z), used for HMAC and AES
        LOG_D(TAG_PIN, "Using Protocol 1: SHA256(Z)");
        ok = sha256(ecdh_z, sizeof(ecdh_z), secret->aes_key);
        memcpy(secret->hmac_key, secret->aes_key, PIN_SECRET_KEY_SIZE);
    } else {
        // Protocol 2: HKDF-SHA256(salt=32 zeros, IKM=Z) with info "CTAP2 HMAC key" and "CTAP2 AES key"
        LOG_D(TAG_PIN, "Using Protocol 2: HKDF(Z)");
        ok = hkdf_sha256_zero_salt(ecdh_z, "CTAP2 HMAC key", secret->hmac_key) &&
             hkdf_sha256_zero_salt(ecdh_z, "CTAP2 AES key", secret->aes_key);
    }
    mbedtls_platform_zeroize(ecdh_z, sizeof(ecdh_z));
    return ok;
}

/**
 * \brief Encrypts Protocol-1 PIN payload (AES-256-CBC with zero IV).
 * \param key 32-byte AES key.
 * \param input Plaintext buffer.
 * \param len Plaintext length in bytes.
 * \param output Destination ciphertext buffer.
 * \return `true` on success, otherwise `false`.
 */
static bool aes_256_cbc_encrypt(const uint8_t *key, const uint8_t *input,
                                 size_t len, uint8_t *output) {
    static constexpr uint8_t zero_iv[PIN_IV_SIZE] = {0};
    return crypto::aesCbcEncrypt(key, PIN_SECRET_KEY_SIZE, zero_iv, input, len, output);
}

/**
 * \brief Encrypts Protocol-2 PIN payload and prefixes random IV (`IV || ciphertext`).
 * \param key 32-byte AES key.
 * \param input Plaintext buffer.
 * \param len Plaintext length in bytes.
 * \param output Destination buffer (`len + 16` bytes required).
 * \return `true` on success, otherwise `false`.
 */
static bool aes_256_cbc_encrypt_p2(const uint8_t *key, const uint8_t *input,
                                    size_t len, uint8_t *output) {
    // Random IV from the TROPIC01 TRNG, in front of the ciphertext
    secure_random_fill(output, PIN_IV_SIZE);
    return crypto::aesCbcEncrypt(key, PIN_SECRET_KEY_SIZE, output, input, len, output + PIN_IV_SIZE);
}

/**
 * \brief Decrypts a ClientPIN ciphertext of a known plaintext length.
 *
 * Protocol 1 uses a zero IV, protocol 2 takes the IV from the first 16 bytes.
 *
 * \param secret Keys from client_pin_compute_shared_secret().
 * \param pin_protocol 1 or 2.
 * \param input Ciphertext as sent by the platform.
 * \param input_len Length of `input`.
 * \param output Plaintext.
 * \param output_len Expected plaintext length (whole AES blocks).
 * \return `false` if `input_len` does not match `output_len` or decryption fails.
 */
static bool client_pin_decrypt(const ClientPinSecret *secret, uint8_t pin_protocol,
                               const uint8_t *input, size_t input_len,
                               uint8_t *output, size_t output_len) {
    static const uint8_t zero_iv[PIN_IV_SIZE] = {0};
    const uint8_t *iv = zero_iv;
    if (pin_protocol == PIN_PROTOCOL_TWO) {
        if (input_len != PIN_IV_SIZE + output_len) return false;
        iv = input;
        input += PIN_IV_SIZE;
    } else if (input_len != output_len) {
        return false;
    }
    return crypto::aesCbcDecrypt(secret->aes_key, sizeof(secret->aes_key), iv, input, output_len, output);
}

/**
 * \brief Badge PIN storage state as a ClientPIN status; an expired lockout is cleared first.
 * \return CTAP2_ERR_PIN_BLOCKED while only a wipe can restore the PIN record,
 *         CTAP2_ERR_PIN_AUTH_BLOCKED while remote PIN input is refused (keypad
 *         lockout timer running, remote attempts used up until the next keypad
 *         unlock) or the PIN storage is otherwise locked, otherwise CTAP2_OK.
 */
static uint8_t client_pin_badge_status(void) {
    auto &pm = cdc::core::PinManager::instance();
    if (!pm.init()) {
        return pm.isWipeRequired() ? CTAP2_ERR_PIN_BLOCKED : CTAP2_ERR_PIN_AUTH_BLOCKED;
    }
    pm.checkAndResetExpiredLockout();
    return pm.isRemoteBlocked() ? CTAP2_ERR_PIN_AUTH_BLOCKED : CTAP2_OK;
}

/**
 * \brief pinRetries: remote badge PIN attempts left; while remote input is refused,
 *        the attempts it allows after the recovery; 0 only when a wipe is required.
 */
static uint8_t client_pin_retries(void) {
    switch (client_pin_badge_status()) {
        case CTAP2_ERR_PIN_BLOCKED:
            return 0;
        case CTAP2_ERR_PIN_AUTH_BLOCKED:
            return cdc::core::PinManager::MAX_RETRIES;
        default:
            return cdc::core::PinManager::instance().getRemoteRetries();
    }
}

/**
 * \brief Status before a counted PIN comparison.
 * \return The client_pin_badge_status() error, CTAP2_ERR_PIN_AUTH_BLOCKED after
 *         PIN_AUTH_BLOCK_MISMATCHES consecutive mismatches until power cycle,
 *         otherwise CTAP2_OK.
 */
static uint8_t client_pin_attempt_status(void) {
    const uint8_t badge = client_pin_badge_status();
    if (badge != CTAP2_OK) return badge;
    if (g_client_pin.pin_mismatches >= PIN_AUTH_BLOCK_MISMATCHES) return CTAP2_ERR_PIN_AUTH_BLOCKED;
    return CTAP2_OK;
}

/**
 * \brief Status after a counted badge PIN comparison (CTAP 2.1 mismatch steps).
 *
 * A wrong PIN moves PinManager::badgeMismatchCount(), so client_pin_init_ecdh()
 * regenerates the key agreement key before its next use.
 *
 * \param matched Result of the counted comparison.
 * \param mismatches_before PinManager::badgeMismatchCount() before the comparison.
 * \return CTAP2_OK on a match; otherwise the client_pin_badge_status() error,
 *         CTAP2_ERR_PIN_AUTH_BLOCKED or CTAP2_ERR_PIN_INVALID after a wrong PIN,
 *         CTAP2_ERR_OTHER when no comparison took place.
 */
static uint8_t client_pin_compare_status(bool matched, uint32_t mismatches_before) {
    if (matched) {
        g_client_pin.pin_mismatches = 0;
        return CTAP2_OK;
    }
    const bool mismatch = cdc::core::PinManager::instance().badgeMismatchCount() != mismatches_before;
    if (mismatch) g_client_pin.pin_mismatches++;
    const uint8_t badge = client_pin_badge_status();
    if (badge != CTAP2_OK) return badge;
    if (!mismatch) return CTAP2_ERR_OTHER;
    if (g_client_pin.pin_mismatches >= PIN_AUTH_BLOCK_MISMATCHES) return CTAP2_ERR_PIN_AUTH_BLOCKED;
    return CTAP2_ERR_PIN_INVALID;
}

/**
 * \brief Decrypts pinHashEnc and compares it through the remote badge PIN counter.
 * \param secret Keys from client_pin_compute_shared_secret().
 * \param pin_protocol 1 or 2.
 * \param pin_hash_enc pinHashEnc as sent by the platform.
 * \param pin_hash_enc_len Length of `pin_hash_enc`.
 * \return CTAP2_ERR_PIN_AUTH_INVALID if it does not decrypt to 16 bytes,
 *         otherwise the status of client_pin_compare_status().
 */
static uint8_t client_pin_check_pin_hash_enc(const ClientPinSecret *secret, uint8_t pin_protocol,
                                             const uint8_t *pin_hash_enc, size_t pin_hash_enc_len) {
    uint8_t pin_hash[PIN_HASH_SIZE];
    if (!client_pin_decrypt(secret, pin_protocol, pin_hash_enc, pin_hash_enc_len, pin_hash, sizeof(pin_hash))) {
        LOG_E(TAG_PIN, "PIN decryption failed");
        return CTAP2_ERR_PIN_AUTH_INVALID;
    }
    const uint32_t mismatches = cdc::core::PinManager::instance().badgeMismatchCount();
    const uint8_t status = client_pin_compare_status(pin_storage_verify_fido2_hash(pin_hash), mismatches);
    mbedtls_platform_zeroize(pin_hash, sizeof(pin_hash));
    if (status != CTAP2_OK) {
        LOG_W(TAG_PIN, "PIN not accepted: 0x%02X, retries left: %u", status, client_pin_retries());
    }
    // Only a refused PIN reports: an accepted one authorizes an operation that
    // reports itself. CTAP2_ERR_OTHER: no comparison took place.
    if (status != CTAP2_OK && status != CTAP2_ERR_OTHER) {
        const bool blocked = status == CTAP2_ERR_PIN_BLOCKED || status == CTAP2_ERR_PIN_AUTH_BLOCKED;
        feedback_report_verify(FEEDBACK_SVC_FIDO2, false, blocked ? 0 : client_pin_retries());
    }
    return status;
}

/** \brief authenticatorClientPIN parameters; each buffer holds one byte more than the longest valid value. */
struct ClientPinRequest {
    uint64_t protocol;
    bool has_protocol;
    uint64_t sub_command;
    bool has_sub_command;
    bool has_key;
    bool key_valid;     // keyAgreement has the form cbor_read_cose_key_agreement() requires
    uint8_t key_x[32];
    uint8_t key_y[32];
    uint8_t auth[32 + 1];
    size_t auth_len;
    uint8_t new_pin_enc[PIN_IV_SIZE + PIN_PADDED_SIZE + 1];
    size_t new_pin_enc_len;
    uint8_t pin_hash_enc[PIN_IV_SIZE + PIN_HASH_SIZE + 1];
    size_t pin_hash_enc_len;
    uint64_t permissions;
    bool has_permissions;
    char rp_id[CTAP2_RP_ID_INPUT_MAX];
    bool has_rp_id;
};

/**
 * \brief Parses an authenticatorClientPIN request map once for every subcommand.
 *
 * Every key of the map must be an unsigned integer (CTAP 2.1 canonical CBOR).
 *
 * \param params CBOR request payload.
 * \param params_len Length of `params`.
 * \param q Output; zero-initialised by the caller.
 * \return `false` on malformed CBOR.
 */
static bool client_pin_parse_request(const uint8_t *params, uint16_t params_len, ClientPinRequest *q) {
    cbor_reader_t r;
    cbor_reader_init(&r, params, params_len);
    const int map_size = cbor_read_map(&r);
    if (map_size < 0) return false;

    for (int i = 0; i < map_size; i++) {
        uint64_t key;
        if (!cbor_read_uint(&r, &key)) return false;
        bool ok;
        switch (key) {
            case CTAP2_PIN_PROTOCOL:
                ok = q->has_protocol = cbor_read_uint(&r, &q->protocol);
                break;
            case CTAP2_PIN_SUBCOMMAND:
                ok = q->has_sub_command = cbor_read_uint(&r, &q->sub_command);
                break;
            case CTAP2_PIN_KEY_AGREEMENT:
                ok = cbor_read_cose_key_agreement(&r, q->key_x, q->key_y, &q->key_valid);
                q->has_key = true;
                break;
            case CTAP2_PIN_AUTH:
                ok = cbor_read_bytes(&r, q->auth, sizeof(q->auth), &q->auth_len);
                break;
            case CTAP2_PIN_NEW_PIN_ENC:
                ok = cbor_read_bytes(&r, q->new_pin_enc, sizeof(q->new_pin_enc), &q->new_pin_enc_len);
                break;
            case CTAP2_PIN_HASH_ENC:
                ok = cbor_read_bytes(&r, q->pin_hash_enc, sizeof(q->pin_hash_enc), &q->pin_hash_enc_len);
                break;
            case CTAP2_PIN_PERMISSIONS:
                ok = q->has_permissions = cbor_read_uint(&r, &q->permissions);
                break;
            case CTAP2_PIN_PERMISSIONS_RPID: {
                size_t len;
                ok = q->has_rp_id = cbor_read_text(&r, q->rp_id, sizeof(q->rp_id), &len);
                break;
            }
            default:
                ok = cbor_skip_item(&r);
                break;
        }
        if (!ok) return false;
    }
    return true;
}

/**
 * \brief Mandatory parameters of a setPIN / changePIN request.
 * \param q Parsed request.
 * \param needs_pin_hash `true` for changePIN (pinHashEnc is mandatory).
 * \return CTAP2_ERR_MISSING_PARAMETER or CTAP2_OK.
 */
static uint8_t client_pin_check_change_request(const ClientPinRequest *q, bool needs_pin_hash) {
    if (!q->has_key || q->auth_len == 0 || q->new_pin_enc_len == 0 ||
        (needs_pin_hash && q->pin_hash_enc_len == 0)) {
        return CTAP2_ERR_MISSING_PARAMETER;
    }
    return CTAP2_OK;
}

/**
 * \brief Derives the shared secret from the platform keyAgreement (decapsulate)
 *        and checks `auth` = authenticate(shared secret, `msg`) (verify).
 * \param key_valid The keyAgreement has the required form.
 * \param key_x Platform public key X coordinate.
 * \param key_y Platform public key Y coordinate.
 * \param protocol pinUvAuthProtocol 1 or 2.
 * \param msg Message the platform authenticated.
 * \param msg_len Length of `msg`.
 * \param auth MAC sent by the platform.
 * \param auth_len Length of `auth`.
 * \param secret Output keys.
 * \return CTAP1_ERR_INVALID_PARAMETER if the key agreement fails,
 *         CTAP2_ERR_PIN_AUTH_INVALID if `auth` does not match, otherwise CTAP2_OK.
 */
static uint8_t shared_secret_authenticate(bool key_valid, const uint8_t *key_x, const uint8_t *key_y,
                                          uint8_t protocol, const uint8_t *msg, size_t msg_len,
                                          const uint8_t *auth, size_t auth_len, ClientPinSecret *secret) {
    if (!key_valid || !client_pin_compute_shared_secret(key_x, key_y, protocol, secret)) {
        return CTAP1_ERR_INVALID_PARAMETER;
    }
    if (!pin_uv_mac_matches(secret->hmac_key, PIN_SECRET_KEY_SIZE, protocol, msg, msg_len, auth, auth_len)) {
        return CTAP2_ERR_PIN_AUTH_INVALID;
    }
    return CTAP2_OK;
}

/**
 * \brief Derives the shared secret and checks pinUvAuthParam over `msg`.
 * \param q Parsed request.
 * \param msg Message the platform authenticated.
 * \param msg_len Length of `msg`.
 * \param secret Output keys.
 * \return The status of shared_secret_authenticate().
 */
static uint8_t client_pin_authenticate(const ClientPinRequest *q, const uint8_t *msg,
                                       size_t msg_len, ClientPinSecret *secret) {
    return shared_secret_authenticate(q->key_valid, q->key_x, q->key_y, static_cast<uint8_t>(q->protocol),
                                      msg, msg_len, q->auth, q->auth_len, secret);
}

/**
 * \brief CTAP 2.1 encrypt(): AES-256-CBC with a zero IV for protocol 1, with a
 *        random IV put in front of the ciphertext for protocol 2.
 * \param aes_key AES key of the shared secret.
 * \param protocol pinUvAuthProtocol 1 or 2.
 * \param input Plaintext, whole AES blocks.
 * \param len Length of `input`.
 * \param output Ciphertext, `len` + PIN_IV_SIZE bytes.
 * \param output_len Output length.
 * \return `true` on success.
 */
static bool pin_uv_encrypt(const uint8_t *aes_key, uint8_t protocol, const uint8_t *input, size_t len,
                           uint8_t *output, size_t *output_len) {
    const bool two = protocol == PIN_PROTOCOL_TWO;
    *output_len = two ? PIN_IV_SIZE + len : len;
    return two ? aes_256_cbc_encrypt_p2(aes_key, input, len, output)
               : aes_256_cbc_encrypt(aes_key, input, len, output);
}

/**
 * \brief hmac-secret processing up to the salts (CTAP 2.1 12.5 getAssertion
 *        steps after user presence; CTAP 2.2 12.8 for hmac-secret-mc): derives
 *        the shared secret, verifies saltAuth over saltEnc and decrypts the salts.
 * \param in Input, checked by hmacSecretCheck().
 * \param state Output; wiped on failure.
 * \return CTAP1_ERR_INVALID_PARAMETER if the key agreement fails or saltEnc does
 *         not decrypt to one or two salts, CTAP2_ERR_PIN_AUTH_INVALID if saltAuth
 *         does not match, otherwise CTAP2_OK.
 */
static uint8_t hmac_secret_begin(const HmacSecretInput &in, HmacSecretState *state) {
    hmac_secret_wipe(state);
    const uint8_t protocol = static_cast<uint8_t>(in.protocol);
    ClientPinSecret secret;
    uint8_t status = shared_secret_authenticate(in.key_valid, in.key_x, in.key_y, protocol,
                                                in.salt_enc, in.salt_enc_len,
                                                in.salt_auth, in.salt_auth_len, &secret);
    if (status != CTAP2_OK) return status;
    const size_t salts_len = cdc::mod_fido2::hmacSecretSaltsLen(in.protocol, in.salt_enc_len);
    if (salts_len == 0 ||
        !client_pin_decrypt(&secret, protocol, in.salt_enc, in.salt_enc_len, state->salts, salts_len)) {
        hmac_secret_wipe(state);
        return CTAP1_ERR_INVALID_PARAMETER;
    }
    state->active = true;
    state->protocol = protocol;
    state->salts_len = salts_len;
    memcpy(state->aes_key, secret.aes_key, sizeof(state->aes_key));
    return CTAP2_OK;
}

/**
 * \brief hmac-secret outputs of one credential: HMAC-SHA-256(CredRandom, salt)
 *        for each salt, encrypted with the shared secret (CTAP 2.1 12.5).
 * \param state Salts and key from hmac_secret_begin().
 * \param slot Credential slot.
 * \param uv UV flag of the response: CredRandomWithUV, else CredRandomWithoutUV.
 * \param out Encrypted outputs.
 * \param out_len Output length.
 * \return `true` on success.
 */
static bool hmac_secret_output(const HmacSecretState &state, uint8_t slot, bool uv,
                               uint8_t out[kHmacSecretEncMax], size_t *out_len) {
    uint8_t cred_random[FIDO2_CRED_RANDOM_LEN];
    uint8_t outputs[kHmacSecretSaltsMax];
    bool ok = fido2_storage_get_cred_random(slot, uv, cred_random);
    for (size_t off = 0; ok && off < state.salts_len; off += kHmacSecretSaltLen) {
        ok = crypto::hmac(crypto::Hash::Sha256, cred_random, sizeof(cred_random), state.salts + off,
                          kHmacSecretSaltLen, outputs + off);
    }
    ok = ok && pin_uv_encrypt(state.aes_key, state.protocol, outputs, state.salts_len, out, out_len);
    mbedtls_platform_zeroize(cred_random, sizeof(cred_random));
    mbedtls_platform_zeroize(outputs, sizeof(outputs));
    return ok;
}

/**
 * \brief Decrypts newPinEnc into the new PIN.
 * \param secret Keys from client_pin_compute_shared_secret().
 * \param q Parsed request.
 * \param pin Output paddedNewPin; on success a NUL-terminated PIN of at most 63 bytes.
 * \return CTAP1_ERR_INVALID_PARAMETER if paddedNewPin is not 64 bytes,
 *         CTAP2_ERR_PIN_POLICY_VIOLATION if the PIN has 64 bytes or a zero byte, otherwise CTAP2_OK.
 */
static uint8_t client_pin_decrypt_new_pin(const ClientPinSecret *secret, const ClientPinRequest *q,
                                          uint8_t pin[PIN_PADDED_SIZE]) {
    if (!client_pin_decrypt(secret, static_cast<uint8_t>(q->protocol), q->new_pin_enc,
                            q->new_pin_enc_len, pin, PIN_PADDED_SIZE)) {
        return CTAP1_ERR_INVALID_PARAMETER;
    }
    const size_t len = strnlen(reinterpret_cast<const char *>(pin), PIN_PADDED_SIZE);
    if (len == PIN_PADDED_SIZE) return CTAP2_ERR_PIN_POLICY_VIOLATION;
    for (size_t i = len; i < PIN_PADDED_SIZE; i++) {
        if (pin[i] != 0) return CTAP2_ERR_PIN_POLICY_VIOLATION;
    }
    return CTAP2_OK;
}

/**
 * \brief Handles ClientPIN subcommand `setPIN` (`0x03`, CTAP 2.1 6.5.5.5).
 *
 * Sets the first badge PIN of a badge that is not provisioned.
 *
 * \param q Parsed request.
 * \return CTAP2 status code.
 */
static uint8_t client_pin_set_pin(const ClientPinRequest *q) {
    uint8_t status = client_pin_check_change_request(q, false);
    if (status != CTAP2_OK) return status;
    if (pin_storage_is_set()) return CTAP2_ERR_PIN_AUTH_INVALID;

    ClientPinSecret secret;
    status = client_pin_authenticate(q, q->new_pin_enc, q->new_pin_enc_len, &secret);
    if (status != CTAP2_OK) return status;

    uint8_t new_pin[PIN_PADDED_SIZE];
    status = client_pin_decrypt_new_pin(&secret, q, new_pin);
    if (status == CTAP2_OK) {
        auto &pm = cdc::core::PinManager::instance();
        const char *pin = reinterpret_cast<const char *>(new_pin);
        if (!pm.setInitialBadgePin(pin)) {
            status = pm.isValidNewBadgePin(pin) ? CTAP2_ERR_OTHER : CTAP2_ERR_PIN_POLICY_VIOLATION;
        }
    }
    mbedtls_platform_zeroize(new_pin, sizeof(new_pin));
    LOG_I(TAG_PIN, "setPIN: status 0x%02X", status);
    return status;
}

/**
 * \brief Handles ClientPIN subcommand `changePIN` (`0x04`, CTAP 2.1 6.5.5.6).
 *
 * Replaces the badge PIN through PinManager::changeBadgePin(), the change path
 * shared with the badge UI, the serial console and PIV. Invalidates the pinUvAuthToken.
 *
 * \param q Parsed request.
 * \return CTAP2 status code.
 */
static uint8_t client_pin_change_pin(const ClientPinRequest *q) {
    uint8_t status = client_pin_check_change_request(q, true);
    if (status != CTAP2_OK) return status;
    if (!pin_storage_is_set()) return CTAP2_ERR_PIN_NOT_SET;
    status = client_pin_attempt_status();
    if (status != CTAP2_OK) return status;

    // pinUvAuthParam covers newPinEnc || pinHashEnc
    uint8_t msg[sizeof(q->new_pin_enc) + sizeof(q->pin_hash_enc)];
    memcpy(msg, q->new_pin_enc, q->new_pin_enc_len);
    memcpy(msg + q->new_pin_enc_len, q->pin_hash_enc, q->pin_hash_enc_len);
    ClientPinSecret secret;
    status = client_pin_authenticate(q, msg, q->new_pin_enc_len + q->pin_hash_enc_len, &secret);
    if (status != CTAP2_OK) return status;

    uint8_t pin_hash[PIN_HASH_SIZE];
    if (!client_pin_decrypt(&secret, static_cast<uint8_t>(q->protocol), q->pin_hash_enc,
                            q->pin_hash_enc_len, pin_hash, sizeof(pin_hash))) {
        return CTAP2_ERR_PIN_AUTH_INVALID;
    }

    uint8_t new_pin[PIN_PADDED_SIZE];
    status = client_pin_decrypt_new_pin(&secret, q, new_pin);
    if (status == CTAP2_OK) {
        auto &pm = cdc::core::PinManager::instance();
        const char *pin = reinterpret_cast<const char *>(new_pin);
        const uint32_t mismatches = pm.badgeMismatchCount();
        const uint32_t matches = pm.badgeMatchCount();
        if (pm.changeBadgePin(pin_hash, pin, cdc::core::PinManager::PinInput::REMOTE)) {
            g_client_pin.pin_mismatches = 0;
            token_invalidate();
        } else {
            status = client_pin_compare_status(false, mismatches);
            uint8_t new_hash[32];
            const bool unchanged = sha256_str(pin, new_hash) && memcmp(new_hash, pin_hash, PIN_HASH_SIZE) == 0;
            mbedtls_platform_zeroize(new_hash, sizeof(new_hash));
            if (status == CTAP2_ERR_OTHER && pm.badgeMatchCount() != matches &&
                (!pm.isValidNewBadgePin(pin) || (unchanged && pm.isBadgePinChangeRequired()))) {
                // The current PIN matched, the new one is refused (6.5.5.6 steps 12 and 13).
                g_client_pin.pin_mismatches = 0;
                status = CTAP2_ERR_PIN_POLICY_VIOLATION;
            }
        }
    }
    mbedtls_platform_zeroize(new_pin, sizeof(new_pin));
    mbedtls_platform_zeroize(pin_hash, sizeof(pin_hash));
    LOG_I(TAG_PIN, "changePIN: status 0x%02X", status);
    return status;
}

/**
 * \brief Handles ClientPIN subcommand `getPINRetries` (`0x01`).
 *
 * Reports pinRetries and powerCycleState; the badge has no built-in user
 * verification, so there are no uvRetries.
 *
 * \param response Output response buffer.
 * \param response_len In/out length of `response`.
 * \return CTAP2 status code.
 */
static uint8_t client_pin_get_retries(uint8_t *response, uint16_t *response_len) {
    cbor_writer_t w;
    cbor_writer_init(&w, response + 1, *response_len - 1);

    cbor_encode_map(&w, 2);

    // pinRetries: remote attempts left on the badge PIN
    cbor_encode_uint(&w, CTAP2_PIN_RESP_PIN_RETRIES);
    cbor_encode_uint(&w, client_pin_retries());

    // powerCycleState
    cbor_encode_uint(&w, CTAP2_PIN_RESP_POWER_CYCLE_STATE);
    cbor_encode_bool(&w, g_client_pin.pin_mismatches >= PIN_AUTH_BLOCK_MISMATCHES);

    response[0] = CTAP2_OK;
    *response_len = 1 + cbor_writer_length(&w);
    return CTAP2_OK;
}

/**
 * \brief Handles ClientPIN subcommand `getKeyAgreement` (`0x02`).
 * \param response Output response buffer.
 * \param response_len In/out length of `response`.
 * \return CTAP2 status code.
 */
static uint8_t client_pin_get_key_agreement(uint8_t *response, uint16_t *response_len) {
    if (!client_pin_init_ecdh()) {
        response[0] = CTAP2_ERR_OTHER;
        *response_len = 1;
        return CTAP2_ERR_OTHER;
    }

    cbor_writer_t w;
    cbor_writer_init(&w, response + 1, *response_len - 1);

    cbor_encode_map(&w, 1);

    // keyAgreement (COSE_Key, RFC 8152)
    cbor_encode_uint(&w, CTAP2_PIN_RESP_KEY_AGREEMENT);
    cbor_encode_map(&w, 5);

    // kty: EC2
    cbor_encode_uint(&w, COSE_KEY_LABEL_KTY);
    cbor_encode_uint(&w, COSE_KEY_TYPE_EC2);

    // alg: ECDH-ES + HKDF-256
    cbor_encode_uint(&w, COSE_KEY_LABEL_ALG);
    cbor_encode_int(&w, COSE_ALG_ECDH_ES_HKDF_256);

    // crv: P-256
    cbor_encode_int(&w, COSE_KEY_LABEL_CRV);
    cbor_encode_uint(&w, COSE_CRV_P256);

    // x coordinate
    cbor_encode_int(&w, COSE_KEY_LABEL_X);
    cbor_encode_bytes(&w, g_client_pin.ecdh_point + 1, 32);

    // y coordinate
    cbor_encode_int(&w, COSE_KEY_LABEL_Y);
    cbor_encode_bytes(&w, g_client_pin.ecdh_point + 33, 32);

    response[0] = CTAP2_OK;
    *response_len = 1 + cbor_writer_length(&w);
    LOG_I(TAG_PIN, "Sent key agreement");
    return CTAP2_OK;
}

/**
 * \brief Handles ClientPIN subcommands `getPinToken` (`0x05`) and
 *        `getPinUvAuthTokenUsingPinWithPermissions` (`0x09`), CTAP 2.1 6.5.5.7.
 *
 * getPinToken grants the default permissions mc and ga without permissions RP
 * ID; the token binds to the RP of its first mc or ga use. 0x09 grants the
 * requested permissions, undefined bits ignored, and binds to `rpId` when given.
 *
 * \param q Parsed request; protocol already checked.
 * \param with_permissions `true` for 0x09.
 * \param response Output response buffer.
 * \param response_len In/out response length.
 * \return CTAP2 status code.
 */
static uint8_t client_pin_get_token(const ClientPinRequest *q, bool with_permissions,
                                    uint8_t *response, uint16_t *response_len) {
    uint8_t status = CTAP2_OK;
    uint8_t permissions = PIN_PERM_MAKE_CREDENTIAL | PIN_PERM_GET_ASSERTION;
    if (!q->has_key || q->pin_hash_enc_len == 0 || (with_permissions && !q->has_permissions)) {
        status = CTAP2_ERR_MISSING_PARAMETER;
    } else if (with_permissions) {
        permissions = static_cast<uint8_t>(q->permissions & PIN_PERM_DEFINED);
        if (permissions == 0) {
            status = CTAP1_ERR_INVALID_PARAMETER;
        } else if (permissions & PIN_PERM_BIO_ENROLLMENT) {
            status = CTAP2_ERR_UNAUTHORIZED_PERMISSION;  // no built-in user verification
        }
    } else if (q->has_permissions || q->has_rp_id) {
        status = CTAP1_ERR_INVALID_PARAMETER;
    }
    if (status == CTAP2_OK) status = client_pin_attempt_status();
    if (status == CTAP2_OK && !pin_storage_fido2_available()) status = CTAP2_ERR_PIN_NOT_SET;

    ClientPinSecret secret;
    const uint8_t protocol = static_cast<uint8_t>(q->protocol);
    if (status == CTAP2_OK &&
        (!q->key_valid || !client_pin_compute_shared_secret(q->key_x, q->key_y, protocol, &secret))) {
        status = CTAP1_ERR_INVALID_PARAMETER;
    }
    if (status == CTAP2_OK) {
        status = client_pin_check_pin_hash_enc(&secret, protocol, q->pin_hash_enc, q->pin_hash_enc_len);
    }
    // forcePINChange: no token until the badge PIN is changed (6.5.5.7.1 for
    // getPinToken answers PIN_INVALID, 6.5.5.7.2 step 4.11 PIN_POLICY_VIOLATION).
    if (status == CTAP2_OK && cdc::core::PinManager::instance().isBadgePinChangeRequired()) {
        status = with_permissions ? CTAP2_ERR_PIN_POLICY_VIOLATION : CTAP2_ERR_PIN_INVALID;
    }
    if (status != CTAP2_OK) {
        response[0] = status;
        *response_len = 1;
        return status;
    }

    token_begin_use();
    g_client_pin.token_permissions = permissions;
    if (with_permissions && q->has_rp_id) {
        if (!sha256_str(q->rp_id, g_client_pin.token_rp_id_hash)) {
            token_invalidate();
            response[0] = CTAP2_ERR_OTHER;
            *response_len = 1;
            return CTAP2_ERR_OTHER;
        }
        g_client_pin.token_rp_id_set = true;
    }

    // Protocol 1: zero IV, ciphertext only; protocol 2: IV || ciphertext.
    uint8_t encrypted_token[PIN_IV_SIZE + PIN_TOKEN_SIZE];
    size_t encrypted_len = 0;
    if (!pin_uv_encrypt(secret.aes_key, protocol, g_client_pin.pin_token, PIN_TOKEN_SIZE,
                        encrypted_token, &encrypted_len)) {
        token_invalidate();
        response[0] = CTAP2_ERR_OTHER;
        *response_len = 1;
        return CTAP2_ERR_OTHER;
    }

    cbor_writer_t w;
    cbor_writer_init(&w, response + 1, *response_len - 1);
    cbor_encode_map(&w, 1);
    cbor_encode_uint(&w, CTAP2_PIN_RESP_PIN_TOKEN);
    cbor_encode_bytes(&w, encrypted_token, encrypted_len);

    response[0] = CTAP2_OK;
    *response_len = 1 + cbor_writer_length(&w);
    LOG_I(TAG_PIN, "PIN verified, token issued with permissions=0x%02X", permissions);
    return CTAP2_OK;
}

/**
 * \brief Handles CTAP2 `authenticatorClientPIN` (`0x06`).
 *
 * pinUvAuthProtocol is read once: every subcommand except getPINRetries needs
 * protocol 1 or 2 (CTAP1_ERR_INVALID_PARAMETER for another value,
 * CTAP2_ERR_MISSING_PARAMETER when absent).
 *
 * \param params CBOR request payload.
 * \param params_len Length of `params`.
 * \param response Output response buffer.
 * \param response_len In/out response length.
 * \return CTAP2 status code.
 */
uint8_t ctap2_client_pin(const uint8_t *params, uint16_t params_len,
                          uint8_t *response, uint16_t *response_len) {
    ClientPinRequest q = {};
    uint8_t status = CTAP2_OK;
    if (!client_pin_parse_request(params, params_len, &q)) {
        status = CTAP2_ERR_INVALID_CBOR;
    } else if (!q.has_sub_command) {
        status = CTAP2_ERR_MISSING_PARAMETER;
    } else if (q.sub_command != PIN_CMD_GET_RETRIES) {
        status = pin_protocol_status(q.has_protocol, q.protocol);
    }
    LOG_I(TAG_PIN, "ClientPIN: protocol=%llu, subCommand=0x%02llx",
          (unsigned long long)q.protocol, (unsigned long long)q.sub_command);
    if (status != CTAP2_OK) {
        response[0] = status;
        *response_len = 1;
        return status;
    }

    switch (q.sub_command) {
        case PIN_CMD_GET_RETRIES:
            return client_pin_get_retries(response, response_len);

        case PIN_CMD_GET_KEY_AGREEMENT:
            return client_pin_get_key_agreement(response, response_len);

        case PIN_CMD_GET_PIN_TOKEN:
            return client_pin_get_token(&q, false, response, response_len);

        case PIN_CMD_GET_PIN_UV_TOKEN:
            return client_pin_get_token(&q, true, response, response_len);

        case PIN_CMD_SET_PIN:
        case PIN_CMD_CHANGE_PIN:
            status = (q.sub_command == PIN_CMD_SET_PIN) ? client_pin_set_pin(&q) : client_pin_change_pin(&q);
            response[0] = status;
            *response_len = 1;
            return status;

        default:
            LOG_W(TAG_PIN, "Unknown subCommand: 0x%02llx", (unsigned long long)q.sub_command);
            response[0] = CTAP2_ERR_INVALID_SUBCOMMAND;
            *response_len = 1;
            return CTAP2_ERR_INVALID_SUBCOMMAND;
    }
}

/**
 * \brief Handles CTAP2 `authenticatorReset` (`0x07`).
 * \param response Output response buffer.
 * \param response_len In/out response length.
 * \return CTAP2 status code.
 */
uint8_t ctap2_reset(uint8_t *response, uint16_t *response_len) {
    // CTAP 2.1 6.6: reset only within 10 s of power-up (boot or cable change).
    if (!fido2_reset_window_open()) {
        response[0] = CTAP2_ERR_NOT_ALLOWED;
        *response_len = 1;
        return CTAP2_ERR_NOT_ALLOWED;
    }
    // Reset requires explicit user presence on a prompt that names the consequence.
    uint8_t status = wait_for_user_presence(NULL, FIDO2_ACTION_RESET, NULL, CTAP2_ERR_USER_ACTION_TIMEOUT);
    if (status == CTAP2_OK) {
        const bool deleted = fido2_factory_reset();
        ctap2_reset_session();
        if (!deleted) status = CTAP2_ERR_OTHER;
    }
    fido2_report(FEEDBACK_OP_RESET, status == CTAP2_OK, nullptr);
    response[0] = status;
    *response_len = 1;
    return status;
}

/** \brief Credential-management helper and command implementation. */
/**
 * \brief Checks whether the slot's secure-element key material is present.
 * \param slot Logical slot index.
 * \return `true` if the public key is readable from the secure element.
 */
static bool cred_mgmt_slot_has_key(uint8_t slot) {
    uint8_t pubkey[64];
    if (!fido2_storage_get_pubkey(slot, pubkey)) {
        LOG_W(TAG, "credMgmt: skipping slot %d (no SE key)", slot);
        return false;
    }
    return true;
}

/**
 * \brief Whether credential management lists a slot: a discoverable credential
 *        whose key the secure element holds.
 * \param slot Logical slot index.
 * \param info Output metadata of the credential.
 */
static bool cred_mgmt_listed(uint8_t slot, fido2_credential_info_t *info) {
    return fido2_storage_is_resident(slot) && fido2_storage_get_credential(slot, info) &&
           cred_mgmt_slot_has_key(slot);
}

/**
 * \brief Counts unique RP IDs among resident credentials.
 * \return Number of unique relying parties.
 */
static uint8_t cred_mgmt_count_unique_rps(void) {
    // One RP ID hash per credential slot, in PSRAM
    EXT_RAM_BSS_ATTR static uint8_t unique_hashes[FIDO2_MAX_CREDENTIALS][32];
    uint8_t count = 0;

    for (uint8_t slot = 0; slot < FIDO2_MAX_CREDENTIALS; slot++) {
        fido2_credential_info_t info;
        if (!cred_mgmt_listed(slot, &info)) continue;

        // Check if this RP hash is already in our list
        bool found = false;
        for (uint8_t j = 0; j < count; j++) {
            if (memcmp(unique_hashes[j], info.rp_id_hash, 32) == 0) {
                found = true;
                break;
            }
        }

        if (!found && count < FIDO2_MAX_CREDENTIALS) {
            memcpy(unique_hashes[count], info.rp_id_hash, 32);
            g_cred_mgmt.rp_slots[count] = slot;  // Store a representative slot
            count++;
        }
    }

    return count;
}

/**
 * \brief Collects resident credentials for the given RP ID hash.
 * \param rp_id_hash 32-byte RP ID hash to match.
 * \return Number of matching credentials.
 */
static uint8_t cred_mgmt_find_creds_for_rp(const uint8_t *rp_id_hash) {
    uint8_t count = 0;

    for (uint8_t slot = 0; slot < FIDO2_MAX_CREDENTIALS && count < FIDO2_MAX_CREDENTIALS; slot++) {
        fido2_credential_info_t info;
        if (!cred_mgmt_listed(slot, &info) || memcmp(info.rp_id_hash, rp_id_hash, 32) != 0) continue;

        g_cred_mgmt.cred_slots[count++] = slot;
    }

    return count;
}

/**
 * \brief Encodes a credential-management RP response entry.
 * \param w CBOR writer for output encoding.
 * \param slot Credential slot used as RP representative.
 * \param include_total Whether to include total RP count.
 * \return `true` if the entry was encoded.
 */
static bool cred_mgmt_encode_rp(cbor_writer_t *w, uint8_t slot, bool include_total) {
    fido2_credential_info_t info;
    if (!fido2_storage_get_credential(slot, &info)) return false;

    // Map with 2 or 3 entries
    cbor_encode_map(w, include_total ? 3 : 2);

    // rp (map with id)
    cbor_encode_uint(w, CTAP2_CM_RESP_RP);
    cbor_encode_map(w, 1);
    cbor_encode_text(w, "id");
    cbor_encode_text(w, info.rp_id);

    // rpIDHash
    cbor_encode_uint(w, CTAP2_CM_RESP_RP_ID_HASH);
    cbor_encode_bytes(w, info.rp_id_hash, 32);

    // totalRPs (only in first response)
    if (include_total) {
        cbor_encode_uint(w, CTAP2_CM_RESP_TOTAL_RPS);
        cbor_encode_uint(w, g_cred_mgmt.rp_count);
    }

    return true;
}

/**
 * \brief Encodes a credential-management credential response entry.
 * \param w CBOR writer for output encoding.
 * \param slot Credential slot to encode.
 * \param include_total Whether to include total credential count.
 * \return `true` if the entry was encoded.
 */
static bool cred_mgmt_encode_credential(cbor_writer_t *w, uint8_t slot, bool include_total) {
    fido2_credential_info_t info;
    if (!fido2_storage_get_credential(slot, &info)) return false;

    uint8_t cred_id[FIDO2_CRED_ID_LEN];
    if (!fido2_storage_get_cred_id(slot, cred_id)) return false;

    uint8_t pubkey[64];
    if (!fido2_storage_get_pubkey(slot, pubkey)) return false;

    uint8_t large_blob_key[FIDO2_LARGE_BLOB_KEY_LEN];
    if (!fido2_storage_get_large_blob_key(slot, large_blob_key)) return false;

    // Map with 5 or 6 entries
    cbor_encode_map(w, include_total ? 6 : 5);

    // user
    cbor_encode_uint(w, CTAP2_CM_RESP_USER);
    encode_user(w, &info, true);

    // credentialID (PublicKeyCredentialDescriptor)
    cbor_encode_uint(w, CTAP2_CM_RESP_CREDENTIAL_ID);
    cbor_encode_map(w, 2);
    // Canonical order: "id" (len 2) before "type" (len 4)
    cbor_encode_text(w, "id");
    cbor_encode_bytes(w, cred_id, FIDO2_CRED_ID_LEN);
    cbor_encode_text(w, "type");
    cbor_encode_text(w, "public-key");

    // publicKey (COSE_Key, RFC 8152)
    cbor_encode_uint(w, CTAP2_CM_RESP_PUBLIC_KEY);
    if (info.curve == CDC_CURVE_ED25519) {
        cbor_encode_cose_key_ed25519(w, pubkey);
    } else {
        cbor_encode_cose_key_p256(w, pubkey, pubkey + 32);
    }

    // totalCredentials (only in first response)
    if (include_total) {
        cbor_encode_uint(w, CTAP2_CM_RESP_TOTAL_CREDENTIALS);
        cbor_encode_uint(w, g_cred_mgmt.cred_count);
    }

    // credProtect
    cbor_encode_uint(w, CTAP2_CM_RESP_CRED_PROTECT);
    cbor_encode_uint(w, info.cred_protect ? info.cred_protect : 1);

    cbor_encode_uint(w, CTAP2_CM_RESP_LARGE_BLOB_KEY);
    cbor_encode_bytes(w, large_blob_key, FIDO2_LARGE_BLOB_KEY_LEN);

    return true;
}

/**
 * \brief Whether a token bound to a permissions RP ID may run a credentialManagement
 *        subcommand (CTAP 2.1 6.8): enumerateCredentialsBegin for that RP,
 *        deleteCredential and updateUserInformation of a credential of that RP,
 *        nothing that lists other RPs.
 * \param subcommand Subcommand of the request.
 * \param rp_id_hash rpIDHash parameter, or `nullptr` when absent.
 * \param cred_id credentialID parameter, or `nullptr` when absent.
 * \param cred_id_len Length of `cred_id`.
 */
static bool cred_mgmt_token_rp_allows(uint8_t subcommand, const uint8_t *rp_id_hash,
                                      const uint8_t *cred_id, uint16_t cred_id_len) {
    if (subcommand == CRED_MGMT_ENUMERATE_CREDS_BEGIN) {
        return rp_id_hash && token_rp_allows(rp_id_hash);
    }
    if (subcommand == CRED_MGMT_DELETE_CREDENTIAL || subcommand == CRED_MGMT_UPDATE_USER_INFORMATION) {
        if (!cred_id) return false;
        const int8_t slot = fido2_storage_find_slot_by_cred_id(cred_id, cred_id_len);
        fido2_credential_info_t info;
        return slot >= 0 && fido2_storage_get_credential(static_cast<uint8_t>(slot), &info) &&
               token_rp_allows(info.rp_id_hash);
    }
    return false;
}

/**
 * \brief Handles CTAP2 `authenticatorCredentialManagement` (`0x0A`).
 * \param params CBOR request payload.
 * \param params_len Length of `params`.
 * \param response Output response buffer.
 * \param response_len In/out response length.
 * \return CTAP2 status code.
 */
uint8_t ctap2_cred_management(const uint8_t *params, uint16_t params_len,
                               uint8_t *response, uint16_t *response_len) {
    // Parse parameters
    if (params_len < 1) {
        response[0] = CTAP2_ERR_INVALID_CBOR;
        *response_len = 1;
        return CTAP2_ERR_INVALID_CBOR;
    }

    cbor_reader_t r;
    cbor_reader_init(&r, params, params_len);

    int map_count = cbor_read_map(&r);
    if (map_count < 1) {
        response[0] = CTAP2_ERR_INVALID_CBOR;
        *response_len = 1;
        return CTAP2_ERR_INVALID_CBOR;
    }

    uint8_t subcommand = 0;
    uint8_t rp_id_hash[32] = {0};
    bool has_rp_id_hash = false;
    uint8_t cred_id[FIDO2_CRED_ID_LEN] = {0};
    uint16_t cred_id_len = 0;
    bool has_cred_id = false;
    UserEntity user = {};
    bool has_user = false;
    const uint8_t *sub_params = NULL;
    size_t sub_params_len = 0;
    uint64_t pin_proto = 0;
    bool has_pin_proto = false;
    uint8_t pin_auth[64] = {0};
    size_t pin_auth_len = 0;

    // Parse map entries
    for (int i = 0; i < map_count; i++) {
        uint64_t key;
        if (!cbor_read_uint(&r, &key)) break;

        switch (key) {
            case CTAP2_CM_SUBCOMMAND:
                {
                    uint64_t cmd;
                    if (cbor_read_uint(&r, &cmd)) {
                        subcommand = (uint8_t)cmd;
                    }
                }
                break;

            case CTAP2_CM_SUBCOMMAND_PARAMS:
                {
                    // Raw CBOR span of subCommandParams is part of the pinUvAuth message.
                    cbor_reader_t probe = r;
                    cbor_skip_item(&probe);
                    sub_params = params + r.offset;
                    sub_params_len = probe.offset - r.offset;

                    int sub_count = cbor_read_map(&r);
                    for (int j = 0; j < sub_count; j++) {
                        uint64_t sub_key;
                        if (!cbor_read_uint(&r, &sub_key)) break;

                        if (sub_key == CTAP2_CM_SUB_RP_ID_HASH) {
                            size_t len = 0;
                            has_rp_id_hash = cbor_read_bytes(&r, rp_id_hash, 32, &len) && len == 32;
                            if (!has_rp_id_hash) {
                                r.error = true;
                                break;
                            }
                        } else if (sub_key == CTAP2_CM_SUB_CREDENTIAL_ID) {
                            // A credential ID of another length names no credential of this badge.
                            size_t len = 0;
                            has_cred_id = true;
                            if (parse_credential_descriptor(&r, cred_id, &len)) cred_id_len = static_cast<uint16_t>(len);
                            if (cbor_reader_error(&r)) break;
                        } else if (sub_key == CTAP2_CM_SUB_USER) {
                            has_user = true;
                            if (!parse_user_map(&r, &user)) {
                                r.error = true;
                                break;
                            }
                        } else if (!cbor_skip_item(&r)) {
                            break;
                        }
                    }
                }
                break;

            case CTAP2_CM_PIN_UV_AUTH_PROTOCOL:
                has_pin_proto = cbor_read_uint(&r, &pin_proto);
                break;

            case CTAP2_CM_PIN_UV_AUTH_PARAM:
                {
                    size_t l = 0;
                    cbor_read_bytes(&r, pin_auth, sizeof(pin_auth), &l);
                    pin_auth_len = l;
                }
                break;

            default:
                cbor_skip_item(&r);
                break;
        }
    }
    if (cbor_reader_error(&r)) {
        response[0] = CTAP2_ERR_INVALID_CBOR;
        *response_len = 1;
        return CTAP2_ERR_INVALID_CBOR;
    }

    LOG_I(TAG, "credMgmt subCmd=0x%02X", subcommand);

    // CTAP2.1 6.8: pinUvAuthParam = authenticate(pinUvAuthToken,
    // subCommand || subCommandParams) with the cm permission. The getNext
    // continuations carry no param: they follow their begin or previous call
    // directly, on the same channel, within 30 s and with the same token.
    const Continuation next = subcommand == CRED_MGMT_ENUMERATE_RPS_GET_NEXT ? Continuation::NEXT_RP
                            : subcommand == CRED_MGMT_ENUMERATE_CREDS_GET_NEXT ? Continuation::NEXT_CREDENTIAL
                            : Continuation::NONE;
    if (next != Continuation::NONE) {
        if (!stateful_continue(next)) {
            response[0] = CTAP2_ERR_NOT_ALLOWED;
            *response_len = 1;
            return CTAP2_ERR_NOT_ALLOWED;
        }
    } else {
        stateful_end();
        uint8_t *msg = g_auth_msg;
        msg[0] = subcommand;
        if (sub_params_len) memcpy(msg + 1, sub_params, sub_params_len);
        uint8_t st = verify_token_param(msg, 1 + sub_params_len, has_pin_proto, pin_proto,
                                        pin_auth, pin_auth_len, PIN_PERM_CRED_MGMT);
        // CTAP 2.1 6.8: a token with a permissions RP ID may only enumerate and
        // delete the credentials of that RP.
        if (st == CTAP2_OK && g_client_pin.token_rp_id_set &&
            !cred_mgmt_token_rp_allows(subcommand, has_rp_id_hash ? rp_id_hash : nullptr,
                                       has_cred_id ? cred_id : nullptr, cred_id_len)) {
            st = CTAP2_ERR_PIN_AUTH_INVALID;
        }
        if (st != CTAP2_OK) {
            response[0] = st;
            *response_len = 1;
            return st;
        }
    }

    cbor_writer_t w;
    cbor_writer_init(&w, response + 1, *response_len - 1);

    switch (subcommand) {
        case CRED_MGMT_GET_CREDS_METADATA:
            {
                // The discoverable credentials the enumeration lists; every free
                // slot of the configured range takes one more.
                uint8_t existing = 0;
                for (uint8_t slot = 0; slot < FIDO2_MAX_CREDENTIALS; slot++) {
                    fido2_credential_info_t info;
                    if (cred_mgmt_listed(slot, &info)) existing++;
                }
                const uint8_t remaining = fido2_storage_free_count();

                cbor_encode_map(&w, 2);

                // existingResidentCredentialsCount
                cbor_encode_uint(&w, CTAP2_CM_RESP_EXISTING_CRED_COUNT);
                cbor_encode_uint(&w, existing);

                // maxPossibleRemainingResidentCredentialsCount
                cbor_encode_uint(&w, CTAP2_CM_RESP_REMAINING_CRED_COUNT);
                cbor_encode_uint(&w, remaining);

                LOG_I(TAG, "credMgmt metadata: %d existing, %d remaining", existing, remaining);
            }
            break;

        case CRED_MGMT_ENUMERATE_RPS_BEGIN:
            {
                g_cred_mgmt.rp_count = cred_mgmt_count_unique_rps();
                g_cred_mgmt.rp_index = 0;

                if (g_cred_mgmt.rp_count == 0) {
                    response[0] = CTAP2_ERR_NO_CREDENTIALS;
                    *response_len = 1;
                    return CTAP2_ERR_NO_CREDENTIALS;
                }

                if (!cred_mgmt_encode_rp(&w, g_cred_mgmt.rp_slots[0], true)) {
                    response[0] = CTAP2_ERR_OTHER;
                    *response_len = 1;
                    return CTAP2_ERR_OTHER;
                }
                g_cred_mgmt.rp_index = 1;
                if (g_cred_mgmt.rp_count > 1) stateful_begin(Continuation::NEXT_RP, true);

                LOG_I(TAG, "credMgmt enumerateRPs: %d unique RPs", g_cred_mgmt.rp_count);
            }
            break;

        case CRED_MGMT_ENUMERATE_RPS_GET_NEXT:
            {
                if (g_cred_mgmt.rp_index >= g_cred_mgmt.rp_count) {
                    stateful_end();
                    response[0] = CTAP2_ERR_NOT_ALLOWED;
                    *response_len = 1;
                    return CTAP2_ERR_NOT_ALLOWED;
                }

                if (!cred_mgmt_encode_rp(&w, g_cred_mgmt.rp_slots[g_cred_mgmt.rp_index], false)) {
                    stateful_end();
                    response[0] = CTAP2_ERR_OTHER;
                    *response_len = 1;
                    return CTAP2_ERR_OTHER;
                }
                g_cred_mgmt.rp_index++;
                if (g_cred_mgmt.rp_index >= g_cred_mgmt.rp_count) stateful_end();
            }
            break;

        case CRED_MGMT_ENUMERATE_CREDS_BEGIN:
            {
                if (!has_rp_id_hash) {
                    response[0] = CTAP2_ERR_MISSING_PARAMETER;
                    *response_len = 1;
                    return CTAP2_ERR_MISSING_PARAMETER;
                }

                memcpy(g_cred_mgmt.current_rp_id_hash, rp_id_hash, 32);
                g_cred_mgmt.cred_count = cred_mgmt_find_creds_for_rp(rp_id_hash);
                g_cred_mgmt.cred_index = 0;

                if (g_cred_mgmt.cred_count == 0) {
                    response[0] = CTAP2_ERR_NO_CREDENTIALS;
                    *response_len = 1;
                    return CTAP2_ERR_NO_CREDENTIALS;
                }

                if (!cred_mgmt_encode_credential(&w, g_cred_mgmt.cred_slots[0], true)) {
                    response[0] = CTAP2_ERR_OTHER;
                    *response_len = 1;
                    return CTAP2_ERR_OTHER;
                }
                g_cred_mgmt.cred_index = 1;
                if (g_cred_mgmt.cred_count > 1) stateful_begin(Continuation::NEXT_CREDENTIAL, true);

                LOG_I(TAG, "credMgmt enumerateCreds: %d credentials for RP", g_cred_mgmt.cred_count);
            }
            break;

        case CRED_MGMT_ENUMERATE_CREDS_GET_NEXT:
            {
                if (g_cred_mgmt.cred_index >= g_cred_mgmt.cred_count) {
                    stateful_end();
                    response[0] = CTAP2_ERR_NOT_ALLOWED;
                    *response_len = 1;
                    return CTAP2_ERR_NOT_ALLOWED;
                }

                if (!cred_mgmt_encode_credential(&w, g_cred_mgmt.cred_slots[g_cred_mgmt.cred_index], false)) {
                    stateful_end();
                    response[0] = CTAP2_ERR_OTHER;
                    *response_len = 1;
                    return CTAP2_ERR_OTHER;
                }
                g_cred_mgmt.cred_index++;
                if (g_cred_mgmt.cred_index >= g_cred_mgmt.cred_count) stateful_end();
            }
            break;

        case CRED_MGMT_DELETE_CREDENTIAL:
            {
                if (!has_cred_id) {
                    response[0] = CTAP2_ERR_MISSING_PARAMETER;
                    *response_len = 1;
                    return CTAP2_ERR_MISSING_PARAMETER;
                }

                // Find credential by ID
                int8_t slot = fido2_storage_find_slot_by_cred_id(cred_id, cred_id_len);
                if (slot < 0) {
                    response[0] = CTAP2_ERR_NO_CREDENTIALS;
                    *response_len = 1;
                    return CTAP2_ERR_NO_CREDENTIALS;
                }

                // Delete it
                if (!fido2_delete_credential(static_cast<uint8_t>(slot))) {
                    response[0] = CTAP2_ERR_OTHER;
                    *response_len = 1;
                    return CTAP2_ERR_OTHER;
                }

                LOG_I(TAG, "credMgmt deleted credential slot %d", slot);

                // Success - empty response
                response[0] = CTAP2_OK;
                *response_len = 1;
                return CTAP2_OK;
            }

        case CRED_MGMT_UPDATE_USER_INFORMATION:
            {
                // CTAP 2.1 6.8.6: the user handle must match; name and
                // displayName are replaced, an absent or empty one removed, and
                // one that does not fit the record is refused. A complete
                // request reports its outcome once.
                uint8_t st = CTAP2_OK;
                fido2_credential_info_t info;
                const int8_t slot = has_cred_id ? fido2_storage_find_slot_by_cred_id(cred_id, cred_id_len) : -1;
                const bool known = slot >= 0 && fido2_storage_get_credential(static_cast<uint8_t>(slot), &info);
                if (!has_cred_id || !has_user || !user.has_id) {
                    st = CTAP2_ERR_MISSING_PARAMETER;
                } else if (!known) {
                    st = CTAP2_ERR_NO_CREDENTIALS;
                } else if (info.user_id_len != user.id_len || memcmp(info.user_id, user.id, user.id_len) != 0) {
                    st = CTAP1_ERR_INVALID_PARAMETER;
                } else if (user.too_long) {
                    st = CTAP2_ERR_KEY_STORE_FULL;
                } else if (!fido2_storage_set_user_names(static_cast<uint8_t>(slot), user.name, user.display_name)) {
                    st = CTAP2_ERR_OTHER;
                }
                if (st != CTAP2_ERR_MISSING_PARAMETER) {
                    fido2_report(FEEDBACK_OP_KEY_UPDATE, st == CTAP2_OK, known ? info.rp_id : nullptr);
                }
                response[0] = st;
                *response_len = 1;
                return st;
            }

        default:
            response[0] = CTAP2_ERR_UNSUPPORTED_OPTION;
            *response_len = 1;
            return CTAP2_ERR_UNSUPPORTED_OPTION;
    }

    if (cbor_writer_error(&w)) {
        response[0] = CTAP2_ERR_OTHER;
        *response_len = 1;
        return CTAP2_ERR_OTHER;
    }

    response[0] = CTAP2_OK;
    *response_len = 1 + cbor_writer_length(&w);
    return CTAP2_OK;
}

/**
 * \brief Handles CTAP2 `authenticatorSelection` (`0x0B`).
 * \param response Output response buffer.
 * \param response_len In/out response length.
 * \return CTAP2 status code.
 */
uint8_t ctap2_selection(uint8_t *response, uint16_t *response_len) {
    // authenticatorSelection carries no RP context and requires user presence only
    const uint8_t up_status = wait_for_user_presence(NULL, FIDO2_ACTION_SELECT, NULL,
                                                     CTAP2_ERR_USER_ACTION_TIMEOUT);
    if (up_status != CTAP2_OK) {
        response[0] = up_status;
        *response_len = 1;
        return up_status;
    }

    response[0] = CTAP2_OK;
    *response_len = 1;
    return CTAP2_OK;
}

// The pending largeBlobs write and a separate buffer for reads, both in PSRAM.
static cdc::mod_fido2::LargeBlobWriteSession g_large_blob_session;
static uint32_t g_large_blob_owner = 0;     // session the pending write belongs to
static uint8_t EXT_RAM_BSS_ATTR g_large_blob_buf[cdc::mod_fido2::kLargeBlobMaxArray];
static uint8_t EXT_RAM_BSS_ATTR g_large_blob_read[cdc::mod_fido2::kLargeBlobMaxArray];

/** \brief maxFragmentLength of authenticatorLargeBlobs (CTAP 2.1 6.10: maxMsgSize - 64). */
static constexpr uint64_t LB_MAX_FRAGMENT_LENGTH = CTAP2_INFO_MAX_MSG_SIZE_VALUE - 64;

/** \brief Maps a LargeBlobWriteSession result to a CTAP status. */
static uint8_t lb_status(cdc::mod_fido2::LbResult r) {
    switch (r) {
        case cdc::mod_fido2::LbResult::Ok:          return CTAP2_OK;
        case cdc::mod_fido2::LbResult::StorageFull: return CTAP2_ERR_LARGE_BLOB_STORAGE_FULL;
        case cdc::mod_fido2::LbResult::BadLength:   return CTAP1_ERR_INVALID_PARAMETER;
        case cdc::mod_fido2::LbResult::BadSeq:      return CTAP1_ERR_INVALID_SEQ;
    }
    return CTAP2_ERR_OTHER;
}

/** \brief Parsed authenticatorLargeBlobs request. */
struct LargeBlobRequest {
    bool has_get, has_set, has_offset, has_length, has_pin_auth, has_pin_proto;
    uint64_t get, offset, length, pin_proto;
    const uint8_t *set;     // points into the request
    size_t set_len;
    uint8_t pin_auth[64];
    size_t pin_auth_len;
};

/**
 * \brief Reads one authenticatorLargeBlobs request map.
 * \return `false` on malformed CBOR or a value of the wrong type.
 */
static bool lb_parse(const uint8_t *params, uint16_t params_len, LargeBlobRequest *q) {
    cbor_reader_t r;
    cbor_reader_init(&r, params, params_len);
    const int n = cbor_read_map(&r);
    if (n < 0) return false;
    for (int i = 0; i < n; i++) {
        uint64_t key = 0;
        if (!cbor_read_uint(&r, &key)) return false;
        bool ok = true;
        switch (key) {
            case CTAP2_LB_GET:    ok = q->has_get = cbor_read_uint(&r, &q->get); break;
            case CTAP2_LB_OFFSET: ok = q->has_offset = cbor_read_uint(&r, &q->offset); break;
            case CTAP2_LB_LENGTH: ok = q->has_length = cbor_read_uint(&r, &q->length); break;
            case CTAP2_LB_SET: {
                cbor_item_t item = {};
                ok = q->has_set = cbor_read_item(&r, &item) && item.type == CBOR_BYTES;
                q->set = item.bytes;
                q->set_len = item.length;
                break;
            }
            case CTAP2_LB_PIN_UV_AUTH_PARAM:
                ok = q->has_pin_auth = cbor_read_bytes(&r, q->pin_auth, sizeof(q->pin_auth), &q->pin_auth_len);
                break;
            case CTAP2_LB_PIN_UV_AUTH_PROTOCOL:
                ok = q->has_pin_proto = cbor_read_uint(&r, &q->pin_proto);
                break;
            default:
                ok = cbor_skip_item(&r);
                break;
        }
        if (!ok) return false;
    }
    return !cbor_reader_error(&r);
}

/**
 * \brief Reads a fragment of the stored large-blob array (CTAP 2.1 6.10.2 step 4).
 */
static uint8_t lb_get(const LargeBlobRequest *q, uint8_t *response, uint16_t *response_len) {
    if (q->has_length || q->has_pin_auth || q->has_pin_proto) return CTAP1_ERR_INVALID_PARAMETER;
    if (q->get > LB_MAX_FRAGMENT_LENGTH) return CTAP1_ERR_INVALID_LENGTH;
    uint16_t stored_len = 0;
    if (!fido2_storage_largeblob_get(g_large_blob_read, sizeof(g_large_blob_read), &stored_len)) {
        return CTAP2_ERR_OTHER;
    }
    if (q->offset > stored_len) return CTAP1_ERR_INVALID_PARAMETER;
    const uint16_t avail = static_cast<uint16_t>(stored_len - q->offset);
    const uint16_t chunk = (q->get < avail) ? static_cast<uint16_t>(q->get) : avail;
    cbor_writer_t w;
    cbor_writer_init(&w, response + 1, *response_len - 1);
    cbor_encode_map(&w, 1);
    cbor_encode_uint(&w, CTAP2_LB_RESP_CONFIG);
    cbor_encode_bytes(&w, g_large_blob_read + q->offset, chunk);
    if (cbor_writer_error(&w)) return CTAP2_ERR_OTHER;
    response[0] = CTAP2_OK;
    *response_len = 1 + cbor_writer_length(&w);
    return CTAP2_OK;
}

/**
 * \brief Writes a fragment of a new large-blob array (CTAP 2.1 6.10.2 step 5).
 *
 * A request that fails any check leaves the pending write as it was; an offset
 * 0 fragment starts a new one only after its pinUvAuthParam is verified.
 */
static uint8_t lb_set(const LargeBlobRequest *q) {
    if (q->set_len > LB_MAX_FRAGMENT_LENGTH) return CTAP1_ERR_INVALID_LENGTH;
    uint64_t expected_length = g_large_blob_session.length();
    if (q->offset == 0) {
        if (!q->has_length) return CTAP1_ERR_INVALID_PARAMETER;
        if (q->length > cdc::mod_fido2::kLargeBlobMaxArray) return CTAP2_ERR_LARGE_BLOB_STORAGE_FULL;
        if (q->length < cdc::mod_fido2::kLargeBlobEmptyLen) return CTAP1_ERR_INVALID_PARAMETER;
        expected_length = q->length;
    } else if (q->has_length) {
        return CTAP1_ERR_INVALID_PARAMETER;
    } else if (!g_large_blob_session.active() || g_large_blob_owner != s_host.session ||
               q->offset != g_large_blob_session.nextOffset()) {
        return CTAP1_ERR_INVALID_SEQ;
    }

    // Protected by a PIN, or alwaysUv: every fragment carries pinUvAuthParam with lbw.
    if (pin_storage_fido2_available() || fido2_storage_get_always_uv()) {
        uint8_t msg[32 + 1 + 1 + 4 + 32];
        memset(msg, 0xff, 32);
        msg[32] = CTAP2_CMD_LARGE_BLOBS;  // 0x0c
        msg[33] = 0x00;
        msg[34] = static_cast<uint8_t>(q->offset & 0xff);
        msg[35] = static_cast<uint8_t>((q->offset >> 8) & 0xff);
        msg[36] = static_cast<uint8_t>((q->offset >> 16) & 0xff);
        msg[37] = static_cast<uint8_t>((q->offset >> 24) & 0xff);
        if (!sha256(q->set, q->set_len, msg + 38)) return CTAP2_ERR_OTHER;
        const uint8_t st = verify_token_param(msg, sizeof(msg), q->has_pin_proto, q->pin_proto,
                                              q->pin_auth, q->pin_auth_len, PIN_PERM_LARGE_BLOB_WRITE);
        if (st != CTAP2_OK) return st;
    }

    if (q->offset + q->set_len > expected_length) return CTAP1_ERR_INVALID_PARAMETER;
    if (q->offset == 0) {
        const uint8_t begun = lb_status(g_large_blob_session.begin(g_large_blob_buf, sizeof(g_large_blob_buf),
                                                                   static_cast<uint32_t>(expected_length)));
        if (begun != CTAP2_OK) return begun;
        g_large_blob_owner = s_host.session;
    }
    const uint8_t st = lb_status(g_large_blob_session.append(static_cast<uint32_t>(q->offset), q->set,
                                                             static_cast<uint16_t>(q->set_len)));
    if (st != CTAP2_OK || !g_large_blob_session.complete()) return st;

    const uint8_t *blob = g_large_blob_session.data();
    const uint16_t blob_len = g_large_blob_session.length();
    uint8_t sum[32];
    const bool intact = sha256(blob, blob_len - 16, sum) && memcmp(sum, blob + blob_len - 16, 16) == 0;
    const esp_err_t stored = intact ? fido2_storage_largeblob_set(blob, blob_len) : ESP_FAIL;
    g_large_blob_session.reset();
    if (!intact) return CTAP2_ERR_INTEGRITY_FAILURE;
    if (stored == ESP_ERR_NVS_NOT_ENOUGH_SPACE) return CTAP2_ERR_LARGE_BLOB_STORAGE_FULL;
    return stored == ESP_OK ? CTAP2_OK : CTAP2_ERR_OTHER;
}

/**
 * \brief Handles CTAP2 `authenticatorLargeBlobs` (`0x0C`, CTAP 2.1 6.10).
 */
uint8_t ctap2_large_blobs(const uint8_t *params, uint16_t params_len,
                          uint8_t *response, uint16_t *response_len) {
    LargeBlobRequest q = {};
    uint8_t st;
    if (!lb_parse(params, params_len, &q)) {
        st = CTAP2_ERR_INVALID_CBOR;
    } else if (!q.has_offset || q.has_get == q.has_set) {
        st = CTAP1_ERR_INVALID_PARAMETER;
    } else if (q.has_get) {
        st = lb_get(&q, response, response_len);
        if (st == CTAP2_OK) return st;
    } else {
        st = lb_set(&q);
    }
    response[0] = st;
    *response_len = 1;
    return st;
}

/**
 * \brief Reads minPinLengthRPIDs into the hashes of its RP IDs.
 * \param r CBOR reader positioned at the array.
 * \param hashes Output, the first FIDO2_MIN_PIN_RPIDS_MAX entries.
 * \param count Output number of RP IDs in the request.
 * \return `false` on malformed CBOR.
 */
static bool config_read_rp_ids(cbor_reader_t *r, uint8_t (*hashes)[32], int *count) {
    *count = cbor_read_array(r);
    for (int i = 0; i < *count; i++) {
        char rp_id[CTAP2_RP_ID_INPUT_MAX];
        size_t len;
        uint8_t hash[32];
        if (!cbor_read_text(r, rp_id, sizeof(rp_id), &len) || !sha256_str(rp_id, hash)) return false;
        if (i < FIDO2_MIN_PIN_RPIDS_MAX) memcpy(hashes[i], hash, sizeof(hash));
    }
    return *count >= 0;
}

/**
 * \brief setMinPINLength (CTAP 2.1 6.11.4). The minimum only rises, up to the
 *        badge PIN maximum of 8 digits; it applies to every new badge PIN.
 *        forceChangePin, or a badge PIN shorter than the new minimum, sets
 *        forcePINChange. minPinLengthRPIDs replaces the list of the
 *        minPinLength extension; an empty one leaves the list as it is.
 * \param params subCommandParams, `nullptr` when absent.
 * \param params_len Length of `params`.
 * \return CTAP2 status code.
 */
static uint8_t config_set_min_pin_length(const uint8_t *params, size_t params_len) {
    auto &pm = cdc::core::PinManager::instance();
    const uint8_t current = pm.minPinLengthFloor();
    uint64_t new_min = current;
    bool force = false;
    uint8_t rp_hashes[FIDO2_MIN_PIN_RPIDS_MAX][32];
    int rp_count = 0;
    if (params && params_len) {
        cbor_reader_t sr;
        cbor_reader_init(&sr, params, params_len);
        const int sn = cbor_read_map(&sr);
        for (int i = 0; i < sn && !cbor_reader_error(&sr); i++) {
            uint64_t k = 0;
            if (!cbor_read_uint(&sr, &k)) break;
            if (k == CTAP2_CONFIG_PARAM_NEW_MIN_PIN_LEN) {
                cbor_read_uint(&sr, &new_min);
            } else if (k == CTAP2_CONFIG_PARAM_FORCE_CHANGE_PIN) {
                cbor_read_bool(&sr, &force);
            } else if (k == CTAP2_CONFIG_PARAM_MIN_PIN_RPIDS) {
                if (!config_read_rp_ids(&sr, rp_hashes, &rp_count)) return CTAP2_ERR_INVALID_CBOR;
            } else {
                cbor_skip_item(&sr);
            }
        }
        if (sn < 0 || cbor_reader_error(&sr)) return CTAP2_ERR_INVALID_CBOR;
    }
    if (new_min < current) return CTAP2_ERR_PIN_POLICY_VIOLATION;
    if (new_min > cdc::core::PinManager::BADGE_PIN_MAX) return CTAP1_ERR_INVALID_PARAMETER;

    if (force && !pin_storage_is_set()) return CTAP2_ERR_PIN_NOT_SET;
    if (rp_count > FIDO2_MIN_PIN_RPIDS_MAX) return CTAP2_ERR_KEY_STORE_FULL;
    if (!pm.setMinPinLengthFloor(static_cast<uint8_t>(new_min), force)) return CTAP2_ERR_OTHER;
    if (rp_count > 0 && !fido2_storage_set_min_pin_rps(rp_hashes, static_cast<uint8_t>(rp_count))) {
        return CTAP2_ERR_KEY_STORE_FULL;
    }
    return CTAP2_OK;
}

/**
 * \brief Handles CTAP2 `authenticatorConfig` (`0x0D`).
 *
 * Supports `toggleAlwaysUv`, `setMinPINLength` and, while the badge has an
 * enterprise RP ID list, `enableEnterpriseAttestation`; declines
 * `vendorPrototype`. A supported
 * subcommand that passed the pinUvAuthParam check reports its outcome once
 * (feedback_report.h).
 */
uint8_t ctap2_config(const uint8_t *params, uint16_t params_len,
                     uint8_t *response, uint16_t *response_len) {
    cbor_reader_t r;
    cbor_reader_init(&r, params, params_len);
    int n = cbor_read_map(&r);
    if (n < 0) {
        response[0] = CTAP2_ERR_INVALID_CBOR; *response_len = 1; return CTAP2_ERR_INVALID_CBOR;
    }

    uint64_t subcmd = 0, pin_proto = 0;
    bool has_sub = false, has_pin_proto = false;
    const uint8_t *sub_params = nullptr;
    size_t sub_params_len = 0;
    uint8_t pin_auth[64];
    size_t pin_auth_len = 0;

    for (int i = 0; i < n; i++) {
        uint64_t key = 0;
        if (!cbor_read_uint(&r, &key)) {
            response[0] = CTAP2_ERR_INVALID_CBOR; *response_len = 1; return CTAP2_ERR_INVALID_CBOR;
        }
        switch (key) {
            case CTAP2_CONFIG_SUBCOMMAND:
                cbor_read_uint(&r, &subcmd); has_sub = true; break;
            case CTAP2_CONFIG_SUBCOMMAND_PARAMS: {
                size_t start = r.offset;
                cbor_skip_item(&r);
                sub_params = params + start;
                sub_params_len = r.offset - start;
                break;
            }
            case CTAP2_CONFIG_PIN_UV_AUTH_PROTOCOL:
                has_pin_proto = cbor_read_uint(&r, &pin_proto); break;
            case CTAP2_CONFIG_PIN_UV_AUTH_PARAM: {
                size_t l = 0;
                cbor_read_bytes(&r, pin_auth, sizeof(pin_auth), &l);
                pin_auth_len = l; break;
            }
            default:
                cbor_skip_item(&r); break;
        }
    }
    if (cbor_reader_error(&r)) {
        response[0] = CTAP2_ERR_INVALID_CBOR; *response_len = 1; return CTAP2_ERR_INVALID_CBOR;
    }

    if (!has_sub) {
        response[0] = CTAP2_ERR_MISSING_PARAMETER; *response_len = 1; return CTAP2_ERR_MISSING_PARAMETER;
    }
    if ((subcmd == CTAP2_CONFIG_SUB_ENABLE_EP && !u2f_ep_rp_list_set()) ||
        subcmd == CTAP2_CONFIG_SUB_VENDOR_PROTOTYPE) {
        response[0] = CTAP2_ERR_UNSUPPORTED_OPTION; *response_len = 1; return CTAP2_ERR_UNSUPPORTED_OPTION;
    }
    if (subcmd != CTAP2_CONFIG_SUB_ENABLE_EP && subcmd != CTAP2_CONFIG_SUB_TOGGLE_ALWAYS_UV &&
        subcmd != CTAP2_CONFIG_SUB_SET_MIN_PIN_LENGTH) {
        response[0] = CTAP1_ERR_INVALID_PARAMETER; *response_len = 1; return CTAP1_ERR_INVALID_PARAMETER;
    }

    // Steps 3 and 4 (CTAP 2.1 6.11): a PIN, or alwaysUv except for
    // toggleAlwaysUv, requires a pinUvAuthParam with the acfg permission over
    // 0xff*32 || 0x0d || subCommand || subCommandParams.
    if (pin_storage_fido2_available() ||
        (fido2_storage_get_always_uv() && subcmd != CTAP2_CONFIG_SUB_TOGGLE_ALWAYS_UV)) {
        uint8_t *msg = g_auth_msg;
        memset(msg, 0xff, 32);
        msg[32] = CTAP2_CMD_CONFIG;  // 0x0d
        msg[33] = static_cast<uint8_t>(subcmd);
        if (sub_params_len) memcpy(msg + 34, sub_params, sub_params_len);
        uint8_t st = verify_token_param(msg, 34 + sub_params_len, has_pin_proto, pin_proto,
                                        pin_auth, pin_auth_len, PIN_PERM_AUTHN_CONFIG);
        if (st != CTAP2_OK) {
            response[0] = st; *response_len = 1; return st;
        }
    }

    uint8_t st;
    if (subcmd == CTAP2_CONFIG_SUB_ENABLE_EP) {
        st = fido2_storage_set_enterprise_attestation(true) ? CTAP2_OK : CTAP2_ERR_OTHER;
    } else if (subcmd == CTAP2_CONFIG_SUB_TOGGLE_ALWAYS_UV) {
        st = fido2_storage_set_always_uv(!fido2_storage_get_always_uv()) ? CTAP2_OK : CTAP2_ERR_OTHER;
    } else {
        st = config_set_min_pin_length(sub_params, sub_params_len);
    }
    fido2_report(FEEDBACK_OP_POLICY, st == CTAP2_OK, nullptr);
    response[0] = st;
    *response_len = 1;
    return st;
}

/**
 * \brief Initializes CTAP2 runtime state.
 * \return `true` on success.
 */
bool ctap2_init(void) {
    LOG_I(TAG, "Initializing...");
    memset(&g_ctap2, 0, sizeof(g_ctap2));
    g_ctap2.initialized = true;
    LOG_I(TAG, "Initialized");
    return true;
}

/**
 * \brief Discards every per-host state: the pinUvAuthToken, the key agreement
 *        key pair, getNextAssertion state with its hmac-secret salts, credential
 *        enumeration state, and a running largeBlobs write. The consecutive PIN mismatch count stays
 *        until the badge restarts.
 */
void ctap2_reset_session(void) {
    token_invalidate();
    client_pin_wipe_ecdh();

    stateful_end();
    g_ctap2.assertion_count = 0;
    g_ctap2.assertion_index = 0;
    memset(&g_cred_mgmt, 0, sizeof(g_cred_mgmt));
    g_large_blob_session.reset();
}

/**
 * \brief Dispatches one CTAP2 command and writes response payload.
 * \param cmd Command buffer (`command byte || CBOR params`).
 * \param cmd_len Length of `cmd`.
 * \param response Output response buffer.
 * \param response_len In/out response length.
 * \return CTAP2/CTAP1 status code.
 */
uint8_t ctap2_process_command(const uint8_t *cmd, uint16_t cmd_len,
                               uint8_t *response, uint16_t *response_len) {
    if (!g_ctap2.initialized || cmd_len < 1) {
        response[0] = CTAP1_ERR_INVALID_COMMAND;
        *response_len = 1;
        return CTAP1_ERR_INVALID_COMMAND;
    }

    uint8_t command = cmd[0];
    const uint8_t *params = cmd + 1;
    uint16_t params_len = cmd_len - 1;

    // Always log command type (helpful for debugging protocol issues)
    const char *cmd_name = "?";
    switch (command) {
        case CTAP2_CMD_MAKE_CREDENTIAL:    cmd_name = "makeCredential";    break;
        case CTAP2_CMD_GET_ASSERTION:      cmd_name = "getAssertion";      break;
        case CTAP2_CMD_GET_INFO:           cmd_name = "getInfo";           break;
        case CTAP2_CMD_CLIENT_PIN:         cmd_name = "clientPIN";         break;
        case CTAP2_CMD_RESET:              cmd_name = "reset";             break;
        case CTAP2_CMD_GET_NEXT_ASSERTION: cmd_name = "getNextAssertion";  break;
        case CTAP2_CMD_CRED_MANAGEMENT:    cmd_name = "credMgmt";          break;
        case CTAP2_CMD_SELECTION:          cmd_name = "selection";         break;
        case CTAP2_CMD_LARGE_BLOBS:        cmd_name = "largeBlobs";        break;
        case CTAP2_CMD_CONFIG:             cmd_name = "config";            break;
    }
    LOG_I(TAG, "CMD 0x%02X (%s) %d bytes", command, cmd_name, params_len);

    // Any command other than a continuation ends a stateful command; the
    // credential management continuations are told apart by their subcommand.
    if (command != CTAP2_CMD_GET_NEXT_ASSERTION && command != CTAP2_CMD_CRED_MANAGEMENT) {
        stateful_end();
    }

    uint8_t status;
    switch (command) {
        case CTAP2_CMD_GET_INFO:
            status = ctap2_get_info(response, response_len);
            break;

        case CTAP2_CMD_MAKE_CREDENTIAL:
            status = ctap2_make_credential(params, params_len, response, response_len);
            break;

        case CTAP2_CMD_GET_ASSERTION:
            status = ctap2_get_assertion(params, params_len, response, response_len);
            break;

        case CTAP2_CMD_GET_NEXT_ASSERTION:
            status = ctap2_get_next_assertion(response, response_len);
            break;

        case CTAP2_CMD_CLIENT_PIN:
            status = ctap2_client_pin(params, params_len, response, response_len);
            break;

        case CTAP2_CMD_RESET:
            status = ctap2_reset(response, response_len);
            break;

        case CTAP2_CMD_CRED_MANAGEMENT:
            status = ctap2_cred_management(params, params_len, response, response_len);
            break;

        case CTAP2_CMD_SELECTION:
            status = ctap2_selection(response, response_len);
            break;

        case CTAP2_CMD_LARGE_BLOBS:
            status = ctap2_large_blobs(params, params_len, response, response_len);
            break;

        case CTAP2_CMD_CONFIG:
            status = ctap2_config(params, params_len, response, response_len);
            break;

        default:
            response[0] = CTAP1_ERR_INVALID_COMMAND;
            *response_len = 1;
            status = CTAP1_ERR_INVALID_COMMAND;
            break;
    }

    return status;
}

void ctap2_begin_request(const ctap_transport_t *transport, uint32_t session, uint32_t channel) {
    s_host = {transport, session, channel};
    const uint32_t resets = s_reset_count.load();
    if (resets != s_reset_seen) {
        s_reset_seen = resets;
        ctap2_reset_session();
    }
}

void ctap2_end_session(uint32_t session) {
    if (g_client_pin.token_session == session) token_invalidate();
    if (g_stateful.session == session) stateful_end();
    if (g_large_blob_owner == session) g_large_blob_session.reset();
}

void ctap2_send_keepalive(uint8_t status) {
    s_host.transport->keepalive(status);
}

bool ctap2_is_cancelled(void) {
    return s_host.transport->cancelled() || state_dropped();
}

bool ctap2_request_aborted(void) {
    return ctap2_is_cancelled() || !s_host.transport->valid();
}
