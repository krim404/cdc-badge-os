/**
 * \file StorageQuota.h
 * \brief Per-plugin limits for NVS values and sandboxed files.
 *
 * Header-only and free of ESP-IDF dependencies so the host tests use the
 * real arithmetic.
 */
#pragma once

#include <cstddef>
#include <cstdint>

namespace cdc::plugin_manager {

/// Largest blob a plugin may store under one NVS key.
constexpr size_t PLUGIN_NVS_VALUE_MAX = 64 * 1024;

/// Size of one NVS entry (ESP-IDF NVS format).
constexpr size_t NVS_ENTRY_SIZE = 32;

/// Data bytes one NVS page holds for one blob chunk (125 entries).
constexpr size_t NVS_CHUNK_DATA_MAX = 4000;

/// NVS entries one plugin namespace may occupy (160 KiB). NVS keeps the old
/// copy of a value until the new one is written, so both count: the quota
/// holds two copies of the largest blob and room for smaller values.
constexpr size_t PLUGIN_NVS_QUOTA_ENTRIES = 160 * 1024 / NVS_ENTRY_SIZE;

/// Largest file a plugin may write.
constexpr size_t PLUGIN_FILE_MAX = 128 * 1024;

/// Bytes the files in one plugin data folder may occupy.
constexpr uint64_t PLUGIN_FILES_QUOTA = 512 * 1024;

/// FAT cluster size of the vfat partition (4096-byte sectors, one per cluster).
constexpr uint64_t FAT_CLUSTER_SIZE = 4096;

constexpr uint64_t ceilDiv(uint64_t n, uint64_t d) { return n / d + (n % d != 0); }

/// Upper bound of the NVS entries a blob of `len` bytes occupies: one index
/// entry, one header per chunk and the data entries. The first chunk may be a
/// short page tail, so there is at most one chunk more than full pages need.
constexpr size_t nvsBlobEntries(size_t len)
{
    const size_t chunks = ceilDiv(len, NVS_CHUNK_DATA_MAX) + 1;
    return 1 + 2 * chunks + ceilDiv(len, NVS_ENTRY_SIZE);
}

/// NVS entries a string of `len` characters occupies: header plus data with terminator.
constexpr size_t nvsStrEntries(size_t len) { return 1 + ceilDiv(len + 1, NVS_ENTRY_SIZE); }

/// NVS entries an integer value occupies.
constexpr size_t NVS_INT_ENTRIES = 1;

/// True when a namespace holding `used` entries may add `entries` more.
constexpr bool nvsWriteFits(size_t used, size_t entries)
{
    return entries <= PLUGIN_NVS_QUOTA_ENTRIES && used <= PLUGIN_NVS_QUOTA_ENTRIES - entries;
}

/// Quota bytes a file of `size` bytes holds: whole clusters, at least one.
constexpr uint64_t fileQuotaBytes(uint64_t size)
{
    return (size == 0 ? 1 : ceilDiv(size, FAT_CLUSTER_SIZE)) * FAT_CLUSTER_SIZE;
}

/// True when a data folder whose other files hold `others` quota bytes may
/// take a file of `len` bytes.
constexpr bool fileWriteFits(uint64_t others, size_t len)
{
    return len <= PLUGIN_FILE_MAX && others <= PLUGIN_FILES_QUOTA - fileQuotaBytes(len);
}

}  // namespace cdc::plugin_manager
