/**
 * \file
 * \brief hmac-secret / hmac-secret-mc input parsing and authData extension
 *        output encoding (CTAP 2.1 12.5, CTAP 2.2 12.8).
 */

#include "mod_fido2/CtapExtensions.h"

#include <cstring>

namespace cdc::mod_fido2 {

/** \brief hmac-secret input map keys (CTAP 2.1 12.5). */
enum : uint64_t {
    kHmacSecretKeyAgreement = 0x01,
    kHmacSecretSaltEnc = 0x02,
    kHmacSecretSaltAuth = 0x03,
    kHmacSecretProtocol = 0x04,
};

bool hmacSecretParse(cbor_reader_t *r, HmacSecretInput *in) {
    std::memset(in, 0, sizeof(*in));
    in->protocol = PIN_PROTOCOL_ONE;
    const int count = cbor_read_map(r);
    if (count < 0) return false;
    for (int i = 0; i < count; i++) {
        uint64_t key;
        if (!cbor_read_uint(r, &key)) return false;
        bool ok;
        switch (key) {
            case kHmacSecretKeyAgreement:
                ok = in->has_key = cbor_read_cose_key_agreement(r, in->key_x, in->key_y, &in->key_valid);
                break;
            case kHmacSecretSaltEnc:
                ok = in->has_salt_enc = cbor_read_bytes(r, in->salt_enc, sizeof(in->salt_enc), &in->salt_enc_len);
                break;
            case kHmacSecretSaltAuth:
                ok = in->has_salt_auth = cbor_read_bytes(r, in->salt_auth, sizeof(in->salt_auth), &in->salt_auth_len);
                break;
            case kHmacSecretProtocol:
                ok = cbor_read_uint(r, &in->protocol);
                break;
            default:
                ok = cbor_skip_item(r);
                break;
        }
        if (!ok) return false;
    }
    return !cbor_reader_error(r);
}

uint8_t hmacSecretCheck(const HmacSecretInput &in) {
    if (!in.has_key || !in.has_salt_enc || !in.has_salt_auth) return CTAP2_ERR_MISSING_PARAMETER;
    if (in.protocol != PIN_PROTOCOL_ONE && in.protocol != PIN_PROTOCOL_TWO) return CTAP1_ERR_INVALID_PARAMETER;
    return CTAP2_OK;
}

size_t hmacSecretSaltsLen(uint64_t protocol, size_t salt_enc_len) {
    const size_t iv = (protocol == PIN_PROTOCOL_TWO) ? PIN_IV_SIZE : 0;
    if (salt_enc_len < iv) return 0;
    const size_t len = salt_enc_len - iv;
    return (len == kHmacSecretSaltLen || len == kHmacSecretSaltsMax) ? len : 0;
}

size_t encodeExtensionOutputs(const ExtensionOutputs &ext, uint8_t *out, size_t out_size) {
    const bool hmac_secret = ext.hmac_secret_created || ext.hmac_secret != nullptr;
    const size_t entries = (ext.cred_protect != 0) + hmac_secret + (ext.min_pin_length != 0) +
                           (ext.hmac_secret_mc != nullptr);
    if (entries == 0) return 0;

    cbor_writer_t w;
    cbor_writer_init(&w, out, out_size);
    cbor_encode_map(&w, entries);
    if (ext.cred_protect != 0) {
        cbor_encode_text(&w, "credProtect");
        cbor_encode_uint(&w, ext.cred_protect);
    }
    if (hmac_secret) {
        cbor_encode_text(&w, "hmac-secret");
        if (ext.hmac_secret) {
            cbor_encode_bytes(&w, ext.hmac_secret, ext.hmac_secret_len);
        } else {
            cbor_encode_bool(&w, true);
        }
    }
    if (ext.min_pin_length != 0) {
        cbor_encode_text(&w, "minPinLength");
        cbor_encode_uint(&w, ext.min_pin_length);
    }
    if (ext.hmac_secret_mc) {
        cbor_encode_text(&w, "hmac-secret-mc");
        cbor_encode_bytes(&w, ext.hmac_secret_mc, ext.hmac_secret_mc_len);
    }
    return cbor_writer_error(&w) ? 0 : cbor_writer_length(&w);
}

}  // namespace cdc::mod_fido2
