/**
 * \file PluginStorage.h
 * \brief Mounts the FAT-FS partition that holds plugin .wasm + .meta files.
 *
 * Reads /vfat/system via the standard ESP-IDF VFS so PluginManager can list and
 * load installed plugins. Formats the partition only while it is blank
 * (erased flash) or at a place where no volume was set up before
 * (VolumeSetup.h); a volume that was set up is never formatted.
 *
 * The volume has one owner at a time: the badge's own FAT driver or a USB host
 * over mass storage (see VolumeOwnership.h). While the host holds it, every
 * badge file access fails; the first one after the host released it re-reads
 * the volume from flash.
 */

#pragma once

#include <array>
#include <cstdint>
#include <cstddef>
#include <optional>
#include <vector>
#include <string>

namespace cdc::plugin_manager {

class PluginStorage {
public:
    /// Largest accepted plugin binary in bytes.
    static constexpr size_t MAX_BINARY_BYTES = 2 * 1024 * 1024;
    /// Most plugins listPluginIds() returns.
    static constexpr size_t MAX_PLUGINS = 64;
    /// Most entries of the system folder listPluginIds() looks at.
    static constexpr size_t MAX_SYSTEM_ENTRIES = 1024;

    /**
     * \brief Mount the plugins partition. Formats it only while it is blank,
     *        and erases it before when no volume was set up at its place.
     * \return true on success.
     */
    static bool mount();

    /**
     * \brief True when the last mount() erased data of an earlier layout.
     */
    static bool emptiedByMount();

    /**
     * \brief Unmount the plugins partition (rarely used; mostly tests).
     */
    static void unmount();

    /**
     * \brief Returns the VFS path prefix, e.g. "/vfat".
     */
    static const char* basePath();

    /**
     * \brief Discover all installed plugin ids. A plugin is recognised by
     *        the presence of both `<id>.wasm` and `<id>.meta` files whose
     *        name is a valid plugin id (PluginId.h); other files are ignored.
     *        Looks at the first MAX_SYSTEM_ENTRIES entries of the system
     *        folder and returns at most MAX_PLUGINS ids.
     */
    static std::vector<std::string> listPluginIds();

    /**
     * \brief Returns the path that should be loaded for `<id>`: `<id>.aot` if
     *        it exists on disk, otherwise `<id>.wasm`.
     */
    static std::string binaryPath(const std::string& id);

    /**
     * \brief Returns the full VFS path of `<id>.wasm`.
     */
    static std::string wasmPath(const std::string& id);

    /**
     * \brief Returns the full VFS path of `<id>.aot`.
     */
    static std::string aotPath(const std::string& id);

    /**
     * \brief Returns the full VFS path of `<id>.meta`.
     */
    static std::string metaPath(const std::string& id);

    /**
     * \brief Returns the full VFS path of `<id>.lang` (translation overlay).
     */
    static std::string langPath(const std::string& id);

    /**
     * \brief Returns the full VFS path of `<id>.disabled`.
     */
    static std::string disabledPath(const std::string& id);

    /**
     * \brief Returns the full VFS path of the plugin's private data folder
     *        `data/<id>`.
     */
    static std::string dataDir(const std::string& id);

    /**
     * \brief Deletes the plugin's data folder with everything in it, at most
     *        MAX_DATA_DEPTH folder levels deep.
     * \param id Plugin id; an invalid id deletes nothing.
     * \return true when the folder is gone (or never existed).
     */
    static bool removeDataDir(const std::string& id);
    /// Folder levels removeDataDir() descends below the data folder.
    static constexpr uint8_t MAX_DATA_DEPTH = 8;

    /**
     * \brief True when the plugin has a persistent disabled marker.
     */
    static bool isDisabled(const std::string& id);

    /**
     * \brief Create or remove the persistent disabled marker for a plugin.
     */
    static bool setDisabled(const std::string& id, bool disabled);

    /// SHA-256 over the SHA-256 of the loadable binary (see binaryPath) and the SHA-256 of `<id>.meta`.
    using Fingerprint = std::array<uint8_t, 32>;

    /**
     * \brief Fingerprint of the plugin as it is on disk now.
     * \return The fingerprint, or nullopt when a file cannot be read.
     */
    static std::optional<Fingerprint> fingerprint(const std::string& id);

    /**
     * \brief Fingerprint of a plugin already read into memory, the same value
     *        fingerprint() gives for files with these contents.
     * \return The fingerprint, or nullopt on a hash error.
     */
    static std::optional<Fingerprint> fingerprintOf(const std::string& binary, const std::string& meta);

    /**
     * \brief True when the user confirmed some version of plugin \p id.
     */
    static bool hasConfirmation(const std::string& id);

    /**
     * \brief True when the user confirmed the plugin's permissions for exactly
     *        the files on disk now. A changed binary or manifest is unconfirmed.
     */
    static bool isConfirmed(const std::string& id);

    /**
     * \brief True when \p fp is the confirmed fingerprint of \p id.
     */
    static bool isConfirmed(const std::string& id, const Fingerprint& fp);

    /**
     * \brief Persist \p fp in NVS as the confirmed fingerprint of \p id.
     */
    static bool setConfirmed(const std::string& id, const Fingerprint& fp);

    /**
     * \brief Removes the confirmation of \p id from NVS.
     * \return true when none is stored any more.
     */
    static bool clearConfirmed(const std::string& id);

    /**
     * \brief The user's switch for the triggers of \p id (PluginTrigger.h), on by default.
     */
    static bool triggerEnabled(const std::string& id);

    /**
     * \brief Stores the switch in NVS; an entry exists only while it is off.
     */
    static bool setTriggerEnabled(const std::string& id, bool enabled);

    /**
     * \brief Returns the free and total bytes on the plugins partition.
     */
    static bool stats(uint64_t& free_bytes, uint64_t& total_bytes);

    // --- USB Mass Storage block access (vfat wear-levelling device) ---

    /**
     * \brief Logical sector size of the vfat volume in bytes (MSC block size).
     * \return Sector size, or 0 when not mounted.
     */
    static uint16_t blockSize();

    /**
     * \brief Total accessible size of the vfat volume in bytes.
     * \return Volume size, or 0 when not mounted.
     */
    static uint64_t blockTotalBytes();

    /**
     * \brief Reads raw bytes from the wear-levelling logical space for the
     *        USB host. Fails unless the host holds the volume.
     * \param lba Logical block address (in blockSize() units).
     * \param offset Byte offset added inside the block.
     * \param buf Destination buffer.
     * \param len Number of bytes to read.
     * \return true on success (bounds-checked against the volume size).
     */
    static bool blockRead(uint32_t lba, uint32_t offset, void* buf, uint32_t len);

    /**
     * \brief Erases and writes raw bytes to the wear-levelling logical space
     *        for the USB host. Fails unless the host holds the volume.
     *
     * \p offset must be 0 and \p len a multiple of blockSize(); the addressed
     * range is erased then written, matching the FATFS-over-WL sector semantics.
     * \param lba Logical block address (in blockSize() units).
     * \param offset Byte offset inside the block (must be 0).
     * \param buf Source buffer.
     * \param len Number of bytes to write.
     * \return true on success (bounds-checked against the volume size).
     */
    static bool blockWrite(uint32_t lba, uint32_t offset, const void* buf, uint32_t len);

    // --- USB Mass Storage host-active gate ---

    /**
     * \brief Hands the volume to the USB host or returns it to the badge.
     *
     * Taking it makes every badge file access fail until the host releases it.
     * After the release the badge re-reads the volume on its next file access,
     * so host-written files become visible. Safe to call from any task.
     * \param active true when the host accesses the MSC LUN, false when it
     *        ejected it or the LUN is withdrawn.
     */
    static void setHostActive(bool active);

    /**
     * \brief Reports whether a USB host currently holds the volume over MSC.
     * \return true while badge file access fails.
     */
    static bool hostActive();

    /**
     * \brief Change counter of the volume: it grows with every mount, every
     *        sector the badge writes (file writes, deletes, renames) and every
     *        block a USB host writes. Readers that cache a file compare it to
     *        skip re-reading an unchanged volume. Safe to call from any task.
     * \return The counter; only its changes carry meaning (it wraps).
     */
    static uint32_t changeCount();

    /**
     * \brief Applies advisory read-only + hidden + system FAT attributes to the
     *        system folder so standard host file managers hide and protect it.
     *
     * Best-effort: skipped while hostActive(); failures are logged and ignored.
     */
    static void protectSystemDir();
};

}  // namespace cdc::plugin_manager
