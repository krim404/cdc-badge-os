#include "xsig.h"
#include "crc24.h"
#include "fingerprint.h"
#include "mod_gpg/gpg.h"
#include "mod_gpg/GpgStorage.h"
#include "mod_gpg/GpgSelfCertStore.h"
#include "mod_gpg/openpgp/constants.h"
#include "mod_gpg/openpgp/openpgp.h"
#include "cdc_hal/ISecureElement.h"
#include "cdc_core/Raii.h"
#include "cdc_log.h"

#include <mbedtls/base64.h>
#include <mbedtls/ecdsa.h>
#include <mbedtls/sha256.h>
#include <sodium/crypto_sign_ed25519.h>

#include <algorithm>
#include <cstdio>
#include <cstring>

namespace cdc::mod_gpg {

namespace {

constexpr const char* TAG = "GPG_XSIG";

static const uint8_t kOidEd25519[] = {0x09, 0x2B, 0x06, 0x01, 0x04, 0x01,
                                      0xDA, 0x47, 0x0F, 0x01};
static const uint8_t kOidP256[]    = {0x08, 0x2A, 0x86, 0x48, 0xCE, 0x3D,
                                      0x03, 0x01, 0x07};

constexpr uint8_t kHashAlgoSha256 = 0x08;
constexpr uint8_t kSigTypeGenericCert = 0x10;
constexpr uint8_t kSigTypePositiveCert = 0x13;
constexpr uint8_t kSigTypeSubkeyBinding = 0x18;
constexpr uint8_t kSubpktTypeSigCreated = 0x02;
constexpr uint8_t kSubpktTypeIssuerKeyId = 0x10;
constexpr uint8_t kSubpktTypeKeyFlags = 0x1B;
constexpr uint8_t kKeyFlagEncrypt = 0x0C;      // encrypt communications + storage
constexpr uint8_t kKeyFlagCertifySign = 0x03;  // certify other keys + sign data
/// Hashed area of a UID certification: creation time (6), key flags (3).
constexpr size_t kCertHashedSubsMax = 9;
/// Length of an R or S value of the supported curves.
constexpr size_t kSigScalarSize = 32;

/// \return true if the first `n` bytes of `p` are all zero.
bool isAllZero(const uint8_t* p, size_t n)
{
    for (size_t i = 0; i < n; ++i) {
        if (p[i] != 0) return false;
    }
    return true;
}

/// Build the RFC 4880 Public Key Packet body for the given key.
/// \return body length, 0 on error.
size_t buildPubkeyBody(const gpg_recv_key_t& key, uint8_t* out, size_t out_size)
{
    if (!out) return 0;
    const bool is_ed25519 = (key.curve == CDC_CURVE_ED25519);
    if (is_ed25519 && key.pubkey_len < ED25519_PUBKEY_SIZE) return 0;
    if (!is_ed25519 && key.pubkey_len < 64) return 0;

    const uint8_t  algo    = is_ed25519 ? OPENPGP_ALGO_EDDSA : OPENPGP_ALGO_ECDSA;
    const uint8_t* oid     = is_ed25519 ? kOidEd25519 : kOidP256;
    const size_t   oid_len = is_ed25519 ? sizeof(kOidEd25519) : sizeof(kOidP256);

    uint8_t mpi[MPI_FULL_SIZE_P256];
    size_t  mpi_len;
    if (is_ed25519) {
        // EdDSA point in OpenPGP native format: 0x40 prefix + 32-byte point,
        // encoded as a 263-bit MPI (RFC 9580 / 4880-bis).
        uint16_t bits = 263;
        mpi[0] = static_cast<uint8_t>((bits >> 8) & 0xFF);
        mpi[1] = static_cast<uint8_t>(bits & 0xFF);
        mpi[MPI_HEADER_SIZE] = 0x40;
        std::memcpy(mpi + MPI_HEADER_SIZE + 1, key.pubkey, ED25519_PUBKEY_SIZE);
        mpi_len = MPI_HEADER_SIZE + 1 + ED25519_PUBKEY_SIZE;
    } else {
        uint16_t bits = P256_PUBKEY_BITS;
        mpi[0] = static_cast<uint8_t>((bits >> 8) & 0xFF);
        mpi[1] = static_cast<uint8_t>(bits & 0xFF);
        mpi[MPI_HEADER_SIZE] = 0x04;
        std::memcpy(mpi + MPI_HEADER_SIZE + 1, key.pubkey, 64);
        mpi_len = MPI_FULL_SIZE_P256;
    }

    const size_t total = 1 + 4 + 1 + oid_len + mpi_len;
    if (total > out_size) return 0;

    size_t off = 0;
    out[off++] = 0x04;
    out[off++] = (key.created_at >> 24) & 0xFF;
    out[off++] = (key.created_at >> 16) & 0xFF;
    out[off++] = (key.created_at >> 8) & 0xFF;
    out[off++] = key.created_at & 0xFF;
    out[off++] = algo;
    std::memcpy(out + off, oid, oid_len);
    off += oid_len;
    std::memcpy(out + off, mpi, mpi_len);
    off += mpi_len;
    return off;
}

/// Write the hashed area of a UID certification: the signature creation
/// time, and for a self-signature the key flags certify + sign.
/// \return length, at most kCertHashedSubsMax.
size_t buildCertHashedSubpackets(uint32_t sig_creation_time, bool self_sig,
                                 uint8_t out[kCertHashedSubsMax])
{
    size_t off = 0;
    out[off++] = 5;
    out[off++] = kSubpktTypeSigCreated;
    out[off++] = (sig_creation_time >> 24) & 0xFF;
    out[off++] = (sig_creation_time >> 16) & 0xFF;
    out[off++] = (sig_creation_time >> 8) & 0xFF;
    out[off++] = sig_creation_time & 0xFF;
    if (self_sig) {
        out[off++] = 2;
        out[off++] = kSubpktTypeKeyFlags;
        out[off++] = kKeyFlagCertifySign;
    }
    return off;
}

/// Write the unhashed area: the issuer key id (last 8 bytes of the signer's
/// V4 fingerprint). \return length, 0 on overflow.
size_t buildIssuerSubpackets(const uint8_t signer_fp[20], uint8_t* out, size_t out_size)
{
    if (!out || out_size < 10) return 0;
    out[0] = 9;
    out[1] = kSubpktTypeIssuerKeyId;
    std::memcpy(out + 2, signer_fp + 12, 8);
    return 10;
}

/// SHA-256 over a UID certification input (RFC 4880 5.2.4, types 0x10-0x13):
/// 0x99||key || 0xB4||uid || sig-data-header || hashed-subs || trailer.
void hashUidCertification(const uint8_t* pk_body, size_t pk_body_len,
                          const char* user_id, size_t uid_len,
                          uint8_t sig_type, uint8_t sig_algo,
                          const uint8_t* hashed_subs, size_t hashed_subs_len,
                          uint8_t out_hash[32])
{
    const uint8_t pk_prefix[3] = {
        0x99,
        static_cast<uint8_t>((pk_body_len >> 8) & 0xFF),
        static_cast<uint8_t>(pk_body_len & 0xFF),
    };
    const uint8_t uid_prefix[5] = {
        0xB4,
        static_cast<uint8_t>((uid_len >> 24) & 0xFF),
        static_cast<uint8_t>((uid_len >> 16) & 0xFF),
        static_cast<uint8_t>((uid_len >> 8)  & 0xFF),
        static_cast<uint8_t>(uid_len & 0xFF),
    };
    const uint8_t sig_data_header[6] = {
        0x04, sig_type, sig_algo, kHashAlgoSha256,
        static_cast<uint8_t>((hashed_subs_len >> 8) & 0xFF),
        static_cast<uint8_t>(hashed_subs_len & 0xFF),
    };
    const size_t sig_data_total = sizeof(sig_data_header) + hashed_subs_len;
    const uint8_t trailer[6] = {
        0x04, 0xFF,
        static_cast<uint8_t>((sig_data_total >> 24) & 0xFF),
        static_cast<uint8_t>((sig_data_total >> 16) & 0xFF),
        static_cast<uint8_t>((sig_data_total >> 8)  & 0xFF),
        static_cast<uint8_t>(sig_data_total & 0xFF),
    };

    mbedtls_sha256_context ctx;
    mbedtls_sha256_init(&ctx);
    mbedtls_sha256_starts(&ctx, 0);
    mbedtls_sha256_update(&ctx, pk_prefix, sizeof(pk_prefix));
    mbedtls_sha256_update(&ctx, pk_body, pk_body_len);
    mbedtls_sha256_update(&ctx, uid_prefix, sizeof(uid_prefix));
    mbedtls_sha256_update(&ctx, reinterpret_cast<const uint8_t*>(user_id), uid_len);
    mbedtls_sha256_update(&ctx, sig_data_header, sizeof(sig_data_header));
    mbedtls_sha256_update(&ctx, hashed_subs, hashed_subs_len);
    mbedtls_sha256_update(&ctx, trailer, sizeof(trailer));
    mbedtls_sha256_finish(&ctx, out_hash);
    mbedtls_sha256_free(&ctx);
}

/// RFC 4880 new-format packet length encoding (5-byte form for simplicity).
size_t writeNewFormatLength(uint8_t* out, size_t len)
{
    out[0] = 0xFF;
    out[1] = (len >> 24) & 0xFF;
    out[2] = (len >> 16) & 0xFF;
    out[3] = (len >> 8)  & 0xFF;
    out[4] = len & 0xFF;
    return 5;
}

/// Encode one MPI: 2-byte big-endian bit count + raw bytes (leading zeros
/// stripped). The bit count is exact: it starts at the highest set bit.
size_t writeMpi(const uint8_t* data, size_t len, uint8_t* out, size_t out_size)
{
    // Skip leading zero bytes to find the real bit length.
    size_t start = 0;
    while (start < len && data[start] == 0) ++start;
    const size_t real_len = len - start;
    if (real_len == 0) {
        if (out_size < 2) return 0;
        out[0] = 0;
        out[1] = 0;
        return 2;
    }
    if (out_size < 2 + real_len) return 0;

    uint16_t bits = static_cast<uint16_t>(real_len) * 8;
    uint8_t  high = data[start];
    for (int b = 7; b >= 0; --b) {
        if (high & (1u << b)) break;
        --bits;
    }
    out[0] = (bits >> 8) & 0xFF;
    out[1] = bits & 0xFF;
    std::memcpy(out + 2, data + start, real_len);
    return 2 + real_len;
}

/// Run base64 + line wrap at kGpgArmorLineChars chars into `out`.
/// \return written length, 0 if `out_size` cannot hold the wrapped text.
size_t armorBase64(const uint8_t* data, size_t len, char* out, size_t out_size)
{
    size_t enc_len = 0;
    if (mbedtls_base64_encode(reinterpret_cast<unsigned char*>(out), out_size,
                              &enc_len, data, len) != 0) {
        return 0;
    }
    // Insert CRLF after every line, moving the lines from the last one back.
    const size_t lines = (enc_len + kGpgArmorLineChars - 1) / kGpgArmorLineChars;
    const size_t total = enc_len + 2 * lines;
    if (total > out_size) return 0;
    for (size_t line = lines; line-- > 0;) {
        const size_t src = line * kGpgArmorLineChars;
        const size_t chunk = std::min<size_t>(kGpgArmorLineChars, enc_len - src);
        const size_t dst = src + 2 * line;
        std::memmove(out + dst, out + src, chunk);
        out[dst + chunk] = '\r';
        out[dst + chunk + 1] = '\n';
    }
    return total;
}

/// Wrap assembled binary OpenPGP packets into an ASCII-armored
/// `BEGIN/END PGP PUBLIC KEY BLOCK` with the trailing CRC-24 line.
/// \return `true` on success, `false` on buffer overflow.
bool armorBinaryBlock(const uint8_t* binary, size_t binary_off,
                      char* out, size_t out_size, size_t* out_len)
{
    const size_t begin_len = sizeof(kGpgArmorBegin) - 1;
    const size_t end_len   = sizeof(kGpgArmorEnd) - 1;

    if (gpgArmoredSize(binary_off) > out_size) return false;

    size_t off = 0;
    std::memcpy(out + off, kGpgArmorBegin, begin_len);
    off += begin_len;

    size_t body_written = armorBase64(binary, binary_off, out + off, out_size - off);
    if (body_written == 0) return false;
    off += body_written;

    // CRC24 line: "=" + 4 base64 chars + CRLF.
    uint8_t crc_bytes[3];
    uint32_t crc = crc24(binary, binary_off);
    crc_bytes[0] = (crc >> 16) & 0xFF;
    crc_bytes[1] = (crc >> 8)  & 0xFF;
    crc_bytes[2] = crc & 0xFF;

    if (off + 8 > out_size) return false;
    out[off++] = '=';
    size_t crc_len = 0;
    if (mbedtls_base64_encode(reinterpret_cast<unsigned char*>(out + off),
                              out_size - off, &crc_len,
                              crc_bytes, sizeof(crc_bytes)) != 0) {
        return false;
    }
    off += crc_len;
    out[off++] = '\r';
    out[off++] = '\n';

    if (off + end_len > out_size) return false;
    std::memcpy(out + off, kGpgArmorEnd, end_len);
    off += end_len;

    if (off < out_size) out[off] = '\0';
    *out_len = off;
    return true;
}

/// Build a Tag 2 UID certification packet body (sig type 0x10) for an arbitrary
/// signer. The signature R || S is supplied; the left-16 hash bits are recomputed
/// from the same inputs the signer hashed. `self_sig` selects the hashed area of
/// a self-signature (with key flags). \return body length, 0 on error.
size_t buildUidCertPacket(const uint8_t* pk_body, size_t pk_body_len,
                          const char* user_id, size_t uid_len,
                          uint8_t signer_curve, const uint8_t signer_fp[20],
                          uint32_t sig_created_at, bool self_sig, const uint8_t sig_rs[64],
                          uint8_t* out, size_t out_size)
{
    const uint8_t sig_algo = (signer_curve == CDC_CURVE_ED25519)
                                 ? OPENPGP_ALGO_EDDSA : OPENPGP_ALGO_ECDSA;

    uint8_t hashed_subs[kCertHashedSubsMax];
    const size_t hashed_subs_len = buildCertHashedSubpackets(sig_created_at, self_sig,
                                                             hashed_subs);
    uint8_t unhashed_subs[10];
    const size_t unhashed_subs_len = buildIssuerSubpackets(signer_fp, unhashed_subs,
                                                           sizeof(unhashed_subs));

    if (out_size < 6 + hashed_subs_len + 2 + unhashed_subs_len + 2) return 0;

    size_t off = 0;
    out[off++] = 0x04;
    out[off++] = kSigTypeGenericCert;
    out[off++] = sig_algo;
    out[off++] = kHashAlgoSha256;
    out[off++] = (hashed_subs_len >> 8) & 0xFF;
    out[off++] = hashed_subs_len & 0xFF;
    std::memcpy(out + off, hashed_subs, hashed_subs_len);
    off += hashed_subs_len;
    out[off++] = (unhashed_subs_len >> 8) & 0xFF;
    out[off++] = unhashed_subs_len & 0xFF;
    std::memcpy(out + off, unhashed_subs, unhashed_subs_len);
    off += unhashed_subs_len;

    // Left 16 bits of the signed hash: recompute the hash to obtain them.
    uint8_t hash[32];
    hashUidCertification(pk_body, pk_body_len, user_id, uid_len, kSigTypeGenericCert,
                         sig_algo, hashed_subs, hashed_subs_len, hash);
    if (off + 2 > out_size) return 0;
    out[off++] = hash[0];
    out[off++] = hash[1];

    size_t mpi_off = writeMpi(sig_rs, 32, out + off, out_size - off);
    if (mpi_off == 0) return 0;
    off += mpi_off;
    mpi_off = writeMpi(sig_rs + 32, 32, out + off, out_size - off);
    if (mpi_off == 0) return 0;
    off += mpi_off;

    return off;
}

/// Hashed subpackets for a subkey-binding signature: sig-creation-time + key
/// flags (encryption). \return total length (9 bytes).
size_t buildBindingHashedSubpackets(uint32_t sig_created_at, uint8_t* out)
{
    size_t off = 0;
    out[off++] = 5;
    out[off++] = kSubpktTypeSigCreated;
    out[off++] = (sig_created_at >> 24) & 0xFF;
    out[off++] = (sig_created_at >> 16) & 0xFF;
    out[off++] = (sig_created_at >> 8) & 0xFF;
    out[off++] = sig_created_at & 0xFF;
    out[off++] = 2;
    out[off++] = kSubpktTypeKeyFlags;
    out[off++] = kKeyFlagEncrypt;
    return off;
}

/// SHA-256 over the subkey-binding signature input (RFC 4880 5.2.4 type 0x18):
/// 0x99||primary || 0x99||subkey || sig-data-header || hashed-subs || trailer.
void hashSubkeyBinding(const uint8_t* primary_body, size_t primary_len,
                       const uint8_t* subkey_body, size_t subkey_len,
                       uint8_t sig_algo,
                       const uint8_t* hashed_subs, size_t hashed_subs_len,
                       uint8_t out_hash[32])
{
    const uint8_t sig_data_header[6] = {
        0x04, kSigTypeSubkeyBinding, sig_algo, kHashAlgoSha256,
        static_cast<uint8_t>((hashed_subs_len >> 8) & 0xFF),
        static_cast<uint8_t>(hashed_subs_len & 0xFF),
    };
    const size_t sig_data_total = sizeof(sig_data_header) + hashed_subs_len;
    const uint8_t trailer[6] = {
        0x04, 0xFF,
        static_cast<uint8_t>((sig_data_total >> 24) & 0xFF),
        static_cast<uint8_t>((sig_data_total >> 16) & 0xFF),
        static_cast<uint8_t>((sig_data_total >> 8)  & 0xFF),
        static_cast<uint8_t>(sig_data_total & 0xFF),
    };
    const uint8_t primary_prefix[3] = {
        0x99,
        static_cast<uint8_t>((primary_len >> 8) & 0xFF),
        static_cast<uint8_t>(primary_len & 0xFF),
    };
    const uint8_t subkey_prefix[3] = {
        0x99,
        static_cast<uint8_t>((subkey_len >> 8) & 0xFF),
        static_cast<uint8_t>(subkey_len & 0xFF),
    };

    mbedtls_sha256_context ctx;
    mbedtls_sha256_init(&ctx);
    mbedtls_sha256_starts(&ctx, 0);
    mbedtls_sha256_update(&ctx, primary_prefix, sizeof(primary_prefix));
    mbedtls_sha256_update(&ctx, primary_body, primary_len);
    mbedtls_sha256_update(&ctx, subkey_prefix, sizeof(subkey_prefix));
    mbedtls_sha256_update(&ctx, subkey_body, subkey_len);
    mbedtls_sha256_update(&ctx, sig_data_header, sizeof(sig_data_header));
    mbedtls_sha256_update(&ctx, hashed_subs, hashed_subs_len);
    mbedtls_sha256_update(&ctx, trailer, sizeof(trailer));
    mbedtls_sha256_finish(&ctx, out_hash);
    mbedtls_sha256_free(&ctx);
}

/// Sign a subkey-binding signature (type 0x18) over primary||subkey with the
/// badge's own SIG slot. \return `true` on success.
bool signSubkeyBinding(const uint8_t* primary_body, size_t primary_len,
                       const uint8_t* subkey_body, size_t subkey_len,
                       uint32_t sig_created_at, uint8_t out_sig[64])
{
    gpg_status_t self_status = {};
    if (!gpg_get_status(&self_status)) return false;
    const uint8_t sig_algo = (self_status.curve == CDC_CURVE_ED25519)
                                 ? OPENPGP_ALGO_EDDSA : OPENPGP_ALGO_ECDSA;

    uint8_t hashed_subs[16];
    const size_t hashed_subs_len = buildBindingHashedSubpackets(sig_created_at, hashed_subs);

    uint8_t hash[32];
    hashSubkeyBinding(primary_body, primary_len, subkey_body, subkey_len,
                      sig_algo, hashed_subs, hashed_subs_len, hash);

    auto* se = cdc::hal::getSecureElementInstance();
    if (!se) return false;
    const uint8_t slot = gpg_storage_sig_slot();
    size_t sig_len = 64;
    if (sig_algo == OPENPGP_ALGO_EDDSA) {
        return se->eddsaSign(slot, hash, sizeof(hash), out_sig) == cdc::hal::SeResult::OK;
    }
    return se->ecdsaSignDigest(slot, hash, out_sig, &sig_len) == cdc::hal::SeResult::OK;
}

/// Build a Tag 2 subkey-binding signature packet body (sig type 0x18) for an
/// arbitrary signer. \return body length, 0 on error.
size_t buildSubkeyBindingSigPacket(const uint8_t* primary_body, size_t primary_len,
                                   const uint8_t* subkey_body, size_t subkey_len,
                                   uint8_t signer_curve, const uint8_t signer_fp[20],
                                   uint32_t sig_created_at, const uint8_t sig_rs[64],
                                   uint8_t* out, size_t out_size)
{
    const uint8_t sig_algo = (signer_curve == CDC_CURVE_ED25519)
                                 ? OPENPGP_ALGO_EDDSA : OPENPGP_ALGO_ECDSA;

    uint8_t hashed_subs[16];
    const size_t hashed_subs_len = buildBindingHashedSubpackets(sig_created_at, hashed_subs);
    uint8_t unhashed_subs[10];
    const size_t unhashed_subs_len = buildIssuerSubpackets(signer_fp, unhashed_subs,
                                                           sizeof(unhashed_subs));

    if (out_size < 6 + hashed_subs_len + 2 + unhashed_subs_len + 2) return 0;

    size_t off = 0;
    out[off++] = 0x04;
    out[off++] = kSigTypeSubkeyBinding;
    out[off++] = sig_algo;
    out[off++] = kHashAlgoSha256;
    out[off++] = (hashed_subs_len >> 8) & 0xFF;
    out[off++] = hashed_subs_len & 0xFF;
    std::memcpy(out + off, hashed_subs, hashed_subs_len);
    off += hashed_subs_len;
    out[off++] = (unhashed_subs_len >> 8) & 0xFF;
    out[off++] = unhashed_subs_len & 0xFF;
    std::memcpy(out + off, unhashed_subs, unhashed_subs_len);
    off += unhashed_subs_len;

    uint8_t hash[32];
    hashSubkeyBinding(primary_body, primary_len, subkey_body, subkey_len,
                      sig_algo, hashed_subs, hashed_subs_len, hash);
    if (off + 2 > out_size) return 0;
    out[off++] = hash[0];
    out[off++] = hash[1];

    size_t mpi_off = writeMpi(sig_rs, 32, out + off, out_size - off);
    if (mpi_off == 0) return 0;
    off += mpi_off;
    mpi_off = writeMpi(sig_rs + 32, 32, out + off, out_size - off);
    if (mpi_off == 0) return 0;
    off += mpi_off;

    return off;
}

/// Populate `self` with the badge's own SIG public key from the secure element.
/// \return `true` if a key is configured and readable.
bool loadOwnSigKey(gpg_recv_key_t& self)
{
    gpg_status_t status = {};
    if (!gpg_get_status(&status)) return false;

    auto* se = cdc::hal::getSecureElementInstance();
    if (!se) return false;

    uint8_t pubkey[P256_RAW_PUBKEY_SIZE] = {0};
    cdc::hal::EccCurve hal_curve = cdc::hal::EccCurve::P256;
    if (se->eccGetPublicKey(gpg_storage_sig_slot(), pubkey, &hal_curve)
        != cdc::hal::SeResult::OK) {
        return false;
    }
    const uint8_t curve = (hal_curve == cdc::hal::EccCurve::ED25519) ? CDC_CURVE_ED25519
                                                                     : CDC_CURVE_P256;

    self = gpg_recv_key_t{};
    self.curve = curve;
    self.pubkey_len = (curve == CDC_CURVE_ED25519) ? 32 : 64;
    std::memcpy(self.pubkey, pubkey, self.pubkey_len);
    self.created_at = status.created_at;
    std::memcpy(self.fingerprint_v4, status.fingerprint, 20);
    std::strncpy(self.user_id, status.user_id, sizeof(self.user_id) - 1);
    return true;
}

/// Assemble an armored block for a received key: primary + UID + owner's UID
/// self-signature + optionally our cross-certification + the DEC encryption
/// subkey with the owner's binding signature. The owner's signatures are
/// supplied in `key` (the owner computed them; we cannot forge them).
bool buildReceivedKeyArmored(const gpg_recv_key_t& key, bool include_our_cert,
                             char* out, size_t out_size, size_t* out_len)
{
    if (!out || !out_len || out_size < 256) return false;

    uint8_t pk_body[128];
    const size_t pk_body_len = buildPubkeyBody(key, pk_body, sizeof(pk_body));
    if (pk_body_len == 0) return false;
    const size_t uid_len = strnlen(key.user_id, sizeof(key.user_id));

    uint8_t binary[1024];
    size_t binary_off = 0;
    auto emit = [&](uint8_t tag, const uint8_t* body, size_t len) -> bool {
        if (binary_off + 1 + 5 + len > sizeof(binary)) return false;
        binary[binary_off++] = tag;
        binary_off += writeNewFormatLength(binary + binary_off, len);
        std::memcpy(binary + binary_off, body, len);
        binary_off += len;
        return true;
    };

    if (!emit(0xC6, pk_body, pk_body_len)) return false;
    if (!emit(0xCD, reinterpret_cast<const uint8_t*>(key.user_id), uid_len)) return false;

    // Owner's UID self-signature (makes the UID valid and the key usable).
    if (!isAllZero(key.owner_self_sig, 64)) {
        uint8_t sig[256];
        const size_t n = buildUidCertPacket(pk_body, pk_body_len, key.user_id, uid_len,
                                             key.curve, key.fingerprint_v4,
                                             key.created_at, /*self_sig=*/true,
                                             key.owner_self_sig, sig, sizeof(sig));
        if (n > 0) emit(0xC2, sig, n);
    }

    // Our own cross-certification on the UID (web of trust).
    if (include_our_cert && key.sig_len == 64) {
        uint8_t sig[256];
        const size_t n = buildCertSigPacket(key, sig, sizeof(sig));
        if (n > 0) emit(0xC2, sig, n);
    }

    // DEC encryption subkey + owner's binding signature.
    if (!isAllZero(key.pubkey_dec, 64) && !isAllZero(key.dec_binding_sig, 64)) {
        uint8_t dec_body[128];
        const size_t dec_len = buildEcdhPubkeyBody(key.pubkey_dec, key.created_at_dec,
                                                   dec_body, sizeof(dec_body));
        uint8_t bind[256];
        size_t bind_len = 0;
        if (dec_len > 0) {
            bind_len = buildSubkeyBindingSigPacket(pk_body, pk_body_len, dec_body, dec_len,
                                                   key.curve, key.fingerprint_v4,
                                                   key.created_at_dec, key.dec_binding_sig,
                                                   bind, sizeof(bind));
        }
        if (bind_len > 0) {
            emit(0xCE, dec_body, dec_len);
            emit(0xC2, bind, bind_len);
        }
    }

    return armorBinaryBlock(binary, binary_off, out, out_size, out_len);
}

/// Read one subpacket length (RFC 4880 5.2.3.1) at `*pos` within `len`.
/// \return false if the length field is cut off.
bool readSubpacketLength(const uint8_t* p, size_t len, size_t* pos, size_t* out)
{
    if (*pos >= len) return false;
    const uint8_t o1 = p[(*pos)++];
    if (o1 < 192) {
        *out = o1;
    } else if (o1 < 255) {
        if (*pos >= len) return false;
        *out = ((static_cast<size_t>(o1) - 192) << 8) + p[(*pos)++] + 192;
    } else {
        if (*pos + 4 > len) return false;
        *out = (static_cast<size_t>(p[*pos]) << 24) | (static_cast<size_t>(p[*pos + 1]) << 16) |
               (static_cast<size_t>(p[*pos + 2]) << 8) | p[*pos + 3];
        *pos += 4;
    }
    return true;
}

/// Walk a subpacket area. \return false if a subpacket is empty or overruns
/// the area, or an issuer key id differs from `issuer_fp` (last 8 bytes).
bool subpacketAreaValid(const uint8_t* p, size_t len, const uint8_t issuer_fp[20])
{
    size_t pos = 0;
    while (pos < len) {
        size_t sub_len = 0;
        if (!readSubpacketLength(p, len, &pos, &sub_len)) return false;
        if (sub_len == 0 || sub_len > len - pos) return false;
        const uint8_t type = p[pos] & 0x7F;
        if (type == kSubpktTypeIssuerKeyId &&
            (sub_len != 9 || std::memcmp(p + pos + 1, issuer_fp + 12, 8) != 0)) {
            return false;
        }
        pos += sub_len;
    }
    return true;
}

/// Read one MPI of at most kSigScalarSize bytes into a right-aligned 32-byte
/// buffer. \return false if malformed or too long.
bool readSigMpi(const uint8_t* p, size_t len, size_t* pos, uint8_t out[kSigScalarSize])
{
    if (*pos + 2 > len) return false;
    const size_t bits = (static_cast<size_t>(p[*pos]) << 8) | p[*pos + 1];
    *pos += 2;
    const size_t bytes = (bits + 7) / 8;
    if (bytes > kSigScalarSize || bytes > len - *pos) return false;
    std::memset(out, 0, kSigScalarSize);
    std::memcpy(out + kSigScalarSize - bytes, p + *pos, bytes);
    *pos += bytes;
    return true;
}

/// ECDSA P-256 verification of `hash` with the raw X || Y public key.
bool verifyP256(const uint8_t pubkey_xy[64], const uint8_t hash[32],
                const uint8_t r[kSigScalarSize], const uint8_t s[kSigScalarSize])
{
    uint8_t point[P256_PUBKEY_SIZE];
    point[0] = 0x04;
    std::memcpy(point + 1, pubkey_xy, P256_RAW_PUBKEY_SIZE);

    mbedtls_ecp_group grp;
    mbedtls_ecp_point q;
    mbedtls_mpi mr, ms;
    mbedtls_ecp_group_init(&grp);
    mbedtls_ecp_point_init(&q);
    mbedtls_mpi_init(&mr);
    mbedtls_mpi_init(&ms);
    const bool ok = mbedtls_ecp_group_load(&grp, MBEDTLS_ECP_DP_SECP256R1) == 0 &&
                    mbedtls_ecp_point_read_binary(&grp, &q, point, sizeof(point)) == 0 &&
                    mbedtls_mpi_read_binary(&mr, r, kSigScalarSize) == 0 &&
                    mbedtls_mpi_read_binary(&ms, s, kSigScalarSize) == 0 &&
                    mbedtls_ecdsa_verify(&grp, hash, 32, &q, &mr, &ms) == 0;
    mbedtls_mpi_free(&ms);
    mbedtls_mpi_free(&mr);
    mbedtls_ecp_point_free(&q);
    mbedtls_ecp_group_free(&grp);
    return ok;
}

/// Ed25519 verification of `hash`, the message OpenPGP EdDSA signs, with the
/// 32-byte public key. `crypto_sign_ed25519_verify_detached` needs no
/// `sodium_init()`.
bool verifyEd25519(const uint8_t pubkey[ED25519_PUBKEY_SIZE], const uint8_t hash[32],
                   const uint8_t r[kSigScalarSize], const uint8_t s[kSigScalarSize])
{
    uint8_t sig[crypto_sign_ed25519_BYTES];
    static_assert(sizeof(sig) == 2 * kSigScalarSize, "Ed25519 signature is R || S");
    std::memcpy(sig, r, kSigScalarSize);
    std::memcpy(sig + kSigScalarSize, s, kSigScalarSize);
    return crypto_sign_ed25519_verify_detached(sig, hash, 32, pubkey) == 0;
}

/// Verify a signature over `hash` with the primary key of `key`, by its curve.
bool verifyKeySig(const gpg_recv_key_t& key, const uint8_t hash[32],
                  const uint8_t r[kSigScalarSize], const uint8_t s[kSigScalarSize])
{
    if (key.curve == CDC_CURVE_ED25519) {
        return key.pubkey_len == ED25519_PUBKEY_SIZE && verifyEd25519(key.pubkey, hash, r, s);
    }
    return key.pubkey_len == P256_RAW_PUBKEY_SIZE && verifyP256(key.pubkey, hash, r, s);
}

} // namespace

bool gpgCheckCertification(const gpg_self_cert_t& cert, const gpg_recv_key_t& issuer)
{
    const uint8_t* p = cert.sig_pkt;
    const size_t len = cert.sig_pkt_len;
    if (len > kGpgSelfCertSigMax || len < 6) return false;
    if (std::memcmp(cert.issuer_fp_v4, issuer.fingerprint_v4, 20) != 0) return false;

    const uint8_t issuer_algo = (issuer.curve == CDC_CURVE_ED25519)
                                    ? OPENPGP_ALGO_EDDSA : OPENPGP_ALGO_ECDSA;
    const uint8_t sig_type = p[1];
    if (p[0] != 0x04 || sig_type < kSigTypeGenericCert || sig_type > kSigTypePositiveCert ||
        p[2] != issuer_algo || p[3] != kHashAlgoSha256) {
        return false;
    }
    size_t pos = 4;
    const size_t hashed_len = (static_cast<size_t>(p[4]) << 8) | p[5];
    pos += 2;
    if (hashed_len > len - pos) return false;
    const uint8_t* hashed = p + pos;
    if (!subpacketAreaValid(hashed, hashed_len, issuer.fingerprint_v4)) return false;
    pos += hashed_len;
    if (pos + 2 > len) return false;
    const size_t unhashed_len = (static_cast<size_t>(p[pos]) << 8) | p[pos + 1];
    pos += 2;
    if (unhashed_len > len - pos) return false;
    if (!subpacketAreaValid(p + pos, unhashed_len, issuer.fingerprint_v4)) return false;
    pos += unhashed_len;
    if (pos + 2 > len) return false;
    const uint8_t* left16 = p + pos;
    pos += 2;
    uint8_t r[kSigScalarSize];
    uint8_t sv[kSigScalarSize];
    if (!readSigMpi(p, len, &pos, r) || !readSigMpi(p, len, &pos, sv) || pos != len) {
        return false;
    }

    gpg_recv_key_t self = {};
    if (!loadOwnSigKey(self)) return false;
    uint8_t pk_body[128];
    const size_t pk_body_len = buildPubkeyBody(self, pk_body, sizeof(pk_body));
    if (pk_body_len == 0) return false;
    uint8_t hash[32];
    hashUidCertification(pk_body, pk_body_len, self.user_id,
                         strnlen(self.user_id, sizeof(self.user_id)), sig_type, issuer_algo,
                         hashed, hashed_len, hash);
    if (hash[0] != left16[0] || hash[1] != left16[1]) return false;
    return verifyKeySig(issuer, hash, r, sv);
}

/// \return true if `xy` (X || Y) is a point of P-256.
static bool p256PointValid(const uint8_t xy[P256_RAW_PUBKEY_SIZE])
{
    uint8_t point[P256_PUBKEY_SIZE];
    point[0] = 0x04;
    std::memcpy(point + 1, xy, P256_RAW_PUBKEY_SIZE);
    mbedtls_ecp_group grp;
    mbedtls_ecp_point q;
    mbedtls_ecp_group_init(&grp);
    mbedtls_ecp_point_init(&q);
    const bool ok = mbedtls_ecp_group_load(&grp, MBEDTLS_ECP_DP_SECP256R1) == 0 &&
                    mbedtls_ecp_point_read_binary(&grp, &q, point, sizeof(point)) == 0 &&
                    mbedtls_ecp_check_pubkey(&grp, &q) == 0;
    mbedtls_ecp_point_free(&q);
    mbedtls_ecp_group_free(&grp);
    return ok;
}

bool gpgCheckKeySignatures(const gpg_recv_key_t& key)
{
    if (!p256PointValid(key.pubkey_dec)) return false;
    const bool is_ed25519 = key.curve == CDC_CURVE_ED25519;
    if (!is_ed25519 &&
        (key.pubkey_len != P256_RAW_PUBKEY_SIZE || !p256PointValid(key.pubkey))) {
        return false;
    }
    const uint8_t sig_algo = is_ed25519 ? OPENPGP_ALGO_EDDSA : OPENPGP_ALGO_ECDSA;

    uint8_t pk_body[128];
    const size_t pk_body_len = buildPubkeyBody(key, pk_body, sizeof(pk_body));
    uint8_t dec_body[128];
    const size_t dec_len = buildEcdhPubkeyBody(key.pubkey_dec, key.created_at_dec,
                                               dec_body, sizeof(dec_body));
    if (pk_body_len == 0 || dec_len == 0) return false;

    uint8_t hashed_subs[kCertHashedSubsMax];
    const size_t hashed_len = buildCertHashedSubpackets(key.created_at, /*self_sig=*/true,
                                                        hashed_subs);
    uint8_t hash[32];
    hashUidCertification(pk_body, pk_body_len, key.user_id,
                         strnlen(key.user_id, sizeof(key.user_id)), kSigTypeGenericCert,
                         sig_algo, hashed_subs, hashed_len, hash);
    if (!verifyKeySig(key, hash, key.owner_self_sig, key.owner_self_sig + kSigScalarSize)) {
        return false;
    }

    uint8_t binding_subs[16];
    const size_t binding_len = buildBindingHashedSubpackets(key.created_at_dec, binding_subs);
    hashSubkeyBinding(pk_body, pk_body_len, dec_body, dec_len, sig_algo,
                      binding_subs, binding_len, hash);
    return verifyKeySig(key, hash, key.dec_binding_sig, key.dec_binding_sig + kSigScalarSize);
}

/// Certify the user id of `target` with the badge's own SIG slot (sig type
/// 0x10). `self_sig` selects the hashed area of a self-signature.
static bool certifyUid(const gpg_recv_key_t& target, uint32_t sig_creation_time,
                       bool self_sig, uint8_t out_sig[64])
{
    if (!out_sig) return false;

    gpg_status_t self_status = {};
    if (!gpg_get_status(&self_status)) {
        LOG_W(TAG, "gpgCrossSign: own GPG key not available");
        return false;
    }

    uint8_t pk_body[128];
    const size_t pk_body_len = buildPubkeyBody(target, pk_body, sizeof(pk_body));
    if (pk_body_len == 0) return false;

    const size_t uid_len = strnlen(target.user_id, sizeof(target.user_id));

    uint8_t hashed_subs[kCertHashedSubsMax];
    const size_t hashed_subs_len = buildCertHashedSubpackets(sig_creation_time, self_sig,
                                                             hashed_subs);

    const uint8_t sig_algo = (self_status.curve == CDC_CURVE_ED25519)
                                 ? OPENPGP_ALGO_EDDSA : OPENPGP_ALGO_ECDSA;

    uint8_t hash[32];
    hashUidCertification(pk_body, pk_body_len, target.user_id, uid_len, kSigTypeGenericCert,
                         sig_algo, hashed_subs, hashed_subs_len, hash);

    auto* se = cdc::hal::getSecureElementInstance();
    if (!se) return false;
    const uint8_t slot = gpg_storage_sig_slot();
    size_t sig_len = 64;

    if (sig_algo == OPENPGP_ALGO_EDDSA) {
        return se->eddsaSign(slot, hash, sizeof(hash), out_sig) == cdc::hal::SeResult::OK;
    }
    return se->ecdsaSignDigest(slot, hash, out_sig, &sig_len) == cdc::hal::SeResult::OK;
}

bool gpgCrossSign(const gpg_recv_key_t& target,
                  uint32_t sig_creation_time,
                  uint8_t out_sig[64])
{
    return certifyUid(target, sig_creation_time, /*self_sig=*/false, out_sig);
}

size_t buildCertSigPacket(const gpg_recv_key_t& key, uint8_t* out, size_t out_size)
{
    if (!out || key.sig_len != 64) return 0;

    gpg_status_t self_status = {};
    if (!gpg_get_status(&self_status)) return 0;

    uint8_t pk_body[128];
    const size_t pk_body_len = buildPubkeyBody(key, pk_body, sizeof(pk_body));
    if (pk_body_len == 0) return 0;

    const size_t uid_len = strnlen(key.user_id, sizeof(key.user_id));

    // Our own SIG key is the signer/issuer of this third-party certification.
    return buildUidCertPacket(pk_body, pk_body_len, key.user_id, uid_len,
                              self_status.curve, self_status.fingerprint,
                              key.sig_created_at, /*self_sig=*/false, key.my_signature,
                              out, out_size);
}

bool gpgBuildReceivedKeyArmored(const gpg_recv_key_t& key,
                                char* out, size_t out_size,
                                size_t* out_len)
{
    return buildReceivedKeyArmored(key, /*include_our_cert=*/true, out, out_size, out_len);
}

bool gpgBuildPublicKeyArmored(const gpg_recv_key_t& key,
                              char* out, size_t out_size,
                              size_t* out_len)
{
    return buildReceivedKeyArmored(key, /*include_our_cert=*/false, out, out_size, out_len);
}

/// Armored own key, with or without the stored third-party certifications.
static bool buildOwnKeyArmored(bool with_certs, char* out, size_t out_size, size_t* out_len)
{
    if (!out || !out_len || out_size < 256) return false;

    gpg_recv_key_t self = {};
    if (!loadOwnSigKey(self)) return false;

    uint8_t pk_body[128];
    const size_t pk_body_len = buildPubkeyBody(self, pk_body, sizeof(pk_body));
    if (pk_body_len == 0) return false;
    const size_t uid_len = strnlen(self.user_id, sizeof(self.user_id));

    auto binary = ::cdc::core::psramAlloc<uint8_t>(kGpgOwnKeyBinaryMax);
    if (!binary) return false;
    size_t binary_off = 0;
    auto emit = [&](uint8_t tag, const uint8_t* body, size_t len) -> bool {
        if (binary_off + 1 + 5 + len > kGpgOwnKeyBinaryMax) return false;
        binary[binary_off++] = tag;
        binary_off += writeNewFormatLength(binary.get() + binary_off, len);
        std::memcpy(binary.get() + binary_off, body, len);
        binary_off += len;
        return true;
    };

    if (!emit(0xC6, pk_body, pk_body_len)) return false;
    if (!emit(0xCD, reinterpret_cast<const uint8_t*>(self.user_id), uid_len)) return false;

    // Self-signature (Tag 2): certify our own UID with our own SIG key. Without
    // it gpg reports the UID as unsigned and the key as unusable. The signature
    // creation time is the key creation time, for a deterministic export.
    uint8_t self_sig[64];
    if (certifyUid(self, self.created_at, /*self_sig=*/true, self_sig)) {
        uint8_t sig_body[256];
        const size_t sig_body_off = buildUidCertPacket(pk_body, pk_body_len, self.user_id,
                                                       uid_len, self.curve, self.fingerprint_v4,
                                                       self.created_at, /*self_sig=*/true,
                                                       self_sig, sig_body, sizeof(sig_body));
        if (sig_body_off > 0 && !emit(0xC2, sig_body, sig_body_off)) return false;
    }

    // One Signature Packet (Tag 2, new format) per stored third-party cert
    // on this key.
    auto& store = GpgSelfCertStore::instance();
    if (with_certs && !store.dropCertsNotOn(self.fingerprint_v4)) return false;
    const uint8_t n = with_certs ? store.count() : 0;
    for (uint8_t i = 0; i < n; ++i) {
        gpg_self_cert_t cert;
        if (!store.getCert(i, &cert)) continue;
        if (cert.sig_pkt_len == 0 || cert.sig_pkt_len > kGpgSelfCertSigMax) continue;
        if (!emit(0xC2, cert.sig_pkt, cert.sig_pkt_len)) return false;
    }

    // Encryption subkey (DEC, RFC 6637 ECDH P-256) + its binding signature.
    uint8_t dec65[P256_PUBKEY_SIZE] = {0};
    if (gpg_get_dec_pubkey(dec65)) {
        const uint32_t dec_time = openpgp_get_gen_time(KEY_DEC);
        uint8_t dec_body[128];
        const size_t dec_len = buildEcdhPubkeyBody(dec65 + 1, dec_time,
                                                   dec_body, sizeof(dec_body));
        uint8_t binding_sig[64];
        uint8_t bind[256];
        size_t bind_len = 0;
        if (dec_len > 0 &&
            signSubkeyBinding(pk_body, pk_body_len, dec_body, dec_len, dec_time, binding_sig)) {
            bind_len = buildSubkeyBindingSigPacket(pk_body, pk_body_len, dec_body, dec_len,
                                                   self.curve, self.fingerprint_v4,
                                                   dec_time, binding_sig, bind, sizeof(bind));
        }
        if (bind_len > 0 && (!emit(0xCE, dec_body, dec_len) || !emit(0xC2, bind, bind_len))) {
            return false;
        }
    }

    return armorBinaryBlock(binary.get(), binary_off, out, out_size, out_len);
}

bool gpgBuildOwnSignedKeyArmored(char* out, size_t out_size, size_t* out_len)
{
    return buildOwnKeyArmored(/*with_certs=*/true, out, out_size, out_len);
}

bool gpgBuildOwnKeyArmored(char* out, size_t out_size, size_t* out_len)
{
    return buildOwnKeyArmored(/*with_certs=*/false, out, out_size, out_len);
}

bool gpgBuildOwnSubkeyMaterial(uint8_t dec_pubkey[64], uint32_t* dec_created_at,
                               uint8_t self_sig[64], uint8_t binding_sig[64])
{
    if (!dec_pubkey || !self_sig || !binding_sig) return false;

    gpg_recv_key_t self = {};
    if (!loadOwnSigKey(self)) return false;

    // UID self-signature over our own primary key.
    if (!certifyUid(self, self.created_at, /*self_sig=*/true, self_sig)) return false;

    // DEC encryption subkey public point and creation time.
    uint8_t dec65[P256_PUBKEY_SIZE] = {0};
    if (!gpg_get_dec_pubkey(dec65)) return false;
    std::memcpy(dec_pubkey, dec65 + 1, 64);
    const uint32_t dec_time = openpgp_get_gen_time(KEY_DEC);
    if (dec_created_at) *dec_created_at = dec_time;

    uint8_t pk_body[128];
    const size_t pk_len = buildPubkeyBody(self, pk_body, sizeof(pk_body));
    uint8_t dec_body[128];
    const size_t dec_len = buildEcdhPubkeyBody(dec_pubkey, dec_time, dec_body, sizeof(dec_body));
    if (pk_len == 0 || dec_len == 0) return false;

    return signSubkeyBinding(pk_body, pk_len, dec_body, dec_len, dec_time, binding_sig);
}

} // namespace cdc::mod_gpg
