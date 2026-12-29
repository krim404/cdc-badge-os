/**
 * \file VolumeSetup.h
 * \brief Decides whether the partition `vfat` was ever set up as the volume of
 *        the badge, and orders the steps that set it up.
 *
 * NVS holds the place (offset and size) of the volume that was set up. A
 * partition at another place holds data of an earlier layout: it is erased and
 * formatted once. A volume that was set up is never formatted because its mount
 * failed. Header-only, so the host tests cut the power at every step.
 */
#pragma once

#include <cstdint>

namespace cdc::plugin_manager {

/// Place of `vfat` in the partition table of firmware 0.9.4, which stores no mark.
constexpr uint32_t UNMARKED_VOLUME_OFFSET = 0xDF0000;
constexpr uint32_t UNMARKED_VOLUME_SIZE = 0x200000;

/// Mark in NVS for a volume at this place.
constexpr uint64_t volumeMark(uint32_t offset, uint32_t size)
{
    return (static_cast<uint64_t>(offset) << 32) | size;
}

enum class MarkRead : uint8_t { Absent, Found, Unreadable };

/// True when the volume was set up. A mark that cannot be read counts as set up:
/// nothing is erased then.
constexpr bool volumeIsSetUp(uint32_t offset, uint32_t size, MarkRead read, uint64_t mark)
{
    if (offset == UNMARKED_VOLUME_OFFSET && size == UNMARKED_VOLUME_SIZE) return true;
    return read == MarkRead::Unreadable || (read == MarkRead::Found && mark == volumeMark(offset, size));
}

/// The steps on the hardware.
class VolumeOps {
public:
    virtual ~VolumeOps() = default;
    virtual bool isSetUp() = 0;
    virtual bool isBlank() = 0;
    /// Erases the whole partition.
    virtual bool erase() = 0;
    /// Mounts the volume; formats it only while its flash is erased.
    virtual bool mount() = 0;
    virtual void unmount() = 0;
    virtual bool storeMark() = 0;
};

enum class OpenResult : uint8_t {
    Failed,
    Mounted,
    Emptied,  ///< Mounted, after data of an earlier layout was erased.
};

/// Mounts the volume and sets it up before if needed. Without a stored mark the
/// next start would erase it, so it is not used then.
inline OpenResult openVolume(VolumeOps& ops)
{
    if (ops.isSetUp()) return ops.mount() ? OpenResult::Mounted : OpenResult::Failed;
    const bool blank = ops.isBlank();
    if (!blank && !ops.erase()) return OpenResult::Failed;
    if (!ops.mount()) return OpenResult::Failed;
    if (!ops.storeMark()) {
        ops.unmount();
        return OpenResult::Failed;
    }
    return blank ? OpenResult::Mounted : OpenResult::Emptied;
}

}  // namespace cdc::plugin_manager
