/**
 * \file
 * \brief Host unit test for the R-Memory slot cache and slot allocation.
 *
 * Compiles components/cdc_core/src/TropicStorage.cpp and the firmware slot map
 * on the host against models of NVS and the TROPIC01 R-Memory. A reboot
 * destroys the RAM state and keeps both stores. Covers the rebuild at boot, the
 * rule that a new record never lands on a slot holding data, cache errors that
 * invalidate the cache instead of hiding records, the cleanup decision taken
 * from the chip, and allocation from two tasks at once.
 */

#include <chrono>
#include <cstdint>
#include <cstring>
#include <map>
#include <mutex>
#include <new>
#include <set>
#include <string>
#include <thread>
#include <vector>

#include "cdc_core/Raii.h"
#include "cdc_hal/ISecureElement.h"
#include "tropic_slot_map.h"

/** \brief ESP_ERR_NVS_NOT_FOUND of ESP-IDF. */
static constexpr esp_err_t kNvsNotFound = 0x1102;

// The test reconstructs the singleton to model a reboot.
#define private public
#include "cdc_core/TropicStorage.h"
#undef private

#include "../../../components/cdc_core/src/TropicStorage.cpp"
#include "../../../components/cdc_core/src/NvsSpace.cpp"

#include <unity.h>

using cdc::core::TropicStorage;
using cdc::hal::ISecureElement;
using cdc::hal::SeResult;

static constexpr uint8_t kPasswordId = MODULE_ID_MOD_PASSWORD;
static constexpr uint16_t kPasswordStart = RMEM_SLOT_MOD_PASSWORD_START;
static constexpr uint16_t kPasswordEnd = RMEM_SLOT_MOD_PASSWORD_END;
static constexpr uint8_t kOtherId = MODULE_ID_MOD_2FA;
static constexpr uint8_t kRecordMagic = 0xCD;
static constexpr uint16_t kAllSlots = 0xFFFF;
static constexpr const char* kHeaderKey = "tr01_meta/hdr";
/** \brief Delay of one chip write or NVS read, long enough for tasks to interleave. */
static constexpr auto kLatency = std::chrono::microseconds(200);
/** \brief Adds the delay to chip writes and NVS reads. */
static bool s_slow = false;

// ---------------------------------------------------------------------------
// NVS model: keys are "<namespace>/<key>", every call is atomic as in ESP-IDF
// ---------------------------------------------------------------------------

struct NvsModel {
    std::mutex lock;
    std::map<std::string, std::vector<uint8_t>> values;
    bool failSet = false;
    size_t others = 0;    ///< Entries the other namespaces occupy.
    int writes = 0;       ///< Sets and erases that change flash.
};

/** \brief Entries of the modelled partition that values may use. */
static constexpr size_t kNvsEntries = 8820;

static NvsModel s_nvs;

static std::string nvsKey(const char* key) { return std::string("tr01_meta/") + key; }

esp_err_t nvs_open(const char*, nvs_open_mode_t, nvs_handle_t* handle) {
    *handle = 1;
    return ESP_OK;
}

void nvs_close(nvs_handle_t) {}

esp_err_t nvs_commit(nvs_handle_t) { return ESP_OK; }

esp_err_t nvs_get_blob(nvs_handle_t, const char* key, void* out, size_t* len) {
    if (s_slow) std::this_thread::sleep_for(kLatency);
    std::lock_guard<std::mutex> guard(s_nvs.lock);
    auto it = s_nvs.values.find(nvsKey(key));
    if (it == s_nvs.values.end()) return kNvsNotFound;
    if (*len < it->second.size()) return ESP_FAIL;
    std::memcpy(out, it->second.data(), it->second.size());
    *len = it->second.size();
    return ESP_OK;
}

esp_err_t nvs_set_blob(nvs_handle_t, const char* key, const void* in, size_t len) {
    std::lock_guard<std::mutex> guard(s_nvs.lock);
    if (s_nvs.failSet) return ESP_FAIL;
    const auto* bytes = static_cast<const uint8_t*>(in);
    s_nvs.values[nvsKey(key)].assign(bytes, bytes + len);
    s_nvs.writes++;
    return ESP_OK;
}

esp_err_t nvs_get_str(nvs_handle_t, const char*, char*, size_t*) { return ESP_FAIL; }
esp_err_t nvs_set_str(nvs_handle_t, const char*, const char*) { return ESP_FAIL; }

/** \brief One index entry, one chunk header and the data per blob, as in ESP-IDF. */
esp_err_t nvs_get_used_entry_count(nvs_handle_t, size_t* used) {
    std::lock_guard<std::mutex> guard(s_nvs.lock);
    *used = 0;
    for (const auto& value : s_nvs.values) *used += 2 + (value.second.size() + 31) / 32;
    return ESP_OK;
}

esp_err_t nvs_get_stats(const char*, nvs_stats_t* stats) {
    size_t used = 0;
    nvs_get_used_entry_count(1, &used);
    *stats = {};
    stats->available_entries = kNvsEntries - s_nvs.others - used;
    return ESP_OK;
}

esp_err_t nvs_erase_all(nvs_handle_t) {
    std::lock_guard<std::mutex> guard(s_nvs.lock);
    s_nvs.values.clear();
    s_nvs.writes++;
    return ESP_OK;
}

esp_err_t nvs_erase_key(nvs_handle_t, const char* key) {
    std::lock_guard<std::mutex> guard(s_nvs.lock);
    return s_nvs.values.erase(nvsKey(key)) ? ESP_OK : kNvsNotFound;
}

extern "C" void log_write(log_level_t, const char*, const char*, ...) {}

// ---------------------------------------------------------------------------
// Secure element model: R-Memory records as the TROPIC01 driver stores them
// ---------------------------------------------------------------------------

class ModelSe : public ISecureElement {
public:
    std::mutex bus;
    std::map<uint16_t, std::vector<uint8_t>> rmem;
    std::set<uint16_t> unreadable;

    bool init() override { return true; }
    bool start() override { return true; }
    void stop() override {}
    cdc::core::ServiceState getState() const override { return cdc::core::ServiceState{}; }
    const char* getName() const override { return "model"; }
    bool sessionStart() override { return true; }
    void sessionEnd() override {}
    bool isSessionActive() const override { return true; }
    void sleep() override {}
    SeResult pairingKeyWrite(uint8_t, const uint8_t[32]) override { return SeResult::NOT_SUPPORTED; }
    SeResult pairingKeyInvalidate(uint8_t) override { return SeResult::NOT_SUPPORTED; }
    uint8_t activePairingSlot() const override { return 0; }
    SeResult eccGenerate(uint8_t, cdc::hal::EccCurve) override { return SeResult::NOT_SUPPORTED; }
    SeResult eccImport(uint8_t, const uint8_t*, cdc::hal::EccCurve) override { return SeResult::NOT_SUPPORTED; }
    SeResult eccGetPublicKey(uint8_t, uint8_t*, cdc::hal::EccCurve*) override { return SeResult::NOT_SUPPORTED; }
    SeResult eccDelete(uint8_t) override { return SeResult::NOT_SUPPORTED; }
    bool eccSlotUsed(uint8_t) const override { return false; }
    SeResult ecdsaSign(uint8_t, const uint8_t*, size_t, uint8_t*, size_t*) override { return SeResult::NOT_SUPPORTED; }
    SeResult ecdsaSignDigest(uint8_t, const uint8_t[32], uint8_t*, size_t*) override { return SeResult::NOT_SUPPORTED; }
    SeResult eddsaSign(uint8_t, const uint8_t*, size_t, uint8_t*) override { return SeResult::NOT_SUPPORTED; }
    bool getRandom(uint8_t*, uint16_t) override { return false; }
    bool getRandomStrict(uint8_t*, uint16_t) override { return false; }
    bool getChipId(uint8_t*, uint8_t) override { return false; }
    bool getFwVersion(uint8_t[4], uint8_t[4]) override { return false; }
    bool fwUpdateRecommended() const override { return false; }
    uint16_t getRmemSlotSize() const override { return RMEM_SLOT_SIZE; }

    SeResult rmemRead(uint16_t slot, uint8_t* data, uint16_t maxLen, uint16_t* actual) override {
        std::lock_guard<std::mutex> guard(bus);
        if (unreadable.count(slot)) return SeResult::ERROR;
        auto it = rmem.find(slot);
        if (it == rmem.end()) {
            if (actual) *actual = 0;
            return SeResult::SLOT_EMPTY;
        }
        if (it->second.size() > maxLen) return SeResult::INVALID_PARAM;
        std::memcpy(data, it->second.data(), it->second.size());
        if (actual) *actual = static_cast<uint16_t>(it->second.size());
        return SeResult::OK;
    }

    SeResult rmemWrite(uint16_t slot, const uint8_t* data, uint16_t len) override {
        std::lock_guard<std::mutex> guard(bus);
        rmem[slot].assign(data, data + len);
        return SeResult::OK;
    }

    SeResult rmemErase(uint16_t slot) override {
        std::lock_guard<std::mutex> guard(bus);
        rmem.erase(slot);
        return SeResult::OK;
    }

    /** \brief Erases the slot, then writes header and payload, under one bus hold. */
    SeResult rmemWriteWithHeader(uint16_t slot, uint8_t moduleId, const char* name, uint8_t flags,
                                 const uint8_t* payload, uint16_t payloadLen) override {
        if (s_slow) std::this_thread::sleep_for(kLatency);
        RMemHeader header = {};
        header.magic = kRecordMagic;
        header.moduleId = moduleId;
        header.flags = flags;
        header.payloadLen = payloadLen;
        if (name) std::strncpy(header.name, name, sizeof(header.name) - 1);
        std::vector<uint8_t> record(sizeof(header) + payloadLen);
        std::memcpy(record.data(), &header, sizeof(header));
        if (payloadLen) std::memcpy(record.data() + sizeof(header), payload, payloadLen);

        std::lock_guard<std::mutex> guard(bus);
        rmem[slot] = record;
        return SeResult::OK;
    }

    SeResult rmemReadWithHeader(uint16_t slot, RMemHeader* headerOut, uint8_t*, uint16_t,
                                uint16_t* payloadLenOut) override {
        std::lock_guard<std::mutex> guard(bus);
        if (unreadable.count(slot)) return SeResult::ERROR;
        auto it = rmem.find(slot);
        if (it == rmem.end()) return SeResult::SLOT_EMPTY;
        RMemHeader header = {};
        if (it->second.size() < sizeof(header)) return SeResult::ERROR;
        std::memcpy(&header, it->second.data(), sizeof(header));
        if (header.magic != kRecordMagic) return SeResult::ERROR;
        if (headerOut) *headerOut = header;
        if (payloadLenOut) *payloadLenOut = header.payloadLen;
        return SeResult::OK;
    }

    /** \brief Writes a record behind the cache, as an earlier boot or another firmware left it. */
    void plantRecord(uint16_t slot, uint8_t moduleId, const char* name) {
        static const uint8_t kPayload[] = {1, 2, 3};
        rmemWriteWithHeader(slot, moduleId, name, 0, kPayload, sizeof(kPayload));
    }

    /** \brief Writes data without a record header. */
    void plantRaw(uint16_t slot) {
        static const uint8_t kRaw[] = {0x11, 0x22, 0x33, 0x44, 0x55};
        rmemWrite(slot, kRaw, sizeof(kRaw));
    }

    /** \brief Name in the record header of a slot, or "" when the slot holds no record. */
    std::string recordName(uint16_t slot) {
        RMemHeader header = {};
        uint16_t len = 0;
        if (rmemReadWithHeader(slot, &header, nullptr, 0, &len) != SeResult::OK) return "";
        return std::string(header.name, strnlen(header.name, sizeof(header.name)));
    }
};

static ModelSe s_se;

// ---------------------------------------------------------------------------
// Helpers
// ---------------------------------------------------------------------------

/** \brief Reboots the ESP32: RAM state is lost, NVS and R-Memory stay. */
static TropicStorage& reboot() {
    TropicStorage& storage = TropicStorage::instance();
    storage.~TropicStorage();
    new (&storage) TropicStorage();
    storage.setSecureElement(&s_se);
    storage.init();
    return storage;
}

/** \brief Names the cache lists for the password module, in slot order. */
static std::vector<std::string> listed() {
    std::vector<std::string> names;
    auto cb = [](uint16_t, const TropicStorage::CacheEntry& entry, void* user) {
        static_cast<std::vector<std::string>*>(user)->push_back(entry.name);
    };
    TropicStorage::instance().forEachSlot(kPasswordId, cb, &names);
    return names;
}

/** \brief Adds one password record through the storage layer. */
static bool add(const char* name, uint16_t* slotOut) {
    static const uint8_t kPayload[] = {9, 8, 7};
    return TropicStorage::instance().addRecord(kPasswordId, 0, kAllSlots, name, 0,
                                               kPayload, sizeof(kPayload), slotOut);
}

static bool headerStored() {
    std::lock_guard<std::mutex> guard(s_nvs.lock);
    return s_nvs.values.count(kHeaderKey) != 0;
}

void setUp() {
    s_nvs.values.clear();
    s_nvs.failSet = false;
    s_nvs.others = 0;
    s_nvs.writes = 0;
    s_se.rmem.clear();
    s_se.unreadable.clear();
    s_slow = false;
}

void tearDown() {}

// ---------------------------------------------------------------------------
// Tests
// ---------------------------------------------------------------------------

/** \brief Records on the chip and no cache in NVS: the boot rebuilds the cache. */
static void test_boot_rebuilds_missing_cache() {
    s_se.plantRecord(kPasswordStart, kPasswordId, "Bank");
    s_se.plantRecord(kPasswordStart + 1, kPasswordId, "Mail");

    TropicStorage& storage = reboot();

    TEST_ASSERT_TRUE(storage.isCacheValid());
    TEST_ASSERT_TRUE(headerStored());
    TEST_ASSERT_EQUAL(2, listed().size());
}

/** \brief A cache built for another slot map is rebuilt at boot. */
static void test_boot_rebuilds_cache_of_other_slot_map() {
    reboot();
    s_se.plantRecord(kPasswordStart, kPasswordId, "Bank");
    {
        std::lock_guard<std::mutex> guard(s_nvs.lock);
        s_nvs.values[kHeaderKey][4] ^= 0xFF;  // first byte of the map signature
    }

    TropicStorage& storage = reboot();

    TEST_ASSERT_TRUE(storage.isCacheValid());
    TEST_ASSERT_EQUAL(1, listed().size());
}

/** \brief Slots the cache calls free but that hold data or cannot be read are never written. */
static void test_new_record_never_overwrites_chip_data() {
    reboot();
    s_se.plantRecord(kPasswordStart, kPasswordId, "Bank");
    s_se.plantRaw(kPasswordStart + 1);
    s_se.unreadable.insert(kPasswordStart + 2);

    uint16_t slot = 0;
    TEST_ASSERT_TRUE(add("New", &slot));

    TEST_ASSERT_EQUAL_UINT16(kPasswordStart + 3, slot);
    TEST_ASSERT_EQUAL_STRING("Bank", s_se.recordName(kPasswordStart).c_str());
    TEST_ASSERT_EQUAL(5, s_se.rmem[kPasswordStart + 1].size());
    TEST_ASSERT_EQUAL_STRING("New", s_se.recordName(slot).c_str());
}

/** \brief A missing cache chunk fails the operation and leads to a rebuild, never to a reused slot. */
static void test_missing_chunk_is_an_error() {
    reboot();
    uint16_t first = 0;
    uint16_t second = 0;
    TEST_ASSERT_TRUE(add("Bank", &first));
    TEST_ASSERT_TRUE(add("Mail", &second));
    {
        std::lock_guard<std::mutex> guard(s_nvs.lock);
        s_nvs.values.erase("tr01_meta/c" + std::to_string(first / TropicStorage::CHUNK_SLOTS));
    }

    uint16_t slot = 0;
    TEST_ASSERT_FALSE(add("New", &slot));
    TEST_ASSERT_FALSE(TropicStorage::instance().isCacheValid());
    TEST_ASSERT_FALSE(headerStored());
    TEST_ASSERT_EQUAL_STRING("Bank", s_se.recordName(first).c_str());

    reboot();
    TEST_ASSERT_EQUAL(2, listed().size());
}

/** \brief A failed cache write reports failure, keeps the record and invalidates the cache. */
static void test_failed_cache_write_invalidates_cache() {
    reboot();
    s_nvs.failSet = true;
    uint16_t ghost = 0;
    TEST_ASSERT_FALSE(add("Ghost", &ghost));
    s_nvs.failSet = false;

    TEST_ASSERT_EQUAL_STRING("Ghost", s_se.recordName(kPasswordStart).c_str());
    TEST_ASSERT_FALSE(TropicStorage::instance().isCacheValid());

    reboot();
    std::vector<std::string> names = listed();
    TEST_ASSERT_EQUAL(1, names.size());
    TEST_ASSERT_EQUAL_STRING("Ghost", names[0].c_str());

    uint16_t next = 0;
    TEST_ASSERT_TRUE(add("Next", &next));
    TEST_ASSERT_EQUAL_UINT16(kPasswordStart + 1, next);
}

/** \brief Cleanup erases only records whose own header contradicts the slot map. */
static void test_cleanup_decides_from_chip() {
    reboot();
    s_se.plantRaw(0);
    s_se.plantRecord(kPasswordStart, kOtherId, "Stray");
    s_se.plantRecord(kPasswordStart + 1, kPasswordId, "Bank");
    s_se.plantRaw(kPasswordStart + 2);
    // Cache entry for slot 0 with a module that owns no range, as written into NVS.
    {
        std::lock_guard<std::mutex> guard(s_nvs.lock);
        auto& chunk0 = s_nvs.values["tr01_meta/c0"];
        chunk0[0] = kOtherId;
        chunk0[1] = TropicStorage::FLAG_USED;
    }

    TEST_ASSERT_TRUE(TropicStorage::instance().cleanup());

    TEST_ASSERT_EQUAL(1, s_se.rmem.count(0));
    TEST_ASSERT_EQUAL(0, s_se.rmem.count(kPasswordStart));
    TEST_ASSERT_EQUAL_STRING("Bank", s_se.recordName(kPasswordStart + 1).c_str());
    TEST_ASSERT_EQUAL(1, s_se.rmem.count(kPasswordStart + 2));
    TEST_ASSERT_EQUAL(1, listed().size());
}

/** \brief Two tasks add records while a third deletes records of the same cache chunk. */
static void test_three_tasks_add_and_delete() {
    constexpr int kRecords = 20;
    reboot();
    std::vector<uint16_t> oldSlots;
    for (int i = 0; i < kRecords; i++) {
        uint16_t slot = 0;
        TEST_ASSERT_TRUE(add(("old" + std::to_string(i)).c_str(), &slot));
        oldSlots.push_back(slot);
    }
    s_slow = true;

    auto& storage = TropicStorage::instance();
    bool addsOk[2] = {true, true};
    bool deletesOk = true;
    auto adder = [&](int task) {
        for (int i = 0; i < kRecords; i++) {
            uint16_t slot = 0;
            std::string name = std::to_string(task) + "new" + std::to_string(i);
            addsOk[task] &= add(name.c_str(), &slot);
        }
    };
    std::thread adderA(adder, 0);
    std::thread adderB(adder, 1);
    std::thread deleter([&] {
        for (uint16_t slot : oldSlots) {
            deletesOk &= s_se.rmemErase(slot) == SeResult::OK;
            deletesOk &= storage.eraseSlot(kPasswordId, slot);
        }
    });
    adderA.join();
    adderB.join();
    deleter.join();
    s_slow = false;

    TEST_ASSERT_TRUE(addsOk[0] && addsOk[1]);
    TEST_ASSERT_TRUE(deletesOk);
    std::set<std::string> onChip;
    for (uint16_t slot = kPasswordStart; slot <= kPasswordEnd; slot++) {
        std::string name = s_se.recordName(slot);
        if (!name.empty()) onChip.insert(name);
    }
    std::vector<std::string> names = listed();
    std::set<std::string> inCache(names.begin(), names.end());
    TEST_ASSERT_EQUAL(2 * kRecords, onChip.size());
    TEST_ASSERT_EQUAL(2 * kRecords, names.size());
    TEST_ASSERT_TRUE(onChip == inCache);
}

static size_t available() {
    nvs_stats_t stats;
    nvs_get_stats("nvs", &stats);
    return stats.available_entries;
}

/** \brief A full NVS gets the space of the cache back at boot, which the PIN record needs;
 *         the cache then works from RAM, and later boots write nothing. */
static void test_full_nvs_moves_the_cache_to_ram() {
    reboot();
    uint16_t slot = 0;
    TEST_ASSERT_TRUE(add("Bank", &slot));
    s_nvs.others = available();
    TEST_ASSERT_EQUAL(0, available());

    TEST_ASSERT_TRUE(reboot().isCacheValid());
    TEST_ASSERT_TRUE(available() >= cdc::core::NVS_FIRMWARE_RESERVE_ENTRIES);
    TEST_ASSERT_EQUAL(1, listed().size());

    s_nvs.writes = 0;
    TEST_ASSERT_TRUE(add("Mail", &slot));
    TEST_ASSERT_EQUAL(2, listed().size());
    TEST_ASSERT_TRUE(TropicStorage::instance().eraseSlot(kPasswordId, slot));
    TEST_ASSERT_EQUAL(1, listed().size());
    for (int i = 0; i < 3; i++) TEST_ASSERT_TRUE(reboot().isCacheValid());
    TEST_ASSERT_EQUAL(2, listed().size());
    TEST_ASSERT_EQUAL(0, s_nvs.writes);
}

/** \brief For no fill level do boots without other changes keep moving the cache. */
static void test_cache_place_is_stable_at_every_fill_level() {
    bool inNvs = false;
    bool inRam = false;
    for (size_t others = kNvsEntries - 700; others <= kNvsEntries - 320; others++) {
        setUp();
        reboot();
        s_nvs.others = others;
        reboot();
        s_nvs.writes = 0;
        reboot();
        reboot();
        TEST_ASSERT_EQUAL(0, s_nvs.writes);
        TEST_ASSERT_TRUE(available() >= cdc::core::NVS_FIRMWARE_RESERVE_ENTRIES);
        (headerStored() ? inNvs : inRam) = true;
    }
    TEST_ASSERT_TRUE(inNvs && inRam);
}

/** \brief The cache returns to NVS once there is room for it and the reserve. */
static void test_cache_returns_to_nvs() {
    reboot();
    s_nvs.others = kNvsEntries - 400;
    reboot();
    TEST_ASSERT_FALSE(headerStored());
    s_nvs.others = 0;
    TEST_ASSERT_TRUE(reboot().isCacheValid());
    TEST_ASSERT_TRUE(headerStored());
}

int main(int, char**) {
    UNITY_BEGIN();
    RUN_TEST(test_boot_rebuilds_missing_cache);
    RUN_TEST(test_boot_rebuilds_cache_of_other_slot_map);
    RUN_TEST(test_new_record_never_overwrites_chip_data);
    RUN_TEST(test_missing_chunk_is_an_error);
    RUN_TEST(test_failed_cache_write_invalidates_cache);
    RUN_TEST(test_cleanup_decides_from_chip);
    RUN_TEST(test_three_tasks_add_and_delete);
    RUN_TEST(test_full_nvs_moves_the_cache_to_ram);
    RUN_TEST(test_cache_place_is_stable_at_every_fill_level);
    RUN_TEST(test_cache_returns_to_nvs);
    return UNITY_END();
}
