#pragma once

#include <cstdint>
#include <cstddef>

#ifdef __cplusplus
extern "C" {
#endif

/**
 * \brief Key storage of the OpenPGP card on the TROPIC01.
 *
 * Every key role has two banks. ECC range (4 slots): the SIG key in one of
 * the first two slots, the AUT key in one of the last two. R-Memory range
 * (3 slots): the DEC record in one of the first two slots, the AES key (DO D5)
 * in the third. RSA range (12 slots): per role two banks of two slots each.
 * The bank of a role that does not hold its key is the spare: a replacement
 * key goes there and becomes active when the card state switches the bank, so
 * the old key stays usable until the new one is stored. The bank selection of
 * a role applies to its ECC and its RSA key alike.
 *
 * Private material is sealed with AES-256-GCM under a key derived from the
 * chip serial number and the slot. Records are written with
 * ISecureElement::rmemWriteWithHeader: a record replaced in place keeps its
 * old content until the new one is complete, and no write starts while the
 * supply cannot carry it.
 */

/** \brief Sets the ECC slot range; it must hold at least 4 slots. */
void gpg_storage_set_slot_range(uint16_t eccStart, uint16_t eccEnd);

/** \brief Sets the R-Memory range; it must hold at least 3 slots. */
void gpg_storage_set_rmem_range(uint16_t rmemStart, uint16_t rmemEnd);

/** \brief Returns `true` once the ECC and R-Memory ranges are valid. */
bool gpg_storage_ready(void);

/**
 * \brief Selects the active bank of each key role.
 * \param sig_alt SIG key in the second bank instead of the first.
 * \param dec_alt DEC key in the second bank instead of the first.
 * \param aut_alt AUT key in the second bank instead of the first.
 */
void gpg_storage_select_banks(bool sig_alt, bool dec_alt, bool aut_alt);

/** \brief ECC slot of the active SIG key, or GPG_STORAGE_NO_SLOT. */
uint8_t gpg_storage_sig_slot(void);

/** \brief ECC slot that receives a replacement SIG key, or GPG_STORAGE_NO_SLOT. */
uint8_t gpg_storage_sig_spare_slot(void);

/** \brief ECC slot of the active AUT key, or GPG_STORAGE_NO_SLOT. */
uint8_t gpg_storage_aut_slot(void);

/** \brief ECC slot that receives a replacement AUT key, or GPG_STORAGE_NO_SLOT. */
uint8_t gpg_storage_aut_spare_slot(void);

/** \brief Slot number returned while the ECC range is not valid. */
#define GPG_STORAGE_NO_SLOT 0xFF

/**
 * \brief Seals a DEC key (P-256 ECDH) into the active or the spare DEC slot.
 * \param spare Write the spare slot instead of the active one.
 * \param privkey 32-byte private scalar.
 * \param pubkey65 Matching public point, 0x04 || X || Y, stored in clear.
 * \return `true` once the record is stored.
 */
bool gpg_storage_save_dec_key(bool spare, const uint8_t* privkey, const uint8_t* pubkey65);

/** \brief Unseals the private scalar of the active DEC key (32 bytes). */
bool gpg_storage_load_dec_privkey(uint8_t* privkey_out);

/**
 * \brief Reads the public point of the active DEC key without unsealing the
 *        private scalar.
 * \param pubkey65_out 65-byte output, 0x04 || X || Y.
 */
bool gpg_storage_load_dec_pubkey(uint8_t* pubkey65_out);

/** \brief Returns `true` if the active DEC slot holds a DEC record. */
bool gpg_storage_has_dec_privkey(void);

/** \brief Returns `true` if the spare DEC slot holds a record that unseals. */
bool gpg_storage_check_spare_dec_key(void);

/** \brief Erases the active or the spare DEC slot. */
bool gpg_storage_delete_dec_key(bool spare);

/**
 * \brief Seals the AES key for PSO:DECIPHER / PSO:ENCIPHER (DO D5).
 * \param key AES key bytes.
 * \param key_len 16 or 32.
 */
bool gpg_storage_save_aes_key(const uint8_t* key, size_t key_len);

/**
 * \brief Unseals the AES key.
 * \param key_out Output buffer of at least 32 bytes.
 * \param key_len_out Receives 16 or 32.
 */
bool gpg_storage_load_aes_key(uint8_t* key_out, size_t* key_len_out);

/** \brief Returns `true` if an AES key record exists. */
bool gpg_storage_has_aes_key(void);

/** \brief Erases the AES key record. */
bool gpg_storage_delete_aes_key(void);

/** \brief Maximum serialized RSA private-key blob (RSA-4096 n_bits||e||p||q). */
#define GPG_RSA_BLOB_MAX 560

/**
 * \brief Sets the dedicated R-Memory range used for RSA private-key blobs.
 *
 * Distinct from the primary GPG range; carved as `mod_gpg_rsa` in the slot map.
 * It must hold at least 12 slots: per role two banks of two consecutive slots,
 * so an RSA-4096 blob can span the slots of its bank.
 * \param start First absolute R-Memory slot of the RSA pool.
 * \param end Last absolute R-Memory slot of the RSA pool.
 */
void gpg_storage_set_rsa_slot_range(uint16_t start, uint16_t end);

/**
 * \brief Seals an RSA private-key blob into the spare bank of a key role,
 *        erased before with gpg_storage_delete_rsa_key(). A record spanning
 *        both slots (RSA-3072, RSA-4096) is written tail first.
 * \param role 0 = SIG, 1 = DEC, 2 = AUT.
 * \param blob Serialized RSA private material.
 * \param blob_len Blob length (<= GPG_RSA_BLOB_MAX).
 * \return `true` on success.
 */
bool gpg_storage_save_rsa_key(uint8_t role, const uint8_t* blob, size_t blob_len);

/**
 * \brief Unseals the RSA private-key blob of the active bank of a key role.
 * \param role 0 = SIG, 1 = DEC, 2 = AUT.
 * \param blob_out Output buffer (>= GPG_RSA_BLOB_MAX bytes).
 * \param blob_cap Capacity of `blob_out`.
 * \param blob_len_out Receives the decrypted blob length.
 * \return `true` on success.
 */
bool gpg_storage_load_rsa_key(uint8_t role, uint8_t* blob_out, size_t blob_cap,
                              size_t* blob_len_out);

/** \brief Returns `true` if the spare bank of the role holds a record that unseals. */
bool gpg_storage_check_spare_rsa_key(uint8_t role);

/** \brief Returns `true` if the active bank of the role holds an RSA blob. */
bool gpg_storage_has_rsa_key(uint8_t role);

/**
 * \brief Returns `true` if any bank of any role or the AES slot is in use. A
 *        slot whose state cannot be read counts as used.
 */
bool gpg_storage_any_key(void);

/** \brief Erases both slots of the active or the spare RSA bank of the role. */
bool gpg_storage_delete_rsa_key(uint8_t role, bool spare);

#ifdef __cplusplus
}
#endif
