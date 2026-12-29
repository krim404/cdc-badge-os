/**
 * \file KeyStore.h
 * \brief Key records and certificates in the NVS partition `keystore`.
 */
#pragma once

#include "nvs.h"

#include <cstddef>
#include <cstdint>
#include <mutex>

namespace cdc::core {

/**
 * \brief Named records in the flash partition `keystore`, one namespace per user.
 *
 * Two kinds of record, both one NVS blob, so a reset leaves either the old or
 * the new one:
 * - sealed (put(), get()): a type and a public part in clear, and a secret
 *   encrypted with AES-256-GCM. Namespace, name, format version, type and
 *   public part are authenticated, so a record cannot be changed, renamed or
 *   moved. The key comes from the device secret in the secure element
 *   (PinManager::deriveStorageKey()) and is derived anew for every call.
 *   Writing back an older copy of the whole record is not detected.
 * - plain (putBlob(), getBlob()): public data such as certificates, neither
 *   encrypted nor authenticated.
 *
 * The partition is formatted once, before its first use. A marker in the main
 * NVS (namespace `keystore`, key `formatted`), stored after the format,
 * records that. With the marker present an init error leaves the partition as
 * it is and the store unavailable. The full wipe erases the main NVS and with
 * it the marker, then this partition; the next boot formats again.
 *
 * Every method is safe to call from any task with a stack in internal RAM:
 * one mutex covers each call.
 */
class KeyStore {
public:
    static constexpr const char* PARTITION = "keystore";
    /// Namespace of the format marker in the main NVS; without it the next boot formats the partition.
    static constexpr const char* MARKER_NS = "keystore";

    enum class State : uint8_t {
        NO_PARTITION,      ///< The partition table has no such partition.
        FAULT,             ///< Not initialized, or init() failed.
        NO_DEVICE_SECRET,  ///< No badge PIN was set yet, so there is no key to seal with.
        READY
    };

    enum class Result : uint8_t {
        OK,
        NOT_FOUND,
        UNAVAILABLE,       ///< state() is not READY, or the device secret cannot be read.
        FULL,              ///< No room for the record; the old one is unchanged.
        DAMAGED,           ///< Not a record of this format, changed, or sealed with another device secret.
        BUFFER_TOO_SMALL,
        FAILED             ///< NVS, memory, random or crypto error, or an invalid name.
    };

    static KeyStore& instance();

    /**
     * \brief Opens the partition; formats it when the marker is absent.
     *
     * Runs once at boot, after a pending full wipe.
     * \return `true` when the partition is usable.
     */
    bool init();

    State state() const;

    /**
     * \brief Seals \p secret and stores the record, replacing one of the same name.
     * \param ns Namespace, 1 to 15 characters.
     * \param name Record name, 1 to 15 characters.
     * \param type Meaning defined by the caller, for example the key algorithm.
     * \param pub Public part, up to 65535 bytes; may be null when \p pubLen is 0.
     */
    [[nodiscard]] Result put(const char* ns, const char* name, uint8_t type, const uint8_t* pub, size_t pubLen,
                             const uint8_t* secret, size_t secretLen);

    /**
     * \brief Reads and opens a sealed record.
     * \param[in,out] pubLen Capacity of \p pub; the length on OK.
     * \param[in,out] secretLen Capacity of \p secret; the length on OK.
     *
     * The outputs are valid on OK only; \p secret then holds a secret the
     * caller wipes. \p pub and \p secret do not overlap.
     */
    [[nodiscard]] Result get(const char* ns, const char* name, uint8_t* type, uint8_t* pub, size_t* pubLen,
                             uint8_t* secret, size_t* secretLen);

    /** \brief Stores public data as it is. */
    [[nodiscard]] Result putBlob(const char* ns, const char* name, const uint8_t* data, size_t len);

    /** \param[in,out] len Capacity of \p out; the length on OK. */
    [[nodiscard]] Result getBlob(const char* ns, const char* name, uint8_t* out, size_t* len);

    /** \brief Erases one record of either kind; needs no device secret. */
    Result erase(const char* ns, const char* name);

    /** \brief Erases every record of a namespace; needs no device secret. */
    Result eraseNamespace(const char* ns);

    /**
     * \brief Names of the records in a namespace, in no particular order.
     * \return Number of names written, at most \p max.
     */
    size_t list(const char* ns, char (*names)[NVS_KEY_NAME_MAX_SIZE], size_t max);

private:
    KeyStore() = default;

    State stateLocked() const;
    /** \brief Stores one blob when the partition has room for it. */
    Result write(const char* ns, const char* name, const uint8_t* data, size_t len);

    mutable std::mutex mutex_;
    State partition_ = State::FAULT;  ///< READY once the partition is open.
};

}  // namespace cdc::core
