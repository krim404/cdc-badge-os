/**
 * \file
 * \brief U2F/CTAP1 protocol (FIDO U2F Raw Message Formats v1.2) and the
 *        attestation certificate shared with CTAP2.
 */

#include "mod_fido2/u2f.h"
#include "mod_fido2/fido2.h"
#include "mod_fido2/fido2_storage.h"
#include "mod_fido2/fido2_common.h"
#include "cdc_hal/ISecureElement.h"
#include "cdc_core/Bytes.h"
#include "cdc_core/NvsSpace.h"
#include "cdc_core/Raii.h"
#include "cdc_log.h"
#include <mbedtls/x509_crt.h>
#include <mbedtls/pk.h>
#include <nvs.h>
#include <esp_attr.h>
#include <string.h>
#include <stdio.h>
#include <initializer_list>
#include <mutex>

static const char* TAG = "U2F";

/** \brief DER encoding helper constants for X.509/signature generation. */
static constexpr uint8_t DER_SEQUENCE_TAG = 0x30;
static constexpr uint8_t DER_INTEGER_TAG = 0x02;
static constexpr uint8_t DER_BIT_STRING_TAG = 0x03;
static constexpr uint8_t DER_EXPLICIT_TAG_0 = 0xA0;  // [0] EXPLICIT
static constexpr uint8_t DER_EXPLICIT_TAG_3 = 0xA3;  // [3] EXPLICIT
static constexpr uint8_t DER_LENGTH_TWO_BYTES = 0x82;  // Length uses 2 following bytes

/** \brief EC-point encoding constants. */
static constexpr uint8_t EC_POINT_UNCOMPRESSED = 0x04;  // Uncompressed EC point prefix
static constexpr uint8_t DER_ENSURE_POSITIVE_MASK = 0x7F;  // Mask to ensure positive

/** \brief Attestation certificate constants and cached buffers. */

#define U2F_ATTEST_SLOT 0  // ECC slot 0 reserved for attestation

/**
 * \brief Cached DER attestation certificate and associated state. Every access
 *        holds s_attest_lock: the fido2 task reads, the shell (main task)
 *        imports and clears.
 */
EXT_RAM_BSS_ATTR static uint8_t g_attest_cert[U2F_MAX_ATT_CERT_SIZE];
static uint16_t g_attest_cert_len = 0;
static uint8_t g_attest_pubkey[65];  // 0x04 || X || Y
static bool g_attest_initialized = false;
static std::recursive_mutex s_attest_lock;
using AttestLock = std::lock_guard<std::recursive_mutex>;

/** \brief NVS location of the imported (CA-signed) and of the self-signed attestation cert. */
static constexpr const char* ATTEST_NVS_NS   = "attest";
static constexpr const char* ATTEST_NVS_CERT = "cert";
static constexpr const char* ATTEST_NVS_SELF = "self";
/** \brief NVS key of the enterprise RP IDs, separated by one space. */
static constexpr const char* ATTEST_NVS_RPS  = "ep_rps";

/**
 * \brief Checks whether a DER certificate's public key matches the slot-0
 *        attestation key. `g_attest_pubkey` must already be populated.
 * \param der DER-encoded X.509 certificate.
 * \param der_len Certificate length; the certificate must fill it exactly.
 * \return `true` if the certificate's EC point equals the attestation key.
 */
static bool cert_matches_attest_key(const uint8_t* der, size_t der_len) {
    mbedtls_x509_crt crt;
    mbedtls_x509_crt_init(&crt);
    bool ok = false;
    if (mbedtls_x509_crt_parse_der(&crt, der, der_len) == 0 && crt.raw.len == der_len) {
        uint8_t spki[256];
        int n = mbedtls_pk_write_pubkey_der(&crt.pk, spki, sizeof(spki));
        if (n >= 65) {
            // mbedtls writes the DER at the end of the buffer; the uncompressed
            // EC point (0x04 || X || Y) is its trailing 65 bytes.
            ok = memcmp(spki + sizeof(spki) - 65, g_attest_pubkey, 65) == 0;
        }
    }
    mbedtls_x509_crt_free(&crt);
    return ok;
}

/**
 * \brief Loads an attestation certificate stored in NVS when present and its
 *        public key still matches slot 0.
 * \param key NVS key: ATTEST_NVS_CERT (imported) or ATTEST_NVS_SELF (self-signed).
 * \param out Output buffer for the DER certificate.
 * \param out_size Capacity of `out`.
 * \return Certificate length, or 0 when none is usable.
 */
static uint16_t u2f_load_stored_cert(const char* key, uint8_t* out, size_t out_size) {
    nvs_handle_t nvs;
    if (nvs_open(ATTEST_NVS_NS, NVS_READONLY, &nvs) != ESP_OK) return 0;
    size_t len = out_size;
    esp_err_t err = nvs_get_blob(nvs, key, out, &len);
    nvs_close(nvs);
    if (err != ESP_OK || len == 0 || len > out_size) return 0;
    if (!cert_matches_attest_key(out, len)) {
        LOG_W(TAG, "Stored attestation cert \"%s\" does not match slot 0, ignoring", key);
        return 0;
    }
    return static_cast<uint16_t>(len);
}

/**
 * \brief Stores a DER certificate under an NVS key of the attestation namespace.
 * \return `true` when written and committed.
 */
static bool u2f_store_cert(const char* key, const uint8_t* der, size_t len) {
    nvs_handle_t nvs;
    if (nvs_open(ATTEST_NVS_NS, NVS_READWRITE, &nvs) != ESP_OK) return false;
    esp_err_t err = cdc::core::nvsSetBulkBlob(nvs, key, der, len);
    if (err == ESP_OK) err = nvs_commit(nvs);
    nvs_close(nvs);
    return err == ESP_OK;
}

/**
 * \brief Signs payload hash with attestation key and encodes signature as DER.
 * \param data Data to hash and sign.
 * \param data_len Length of `data`.
 * \param signature Destination buffer for DER signature.
 * \param sig_len Output DER signature length.
 * \return `true` on success, otherwise `false`.
 */
static bool u2f_attest_sign(const uint8_t *data, size_t data_len,
                             uint8_t *signature, uint8_t *sig_len) {
    auto* se = cdc::hal::getSecureElementInstance();
    if (!se) {
        return false;
    }

    uint8_t raw_sig[FIDO2_SIG_SIZE];  // R || S (each 32 bytes)
    size_t raw_len = sizeof(raw_sig);
    if (se->ecdsaSign(U2F_ATTEST_SLOT, data, data_len, raw_sig, &raw_len) !=
            cdc::hal::SeResult::OK ||
        raw_len != sizeof(raw_sig)) {
        LOG_E(TAG, "Attestation signing failed");
        return false;
    }

    *sig_len = fido2_der_signature(raw_sig, signature);
    return true;
}

/**
 * \brief Initializes attestation key material and builds self-signed attestation certificate.
 * \return `true` on success, otherwise `false`.
 */
bool u2f_init_attestation(void) {
    AttestLock lock(s_attest_lock);
    if (g_attest_initialized) {
        return true;
    }

    LOG_I(TAG, "Initializing attestation...");

    auto* se = cdc::hal::getSecureElementInstance();
    if (!se) {
        return false;
    }

    // Check if attestation key exists in slot 0
    uint8_t pubkey[65];
    cdc::hal::EccCurve curve = cdc::hal::EccCurve::P256;
    if (!se->eccSlotUsed(U2F_ATTEST_SLOT)) {
        LOG_E(TAG, "Attestation key missing in slot %d", U2F_ATTEST_SLOT);
        return false;
    }

    if (se->eccGetPublicKey(U2F_ATTEST_SLOT, pubkey, &curve) != cdc::hal::SeResult::OK) {
        LOG_E(TAG, "Failed to read attestation public key");
        return false;
    }

    if (curve != cdc::hal::EccCurve::P256) {
        LOG_E(TAG, "Attestation key has invalid curve");
        return false;
    }

    LOG_I(TAG, "Attestation key ready (curve=P256)");

    // Store public key (with uncompressed point prefix)
    g_attest_pubkey[0] = EC_POINT_UNCOMPRESSED;
    memcpy(g_attest_pubkey + 1, pubkey, 64);

    // Prefer a CA-signed certificate imported for this device, then the
    // self-signed certificate stored when it was first built.
    for (const char* key : {ATTEST_NVS_CERT, ATTEST_NVS_SELF}) {
        const uint16_t stored = u2f_load_stored_cert(key, g_attest_cert, sizeof(g_attest_cert));
        if (stored > 0) {
            g_attest_cert_len = stored;
            g_attest_initialized = true;
            LOG_I(TAG, "Using stored attestation certificate \"%s\" (%u bytes)", key,
                  static_cast<unsigned>(stored));
            return true;
        }
    }

    // Build self-signed X.509 certificate manually (DER encoded)
    // This is a minimal certificate structure for U2F
    uint8_t *cert = g_attest_cert;
    uint8_t *p = cert;

    // We'll build the TBS (To Be Signed) certificate, sign it, then wrap

    // TBS Certificate structure - use static PSRAM buffer (only called once at init)
    EXT_RAM_BSS_ATTR static uint8_t tbs[512];
    uint8_t *t = tbs;

    // Version [0] EXPLICIT INTEGER = 2 (v3)
    *t++ = DER_EXPLICIT_TAG_0; *t++ = 0x03;  // [0] EXPLICIT
    *t++ = DER_INTEGER_TAG; *t++ = 0x01; *t++ = 0x02;  // INTEGER 2

    // Serial number - random
    uint8_t serial[8];
    if (!se->getRandom(serial, sizeof(serial))) {
        LOG_E(TAG, "Failed to get random serial");
        return false;
    }
    serial[0] &= DER_ENSURE_POSITIVE_MASK;  // Ensure positive
    *t++ = DER_INTEGER_TAG; *t++ = 0x08;  // INTEGER
    memcpy(t, serial, 8);
    t += 8;

    // Signature algorithm: ecdsa-with-SHA256 (1.2.840.10045.4.3.2)
    static const uint8_t ecdsa_sha256_oid[] = {
        0x30, 0x0A,  // SEQUENCE
        0x06, 0x08, 0x2A, 0x86, 0x48, 0xCE, 0x3D, 0x04, 0x03, 0x02  // OID
    };
    memcpy(t, ecdsa_sha256_oid, sizeof(ecdsa_sha256_oid));
    t += sizeof(ecdsa_sha256_oid);

    // Subject as FIDO2 packed attestation requires: C=DE, O=CDC, OU=Authenticator Attestation, CN=CDC Badge FIDO2
    // Total: 13 + 14 + 36 + 26 = 89 bytes content
    static const uint8_t fido2_subject[] = {
        0x30, 0x59,  // SEQUENCE (89 bytes)
        // C=DE (13 bytes: SET(11) = SEQ(9) = OID(5) + PrintableString(2+2))
        0x31, 0x0B, 0x30, 0x09,
        0x06, 0x03, 0x55, 0x04, 0x06,  // OID: C (2.5.4.6)
        0x13, 0x02, 'D', 'E',
        // O=CDC (14 bytes: SET(12) = SEQ(10) = OID(5) + UTF8String(2+3))
        0x31, 0x0C, 0x30, 0x0A,
        0x06, 0x03, 0x55, 0x04, 0x0A,  // OID: O (2.5.4.10)
        0x0C, 0x03, 'C', 'D', 'C',
        // OU=Authenticator Attestation (36 bytes: SET(34) = SEQ(32) = OID(5) + UTF8String(2+25))
        0x31, 0x22, 0x30, 0x20,
        0x06, 0x03, 0x55, 0x04, 0x0B,  // OID: OU (2.5.4.11)
        0x0C, 0x19,
        'A', 'u', 't', 'h', 'e', 'n', 't', 'i', 'c', 'a', 't', 'o', 'r', ' ',
        'A', 't', 't', 'e', 's', 't', 'a', 't', 'i', 'o', 'n',
        // CN=CDC Badge FIDO2 (26 bytes: SET(24) = SEQ(22) = OID(5) + UTF8String(2+15))
        0x31, 0x18, 0x30, 0x16,
        0x06, 0x03, 0x55, 0x04, 0x03,  // OID: CN (2.5.4.3)
        0x0C, 0x0F,
        'C', 'D', 'C', ' ', 'B', 'a', 'd', 'g', 'e', ' ', 'F', 'I', 'D', 'O', '2'
    };
    memcpy(t, fido2_subject, sizeof(fido2_subject));
    t += sizeof(fido2_subject);

    // Validity (2024-01-01 to 2049-12-31)
    // UTCTime: 00-49 = 2000-2049, 50-99 = 1950-1999
    static const uint8_t validity[] = {
        0x30, 0x1E,  // SEQUENCE
        0x17, 0x0D, '2', '4', '0', '1', '0', '1', '0', '0', '0', '0', '0', '0', 'Z',  // notBefore: 2024-01-01
        0x17, 0x0D, '4', '9', '1', '2', '3', '1', '2', '3', '5', '9', '5', '9', 'Z'   // notAfter:  2049-12-31
    };
    memcpy(t, validity, sizeof(validity));
    t += sizeof(validity);

    // Subject: same as issuer
    memcpy(t, fido2_subject, sizeof(fido2_subject));
    t += sizeof(fido2_subject);

    // Subject Public Key Info
    // AlgorithmIdentifier: ecPublicKey + prime256v1
    static const uint8_t spki_prefix[] = {
        0x30, 0x59,  // SEQUENCE (89 bytes total)
        0x30, 0x13,  // SEQUENCE (algorithm)
        0x06, 0x07, 0x2A, 0x86, 0x48, 0xCE, 0x3D, 0x02, 0x01,  // OID: ecPublicKey
        0x06, 0x08, 0x2A, 0x86, 0x48, 0xCE, 0x3D, 0x03, 0x01, 0x07,  // OID: prime256v1
        0x03, 0x42, 0x00  // BIT STRING (66 bytes, 0 unused bits)
    };
    memcpy(t, spki_prefix, sizeof(spki_prefix));
    t += sizeof(spki_prefix);

    // Public key (0x04 || X || Y)
    memcpy(t, g_attest_pubkey, 65);
    t += 65;

    // FIDO2 Extensions: basicConstraints (critical, CA:FALSE) + keyUsage (digitalSignature)
    static const uint8_t fido2_extensions[] = {
        0xA3, 0x1D,  // [3] EXPLICIT (29 bytes)
        0x30, 0x1B,  // SEQUENCE (27 bytes)
        // basicConstraints: critical, CA:FALSE
        0x30, 0x0C,
        0x06, 0x03, 0x55, 0x1D, 0x13,  // OID 2.5.29.19
        0x01, 0x01, 0xFF,              // critical=TRUE
        0x04, 0x02, 0x30, 0x00,        // CA:FALSE
        // keyUsage: digitalSignature
        0x30, 0x0B,
        0x06, 0x03, 0x55, 0x1D, 0x0F,  // OID 2.5.29.15
        0x04, 0x04,
        0x03, 0x02, 0x07, 0x80         // digitalSignature bit
    };
    memcpy(t, fido2_extensions, sizeof(fido2_extensions));
    t += sizeof(fido2_extensions);

    size_t tbs_len = t - tbs;

    // Now wrap TBS in SEQUENCE - use static PSRAM buffer (only called once at init)
    EXT_RAM_BSS_ATTR static uint8_t tbs_wrapped[600];
    uint8_t *tw = tbs_wrapped;

    *tw++ = DER_SEQUENCE_TAG;
    if (tbs_len < 128) {
        *tw++ = tbs_len;
    } else {
        *tw++ = DER_LENGTH_TWO_BYTES;
        *tw++ = (tbs_len >> 8) & 0xFF;
        *tw++ = tbs_len & 0xFF;
    }
    memcpy(tw, tbs, tbs_len);
    tw += tbs_len;

    size_t tbs_wrapped_len = tw - tbs_wrapped;

    // Sign the TBS
    uint8_t sig[U2F_MAX_EC_SIG_SIZE];
    uint8_t sig_len = 0;

    if (!u2f_attest_sign(tbs_wrapped, tbs_wrapped_len, sig, &sig_len)) {
        LOG_E(TAG, "Failed to sign certificate");
        return false;
    }

    // Build complete certificate:
    // SEQUENCE { TBS, SignatureAlgorithm, Signature }
    size_t cert_content_len = tbs_wrapped_len + sizeof(ecdsa_sha256_oid) + 2 + 1 + sig_len;

    *p++ = DER_SEQUENCE_TAG;
    if (cert_content_len < 128) {
        *p++ = cert_content_len;
    } else {
        *p++ = DER_LENGTH_TWO_BYTES;
        *p++ = (cert_content_len >> 8) & 0xFF;
        *p++ = cert_content_len & 0xFF;
    }

    // TBS Certificate (wrapped)
    memcpy(p, tbs_wrapped, tbs_wrapped_len);
    p += tbs_wrapped_len;

    // Signature Algorithm
    memcpy(p, ecdsa_sha256_oid, sizeof(ecdsa_sha256_oid));
    p += sizeof(ecdsa_sha256_oid);

    // Signature BIT STRING
    *p++ = DER_BIT_STRING_TAG;
    *p++ = sig_len + 1;  // length (signature + unused bits byte)
    *p++ = 0x00;  // unused bits
    memcpy(p, sig, sig_len);
    p += sig_len;

    g_attest_cert_len = p - cert;
    g_attest_initialized = true;

    LOG_I(TAG, "FIDO2 attestation certificate generated (%d bytes)", g_attest_cert_len);
    if (!u2f_store_cert(ATTEST_NVS_SELF, g_attest_cert, g_attest_cert_len)) {
        LOG_W(TAG, "Self-signed attestation certificate not stored, built again at next start");
    }

    return true;
}

/**
 * \brief Copies the attestation certificate, initializing attestation on
 *        demand if the boot-time init did not complete.
 * \param out Output buffer for the DER certificate.
 * \param out_size Capacity of `out`.
 * \param cert_len Output certificate length.
 * \return `true` on success, `false` without attestation or when `out` is too small.
 */
bool u2f_get_attestation_cert(uint8_t *out, size_t out_size, uint16_t *cert_len) {
    AttestLock lock(s_attest_lock);
    if (!out || !cert_len || !u2f_init_attestation() || g_attest_cert_len > out_size) {
        return false;
    }
    memcpy(out, g_attest_cert, g_attest_cert_len);
    *cert_len = g_attest_cert_len;
    return true;
}

bool u2f_get_attestation_pubkey(uint8_t out[65]) {
    AttestLock lock(s_attest_lock);
    if (!out) return false;
    if (!u2f_init_attestation()) return false;
    memcpy(out, g_attest_pubkey, 65);
    return true;
}

/**
 * \brief Validates and stores an attestation certificate for the slot-0 key.
 * \return `true` once it is stored and in use.
 */
static bool import_attestation_cert(const uint8_t *der, size_t len) {
    AttestLock lock(s_attest_lock);
    if (!der || len == 0 || len > U2F_MAX_ATT_CERT_SIZE) return false;
    // Ensure g_attest_pubkey reflects the live slot-0 key before validating.
    if (!u2f_init_attestation()) return false;
    if (!cert_matches_attest_key(der, len)) {
        LOG_W(TAG, "Rejecting attestation cert: not one DER certificate for the slot-0 key");
        return false;
    }
    if (!u2f_store_cert(ATTEST_NVS_CERT, der, len)) return false;

    // Reload so subsequent responses use the imported cert.
    g_attest_initialized = false;
    return u2f_init_attestation();
}

bool u2f_import_attestation_cert(const uint8_t *der, size_t len) {
    const bool ok = import_attestation_cert(der, len);
    fido2_report(FEEDBACK_OP_KEY_IMPORT, ok, nullptr);
    return ok;
}

bool u2f_get_ep_rp_list(char *out) {
    out[0] = '\0';
    cdc::core::NvsScope nvs(ATTEST_NVS_NS, NVS_READONLY);
    size_t len = U2F_EP_RP_LIST_SIZE;
    if (!nvs || nvs_get_str(nvs, ATTEST_NVS_RPS, out, &len) != ESP_OK) out[0] = '\0';
    return out[0] != '\0';
}

bool u2f_ep_rp_list_set(void) {
    char list[U2F_EP_RP_LIST_SIZE];
    return u2f_get_ep_rp_list(list);
}

bool u2f_ep_rp_listed(const char *rp_id) {
    char list[U2F_EP_RP_LIST_SIZE];
    u2f_get_ep_rp_list(list);
    char *save = nullptr;
    for (const char *entry = strtok_r(list, " ", &save); entry; entry = strtok_r(nullptr, " ", &save)) {
        if (strcmp(entry, rp_id) == 0) return true;
    }
    return false;
}

bool u2f_set_ep_rp_list(const char *list) {
    // The switch belongs to the list it was given for.
    bool ok = strlen(list) < U2F_EP_RP_LIST_SIZE && fido2_storage_set_enterprise_attestation(false);
    if (ok) {
        cdc::core::NvsScope nvs(ATTEST_NVS_NS, NVS_READWRITE);
        if (list[0] != '\0') {
            ok = nvs && nvs_set_str(nvs, ATTEST_NVS_RPS, list) == ESP_OK && nvs.commit() == ESP_OK;
        } else {
            const esp_err_t erased = nvs ? nvs_erase_key(nvs, ATTEST_NVS_RPS) : ESP_FAIL;
            ok = (erased == ESP_OK || erased == ESP_ERR_NVS_NOT_FOUND) && nvs.commit() == ESP_OK;
        }
    }
    fido2_report(FEEDBACK_OP_POLICY, ok, nullptr);
    return ok;
}

bool u2f_clear_attestation_cert(void) {
    AttestLock lock(s_attest_lock);
    nvs_handle_t nvs;
    bool ok = nvs_open(ATTEST_NVS_NS, NVS_READWRITE, &nvs) == ESP_OK;
    if (ok) {
        const esp_err_t erased = nvs_erase_key(nvs, ATTEST_NVS_CERT);
        ok = (erased == ESP_OK || erased == ESP_ERR_NVS_NOT_FOUND) && nvs_commit(nvs) == ESP_OK;
        nvs_close(nvs);
    }
    if (ok) {
        g_attest_initialized = false;
        ok = u2f_init_attestation();
    }
    fido2_report(FEEDBACK_OP_KEY_DELETE, ok, nullptr);
    return ok;
}

/**
 * \brief Signs payload using the attestation key, initializing attestation
 *        on demand if the boot-time init did not complete.
 * \param data Data to sign.
 * \param data_len Length of `data`.
 * \param signature Destination signature buffer.
 * \param sig_len Output signature length.
 * \return `true` on success, otherwise `false`.
 */
bool u2f_attestation_sign(const uint8_t *data, size_t data_len,
                          uint8_t *signature, uint8_t *sig_len) {
    if (!u2f_init_attestation()) {
        return false;
    }
    return u2f_attest_sign(data, data_len, signature, sig_len);
}

/**
 * \brief Writes a U2F status word to response buffer.
 * \param response Destination response buffer.
 * \param sw Status word.
 * \return Number of response bytes written.
 */
static uint16_t u2f_response_sw(uint8_t *response, uint16_t sw) {
    response[0] = (sw >> 8) & 0xFF;
    response[1] = sw & 0xFF;
    return 2;
}

/**
 * \brief Writes a U2F error status word to response buffer.
 * \param response Destination response buffer.
 * \param sw Status word.
 * \return Number of response bytes written.
 */
static uint16_t u2f_response_error(uint8_t *response, uint16_t sw) {
    return u2f_response_sw(response, sw);
}

/**
 * \brief Whether a response ends with SW_NO_ERROR.
 * \param response Response buffer.
 * \param len Response length.
 */
static bool u2f_response_ok(const uint8_t *response, uint16_t len) {
    return len >= U2F_SW_SIZE && cdc::core::readBe16(response + len - U2F_SW_SIZE) == U2F_SW_NO_ERROR;
}

/**
 * \brief Handles U2F `VERSION` instruction (`INS=0x03`).
 * \param response Destination response buffer.
 * \param response_max Capacity of `response`.
 * \return Number of response bytes written.
 */
static uint16_t u2f_version(uint8_t *response, uint16_t response_max) {
    const char *version = "U2F_V2";
    size_t len = strlen(version);

    if (response_max < len + 2) {
        return u2f_response_error(response, U2F_SW_WRONG_LENGTH);
    }

    memcpy(response, version, len);
    response[len] = 0x90;
    response[len + 1] = 0x00;

    LOG_I(TAG, "Version request: U2F_V2");
    return len + 2;
}

/** \brief U2F register/authenticate command helpers. */
/**
 * \brief Detects the dummy application parameter a client registers with to
 *        let the user pick the device (CTAP 2.1 10.2): 32 equal bytes.
 * \param application Pointer to the 32-byte U2F application hash.
 * \return `true` if the hash matches the repetitive dummy pattern, otherwise `false`.
 */
static bool is_dummy_application(const uint8_t *application) {
    uint8_t first = application[0];
    // Check if all 32 bytes are the same (dummy pattern)
    for (int i = 1; i < 32; i++) {
        if (application[i] != first) {
            return false;
        }
    }
    LOG_I(TAG, "Detected dummy/blink request (app=0x%02x...)", first);
    return true;
}

/** \brief Offset of the attestation certificate in a REGISTER response. */
static constexpr uint16_t U2F_REGISTER_CERT_OFFSET = 1 + U2F_EC_POINT_SIZE + 1 + U2F_KEY_HANDLE_SIZE;

/**
 * \brief Completes a REGISTER response whose certificate already sits at
 *        U2F_REGISTER_CERT_OFFSET: reserved byte, public key, key handle,
 *        attestation signature (U2F Raw Message Formats v1.2 section 4.3), SW.
 * \param challenge 32-byte challenge parameter.
 * \param application 32-byte application parameter.
 * \param key_handle Key handle, U2F_KEY_HANDLE_SIZE bytes.
 * \param pubkey Public key X || Y, 64 bytes.
 * \param cert_len Length of the certificate in the response.
 * \param response Response buffer of at least U2F_MAX_RESPONSE_SIZE bytes.
 * \return Response length, 0 when the attestation signature failed.
 */
static uint16_t u2f_register_respond(const uint8_t *challenge, const uint8_t *application,
                                     const uint8_t *key_handle, const uint8_t *pubkey,
                                     uint16_t cert_len, uint8_t *response) {
    uint16_t offset = 0;
    response[offset++] = U2F_REGISTER_ID;
    response[offset++] = EC_POINT_UNCOMPRESSED;
    memcpy(response + offset, pubkey, U2F_EC_POINT_SIZE - 1);
    offset += U2F_EC_POINT_SIZE - 1;
    response[offset++] = U2F_KEY_HANDLE_SIZE;
    memcpy(response + offset, key_handle, U2F_KEY_HANDLE_SIZE);
    offset = static_cast<uint16_t>(U2F_REGISTER_CERT_OFFSET + cert_len);

    // Signed by the attestation key: 0x00 || application || challenge || key handle || public key
    uint8_t to_sign[1 + U2F_APPLICATION_SIZE + U2F_CHALLENGE_SIZE + U2F_KEY_HANDLE_SIZE + U2F_EC_POINT_SIZE];
    size_t to_sign_len = 0;
    to_sign[to_sign_len++] = 0x00;
    memcpy(to_sign + to_sign_len, application, U2F_APPLICATION_SIZE);
    to_sign_len += U2F_APPLICATION_SIZE;
    memcpy(to_sign + to_sign_len, challenge, U2F_CHALLENGE_SIZE);
    to_sign_len += U2F_CHALLENGE_SIZE;
    memcpy(to_sign + to_sign_len, key_handle, U2F_KEY_HANDLE_SIZE);
    to_sign_len += U2F_KEY_HANDLE_SIZE;
    to_sign[to_sign_len++] = EC_POINT_UNCOMPRESSED;
    memcpy(to_sign + to_sign_len, pubkey, U2F_EC_POINT_SIZE - 1);
    to_sign_len += U2F_EC_POINT_SIZE - 1;

    uint8_t sig_len = 0;
    if (!u2f_attest_sign(to_sign, to_sign_len, response + offset, &sig_len)) {
        return 0;
    }
    offset += sig_len;
    return static_cast<uint16_t>(offset + u2f_response_sw(response + offset, U2F_SW_NO_ERROR));
}

/**
 * \brief REGISTER from the presence prompt on: a dummy application gets a
 *        response for a random key that is not stored, any other a new credential.
 * \param challenge 32-byte challenge parameter.
 * \param application 32-byte application hash parameter.
 * \param rp_id Name of the registration on the prompt and in the credential.
 * \param is_dummy The application is the device-selection dummy.
 * \param cert_len Length of the certificate already in the response.
 * \param response Response buffer of at least U2F_MAX_RESPONSE_SIZE bytes.
 * \return Number of response bytes written.
 */
static uint16_t u2f_register_with_presence(const uint8_t *challenge, const uint8_t *application,
                                           const char *rp_id, bool is_dummy, uint16_t cert_len,
                                           uint8_t *response) {
    fido2_user_presence_result_t up_result = fido2_request_user_presence(
        rp_id, is_dummy ? FIDO2_ACTION_SELECT : FIDO2_ACTION_REGISTER, NULL, false);
    if (up_result != FIDO2_UP_APPROVED) {
        LOG_I(TAG, "User presence denied");
        return u2f_response_error(response, U2F_SW_CONDITIONS_NOT_SATISFIED);
    }

    uint8_t cred_id[U2F_KEY_HANDLE_SIZE];
    uint8_t pubkey[U2F_EC_POINT_SIZE - 1];  // X || Y (no uncompressed prefix)

    if (is_dummy) {
        auto* se = cdc::hal::getSecureElementInstance();
        if (!se || !se->getRandom(cred_id, sizeof(cred_id)) || !se->getRandom(pubkey, sizeof(pubkey))) {
            LOG_E(TAG, "Failed to get random for dummy response");
            return u2f_response_error(response, U2F_SW_WTF);
        }
        const uint16_t len = u2f_register_respond(challenge, application, cred_id, pubkey, cert_len, response);
        LOG_I(TAG, "Dummy response complete, len=%u", len);
        return len ? len : u2f_response_error(response, U2F_SW_WTF);
    }

    uint8_t slot = 0;
    const uint8_t user_id[1] = {0};
    if (!fido2_storage_create_credential(rp_id, application, user_id, sizeof(user_id), "U2F", nullptr,
                                         false, 0, CDC_CURVE_P256, &slot, cred_id, pubkey)) {
        LOG_E(TAG, "Failed to create credential");
        return u2f_response_error(response, U2F_SW_WTF);
    }
    LOG_I(TAG, "Created credential in slot %d", slot);

    const uint16_t len = u2f_register_respond(challenge, application, cred_id, pubkey, cert_len, response);
    if (len == 0) {
        LOG_E(TAG, "Attestation signing failed");
        if (!fido2_storage_delete_credential(slot)) {
            LOG_E(TAG, "Credential in slot %d not rolled back", slot);
        }
        return u2f_response_error(response, U2F_SW_WTF);
    }
    LOG_I(TAG, "Register complete, response len=%u", len);
    return len;
}

/**
 * \brief Handles U2F `REGISTER` instruction (`INS=0x01`).
 *
 * The attestation certificate is placed before the prompt, so the user is
 * never asked for a registration that cannot be answered. A dummy application
 * (device selection) gets a valid response for a random key that is not
 * stored. Internal failures answer SW 6F00.
 *
 * \param challenge 32-byte challenge parameter.
 * \param application 32-byte application hash parameter.
 * \param response Destination response buffer.
 * \param response_max Capacity of `response`.
 * \return Number of response bytes written.
 */
static uint16_t u2f_register(const uint8_t *challenge, const uint8_t *application,
                              uint8_t *response, uint16_t response_max) {
    LOG_I(TAG, "Register request");

    uint16_t cert_len = 0;
    if (response_max < U2F_MAX_RESPONSE_SIZE ||
        !u2f_get_attestation_cert(response + U2F_REGISTER_CERT_OFFSET, U2F_MAX_ATT_CERT_SIZE, &cert_len)) {
        LOG_E(TAG, "Attestation not available");
        return u2f_response_error(response, U2F_SW_WTF);
    }

    // The prompt names the registration by the first application bytes.
    char rp_id[16];
    snprintf(rp_id, sizeof(rp_id), "U2F:%02x%02x%02x%02x",
             application[0], application[1], application[2], application[3]);

    // A dummy application only selects the device: no registration to report.
    const bool is_dummy = is_dummy_application(application);
    const uint16_t len = u2f_register_with_presence(challenge, application, rp_id, is_dummy, cert_len, response);
    if (!is_dummy) fido2_report(FEEDBACK_OP_REGISTER, u2f_response_ok(response, len), rp_id);
    return len;
}

/**
 * \brief AUTHENTICATE from the presence prompt on: counter, signature, response.
 * \param slot Credential slot of the key handle.
 * \param cred Credential of the key handle.
 * \param challenge 32-byte challenge parameter.
 * \param application 32-byte application hash parameter.
 * \param response Destination response buffer.
 * \param response_max Capacity of `response`.
 * \return Number of response bytes written.
 */
static uint16_t u2f_authenticate_with_presence(uint8_t slot, const fido2_credential_info_t *cred,
                                               const uint8_t *challenge, const uint8_t *application,
                                               uint8_t *response, uint16_t response_max) {
    fido2_user_presence_result_t up_result = fido2_request_user_presence(
        cred->rp_id, FIDO2_ACTION_AUTHENTICATE, cred->user_name, false);
    if (up_result != FIDO2_UP_APPROVED) {
        LOG_I(TAG, "User presence denied");
        return u2f_response_error(response, U2F_SW_CONDITIONS_NOT_SATISFIED);
    }

    // Increment counter
    uint32_t counter = fido2_storage_increment_sign_count(slot);
    if (counter == 0) {
        return u2f_response_error(response, U2F_SW_WTF);
    }

    // Build authentication response:
    // userPresence (1) || counter (4) || signature
    uint16_t offset = 0;

    // User presence flag
    response[offset++] = 0x01;  // UP=1

    // Counter (big-endian)
    cdc::core::writeBe32(&response[offset], counter);
    offset += 4;

    // Build data to sign: appParam || userPresence || counter || challenge
    uint8_t to_sign[32 + 1 + 4 + 32];
    size_t to_sign_len = 0;

    memcpy(to_sign + to_sign_len, application, 32);
    to_sign_len += 32;
    to_sign[to_sign_len++] = 0x01;  // User presence
    cdc::core::writeBe32(&to_sign[to_sign_len], counter);
    to_sign_len += 4;
    memcpy(to_sign + to_sign_len, challenge, 32);
    to_sign_len += 32;

    // Sign with TROPIC01
    uint8_t signature[U2F_MAX_EC_SIG_SIZE];
    uint8_t sig_len = 0;

    if (!fido2_storage_sign(slot, to_sign, to_sign_len, signature, &sig_len)) {
        LOG_E(TAG, "Signing failed");
        return u2f_response_error(response, U2F_SW_WTF);
    }
    if (offset + sig_len + U2F_SW_SIZE > response_max) {
        return u2f_response_error(response, U2F_SW_WTF);
    }

    memcpy(response + offset, signature, sig_len);
    offset += sig_len;

    // Status word
    response[offset++] = 0x90;
    response[offset++] = 0x00;

    LOG_I(TAG, "Authenticate complete, counter=%u, response len=%u", counter, offset);
    return offset;
}

/**
 * \brief Handles U2F `AUTHENTICATE` instruction (`INS=0x02`).
 * \param p1 U2F authenticate control byte.
 * \param challenge 32-byte challenge parameter.
 * \param application 32-byte application hash parameter.
 * \param key_handle Key-handle bytes.
 * \param key_handle_len Length of `key_handle`.
 * \param response Destination response buffer.
 * \param response_max Capacity of `response`.
 * \return Number of response bytes written.
 */
static uint16_t u2f_authenticate(uint8_t p1, const uint8_t *challenge,
                                  const uint8_t *application,
                                  const uint8_t *key_handle, uint8_t key_handle_len,
                                  uint8_t *response, uint16_t response_max) {
    LOG_I(TAG, "Authenticate request, p1=0x%02X, kh_len=%d", p1, key_handle_len);

    if (key_handle_len != U2F_KEY_HANDLE_SIZE) {
        LOG_W(TAG, "Invalid key handle length: %d", key_handle_len);
        return u2f_response_error(response, U2F_SW_WRONG_DATA);
    }

    // Find credential by key handle
    int8_t slot = fido2_storage_find_slot_by_cred_id(key_handle, key_handle_len);
    if (slot < 0) {
        LOG_W(TAG, "Key handle not found");
        return u2f_response_error(response, U2F_SW_WRONG_DATA);
    }

    // Verify RP ID hash matches
    fido2_credential_info_t cred;
    if (!fido2_storage_get_credential(slot, &cred)) {
        LOG_E(TAG, "Failed to get credential info");
        return u2f_response_error(response, U2F_SW_WTF);
    }

    if (memcmp(cred.rp_id_hash, application, 32) != 0) {
        LOG_W(TAG, "Application hash mismatch");
        return u2f_response_error(response, U2F_SW_WRONG_DATA);
    }

    // U2F signs with P-256 only and cannot verify the user: an Ed25519 credential
    // and one with credProtect userVerificationRequired are no U2F key handles.
    if (cred.curve != CDC_CURVE_P256 || cred.cred_protect >= FIDO2_CRED_PROTECT_UV_REQUIRED) {
        LOG_W(TAG, "Credential not usable over U2F");
        return u2f_response_error(response, U2F_SW_WRONG_DATA);
    }

    // Check-only mode - just verify key handle is valid
    if (p1 == U2F_AUTH_CHECK_ONLY) {
        LOG_I(TAG, "Check-only: key handle valid");
        return u2f_response_error(response, U2F_SW_CONDITIONS_NOT_SATISFIED);
    }

    // Every signing mode requires user presence; dont-enforce (0x08) is
    // refused because the response always asserts UP=1.
    if (p1 != U2F_AUTH_ENFORCE) {
        LOG_W(TAG, "Unsupported authenticate mode P1=0x%02X", p1);
        return u2f_response_error(response, U2F_SW_WRONG_DATA);
    }
    const uint16_t len = u2f_authenticate_with_presence(static_cast<uint8_t>(slot), &cred, challenge,
                                                        application, response, response_max);
    fido2_report(FEEDBACK_OP_AUTHENTICATE, u2f_response_ok(response, len), cred.rp_id);
    return len;
}

/**
 * \brief Locates the request data of a U2F APDU (Raw Message Formats v1.2
 *        section 3.1): short (`Lc` 1..255) or extended (`00 Lc1 Lc2`) encoding,
 *        each with an optional `Le`; an APDU without `Lc` carries no data.
 * \param body Bytes after CLA INS P1 P2.
 * \param body_len Length of `body`.
 * \param data Output: request data, `nullptr` when there is none.
 * \param data_len Output: request data length.
 * \return `false` when `Lc` and `Le` do not add up to the APDU length.
 */
static bool u2f_apdu_data(const uint8_t *body, uint16_t body_len,
                          const uint8_t **data, uint32_t *data_len) {
    *data = nullptr;
    *data_len = 0;
    if (body_len <= 1) return true;                                // no Lc; short Le only
    if (body[0] != 0x00) {                                         // short Lc
        *data = body + 1;
        *data_len = body[0];
        return body_len == 1 + *data_len || body_len == 2 + *data_len;
    }
    if (body_len == 3) return true;                                // extended Le only
    if (body_len < 3) return false;
    *data = body + 3;
    *data_len = (static_cast<uint32_t>(body[1]) << 8) | body[2];   // extended Lc
    return body_len == 3 + *data_len || body_len == 5 + *data_len;
}

/**
 * \brief Parses U2F APDU and dispatches to instruction handlers.
 *
 * While alwaysUv is enabled U2F is disabled (CTAP 2.1 7.2.4): REGISTER and
 * AUTHENTICATE answer SW_COMMAND_NOT_ALLOWED.
 *
 * \param apdu Input APDU bytes.
 * \param apdu_len Length of `apdu`.
 * \param response Destination response buffer.
 * \param response_max Capacity of `response`.
 * \return Number of response bytes written.
 */
uint16_t u2f_process_apdu(const uint8_t *apdu, uint16_t apdu_len,
                          uint8_t *response, uint16_t response_max) {
    if (apdu_len < 4) {
        LOG_W(TAG, "APDU too short: %d", apdu_len);
        return u2f_response_error(response, U2F_SW_WRONG_LENGTH);
    }

    uint8_t cla = apdu[0];
    uint8_t ins = apdu[1];
    uint8_t p1 = apdu[2];
    uint8_t p2 = apdu[3];

    // Only support CLA=0x00
    if (cla != 0x00) {
        LOG_W(TAG, "Unsupported CLA: 0x%02X", cla);
        return u2f_response_error(response, U2F_SW_CLA_NOT_SUPPORTED);
    }

    LOG_I(TAG, "APDU: CLA=0x%02X INS=0x%02X P1=0x%02X P2=0x%02X len=%d",
          cla, ins, p1, p2, apdu_len);

    const uint8_t *data = nullptr;
    uint32_t data_len = 0;
    const bool length_ok = u2f_apdu_data(apdu + 4, static_cast<uint16_t>(apdu_len - 4), &data, &data_len);

    if ((ins == U2F_INS_REGISTER || ins == U2F_INS_AUTHENTICATE) && fido2_storage_get_always_uv()) {
        LOG_W(TAG, "U2F disabled while alwaysUv is on");
        return u2f_response_error(response, U2F_SW_COMMAND_NOT_ALLOWED);
    }

    switch (ins) {
        case U2F_INS_VERSION:
            if (!length_ok || data_len != 0) {
                return u2f_response_error(response, U2F_SW_WRONG_LENGTH);
            }
            return u2f_version(response, response_max);

        case U2F_INS_REGISTER:
            if (!length_ok || data_len != U2F_CHALLENGE_SIZE + U2F_APPLICATION_SIZE) {
                LOG_W(TAG, "Register: data length %u", data_len);
                return u2f_response_error(response, U2F_SW_WRONG_LENGTH);
            }
            return u2f_register(data, data + U2F_CHALLENGE_SIZE,
                               response, response_max);

        case U2F_INS_AUTHENTICATE:
            if (!length_ok || data_len < U2F_CHALLENGE_SIZE + U2F_APPLICATION_SIZE + 1 ||
                data_len != U2F_CHALLENGE_SIZE + U2F_APPLICATION_SIZE + 1u +
                                data[U2F_CHALLENGE_SIZE + U2F_APPLICATION_SIZE]) {
                LOG_W(TAG, "Authenticate: data length %u", data_len);
                return u2f_response_error(response, U2F_SW_WRONG_LENGTH);
            }
            return u2f_authenticate(p1, data, data + U2F_CHALLENGE_SIZE,
                                    data + U2F_CHALLENGE_SIZE + U2F_APPLICATION_SIZE + 1,
                                    data[U2F_CHALLENGE_SIZE + U2F_APPLICATION_SIZE],
                                    response, response_max);

        default:
            LOG_W(TAG, "Unsupported INS: 0x%02X", ins);
            return u2f_response_error(response, U2F_SW_INS_NOT_SUPPORTED);
    }
}
