#pragma once

#include "cdc_core/IService.h"
#include "cdc_core/Raii.h"
#include "cdc_hal/ISecureElement.h"
#include <cstdint>
#include <mutex>

namespace cdc::core {

/**
 * \brief NVS cache of the R-Memory record headers, and slot allocation.
 *
 * The cache is valid while its NVS header matches the slot map. It is rebuilt
 * from the chip at init when the header is missing or stale, and invalidated
 * (rebuilt on the next boot) when a chunk cannot be read or written. Free slots
 * are confirmed on the chip before use, so a stale cache never leads to an
 * overwritten record.
 *
 * The cache holds nothing the chip does not hold. When the main NVS lacks the
 * reserve the PIN record needs (NvsSpace.h), init gives the space of the cache
 * back and keeps the cache in PSRAM, rebuilt from the chip at every boot. It
 * returns to NVS at a boot that finds room for the whole cache and the
 * reserve, so the two states do not alternate.
 *
 * One recursive mutex serialises cache chunk updates,
 * rebuilds and the find-write-cache sequence of \ref addRecord.
 */
class TropicStorage : public IService {
public:
    struct CacheEntry {
        uint8_t moduleId;
        uint8_t flags;
        char name[cdc::hal::ISecureElement::RMEM_NAME_LEN];
    } __attribute__((packed));

    static constexpr uint8_t FLAG_USED = 0x01;
    static constexpr uint16_t CHUNK_SLOTS = 64;

    using SlotCallback = void(*)(uint16_t slot, const CacheEntry& entry, void* ctx);
    using RebuildLogFn = void(*)(uint16_t slot, const char* message, void* ctx);

    static TropicStorage& instance();

    // IService
    bool init() override;
    bool start() override;
    void stop() override;
    ServiceState getState() const override { return state_; }
    const char* getName() const override { return "tropic_storage"; }

    void setSecureElement(cdc::hal::ISecureElement* se) { secureElement_ = se; }

    bool isCacheValid() const { return cacheValid_; }

    // Iteration helpers
    bool forEachSlot(uint8_t moduleId, SlotCallback cb, void* ctx);
    bool forEachSlot(uint8_t moduleId, uint16_t fromSlot, uint16_t toSlot,
                     SlotCallback cb, void* ctx);
    bool getSlot(uint8_t moduleId, uint16_t index, SlotCallback cb, void* ctx);

    // Slot allocation (reads TROPIC01 to confirm a slot is empty)
    bool findFreeSlot(uint8_t moduleId, uint16_t fromSlot, uint16_t toSlot, uint16_t* slotOut);
    bool addRecord(uint8_t moduleId, uint16_t fromSlot, uint16_t toSlot, const char* name,
                   uint8_t flags, const uint8_t* payload, uint16_t payloadLen, uint16_t* slotOut);

    // NVS cache updates (does not touch TROPIC01)
    bool writeSlot(uint8_t moduleId, uint16_t slot, const char* name, uint8_t flags);
    bool eraseSlot(uint8_t moduleId, uint16_t slot);

    // Maintenance
    bool rebuild();
    bool rebuildVerbose(RebuildLogFn logFn, void* ctx);
    bool cleanup();

private:
    TropicStorage() = default;

    /** \brief Content class of one R-Memory slot as read from the chip. */
    enum class SlotProbe : uint8_t {
        EMPTY,    ///< Slot holds no data.
        RECORD,   ///< Slot holds a valid headered record.
        FOREIGN,  ///< Slot holds data without a valid record header.
        FAILED    ///< Chip read failed, content unknown.
    };

    struct CacheHeader {
        uint8_t version;
        uint8_t chunkSlots;
        uint16_t entrySize;
        uint32_t mapSignature;
    } __attribute__((packed));

    bool loadHeader();
    bool saveHeader();
    bool loadChunk(uint16_t chunkIndex, CacheEntry* entries);
    bool saveChunk(uint16_t chunkIndex, const CacheEntry* entries);
    void invalidateCache();
    /** \brief Whether NVS can hold the whole cache next to the firmware reserve. */
    bool cacheFitsNvs() const;
    /** \brief Erases the cache from NVS and keeps it in PSRAM until the next boot. */
    bool moveCacheToRam();
    uint32_t computeMapSignature() const;

    bool clampToModuleRange(uint8_t moduleId, uint16_t* fromSlot, uint16_t* toSlot) const;
    SlotProbe probeSlot(uint16_t slot, cdc::hal::ISecureElement::RMemHeader* header);
    bool rebuildFromChip(bool eraseMismatched, RebuildLogFn logFn, void* ctx);

    bool setEntry(uint16_t slot, const CacheEntry& entry);
    bool getEntry(uint16_t slot, CacheEntry* entry);
    bool isEntryUsed(const CacheEntry& entry) const;
    bool isEntryAllowed(uint16_t slot, uint8_t moduleId) const;

    std::recursive_mutex mutex_;
    ServiceState state_ = ServiceState::UNINITIALIZED;
    cdc::hal::ISecureElement* secureElement_ = nullptr;
    CacheHeader header_ = {};
    bool cacheValid_ = false;
    PsramUniquePtr<CacheEntry> ram_;  ///< Every cache entry while the cache is not in NVS.
};

} // namespace cdc::core
