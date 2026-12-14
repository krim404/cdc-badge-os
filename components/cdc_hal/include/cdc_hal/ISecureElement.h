#pragma once

#include "cdc_core/IService.h"
#include <cstdint>
#include <cstddef>

namespace cdc::hal {

/**
 * ECC curve types
 */
enum class EccCurve : uint8_t {
    P256,       // NIST P-256 (secp256r1)
    ED25519     // Ed25519
};

/** \brief Module-level curve byte of Ed25519. */
inline constexpr uint8_t CURVE_BYTE_ED25519 = 0;
/** \brief Module-level curve byte of P-256. */
inline constexpr uint8_t CURVE_BYTE_P256 = 1;

/**
 * \brief Maps an EccCurve to the module-level curve byte.
 * \param c Curve identifier.
 * \return \ref CURVE_BYTE_ED25519 or \ref CURVE_BYTE_P256.
 */
inline uint8_t curveByte(EccCurve c) {
    return (c == EccCurve::ED25519) ? CURVE_BYTE_ED25519 : CURVE_BYTE_P256;
}

/**
 * \brief Maps a module-level curve byte to its EccCurve enum.
 * \param b Curve byte.
 * \param out Receives the curve; untouched when \p b is unknown.
 * \return `false` for a byte that names no supported curve.
 */
inline bool curveFromByte(uint8_t b, EccCurve* out) {
    switch (b) {
        case CURVE_BYTE_ED25519: *out = EccCurve::ED25519; return true;
        case CURVE_BYTE_P256:    *out = EccCurve::P256;    return true;
        default:                 return false;
    }
}

/**
 * Secure Element operation result
 */
enum class SeResult : uint8_t {
    OK,                 // Success
    ERROR,              // Generic error
    SESSION_REQUIRED,   // No active session
    SLOT_EMPTY,         // Key slot is empty
    SLOT_OCCUPIED,      // Slot already has a key
    INVALID_PARAM,      // Invalid parameter
    ALARM_MODE,         // Chip in alarm mode (tamper detected)
    NOT_SUPPORTED       // Operation not supported
};

/**
 * Secure Element interface (TROPIC01)
 *
 * Provides:
 * - ECC key storage (32 slots)
 * - ECDSA/EdDSA signing
 * - R-Memory storage (512 slots, getRmemSlotSize() bytes each, between
 *   RMEM_SLOT_SIZE and RMEM_SLOT_SIZE_MAX)
 * - Hardware TRNG
 */
class ISecureElement : public core::IService {
public:
    // Slot limits
    static constexpr uint8_t ECC_SLOT_COUNT = 32;
    static constexpr uint16_t RMEM_SLOT_COUNT = 512;
    // Minimum guaranteed slot size across all supported TROPIC01 Application
    // FW versions. Use for static layouts that must remain stable when the
    // chip is reflashed with older FW; query getRmemSlotSize() for the actual
    // runtime capability.
    static constexpr uint16_t RMEM_SLOT_SIZE = 444;
    // Stack-buffer ceiling sized for the largest known FW (>= 2.0 reports 475).
    static constexpr uint16_t RMEM_SLOT_SIZE_MAX = 475;
    static constexpr uint8_t RMEM_NAME_LEN = 16;

    virtual ~ISecureElement() = default;

    // === Session Management ===

    /**
     * Start secure session (required before operations)
     */
    virtual bool sessionStart() = 0;

    /**
     * End secure session
     */
    virtual void sessionEnd() = 0;

    /**
     * Check if session is active
     */
    virtual bool isSessionActive() const = 0;

    // === Pairing-Key (SH0) Management: DANGEROUS, IRREVERSIBLE ===
    //
    // These touch the TROPIC01 I-Memory pairing-key slots (0-3). A write to a
    // slot can happen only ONCE; an invalidate is PERMANENT. Used solely by the
    // host-driven provisioning tool (tools/provision.py) to rotate the SH0 sync
    // key away from the public libtropic production key. Never call from normal
    // firmware flows. See the production hardening guide
    // (website/src/content/docs/dev/production-hardening.md).

    /**
     * Write a host public pairing key into a currently EMPTY pairing slot.
     * One-shot per slot; a slot that already holds a key cannot be rewritten.
     * @param slot Pairing-key slot index (0-3). The slot the running firmware
     *             authenticates with is rejected to avoid locking out the chip.
     * @param pub 32-byte X25519 public key.
     */
    virtual SeResult pairingKeyWrite(uint8_t slot, const uint8_t pub[32]) = 0;

    /**
     * PERMANENTLY invalidate a pairing-key slot. The slot is dead forever after
     * this; invalidating all four slots bricks the secure element.
     * @param slot Pairing-key slot index (0-3). The active slot is rejected.
     */
    virtual SeResult pairingKeyInvalidate(uint8_t slot) = 0;

    /**
     * Pairing-key slot (0-3) the running firmware authenticates with (SH0).
     * Reported over serial (VERSION) so the provisioning tool can verify a
     * rotated key is actually in use before it invalidates the old slot.
     */
    virtual uint8_t activePairingSlot() const = 0;

    /**
     * Put chip to sleep. Ends the secure session; the next operation wakes the
     * chip and sets a new session up. Called before light and deep sleep.
     * Does nothing while fwUpdateRecommended() is true or the version is
     * unknown: the chip then stays awake.
     */
    virtual void sleep() = 0;

    // === ECC Key Operations ===

    /**
     * Generate new ECC key pair
     * @param slot Slot number (0-31)
     * @param curve Curve type
     */
    virtual SeResult eccGenerate(uint8_t slot, EccCurve curve) = 0;

    /**
     * Import existing private key
     * @param slot Slot number
     * @param privKey Private key bytes (32 bytes)
     * @param curve Curve type
     */
    virtual SeResult eccImport(uint8_t slot, const uint8_t* privKey, EccCurve curve) = 0;

    /**
     * Get public key from slot
     * @param slot Slot number
     * @param pubKey Output buffer, 64 bytes: P256 writes X||Y without the
     *               0x04 prefix, Ed25519 writes 32 bytes
     * @param curve Output: curve type of key
     */
    virtual SeResult eccGetPublicKey(uint8_t slot, uint8_t* pubKey, EccCurve* curve = nullptr) = 0;

    /**
     * Delete key from slot
     */
    virtual SeResult eccDelete(uint8_t slot) = 0;

    /**
     * Check if slot has a key
     * @return false only when the chip reports the slot empty; a slot whose
     *         state cannot be read counts as used
     */
    virtual bool eccSlotUsed(uint8_t slot) const = 0;

    // === Signing Operations ===

    /**
     * ECDSA signature (P-256). Implementation hashes the message internally
     * with SHA-256; callers MUST NOT pre-hash.
     * @param slot Key slot
     * @param msg Message to sign (arbitrary length)
     * @param msgLen Message length in bytes
     * @param sig Output signature (raw R||S, 64 bytes)
     * @param sigLen Output signature length
     */
    virtual SeResult ecdsaSign(uint8_t slot, const uint8_t* msg, size_t msgLen,
                               uint8_t* sig, size_t* sigLen) = 0;

    /**
     * ECDSA signature (P-256) over a caller-supplied 32-byte digest. No
     * internal hashing; use when the protocol delivers a pre-hashed value
     * (e.g. PIV GENERAL AUTHENTICATE).
     * @param slot Key slot
     * @param digest 32-byte digest to sign
     * @param sig Output signature (raw R||S, 64 bytes)
     * @param sigLen Output signature length
     */
    virtual SeResult ecdsaSignDigest(uint8_t slot, const uint8_t digest[32],
                                     uint8_t* sig, size_t* sigLen) = 0;

    /**
     * EdDSA signature (Ed25519)
     * @param slot Key slot
     * @param msg Message to sign
     * @param msgLen Message length, 1-4096 bytes; INVALID_PARAM otherwise
     * @param sig Output signature (64 bytes)
     */
    virtual SeResult eddsaSign(uint8_t slot, const uint8_t* msg, size_t msgLen,
                               uint8_t* sig) = 0;

    // === R-Memory Operations ===

    /**
     * Read from R-Memory slot
     * @param slot Slot number (0-511)
     * @param data Output buffer
     * @param maxLen Buffer size
     * @param actualLen Output: actual data length
     * @return SLOT_EMPTY for an empty slot regardless of maxLen,
     *         INVALID_PARAM when the stored data is longer than maxLen
     */
    virtual SeResult rmemRead(uint16_t slot, uint8_t* data, uint16_t maxLen,
                              uint16_t* actualLen) = 0;

    /**
     * Write to R-Memory slot
     * @param slot Slot number
     * @param data Data to write
     * @param len Data length (at most getRmemSlotSize() bytes)
     */
    virtual SeResult rmemWrite(uint16_t slot, const uint8_t* data, uint16_t len) = 0;

    /**
     * Erase R-Memory slot
     */
    virtual SeResult rmemErase(uint16_t slot) = 0;

    // === R-Memory Header Helpers ===

    /**
     * Header of a record written by rmemWriteWithHeader. `crc` is the CRC-32
     * (IEEE 802.3) over the header with `crc` set to zero, followed by the
     * payload. `slot` is the slot the record belongs to.
     */
    struct __attribute__((packed)) RMemHeader {
        uint8_t magic;
        uint32_t crc;
        uint8_t moduleId;
        uint8_t flags;
        char name[RMEM_NAME_LEN];
        uint16_t payloadLen;
        uint16_t slot;
    };

    /**
     * Write R-Memory slot with common header + payload.
     *
     * An empty `slot` is written directly. A `slot` that holds data is
     * replaced through the journal slot (tropic_map::RMEM_SLOT_JOURNAL): the
     * record goes to the journal first, then to `slot`, and the journal is
     * erased last. Every R-Memory operation first completes a record the
     * journal still holds, so an interruption at any point leaves `slot` with
     * the old or the new record. An interrupted write into an empty `slot` can
     * leave a partial record there, which rmemReadWithHeader reports as ERROR.
     * @param slot Slot number, not the journal slot
     * @return OK once `slot` holds the new record. On an error `slot` keeps the
     *         old record, or receives the new one with the next R-Memory
     *         operation when the journal copy was complete. ERROR without
     *         touching the chip while the supply cannot carry the write
     *         (IPowerManager::isWriteSafe()).
     */
    virtual SeResult rmemWriteWithHeader(uint16_t slot, uint8_t moduleId,
                                         const char* name, uint8_t flags,
                                         const uint8_t* payload, uint16_t payloadLen) = 0;

    /**
     * Read R-Memory slot with common header + payload
     * @return ERROR when the record fails its CRC or belongs to another slot
     */
    virtual SeResult rmemReadWithHeader(uint16_t slot, RMemHeader* headerOut,
                                        uint8_t* payloadOut, uint16_t payloadMax,
                                        uint16_t* payloadLenOut) = 0;

    // === Random Number Generator ===

    /**
     * Get random bytes from hardware TRNG, with ESP32 TRNG fallback when the
     * secure-element session is unavailable. A WARN is logged on fallback.
     * @param buffer Output buffer
     * @param size Number of bytes
     * @return true if the buffer was filled (from either source)
     */
    virtual bool getRandom(uint8_t* buffer, uint16_t size) = 0;

    /**
     * Get random bytes from hardware TRNG without falling back. Returns false
     * (and leaves the buffer untouched) when the TROPIC TRNG cannot be reached
     * or returns an error. Use for keys/seeds where software RNG is unacceptable.
     * @param buffer Output buffer
     * @param size Number of bytes
     * @return true only when bytes originated from the secure-element TRNG
     */
    virtual bool getRandomStrict(uint8_t* buffer, uint16_t size) = 0;

    // === Diagnostics ===

    /**
     * Get chip serial number
     */
    virtual bool getChipId(uint8_t* serialNum, uint8_t size) = 0;

    /**
     * Get firmware version, read once at init(). Buffers receive the 4-byte
     * version as reported by the chip: index 3 = major, 2 = minor, 1 = patch,
     * 0 = build.
     * @return false when the version could not be read
     */
    virtual bool getFwVersion(uint8_t riscvVer[4], uint8_t spectVer[4]) = 0;

    /**
     * Whether the RISC-V firmware read at init() is older than
     * FEATURE_TR01_RISCV_FW_MIN_MAJOR.MINOR.PATCH (cdc_core/feature_flags.h),
     * so a firmware update is recommended. False when the version is unknown.
     */
    virtual bool fwUpdateRecommended() const = 0;

    /**
     * Get the user-data R-Memory slot size in bytes as reported by the chip
     * for the running Application FW. Always >= RMEM_SLOT_SIZE and
     * <= RMEM_SLOT_SIZE_MAX.
     */
    virtual uint16_t getRmemSlotSize() const = 0;
};

// Factory function to get secure element instance
ISecureElement* getSecureElementInstance();

} // namespace cdc::hal
