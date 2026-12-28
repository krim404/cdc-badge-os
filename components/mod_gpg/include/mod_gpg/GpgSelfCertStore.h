#pragma once

#include <cstddef>
#include <cstdint>

namespace cdc::mod_gpg {

/// Maximum length of a certification signature packet body (Tag 2): an RSA-4096
/// certification of a badge has at most 628 bytes, an ECC one at most 100.
constexpr size_t kGpgSelfCertSigMax = 640;

/**
 * \brief One third-party certification received over the badge's own key.
 *
 * Persisted as a single NVS blob per issuer in a numbered slot (`ct_<slot>`),
 * which ends after the `sig_pkt_len` used bytes of `sig_pkt` and may carry
 * more, identified by the full issuer fingerprint. `sig_pkt` holds the verbatim
 * OpenPGP Signature Packet body (Tag 2 content, no tag/length header) produced
 * by the issuer over this badge's public key; it is re-emitted unchanged when
 * the badge exports its own public key, so the certification merges onto the
 * key in a GPG keyring.
 */
#pragma pack(push, 1)
struct gpg_self_cert_t {
    uint8_t  issuer_fp_v4[20];          ///< Issuer (signer) v4 fingerprint.
    char     issuer_uid[64];            ///< Issuer user-id (display only).
    uint32_t received_at;               ///< Receive timestamp (RTC).
    uint16_t sig_pkt_len;               ///< Length of `sig_pkt`.
    uint8_t  sig_pkt[kGpgSelfCertSigMax];
};
#pragma pack(pop)

static_assert(sizeof(gpg_self_cert_t) ==
              (20 + 64 + 4 + 2 + kGpgSelfCertSigMax),
              "gpg_self_cert_t layout drift");

/**
 * \brief Sort entry exposing a stable ordered index over the NVS blobs.
 */
struct gpg_self_cert_index_entry_t {
    char     nvs_key[16];
    uint32_t received_at;
};

/**
 * \brief NVS-backed store of third-party certifications on the badge's own key.
 *
 * Singleton. All public methods open and close their own NVS handle, so the
 * store is safe to call from any task without external synchronisation.
 */
class GpgSelfCertStore {
public:
    /// Hard ceiling. Past this `addCert` rejects further inserts.
    static constexpr uint8_t kMaxCerts = 16;

    static GpgSelfCertStore& instance();

    /// Persist a certification. Replaces the entry with the same full issuer
    /// fingerprint; any other issuer gets a new slot.
    bool addCert(const gpg_self_cert_t& cert);

    /// Number of stored certifications.
    uint8_t count();

    /**
     * \brief Build the sorted index (oldest first).
     * \param out Caller-owned buffer of at least `max` entries.
     * \param max Capacity of `out`.
     * \return Number of entries written (capped at `max` and `kMaxCerts`).
     */
    uint8_t listIndex(gpg_self_cert_index_entry_t* out, uint8_t max);

    /// Load one certification by sorted index (0..count()-1).
    bool getCert(uint8_t index, gpg_self_cert_t* out);

    /// Remove the certification of the issuer with the full fingerprint `issuer_fp_v4`;
    /// reports the deletion of an existing one to the badge user (feedback_report.h).
    bool deleteCert(const uint8_t issuer_fp_v4[20]);

    /**
     * \brief Remove the certifications made on a key other than the own SIG key.
     *
     * Every certification is made on the own SIG key of its time. The store
     * records that key's fingerprint as its subject. When \p own_fp differs
     * from the recorded subject, or no own key exists, every certification is
     * removed and \p own_fp becomes the subject. A store without a recorded
     * subject takes \p own_fp as its subject.
     * \param own_fp V4 fingerprint of the own SIG key, nullptr without one.
     * \return false if NVS fails.
     */
    bool dropCertsNotOn(const uint8_t* own_fp);

private:
    GpgSelfCertStore() = default;
    GpgSelfCertStore(const GpgSelfCertStore&) = delete;
    GpgSelfCertStore& operator=(const GpgSelfCertStore&) = delete;

    /// NVS key name of storage slot `slot` (0..kMaxCerts-1).
    static void slotKeyName(uint8_t slot, char out[16]);
    /// Find the entry of the issuer with the full fingerprint `issuer_fp_v4`.
    bool findByIssuer(const uint8_t issuer_fp_v4[20], char name[16]);
    /// Name of the first unused slot. Returns false if all slots are used or NVS fails.
    bool freeKeyName(char out[16]);
    bool readByName(const char* nvs_key, gpg_self_cert_t* out);
    bool writeByName(const char* nvs_key, const gpg_self_cert_t& cert);
    bool resolveKeyName(uint8_t index, char out[16]);
};

} // namespace cdc::mod_gpg
