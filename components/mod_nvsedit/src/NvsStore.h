/**
 * \file
 * \brief NVS access of the NVS browser: listing, value preview and deletion
 *        on the default NVS partition.
 */
#pragma once

#include <cstddef>
#include <cstdint>

#include "nvs.h"

namespace cdc::mod_nvsedit {

/// Namespace or key name with its terminator.
using NvsName = char[NVS_KEY_NAME_MAX_SIZE];

/**
 * \brief Collects every namespace name once, in iteration order.
 * \param out Destination names.
 * \param max Capacity of `out`.
 * \return Number of names written; stops at `max` or on an NVS error.
 */
uint8_t listNamespaces(NvsName* out, uint8_t max);

/**
 * \brief Collects the keys of one namespace with their types.
 * \param ns Namespace name.
 * \param keys Destination key names.
 * \param types Destination types, parallel to `keys`.
 * \param max Capacity of `keys` and `types`.
 * \return Number of keys written; stops at `max` or on an NVS error.
 */
uint8_t listKeys(const char* ns, NvsName* keys, nvs_type_t* types, uint8_t max);

/**
 * \brief Returns whether the browser may delete in a namespace. The wipe
 *        markers in core::kBootProfileNs and the format marker of the key store are never deletable.
 */
bool isDeletableNamespace(const char* ns);

/**
 * \brief Deletes one key and commits.
 * \return `true` on success; `false` for a namespace that is not deletable.
 */
bool deleteKey(const char* ns, const char* key);

/**
 * \brief Deletes every key of a namespace and commits.
 * \return `true` on success; `false` for a namespace that is not deletable.
 */
bool deleteNamespace(const char* ns);

/**
 * \brief Writes a preview of one value into `buf`. Integers are shown in
 *        decimal (unsigned types also in hex); strings and blobs only by
 *        their length, so no stored secret reaches the screen.
 * \param ns Namespace name.
 * \param key Key name.
 * \param type Stored type of the key.
 * \param buf Destination text, always terminated.
 * \param bufLen Size of `buf` in bytes, at least 1.
 */
void formatValue(const char* ns, const char* key, nvs_type_t type, char* buf, size_t bufLen);

/** \brief Returns a short name for an NVS type ("u8", "str", "blob", ...). */
const char* typeName(nvs_type_t type);

} // namespace cdc::mod_nvsedit
