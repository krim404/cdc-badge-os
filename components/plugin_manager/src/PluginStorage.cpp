#include "plugin_manager/PluginStorage.h"
#include "plugin_manager/PluginId.h"
#include "plugin_manager/VolumeOwnership.h"
#include "plugin_manager/VolumeSetup.h"
#include "cdc_core/Crypto.h"
#include "cdc_core/FactoryReset.h"
#include "cdc_core/MainWatchdog.h"
#include "cdc_core/NvsSpace.h"
#include "cdc_core/Raii.h"
#include "cdc_core/feature_flags.h"
#include "cdc_log.h"
#include "cdc_ui/I18n.h"
#include "cdc_views/ToastView.h"

#include "esp_vfs.h"
#include "esp_vfs_fat.h"
#include "esp_partition.h"
#include "esp_timer.h"
#include "wear_levelling.h"
#include "ff.h"
#include "diskio_impl.h"
#include "diskio_wl.h"
#include "usb_badge/usb_msc_bounds.h"
#include "nvs.h"

#include <algorithm>
#include <atomic>
#include <cerrno>
#include <cstring>
#include <cstdio>
#include <dirent.h>
#include <sys/stat.h>

namespace cdc::plugin_manager {

static const char* TAG = "PLG_STO";
static const char* PARTITION_LABEL = "vfat";
static const char* MOUNT_POINT = "/vfat";
// System files (plugins, i18n) live in a "system" subfolder so the partition
// root is a safe, browsable user area.
static const char* SYSTEM_DIR = "/vfat/system";
// Folder below the mount point that holds one private data folder per plugin.
static const char* DATA_DIR_NAME = "data";
// NVS namespace of the confirmed plugin fingerprints. Only the firmware writes
// NVS; a USB host with mass storage access reaches the FAT volume only.
static const char* CONFIRM_NVS_NS = "pm_confirm";
// NVS namespace of the plugins whose triggers are switched off.
static const char* TRIGGER_OFF_NVS_NS = "pm_trigger_off";

// Mark of the volume that was set up (VolumeSetup.h), next to the wipe markers:
// no command deletes it, a full wipe does.
static const char* VOLUME_MARK_NVS_KEY = "vfat_place";

// Bytes flash_erased() reads per step.
static constexpr size_t BLANK_CHECK_BYTES = 512;
static constexpr uint8_t ERASED_BYTE = 0xFF;

// s_wl_handle and s_mounted change only inside s_owner.exclusive().
static wl_handle_t s_wl_handle = WL_INVALID_HANDLE;
static bool s_mounted = false;
// Set when mount() erased data of an earlier layout.
static bool s_emptied = false;
static VolumeOwnership s_owner;
// Bumped by every mount and every block write of the badge or the USB host.
static std::atomic<uint32_t> s_changeCount{0};

// FAT volume label shown to a USB host (uppercase per FAT label convention).
static const char* VOLUME_LABEL = "CDCBADGE";

// Erases and writes whole wear-levelling sectors starting at byte \p addr.
static bool wl_write_sectors(size_t addr, const void* buf, size_t len)
{
    return wl_erase_range(s_wl_handle, addr, len) == ESP_OK &&
           wl_write(s_wl_handle, addr, buf, len) == ESP_OK;
}

// FatFs disk driver of the badge's own mount. It reports the drive as not
// initialised while the badge's view is stale, so FatFs re-reads the volume
// from flash (without formatting) on its next access after a host session.
static DSTATUS badge_disk_status(BYTE)
{
    return s_owner.badgeStale() ? STA_NOINIT : 0;
}

static DSTATUS badge_disk_init(BYTE)
{
    return s_owner.badgeInit() ? 0 : STA_NOINIT;
}

static DRESULT badge_disk_read(BYTE, BYTE* buf, DWORD sector, UINT count)
{
    return s_owner.badgeAccess([&] {
        const size_t ss = wl_sector_size(s_wl_handle);
        return s_mounted && wl_read(s_wl_handle, sector * ss, buf, count * ss) == ESP_OK;
    }) ? RES_OK : RES_NOTRDY;
}

static DRESULT badge_disk_write(BYTE, const BYTE* buf, DWORD sector, UINT count)
{
    s_changeCount.fetch_add(1, std::memory_order_relaxed);
    return s_owner.badgeAccess([&] {
        const size_t ss = wl_sector_size(s_wl_handle);
        return s_mounted && wl_write_sectors(sector * ss, buf, count * ss);
    }) ? RES_OK : RES_NOTRDY;
}

static DRESULT badge_disk_ioctl(BYTE, BYTE cmd, void* buf)
{
    switch (cmd) {
    case CTRL_SYNC:
        return RES_OK;
    case GET_SECTOR_COUNT:
        *static_cast<DWORD*>(buf) = wl_size(s_wl_handle) / wl_sector_size(s_wl_handle);
        return RES_OK;
    case GET_SECTOR_SIZE:
        *static_cast<WORD*>(buf) = wl_sector_size(s_wl_handle);
        return RES_OK;
    default:
        return RES_ERROR;
    }
}

static const ff_diskio_impl_t BADGE_DISKIO = {
    .init = badge_disk_init,
    .status = badge_disk_status,
    .read = badge_disk_read,
    .write = badge_disk_write,
    .ioctl = badge_disk_ioctl,
};

// Step of the erase of the whole partition, and when and how often its progress shows.
static constexpr size_t ERASE_STEP_BYTES = 64 * 1024;
static constexpr int64_t PROGRESS_DELAY_US = 2 * 1000 * 1000;
static constexpr unsigned PROGRESS_STEP_PERCENT = 10;

// True when \p len bytes of the raw flash from \p start on are erased. Erased
// flash of an encrypted partition does not read as ERASED_BYTE through decryption.
static bool flash_erased(const esp_partition_t* part, size_t start, size_t len)
{
    uint8_t chunk[BLANK_CHECK_BYTES];
    for (size_t off = start; off < start + len; off += sizeof(chunk)) {
        if (esp_partition_read_raw(part, off, chunk, sizeof(chunk)) != ESP_OK ||
            !std::all_of(std::begin(chunk), std::end(chunk), [](uint8_t b) { return b == ERASED_BYTE; })) {
            return false;
        }
    }
    return true;
}

// True when the whole data area of the volume is erased flash: the partition was
// never formatted or was wiped. Any other content, a foreign file system
// included, is not blank. The wear levelling keeps its state behind the volume
// and one spare sector.
static bool volume_blank(const esp_partition_t* part)
{
    wl_handle_t wl = WL_INVALID_HANDLE;
    if (wl_mount(part, &wl) != ESP_OK) return false;
    const size_t dataBytes = wl_size(wl) + wl_sector_size(wl);
    const bool blank = flash_erased(part, 0, dataBytes);
    if (wl_unmount(wl) != ESP_OK) LOG_W(TAG, "wl_unmount after blank check failed");
    return blank;
}

// esp_vfs_fat assigns the FatFs drive number internally; locate ours by the
// presence of the system folder. Returns the drive index, or -1 if not found.
static int vfat_drive()
{
    FILINFO fno;
    char path[32];
    for (int d = 0; d < FF_VOLUMES; ++d) {
        snprintf(path, sizeof(path), "%d:/system", d);
        if (f_stat(path, &fno) == FR_OK) return d;
    }
    return -1;
}

// Set the FAT volume label so the host shows the drive as CDCBADGE instead of
// the fatfsgen default. Idempotent; skipped while a host holds the volume.
static void ensure_volume_label()
{
    if (!s_mounted || s_owner.hostActive()) return;
    const int drive = vfat_drive();
    if (drive < 0) return;
    char drv[16];
    snprintf(drv, sizeof(drv), "%d:", drive);
    char cur[16] = {0};
    if (f_getlabel(drv, cur, nullptr) == FR_OK && std::strcmp(cur, VOLUME_LABEL) == 0) {
        return;  // already correct
    }
    char lbl[24];
    snprintf(lbl, sizeof(lbl), "%d:%s", drive, VOLUME_LABEL);
    if (f_setlabel(lbl) == FR_OK) {
        LOG_I(TAG, "set vfat volume label to %s", VOLUME_LABEL);
    } else {
        LOG_W(TAG, "f_setlabel failed");
    }
}

// Erases the whole partition, blocks that are erased already excepted.
static bool erase_volume(const esp_partition_t* part)
{
    // The texts of a compiled-in language need no file.
    (void)::cdc::ui::I18n::instance().loadOverlay();
    const int64_t start = esp_timer_get_time();
    unsigned next = 0;
    bool shown = false;
    esp_err_t err = ESP_OK;
    for (size_t off = 0; err == ESP_OK && off < part->size; off += ERASE_STEP_BYTES) {
        ::cdc::core::mainWatchdogFeed();
        if (!flash_erased(part, off, ERASE_STEP_BYTES)) err = esp_partition_erase_range(part, off, ERASE_STEP_BYTES);
        const unsigned percent = static_cast<unsigned>((off + ERASE_STEP_BYTES) * 100 / part->size);
        if (esp_timer_get_time() - start < PROGRESS_DELAY_US || percent < next) continue;
        shown = true;
        next = percent + PROGRESS_STEP_PERCENT;
        char text[64];
        snprintf(text, sizeof(text), ::cdc::ui::tr("core.storage_preparing"), percent);
        ::cdc::ui::showToastTask(text);
    }
    if (shown) ::cdc::ui::hideToast();
    if (err != ESP_OK) LOG_E(TAG, "erase of %s failed: 0x%x", PARTITION_LABEL, err);
    return err == ESP_OK;
}

static MarkRead read_volume_mark(uint64_t& mark)
{
    ::cdc::core::NvsScope nvs(::cdc::core::kBootProfileNs, NVS_READONLY);
    const esp_err_t err = nvs ? nvs_get_u64(nvs, VOLUME_MARK_NVS_KEY, &mark) : nvs.status();
    if (err == ESP_OK) return MarkRead::Found;
    return err == ESP_ERR_NVS_NOT_FOUND ? MarkRead::Absent : MarkRead::Unreadable;
}

static bool store_volume_mark(uint64_t mark)
{
    ::cdc::core::NvsScope nvs(::cdc::core::kBootProfileNs, NVS_READWRITE);
    if (nvs && nvs_set_u64(nvs, VOLUME_MARK_NVS_KEY, mark) == ESP_OK && nvs.commit() == ESP_OK) return true;
    LOG_E(TAG, "cannot store the mark of the volume");
    return false;
}

static bool mount_volume(const esp_partition_t* part);

namespace {

class FlashVolumeOps : public VolumeOps {
public:
    explicit FlashVolumeOps(const esp_partition_t* part) : part_(part) {}
    bool isSetUp() override
    {
        uint64_t mark = 0;
        const MarkRead read = read_volume_mark(mark);
        return volumeIsSetUp(part_->address, part_->size, read, mark);
    }
    bool isBlank() override { return flash_erased(part_, 0, part_->size); }
    bool erase() override { return erase_volume(part_); }
    bool mount() override { return mount_volume(part_); }
    void unmount() override { PluginStorage::unmount(); }
    bool storeMark() override { return store_volume_mark(volumeMark(part_->address, part_->size)); }

private:
    const esp_partition_t* part_;
};

}  // namespace

bool PluginStorage::mount()
{
    if (s_mounted) return true;

    const esp_partition_t* part = esp_partition_find_first(
        ESP_PARTITION_TYPE_DATA, ESP_PARTITION_SUBTYPE_ANY, PARTITION_LABEL);
    if (!part) {
        LOG_E(TAG, "partition %s not found", PARTITION_LABEL);
        return false;
    }
    FlashVolumeOps ops(part);
    const OpenResult result = openVolume(ops);
    s_emptied = result == OpenResult::Emptied;
    return result != OpenResult::Failed;
}

bool PluginStorage::emptiedByMount()
{
    return s_emptied;
}

static bool mount_volume(const esp_partition_t* part)
{
    const esp_vfs_fat_mount_config_t cfg = {
        .format_if_mount_failed = volume_blank(part),
        .max_files = 5,
        .allocation_unit_size = CONFIG_WL_SECTOR_SIZE,
        .disk_status_check_enable = false,
        .use_one_fat = false,
    };

    wl_handle_t handle = WL_INVALID_HANDLE;
    esp_err_t err = esp_vfs_fat_spiflash_mount_rw_wl(MOUNT_POINT, PARTITION_LABEL, &cfg, &handle);
    if (err != ESP_OK) {
        LOG_E(TAG, "mount failed: 0x%x", err);
        return false;
    }

    ff_diskio_register(ff_diskio_get_pdrv_wl(handle), &BADGE_DISKIO);
    s_owner.exclusive([handle] {
        s_wl_handle = handle;
        s_mounted = true;
    });
    s_changeCount.fetch_add(1, std::memory_order_relaxed);
    LOG_I(TAG, "mounted %s on %s", PARTITION_LABEL, MOUNT_POINT);
    mkdir(SYSTEM_DIR, 0777);  // ensure the hidden system folder exists
    ensure_volume_label();
#if FEATURE_PLUGIN_SYSTEM_LOCK
    PluginStorage::protectSystemDir();
#endif
    return true;
}

void PluginStorage::unmount()
{
    if (!s_mounted) return;
    const wl_handle_t handle = s_wl_handle;
    s_owner.exclusive([] {
        s_mounted = false;
        s_wl_handle = WL_INVALID_HANDLE;
    });
    if (esp_vfs_fat_spiflash_unmount_rw_wl(MOUNT_POINT, handle) != ESP_OK) {
        LOG_W(TAG, "unmount of %s failed", MOUNT_POINT);
    }
}

const char* PluginStorage::basePath()
{
    return MOUNT_POINT;
}

static bool ends_with(const char* s, size_t s_len, const char* suffix, size_t suf_len)
{
    return s_len > suf_len && std::strcmp(s + s_len - suf_len, suffix) == 0;
}

std::vector<std::string> PluginStorage::listPluginIds()
{
    std::vector<std::string> ids;
    if (!s_mounted) return ids;

    DIR* dir = opendir(SYSTEM_DIR);
    if (!dir) {
        return ids;  // not yet created (fresh format) -> no plugins
    }

    std::vector<std::string> metas;
    for (size_t seen = 0; seen < MAX_SYSTEM_ENTRIES; ++seen) {
        const struct dirent* ent = readdir(dir);
        if (!ent) break;
        if (ent->d_type == DT_DIR) continue;
        const char* name = ent->d_name;
        const size_t len = std::strlen(name);
        std::vector<std::string>* out = &ids;
        std::string id;
        if (ends_with(name, len, ".aot", 4)) {
            id.assign(name, len - 4);
        } else if (ends_with(name, len, ".wasm", 5)) {
            id.assign(name, len - 5);
        } else if (ends_with(name, len, ".meta", 5)) {
            id.assign(name, len - 5);
            out = &metas;
        } else {
            continue;
        }
        if (!isValidPluginId(id.c_str(), id.size())) continue;   // e.g. a file a USB host created
        if (std::find(out->begin(), out->end(), id) == out->end()) out->push_back(std::move(id));
    }
    closedir(dir);

    ids.erase(std::remove_if(ids.begin(), ids.end(),
                             [&metas](const std::string& id) {
                                 return std::find(metas.begin(), metas.end(), id) == metas.end();
                             }),
              ids.end());
    if (ids.size() > MAX_PLUGINS) ids.resize(MAX_PLUGINS);
    return ids;
}

std::string PluginStorage::binaryPath(const std::string& id)
{
#if FEATURE_PLUGIN_AOT
    std::string aot = aotPath(id);
    struct stat st;
    if (stat(aot.c_str(), &st) == 0 && (st.st_mode & S_IFREG)) {
        return aot;
    }
#endif
    return wasmPath(id);
}

std::string PluginStorage::wasmPath(const std::string& id)
{
    return std::string(SYSTEM_DIR) + "/" + id + ".wasm";
}

std::string PluginStorage::aotPath(const std::string& id)
{
    return std::string(SYSTEM_DIR) + "/" + id + ".aot";
}

std::string PluginStorage::metaPath(const std::string& id)
{
    return std::string(SYSTEM_DIR) + "/" + id + ".meta";
}

std::string PluginStorage::langPath(const std::string& id)
{
    return std::string(SYSTEM_DIR) + "/" + id + ".lang";
}

std::string PluginStorage::disabledPath(const std::string& id)
{
    return std::string(SYSTEM_DIR) + "/" + id + ".disabled";
}

std::string PluginStorage::dataDir(const std::string& id)
{
    return std::string(MOUNT_POINT) + "/" + DATA_DIR_NAME + "/" + id;
}

// Deletes the folder at \p path and everything below it, descending at most
// \p depth levels. True when it is gone.
static bool removeTree(const std::string& path, uint8_t depth)
{
    DIR* dir = opendir(path.c_str());
    if (!dir) return errno == ENOENT;
    std::vector<std::pair<std::string, bool>> entries;  // name, is a folder
    while (struct dirent* e = readdir(dir)) {
        if (std::strcmp(e->d_name, ".") == 0 || std::strcmp(e->d_name, "..") == 0) continue;
        entries.emplace_back(e->d_name, e->d_type == DT_DIR);
    }
    closedir(dir);
    bool ok = true;
    for (const auto& [name, isDir] : entries) {
        const std::string entry = path + "/" + name;
        if (isDir && depth == 0) {
            ok = false;
            continue;
        }
        if (!(isDir ? removeTree(entry, depth - 1) : std::remove(entry.c_str()) == 0)) ok = false;
    }
    return rmdir(path.c_str()) == 0 && ok;
}

bool PluginStorage::removeDataDir(const std::string& id)
{
    if (!isValidPluginId(id.c_str())) return false;
    return removeTree(dataDir(id), MAX_DATA_DEPTH);
}

bool PluginStorage::isDisabled(const std::string& id)
{
    struct stat st;
    const std::string path = disabledPath(id);
    return stat(path.c_str(), &st) == 0 && (st.st_mode & S_IFREG);
}

bool PluginStorage::setDisabled(const std::string& id, bool disabled)
{
    const std::string path = disabledPath(id);
    if (!disabled) {
        errno = 0;
        return std::remove(path.c_str()) == 0 || errno == ENOENT;
    }

    auto fp = ::cdc::core::openFile(path.c_str(), "wb");
    if (!fp) return false;
    static constexpr char kMarker[] = "disabled\n";
    return std::fwrite(kMarker, 1, sizeof(kMarker) - 1, fp.get()) == sizeof(kMarker) - 1;
}

// SHA-256 of the whole file at `path`. False when it cannot be read or is
// larger than MAX_BINARY_BYTES.
static bool sha256_file(const std::string& path, PluginStorage::Fingerprint& out)
{
    auto fp = ::cdc::core::openFile(path.c_str(), "rb");
    if (!fp) return false;
    ::cdc::crypto::Hasher hasher(::cdc::crypto::Hash::Sha256);
    uint8_t chunk[512];
    size_t n;
    size_t total = 0;
    while (total <= PluginStorage::MAX_BINARY_BYTES &&
           (n = std::fread(chunk, 1, sizeof(chunk), fp.get())) > 0) {
        hasher.update(chunk, n);
        total += n;
    }
    return hasher.finish(out.data()) && std::ferror(fp.get()) == 0 && total <= PluginStorage::MAX_BINARY_BYTES;
}

// Fingerprint of a plugin from the digests of its two files. Each file has its
// own digest, so the fingerprint fixes where the binary ends and the manifest
// begins. nullopt on a hash error.
static std::optional<PluginStorage::Fingerprint> combineDigests(const PluginStorage::Fingerprint& binary,
                                                                const PluginStorage::Fingerprint& meta)
{
    uint8_t both[2 * std::tuple_size<PluginStorage::Fingerprint>::value];
    std::memcpy(both, binary.data(), binary.size());
    std::memcpy(both + binary.size(), meta.data(), meta.size());
    PluginStorage::Fingerprint out{};
    if (!::cdc::crypto::sha256(both, sizeof(both), out.data())) return std::nullopt;
    return out;
}

std::optional<PluginStorage::Fingerprint> PluginStorage::fingerprint(const std::string& id)
{
    Fingerprint binary, meta;
    if (!sha256_file(binaryPath(id), binary) || !sha256_file(metaPath(id), meta)) {
        return std::nullopt;
    }
    return combineDigests(binary, meta);
}

std::optional<PluginStorage::Fingerprint> PluginStorage::fingerprintOf(const std::string& binary,
                                                                       const std::string& meta)
{
    Fingerprint binaryDigest, metaDigest;
    if (!::cdc::crypto::sha256(binary.data(), binary.size(), binaryDigest.data()) ||
        !::cdc::crypto::sha256(meta.data(), meta.size(), metaDigest.data())) {
        return std::nullopt;
    }
    return combineDigests(binaryDigest, metaDigest);
}

// NVS key of plugin `id` in the namespaces above.
// NVS keys hold at most 15 characters; a plugin id can be longer, so the key
// is the hex form of the first 7 bytes of SHA-256(id). False on a hash error.
static bool confirm_key(const std::string& id, char (&key)[NVS_KEY_NAME_MAX_SIZE])
{
    uint8_t digest[32];
    if (!::cdc::crypto::sha256(id.data(), id.size(), digest)) return false;
    static constexpr size_t kKeyBytes = (NVS_KEY_NAME_MAX_SIZE - 1) / 2;
    for (size_t i = 0; i < kKeyBytes; ++i) {
        std::snprintf(key + 2 * i, 3, "%02x", digest[i]);
    }
    return true;
}

// Reads the confirmed fingerprint of `id`. False when none is stored.
static bool read_confirmed(const std::string& id, PluginStorage::Fingerprint& out)
{
    ::cdc::core::NvsScope nvs(CONFIRM_NVS_NS, NVS_READONLY);
    if (!nvs) return false;
    char key[NVS_KEY_NAME_MAX_SIZE];
    if (!confirm_key(id, key)) return false;
    size_t len = out.size();
    return nvs_get_blob(nvs, key, out.data(), &len) == ESP_OK && len == out.size();
}

bool PluginStorage::hasConfirmation(const std::string& id)
{
    Fingerprint stored{};
    return read_confirmed(id, stored);
}

bool PluginStorage::isConfirmed(const std::string& id)
{
    if (!hasConfirmation(id)) return false;   // no hashing of files nobody approved
    const auto current = fingerprint(id);
    return current && isConfirmed(id, *current);
}

bool PluginStorage::isConfirmed(const std::string& id, const Fingerprint& fp)
{
    Fingerprint stored{};
    return read_confirmed(id, stored) && stored == fp;
}

bool PluginStorage::setConfirmed(const std::string& id, const Fingerprint& fp)
{
    ::cdc::core::NvsScope nvs(CONFIRM_NVS_NS, NVS_READWRITE);
    if (!nvs) return false;
    char key[NVS_KEY_NAME_MAX_SIZE];
    if (!confirm_key(id, key)) return false;
    if (::cdc::core::nvsSetBulkBlob(nvs, key, fp.data(), fp.size()) != ESP_OK) return false;
    return nvs.commit() == ESP_OK;
}

bool PluginStorage::clearConfirmed(const std::string& id)
{
    char key[NVS_KEY_NAME_MAX_SIZE];
    if (!confirm_key(id, key)) return false;
    if (!hasConfirmation(id)) return true;
    ::cdc::core::NvsScope nvs(CONFIRM_NVS_NS, NVS_READWRITE);
    if (!nvs) return false;
    return nvs_erase_key(nvs, key) == ESP_OK && nvs.commit() == ESP_OK;
}

bool PluginStorage::triggerEnabled(const std::string& id)
{
    ::cdc::core::NvsScope nvs(TRIGGER_OFF_NVS_NS, NVS_READONLY);
    char key[NVS_KEY_NAME_MAX_SIZE];
    uint8_t off = 0;
    return !nvs || !confirm_key(id, key) || nvs_get_u8(nvs, key, &off) != ESP_OK;
}

bool PluginStorage::setTriggerEnabled(const std::string& id, bool enabled)
{
    if (enabled == triggerEnabled(id)) return true;
    ::cdc::core::NvsScope nvs(TRIGGER_OFF_NVS_NS, NVS_READWRITE);
    char key[NVS_KEY_NAME_MAX_SIZE];
    if (!nvs || !confirm_key(id, key)) return false;
    const esp_err_t err = enabled ? nvs_erase_key(nvs, key) : nvs_set_u8(nvs, key, 1);
    return err == ESP_OK && nvs.commit() == ESP_OK;
}

bool PluginStorage::stats(uint64_t& free_bytes, uint64_t& total_bytes)
{
    if (!s_mounted) return false;
    return esp_vfs_fat_info(MOUNT_POINT, &total_bytes, &free_bytes) == ESP_OK;
}

uint16_t PluginStorage::blockSize()
{
    return s_owner.exclusive([]() -> uint16_t {
        return s_mounted ? static_cast<uint16_t>(wl_sector_size(s_wl_handle)) : 0;
    });
}

uint64_t PluginStorage::blockTotalBytes()
{
    return s_owner.exclusive([]() -> uint64_t { return s_mounted ? wl_size(s_wl_handle) : 0; });
}

bool PluginStorage::blockRead(uint32_t lba, uint32_t offset, void* buf, uint32_t len)
{
    if (!buf) return false;
    return s_owner.hostAccess([&] {
        if (!s_mounted) return false;
        const uint16_t bs = static_cast<uint16_t>(wl_sector_size(s_wl_handle));
        if (!usb_msc_range_ok(wl_size(s_wl_handle), bs, lba, offset, len, false)) return false;
        const uint64_t addr = static_cast<uint64_t>(lba) * bs + offset;
        return wl_read(s_wl_handle, static_cast<size_t>(addr), buf, len) == ESP_OK;
    });
}

bool PluginStorage::blockWrite(uint32_t lba, uint32_t offset, const void* buf, uint32_t len)
{
    if (!buf) return false;
    s_changeCount.fetch_add(1, std::memory_order_relaxed);
    return s_owner.hostAccess([&] {
        if (!s_mounted) return false;
        const uint16_t bs = static_cast<uint16_t>(wl_sector_size(s_wl_handle));
        // Wear-levelling writes are erase-then-write at sector granularity, so the
        // MSC layer must hand us whole, sector-aligned blocks.
        if (!usb_msc_range_ok(wl_size(s_wl_handle), bs, lba, offset, len, true)) return false;
        const uint64_t addr = static_cast<uint64_t>(lba) * bs;
        return wl_write_sectors(static_cast<size_t>(addr), buf, len);
    });
}

void PluginStorage::setHostActive(bool active)
{
    if (active ? s_owner.hostTake() : s_owner.hostRelease()) {
        LOG_I(TAG, "MSC host %s", active ? "attached" : "detached");
    }
}

bool PluginStorage::hostActive()
{
    return s_owner.hostActive();
}

uint32_t PluginStorage::changeCount()
{
    return s_changeCount.load(std::memory_order_relaxed);
}

void PluginStorage::protectSystemDir()
{
    if (!s_mounted || s_owner.hostActive()) return;

    static constexpr BYTE kAttr = AM_RDO | AM_HID | AM_SYS;
    static constexpr BYTE kMask = AM_RDO | AM_HID | AM_SYS;

    const int drive = vfat_drive();
    if (drive < 0) {
        LOG_W(TAG, "protectSystemDir: system folder not found for chmod");
        return;
    }
    // Hide the directory itself but leave it writable (badge writes into it when
    // no host is attached); read-only is applied to the files below.
    char dirPath[32];
    snprintf(dirPath, sizeof(dirPath), "%d:/system", drive);
    f_chmod(dirPath, AM_HID | AM_SYS, AM_RDO | AM_HID | AM_SYS);

    // Mark each system file read-only + hidden + system so a host file manager
    // hides them and refuses to modify or delete them (advisory only).
    DIR* dir = opendir(SYSTEM_DIR);
    if (!dir) return;
    char filePath[280];  // "N:/system/" + up to a 255-char FAT long name
    while (struct dirent* ent = readdir(dir)) {
        if (ent->d_name[0] == '.') continue;
        snprintf(filePath, sizeof(filePath), "%d:/system/%s", drive, ent->d_name);
        f_chmod(filePath, kAttr, kMask);
    }
    closedir(dir);
    LOG_I(TAG, "protectSystemDir: marked system folder on drive %d", drive);
}

}  // namespace cdc::plugin_manager
