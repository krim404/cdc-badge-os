#pragma once

#include "mod_gpg/GpgRecvStore.h"
#include "mod_gpg/GpgSelfCertStore.h"

#include <cstddef>
#include <cstdint>

namespace cdc::mod_gpg {

/**
 * \file
 * \brief (De)serialisation of a badge-to-badge certification return message.
 *
 * Wire payload layout (carried as MIME `application/pgp-signature`):
 *   20B target_fp_v4, 20B issuer_fp_v4, 1B issuer_uid_len,
 *   up to 63 issuer_uid bytes, 2B sig_pkt_len (big-endian),
 *   sig_pkt_len bytes (the verbatim OpenPGP Signature Packet body).
 * An RSA certification (public-key algorithm 1 in the packet) adds the key that
 * made it, because the received-key store holds ECC keys only:
 *   2B issuer_key_len (big-endian), issuer_key_len bytes (the V4 Public Key
 *   Packet body of the issuer, whose fingerprint is `issuer_fp_v4`).
 *
 * `target_fp_v4` identifies the key being certified (the original owner the
 * message is sent back to); the receiver must reject the payload unless it
 * matches its own SIG key. `issuer_*` describe the signer for display.
 */

/// Minimum payload size (empty issuer uid, 1-byte signature packet).
constexpr size_t kGpgCertPayloadMin = 20 + 20 + 1 + 2 + 1;
/// Largest V4 Public Key Packet body of an RSA issuer: header, MPI of a
/// 4096-bit modulus, MPI of an 8-byte exponent.
constexpr size_t kGpgRsaKeyBodyMax = 6 + (2 + 512) + (2 + 8);
/// Maximum payload size (maximum issuer uid + signature packet + RSA key).
constexpr size_t kGpgCertPayloadMax =
    20 + 20 + 1 + 63 + 2 + kGpgSelfCertSigMax + 2 + kGpgRsaKeyBodyMax;

/// Public Key Packet body of an RSA issuer inside a parsed payload; `body` is
/// nullptr for an ECC certification.
struct gpg_issuer_key_t {
    const uint8_t* body;
    size_t         len;
};

/**
 * \brief Serialise a certification return message for a cross-signed key.
 *
 * Builds the Tag 2 signature packet of `signed_key` (which must be cross-signed)
 * and frames it with the target fingerprint and the badge's own issuer
 * identity, for an RSA certification also with the badge's own public key.
 *
 * \param signed_key Received key that was cross-signed by this badge.
 * \param out Output buffer.
 * \param out_size Capacity of \p out.
 * \return Bytes written, or 0 on failure (key unsigned / buffer too small).
 */
size_t gpgBuildCertPayload(const gpg_recv_key_t& signed_key,
                           uint8_t* out, size_t out_size);

/**
 * \brief Parse a certification return message into a self-cert record.
 *
 * \param data Payload bytes.
 * \param len Payload length.
 * \param out Output self-cert record (zeroed on entry, `received_at` stamped).
 * \param out_target_fp 20-byte buffer receiving the certified-key fingerprint.
 * \param out_issuer_key Receives the RSA issuer key, pointing into \p data.
 * \return `true` on a well-formed payload, otherwise `false`.
 */
bool gpgParseCertPayload(const uint8_t* data, size_t len,
                         gpg_self_cert_t* out, uint8_t out_target_fp[20],
                         gpg_issuer_key_t* out_issuer_key);

/// Where the issuer name of a stored certification comes from.
enum class IssuerName : uint8_t {
    RECEIVED,  ///< ECC: the user id of the issuer key in the received-key store
    CLAIMED,   ///< RSA: the name the signer states, compared with nothing
    NONE,      ///< RSA: the packet states no name, `issuer_uid` is the key id
};

/// Origin of `cert.issuer_uid`; an RSA certification never counts as RECEIVED.
IssuerName gpgIssuerName(const gpg_self_cert_t& cert);

/// Characters of a key id text ("0x" and 16 hex digits) with the NUL.
constexpr size_t kGpgKeyIdTextLen = 2 + 16 + 1;

/// Writes the key id of a V4 fingerprint as text.
void gpgKeyIdText(const uint8_t fp_v4[20], char out[kGpgKeyIdTextLen]);

/// Buffer of gpgIssuerLabel() for a mark of up to 30 bytes.
constexpr size_t kGpgIssuerLabelMax = 96;

/**
 * \brief List text of a certification: the issuer name, for an RSA one behind
 *        "[mark] ", so that neither a long name nor its text affects the mark.
 * \param mark Text for the origin gpgIssuerName(); not used for RECEIVED.
 */
void gpgIssuerLabel(const gpg_self_cert_t& cert, const char* mark, char* out, size_t out_size);

/**
 * \brief Detail text of the issuer. ECC: name, fingerprint line. RSA: `mark`,
 *        fingerprint line, name behind `name_label`, so that no line starts
 *        with text the signer chose.
 * \param mark Text for the origin gpgIssuerName(); not used for RECEIVED.
 */
void gpgIssuerDetail(const gpg_self_cert_t& cert, const char* mark, const char* fp_label,
                     const char* name_label, char* out, size_t out_size);

} // namespace cdc::mod_gpg
