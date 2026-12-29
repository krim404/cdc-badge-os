/**
 * \file StorageQuota.h
 * \brief Per-plugin limits for NVS values and sandboxed files.
 *
 * Header-only so the host tests use the real arithmetic.
 */
#pragma once

#include "cdc_core/NvsSpace.h"

#include <cstddef>
#include <cstdint>

namespace cdc::plugin_manager {

/// Largest blob a plugin may store under one NVS key.
constexpr size_t PLUGIN_NVS_VALUE_MAX = 64 * 1024;

/// NVS entries one plugin namespace may occupy (160 KiB). NVS keeps the old
/// copy of a value until the new one is written, so both count: the quota
/// holds two copies of the largest blob and room for smaller values.
constexpr size_t PLUGIN_NVS_QUOTA_ENTRIES = 160 * 1024 / core::NVS_ENTRY_SIZE;

/// Largest file a plugin may write.
constexpr size_t PLUGIN_FILE_MAX = 128 * 1024;

/// Bytes the files in one plugin data folder may occupy.
constexpr uint64_t PLUGIN_FILES_QUOTA = 512 * 1024;

/// FAT cluster size of the vfat partition (4096-byte sectors, one per cluster).
constexpr uint64_t FAT_CLUSTER_SIZE = 4096;

/// True when a namespace holding `used` entries may add `entries` more.
constexpr bool nvsWriteFits(size_t used, size_t entries)
{
    return entries <= PLUGIN_NVS_QUOTA_ENTRIES && used <= PLUGIN_NVS_QUOTA_ENTRIES - entries;
}

/// Quota bytes a file of `size` bytes holds: whole clusters, at least one.
constexpr uint64_t fileQuotaBytes(uint64_t size)
{
    return (size == 0 ? 1 : core::ceilDiv(size, FAT_CLUSTER_SIZE)) * FAT_CLUSTER_SIZE;
}

/// True when a data folder whose other files hold `others` quota bytes may
/// take a file of `len` bytes.
constexpr bool fileWriteFits(uint64_t others, size_t len)
{
    return len <= PLUGIN_FILE_MAX && others <= PLUGIN_FILES_QUOTA - fileQuotaBytes(len);
}

}  // namespace cdc::plugin_manager
