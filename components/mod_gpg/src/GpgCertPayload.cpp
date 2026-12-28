/**
 * \file
 * \brief (De)serialisation of a badge-to-badge certification return message.
 */

#include "mod_gpg/GpgCertPayload.h"
#include "mod_gpg/gpg.h"
#include "mod_gpg/openpgp/constants.h"
#include "openpgp/xsig.h"

#include <cstdio>
#include <cstring>
#include <ctime>

namespace cdc::mod_gpg {

/// Offset of the public-key algorithm in a V4 Signature Packet body.
static constexpr size_t kSigPktAlgoOffset = 2;

static bool isRsaCert(const uint8_t* sig_pkt, size_t sig_len) {
    return sig_len > kSigPktAlgoOffset && sig_pkt[kSigPktAlgoOffset] == OPENPGP_ALGO_RSA;
}

/// Writes `len` bytes as hex digits with a NUL.
static void writeHex(const uint8_t* data, size_t len, char* out) {
    for (size_t i = 0; i < len; ++i) std::snprintf(out + 2 * i, 3, "%02X", data[i]);
}

void gpgKeyIdText(const uint8_t fp_v4[20], char out[kGpgKeyIdTextLen]) {
    out[0] = '0';
    out[1] = 'x';
    writeHex(fp_v4 + 12, 8, out + 2);
}

IssuerName gpgIssuerName(const gpg_self_cert_t& cert) {
    if (!isRsaCert(cert.sig_pkt, cert.sig_pkt_len)) return IssuerName::RECEIVED;
    char key_id[kGpgKeyIdTextLen];
    gpgKeyIdText(cert.issuer_fp_v4, key_id);
    return std::strncmp(cert.issuer_uid, key_id, sizeof(cert.issuer_uid)) == 0 ? IssuerName::NONE
                                                                               : IssuerName::CLAIMED;
}

void gpgIssuerLabel(const gpg_self_cert_t& cert, const char* mark, char* out, size_t out_size) {
    if (gpgIssuerName(cert) == IssuerName::RECEIVED) {
        std::snprintf(out, out_size, "%s", cert.issuer_uid);
    } else {
        std::snprintf(out, out_size, "[%s] %s", mark, cert.issuer_uid);
    }
}

void gpgIssuerDetail(const gpg_self_cert_t& cert, const char* mark, const char* fp_label,
                     const char* name_label, char* out, size_t out_size) {
    char fp[2 * sizeof(cert.issuer_fp_v4) + 1];
    writeHex(cert.issuer_fp_v4, sizeof(cert.issuer_fp_v4), fp);
    if (gpgIssuerName(cert) == IssuerName::RECEIVED) {
        std::snprintf(out, out_size, "%s\n%s: %s", cert.issuer_uid, fp_label, fp);
    } else {
        std::snprintf(out, out_size, "%s\n%s: %s\n%s: %s", mark, fp_label, fp, name_label, cert.issuer_uid);
    }
}

size_t gpgBuildCertPayload(const gpg_recv_key_t& signed_key,
                           uint8_t* out, size_t out_size) {
    if (!out || signed_key.sig_len == 0) return 0;

    gpg_status_t status = {};
    if (!gpg_get_status(&status)) return 0;

    const size_t uid_len = strnlen(status.user_id, sizeof(status.user_id));
    const size_t header = 20 + 20 + 1 + uid_len + 2;
    if (header > out_size) return 0;
    const size_t sig_len = buildCertSigPacket(signed_key, out + header, out_size - header);
    if (sig_len == 0) return 0;

    size_t off = 0;
    std::memcpy(out + off, signed_key.fingerprint_v4, 20);
    off += 20;
    std::memcpy(out + off, status.fingerprint, 20);
    off += 20;
    out[off++] = static_cast<uint8_t>(uid_len);
    std::memcpy(out + off, status.user_id, uid_len);
    off += uid_len;
    out[off++] = (sig_len >> 8) & 0xFF;
    out[off++] = sig_len & 0xFF;
    off += sig_len;
    if (isRsaCert(out + header, sig_len)) {
        if (off + 2 > out_size) return 0;
        const size_t key_len = buildOwnRsaKeyBody(out + off + 2, out_size - off - 2);
        if (key_len == 0) return 0;
        out[off++] = (key_len >> 8) & 0xFF;
        out[off++] = key_len & 0xFF;
        off += key_len;
    }
    return off;
}

bool gpgParseCertPayload(const uint8_t* data, size_t len,
                         gpg_self_cert_t* out, uint8_t out_target_fp[20],
                         gpg_issuer_key_t* out_issuer_key) {
    if (!data || !out || !out_target_fp || !out_issuer_key) return false;
    if (len < kGpgCertPayloadMin) return false;

    std::memset(out, 0, sizeof(*out));
    *out_issuer_key = {};

    size_t off = 0;
    std::memcpy(out_target_fp, data + off, 20);
    off += 20;
    std::memcpy(out->issuer_fp_v4, data + off, 20);
    off += 20;

    const uint8_t uid_len = data[off++];
    if (uid_len > 63 || off + uid_len + 2 > len) return false;
    std::memcpy(out->issuer_uid, data + off, uid_len);
    out->issuer_uid[uid_len] = '\0';
    off += uid_len;

    const uint16_t sig_len = (static_cast<uint16_t>(data[off]) << 8) | data[off + 1];
    off += 2;
    if (sig_len == 0 || sig_len > kGpgSelfCertSigMax) return false;
    if (sig_len > len - off) return false;
    std::memcpy(out->sig_pkt, data + off, sig_len);
    out->sig_pkt_len = sig_len;
    off += sig_len;
    if (isRsaCert(out->sig_pkt, sig_len)) {
        if (len - off < 2) return false;
        out_issuer_key->len = (static_cast<size_t>(data[off]) << 8) | data[off + 1];
        off += 2;
        if (out_issuer_key->len == 0 || out_issuer_key->len > kGpgRsaKeyBodyMax ||
            out_issuer_key->len > len - off) {
            return false;
        }
        out_issuer_key->body = data + off;
        off += out_issuer_key->len;
    }
    if (off != len) return false;

    out->received_at = static_cast<uint32_t>(std::time(nullptr));
    return true;
}

} // namespace cdc::mod_gpg
