#pragma once

#include "mod_gpg/GpgCertPayload.h"
#include "mod_gpg/GpgRecvStore.h"
#include "mod_gpg/GpgSelfCertStore.h"
#include <cstddef>
#include <cstdint>

namespace cdc::mod_gpg {

/// First and last line of an armored public-key block.
inline constexpr char kGpgArmorBegin[] = "-----BEGIN PGP PUBLIC KEY BLOCK-----\r\n\r\n";
inline constexpr char kGpgArmorEnd[]   = "-----END PGP PUBLIC KEY BLOCK-----\r\n";
/// Characters per line of the armored base64 text.
inline constexpr size_t kGpgArmorLineChars = 64;
/// Checksum line: '=', four base64 characters, CRLF.
inline constexpr size_t kGpgArmorCrcLineLen = 7;

/// Size of the armored block for `binary_len` bytes of packets, with the NUL.
constexpr size_t gpgArmoredSize(size_t binary_len)
{
    const size_t b64 = 4 * ((binary_len + 2) / 3);
    const size_t lines = (b64 + kGpgArmorLineChars - 1) / kGpgArmorLineChars;
    return (sizeof(kGpgArmorBegin) - 1) + b64 + 2 * lines + kGpgArmorCrcLineLen +
           (sizeof(kGpgArmorEnd) - 1) + 1;
}

/// Own key without third-party certifications: key, user id, self-signature,
/// DEC subkey and its binding (at most 457 bytes as packets).
inline constexpr size_t kGpgOwnKeyPacketsMax = 512;
/// Largest binary form of the own key with every certification the store holds.
inline constexpr size_t kGpgOwnKeyBinaryMax =
    kGpgOwnKeyPacketsMax + GpgSelfCertStore::kMaxCerts * (1 + 5 + kGpgSelfCertSigMax);
/// Output buffer that always holds the armored own key.
inline constexpr size_t kGpgOwnKeyArmoredMax = gpgArmoredSize(kGpgOwnKeyBinaryMax);

/// Outcome of a cross-signature.
enum class CrossSignResult : uint8_t {
    SIGNED,
    CLOCK_UNSET,   ///< clock not set or before the creation of a key
    NO_SIG_KEY,    ///< the card holds no signature key with a fingerprint
    KEY_MISMATCH,  ///< RSA key unreadable or not the key of its fingerprint
    OUT_OF_MEMORY,
    SIGN_FAILED,   ///< the signature key did not sign
    UNSUPPORTED,   ///< a P-384 signature key does not certify on the badge
    NOT_STORED,    ///< signed, but the received-key store did not take it
};

/**
 * \brief Cross-sign a received key with the badge's own SIG key.
 *
 * Builds the RFC 4880 certification hash (sig type 0x10 over the target's
 * Public Key Packet + User ID Packet) and signs it: an ECC key in the TROPIC01
 * returns R || S as 64 bytes, for Ed25519 and P-256 alike. An RSA key signs in
 * software on the ESP32 and returns the whole Signature Packet body, whose
 * hashed area also names the issuer fingerprint and the own user id.
 *
 * \param target Received key descriptor.
 * \param sig_creation_time Timestamp embedded into the hashed-subpackets.
 * \param out Output buffer of kGpgSelfCertSigMax bytes, taken as it is by
 *        `GpgRecvStore::setSignature()`.
 * \param out_len Receives the length.
 * \return SIGNED, or why the key did not sign.
 */
CrossSignResult gpgCrossSign(const gpg_recv_key_t& target,
                             uint32_t sig_creation_time,
                             uint8_t out[kGpgSelfCertSigMax], size_t* out_len);

/**
 * \brief Serialise the own RSA SIG key as a V4 Public Key Packet body.
 * \param out Output buffer, kGpgRsaKeyBodyMax bytes always suffice.
 * \return Body length; 0 without a readable RSA key, on overflow or if the
 *         body does not have the fingerprint stored on the card.
 */
size_t buildOwnRsaKeyBody(uint8_t* out, size_t out_size);

/**
 * \brief Build the OpenPGP Signature Packet body certifying `key`.
 *
 * Returns the Tag 2 packet *body* (version, sig type 0x10, algo, hash algo,
 * hashed + unhashed subpackets, left-16 hash bits and the signature MPIs) of
 * the cross-signature of `key`: assembled from `key.my_signature` for an ECC
 * key, read from the received-key store for an RSA key. No tag/length header is
 * written. The same bytes are used by the armored export and the badge-to-badge
 * certification return message so both stay identical.
 *
 * \param key Cross-signed received key descriptor.
 * \param out Output buffer.
 * \param out_size Capacity of `out`.
 * \return Body length, or 0 on error / buffer overflow.
 */
size_t buildCertSigPacket(const gpg_recv_key_t& key, uint8_t* out, size_t out_size);

/**
 * \brief Build an ASCII-armored OpenPGP block for the badge's own public key,
 *        appending every stored third-party certification on it.
 *
 * Packs the badge's own Public Key Packet (Tag 6) + User ID Packet (Tag 13),
 * its UID self-signature (Tag 2, key flags certify + sign), one Certification
 * Signature Packet (Tag 2) per cert held in `GpgSelfCertStore`, and the DEC
 * encryption subkey (Tag 14) with its binding signature. Importing the result
 * merges the accumulated third-party signatures onto the badge's key in a GPG
 * keyring.
 *
 * \param out Output character buffer, kGpgOwnKeyArmoredMax bytes always suffice.
 * \param out_size Capacity of `out`.
 * \param out_len Bytes written (excluding any terminating null).
 * \return `true` on success; `false` on buffer overflow or no key configured.
 */
bool gpgBuildOwnSignedKeyArmored(char* out, size_t out_size, size_t* out_len);

/**
 * \brief Build the armored own public key like gpgBuildOwnSignedKeyArmored(),
 *        without the third-party certifications (fits a QR code).
 *
 * \param out Output character buffer.
 * \param out_size Capacity of `out`.
 * \param out_len Bytes written (excluding any terminating null).
 * \return `true` on success; `false` on buffer overflow or no key configured.
 */
bool gpgBuildOwnKeyArmored(char* out, size_t out_size, size_t* out_len);

/**
 * \brief Build an ASCII-armored OpenPGP block for a received peer key.
 *
 * Packs the received key as Public Key Packet (Tag 6) + User ID Packet
 * (Tag 13) + the owner's UID self-signature + the DEC encryption subkey
 * (Tag 14) with the owner's binding signature, so the result imports into
 * GnuPG as a usable sign + encrypt key. Our own cross-certification is added
 * only when the entry has been cross-signed; the export works either way.
 *
 * \param key Received key descriptor.
 * \param out Output character buffer.
 * \param out_size Capacity of `out`.
 * \param out_len Bytes written (excluding any terminating null).
 * \return `true` on success; `false` on buffer overflow or invalid input.
 */
bool gpgBuildReceivedKeyArmored(const gpg_recv_key_t& key,
                                char* out, size_t out_size,
                                size_t* out_len);

/**
 * \brief Build an ASCII-armored OpenPGP public-key block (no signature).
 *
 * Packs the received key as Public Key Packet (Tag 6) + User ID Packet
 * (Tag 13) into a single `BEGIN/END PGP PUBLIC KEY BLOCK` payload, suitable
 * for `gpg --import` or display as a QR code. Works for unsigned keys.
 *
 * \param key Received key descriptor.
 * \param out Output character buffer.
 * \param out_size Capacity of `out`.
 * \param out_len Bytes written (excluding any terminating null).
 * \return `true` on success; `false` on buffer overflow or invalid input.
 */
bool gpgBuildPublicKeyArmored(const gpg_recv_key_t& key,
                              char* out, size_t out_size,
                              size_t* out_len);

/**
 * \brief Check a certification of the badge's own key received from `issuer`.
 *
 * Accepts only a v4 Signature Packet body of type 0x10 to 0x13 with SHA-256,
 * the public-key algorithm of the issuer's curve, well-formed subpacket areas,
 * an issuer key id and issuer fingerprint (if present) equal to the issuer's, two MPIs of at most
 * 32 bytes and no trailing bytes, whose left-16 hash bits match the own key
 * and user id, and whose signature verifies with the issuer's public key
 * (ECDSA P-256 or Ed25519).
 *
 * \param cert Received certification (issuer fingerprint and packet body).
 * \param issuer The issuer's key from the received-key store.
 * \return `true` if the certification is acceptable.
 */
bool gpgCheckCertification(const gpg_self_cert_t& cert, const gpg_recv_key_t& issuer);

/**
 * \brief Check an RSA certification of the badge's own key with the issuer key
 *        that came along.
 *
 * `key` must be the V4 Public Key Packet body of an RSA key of 2048, 3072 or
 * 4096 bits whose fingerprint is `cert.issuer_fp_v4`. The packet is checked as
 * in gpgCheckCertification(), with one MPI and PKCS#1 v1.5. On success
 * `cert.issuer_uid` holds the user id from the signed area of the packet
 * (Signer's User ID), or the key id in hex if the packet names none; one that
 * is not printable is refused.
 *
 * \param cert Received certification.
 * \param key Issuer key of the payload.
 * \return `true` if the certification is acceptable.
 */
bool gpgCheckRsaCertification(gpg_self_cert_t& cert, const gpg_issuer_key_t& key);

/**
 * \brief Check the key material of a received key payload.
 *
 * The DEC subkey must be a P-256 point, a P-256 primary key a point, and the
 * owner's UID self-signature and DEC binding signature must verify with the
 * primary key (ECDSA P-256 or Ed25519).
 *
 * \param key Parsed key record.
 * \return `true` if the material is acceptable.
 */
bool gpgCheckKeySignatures(const gpg_recv_key_t& key);

/**
 * \brief Gather the badge's own encryption-subkey material for transfer.
 *
 * Derives the DEC (RFC 6637 ECDH P-256) public point, its creation time, the
 * UID self-signature over the primary SIG key and the DEC subkey-binding
 * signature, all signed with the badge's own SIG slot. The receiver cannot
 * forge these, so they travel in the badge-to-badge key payload and let an
 * exchanged key be imported as a full sign + encrypt OpenPGP key.
 *
 * \param dec_pubkey 64-byte output: raw P-256 point X || Y.
 * \param dec_created_at Output: DEC subkey creation timestamp.
 * \param self_sig 64-byte output: UID self-certification (R || S).
 * \param binding_sig 64-byte output: subkey-binding signature (R || S).
 * \return `true` on success.
 */
bool gpgBuildOwnSubkeyMaterial(uint8_t dec_pubkey[64], uint32_t* dec_created_at,
                               uint8_t self_sig[64], uint8_t binding_sig[64]);

} // namespace cdc::mod_gpg
