/**
 * \file
 * \brief Host unit test for the secure session of Tropic01Element.
 *
 * Compiles components/cdc_hal/src/Tropic01Element.cpp on the host against a
 * model of the libtropic API. The model keeps the session state of the host
 * (in the libtropic handle, as libtropic does) and of the chip apart, so a
 * corrupted response, a chip that lost its session and failed session setups
 * can be played. The model also cuts the power after a chosen number of R-Mem
 * commands, optionally tearing the write it hits, to check that a record write
 * interrupted at any point leaves the old or the new record, and that a record
 * write the supply cannot carry leaves the chip untouched. A session start
 * reads the R-Config and never writes or erases it; the certificate store is
 * read only at the first session start of a boot. Sleep ends the session;
 * the next operation wakes the chip and retries a failed wake without a
 * lockdown, and init() wakes a chip left asleep across a reset. init() reads
 * the firmware versions; sleep is never requested with a RISC-V firmware older
 * than the minimum or unknown, nor after repeated failed requests. Also covers the
 * curve byte mapping of ISecureElement.h, and that every operation releases
 * the bus lock it took.
 */

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <deque>
#include <map>
#include <vector>

#include "esp_err.h"

// The test clears the lockdown latch between cases.
#define private public
#include "cdc_core/SystemLock.h"
#undef private

#include "../../../components/cdc_hal/src/Tropic01Element.cpp"
#include "../fakes/PowerManagerModel.h"

#include <unity.h>

using cdc::core::LockdownReason;
using cdc::core::SystemLock;
using cdc::hal::EccCurve;
using cdc::hal::SeResult;
using cdc::hal::Tropic01Element;

static constexpr uint16_t kSlot = 7;
static constexpr uint16_t kRmemSlotSize = 444;

// ---------------------------------------------------------------------------
// Chip model at the libtropic API
// ---------------------------------------------------------------------------

struct ChipModel {
    bool session = false;                     ///< chip side of the secure session
    std::deque<lt_ret_t> setupFailures;       ///< results of the next session setups
    unsigned setupAttempts = 0;
    unsigned certStoreReads = 0;              ///< certificate store reads
    bool corruptNextResponse = false;         ///< next L3 response fails decryption on the host
    unsigned delays = 0;
    std::map<uint16_t, std::vector<uint8_t>> rmem;
    std::map<int, uint32_t> rconfig;
    unsigned rconfigReads = 0;
    unsigned rconfigWrites = 0;               ///< writes and erases of the R-Config
    int rmemCommandsBeforeCut = -1;           ///< R-Mem commands that run before the power cut, -1 never
    bool tearWriteAtCut = false;              ///< a write hit by the cut stores its first half
    bool asleep = false;                      ///< chip in sleep mode
    bool sleepDisabled = false;               ///< the configuration refuses Sleep_Req
    bool initFailsAsleep = false;             ///< lt_init finds a sleeping chip not ready
    unsigned sleepRequests = 0;
    std::deque<lt_ret_t> sleepFailures;       ///< results of the next Sleep_Req
    unsigned wakeRequests = 0;                ///< L2 requests that reached a sleeping chip
    std::deque<lt_ret_t> wakeFailures;        ///< results of the next RISC-V version requests
    uint8_t riscvFw[4] = {0, 0, 2, 2};        ///< RISC-V FW 2.2.0 (index 3 major)
    uint8_t spectFw[4] = {0, 0, 0, 1};        ///< SPECT FW 1.0.0
};

static ChipModel s_chip;
static spi_device_t* const kSpiDevice = reinterpret_cast<spi_device_t*>(0x1);

/**
 * \brief Runs one L3 command the way libtropic and the chip handle it.
 *
 * Without a host session libtropic refuses. Without a chip session the chip
 * refuses and runs nothing. A corrupted response is detected after the chip ran
 * the command; libtropic then ends the host session.
 */
template <typename Body>
static lt_ret_t l3Command(lt_handle_t* h, Body&& body) {
    if (h->l3.session_status != LT_SECURE_SESSION_ON) return LT_HOST_NO_SESSION;
    if (!s_chip.session) return LT_L2_NO_SESSION;
    const lt_ret_t ret = body();
    if (s_chip.corruptNextResponse) {
        s_chip.corruptNextResponse = false;
        h->l3.session_status = LT_SECURE_SESSION_OFF;
        return LT_CRYPTO_ERR;
    }
    return ret;
}

const uint8_t lt_sh0priv_prod0[32] = {};
const uint8_t lt_sh0pub_prod0[32] = {};

lt_ret_t lt_init(lt_handle_t* h) {
    if (s_chip.asleep && s_chip.initFailsAsleep) return LT_L1_CHIP_BUSY;
    static_cast<lt_dev_esp32_t*>(h->l2.device)->spi = kSpiDevice;
    h->l3.session_status = LT_SECURE_SESSION_OFF;
    h->tr01_attrs.r_mem_udata_slot_size_max = kRmemSlotSize;
    return LT_OK;
}

lt_ret_t lt_get_info_cert_store(lt_handle_t*, struct lt_cert_store_t* store) {
    ++s_chip.certStoreReads;
    for (size_t i = 0; i < LT_NUM_CERTIFICATES; ++i) {
        if (!store->certs[i] || store->buf_len[i] < TR01_L2_GET_INFO_REQ_CERT_SIZE_SINGLE) return LT_PARAM_ERR;
        store->cert_len[i] = 1;
    }
    return LT_OK;
}

lt_ret_t lt_get_st_pub(const struct lt_cert_store_t*, uint8_t* stpub) {
    memset(stpub, 0x5A, TR01_STPUB_LEN);
    return LT_OK;
}

lt_ret_t lt_session_start(lt_handle_t* h, const uint8_t* stpub, const lt_pkey_index_t,
                          const uint8_t*, const uint8_t*) {
    static const uint8_t kStPub[TR01_STPUB_LEN] = {
        0x5A, 0x5A, 0x5A, 0x5A, 0x5A, 0x5A, 0x5A, 0x5A, 0x5A, 0x5A, 0x5A, 0x5A, 0x5A, 0x5A, 0x5A, 0x5A,
        0x5A, 0x5A, 0x5A, 0x5A, 0x5A, 0x5A, 0x5A, 0x5A, 0x5A, 0x5A, 0x5A, 0x5A, 0x5A, 0x5A, 0x5A, 0x5A};
    if (memcmp(stpub, kStPub, TR01_STPUB_LEN) != 0) return LT_PARAM_ERR;
    ++s_chip.setupAttempts;
    s_chip.asleep = false;
    h->l3.session_status = LT_SECURE_SESSION_OFF;
    if (!s_chip.setupFailures.empty()) {
        const lt_ret_t ret = s_chip.setupFailures.front();
        s_chip.setupFailures.pop_front();
        return ret;
    }
    s_chip.session = true;
    h->l3.session_status = LT_SECURE_SESSION_ON;
    return LT_OK;
}

lt_ret_t lt_session_abort(lt_handle_t* h) {
    h->l3.session_status = LT_SECURE_SESSION_OFF;
    s_chip.session = false;
    return LT_OK;
}

lt_ret_t lt_r_config_read(lt_handle_t* h, const enum lt_config_obj_addr_t addr, uint32_t* obj) {
    return l3Command(h, [&] {
        ++s_chip.rconfigReads;
        *obj = s_chip.rconfig[addr];
        return LT_OK;
    });
}

// Defined so that any firmware call links here and is counted.
lt_ret_t lt_r_config_write(lt_handle_t* h, const enum lt_config_obj_addr_t addr, const uint32_t obj) {
    return l3Command(h, [&] {
        ++s_chip.rconfigWrites;
        s_chip.rconfig[addr] = obj;
        return LT_OK;
    });
}

lt_ret_t lt_r_config_erase(lt_handle_t* h) {
    return l3Command(h, [&] {
        ++s_chip.rconfigWrites;
        s_chip.rconfig.clear();
        return LT_OK;
    });
}

/** \brief Counts one R-Mem command; true once the power is cut. */
static bool powerCut() {
    if (s_chip.rmemCommandsBeforeCut < 0) return false;
    if (s_chip.rmemCommandsBeforeCut == 0) return true;
    --s_chip.rmemCommandsBeforeCut;
    return false;
}

lt_ret_t lt_r_mem_data_read(lt_handle_t* h, const uint16_t slot, uint8_t* data,
                            const uint16_t maxSize, uint16_t* readSize) {
    return l3Command(h, [&] {
        if (powerCut()) return LT_L3_FAIL;
        auto it = s_chip.rmem.find(slot);
        if (it == s_chip.rmem.end()) return LT_L3_R_MEM_DATA_READ_SLOT_EMPTY;
        if (it->second.size() > maxSize) return LT_PARAM_ERR;
        memcpy(data, it->second.data(), it->second.size());
        *readSize = static_cast<uint16_t>(it->second.size());
        return LT_OK;
    });
}

lt_ret_t lt_r_mem_data_write(lt_handle_t* h, const uint16_t slot, const uint8_t* data,
                             const uint16_t size) {
    return l3Command(h, [&] {
        if (powerCut()) {
            if (s_chip.tearWriteAtCut && !s_chip.rmem.count(slot)) {
                s_chip.rmem[slot].assign(data, data + size / 2);
            }
            s_chip.tearWriteAtCut = false;
            return LT_L3_FAIL;
        }
        if (s_chip.rmem.count(slot)) return LT_L3_SLOT_NOT_EMPTY;
        s_chip.rmem[slot].assign(data, data + size);
        return LT_OK;
    });
}

lt_ret_t lt_r_mem_data_erase(lt_handle_t* h, const uint16_t slot) {
    return l3Command(h, [&] {
        if (powerCut()) return LT_L3_FAIL;
        s_chip.rmem.erase(slot);
        return LT_OK;
    });
}

lt_ret_t lt_sleep(lt_handle_t*, const uint8_t) {
    ++s_chip.sleepRequests;
    if (s_chip.sleepDisabled) return LT_L2_RESP_DISABLED;
    if (!s_chip.sleepFailures.empty()) {
        const lt_ret_t ret = s_chip.sleepFailures.front();
        s_chip.sleepFailures.pop_front();
        return ret;
    }
    s_chip.asleep = true;
    s_chip.session = false;
    return LT_OK;
}

/**
 * \brief An L2 request: wakes the chip and reports the RISC-V version unless a
 *        queued failure answers it.
 */
lt_ret_t lt_get_info_riscv_fw_ver(lt_handle_t*, uint8_t* ver) {
    if (s_chip.asleep) ++s_chip.wakeRequests;
    if (!s_chip.wakeFailures.empty()) {
        const lt_ret_t ret = s_chip.wakeFailures.front();
        s_chip.wakeFailures.pop_front();
        return ret;
    }
    s_chip.asleep = false;
    memcpy(ver, s_chip.riscvFw, sizeof(s_chip.riscvFw));
    return LT_OK;
}

lt_ret_t lt_get_info_spect_fw_ver(lt_handle_t*, uint8_t* ver) {
    memcpy(ver, s_chip.spectFw, sizeof(s_chip.spectFw));
    return LT_OK;
}

lt_ret_t lt_l1_init(lt_l2_state_t*) { return LT_OK; }
lt_ret_t lt_l1_deinit(lt_l2_state_t*) { return LT_OK; }

// Commands the cases below do not issue.
lt_ret_t lt_pairing_key_write(lt_handle_t*, const uint8_t*, const lt_pkey_index_t) { return LT_FAIL; }
lt_ret_t lt_pairing_key_invalidate(lt_handle_t*, const lt_pkey_index_t) { return LT_FAIL; }
lt_ret_t lt_ecc_key_generate(lt_handle_t*, const lt_ecc_slot_t, const lt_ecc_curve_type_t) { return LT_FAIL; }
lt_ret_t lt_ecc_key_store(lt_handle_t*, const lt_ecc_slot_t, const lt_ecc_curve_type_t,
                          const uint8_t*) { return LT_FAIL; }
lt_ret_t lt_ecc_key_read(lt_handle_t*, const lt_ecc_slot_t, uint8_t*, const uint8_t,
                         lt_ecc_curve_type_t*, lt_ecc_key_origin_t*) { return LT_FAIL; }
lt_ret_t lt_ecc_key_erase(lt_handle_t*, const lt_ecc_slot_t) { return LT_FAIL; }
lt_ret_t lt_ecc_ecdsa_sign(lt_handle_t*, const lt_ecc_slot_t, const uint8_t*, const uint32_t,
                           uint8_t*) { return LT_FAIL; }
static unsigned s_eddsaCalls = 0;
static uint16_t s_eddsaLen = 0;
lt_ret_t lt_ecc_eddsa_sign(lt_handle_t*, const lt_ecc_slot_t, const uint8_t*, const uint16_t len,
                           uint8_t*) {
    ++s_eddsaCalls;
    s_eddsaLen = len;
    return LT_OK;
}
lt_ret_t lt_random_value_get(lt_handle_t*, uint8_t*, const uint8_t) { return LT_FAIL; }
lt_ret_t lt_get_info_chip_id(lt_handle_t*, struct lt_chip_id_t*) { return LT_FAIL; }

const char* lt_ret_verbose(lt_ret_t) { return "lt_ret"; }
lt_ret_t lt_port_spi_csn_low(lt_l2_state_t*) { return LT_OK; }
lt_ret_t lt_port_spi_csn_high(lt_l2_state_t*) { return LT_OK; }
lt_ret_t lt_port_spi_transfer(lt_l2_state_t*, uint8_t, uint16_t, uint32_t) { return LT_OK; }

// ---------------------------------------------------------------------------
// Platform
// ---------------------------------------------------------------------------

extern "C" void log_write(log_level_t, const char*, const char*, ...) {}
psa_status_t psa_crypto_init(void) { return PSA_SUCCESS; }
psa_status_t psa_hash_compute(psa_algorithm_t, const uint8_t*, size_t, uint8_t*, size_t, size_t*) {
    return PSA_ERROR_BAD_STATE;
}
void mbedtls_platform_zeroize(void* buf, size_t len) { memset(buf, 0, len); }
uint32_t esp_rom_crc32_le(uint32_t crc, uint8_t const* buf, uint32_t len) {
    constexpr uint32_t kPolyReflected = 0xEDB88320u;
    crc = ~crc;
    for (uint32_t i = 0; i < len; ++i) {
        crc ^= buf[i];
        for (int bit = 0; bit < 8; ++bit) {
            crc = (crc >> 1) ^ (kPolyReflected & (0u - (crc & 1u)));
        }
    }
    return ~crc;
}
int64_t esp_timer_get_time(void) { return 0; }
void esp_fill_random(void* buf, size_t len) { memset(buf, 0, len); }
esp_err_t spi_device_acquire_bus(spi_device_handle_t, TickType_t) { return ESP_OK; }
void spi_device_release_bus(spi_device_handle_t) {}
void vTaskDelay(TickType_t) { ++s_chip.delays; }
/** \brief Takes minus gives of the bus lock; 0 between operations. */
static int s_busLockDepth = 0;
SemaphoreHandle_t xSemaphoreCreateRecursiveMutex() {
    static int s_lock;
    return reinterpret_cast<SemaphoreHandle_t>(&s_lock);
}
int xSemaphoreTakeRecursive(SemaphoreHandle_t, TickType_t) { ++s_busLockDepth; return 1; }
int xSemaphoreGiveRecursive(SemaphoreHandle_t) { --s_busLockDepth; return 1; }

static PowerManagerModel s_power;

namespace cdc::hal {
IPowerManager* getPowerManagerInstance() { return &s_power; }
}

namespace cdc::core {
SystemLock& SystemLock::instance() {
    static SystemLock lock;
    return lock;
}

void SystemLock::triggerLockdown(LockdownReason reason, const char* detail) {
    bool expected = false;
    if (locked_.compare_exchange_strong(expected, true)) {
        reason_.store(reason);
        detail_.store(detail);
    }
}
}  // namespace cdc::core

// ---------------------------------------------------------------------------
// Cases
// ---------------------------------------------------------------------------

void setUp(void) {
    s_busLockDepth = 0;
    s_chip = ChipModel{};
    s_power = PowerManagerModel{};
    SystemLock& lock = SystemLock::instance();
    lock.locked_.store(false);
    lock.reason_.store(LockdownReason::NONE);
    lock.detail_.store(nullptr);
}

void tearDown(void) {
    // Every operation releases the bus lock it took, on every path.
    TEST_ASSERT_EQUAL_INT(0, s_busLockDepth);
}

/** \brief A started element with a secure session. */
static void boot(Tropic01Element& se) {
    TEST_ASSERT_TRUE(se.init());
    TEST_ASSERT_TRUE(se.start());
    TEST_ASSERT_TRUE(se.sessionStart());
}

/** \brief A started element with one session set up and a record in kSlot. */
static void bringUp(Tropic01Element& se, const std::vector<uint8_t>& record) {
    boot(se);
    TEST_ASSERT_EQUAL(SeResult::OK, se.rmemWrite(kSlot, record.data(),
                                                 static_cast<uint16_t>(record.size())));
    TEST_ASSERT_EQUAL_UINT(1, s_chip.setupAttempts);
}

static void test_corrupted_response_sets_up_a_new_session(void) {
    Tropic01Element se;
    const std::vector<uint8_t> record = {1, 2, 3, 4};
    bringUp(se, record);

    s_chip.corruptNextResponse = true;
    uint8_t buf[kRmemSlotSize] = {};
    uint16_t len = 0;
    TEST_ASSERT_EQUAL(SeResult::ERROR, se.rmemRead(kSlot, buf, sizeof(buf), &len));
    TEST_ASSERT_FALSE(se.isSessionActive());

    TEST_ASSERT_EQUAL(SeResult::OK, se.rmemRead(kSlot, buf, sizeof(buf), &len));
    TEST_ASSERT_EQUAL_UINT16(record.size(), len);
    TEST_ASSERT_EQUAL_MEMORY(record.data(), buf, record.size());
    TEST_ASSERT_EQUAL_UINT(2, s_chip.setupAttempts);
    TEST_ASSERT_FALSE(SystemLock::instance().isLocked());
}

static void test_session_start_reads_r_config_and_never_writes_it(void) {
    // Both checked bits differ from their provisioned state.
    s_chip.rconfig[TR01_CFG_SLEEP_MODE_ADDR] = 0;
    s_chip.rconfig[TR01_CFG_START_UP_ADDR] = BOOTLOADER_CO_CFG_START_UP_MAINTENANCE_ENA_MASK;
    Tropic01Element se;
    boot(se);

    TEST_ASSERT_EQUAL_UINT(2, s_chip.rconfigReads);
    TEST_ASSERT_EQUAL_UINT(0, s_chip.rconfigWrites);
    TEST_ASSERT_EQUAL_UINT32(0, s_chip.rconfig[TR01_CFG_SLEEP_MODE_ADDR]);
    TEST_ASSERT_EQUAL_UINT32(BOOTLOADER_CO_CFG_START_UP_MAINTENANCE_ENA_MASK,
                             s_chip.rconfig[TR01_CFG_START_UP_ADDR]);
    TEST_ASSERT_TRUE(se.isSessionActive());
    TEST_ASSERT_FALSE(SystemLock::instance().isLocked());

    // A second session start reads again and still writes nothing.
    se.sessionEnd();
    TEST_ASSERT_TRUE(se.sessionStart());
    TEST_ASSERT_EQUAL_UINT(4, s_chip.rconfigReads);
    TEST_ASSERT_EQUAL_UINT(0, s_chip.rconfigWrites);
}

static void test_certificate_store_read_once_per_boot(void) {
    Tropic01Element se;
    boot(se);
    TEST_ASSERT_EQUAL_UINT(1, s_chip.certStoreReads);

    se.sleep();
    TEST_ASSERT_FALSE(se.isSessionActive());
    uint8_t buf[kRmemSlotSize] = {};
    uint16_t len = 0;
    TEST_ASSERT_EQUAL(SeResult::SLOT_EMPTY, se.rmemRead(kSlot, buf, sizeof(buf), &len));
    se.sessionEnd();
    TEST_ASSERT_TRUE(se.sessionStart());
    TEST_ASSERT_EQUAL_UINT(3, s_chip.setupAttempts);
    TEST_ASSERT_EQUAL_UINT(1, s_chip.certStoreReads);
    TEST_ASSERT_FALSE(SystemLock::instance().isLocked());
}

static void test_command_refused_by_chip_runs_again_on_new_session(void) {
    Tropic01Element se;
    const std::vector<uint8_t> record = {9, 8, 7};
    bringUp(se, record);

    s_chip.session = false;
    uint8_t buf[kRmemSlotSize] = {};
    uint16_t len = 0;
    TEST_ASSERT_EQUAL(SeResult::OK, se.rmemRead(kSlot, buf, sizeof(buf), &len));
    TEST_ASSERT_EQUAL_MEMORY(record.data(), buf, record.size());
    TEST_ASSERT_EQUAL_UINT(2, s_chip.setupAttempts);
    TEST_ASSERT_TRUE(se.isSessionActive());
}

static void test_one_failed_setup_is_retried_after_a_pause(void) {
    Tropic01Element se;
    TEST_ASSERT_TRUE(se.init());
    TEST_ASSERT_TRUE(se.start());
    s_chip.setupFailures = {LT_L2_CRC_ERR};

    TEST_ASSERT_TRUE(se.sessionStart());
    TEST_ASSERT_EQUAL_UINT(2, s_chip.setupAttempts);
    TEST_ASSERT_EQUAL_UINT(1, s_chip.delays);
    TEST_ASSERT_FALSE(SystemLock::instance().isLocked());
}

/** \brief Every setup attempt fails with \p failure; expects a lockdown for \p reason. */
static void expectLockdownAfterAllAttempts(lt_ret_t failure, LockdownReason reason) {
    Tropic01Element se;
    TEST_ASSERT_TRUE(se.init());
    TEST_ASSERT_TRUE(se.start());
    s_chip.setupFailures.assign(SESSION_START_ATTEMPTS, failure);

    TEST_ASSERT_FALSE(se.sessionStart());
    TEST_ASSERT_EQUAL_UINT(SESSION_START_ATTEMPTS, s_chip.setupAttempts);
    TEST_ASSERT_EQUAL_UINT(SESSION_START_ATTEMPTS - 1, s_chip.delays);
    TEST_ASSERT_TRUE(SystemLock::instance().isLocked());
    TEST_ASSERT_EQUAL(reason, SystemLock::instance().getReason());
}

static void test_failed_setups_lock_down_after_all_attempts(void) {
    expectLockdownAfterAllAttempts(LT_L2_CRC_ERR, LockdownReason::TR01_INIT_FAILED);
}

static void test_busy_chip_locks_down_as_unreachable(void) {
    expectLockdownAfterAllAttempts(LT_L1_CHIP_BUSY, LockdownReason::TR01_UNREACHABLE);
}

static void test_alarm_locks_down_without_retry(void) {
    Tropic01Element se;
    TEST_ASSERT_TRUE(se.init());
    TEST_ASSERT_TRUE(se.start());
    s_chip.setupFailures = {LT_L1_CHIP_ALARM_MODE};

    TEST_ASSERT_FALSE(se.sessionStart());
    TEST_ASSERT_EQUAL_UINT(1, s_chip.setupAttempts);
    TEST_ASSERT_EQUAL(LockdownReason::TR01_ALARM_MODE, SystemLock::instance().getReason());
}

static constexpr uint16_t kJournal = cdc::tropic_map::RMEM_SLOT_JOURNAL;
static constexpr uint8_t kModuleId = MODULE_ID_MOD_PASSWORD;
/** \brief R-Mem commands until a replacing record is complete in the journal: target read, journal write. */
static constexpr int kReplaceJournaledCommands = 2;
/** \brief R-Mem commands until a replacing record is in its slot: the above, then erase and write. */
static constexpr int kReplaceInPlaceCommands = 4;
/** \brief R-Mem commands of a record write into an empty slot: target read, write. */
static constexpr int kNewInPlaceCommands = 2;

/** \brief Writes \p payload as a headered record into kSlot. */
static SeResult writeRecord(Tropic01Element& se, const std::vector<uint8_t>& payload) {
    return se.rmemWriteWithHeader(kSlot, kModuleId, "entry", 0, payload.data(),
                                  static_cast<uint16_t>(payload.size()));
}

/** \brief Reads the record in kSlot as a freshly booted element does. */
static SeResult readAfterReboot(std::vector<uint8_t>* payload) {
    s_chip.session = false;
    s_chip.rmemCommandsBeforeCut = -1;
    s_chip.tearWriteAtCut = false;
    Tropic01Element se;
    boot(se);
    uint8_t buf[kRmemSlotSize] = {};
    uint16_t len = 0;
    const SeResult result = se.rmemReadWithHeader(kSlot, nullptr, buf, sizeof(buf), &len);
    payload->assign(buf, buf + len);
    return result;
}

static void test_interrupted_record_write_keeps_old_or_new_record(void) {
    const std::vector<uint8_t> oldPayload(300, 0xA5);
    const std::vector<uint8_t> newPayload(310, 0x5A);
    // A cut at kReplaceInPlaceCommands hits the journal erase; one more lets the write finish.
    for (int cut = 0; cut <= kReplaceInPlaceCommands + 1; ++cut) {
        for (bool tear : {false, true}) {
            setUp();
            Tropic01Element se;
            boot(se);
            TEST_ASSERT_EQUAL(SeResult::OK, writeRecord(se, oldPayload));

            s_chip.rmemCommandsBeforeCut = cut;
            s_chip.tearWriteAtCut = tear;
            TEST_ASSERT_EQUAL(cut >= kReplaceInPlaceCommands ? SeResult::OK : SeResult::ERROR,
                              writeRecord(se, newPayload));

            std::vector<uint8_t> payload;
            TEST_ASSERT_EQUAL(SeResult::OK, readAfterReboot(&payload));
            TEST_ASSERT_TRUE(payload == (cut < kReplaceJournaledCommands ? oldPayload : newPayload));
            TEST_ASSERT_EQUAL_UINT(0, s_chip.rmem.count(kJournal));
        }
    }
}

static void test_interrupted_write_into_empty_slot_skips_the_journal(void) {
    const std::vector<uint8_t> newPayload(310, 0x5A);
    for (int cut = 0; cut <= kNewInPlaceCommands; ++cut) {
        for (bool tear : {false, true}) {
            setUp();
            Tropic01Element se;
            boot(se);
            TEST_ASSERT_EQUAL(SeResult::OK, se.rmemErase(kSlot));

            s_chip.rmemCommandsBeforeCut = cut;
            s_chip.tearWriteAtCut = tear;
            const bool done = cut == kNewInPlaceCommands;
            TEST_ASSERT_EQUAL(done ? SeResult::OK : SeResult::ERROR, writeRecord(se, newPayload));
            TEST_ASSERT_EQUAL_UINT(0, s_chip.rmem.count(kJournal));

            const bool torn = tear && cut == kNewInPlaceCommands - 1;
            std::vector<uint8_t> payload;
            const SeResult read = readAfterReboot(&payload);
            if (done) {
                TEST_ASSERT_EQUAL(SeResult::OK, read);
                TEST_ASSERT_TRUE(payload == newPayload);
            } else {
                TEST_ASSERT_EQUAL(torn ? SeResult::ERROR : SeResult::SLOT_EMPTY, read);
            }
        }
    }
}

static void test_record_write_on_low_supply_leaves_chip_untouched(void) {
    const std::vector<uint8_t> oldPayload(300, 0xA5);
    Tropic01Element se;
    boot(se);
    TEST_ASSERT_EQUAL(SeResult::OK, writeRecord(se, oldPayload));
    const std::map<uint16_t, std::vector<uint8_t>> before = s_chip.rmem;

    s_power.writeSafe = false;
    TEST_ASSERT_EQUAL(SeResult::ERROR, writeRecord(se, std::vector<uint8_t>(310, 0x5A)));
    TEST_ASSERT_EQUAL(SeResult::ERROR, se.rmemWriteWithHeader(kSlot + 1, kModuleId, "new", 0,
                                                              oldPayload.data(), 16));
    TEST_ASSERT_TRUE(before == s_chip.rmem);

    std::vector<uint8_t> payload;
    TEST_ASSERT_EQUAL(SeResult::OK, readAfterReboot(&payload));
    TEST_ASSERT_TRUE(payload == oldPayload);
}

static void test_record_read_checks_crc_and_slot(void) {
    Tropic01Element se;
    boot(se);
    TEST_ASSERT_EQUAL(SeResult::OK, writeRecord(se, std::vector<uint8_t>(16, 0x11)));
    uint8_t buf[kRmemSlotSize] = {};
    uint16_t len = 0;

    s_chip.rmem[kSlot + 1] = s_chip.rmem[kSlot];
    TEST_ASSERT_EQUAL(SeResult::ERROR, se.rmemReadWithHeader(kSlot + 1, nullptr, buf, sizeof(buf), &len));

    s_chip.rmem[kSlot].back() ^= 0x01;
    TEST_ASSERT_EQUAL(SeResult::ERROR, se.rmemReadWithHeader(kSlot, nullptr, buf, sizeof(buf), &len));
}

static void test_curve_from_byte_rejects_unknown_bytes(void) {
    for (unsigned b = 0; b <= UINT8_MAX; ++b) {
        EccCurve curve = EccCurve::P256;
        const bool known = cdc::hal::curveFromByte(static_cast<uint8_t>(b), &curve);
        if (b == cdc::hal::CURVE_BYTE_ED25519) {
            TEST_ASSERT_TRUE(known);
            TEST_ASSERT_EQUAL(EccCurve::ED25519, curve);
        } else if (b == cdc::hal::CURVE_BYTE_P256) {
            TEST_ASSERT_TRUE(known);
            TEST_ASSERT_EQUAL(EccCurve::P256, curve);
        } else {
            TEST_ASSERT_FALSE(known);
        }
    }
    for (EccCurve c : {EccCurve::P256, EccCurve::ED25519}) {
        EccCurve back = EccCurve::P256;
        TEST_ASSERT_TRUE(cdc::hal::curveFromByte(cdc::hal::curveByte(c), &back));
        TEST_ASSERT_EQUAL(c, back);
    }
}

/** \brief Messages the chip cannot sign whole never reach it as a cut 16-bit length. */
static void test_eddsa_sign_refuses_messages_over_the_chip_limit(void) {
    Tropic01Element se;
    boot(se);
    const std::vector<uint8_t> msg(65536 + 100, 0x42);
    uint8_t sig[64] = {};
    s_eddsaCalls = 0;
    TEST_ASSERT_EQUAL(SeResult::INVALID_PARAM, se.eddsaSign(0, msg.data(), msg.size(), sig));
    TEST_ASSERT_EQUAL(SeResult::INVALID_PARAM, se.eddsaSign(0, msg.data(), 4097, sig));
    TEST_ASSERT_EQUAL_UINT(0, s_eddsaCalls);
    TEST_ASSERT_EQUAL(SeResult::OK, se.eddsaSign(0, msg.data(), 4096, sig));
    TEST_ASSERT_EQUAL_UINT(1, s_eddsaCalls);
    TEST_ASSERT_EQUAL_UINT16(4096, s_eddsaLen);
}

/** \brief A started element with a session and a record in kSlot, then put to sleep. */
static void bringUpAsleep(Tropic01Element& se, const std::vector<uint8_t>& record) {
    bringUp(se, record);
    se.sleep();
    TEST_ASSERT_TRUE(s_chip.asleep);
    TEST_ASSERT_FALSE(se.isSessionActive());
    TEST_ASSERT_EQUAL_UINT(1, s_chip.sleepRequests);
}

/** \brief Reads kSlot and expects \p expected with the record contents on OK. */
static void expectRead(Tropic01Element& se, SeResult expected, const std::vector<uint8_t>& record) {
    uint8_t buf[kRmemSlotSize] = {};
    uint16_t len = 0;
    TEST_ASSERT_EQUAL(expected, se.rmemRead(kSlot, buf, sizeof(buf), &len));
    if (expected == SeResult::OK) {
        TEST_ASSERT_EQUAL_UINT16(record.size(), len);
        TEST_ASSERT_EQUAL_MEMORY(record.data(), buf, record.size());
    }
}

static void test_next_operation_after_sleep_wakes_and_sets_session_up(void) {
    Tropic01Element se;
    const std::vector<uint8_t> record = {5, 6, 7};
    bringUpAsleep(se, record);

    se.sleep();
    TEST_ASSERT_EQUAL_UINT(1, s_chip.sleepRequests);

    expectRead(se, SeResult::OK, record);
    TEST_ASSERT_FALSE(s_chip.asleep);
    TEST_ASSERT_EQUAL_UINT(1, s_chip.wakeRequests);
    TEST_ASSERT_EQUAL_UINT(2, s_chip.setupAttempts);
    TEST_ASSERT_TRUE(se.isSessionActive());
    TEST_ASSERT_FALSE(SystemLock::instance().isLocked());
}

static void test_one_failed_wake_is_retried_after_a_pause(void) {
    Tropic01Element se;
    const std::vector<uint8_t> record = {1};
    bringUpAsleep(se, record);
    s_chip.wakeFailures = {LT_L1_CHIP_BUSY};

    expectRead(se, SeResult::OK, record);
    TEST_ASSERT_EQUAL_UINT(2, s_chip.wakeRequests);
    TEST_ASSERT_EQUAL_UINT(1, s_chip.delays);
    TEST_ASSERT_FALSE(SystemLock::instance().isLocked());
}

static void test_failed_wake_fails_only_the_operation(void) {
    Tropic01Element se;
    const std::vector<uint8_t> record = {2, 3};
    bringUpAsleep(se, record);
    s_chip.wakeFailures.assign(SESSION_START_ATTEMPTS, LT_L1_CHIP_BUSY);

    expectRead(se, SeResult::ERROR, record);
    TEST_ASSERT_EQUAL_UINT(SESSION_START_ATTEMPTS, s_chip.wakeRequests);
    TEST_ASSERT_EQUAL_UINT(SESSION_START_ATTEMPTS - 1, s_chip.delays);
    TEST_ASSERT_EQUAL_UINT(1, s_chip.setupAttempts);
    TEST_ASSERT_FALSE(SystemLock::instance().isLocked());

    expectRead(se, SeResult::OK, record);
    TEST_ASSERT_EQUAL_UINT(SESSION_START_ATTEMPTS + 1, s_chip.wakeRequests);
}

static void test_alarm_on_wake_locks_down(void) {
    Tropic01Element se;
    bringUpAsleep(se, {4});
    s_chip.wakeFailures = {LT_L1_CHIP_ALARM_MODE};

    expectRead(se, SeResult::ERROR, {});
    TEST_ASSERT_EQUAL_UINT(1, s_chip.wakeRequests);
    TEST_ASSERT_EQUAL(LockdownReason::TR01_ALARM_MODE, SystemLock::instance().getReason());
}

static void test_sleep_disabled_by_the_chip_is_not_requested_again(void) {
    Tropic01Element se;
    const std::vector<uint8_t> record = {8};
    bringUp(se, record);
    s_chip.sleepDisabled = true;

    se.sleep();
    se.sleep();
    TEST_ASSERT_EQUAL_UINT(1, s_chip.sleepRequests);
    expectRead(se, SeResult::OK, record);
    TEST_ASSERT_EQUAL_UINT(0, s_chip.wakeRequests);
    TEST_ASSERT_FALSE(SystemLock::instance().isLocked());
}

static void test_sleep_skipped_in_a_secure_element_lockdown(void) {
    Tropic01Element se;
    boot(se);
    SystemLock::instance().triggerLockdown(LockdownReason::TR01_UNREACHABLE);
    se.sleep();
    TEST_ASSERT_EQUAL_UINT(0, s_chip.sleepRequests);

    setUp();
    Tropic01Element other;
    boot(other);
    SystemLock::instance().triggerLockdown(LockdownReason::NVS_UNREADABLE);
    other.sleep();
    TEST_ASSERT_EQUAL_UINT(1, s_chip.sleepRequests);
}

static void test_init_wakes_a_chip_left_asleep(void) {
    s_chip.asleep = true;
    s_chip.initFailsAsleep = true;
    Tropic01Element se;
    TEST_ASSERT_TRUE(se.init());
    TEST_ASSERT_EQUAL_UINT(1, s_chip.wakeRequests);
    TEST_ASSERT_FALSE(SystemLock::instance().isLocked());
    TEST_ASSERT_TRUE(se.start());
    TEST_ASSERT_TRUE(se.sessionStart());
}

static void test_fw_version_read_at_init_and_compared_to_minimum(void) {
    struct Case {
        uint8_t major, minor, patch;
        bool updateRecommended;
    };
    static_assert(FEATURE_TR01_RISCV_FW_MIN_MAJOR == 2 && FEATURE_TR01_RISCV_FW_MIN_MINOR == 2 &&
                      FEATURE_TR01_RISCV_FW_MIN_PATCH == 0,
                  "cases below assume a minimum of 2.2.0");
    const Case cases[] = {
        {1, 9, 9, true}, {2, 0, 0, true}, {2, 1, 9, true}, {2, 2, 0, false},
        {2, 2, 1, false}, {2, 3, 0, false}, {3, 0, 0, false},
    };
    for (const Case& c : cases) {
        setUp();
        s_chip.riscvFw[3] = c.major;
        s_chip.riscvFw[2] = c.minor;
        s_chip.riscvFw[1] = c.patch;
        s_chip.riscvFw[0] = 7;
        Tropic01Element se;
        TEST_ASSERT_TRUE(se.init());
        TEST_ASSERT_EQUAL(c.updateRecommended, se.fwUpdateRecommended());
        uint8_t riscv[4] = {};
        uint8_t spect[4] = {};
        TEST_ASSERT_TRUE(se.getFwVersion(riscv, spect));
        TEST_ASSERT_EQUAL_MEMORY(s_chip.riscvFw, riscv, sizeof(riscv));
        TEST_ASSERT_EQUAL_MEMORY(s_chip.spectFw, spect, sizeof(spect));
    }
}

static void test_old_fw_never_sleeps(void) {
    s_chip.riscvFw[2] = 1;  // 2.1.0
    Tropic01Element se;
    const std::vector<uint8_t> record = {9};
    bringUp(se, record);

    se.sleep();
    TEST_ASSERT_EQUAL_UINT(0, s_chip.sleepRequests);
    TEST_ASSERT_TRUE(se.isSessionActive());
    expectRead(se, SeResult::OK, record);
    TEST_ASSERT_EQUAL_UINT(0, s_chip.wakeRequests);
    TEST_ASSERT_EQUAL_UINT(1, s_chip.setupAttempts);
}

static void test_unknown_fw_never_sleeps(void) {
    s_chip.wakeFailures = {LT_L1_CHIP_BUSY};
    Tropic01Element se;
    boot(se);
    uint8_t riscv[4] = {};
    uint8_t spect[4] = {};
    TEST_ASSERT_FALSE(se.getFwVersion(riscv, spect));
    TEST_ASSERT_FALSE(se.fwUpdateRecommended());
    TEST_ASSERT_FALSE(SystemLock::instance().isLocked());

    se.sleep();
    TEST_ASSERT_EQUAL_UINT(0, s_chip.sleepRequests);
}

static void test_repeated_sleep_failures_stop_requests(void) {
    Tropic01Element se;
    const std::vector<uint8_t> record = {6};
    bringUp(se, record);
    s_chip.sleepFailures.assign(SLEEP_FAILURES_PER_BOOT, LT_L1_CHIP_BUSY);

    for (int i = 0; i < SLEEP_FAILURES_PER_BOOT + 2; ++i) se.sleep();
    TEST_ASSERT_EQUAL_UINT(SLEEP_FAILURES_PER_BOOT, s_chip.sleepRequests);
    expectRead(se, SeResult::OK, record);
    TEST_ASSERT_FALSE(SystemLock::instance().isLocked());
}

static void test_successful_sleep_resets_the_failure_count(void) {
    Tropic01Element se;
    const std::vector<uint8_t> record = {3};
    bringUp(se, record);
    s_chip.sleepFailures.assign(SLEEP_FAILURES_PER_BOOT - 1, LT_L1_CHIP_BUSY);
    for (int i = 0; i < SLEEP_FAILURES_PER_BOOT; ++i) se.sleep();
    TEST_ASSERT_TRUE(s_chip.asleep);
    expectRead(se, SeResult::OK, record);

    s_chip.sleepFailures.assign(SLEEP_FAILURES_PER_BOOT - 1, LT_L1_CHIP_BUSY);
    for (int i = 0; i < SLEEP_FAILURES_PER_BOOT; ++i) se.sleep();
    TEST_ASSERT_TRUE(s_chip.asleep);
    TEST_ASSERT_EQUAL_UINT(2 * SLEEP_FAILURES_PER_BOOT, s_chip.sleepRequests);
}

int main(int, char**) {
    UNITY_BEGIN();
    RUN_TEST(test_corrupted_response_sets_up_a_new_session);
    RUN_TEST(test_session_start_reads_r_config_and_never_writes_it);
    RUN_TEST(test_certificate_store_read_once_per_boot);
    RUN_TEST(test_command_refused_by_chip_runs_again_on_new_session);
    RUN_TEST(test_one_failed_setup_is_retried_after_a_pause);
    RUN_TEST(test_failed_setups_lock_down_after_all_attempts);
    RUN_TEST(test_busy_chip_locks_down_as_unreachable);
    RUN_TEST(test_alarm_locks_down_without_retry);
    RUN_TEST(test_interrupted_record_write_keeps_old_or_new_record);
    RUN_TEST(test_interrupted_write_into_empty_slot_skips_the_journal);
    RUN_TEST(test_record_write_on_low_supply_leaves_chip_untouched);
    RUN_TEST(test_record_read_checks_crc_and_slot);
    RUN_TEST(test_curve_from_byte_rejects_unknown_bytes);
    RUN_TEST(test_eddsa_sign_refuses_messages_over_the_chip_limit);
    RUN_TEST(test_next_operation_after_sleep_wakes_and_sets_session_up);
    RUN_TEST(test_one_failed_wake_is_retried_after_a_pause);
    RUN_TEST(test_failed_wake_fails_only_the_operation);
    RUN_TEST(test_alarm_on_wake_locks_down);
    RUN_TEST(test_sleep_disabled_by_the_chip_is_not_requested_again);
    RUN_TEST(test_sleep_skipped_in_a_secure_element_lockdown);
    RUN_TEST(test_init_wakes_a_chip_left_asleep);
    RUN_TEST(test_fw_version_read_at_init_and_compared_to_minimum);
    RUN_TEST(test_old_fw_never_sleeps);
    RUN_TEST(test_unknown_fw_never_sleeps);
    RUN_TEST(test_repeated_sleep_failures_stop_requests);
    RUN_TEST(test_successful_sleep_resets_the_failure_count);
    return UNITY_END();
}
