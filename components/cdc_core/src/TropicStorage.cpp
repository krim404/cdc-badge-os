#include "cdc_core/TropicStorage.h"
#include "cdc_core/TropicSlotMap.h"
#include "cdc_core/Hash.h"
#include "cdc_core/NvsSpace.h"
#include "cdc_core/Raii.h"
#include "cdc_log.h"
#include <cstring>

static const char* TAG = "TR01_STORE";

namespace cdc::core {

static constexpr uint8_t CACHE_VERSION = 1;
static constexpr const char* NVS_NAMESPACE = "tr01_meta";
static constexpr const char* NVS_KEY_HEADER = "hdr";

/**
 * \brief Returns singleton instance of TROPIC metadata cache manager.
 * \return Reference to singleton instance.
 */
TropicStorage& TropicStorage::instance() {
    static TropicStorage inst;
    return inst;
}

/**
 * \brief Validates the persisted cache header and rebuilds the cache from the
 *        chip when the header is missing or belongs to another slot map.
 * \return `true` on success, otherwise `false`.
 */
bool TropicStorage::init() {
    std::lock_guard<std::recursive_mutex> lock(mutex_);
    if (state_ != ServiceState::UNINITIALIZED) {
        return state_ == ServiceState::INITIALIZED || state_ == ServiceState::STARTED;
    }

    header_.version = CACHE_VERSION;
    header_.chunkSlots = CHUNK_SLOTS;
    header_.entrySize = sizeof(CacheEntry);
    header_.mapSignature = computeMapSignature();

    cacheValid_ = nvsCheckRoom(0) != ESP_ERR_NVS_NOT_ENOUGH_SPACE && loadHeader();

    if (!cacheValid_ && ((!cacheFitsNvs() && !moveCacheToRam()) || !rebuild())) {
        LOG_W(TAG, "Cache header missing or stale and rebuild failed");
    }

    state_ = ServiceState::INITIALIZED;
    return true;
}

/** \brief Chunks that cover the whole R-Memory. */
static uint16_t chunkCount() {
    return static_cast<uint16_t>((TropicSlotMap::instance().rmemMax() + 1u) / TropicStorage::CHUNK_SLOTS);
}

bool TropicStorage::cacheFitsNvs() const {
    const size_t needed = chunkCount() * nvsBlobEntries(sizeof(CacheEntry) * CHUNK_SLOTS) +
                          nvsBlobEntries(sizeof(CacheHeader));
    size_t used = 0;
    NvsScope nvs(NVS_NAMESPACE, NVS_READONLY);
    if (nvs && nvs_get_used_entry_count(nvs, &used) != ESP_OK) used = 0;
    return nvsCheckRoom(needed > used ? needed - used : 0) != ESP_ERR_NVS_NOT_ENOUGH_SPACE;
}

bool TropicStorage::moveCacheToRam() {
    LOG_W(TAG, "NVS nearly full, cache kept in RAM");
    size_t used = 0;
    {
        NvsScope nvs(NVS_NAMESPACE, NVS_READONLY);
        if (nvs && nvs_get_used_entry_count(nvs, &used) != ESP_OK) used = 0;
    }
    if (used > 0) {
        NvsScope nvs(NVS_NAMESPACE, NVS_READWRITE);
        if (!nvs || nvs_erase_all(nvs) != ESP_OK || nvs.commit() != ESP_OK) {
            LOG_E(TAG, "Cache not erased from NVS");
        }
    }
    const size_t entries = static_cast<size_t>(chunkCount()) * CHUNK_SLOTS;
    ram_ = psramAlloc<CacheEntry>(entries);
    if (!ram_) return false;
    memset(ram_.get(), 0, entries * sizeof(CacheEntry));
    return true;
}

/**
 * \brief Starts cache service, initializing first if required.
 * \return `true` on success, otherwise `false`.
 */
bool TropicStorage::start() {
    if (state_ == ServiceState::UNINITIALIZED) {
        if (!init()) return false;
    }
    state_ = ServiceState::STARTED;
    return true;
}

/**
 * \brief Stops cache service.
 */
void TropicStorage::stop() {
    state_ = ServiceState::STOPPED;
}

/**
 * \brief Iterates all cached slots for one module across its allowed range.
 * \param moduleId Module identifier.
 * \param cb Callback invoked per matching slot.
 * \param ctx Opaque callback context.
 * \return `true` on success, otherwise `false`.
 */
bool TropicStorage::forEachSlot(uint8_t moduleId, SlotCallback cb, void* ctx) {
    return forEachSlot(moduleId, 0, 0xFFFF, cb, ctx);
}

/**
 * \brief Iterates cached slots for one module within optional slot bounds.
 * \param moduleId Module identifier.
 * \param fromSlot Inclusive start slot or `0` for module range start.
 * \param toSlot Inclusive end slot or `0xFFFF` for module range end.
 * \param cb Callback invoked per matching slot.
 * \param ctx Opaque callback context.
 * \return `true` on success, otherwise `false`.
 */
bool TropicStorage::forEachSlot(uint8_t moduleId, uint16_t fromSlot, uint16_t toSlot,
                                SlotCallback cb, void* ctx) {
    if (!cb) return false;
    if (fromSlot > toSlot) return false;
    if (!clampToModuleRange(moduleId, &fromSlot, &toSlot)) return false;

    uint16_t startChunk = fromSlot / CHUNK_SLOTS;
    uint16_t endChunk = toSlot / CHUNK_SLOTS;

    CacheEntry entries[CHUNK_SLOTS] = {};
    for (uint16_t chunk = startChunk; chunk <= endChunk; chunk++) {
        if (!loadChunk(chunk, entries)) {
            return false;
        }
        uint16_t slotBase = chunk * CHUNK_SLOTS;
        for (uint16_t i = 0; i < CHUNK_SLOTS; i++) {
            uint16_t slot = static_cast<uint16_t>(slotBase + i);
            if (slot < fromSlot || slot > toSlot) continue;
            const CacheEntry& entry = entries[i];
            if (!isEntryUsed(entry)) continue;
            if (!isEntryAllowed(slot, entry.moduleId)) continue;
            if (entry.moduleId != moduleId) continue;
            cb(slot, entry, ctx);
        }
    }
    return true;
}

/**
 * \brief Resolves one module-relative index to slot entry and invokes callback.
 * \param moduleId Module identifier.
 * \param index Zero-based index within module slot range.
 * \param cb Callback receiving resolved slot and entry.
 * \param ctx Opaque callback context.
 * \return `true` on success, otherwise `false`.
 */
bool TropicStorage::getSlot(uint8_t moduleId, uint16_t index, SlotCallback cb, void* ctx) {
    if (!cb) return false;

    uint16_t start = 0;
    uint16_t end = 0;

    TropicSlotMap::SlotRange range = {};
    if (!TropicSlotMap::instance().getRangeByModuleId(
            moduleId, TropicSlotMap::SlotType::RMEM, &range)) {
        return false;
    }
    start = range.start;
    end = range.end;

    uint32_t slot = static_cast<uint32_t>(start) + index;
    if (slot > end) return false;

    CacheEntry entry = {};
    if (!getEntry(static_cast<uint16_t>(slot), &entry)) return false;
    if (!isEntryUsed(entry)) return false;
    if (!isEntryAllowed(static_cast<uint16_t>(slot), entry.moduleId)) return false;
    if (entry.moduleId != moduleId) return false;

    cb(static_cast<uint16_t>(slot), entry, ctx);
    return true;
}

/**
 * \brief Finds the first slot of a module range that is free in the cache and
 *        empty on the chip.
 *
 * A slot the cache lists as free but whose chip content is not empty or cannot
 * be read is skipped, never returned.
 * \param moduleId Module identifier.
 * \param fromSlot Inclusive start slot or `0` for module range start.
 * \param toSlot Inclusive end slot or `0xFFFF` for module range end.
 * \param slotOut Receives the absolute R-MEM slot.
 * \return `true` when an empty slot was found.
 */
bool TropicStorage::findFreeSlot(uint8_t moduleId, uint16_t fromSlot, uint16_t toSlot,
                                 uint16_t* slotOut) {
    if (!slotOut || !secureElement_) return false;
    if (fromSlot > toSlot) return false;
    if (!clampToModuleRange(moduleId, &fromSlot, &toSlot)) return false;

    std::lock_guard<std::recursive_mutex> lock(mutex_);
    CacheEntry entries[CHUNK_SLOTS] = {};
    for (uint16_t slot = fromSlot; slot <= toSlot; slot++) {
        uint16_t offset = slot % CHUNK_SLOTS;
        if ((slot == fromSlot || offset == 0) && !loadChunk(slot / CHUNK_SLOTS, entries)) {
            return false;
        }
        if (isEntryUsed(entries[offset])) continue;

        cdc::hal::ISecureElement::RMemHeader header = {};
        SlotProbe probe = probeSlot(slot, &header);
        if (probe == SlotProbe::EMPTY) {
            *slotOut = slot;
            return true;
        }
        LOG_W(TAG, "Slot %u free in cache but not empty on chip (probe %u), skipped",
              slot, static_cast<unsigned>(probe));
    }
    return false;
}

/**
 * \brief Writes a new headered record into a free slot and caches it, as one
 *        step under the storage mutex.
 *
 * When the cache update fails the record stays on the chip, the cache is
 * invalidated and `false` is returned.
 * \param moduleId Module identifier owning the record.
 * \param fromSlot Inclusive start slot or `0` for module range start.
 * \param toSlot Inclusive end slot or `0xFFFF` for module range end.
 * \param name Record name stored in the header and the cache.
 * \param flags Record flags.
 * \param payload Record payload.
 * \param payloadLen Payload length in bytes.
 * \param slotOut Receives the absolute R-MEM slot written.
 * \return `true` when the chip record and its cache entry were written.
 */
bool TropicStorage::addRecord(uint8_t moduleId, uint16_t fromSlot, uint16_t toSlot,
                              const char* name, uint8_t flags, const uint8_t* payload,
                              uint16_t payloadLen, uint16_t* slotOut) {
    if (!slotOut) return false;

    std::lock_guard<std::recursive_mutex> lock(mutex_);
    uint16_t slot = 0;
    if (!findFreeSlot(moduleId, fromSlot, toSlot, &slot)) {
        LOG_W(TAG, "No free slot for module %u", moduleId);
        return false;
    }

    auto res = secureElement_->rmemWriteWithHeader(slot, moduleId, name, flags, payload, payloadLen);
    if (res != cdc::hal::SeResult::OK) {
        LOG_E(TAG, "Failed to write slot %u (SeResult=%u, payload=%u bytes)",
              slot, static_cast<unsigned>(res), static_cast<unsigned>(payloadLen));
        return false;
    }

    if (!writeSlot(moduleId, slot, name, flags)) {
        LOG_E(TAG, "Slot %u written, cache update failed", slot);
        return false;
    }

    *slotOut = slot;
    return true;
}

/**
 * \brief Writes or updates cached metadata entry for one slot.
 * \param moduleId Module identifier owning the slot.
 * \param slot Absolute R-MEM slot index.
 * \param name Optional entry name.
 * \param flags Entry flags.
 * \return `true` on success, otherwise `false`.
 */
bool TropicStorage::writeSlot(uint8_t moduleId, uint16_t slot, const char* name, uint8_t flags) {
    if (!isEntryAllowed(slot, moduleId)) {
        return false;
    }

    CacheEntry entry = {};
    entry.moduleId = moduleId;
    entry.flags = static_cast<uint8_t>(flags | FLAG_USED);
    if (name) {
        strncpy(entry.name, name, sizeof(entry.name) - 1);
        entry.name[sizeof(entry.name) - 1] = '\0';
    }

    return setEntry(slot, entry);
}

/**
 * \brief Clears cached metadata entry for one slot.
 * \param moduleId Module identifier owning the slot.
 * \param slot Absolute R-MEM slot index.
 * \return `true` on success, otherwise `false`.
 */
bool TropicStorage::eraseSlot(uint8_t moduleId, uint16_t slot) {
    if (!isEntryAllowed(slot, moduleId)) {
        return false;
    }

    CacheEntry entry = {};
    return setEntry(slot, entry);
}

/**
 * \brief Rebuilds cache contents from secure-element R-MEM without verbose logging.
 * \return `true` on success, otherwise `false`.
 */
bool TropicStorage::rebuild() {
    return rebuildFromChip(false, nullptr, nullptr);
}

/**
 * \brief Rebuilds cache contents from secure-element R-MEM with optional logging callback.
 * \param logFn Optional callback to receive per-slot progress/status strings.
 * \param ctx Opaque callback context passed to `logFn`.
 * \return `true` on success, otherwise `false`.
 */
bool TropicStorage::rebuildVerbose(RebuildLogFn logFn, void* ctx) {
    return rebuildFromChip(false, logFn, ctx);
}

/**
 * \brief Erases every chip record whose header names a module that does not
 *        own its slot, then rebuilds the cache. Slot 0 and slots without a
 *        valid record header are never erased.
 * \return `true` on success, otherwise `false`.
 */
bool TropicStorage::cleanup() {
    return rebuildFromChip(true, nullptr, nullptr);
}

/**
 * \brief Rebuilds every cache chunk from the record headers on the chip.
 *
 * The cache becomes valid only when every slot was read. A slot that cannot be
 * read is left out of the cache and invalidates it, so the next boot rebuilds.
 * \param eraseMismatched Erase records whose header module does not own the slot.
 * \param logFn Optional callback to receive per-slot progress/status strings.
 * \param ctx Opaque callback context passed to `logFn`.
 * \return `true` when the cache is complete and valid, otherwise `false`.
 */
bool TropicStorage::rebuildFromChip(bool eraseMismatched, RebuildLogFn logFn, void* ctx) {
    if (!secureElement_) {
        LOG_E(TAG, "No secure element set");
        return false;
    }

    std::lock_guard<std::recursive_mutex> lock(mutex_);
    if (!secureElement_->isSessionActive()) {
        if (!secureElement_->sessionStart()) {
            if (logFn) logFn(0xFFFF, "session start failed", ctx);
            return false;
        }
    }

    CacheEntry chunk[CHUNK_SLOTS] = {};
    const uint16_t totalChunks = chunkCount();
    bool complete = true;

    for (uint16_t chunkIndex = 0; chunkIndex < totalChunks; chunkIndex++) {
        memset(chunk, 0, sizeof(chunk));
        uint16_t slotBase = chunkIndex * CHUNK_SLOTS;
        for (uint16_t i = 0; i < CHUNK_SLOTS; i++) {
            uint16_t slot = static_cast<uint16_t>(slotBase + i);
            if (slot == 0) continue;

            cdc::hal::ISecureElement::RMemHeader header = {};
            switch (probeSlot(slot, &header)) {
            case SlotProbe::EMPTY:
                break;
            case SlotProbe::FOREIGN:
                if (logFn) logFn(slot, "invalid header", ctx);
                break;
            case SlotProbe::FAILED:
                if (logFn) logFn(slot, "read failed", ctx);
                complete = false;
                break;
            case SlotProbe::RECORD:
                if (isEntryAllowed(slot, header.moduleId)) {
                    CacheEntry& entry = chunk[i];
                    entry.moduleId = header.moduleId;
                    entry.flags = static_cast<uint8_t>(header.flags | FLAG_USED);
                    strncpy(entry.name, header.name, sizeof(entry.name) - 1);
                    entry.name[sizeof(entry.name) - 1] = '\0';
                    if (logFn) logFn(slot, entry.name, ctx);
                    break;
                }
                if (logFn) logFn(slot, "mismatched module", ctx);
                if (!eraseMismatched) break;
                LOG_W(TAG, "Cleanup: erasing slot %u, record of module %u", slot, header.moduleId);
                if (secureElement_->rmemErase(slot) != cdc::hal::SeResult::OK) {
                    LOG_E(TAG, "Cleanup: erasing slot %u failed", slot);
                    complete = false;
                }
                break;
            }
        }
        if (!saveChunk(chunkIndex, chunk)) {
            if (logFn) logFn(slotBase, "nvs write failed", ctx);
            return false;
        }
    }

    if (!complete) {
        invalidateCache();
        return false;
    }
    cacheValid_ = saveHeader();
    return cacheValid_;
}

/**
 * \brief Loads cache header from NVS and validates schema/map signature.
 * \return `true` when valid header loaded, otherwise `false`.
 */
bool TropicStorage::loadHeader() {
    NvsScope nvs(NVS_NAMESPACE, NVS_READONLY);
    if (!nvs) return false;
    size_t len = sizeof(CacheHeader);
    CacheHeader stored = {};
    esp_err_t err = nvs_get_blob(nvs, NVS_KEY_HEADER, &stored, &len);
    if (err != ESP_OK || len != sizeof(CacheHeader)) {
        return false;
    }

    if (stored.version != CACHE_VERSION || stored.chunkSlots != CHUNK_SLOTS ||
        stored.entrySize != sizeof(CacheEntry)) {
        return false;
    }
    if (stored.mapSignature != computeMapSignature()) {
        return false;
    }
    header_ = stored;
    return true;
}

/**
 * \brief Persists current cache header to NVS.
 * \return `true` on success, otherwise `false`.
 */
bool TropicStorage::saveHeader() {
    if (ram_) return true;
    NvsScope nvs(NVS_NAMESPACE, NVS_READWRITE);
    if (!nvs) return false;
    esp_err_t err = nvs_set_blob(nvs, NVS_KEY_HEADER, &header_, sizeof(header_));
    if (err == ESP_OK) err = nvs.commit();
    return err == ESP_OK;
}

/**
 * \brief Loads one cache chunk from NVS into memory.
 * \param chunkIndex Chunk index to load.
 * \param entries Destination buffer for `CHUNK_SLOTS` entries.
 * \return `true` on success; a missing or unreadable chunk invalidates the
 *         cache and returns `false`.
 */
bool TropicStorage::loadChunk(uint16_t chunkIndex, CacheEntry* entries) {
    if (!entries) return false;
    if (ram_) {
        std::lock_guard<std::recursive_mutex> lock(mutex_);
        memcpy(entries, &ram_[static_cast<size_t>(chunkIndex) * CHUNK_SLOTS], sizeof(CacheEntry) * CHUNK_SLOTS);
        return true;
    }

    NvsScope nvs(NVS_NAMESPACE, NVS_READONLY);
    esp_err_t err = ESP_FAIL;
    size_t len = sizeof(CacheEntry) * CHUNK_SLOTS;
    if (nvs) {
        char key[12];
        snprintf(key, sizeof(key), "c%u", chunkIndex);
        err = nvs_get_blob(nvs, key, entries, &len);
    }
    if (err == ESP_OK && len == sizeof(CacheEntry) * CHUNK_SLOTS) return true;

    LOG_E(TAG, "Cache chunk %u unreadable (err=%d)", chunkIndex, err);
    invalidateCache();
    return false;
}

/**
 * \brief Persists one cache chunk to NVS.
 * \param chunkIndex Chunk index to store.
 * \param entries Source buffer with `CHUNK_SLOTS` entries.
 * \return `true` on success; a failed write invalidates the cache and returns `false`.
 */
bool TropicStorage::saveChunk(uint16_t chunkIndex, const CacheEntry* entries) {
    if (!entries) return false;
    if (ram_) {
        memcpy(&ram_[static_cast<size_t>(chunkIndex) * CHUNK_SLOTS], entries, sizeof(CacheEntry) * CHUNK_SLOTS);
        return true;
    }
    NvsScope nvs(NVS_NAMESPACE, NVS_READWRITE);
    esp_err_t err = ESP_FAIL;
    if (nvs) {
        char key[12];
        snprintf(key, sizeof(key), "c%u", chunkIndex);
        err = nvs_set_blob(nvs, key, entries, sizeof(CacheEntry) * CHUNK_SLOTS);
        if (err == ESP_OK) err = nvs.commit();
    }
    if (err == ESP_OK) return true;

    LOG_E(TAG, "Cache chunk %u not written (err=%d)", chunkIndex, err);
    invalidateCache();
    return false;
}

/**
 * \brief Marks the cache invalid and erases its NVS header, so the next boot
 *        rebuilds it from the chip.
 */
void TropicStorage::invalidateCache() {
    std::lock_guard<std::recursive_mutex> lock(mutex_);
    if (!cacheValid_) return;
    cacheValid_ = false;
    if (ram_) return;

    NvsScope nvs(NVS_NAMESPACE, NVS_READWRITE);
    esp_err_t err = ESP_FAIL;
    if (nvs) {
        err = nvs_erase_key(nvs, NVS_KEY_HEADER);
        if (err == ESP_OK) err = nvs.commit();
    }
    if (err != ESP_OK) {
        LOG_E(TAG, "Cache header not erased (err=%d), run a cache rebuild", err);
    }
}

/**
 * \brief Computes cache map signature used for stale-cache invalidation.
 * \return 32-bit signature value.
 */
uint32_t TropicStorage::computeMapSignature() const {
    // FNV-1a 32-bit over the underlying slot-map signature.
    uint32_t hash = cdc::core::hash::FNV1A_32_OFFSET_BASIS;
    cdc::core::hash::fnv1a_mix_u32(hash, TropicSlotMap::instance().computeMapSignature());
    return hash;
}

/**
 * \brief Clamps a slot window to the R-MEM range of a module.
 * \param moduleId Module identifier.
 * \param fromSlot In: start slot or `0` for module range start. Out: clamped start.
 * \param toSlot In: end slot or `0xFFFF` for module range end. Out: clamped end.
 * \return `true` when the module has an R-MEM range.
 */
bool TropicStorage::clampToModuleRange(uint8_t moduleId, uint16_t* fromSlot,
                                       uint16_t* toSlot) const {
    TropicSlotMap::SlotRange range = {};
    if (!TropicSlotMap::instance().getRangeByModuleId(
            moduleId, TropicSlotMap::SlotType::RMEM, &range)) {
        return false;
    }
    if (*fromSlot == 0 || *toSlot == 0xFFFF) {
        *fromSlot = range.start;
        *toSlot = range.end;
    }
    if (*fromSlot < range.start) *fromSlot = range.start;
    if (*toSlot > range.end) *toSlot = range.end;
    return true;
}

/**
 * \brief Reads one slot from the chip and classifies its content.
 * \param slot Absolute R-MEM slot index.
 * \param header Receives the record header when the result is `RECORD`.
 * \return Content class of the slot.
 */
TropicStorage::SlotProbe TropicStorage::probeSlot(uint16_t slot,
                                                  cdc::hal::ISecureElement::RMemHeader* header) {
    uint16_t payloadLen = 0;
    auto res = secureElement_->rmemReadWithHeader(slot, header, nullptr, 0, &payloadLen);
    if (res == cdc::hal::SeResult::OK) return SlotProbe::RECORD;
    if (res == cdc::hal::SeResult::SLOT_EMPTY) return SlotProbe::EMPTY;

    // A one-byte read of a slot holding more data reports INVALID_PARAM.
    uint8_t probe[1];
    uint16_t readLen = 0;
    auto rawRes = secureElement_->rmemRead(slot, probe, sizeof(probe), &readLen);
    if (rawRes == cdc::hal::SeResult::INVALID_PARAM ||
        (rawRes == cdc::hal::SeResult::OK && readLen > 0)) {
        return SlotProbe::FOREIGN;
    }
    return SlotProbe::FAILED;
}

/**
 * \brief Sets one cache entry by absolute slot index.
 * \param slot Absolute slot index.
 * \param entry New cache entry value.
 * \return `true` on success, otherwise `false`.
 */
bool TropicStorage::setEntry(uint16_t slot, const CacheEntry& entry) {
    std::lock_guard<std::recursive_mutex> lock(mutex_);
    uint16_t chunkIndex = slot / CHUNK_SLOTS;
    uint16_t offset = slot % CHUNK_SLOTS;
    CacheEntry entries[CHUNK_SLOTS] = {};
    if (!loadChunk(chunkIndex, entries)) return false;
    entries[offset] = entry;
    return saveChunk(chunkIndex, entries);
}

/**
 * \brief Reads one cache entry by absolute slot index.
 * \param slot Absolute slot index.
 * \param entry Destination for retrieved entry.
 * \return `true` on success, otherwise `false`.
 */
bool TropicStorage::getEntry(uint16_t slot, CacheEntry* entry) {
    if (!entry) return false;
    uint16_t chunkIndex = slot / CHUNK_SLOTS;
    uint16_t offset = slot % CHUNK_SLOTS;
    CacheEntry entries[CHUNK_SLOTS] = {};
    if (!loadChunk(chunkIndex, entries)) return false;
    *entry = entries[offset];
    return true;
}

/**
 * \brief Checks whether cache entry is marked used.
 * \param entry Entry to inspect.
 * \return `true` when used, otherwise `false`.
 */
bool TropicStorage::isEntryUsed(const CacheEntry& entry) const {
    return (entry.flags & FLAG_USED) != 0;
}

/**
 * \brief Validates whether slot is allowed for module identifier.
 * \param slot Absolute slot index.
 * \param moduleId Module identifier.
 * \return `true` when mapping allows the slot/module pairing.
 */
bool TropicStorage::isEntryAllowed(uint16_t slot, uint8_t moduleId) const {
    return TropicSlotMap::instance().isRmemAllowedForModuleId(slot, moduleId);
}

} // namespace cdc::core
