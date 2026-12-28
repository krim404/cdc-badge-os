#pragma once

#include <cstdint>
#include <cstddef>

namespace cdc::mod_gpg {

constexpr uint8_t kGpgRecvFlagVerified = 0x01;

/// `gpg_recv_key_t::sig_len` of a cross-signature made with an RSA key: the
/// store holds it as an OpenPGP Signature Packet body in a blob of its own
/// (`GpgRecvStore::loadSignaturePacket()`), `my_signature` is zero.
constexpr uint8_t kGpgRecvSigPacket = 0xFF;

/**
 * \brief One GPG public key received from another badge.
 *
 * Persisted as a single NVS blob per key. The on-wire BLE payload supplies
 * `curve`, `pubkey`, `pubkey_len`, `created_at`, `fingerprint_v4` and
 * `user_id` of a version 4 key; `fingerprint_v5` holds the fingerprint of a
 * version 5 key and stays zero for these. The badge fills `received_at` from
 * the RTC. `created_at` is the originator's key-creation
 * time and must reproduce `fingerprint_v4` (validated on receive) so the
 * certification binds to the peer's real OpenPGP key. `my_signature` /
 * `sig_len` / `sig_created_at` / `flags` start out as zeros and are filled by
 * `setSignature()` after a cross-sign action; `sig_len` is 64 for the R || S
 * of an ECC key or kGpgRecvSigPacket; `sig_created_at` is the
 * signature creation time embedded into both the signed hash and the export.
 */
#pragma pack(push, 1)
struct gpg_recv_key_t {
    uint8_t  curve;
    char     user_id[64];
    uint8_t  pubkey[64];
    uint8_t  pubkey_len;
    uint32_t created_at;
    uint8_t  fingerprint_v4[20];
    uint8_t  fingerprint_v5[32];
    uint32_t received_at;
    uint8_t  my_signature[64];
    uint8_t  sig_len;
    uint32_t sig_created_at;
    // DEC (RFC 6637 ECDH P-256) encryption subkey and the two signatures the
    // peer produced over it. Cannot be forged locally; replayed verbatim into
    // the armored export. All-zero when absent.
    uint8_t  pubkey_dec[64];
    uint32_t created_at_dec;
    uint8_t  owner_self_sig[64];
    uint8_t  dec_binding_sig[64];
    uint8_t  flags;
};
#pragma pack(pop)

static_assert(sizeof(gpg_recv_key_t) ==
              (1 + 64 + 64 + 1 + 4 + 20 + 32 + 4 + 64 + 1 + 4 +
               64 + 4 + 64 + 64 + 1),
              "gpg_recv_key_t layout drift");

/**
 * \brief List entry of the received keys: what a list shows and the full
 *        fingerprint that addresses the key.
 *
 * NVS iteration order is unspecified, so `listIndex` sorts the snapshot.
 * Allocate `gpg_recv_index_entry_t[kMaxKeys]` in PSRAM (see
 * `cdc::core::psramAlloc`).
 */
struct gpg_recv_index_entry_t {
    uint8_t  fingerprint_v4[20];
    char     user_id[64];
    uint32_t received_at;
    uint8_t  sig_len;
    uint8_t  flags;
};

/**
 * \brief NVS-backed store for cross-sign target keys received via BLE.
 *
 * Singleton. Each entry is stored under a slot name (`pk_<slot>`) and is
 * identified and addressed by its full V4 fingerprint. All public methods open
 * and close their own NVS handles; a lookup and the following write are
 * separate NVS operations, so mutating calls must not run concurrently (all
 * callers run on the main loop).
 */
class GpgRecvStore {
public:
    /// Hard ceiling. Past this `addKey` rejects further inserts.
    static constexpr uint8_t kMaxKeys = 128;

    static GpgRecvStore& instance();

    /**
     * \brief Persist a received key.
     *
     * Replaces the entry with the same full V4 fingerprint, unless that entry
     * carries a cross-signature: a cross-signed entry is never overwritten and
     * counts as the key already stored. A key with any other fingerprint gets
     * a new entry.
     * \return false if the store is full or NVS fails.
     */
    bool addKey(const gpg_recv_key_t& key);

    /// Number of stored keys.
    uint8_t count();

    /**
     * \brief Build the sorted list (oldest first) with one read per entry.
     * \param out Caller-owned buffer of at least `max` entries (use PSRAM).
     * \param max Capacity of `out`.
     * \return Number of entries written (capped at `max` and `kMaxKeys`).
     */
    uint8_t listIndex(gpg_recv_index_entry_t* out, uint8_t max);

    /// Load the key with the full V4 fingerprint `fp_v4`. Returns true if found.
    bool findKey(const uint8_t fp_v4[20], gpg_recv_key_t* out);

    /// Remove the key with the full V4 fingerprint `fp_v4`; reports the
    /// deletion of an existing key to the badge user (feedback_report.h).
    bool deleteKey(const uint8_t fp_v4[20]);

    /**
     * \brief Attach a cross-signature, its creation time and flag bits to the
     *        entry that was signed.
     * \param signed_key Snapshot the signature was made over; the stored entry
     *        must have its fingerprint and user id.
     * \param sig The 64 bytes R || S of an ECC key, or the longer Signature
     *        Packet body of an RSA key, which goes to a blob of its own.
     * \return false if no such entry exists or NVS fails.
     */
    bool setSignature(const gpg_recv_key_t& signed_key,
                      const uint8_t* sig, size_t sig_len,
                      uint32_t sig_created_at,
                      uint8_t flags);

    /**
     * \brief Load the Signature Packet body of an entry whose `sig_len` is
     *        kGpgRecvSigPacket.
     * \return Its length, 0 if there is none or it exceeds `cap`.
     */
    size_t loadSignaturePacket(const uint8_t fp_v4[20], uint8_t* out, size_t cap);

    /**
     * \brief Clear the cross-signatures a key other than the own SIG key made.
     *
     * Every cross-signature is made by the own SIG key of its time. The store
     * records that key's fingerprint as its signer. When \p own_fp differs
     * from the recorded signer, or no own key exists, the signature, its time
     * and the flag bits of every entry are cleared and \p own_fp becomes the
     * signer. A store without a recorded signer takes \p own_fp as its signer.
     * \param own_fp V4 fingerprint of the own SIG key, nullptr without one.
     * \return false if NVS fails.
     */
    bool dropSignaturesNotBy(const uint8_t* own_fp);

private:
    GpgRecvStore() = default;
    GpgRecvStore(const GpgRecvStore&) = delete;
    GpgRecvStore& operator=(const GpgRecvStore&) = delete;

    /// NVS key name of storage slot `slot` (0..kMaxKeys-1).
    static void slotKeyName(uint8_t slot, char out[16]);

    /// NVS key name of the Signature Packet that belongs to the entry `nvs_key`.
    static void packetKeyName(const char* nvs_key, char out[16]);

    /// Erase the Signature Packet that belongs to the entry `nvs_key`; one that
    /// is not there counts as erased. Returns false if NVS fails.
    static bool erasePacket(const char* nvs_key);

    /// Find the entry whose full V4 fingerprint equals `fp_v4`; fills its
    /// NVS key name and contents. Returns true if found.
    bool findByFingerprint(const uint8_t fp_v4[20], char name[16], gpg_recv_key_t* out);

    /// Name of the first unused slot. Returns false if all slots are used or NVS fails.
    bool freeKeyName(char out[16]);

    /// Read a blob into `out` by NVS key name. Returns true on success.
    bool readByName(const char* nvs_key, gpg_recv_key_t* out);

    /// Write a blob and commit. Returns true on success.
    bool writeByName(const char* nvs_key, const gpg_recv_key_t& key);
};

} // namespace cdc::mod_gpg
