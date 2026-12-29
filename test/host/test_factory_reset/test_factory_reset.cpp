/**
 * \file
 * \brief Host unit test for the full wipe, the data level and the attestation
 *        key.
 *
 * Compiles components/cdc_core/src/FactoryReset.cpp on the host against
 * models of NVS, the data partitions and the secure element, and
 * AttestationKeyService.cpp in attestation_key_service.cpp. Covers the boot
 * decision (\ref cdc::core::checkWipeRequired), the order of the full wipe,
 * the wipe markers, \ref cdc::core::wipeTropic, the duress
 * \ref cdc::core::selfDestruct and the rule that only the wipe generates the
 * attestation key.
 */

#include "../../../components/cdc_core/src/FactoryReset.cpp"

static bool s_reportsDiscarded = false;
extern "C" void feedback_report(feedback_service_t, feedback_op_t, feedback_result_t) {}
extern "C" void feedback_discard_stored(void) { s_reportsDiscarded = true; }
#include "cdc_core/AttestationKeyService.h"

#include <unity.h>

#include <cstdlib>
#include <cstring>
#include <map>
#include <string>
#include <vector>

namespace core = cdc::core;
using cdc::hal::ISecureElement;
using cdc::hal::SeResult;
using core::WipeCheck;

/** \brief Profile byte of the simulated firmware. */
static constexpr uint8_t kProfile = 0x03;
static constexpr uint8_t kOtherProfile = 0x01;
/** \brief Partition size of the model: four flash sectors. */
static constexpr uint32_t kPartitionSize = 4 * 4096;
static constexpr uint8_t kErased = 0xFF;
static constexpr uint8_t kData = 0xAB;
/** \brief Sequence value for an operation that never ran. */
static constexpr int kNever = -1;

// ---------------------------------------------------------------------------
// Operation sequence shared by all models
// ---------------------------------------------------------------------------

static int s_seq = 0;

// ---------------------------------------------------------------------------
// NVS model
// ---------------------------------------------------------------------------

struct NvsValue {
    bool isU32;
    uint32_t value;
};

struct NvsModel {
    std::map<std::string, std::map<std::string, NvsValue>> ns;
    std::vector<std::string> handles;
    esp_err_t openError = ESP_OK;
    esp_err_t setError = ESP_OK;
    int erasedAt = kNever;
    int markersAt = kNever;
};

static NvsModel s_nvs;

esp_err_t nvs_flash_erase(void) {
    s_nvs.ns.clear();
    s_nvs.erasedAt = s_seq++;
    return ESP_OK;
}

esp_err_t nvs_flash_init(void) { return ESP_OK; }

esp_err_t nvs_open(const char* name, nvs_open_mode_t mode, nvs_handle_t* handle) {
    if (s_nvs.openError != ESP_OK) return s_nvs.openError;
    if (mode == NVS_READONLY && !s_nvs.ns.count(name)) return ESP_ERR_NVS_NOT_FOUND;
    s_nvs.ns[name];
    s_nvs.handles.push_back(name);
    *handle = static_cast<nvs_handle_t>(s_nvs.handles.size());
    return ESP_OK;
}

void nvs_close(nvs_handle_t) {}

static std::map<std::string, NvsValue>& space(nvs_handle_t handle) {
    return s_nvs.ns[s_nvs.handles.at(handle - 1)];
}

static esp_err_t nvsGet(nvs_handle_t handle, const char* key, bool isU32, uint32_t* out) {
    auto& entries = space(handle);
    auto it = entries.find(key);
    if (it == entries.end()) return ESP_ERR_NVS_NOT_FOUND;
    if (it->second.isU32 != isU32) return ESP_ERR_NVS_TYPE_MISMATCH;
    *out = it->second.value;
    return ESP_OK;
}

static esp_err_t nvsSet(nvs_handle_t handle, const char* key, bool isU32, uint32_t value) {
    if (s_nvs.setError != ESP_OK) return s_nvs.setError;
    space(handle)[key] = {isU32, value};
    s_nvs.markersAt = s_seq++;
    return ESP_OK;
}

esp_err_t nvs_get_u8(nvs_handle_t handle, const char* key, uint8_t* value) {
    uint32_t v = 0;
    esp_err_t err = nvsGet(handle, key, false, &v);
    if (err == ESP_OK) *value = static_cast<uint8_t>(v);
    return err;
}

esp_err_t nvs_get_u32(nvs_handle_t handle, const char* key, uint32_t* value) {
    return nvsGet(handle, key, true, value);
}

esp_err_t nvs_set_u8(nvs_handle_t handle, const char* key, uint8_t value) {
    return nvsSet(handle, key, false, value);
}

esp_err_t nvs_set_u32(nvs_handle_t handle, const char* key, uint32_t value) {
    return nvsSet(handle, key, true, value);
}

esp_err_t nvs_erase_key(nvs_handle_t handle, const char* key) {
    return space(handle).erase(key) ? ESP_OK : ESP_ERR_NVS_NOT_FOUND;
}

esp_err_t nvs_commit(nvs_handle_t) { return ESP_OK; }

/** \brief Stores the wipe markers as a completed wipe of an earlier firmware would. */
static void storeMarkers(uint8_t profile, uint32_t level) {
    auto& entries = s_nvs.ns[core::kBootProfileNs];
    entries[core::kBootProfileKey] = {false, profile};
    entries[core::kDataLevelKey] = {true, level};
}

/** \brief Stored data level, or kNever when absent. */
static int64_t storedLevel() {
    uint32_t level = 0;
    return core::readDataLevel(&level) == ESP_OK ? static_cast<int64_t>(level) : kNever;
}

// ---------------------------------------------------------------------------
// Partition model
// ---------------------------------------------------------------------------

struct PartitionModel {
    esp_partition_t part;
    std::vector<uint8_t> bytes;
    bool present;
    esp_err_t eraseError;
    int erasedAt;
};

static PartitionModel s_fat;
static PartitionModel s_coredump;
static PartitionModel s_keystore;

static void resetPartition(PartitionModel& p, esp_partition_subtype_t subtype, const char* label) {
    p.part = {};
    p.part.type = ESP_PARTITION_TYPE_DATA;
    p.part.subtype = subtype;
    p.part.size = kPartitionSize;
    std::strncpy(p.part.label, label, sizeof(p.part.label) - 1);
    p.bytes.assign(kPartitionSize, kData);
    p.present = true;
    p.eraseError = ESP_OK;
    p.erasedAt = kNever;
}

static PartitionModel* findPartition(const esp_partition_t* part) {
    if (part == &s_fat.part) return &s_fat;
    if (part == &s_coredump.part) return &s_coredump;
    return nullptr;
}

const esp_partition_t* esp_partition_find_first(esp_partition_type_t type,
                                                esp_partition_subtype_t subtype,
                                                const char*) {
    if (type != ESP_PARTITION_TYPE_DATA) return nullptr;
    if (subtype == ESP_PARTITION_SUBTYPE_DATA_FAT && s_fat.present) return &s_fat.part;
    if (subtype == ESP_PARTITION_SUBTYPE_DATA_COREDUMP && s_coredump.present) return &s_coredump.part;
    return nullptr;
}

esp_err_t esp_partition_erase_range(const esp_partition_t* part, size_t offset, size_t size) {
    PartitionModel* p = findPartition(part);
    TEST_ASSERT_NOT_NULL(p);
    if (p->eraseError != ESP_OK) return p->eraseError;
    TEST_ASSERT_TRUE(offset + size <= p->bytes.size());
    std::memset(p->bytes.data() + offset, kErased, size);
    p->erasedAt = s_seq++;
    return ESP_OK;
}

/** \brief Like ESP-IDF, erases the NVS partition of this label or reports that there is none. */
esp_err_t nvs_flash_erase_partition(const char* label) {
    if (!s_keystore.present || std::strcmp(label, s_keystore.part.label) != 0) return ESP_ERR_NOT_FOUND;
    if (s_keystore.eraseError != ESP_OK) return s_keystore.eraseError;
    s_keystore.bytes.assign(kPartitionSize, kErased);
    s_keystore.erasedAt = s_seq++;
    return ESP_OK;
}

static bool allErased(const PartitionModel& p) {
    for (uint8_t b : p.bytes) {
        if (b != kErased) return false;
    }
    return true;
}

// ---------------------------------------------------------------------------
// Secure element model
// ---------------------------------------------------------------------------

/** \brief Answers like the TROPIC01 driver: R-Memory records of any size. */
class ModelSe : public ISecureElement {
public:
    bool ecc[ECC_SLOT_COUNT] = {};
    cdc::hal::EccCurve curve[ECC_SLOT_COUNT] = {};
    std::map<uint16_t, std::vector<uint8_t>> rmem;
    bool session = true;
    bool sessionStartSucceeds = false;
    int failRmemEraseSlot = kNever;
    int failEccDeleteSlot = kNever;
    bool failEccGenerate = false;
    SeResult pubKeyResult = SeResult::OK;
    int lastEraseAt = kNever;
    int generated = 0;
    int deleted = 0;
    int pubKeyReads = 0;

    bool init() override { return true; }
    bool start() override { return true; }
    void stop() override {}
    cdc::core::ServiceState getState() const override { return cdc::core::ServiceState{}; }
    const char* getName() const override { return "model"; }
    bool sessionStart() override {
        if (sessionStartSucceeds) session = true;
        return session;
    }
    void sessionEnd() override {}
    bool isSessionActive() const override { return session; }
    void sleep() override {}
    SeResult pairingKeyWrite(uint8_t, const uint8_t[32]) override { return SeResult::NOT_SUPPORTED; }
    SeResult pairingKeyInvalidate(uint8_t) override { return SeResult::NOT_SUPPORTED; }
    uint8_t activePairingSlot() const override { return 0; }
    SeResult eccGenerate(uint8_t s, cdc::hal::EccCurve c) override {
        generated++;
        if (failEccGenerate) return SeResult::ERROR;
        ecc[s] = true;
        curve[s] = c;
        return SeResult::OK;
    }
    SeResult eccImport(uint8_t s, const uint8_t*, cdc::hal::EccCurve) override { ecc[s] = true; return SeResult::OK; }
    SeResult eccGetPublicKey(uint8_t s, uint8_t*, cdc::hal::EccCurve* c) override {
        pubKeyReads++;
        if (pubKeyResult != SeResult::OK) return pubKeyResult;
        if (!ecc[s]) return SeResult::SLOT_EMPTY;
        if (c) *c = curve[s];
        return SeResult::OK;
    }
    SeResult eccDelete(uint8_t s) override {
        deleted++;
        if (s == failEccDeleteSlot) return SeResult::ERROR;
        ecc[s] = false;
        lastEraseAt = s_seq++;
        return SeResult::OK;
    }
    bool eccSlotUsed(uint8_t s) const override { return ecc[s]; }
    SeResult ecdsaSign(uint8_t, const uint8_t*, size_t, uint8_t*, size_t*) override { return SeResult::NOT_SUPPORTED; }
    SeResult ecdsaSignDigest(uint8_t, const uint8_t[32], uint8_t*, size_t*) override { return SeResult::NOT_SUPPORTED; }
    SeResult eddsaSign(uint8_t, const uint8_t*, size_t, uint8_t*) override { return SeResult::NOT_SUPPORTED; }
    SeResult rmemRead(uint16_t slot, uint8_t* data, uint16_t maxLen, uint16_t* actual) override {
        auto it = rmem.find(slot);
        if (it == rmem.end()) { if (actual) *actual = 0; return SeResult::SLOT_EMPTY; }
        if (it->second.size() > maxLen) return SeResult::INVALID_PARAM;
        std::memcpy(data, it->second.data(), it->second.size());
        if (actual) *actual = static_cast<uint16_t>(it->second.size());
        return SeResult::OK;
    }
    SeResult rmemWrite(uint16_t slot, const uint8_t* d, uint16_t n) override {
        rmem[slot].assign(d, d + n);
        return SeResult::OK;
    }
    SeResult rmemErase(uint16_t slot) override {
        if (slot == failRmemEraseSlot) return SeResult::ERROR;
        rmem.erase(slot);
        lastEraseAt = s_seq++;
        return SeResult::OK;
    }
    SeResult rmemWriteWithHeader(uint16_t, uint8_t, const char*, uint8_t, const uint8_t*, uint16_t) override {
        return SeResult::NOT_SUPPORTED;
    }
    SeResult rmemReadWithHeader(uint16_t, RMemHeader*, uint8_t*, uint16_t, uint16_t*) override {
        return SeResult::NOT_SUPPORTED;
    }
    bool getRandom(uint8_t*, uint16_t) override { return false; }
    bool getRandomStrict(uint8_t*, uint16_t) override { return false; }
    bool getChipId(uint8_t*, uint8_t) override { return false; }
    bool getFwVersion(uint8_t[4], uint8_t[4]) override { return false; }
    bool fwUpdateRecommended() const override { return false; }
    uint16_t getRmemSlotSize() const override { return RMEM_SLOT_SIZE; }

    /** \brief Fills records of 1 to 444 bytes and three ECC keys. */
    void fill() {
        static const uint16_t sizes[] = {211, 1, 4, 5, 22, 444, 300};
        constexpr uint16_t kSlotStride = 70;
        for (uint16_t i = 0; i < sizeof(sizes) / sizeof(sizes[0]); i++) {
            std::vector<uint8_t> v(sizes[i], kData);
            rmemWrite(static_cast<uint16_t>(i * kSlotStride), v.data(), sizes[i]);
        }
        ecc[0] = ecc[9] = ecc[31] = true;
    }

    /** \brief True when only a P-256 attestation key in ECC slot 0 remains. */
    bool wiped() const {
        for (uint8_t s = 1; s < ECC_SLOT_COUNT; s++) {
            if (ecc[s]) return false;
        }
        return ecc[0] && curve[0] == cdc::hal::EccCurve::P256 && rmem.empty();
    }
};

// ---------------------------------------------------------------------------
// ESP-IDF and log stubs
// ---------------------------------------------------------------------------

const char* esp_err_to_name(esp_err_t) { return "ERR"; }

/** \brief Thrown by the esp_restart stub so a test regains control. */
struct Restarted {};
static int s_restartAt = kNever;

void esp_restart(void) {
    s_restartAt = s_seq++;
    throw Restarted{};
}

extern "C" void log_write(log_level_t, const char*, const char*, ...) {}

// ---------------------------------------------------------------------------
// Boot sequence as main.cpp runs it
// ---------------------------------------------------------------------------

static ModelSe s_se;

/** \brief One boot of a firmware with `profile` and `minLevel`; returns whether the full wipe ran. */
static bool boot(uint8_t profile, uint32_t minLevel) {
    const WipeCheck check = core::checkWipeRequired(profile, minLevel);
    TEST_ASSERT_TRUE(check != WipeCheck::NvsFault);
    if (check == WipeCheck::NotRequired) {
        return false;
    }
    TEST_ASSERT_EQUAL_INT(ESP_OK, core::wipeFlashData());
    core::finishFullWipe(&s_se, profile, minLevel);
    return true;
}

/** \brief Runs the duress self-destruct; returns once it restarted. */
static void selfDestruct(void (*quiesce)() = [] {}) {
    try {
        core::selfDestruct(&s_se, kProfile, quiesce);
    } catch (const Restarted&) {
    }
}

void setUp(void) {
    s_seq = 0;
    s_restartAt = kNever;
    s_nvs = NvsModel{};
    resetPartition(s_fat, ESP_PARTITION_SUBTYPE_DATA_FAT, "vfat");
    resetPartition(s_coredump, ESP_PARTITION_SUBTYPE_DATA_COREDUMP, "coredump");
    resetPartition(s_keystore, ESP_PARTITION_SUBTYPE_DATA_NVS, "keystore");
    s_se = ModelSe{};
    s_se.fill();
}

void tearDown(void) {}

// ---------------------------------------------------------------------------
// Data level
// ---------------------------------------------------------------------------

static void test_missing_level_wipes_then_stores_minimum(void) {
    TEST_ASSERT_TRUE(boot(kProfile, core::kMinDataLevel));
    TEST_ASSERT_EQUAL_INT64(core::kMinDataLevel, storedLevel());
    TEST_ASSERT_TRUE(s_se.wiped());
}

static void test_profile_without_level_wipes(void) {
    s_nvs.ns[core::kBootProfileNs][core::kBootProfileKey] = {false, kProfile};
    TEST_ASSERT_TRUE(boot(kProfile, core::kMinDataLevel));
    TEST_ASSERT_EQUAL_INT64(core::kMinDataLevel, storedLevel());
}

static void test_level_at_minimum_does_not_wipe(void) {
    // The check takes no APP_VERSION: every release with a minimum of 1
    // (0.9.1, 0.10.0, 1.0.0 without a format change) boots like this.
    storeMarkers(kProfile, 1);
    TEST_ASSERT_FALSE(boot(kProfile, 1));
    TEST_ASSERT_EQUAL_INT64(1, storedLevel());
    TEST_ASSERT_FALSE(s_se.wiped());
    TEST_ASSERT_EQUAL_INT(kNever, s_fat.erasedAt);
}

static void test_newer_level_is_neither_wiped_nor_lowered(void) {
    storeMarkers(kProfile, 2);
    TEST_ASSERT_FALSE(boot(kProfile, 1));
    TEST_ASSERT_EQUAL_INT64(2, storedLevel());
    TEST_ASSERT_EQUAL_INT(kNever, s_nvs.markersAt);
    TEST_ASSERT_FALSE(s_se.wiped());
}

static void test_raised_minimum_wipes_once(void) {
    storeMarkers(kProfile, 1);
    TEST_ASSERT_TRUE(boot(kProfile, 2));
    TEST_ASSERT_EQUAL_INT64(2, storedLevel());
    TEST_ASSERT_FALSE(boot(kProfile, 2));
}

static void test_second_boot_does_not_wipe(void) {
    TEST_ASSERT_TRUE(boot(kProfile, core::kMinDataLevel));
    s_se.fill();
    TEST_ASSERT_FALSE(boot(kProfile, core::kMinDataLevel));
    TEST_ASSERT_FALSE(s_se.wiped());
}

static void test_mistyped_level_wipes(void) {
    auto& entries = s_nvs.ns[core::kBootProfileNs];
    entries[core::kBootProfileKey] = {false, kProfile};
    entries[core::kDataLevelKey] = {false, 1};
    TEST_ASSERT_TRUE(core::checkWipeRequired(kProfile, 1) == WipeCheck::Required);
}

static void test_profile_change_wipes_with_current_level(void) {
    storeMarkers(kOtherProfile, core::kMinDataLevel);
    TEST_ASSERT_TRUE(boot(kProfile, core::kMinDataLevel));
    TEST_ASSERT_FALSE(boot(kProfile, core::kMinDataLevel));
}

static void test_nvs_fault_is_reported_not_wiped(void) {
    storeMarkers(kProfile, core::kMinDataLevel);
    s_nvs.openError = ESP_FAIL;
    TEST_ASSERT_TRUE(core::checkWipeRequired(kProfile, core::kMinDataLevel) == WipeCheck::NvsFault);
}

// ---------------------------------------------------------------------------
// Full wipe order and markers
// ---------------------------------------------------------------------------

static void test_full_wipe_order(void) {
    storeMarkers(kOtherProfile, core::kMinDataLevel);
    TEST_ASSERT_TRUE(boot(kProfile, core::kMinDataLevel));

    TEST_ASSERT_TRUE(allErased(s_keystore));
    TEST_ASSERT_TRUE(allErased(s_fat));
    TEST_ASSERT_TRUE(allErased(s_coredump));
    TEST_ASSERT_TRUE(s_se.wiped());
    TEST_ASSERT_TRUE(s_nvs.erasedAt < s_keystore.erasedAt);
    TEST_ASSERT_TRUE(s_keystore.erasedAt < s_fat.erasedAt);
    TEST_ASSERT_TRUE(s_fat.erasedAt < s_coredump.erasedAt);
    TEST_ASSERT_TRUE(s_coredump.erasedAt < s_se.lastEraseAt);
    TEST_ASSERT_TRUE(s_se.lastEraseAt < s_nvs.markersAt);
}

static void test_flash_wipe_removes_markers_first(void) {
    storeMarkers(kProfile, core::kMinDataLevel);
    s_fat.eraseError = ESP_FAIL;
    TEST_ASSERT_EQUAL_INT(ESP_FAIL, core::wipeFlashData());
    TEST_ASSERT_EQUAL_INT64(kNever, storedLevel());
    TEST_ASSERT_EQUAL_INT(kNever, s_coredump.erasedAt);
    TEST_ASSERT_TRUE(core::checkWipeRequired(kProfile, core::kMinDataLevel) == WipeCheck::Required);
}

static void test_missing_partition_fails_flash_wipe(void) {
    s_coredump.present = false;
    TEST_ASSERT_EQUAL_INT(ESP_ERR_NOT_FOUND, core::wipeFlashData());
}

static void test_missing_key_store_does_not_stop_the_wipe(void) {
    s_keystore.present = false;
    TEST_ASSERT_TRUE(boot(kProfile, core::kMinDataLevel));
    TEST_ASSERT_TRUE(allErased(s_fat));
    TEST_ASSERT_EQUAL_INT64(core::kMinDataLevel, storedLevel());
}

static void test_failed_key_store_erase_keeps_wipe_pending(void) {
    storeMarkers(kProfile, core::kMinDataLevel);
    s_keystore.eraseError = ESP_FAIL;
    TEST_ASSERT_EQUAL_INT(ESP_FAIL, core::wipeFlashData());
    TEST_ASSERT_TRUE(core::checkWipeRequired(kProfile, core::kMinDataLevel) == WipeCheck::Required);
}

static void test_incomplete_tropic_wipe_repeats_on_next_boot(void) {
    s_se.failRmemEraseSlot = 140;
    TEST_ASSERT_TRUE(boot(kProfile, core::kMinDataLevel));
    TEST_ASSERT_EQUAL_INT64(kNever, storedLevel());

    s_se.failRmemEraseSlot = kNever;
    TEST_ASSERT_TRUE(boot(kProfile, core::kMinDataLevel));
    TEST_ASSERT_EQUAL_INT64(core::kMinDataLevel, storedLevel());
    TEST_ASSERT_TRUE(s_se.wiped());
}

static void test_failed_marker_store_keeps_wipe_pending(void) {
    TEST_ASSERT_EQUAL_INT(ESP_OK, core::wipeFlashData());
    s_nvs.setError = ESP_FAIL;
    TEST_ASSERT_FALSE(core::finishFullWipe(&s_se, kProfile, core::kMinDataLevel));
    s_nvs.setError = ESP_OK;
    TEST_ASSERT_TRUE(core::checkWipeRequired(kProfile, core::kMinDataLevel) == WipeCheck::Required);
}

// ---------------------------------------------------------------------------
// wipeTropic
// ---------------------------------------------------------------------------

static void test_wipe_tropic_erases_every_record(void) {
    const core::TropicWipeResult r = core::wipeTropic(&s_se);
    TEST_ASSERT_TRUE(s_se.wiped());
    TEST_ASSERT_TRUE(r.complete());
}

static void test_failed_rmem_erase_keeps_wipe_incomplete(void) {
    s_se.failRmemEraseSlot = 140;
    const core::TropicWipeResult r = core::wipeTropic(&s_se);
    TEST_ASSERT_FALSE(r.complete());
    TEST_ASSERT_EQUAL_UINT16(1, r.rmemFailed);
    TEST_ASSERT_EQUAL_size_t(1, s_se.rmem.size());
    TEST_ASSERT_EQUAL_size_t(1, s_se.rmem.count(140));
}

static void test_failed_ecc_erase_keeps_wipe_incomplete(void) {
    s_se.failEccDeleteSlot = 9;
    const core::TropicWipeResult r = core::wipeTropic(&s_se);
    TEST_ASSERT_FALSE(r.complete());
    TEST_ASSERT_EQUAL_UINT16(1, r.eccFailed);
    TEST_ASSERT_TRUE(s_se.rmem.empty());
}

static void test_no_session_keeps_wipe_incomplete(void) {
    s_se.session = false;
    const core::TropicWipeResult r = core::wipeTropic(&s_se);
    TEST_ASSERT_FALSE(r.sessionReady);
    TEST_ASSERT_FALSE(r.complete());
    TEST_ASSERT_FALSE(s_se.wiped());
}

static void test_wipe_tropic_reports_progress(void) {
    static uint16_t calls = 0;
    static uint16_t last = 0;
    calls = 0;
    constexpr uint16_t kEvery = 128;
    core::wipeTropic(&s_se, kEvery, [](uint16_t current, uint16_t) { calls++; last = current; });
    TEST_ASSERT_EQUAL_UINT16(ISecureElement::RMEM_SLOT_COUNT / kEvery + 1, calls);
    TEST_ASSERT_EQUAL_UINT16(ISecureElement::RMEM_SLOT_COUNT, last);
}

static void test_failed_key_generation_keeps_wipe_pending(void) {
    s_se.failEccGenerate = true;
    TEST_ASSERT_TRUE(boot(kProfile, core::kMinDataLevel));
    TEST_ASSERT_EQUAL_INT64(kNever, storedLevel());

    s_se.failEccGenerate = false;
    TEST_ASSERT_TRUE(boot(kProfile, core::kMinDataLevel));
    TEST_ASSERT_EQUAL_INT64(core::kMinDataLevel, storedLevel());
    TEST_ASSERT_TRUE(s_se.wiped());
}

// ---------------------------------------------------------------------------
// Duress self-destruct
// ---------------------------------------------------------------------------

static void test_self_destruct_wipes_before_restart(void) {
    storeMarkers(kProfile, core::kMinDataLevel);
    selfDestruct();

    TEST_ASSERT_NOT_EQUAL_INT(kNever, s_restartAt);
    TEST_ASSERT_TRUE(allErased(s_keystore));
    TEST_ASSERT_TRUE(allErased(s_fat));
    TEST_ASSERT_TRUE(allErased(s_coredump));
    TEST_ASSERT_TRUE(s_se.wiped());
    TEST_ASSERT_TRUE(s_se.lastEraseAt < s_nvs.erasedAt);  // secure element before the flash data
    TEST_ASSERT_TRUE(s_nvs.erasedAt < s_fat.erasedAt);
    TEST_ASSERT_TRUE(s_se.lastEraseAt < s_restartAt);
    TEST_ASSERT_TRUE(s_nvs.markersAt < s_restartAt);
    TEST_ASSERT_EQUAL_INT64(core::kMinDataLevel, storedLevel());
    TEST_ASSERT_FALSE(boot(kProfile, core::kMinDataLevel));
}

/** \brief Slot that a host request writes while the wipe waits for it. */
static constexpr uint16_t kLateSlot = 3;

static void test_secrets_are_gone_before_the_quiesce(void) {
    storeMarkers(kProfile, core::kMinDataLevel);
    static bool called = false;
    called = false;
    s_reportsDiscarded = false;
    selfDestruct([] {
        called = true;
        TEST_ASSERT_TRUE(s_se.wiped());
        TEST_ASSERT_TRUE(core::checkWipeRequired(kProfile, core::kMinDataLevel) == WipeCheck::Required);
        s_se.rmemWrite(kLateSlot, &kData, sizeof(kData));
    });
    TEST_ASSERT_TRUE(called);
    TEST_ASSERT_TRUE(s_reportsDiscarded);
    TEST_ASSERT_TRUE(s_se.wiped());
}

static void test_incomplete_self_destruct_repeats_at_boot(void) {
    storeMarkers(kProfile, core::kMinDataLevel);
    s_se.failRmemEraseSlot = 140;
    selfDestruct();
    TEST_ASSERT_NOT_EQUAL_INT(kNever, s_restartAt);
    TEST_ASSERT_EQUAL_INT64(kNever, storedLevel());

    s_se.failRmemEraseSlot = kNever;
    TEST_ASSERT_TRUE(boot(kProfile, core::kMinDataLevel));
    TEST_ASSERT_TRUE(s_se.wiped());
}

static void test_self_destruct_wipes_tropic_when_flash_wipe_fails(void) {
    storeMarkers(kProfile, core::kMinDataLevel);
    s_fat.eraseError = ESP_FAIL;
    selfDestruct();

    TEST_ASSERT_NOT_EQUAL_INT(kNever, s_restartAt);
    TEST_ASSERT_TRUE(s_se.wiped());
    TEST_ASSERT_TRUE(s_se.lastEraseAt < s_restartAt);
    TEST_ASSERT_TRUE(core::checkWipeRequired(kProfile, core::kMinDataLevel) == WipeCheck::Required);
}

static void test_self_destruct_starts_session(void) {
    storeMarkers(kProfile, core::kMinDataLevel);
    s_se.session = false;
    s_se.sessionStartSucceeds = true;
    selfDestruct();

    TEST_ASSERT_TRUE(s_se.wiped());
    TEST_ASSERT_EQUAL_INT64(core::kMinDataLevel, storedLevel());
}

// ---------------------------------------------------------------------------
// Attestation key check
// ---------------------------------------------------------------------------

/** \brief Starts the service, then lets three retry intervals pass. */
static core::AttestationKeyService::KeyState startAttestation(void) {
    static constexpr uint32_t kTickMs = 3000;
    static constexpr int kTicks = 3;
    core::AttestationKeyService svc;
    svc.setSecureElement(&s_se);
    svc.start();
    for (int i = 1; i <= kTicks; i++) {
        svc.onTick(static_cast<uint32_t>(i) * kTickMs);
    }
    return svc.keyState();
}

static void test_attestation_key_from_wipe_is_ready(void) {
    TEST_ASSERT_TRUE(core::wipeTropic(&s_se).complete());
    const int generated = s_se.generated;
    const int deleted = s_se.deleted;
    TEST_ASSERT_TRUE(startAttestation() == core::AttestationKeyService::KeyState::READY);
    TEST_ASSERT_EQUAL_INT(1, s_se.pubKeyReads);
    TEST_ASSERT_EQUAL_INT(generated, s_se.generated);
    TEST_ASSERT_EQUAL_INT(deleted, s_se.deleted);
}

static void test_missing_attestation_key_is_unreadable(void) {
    s_se.ecc[0] = false;
    TEST_ASSERT_TRUE(startAttestation() == core::AttestationKeyService::KeyState::UNREADABLE);
    TEST_ASSERT_EQUAL_INT(1, s_se.pubKeyReads);
    TEST_ASSERT_EQUAL_INT(0, s_se.generated);
    TEST_ASSERT_EQUAL_INT(0, s_se.deleted);
    TEST_ASSERT_FALSE(s_se.ecc[0]);
}

static void test_wrong_curve_attestation_key_is_unreadable(void) {
    s_se.curve[0] = cdc::hal::EccCurve::ED25519;
    TEST_ASSERT_TRUE(startAttestation() == core::AttestationKeyService::KeyState::UNREADABLE);
    TEST_ASSERT_EQUAL_INT(0, s_se.generated);
    TEST_ASSERT_EQUAL_INT(0, s_se.deleted);
    TEST_ASSERT_TRUE(s_se.curve[0] == cdc::hal::EccCurve::ED25519);
}

static void test_attestation_read_error_is_retried(void) {
    s_se.pubKeyResult = SeResult::ERROR;
    TEST_ASSERT_TRUE(startAttestation() == core::AttestationKeyService::KeyState::PENDING);
    TEST_ASSERT_EQUAL_INT(4, s_se.pubKeyReads);
    TEST_ASSERT_EQUAL_INT(0, s_se.generated);
    TEST_ASSERT_EQUAL_INT(0, s_se.deleted);
}

int main(int, char**) {
    UNITY_BEGIN();
    RUN_TEST(test_missing_level_wipes_then_stores_minimum);
    RUN_TEST(test_profile_without_level_wipes);
    RUN_TEST(test_level_at_minimum_does_not_wipe);
    RUN_TEST(test_newer_level_is_neither_wiped_nor_lowered);
    RUN_TEST(test_raised_minimum_wipes_once);
    RUN_TEST(test_second_boot_does_not_wipe);
    RUN_TEST(test_mistyped_level_wipes);
    RUN_TEST(test_profile_change_wipes_with_current_level);
    RUN_TEST(test_nvs_fault_is_reported_not_wiped);
    RUN_TEST(test_full_wipe_order);
    RUN_TEST(test_flash_wipe_removes_markers_first);
    RUN_TEST(test_missing_partition_fails_flash_wipe);
    RUN_TEST(test_missing_key_store_does_not_stop_the_wipe);
    RUN_TEST(test_failed_key_store_erase_keeps_wipe_pending);
    RUN_TEST(test_incomplete_tropic_wipe_repeats_on_next_boot);
    RUN_TEST(test_failed_marker_store_keeps_wipe_pending);
    RUN_TEST(test_wipe_tropic_erases_every_record);
    RUN_TEST(test_failed_rmem_erase_keeps_wipe_incomplete);
    RUN_TEST(test_failed_ecc_erase_keeps_wipe_incomplete);
    RUN_TEST(test_no_session_keeps_wipe_incomplete);
    RUN_TEST(test_wipe_tropic_reports_progress);
    RUN_TEST(test_failed_key_generation_keeps_wipe_pending);
    RUN_TEST(test_self_destruct_wipes_before_restart);
    RUN_TEST(test_secrets_are_gone_before_the_quiesce);
    RUN_TEST(test_incomplete_self_destruct_repeats_at_boot);
    RUN_TEST(test_self_destruct_wipes_tropic_when_flash_wipe_fails);
    RUN_TEST(test_self_destruct_starts_session);
    RUN_TEST(test_attestation_key_from_wipe_is_ready);
    RUN_TEST(test_missing_attestation_key_is_unreadable);
    RUN_TEST(test_wrong_curve_attestation_key_is_unreadable);
    RUN_TEST(test_attestation_read_error_is_retried);
    return UNITY_END();
}
