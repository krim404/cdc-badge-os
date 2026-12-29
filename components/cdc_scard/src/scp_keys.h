/**
 * \file scp_keys.h
 * \brief Keys of the Security Domain in the key store, namespace `sd`.
 *
 * A key is named by its key identifier (KID) and key version number (KVN).
 * Every record is sealed. The factory state is the SCP03 key set FF, whose
 * three keys are public, and a new SCP11b key 13/01 with a self-signed
 * certificate. It is made at the first use of the Security Domain and by
 * reset(); a record that is written last tells that it is complete.
 *
 * All functions run on the CCID worker under the dispatcher lock.
 */
#pragma once

#include "cdc_core/Crypto.h"
#include "cdc_core/KeyStore.h"
#include "cdc_scard/scp_crypto.h"

#include <cstddef>
#include <cstdint>

namespace cdc::scard::keys {

using Result = core::KeyStore::Result;

inline constexpr uint8_t KID_SCP03 = 0x01;       ///< K-ENC; K-MAC is 02, K-DEK 03, always as a set.
inline constexpr uint8_t KID_SCP03_LAST = 0x03;
inline constexpr uint8_t KID_SCP11A = 0x11;
inline constexpr uint8_t KID_SCP11B = 0x13;
inline constexpr uint8_t KID_SCP11C = 0x15;
inline constexpr uint8_t KVN_FACTORY = 0xFF;     ///< Of the public SCP03 key set.
inline constexpr uint8_t KVN_MAX = 0x7F;         ///< Highest version a host can store.

inline constexpr size_t MAX = 16;                ///< Keys and key sets together.
inline constexpr size_t CHAIN_MAX = 4096;        ///< Certificates of one key.
inline constexpr size_t ALLOWLIST_MAX = 1024;
inline constexpr size_t ISSUER_MAX = 32;

enum class Kind : uint8_t {
    None,
    Scp03,      ///< Set of three AES-128 keys.
    Private,    ///< P-256 key of the badge for SCP11a, b or c.
    Authority,  ///< P-256 public key of a CA for the certificates of a host (KID 10, 20 to 2F).
};

Kind kindOf(uint8_t kid);

struct Ref {
    uint8_t kid;
    uint8_t kvn;
    bool operator==(const Ref& o) const { return kid == o.kid && kvn == o.kvn; }
};

struct StaticKeys {
    uint8_t enc[SCP_KEY_LEN];
    uint8_t mac[SCP_KEY_LEN];
    uint8_t dek[SCP_KEY_LEN];
};

struct PrivateKey {
    uint8_t scalar[crypto::P256_SCALAR_LEN];
    uint8_t point[crypto::P256_POINT_LEN];
};

/** \brief Data stored with a key. */
enum class Attribute : char {
    Chain = 'c',      ///< Certificates of a private key, DER, leaf last.
    Allowlist = 'a',  ///< Certificate serial numbers a CA key accepts, as 93 TLVs.
    Issuer = 's',     ///< Subject key identifier of the CA of a key.
};

/** \brief Makes the factory keys when there are none yet. `false` while the key store is not usable. */
[[nodiscard]] bool ready();
/** \brief Erases everything and makes the factory keys. */
[[nodiscard]] bool reset();

/** \brief The stored keys, ordered by KID and KVN. \param out MAX entries. */
size_t list(Ref* out);
bool exists(Ref ref);

[[nodiscard]] Result loadStatic(uint8_t kvn, StaticKeys* out);
[[nodiscard]] Result loadPrivate(Ref ref, PrivateKey* out);
[[nodiscard]] Result loadAuthority(Ref ref, uint8_t point[crypto::P256_POINT_LEN]);

/** \brief Stores a key without attributes. FULL when it would be one more than MAX. */
[[nodiscard]] Result storeStatic(uint8_t kvn, const StaticKeys& keys);
[[nodiscard]] Result storePrivate(Ref ref, const PrivateKey& key);
[[nodiscard]] Result storeAuthority(Ref ref, const uint8_t point[crypto::P256_POINT_LEN]);

/** \brief Erases a key and its attributes. */
[[nodiscard]] Result remove(Ref ref);

/** \param[in,out] len Capacity of \p out; the length on OK. */
[[nodiscard]] Result loadAttribute(Ref ref, Attribute which, uint8_t* out, size_t* len);
/** \brief Stores an attribute; an empty one is erased. */
[[nodiscard]] Result storeAttribute(Ref ref, Attribute which, const uint8_t* data, size_t len);

}  // namespace cdc::scard::keys
