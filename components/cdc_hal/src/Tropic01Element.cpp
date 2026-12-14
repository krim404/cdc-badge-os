/**
 * \file
 * \brief TROPIC01 secure-element HAL implementation with session-managed libtropic access.
 *
 * Synchronization model:
 *   - Every public method holds the bus (\ref Tropic01Element::acquireBus) for
 *     the entire duration of its libtropic interaction and releases it on exit:
 *     the recursive mutex `busLock_` orders the tasks that use the secure
 *     element, and `spi_device_acquire_bus` keeps every other device of the
 *     shared SPI bus (the e-paper display) off the bus meanwhile. The libtropic
 *     port layer does NOT acquire the bus per frame, so a multi-frame libtropic
 *     operation is atomic with respect to other SPI users and other tasks.
 *   - Internal `_unlocked` variants assume the caller already holds the bus
 *     and never re-acquire.
 *
 * Session model:
 *   - libtropic's `handle_.l3.session_status` is the only session state. Every
 *     operation sets the session up when libtropic reports none. A command the
 *     chip refuses for lack of a matching session is repeated once on a new
 *     session.
 *   - Session setup is tried SESSION_START_ATTEMPTS times with a pause. When
 *     every attempt fails, or the chip reports `LT_L1_CHIP_ALARM_MODE`, the
 *     global SystemLock is latched and the system enters deep-sleep lockdown
 *     from the main loop.
 *
 * Sleep model:
 *   - init() reads the RISC-V and SPECT firmware versions once. sleep() does
 *     nothing when the RISC-V version is unknown or older than
 *     FEATURE_TR01_RISCV_FW_MIN_*, and after SLEEP_FAILURES_PER_BOOT failed
 *     requests in a row; the chip then stays awake.
 *   - sleep() ends the session and sends the L2 Sleep_Req. The next operation
 *     wakes the chip with an L2 request before it sets a session up; the wake
 *     is tried SESSION_START_ATTEMPTS times with a pause. A failed wake fails
 *     only that operation and latches no lockdown; only an alarm does.
 *   - A chip left asleep across a reset is woken by init() when lt_init()
 *     finds it not ready.
 */

#include "cdc_hal/IPowerManager.h"
#include "cdc_hal/ISecureElement.h"
#include "cdc_hal/libtropic_port_esp32.h"
#include "cdc_hal/hw_config.h"
#include "cdc_hal/pairing_key_config.h"
#include "cdc_core/SystemLock.h"
#include "cdc_core/feature_flags.h"
#include "cdc_log.h"
#include "esp_random.h"
#include "esp_rom_crc.h"
#include "esp_timer.h"
#include "tropic_slot_map.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/semphr.h"
#include "driver/spi_master.h"
#include "psa/crypto.h"
#include "mbedtls/platform_util.h"
#include <atomic>
#include <cstring>
#include <memory>
#include <new>

/** \brief libtropic headers (already guarded for C/C++ linkage). */
#include "libtropic.h"
#include "libtropic_common.h"
#include "libtropic_l2.h"
#include "libtropic_l3.h"
#include "libtropic_port.h"
#include "lt_port_wrap.h"
#include "lt_l2_api_structs.h"
#include "lt_l3_api_structs.h"
#include "libtropic_mbedtls_v4.h"

static const char* TAG = "TR01";
static constexpr uint8_t RMEM_HEADER_MAGIC = 0xCD;
/** \brief Session setup attempts before the system locks down. */
static constexpr int SESSION_START_ATTEMPTS = 3;
/** \brief Pause between two session setup attempts, in milliseconds. */
static constexpr uint32_t SESSION_RETRY_DELAY_MS = 200;
/** \brief Runs of one command: the first and one repeat on a new session. */
static constexpr int COMMAND_ATTEMPTS = 2;
/** \brief Failed Sleep_Req in a row after which sleep is not requested again this boot. */
static constexpr int SLEEP_FAILURES_PER_BOOT = 3;

/**
 * \brief Whether a RISC-V firmware version (index 3 major, 2 minor, 1 patch,
 *        0 build) is older than FEATURE_TR01_RISCV_FW_MIN_*.
 */
static constexpr bool riscvFwBelowMin(const uint8_t ver[4]) {
    constexpr auto packed = [](uint32_t major, uint32_t minor, uint32_t patch) {
        return (major << 16) | (minor << 8) | patch;
    };
    return packed(ver[3], ver[2], ver[1]) < packed(FEATURE_TR01_RISCV_FW_MIN_MAJOR,
                                                   FEATURE_TR01_RISCV_FW_MIN_MINOR,
                                                   FEATURE_TR01_RISCV_FW_MIN_PATCH);
}

// PAIRING_KEY_PRIV / PAIRING_KEY_PUB / PAIRING_KEY_SLOT come from
// cdc_hal/pairing_key_config.h (build-time selectable, default production key).

namespace cdc::hal {

/**
 * \brief Secure-element implementation backed by libtropic.
 */
class Tropic01Element : public ISecureElement {
public:
    Tropic01Element() = default;

    // IService implementation
    bool init() override;
    bool start() override;
    void stop() override;
    core::ServiceState getState() const override { return state_; }
    const char* getName() const override { return "secure_element"; }

    // Session Management
    bool sessionStart() override;
    void sessionEnd() override;
    bool isSessionActive() const override {
        // Other tasks read without the bus; libtropic writes under the bus.
        return __atomic_load_n(&handle_.l3.session_status, __ATOMIC_ACQUIRE) ==
               LT_SECURE_SESSION_ON;
    }
    void sleep() override;

    // Pairing-Key (SH0) Management: DANGEROUS, IRREVERSIBLE
    SeResult pairingKeyWrite(uint8_t slot, const uint8_t pub[32]) override;
    SeResult pairingKeyInvalidate(uint8_t slot) override;
    uint8_t activePairingSlot() const override { return static_cast<uint8_t>(PAIRING_KEY_SLOT); }

    // ECC Operations
    SeResult eccGenerate(uint8_t slot, EccCurve curve) override;
    SeResult eccImport(uint8_t slot, const uint8_t* privKey, EccCurve curve) override;
    SeResult eccGetPublicKey(uint8_t slot, uint8_t* pubKey, EccCurve* curve) override;
    SeResult eccDelete(uint8_t slot) override;
    bool eccSlotUsed(uint8_t slot) const override;

    bool getFwVersion(uint8_t riscvVer[4], uint8_t spectVer[4]) override;
    bool fwUpdateRecommended() const override { return fwVersionRead_ && riscvFwBelowMin(riscvFw_); }
    uint16_t getRmemSlotSize() const override { return rmemSlotSize_; }

    // Signing
    SeResult ecdsaSign(uint8_t slot, const uint8_t* msg, size_t msgLen,
                       uint8_t* sig, size_t* sigLen) override;
    SeResult ecdsaSignDigest(uint8_t slot, const uint8_t digest[32],
                             uint8_t* sig, size_t* sigLen) override;
    SeResult eddsaSign(uint8_t slot, const uint8_t* msg, size_t msgLen,
                       uint8_t* sig) override;

    // R-Memory
    SeResult rmemRead(uint16_t slot, uint8_t* data, uint16_t maxLen,
                      uint16_t* actualLen) override;
    SeResult rmemWrite(uint16_t slot, const uint8_t* data, uint16_t len) override;
    SeResult rmemErase(uint16_t slot) override;
    SeResult rmemWriteWithHeader(uint16_t slot, uint8_t moduleId,
                                 const char* name, uint8_t flags,
                                 const uint8_t* payload, uint16_t payloadLen) override;
    SeResult rmemReadWithHeader(uint16_t slot, RMemHeader* headerOut,
                                uint8_t* payloadOut, uint16_t payloadMax,
                                uint16_t* payloadLenOut) override;

    // Random
    bool getRandom(uint8_t* buffer, uint16_t size) override;
    bool getRandomStrict(uint8_t* buffer, uint16_t size) override;

    // Diagnostics
    bool getChipId(uint8_t* serialNum, uint8_t size) override;

private:
    // Public-API helpers
    bool lockBus();
    bool acquireBus();
    void releaseBus();
    lt_ret_t wakeBeforeInit();
    lt_ret_t readFwVersion();
    SeResult acquireRmem();

    // Bus-locked workers (caller must hold the bus)
    bool sessionStart_unlocked();
    lt_ret_t startSecureSession_unlocked();
    void sessionAbort_unlocked();
    bool wake_unlocked();
    bool ensureSession_unlocked(const char* op);
    template <typename Command>
    lt_ret_t inSession_unlocked(const char* op, Command&& command);
    SeResult rmemRead_unlocked(uint16_t slot, uint8_t* data, uint16_t maxLen, uint16_t* actualLen);
    SeResult rmemWrite_unlocked(uint16_t slot, const uint8_t* data, uint16_t len);
    SeResult rmemErase_unlocked(uint16_t slot);
    SeResult rmemClear_unlocked(uint16_t slot);
    SeResult rmemReplace_unlocked(uint16_t slot, const uint8_t* record, uint16_t len);
    SeResult rmemReplaceJournaled_unlocked(uint16_t slot, const uint8_t* record, uint16_t len);
    SeResult settleJournal_unlocked();
    SeResult eccGetPublicKey_unlocked(uint8_t slot, uint8_t* pubKey, EccCurve* curve);
    void dumpChipStatus_unlocked(const char* context);
    void checkRConfigBits(const char* what, lt_config_obj_addr_t addr, uint32_t mask, bool set);
    lt_ret_t randomChunked_unlocked(uint8_t* buffer, uint16_t size);

    SeResult mapResult(lt_ret_t ret) const;
    void handleSessionError(lt_ret_t ret);
    bool parseRecord(const uint8_t* record, uint16_t len, RMemHeader* header) const;

    core::ServiceState state_ = core::ServiceState::UNINITIALIZED;

    // libtropic handles
    lt_handle_t handle_ = {};
    lt_ctx_mbedtls_v4_t cryptoCtx_ = {};
    lt_dev_esp32_t device_ = {};

    // Populated once during init() from libtropic's runtime FW-attribute
    // query. Const after init() returns, so no synchronization needed.
    uint16_t rmemSlotSize_ = ISecureElement::RMEM_SLOT_SIZE;

    // Firmware versions read once in init(); const afterwards.
    uint8_t riscvFw_[TR01_L2_GET_INFO_RISCV_FW_SIZE] = {};
    uint8_t spectFw_[TR01_L2_GET_INFO_SPECT_FW_SIZE] = {};
    bool fwVersionRead_ = false;

    // The journal slot is known to be empty. Accessed under the bus lock.
    bool journalSettled_ = false;

    // The chip accepted a Sleep_Req and no request has woken it since.
    // Written under the bus lock.
    std::atomic<bool> asleep_{false};

    // The chip refused the Sleep_Req as disabled in its configuration, or it
    // failed SLEEP_FAILURES_PER_BOOT times in a row. Accessed under the bus lock.
    bool sleepDisabled_ = false;

    // Failed Sleep_Req in a row. Accessed under the bus lock.
    int sleepFailures_ = 0;

    // The chip slept since the last secure session. Accessed under the bus lock.
    bool sleptSinceSession_ = false;

    // Chip public key (STPub) from the certificate store, read at the first
    // session start of the boot. Accessed under the bus lock.
    uint8_t stPub_[TR01_STPUB_LEN] = {};
    bool stPubKnown_ = false;

    // Recursive mutex held for a whole secure-element operation. Created in
    // init() before device_.spi is set, so it exists whenever device_.spi does.
    SemaphoreHandle_t busLock_ = nullptr;
};

/**
 * \brief Initializes PSA crypto and the libtropic device context.
 * \return `true` on success, otherwise `false`.
 */
bool Tropic01Element::init() {
    if (state_ != core::ServiceState::UNINITIALIZED) {
        return state_ == core::ServiceState::INITIALIZED ||
               state_ == core::ServiceState::STARTED;
    }

    LOG_I(TAG, "Initializing TROPIC01...");

    psa_status_t psaStatus = psa_crypto_init();
    if (psaStatus != PSA_SUCCESS && psaStatus != PSA_ERROR_BAD_STATE) {
        LOG_E(TAG, "PSA crypto init failed (status=%ld)", (long)psaStatus);
        state_ = core::ServiceState::ERROR;
        core::SystemLock::instance().triggerLockdown(
            core::LockdownReason::TR01_INIT_FAILED,
            "PSA crypto init failed");
        return false;
    }
    LOG_I(TAG, "PSA crypto initialized");

    busLock_ = xSemaphoreCreateRecursiveMutex();
    if (!busLock_) {
        LOG_E(TAG, "Bus lock allocation failed");
        state_ = core::ServiceState::ERROR;
        core::SystemLock::instance().triggerLockdown(
            core::LockdownReason::TR01_INIT_FAILED,
            "bus lock allocation failed");
        return false;
    }

    memset(&handle_, 0, sizeof(handle_));
    device_.cs_pin = static_cast<gpio_num_t>(TR01_CS_PIN);
    device_.spi = nullptr;
    handle_.l2.device = &device_;
    handle_.l3.crypto_ctx = &cryptoCtx_;

    lt_ret_t ret = lt_init(&handle_);
    if (ret != LT_OK && ret != LT_L1_CHIP_ALARM_MODE) {
        LOG_W(TAG, "lt_init failed (%s), waking the chip and retrying", lt_ret_verbose(ret));
        const lt_ret_t wakeRet = wakeBeforeInit();
        if (wakeRet != LT_OK) {
            LOG_W(TAG, "Wake request failed (%s)", lt_ret_verbose(wakeRet));
        }
        ret = lt_init(&handle_);
    }
    if (ret != LT_OK) {
        LOG_E(TAG, "lt_init failed (%s)", lt_ret_verbose(ret));
        state_ = core::ServiceState::ERROR;
        core::SystemLock::instance().triggerLockdown(
            ret == LT_L1_CHIP_ALARM_MODE
                ? core::LockdownReason::TR01_ALARM_MODE
                : core::LockdownReason::TR01_INIT_FAILED,
            lt_ret_verbose(ret));
        return false;
    }

    uint16_t slotSize = handle_.tr01_attrs.r_mem_udata_slot_size_max;
    if (slotSize >= ISecureElement::RMEM_SLOT_SIZE &&
        slotSize <= ISecureElement::RMEM_SLOT_SIZE_MAX) {
        rmemSlotSize_ = slotSize;
    }

    if (readFwVersion() == LT_L1_CHIP_ALARM_MODE) {
        state_ = core::ServiceState::ERROR;
        return false;
    }

    state_ = core::ServiceState::INITIALIZED;
    LOG_I(TAG, "TROPIC01 initialized (CS=GPIO%d, R-Mem slot=%u B)",
          TR01_CS_PIN, rmemSlotSize_);
    return true;
}

/**
 * \brief Starts secure-element service when initialized.
 */
bool Tropic01Element::start() {
    if (state_ == core::ServiceState::INITIALIZED ||
        state_ == core::ServiceState::STOPPED) {
        state_ = core::ServiceState::STARTED;
        return true;
    }
    return state_ == core::ServiceState::STARTED;
}

/**
 * \brief Stops secure-element service and closes any active session.
 */
void Tropic01Element::stop() {
    if (state_ == core::ServiceState::STARTED) {
        if (isSessionActive()) {
            sessionEnd();
        }
        state_ = core::ServiceState::STOPPED;
    }
}

/**
 * \brief Sends one L2 request without an initialized handle, which brings a
 *        chip left asleep across a reset back to Idle.
 * \return The result of the request, or of the L1 setup or teardown.
 */
lt_ret_t Tropic01Element::wakeBeforeInit() {
    lt_ret_t ret = lt_l1_init(&handle_.l2);
    if (ret != LT_OK) {
        return ret;
    }
    uint8_t riscvFw[TR01_L2_GET_INFO_RISCV_FW_SIZE] = {};
    ret = lt_get_info_riscv_fw_ver(&handle_, riscvFw);
    const lt_ret_t deinitRet = lt_l1_deinit(&handle_.l2);
    return ret != LT_OK ? ret : deinitRet;
}

/**
 * \brief Reads the RISC-V and SPECT firmware versions into riscvFw_ and
 *        spectFw_ with L2 requests, and logs a RISC-V version older than
 *        FEATURE_TR01_RISCV_FW_MIN_*. An alarm latches the lockdown.
 * \return The result of the first failed request, or `LT_OK`.
 */
lt_ret_t Tropic01Element::readFwVersion() {
    if (!lockBus()) {
        return LT_FAIL;
    }
    lt_ret_t ret = lt_get_info_riscv_fw_ver(&handle_, riscvFw_);
    if (ret == LT_OK) {
        ret = lt_get_info_spect_fw_ver(&handle_, spectFw_);
    }
    if (ret == LT_OK) {
        fwVersionRead_ = true;
        if (fwUpdateRecommended()) {
            LOG_W(TAG, "RISC-V FW %u.%u.%u older than %u.%u.%u: sleep off, update recommended",
                  riscvFw_[3], riscvFw_[2], riscvFw_[1], FEATURE_TR01_RISCV_FW_MIN_MAJOR,
                  FEATURE_TR01_RISCV_FW_MIN_MINOR, FEATURE_TR01_RISCV_FW_MIN_PATCH);
        }
    } else {
        LOG_W(TAG, "FW version read failed (%s), sleep off", lt_ret_verbose(ret));
        handleSessionError(ret);
    }
    releaseBus();
    return ret;
}

/**
 * \brief Takes the bus lock and the shared SPI bus without waking the chip.
 * \return `true` when the bus was acquired.
 */
bool Tropic01Element::lockBus() {
    if (!device_.spi) {
        LOG_E(TAG, "acquireBus: SPI device not initialized");
        core::SystemLock::instance().triggerLockdown(
            core::LockdownReason::TR01_UNREACHABLE,
            "SPI device handle null");
        return false;
    }
    // A TROPIC01 op is many CS-framed transfers. busLock_ keeps the other
    // tasks out for the whole op; the IDF bus acquisition keeps the display's
    // transfers from slipping between two frames (CS asserted), which would
    // corrupt the transaction and latch a chip tamper alarm. Both are held
    // until releaseBus().
    xSemaphoreTakeRecursive(busLock_, portMAX_DELAY);
    // ESP-IDF requires portMAX_DELAY for spi_device_acquire_bus; other timeouts
    // return ESP_ERR_INVALID_ARG. Operations run under a busy display+TR01 bus
    // are short, so blocking is acceptable here.
    esp_err_t err = spi_device_acquire_bus(device_.spi, portMAX_DELAY);
    if (err != ESP_OK) {
        LOG_E(TAG, "acquireBus failed: %d", err);
        xSemaphoreGiveRecursive(busLock_);
        core::SystemLock::instance().triggerLockdown(
            core::LockdownReason::TR01_UNREACHABLE,
            "SPI bus acquire failed");
        return false;
    }
    return true;
}

/**
 * \brief Acquires the shared SPI bus for the duration of one operation and
 *        wakes a sleeping chip.
 * \return `true` when the bus was acquired and the chip is awake.
 */
bool Tropic01Element::acquireBus() {
    if (!lockBus()) {
        return false;
    }
    if (asleep_.load() && !wake_unlocked()) {
        releaseBus();
        return false;
    }
    return true;
}

/**
 * \brief Releases the shared SPI bus.
 */
void Tropic01Element::releaseBus() {
    if (device_.spi) {
        spi_device_release_bus(device_.spi);
    }
    xSemaphoreGiveRecursive(busLock_);
}

/**
 * \brief Opens a secure session with the TROPIC01 chip.
 */
bool Tropic01Element::sessionStart() {
    if (core::SystemLock::instance().isLocked()) {
        return false;
    }
    if (isSessionActive()) {
        return true;
    }
    if (!acquireBus()) {
        return false;
    }
    bool ok = sessionStart_unlocked();
    releaseBus();
    return ok;
}

/**
 * \brief Reads an R-Config object and logs whether the masked bits have their
 *        provisioned state.
 *
 * Read only: the firmware never writes or erases the R-Config. A write without
 * a prior erase of the whole R-Config can put the chip permanently into alarm
 * mode (libtropic `lt_r_config_write`, Erratum OI_TR01_ERR_2026010800); changing
 * it is a provisioning step with the erase-then-write procedure of the
 * Configuration Objects Application Note (ODN_TR01_app_006). Logs a match at
 * info, a difference at warning and a failed read at error. Bus must be held and
 * a secure session active.
 * \param what Name of the setting for the log.
 * \param addr R-Config object address.
 * \param mask Bit mask to check.
 * \param set  `true` when the masked bits are provisioned set, `false` when clear.
 */
void Tropic01Element::checkRConfigBits(const char* what, lt_config_obj_addr_t addr,
                                       uint32_t mask, bool set) {
    uint32_t cfg = 0;
    const lt_ret_t ret = lt_r_config_read(&handle_, addr, &cfg);
    if (ret != LT_OK) {
        LOG_E(TAG, "R-Config 0x%02X (%s): read failed (%s)",
              (unsigned)addr, what, lt_ret_verbose(ret));
        handleSessionError(ret);
        return;
    }
    const uint32_t provisioned = set ? (cfg | mask) : (cfg & ~mask);
    if (provisioned == cfg) {
        LOG_I(TAG, "R-Config 0x%02X = 0x%08lX: %s as provisioned",
              (unsigned)addr, (unsigned long)cfg, what);
    } else {
        LOG_W(TAG, "R-Config 0x%02X = 0x%08lX: %s not provisioned (mask 0x%08lX), left unchanged",
              (unsigned)addr, (unsigned long)cfg, what, (unsigned long)mask);
    }
}

/**
 * \brief Starts one secure session attempt. Bus must be held.
 *
 * The first attempt of the boot reads the certificate store into a heap
 * buffer and keeps the chip public key (STPub) from it; later attempts start
 * the session with the kept key. The handshake proves the chip holds the
 * matching private key either way. The certificate store stays off the
 * stack: session starts run on whichever task calls the operation.
 * \return libtropic result of the attempt.
 */
lt_ret_t Tropic01Element::startSecureSession_unlocked() {
    if (!stPubKnown_) {
        constexpr size_t certSize = TR01_L2_GET_INFO_REQ_CERT_SIZE_SINGLE;
        std::unique_ptr<uint8_t[]> certs(new (std::nothrow) uint8_t[LT_NUM_CERTIFICATES * certSize]);
        if (!certs) {
            return LT_FAIL;
        }
        lt_cert_store_t store = {};
        for (size_t i = 0; i < LT_NUM_CERTIFICATES; ++i) {
            store.certs[i] = certs.get() + i * certSize;
            store.buf_len[i] = certSize;
        }
        lt_ret_t ret = lt_get_info_cert_store(&handle_, &store);
        if (ret == LT_OK) {
            ret = lt_get_st_pub(&store, stPub_);
        }
        if (ret != LT_OK) {
            return ret;
        }
        stPubKnown_ = true;
    }
    return lt_session_start(&handle_, stPub_, PAIRING_KEY_SLOT, PAIRING_KEY_PRIV, PAIRING_KEY_PUB);
}

/**
 * \brief Performs the actual session establishment. Bus must be held.
 *
 * Tries SESSION_START_ATTEMPTS times with a pause in between. An alarm, or a
 * failure of every attempt, latches the lockdown.
 */
bool Tropic01Element::sessionStart_unlocked() {
    if (isSessionActive()) {
        return true;
    }
    LOG_I(TAG, "Starting secure session...");

    lt_ret_t ret = LT_FAIL;
    for (int attempt = 1; attempt <= SESSION_START_ATTEMPTS; ++attempt) {
        ret = startSecureSession_unlocked();
        if (ret == LT_OK || ret == LT_L1_CHIP_ALARM_MODE) {
            break;
        }
        LOG_W(TAG, "Secure session attempt %d/%d failed (%s)",
              attempt, SESSION_START_ATTEMPTS, lt_ret_verbose(ret));
        if (attempt < SESSION_START_ATTEMPTS) {
            vTaskDelay(pdMS_TO_TICKS(SESSION_RETRY_DELAY_MS));
        }
    }

    if (ret != LT_OK) {
        LOG_E(TAG, "Secure session failed (%s)", lt_ret_verbose(ret));
        static int64_t lastDumpUs = 0;
        int64_t nowUs = esp_timer_get_time();
        if (nowUs - lastDumpUs > 1000000) {
            lastDumpUs = nowUs;
            dumpChipStatus_unlocked("sessionStart");
        }
        // Fail-closed: the secure element is unusable without a verified
        // session, so the OS must not continue running modules that depend on it.
        core::LockdownReason reason = core::LockdownReason::TR01_INIT_FAILED;
        if (ret == LT_L1_CHIP_ALARM_MODE) {
            reason = core::LockdownReason::TR01_ALARM_MODE;
        } else if (ret == LT_L1_CHIP_BUSY) {
            reason = core::LockdownReason::TR01_UNREACHABLE;
        }
        core::SystemLock::instance().triggerLockdown(reason, lt_ret_verbose(ret));
        return false;
    }

    checkRConfigBits("sleep command enabled", TR01_CFG_SLEEP_MODE_ADDR,
                     APPLICATION_CO_CFG_SLEEP_MODE_SLEEP_MODE_EN_MASK, true);
    // A disabled maintenance mode makes the chip reject start-up firmware
    // uploads. Ref: Tropic Square advisory ODR_TR01_SA_2026012900.
    checkRConfigBits("maintenance mode disabled", TR01_CFG_START_UP_ADDR,
                     BOOTLOADER_CO_CFG_START_UP_MAINTENANCE_ENA_MASK, false);

    sleptSinceSession_ = false;
    LOG_I(TAG, "Secure session active");
    return true;
}

/**
 * \brief Drops the session on host and chip. Bus must be held.
 *
 * libtropic clears its host session before it sends the abort, so the host
 * side ends even when the chip does not answer.
 */
void Tropic01Element::sessionAbort_unlocked() {
    const lt_ret_t ret = lt_session_abort(&handle_);
    if (ret != LT_OK) {
        LOG_W(TAG, "Session abort not confirmed by chip (%s)", lt_ret_verbose(ret));
    }
}

/**
 * \brief Aborts the active secure session.
 */
void Tropic01Element::sessionEnd() {
    if (!isSessionActive()) {
        return;
    }
    if (!acquireBus()) {
        return;
    }
    sessionAbort_unlocked();
    LOG_I(TAG, "Session ended");
    releaseBus();
}

/**
 * \brief Ensures an active secure session for an operation. Bus must be held.
 * \param op Operation name used for logs.
 * \return `true` when session is active, otherwise `false`.
 */
bool Tropic01Element::ensureSession_unlocked(const char* op) {
    if (isSessionActive()) {
        return true;
    }
    if (sleptSinceSession_) {
        LOG_I(TAG, "Session ended by sleep, restarting for %s", op);
    } else {
        LOG_W(TAG, "Session inactive for %s - restarting", op);
    }
    return sessionStart_unlocked();
}

/**
 * \brief Runs one libtropic command in a secure session. Bus must be held.
 *
 * Sets the session up when none is active. When the chip refuses the command
 * for lack of a matching session (`LT_L2_NO_SESSION`, `LT_L2_TAG_ERR`) or
 * libtropic has none (`LT_HOST_NO_SESSION`), the chip has not run it: the
 * session is set up again and the command repeated once.
 * \param op Operation name used for logs.
 * \param command Callable issuing the libtropic command, returns its result.
 * \return The command's result, or `LT_HOST_NO_SESSION` when no session could
 *         be set up.
 */
template <typename Command>
lt_ret_t Tropic01Element::inSession_unlocked(const char* op, Command&& command) {
    lt_ret_t ret = LT_HOST_NO_SESSION;
    for (int attempt = 0; attempt < COMMAND_ATTEMPTS; ++attempt) {
        if (!ensureSession_unlocked(op)) {
            return LT_HOST_NO_SESSION;
        }
        ret = command();
        handleSessionError(ret);
        if (ret != LT_HOST_NO_SESSION && ret != LT_L2_NO_SESSION && ret != LT_L2_TAG_ERR) {
            break;
        }
    }
    return ret;
}

/**
 * \brief Wakes the chip from sleep with an L2 request. Bus must be held.
 *
 * Tries SESSION_START_ATTEMPTS times with a pause. An alarm latches the
 * lockdown; any other failure leaves the chip marked asleep for the next
 * operation.
 * \return `true` when the chip answered.
 */
bool Tropic01Element::wake_unlocked() {
    lt_ret_t ret = LT_FAIL;
    for (int attempt = 1; attempt <= SESSION_START_ATTEMPTS; ++attempt) {
        uint8_t riscvFw[TR01_L2_GET_INFO_RISCV_FW_SIZE] = {};
        ret = lt_get_info_riscv_fw_ver(&handle_, riscvFw);
        if (ret == LT_OK) {
            asleep_.store(false);
            return true;
        }
        if (ret == LT_L1_CHIP_ALARM_MODE) {
            handleSessionError(ret);
            return false;
        }
        LOG_W(TAG, "Wake attempt %d/%d failed (%s)",
              attempt, SESSION_START_ATTEMPTS, lt_ret_verbose(ret));
        if (attempt < SESSION_START_ATTEMPTS) {
            vTaskDelay(pdMS_TO_TICKS(SESSION_RETRY_DELAY_MS));
        }
    }
    LOG_E(TAG, "Wake from sleep failed (%s)", lt_ret_verbose(ret));
    return false;
}

/**
 * \brief Ends the session and requests secure-element sleep mode.
 *
 * Does nothing while the chip sleeps, before start(), when the RISC-V firmware
 * is unknown or older than FEATURE_TR01_RISCV_FW_MIN_*, after the chip refused
 * the request as disabled or it failed SLEEP_FAILURES_PER_BOOT times in a row,
 * or in a lockdown the secure element caused.
 */
void Tropic01Element::sleep() {
    if (state_ != core::ServiceState::STARTED || asleep_.load() ||
        !fwVersionRead_ || fwUpdateRecommended()) {
        return;
    }
    const auto& lock = core::SystemLock::instance();
    if (lock.isLocked()) {
        const core::LockdownReason reason = lock.getReason();
        if (reason == core::LockdownReason::TR01_ALARM_MODE ||
            reason == core::LockdownReason::TR01_UNREACHABLE ||
            reason == core::LockdownReason::TR01_INIT_FAILED) {
            return;
        }
    }
    if (!lockBus()) {
        return;
    }
    if (!asleep_.load() && !sleepDisabled_) {
        if (isSessionActive()) {
            sessionAbort_unlocked();
        }
        const lt_ret_t ret = lt_sleep(&handle_, TR01_L2_SLEEP_KIND_SLEEP);
        if (ret == LT_OK) {
            asleep_.store(true);
            sleptSinceSession_ = true;
            sleepFailures_ = 0;
            LOG_I(TAG, "Entered sleep mode");
        } else if (ret == LT_L2_RESP_DISABLED) {
            sleepDisabled_ = true;
            LOG_W(TAG, "Sleep disabled in the chip configuration");
        } else {
            LOG_E(TAG, "Sleep failed (%s)", lt_ret_verbose(ret));
            handleSessionError(ret);
            if (++sleepFailures_ >= SLEEP_FAILURES_PER_BOOT) {
                sleepDisabled_ = true;
                LOG_W(TAG, "Sleep not requested again until reboot");
            }
        }
    }
    releaseBus();
}

/**
 * \brief Drops the session when the chip lost it and triggers lockdown on an alarm.
 */
void Tropic01Element::handleSessionError(lt_ret_t ret) {
    switch (ret) {
        case LT_L1_CHIP_ALARM_MODE:
            sessionAbort_unlocked();
            core::SystemLock::instance().triggerLockdown(
                core::LockdownReason::TR01_ALARM_MODE,
                lt_ret_verbose(ret));
            break;
        case LT_L2_HSK_ERR:
        case LT_L2_NO_SESSION:
        case LT_L2_TAG_ERR:
            sessionAbort_unlocked();
            break;
        default:
            break;
    }
}

/**
 * \brief Maps libtropic return codes to generic secure-element results.
 */
SeResult Tropic01Element::mapResult(lt_ret_t ret) const {
    switch (ret) {
        case LT_OK:
            return SeResult::OK;
        case LT_PARAM_ERR:
            return SeResult::INVALID_PARAM;
        case LT_L3_R_MEM_DATA_READ_SLOT_EMPTY:
        case LT_L3_SLOT_EMPTY:
            return SeResult::SLOT_EMPTY;
        case LT_L3_SLOT_NOT_EMPTY:
            return SeResult::SLOT_OCCUPIED;
        case LT_HOST_NO_SESSION:
        case LT_L2_NO_SESSION:
            return SeResult::SESSION_REQUIRED;
        case LT_L1_CHIP_ALARM_MODE:
            return SeResult::ALARM_MODE;
        default:
            return SeResult::ERROR;
    }
}

/**
 * \brief Performs a raw CHIP_STATUS read via manual SPI transfer and logs the byte.
 *        Caller must hold the bus.
 */
void Tropic01Element::dumpChipStatus_unlocked(const char* context) {
    if (!device_.spi) {
        LOG_E(TAG, "[%s] CHIP_STATUS read skipped: SPI not initialized", context);
        return;
    }

    handle_.l2.buff[0] = 0xAA;  // TR01_L1_GET_RESPONSE_REQ_ID

    lt_ret_t ret = lt_port_spi_csn_low(&handle_.l2);
    if (ret != LT_OK) {
        LOG_E(TAG, "[%s] CHIP_STATUS read: CS-low failed (%d)", context, (int)ret);
        return;
    }

    ret = lt_port_spi_transfer(&handle_.l2, 0, 1, 100);
    lt_port_spi_csn_high(&handle_.l2);

    if (ret != LT_OK) {
        LOG_E(TAG, "[%s] CHIP_STATUS read: SPI transfer failed (%d)", context, (int)ret);
        return;
    }

    uint8_t status = handle_.l2.buff[0];
    LOG_E(TAG, "[%s] CHIP_STATUS=0x%02X (READY=%d ALARM=%d STARTUP=%d)",
          context, status,
          (status & 0x01) ? 1 : 0,
          (status & 0x02) ? 1 : 0,
          (status & 0x04) ? 1 : 0);

    if (status == 0xFF) {
        LOG_E(TAG, "[%s] All-ones MISO: chip not responding (wiring/power/CS)", context);
    } else if (status == 0x00) {
        LOG_E(TAG, "[%s] All-zeros MISO: chip not driving (no power or stuck)", context);
    } else if (status & 0x02) {
        LOG_E(TAG, "[%s] Real ALARM mode: chip set ALARM bit (tamper/violation)", context);
    }
}

/**
 * \brief Writes a host public pairing key into an empty pairing slot (one-shot).
 */
SeResult Tropic01Element::pairingKeyWrite(uint8_t slot, const uint8_t pub[32]) {
    if (core::SystemLock::instance().isLocked()) return SeResult::ALARM_MODE;
    if (!pub || slot > TR01_PAIRING_KEY_SLOT_INDEX_3) return SeResult::INVALID_PARAM;
    // Refuse to touch the slot the running firmware authenticates with: a bad
    // write there could leave the chip unreachable on next boot.
    if (slot == PAIRING_KEY_SLOT) {
        LOG_E(TAG, "pairingKeyWrite refused: slot %u is the active pairing slot", slot);
        return SeResult::INVALID_PARAM;
    }
    if (!acquireBus()) return SeResult::ERROR;

    const lt_ret_t ret = inSession_unlocked("pairingKeyWrite", [&] {
        LOG_W(TAG, "Writing pairing key into slot %u (one-shot, irreversible)", slot);
        return lt_pairing_key_write(&handle_, pub, static_cast<lt_pkey_index_t>(slot));
    });
    releaseBus();
    return mapResult(ret);
}

/**
 * \brief Permanently invalidates a pairing slot (irreversible).
 */
SeResult Tropic01Element::pairingKeyInvalidate(uint8_t slot) {
    if (core::SystemLock::instance().isLocked()) return SeResult::ALARM_MODE;
    if (slot > TR01_PAIRING_KEY_SLOT_INDEX_3) return SeResult::INVALID_PARAM;
    // Never invalidate the slot in use: that would kill the secure channel the
    // firmware needs and could brick the chip if it is the last valid slot.
    if (slot == PAIRING_KEY_SLOT) {
        LOG_E(TAG, "pairingKeyInvalidate refused: slot %u is the active pairing slot", slot);
        return SeResult::INVALID_PARAM;
    }
    if (!acquireBus()) return SeResult::ERROR;

    const lt_ret_t ret = inSession_unlocked("pairingKeyInvalidate", [&] {
        LOG_W(TAG, "PERMANENTLY invalidating pairing slot %u", slot);
        return lt_pairing_key_invalidate(&handle_, static_cast<lt_pkey_index_t>(slot));
    });
    releaseBus();
    return mapResult(ret);
}

/**
 * \brief Generates an ECC key pair in the requested slot.
 */
SeResult Tropic01Element::eccGenerate(uint8_t slot, EccCurve curve) {
    if (core::SystemLock::instance().isLocked()) return SeResult::ALARM_MODE;
    if (slot >= ECC_SLOT_COUNT) {
        return SeResult::INVALID_PARAM;
    }
    if (!acquireBus()) return SeResult::ERROR;

    const lt_ecc_curve_type_t ltCurve = (curve == EccCurve::ED25519) ?
                                         TR01_CURVE_ED25519 : TR01_CURVE_P256;
    const lt_ret_t ret = inSession_unlocked("eccGenerate", [&] {
        return lt_ecc_key_generate(&handle_, static_cast<lt_ecc_slot_t>(slot), ltCurve);
    });
    releaseBus();
    return mapResult(ret);
}

/**
 * \brief Imports an ECC private key into the requested slot.
 */
SeResult Tropic01Element::eccImport(uint8_t slot, const uint8_t* privKey, EccCurve curve) {
    if (core::SystemLock::instance().isLocked()) return SeResult::ALARM_MODE;
    if (slot >= ECC_SLOT_COUNT || !privKey) {
        return SeResult::INVALID_PARAM;
    }
    if (!acquireBus()) return SeResult::ERROR;

    const lt_ecc_curve_type_t ltCurve = (curve == EccCurve::ED25519) ?
                                         TR01_CURVE_ED25519 : TR01_CURVE_P256;
    const lt_ret_t ret = inSession_unlocked("eccImport", [&] {
        return lt_ecc_key_store(&handle_, static_cast<lt_ecc_slot_t>(slot), ltCurve, privKey);
    });
    releaseBus();
    return mapResult(ret);
}

/**
 * \brief Reads public key from ECC slot. Bus must be held.
 */
SeResult Tropic01Element::eccGetPublicKey_unlocked(uint8_t slot, uint8_t* pubKey, EccCurve* curve) {
    lt_ecc_curve_type_t ltCurve;
    lt_ecc_key_origin_t ltOrigin;
    const lt_ret_t ret = inSession_unlocked("eccGetPublicKey", [&] {
        return lt_ecc_key_read(&handle_, static_cast<lt_ecc_slot_t>(slot),
                               pubKey, 64, &ltCurve, &ltOrigin);
    });
    if (ret == LT_OK && curve) {
        *curve = (ltCurve == TR01_CURVE_ED25519) ? EccCurve::ED25519 : EccCurve::P256;
    }
    if (ret == LT_L3_INVALID_KEY) {
        return SeResult::SLOT_EMPTY;
    }
    return mapResult(ret);
}

/**
 * \brief Reads public key from ECC slot.
 */
SeResult Tropic01Element::eccGetPublicKey(uint8_t slot, uint8_t* pubKey, EccCurve* curve) {
    if (core::SystemLock::instance().isLocked()) return SeResult::ALARM_MODE;
    if (slot >= ECC_SLOT_COUNT || !pubKey) {
        return SeResult::INVALID_PARAM;
    }
    if (!acquireBus()) return SeResult::ERROR;
    SeResult result = eccGetPublicKey_unlocked(slot, pubKey, curve);
    releaseBus();
    return result;
}

/**
 * \brief Erases ECC key material from slot.
 */
SeResult Tropic01Element::eccDelete(uint8_t slot) {
    if (core::SystemLock::instance().isLocked()) return SeResult::ALARM_MODE;
    if (slot >= ECC_SLOT_COUNT) {
        return SeResult::INVALID_PARAM;
    }
    if (!acquireBus()) return SeResult::ERROR;

    const lt_ret_t ret = inSession_unlocked("eccDelete", [&] {
        return lt_ecc_key_erase(&handle_, static_cast<lt_ecc_slot_t>(slot));
    });
    releaseBus();
    return mapResult(ret);
}

/**
 * \brief Checks whether ECC slot contains a key; only a slot the chip reports
 *        empty counts as unused.
 */
bool Tropic01Element::eccSlotUsed(uint8_t slot) const {
    if (slot >= ECC_SLOT_COUNT) {
        return false;
    }
    auto* self = const_cast<Tropic01Element*>(this);
    uint8_t tempKey[65];
    return self->eccGetPublicKey(slot, tempKey, nullptr) != SeResult::SLOT_EMPTY;
}

/**
 * \brief Signs a message using ECDSA key in slot.
 *
 * Callers pass the raw message. ECDSA on the chip signs a 32-byte digest, so
 * the message is hashed with SHA-256 here before signing.
 */
SeResult Tropic01Element::ecdsaSign(uint8_t slot, const uint8_t* msg, size_t msgLen,
                                     uint8_t* sig, size_t* sigLen) {
    if (!msg || msgLen == 0) {
        return SeResult::INVALID_PARAM;
    }

    uint8_t digest[32];
    size_t digestLen = 0;
    if (psa_hash_compute(PSA_ALG_SHA_256, msg, msgLen, digest, sizeof(digest),
                         &digestLen) != PSA_SUCCESS ||
        digestLen != sizeof(digest)) {
        mbedtls_platform_zeroize(digest, sizeof(digest));
        return SeResult::ERROR;
    }
    const SeResult result = ecdsaSignDigest(slot, digest, sig, sigLen);
    mbedtls_platform_zeroize(digest, sizeof(digest));
    return result;
}

/**
 * \brief Signs a caller-supplied 32-byte digest using the ECDSA key in slot.
 */
SeResult Tropic01Element::ecdsaSignDigest(uint8_t slot, const uint8_t digest[32],
                                           uint8_t* sig, size_t* sigLen) {
    if (core::SystemLock::instance().isLocked()) return SeResult::ALARM_MODE;
    if (slot >= ECC_SLOT_COUNT || !digest || !sig || !sigLen) {
        return SeResult::INVALID_PARAM;
    }
    if (!acquireBus()) return SeResult::ERROR;

    const lt_ret_t ret = inSession_unlocked("ecdsaSign", [&] {
        return lt_ecc_ecdsa_sign(&handle_, static_cast<lt_ecc_slot_t>(slot), digest, 32u, sig);
    });
    if (ret == LT_OK) {
        *sigLen = TR01_ECDSA_EDDSA_SIGNATURE_LENGTH;
    }
    releaseBus();
    return mapResult(ret);
}

/**
 * \brief Signs message using EdDSA key in slot.
 */
SeResult Tropic01Element::eddsaSign(uint8_t slot, const uint8_t* msg, size_t msgLen,
                                     uint8_t* sig) {
    if (core::SystemLock::instance().isLocked()) return SeResult::ALARM_MODE;
    if (slot >= ECC_SLOT_COUNT || !msg || msgLen == 0 || msgLen > TR01_L3_EDDSA_SIGN_CMD_MSG_LEN_MAX ||
        !sig) {
        return SeResult::INVALID_PARAM;
    }
    if (!acquireBus()) return SeResult::ERROR;

    const lt_ret_t ret = inSession_unlocked("eddsaSign", [&] {
        return lt_ecc_eddsa_sign(&handle_, static_cast<lt_ecc_slot_t>(slot),
                                 msg, static_cast<uint16_t>(msgLen), sig);
    });
    releaseBus();
    return mapResult(ret);
}

/**
 * \brief Reads raw R-memory slot data. Bus must be held.
 */
SeResult Tropic01Element::rmemRead_unlocked(uint16_t slot, uint8_t* data, uint16_t maxLen,
                                             uint16_t* actualLen) {
    uint16_t bytesRead = 0;
    const lt_ret_t ret = inSession_unlocked("rmemRead", [&] {
        return lt_r_mem_data_read(&handle_, slot, data, maxLen, &bytesRead);
    });
    if (ret == LT_OK && actualLen) {
        *actualLen = bytesRead;
    }
    if (ret == LT_L3_R_MEM_DATA_READ_SLOT_EMPTY) {
        if (actualLen) *actualLen = 0;
        return SeResult::SLOT_EMPTY;
    }
    return mapResult(ret);
}

/**
 * \brief Reads raw R-memory slot data.
 */
SeResult Tropic01Element::rmemRead(uint16_t slot, uint8_t* data, uint16_t maxLen,
                                    uint16_t* actualLen) {
    if (core::SystemLock::instance().isLocked()) return SeResult::ALARM_MODE;
    if (slot >= RMEM_SLOT_COUNT || !data || maxLen == 0) {
        return SeResult::INVALID_PARAM;
    }
    SeResult result = acquireRmem();
    if (result != SeResult::OK) return result;
    result = rmemRead_unlocked(slot, data, maxLen, actualLen);
    releaseBus();
    return result;
}

/**
 * \brief Writes raw data to an R-memory slot. Bus must be held.
 */
SeResult Tropic01Element::rmemWrite_unlocked(uint16_t slot, const uint8_t* data, uint16_t len) {
    return mapResult(inSession_unlocked("rmemWrite", [&] {
        return lt_r_mem_data_write(&handle_, slot, data, len);
    }));
}

/**
 * \brief Writes raw data to an R-memory slot.
 */
SeResult Tropic01Element::rmemWrite(uint16_t slot, const uint8_t* data, uint16_t len) {
    if (core::SystemLock::instance().isLocked()) return SeResult::ALARM_MODE;
    if (slot >= RMEM_SLOT_COUNT || !data || len == 0 || len > rmemSlotSize_) {
        return SeResult::INVALID_PARAM;
    }
    SeResult result = acquireRmem();
    if (result != SeResult::OK) return result;
    result = rmemWrite_unlocked(slot, data, len);
    releaseBus();
    return result;
}

/**
 * \brief Erases one R-memory slot. Bus must be held.
 */
SeResult Tropic01Element::rmemErase_unlocked(uint16_t slot) {
    return mapResult(inSession_unlocked("rmemErase", [&] {
        return lt_r_mem_data_erase(&handle_, slot);
    }));
}

/**
 * \brief Erases one R-memory slot.
 */
SeResult Tropic01Element::rmemErase(uint16_t slot) {
    if (core::SystemLock::instance().isLocked()) return SeResult::ALARM_MODE;
    if (slot >= RMEM_SLOT_COUNT) {
        return SeResult::INVALID_PARAM;
    }
    SeResult result = acquireRmem();
    if (result != SeResult::OK) return result;
    result = rmemErase_unlocked(slot);
    releaseBus();
    return result;
}

/**
 * \brief Erases one R-memory slot, an empty slot counts as erased. Bus must be held.
 */
SeResult Tropic01Element::rmemClear_unlocked(uint16_t slot) {
    const SeResult result = rmemErase_unlocked(slot);
    return result == SeResult::SLOT_EMPTY ? SeResult::OK : result;
}

/**
 * \brief Replaces the content of one R-memory slot with \p record. Bus must be held.
 */
SeResult Tropic01Element::rmemReplace_unlocked(uint16_t slot, const uint8_t* record, uint16_t len) {
    const SeResult result = rmemClear_unlocked(slot);
    return result == SeResult::OK ? rmemWrite_unlocked(slot, record, len) : result;
}

/**
 * \brief CRC-32 of a record: its header with `crc` zero, then its payload.
 * \param record Header followed by `payloadLen` payload bytes.
 */
static uint32_t recordCrc(const uint8_t* record, uint16_t payloadLen) {
    ISecureElement::RMemHeader header = {};
    memcpy(&header, record, sizeof(header));
    header.crc = 0;
    const uint32_t crc = esp_rom_crc32_le(0, reinterpret_cast<const uint8_t*>(&header), sizeof(header));
    return esp_rom_crc32_le(crc, record + sizeof(header), payloadLen);
}

/**
 * \brief Validates a record read from R-memory and copies out its header.
 * \return `true` when magic, length and CRC match.
 */
bool Tropic01Element::parseRecord(const uint8_t* record, uint16_t len, RMemHeader* header) const {
    if (len < sizeof(RMemHeader)) return false;
    memcpy(header, record, sizeof(RMemHeader));
    return header->magic == RMEM_HEADER_MAGIC &&
           header->payloadLen <= rmemSlotSize_ - sizeof(RMemHeader) &&
           len >= sizeof(RMemHeader) + header->payloadLen &&
           header->crc == recordCrc(record, header->payloadLen);
}

/**
 * \brief Completes a record write the journal slot still holds. Bus must be held.
 *
 * A valid journal record is written to its own slot, then the journal is
 * erased. A journal record that fails validation was interrupted while the
 * journal was written, before its own slot was touched, and is erased.
 */
SeResult Tropic01Element::settleJournal_unlocked() {
    if (journalSettled_) return SeResult::OK;
    constexpr uint16_t journal = tropic_map::RMEM_SLOT_JOURNAL;
    uint8_t record[RMEM_SLOT_SIZE_MAX] = {};
    uint16_t len = 0;
    SeResult result = rmemRead_unlocked(journal, record, sizeof(record), &len);
    if (result == SeResult::OK) {
        RMemHeader header = {};
        if (parseRecord(record, len, &header) && header.slot < RMEM_SLOT_COUNT &&
            header.slot != journal) {
            LOG_W(TAG, "Completing the journaled write of R-Mem slot %u", header.slot);
            result = rmemReplace_unlocked(header.slot, record,
                                          static_cast<uint16_t>(sizeof(header) + header.payloadLen));
        } else {
            LOG_W(TAG, "Discarding an incomplete R-Mem journal record");
        }
        if (result == SeResult::OK) result = rmemClear_unlocked(journal);
    } else if (result == SeResult::SLOT_EMPTY) {
        result = SeResult::OK;
    }
    mbedtls_platform_zeroize(record, sizeof(record));
    if (result != SeResult::OK) {
        LOG_E(TAG, "R-Mem journal not settled (%d)", static_cast<int>(result));
    }
    journalSettled_ = result == SeResult::OK;
    return result;
}

/**
 * \brief Acquires the bus for an R-memory operation and settles the journal.
 * \return OK with the bus held, otherwise the error with the bus released.
 */
SeResult Tropic01Element::acquireRmem() {
    if (!acquireBus()) return SeResult::ERROR;
    const SeResult result = settleJournal_unlocked();
    if (result != SeResult::OK) releaseBus();
    return result;
}

/**
 * \brief Builds a record (header and payload) for \p slot in \p record.
 * \return Record length in bytes.
 */
static uint16_t buildRecord(uint8_t* record, uint16_t slot, uint8_t moduleId, const char* name,
                            uint8_t flags, const uint8_t* payload, uint16_t payloadLen) {
    ISecureElement::RMemHeader header = {};
    header.magic = RMEM_HEADER_MAGIC;
    header.moduleId = moduleId;
    header.flags = flags;
    header.payloadLen = payloadLen;
    header.slot = slot;
    if (name) {
        strncpy(header.name, name, sizeof(header.name) - 1);
        header.name[sizeof(header.name) - 1] = '\0';
    }
    memcpy(record, &header, sizeof(header));
    if (payloadLen > 0 && payload) {
        memcpy(record + sizeof(header), payload, payloadLen);
    }
    header.crc = recordCrc(record, payloadLen);
    memcpy(record, &header, sizeof(header));
    return static_cast<uint16_t>(sizeof(header) + payloadLen);
}

/**
 * \brief Replaces the record in \p slot through the journal slot. Bus must be held.
 */
SeResult Tropic01Element::rmemReplaceJournaled_unlocked(uint16_t slot, const uint8_t* record,
                                                        uint16_t len) {
    journalSettled_ = false;
    SeResult result = rmemWrite_unlocked(tropic_map::RMEM_SLOT_JOURNAL, record, len);
    if (result == SeResult::OK) {
        result = rmemReplace_unlocked(slot, record, len);
    }
    if (result == SeResult::OK) {
        journalSettled_ = rmemClear_unlocked(tropic_map::RMEM_SLOT_JOURNAL) == SeResult::OK;
        if (!journalSettled_) {
            LOG_W(TAG, "R-Mem slot %u written, journal erase deferred", slot);
        }
    }
    return result;
}

/**
 * \brief Writes payload to R-memory slot with metadata header.
 *
 * An empty slot is written directly. A slot that holds data is replaced
 * through the journal slot. Refused while the supply cannot carry the write.
 */
SeResult Tropic01Element::rmemWriteWithHeader(uint16_t slot, uint8_t moduleId,
                                              const char* name, uint8_t flags,
                                              const uint8_t* payload, uint16_t payloadLen) {
    if (core::SystemLock::instance().isLocked()) return SeResult::ALARM_MODE;
    if (slot >= RMEM_SLOT_COUNT || slot == tropic_map::RMEM_SLOT_JOURNAL) {
        return SeResult::INVALID_PARAM;
    }
    if (payloadLen > (rmemSlotSize_ - sizeof(RMemHeader))) {
        return SeResult::INVALID_PARAM;
    }
    if (!getPowerManagerInstance()->isWriteSafe()) {
        LOG_W(TAG, "Battery too low - R-Mem slot %u not written", slot);
        return SeResult::ERROR;
    }
    SeResult result = acquireRmem();
    if (result != SeResult::OK) return result;

    uint8_t record[RMEM_SLOT_SIZE_MAX] = {};
    result = rmemRead_unlocked(slot, record, sizeof(record), nullptr);
    const bool occupied = result == SeResult::OK;
    if (occupied || result == SeResult::SLOT_EMPTY) {
        mbedtls_platform_zeroize(record, sizeof(record));
        const uint16_t len = buildRecord(record, slot, moduleId, name, flags, payload, payloadLen);
        result = occupied ? rmemReplaceJournaled_unlocked(slot, record, len)
                          : rmemWrite_unlocked(slot, record, len);
    }
    mbedtls_platform_zeroize(record, sizeof(record));
    releaseBus();
    return result;
}

/**
 * \brief Reads and validates headered R-memory record.
 */
SeResult Tropic01Element::rmemReadWithHeader(uint16_t slot, RMemHeader* headerOut,
                                             uint8_t* payloadOut, uint16_t payloadMax,
                                             uint16_t* payloadLenOut) {
    if (core::SystemLock::instance().isLocked()) return SeResult::ALARM_MODE;
    if (slot >= RMEM_SLOT_COUNT) {
        return SeResult::INVALID_PARAM;
    }
    SeResult result = acquireRmem();
    if (result != SeResult::OK) return result;

    uint8_t buffer[RMEM_SLOT_SIZE_MAX] = {};
    uint16_t actualLen = 0;
    SeResult res = rmemRead_unlocked(slot, buffer, sizeof(buffer), &actualLen);
    if (res != SeResult::OK) {
        result = res;
    } else {
        RMemHeader header = {};
        if (!parseRecord(buffer, actualLen, &header) || header.slot != slot) {
            result = SeResult::ERROR;
        } else if (payloadOut && header.payloadLen > 0 && payloadMax < header.payloadLen) {
            result = SeResult::INVALID_PARAM;
        } else {
            if (headerOut) {
                *headerOut = header;
            }
            if (payloadLenOut) {
                *payloadLenOut = header.payloadLen;
            }
            if (payloadOut && header.payloadLen > 0) {
                memcpy(payloadOut, buffer + sizeof(RMemHeader), header.payloadLen);
            }
            result = SeResult::OK;
        }
    }
    mbedtls_platform_zeroize(buffer, sizeof(buffer));
    releaseBus();
    return result;
}

/**
 * \brief Reads `size` random bytes from the TROPIC01 TRNG in <=255-byte chunks.
 *
 * lt_random_value_get accepts at most 255 bytes per call. Bus must be held and
 * a secure session active.
 * \return LT_OK when the whole buffer was filled, otherwise the failing result.
 */
lt_ret_t Tropic01Element::randomChunked_unlocked(uint8_t* buffer, uint16_t size) {
    uint16_t offset = 0;
    while (offset < size) {
        const uint16_t remaining = size - offset;
        const uint8_t chunk = static_cast<uint8_t>(remaining > 255 ? 255 : remaining);
        lt_ret_t ret = lt_random_value_get(&handle_, buffer + offset, chunk);
        if (ret != LT_OK) {
            return ret;
        }
        offset += chunk;
    }
    return LT_OK;
}

/**
 * \brief Fills buffer with random bytes from TROPIC TRNG with ESP fallback.
 *
 * Always returns true on a non-empty request; a WARN is logged whenever the
 * ESP32 TRNG fallback is taken so the origin is auditable in the log stream.
 * Callers that require hardware-only entropy must use getRandomStrict().
 */
bool Tropic01Element::getRandom(uint8_t* buffer, uint16_t size) {
    if (!buffer || size == 0) {
        return false;
    }
    if (core::SystemLock::instance().isLocked()) {
        LOG_W(TAG, "SystemLock active, ESP32 TRNG fallback (size=%u)", size);
        esp_fill_random(buffer, size);
        return true;
    }
    if (!acquireBus()) {
        LOG_W(TAG, "Bus unavailable, ESP32 TRNG fallback (size=%u)", size);
        esp_fill_random(buffer, size);
        return true;
    }

    const lt_ret_t ret = inSession_unlocked("getRandom", [&] {
        return randomChunked_unlocked(buffer, size);
    });
    if (ret != LT_OK) {
        LOG_W(TAG, "TROPIC01 TRNG failed (%s), ESP32 TRNG fallback (size=%u)",
              lt_ret_verbose(ret), size);
        esp_fill_random(buffer, size);
    }
    releaseBus();
    return true;
}

/**
 * \brief Fills buffer with random bytes from TROPIC TRNG only; no fallback.
 */
bool Tropic01Element::getRandomStrict(uint8_t* buffer, uint16_t size) {
    if (!buffer || size == 0) {
        return false;
    }
    if (core::SystemLock::instance().isLocked()) {
        return false;
    }
    if (!acquireBus()) {
        return false;
    }
    const lt_ret_t ret = inSession_unlocked("getRandomStrict", [&] {
        return randomChunked_unlocked(buffer, size);
    });
    releaseBus();
    return ret == LT_OK;
}

/**
 * \brief Reads chip serial identifier.
 */
bool Tropic01Element::getChipId(uint8_t* serialNum, uint8_t size) {
    if (core::SystemLock::instance().isLocked()) return false;
    if (!serialNum || size < 8) {
        return false;
    }
    if (!acquireBus()) return false;

    struct lt_chip_id_t chipId;
    memset(&chipId, 0, sizeof(chipId));
    const lt_ret_t ret = inSession_unlocked("getChipId", [&] {
        return lt_get_info_chip_id(&handle_, &chipId);
    });
    if (ret == LT_OK) {
        uint8_t copyLen = (size < sizeof(chipId.ser_num)) ? size : sizeof(chipId.ser_num);
        memcpy(serialNum, &chipId.ser_num, copyLen);
    }
    releaseBus();
    return ret == LT_OK;
}

/**
 * \brief Copies the RISC-V and SPECT firmware versions read in init().
 */
bool Tropic01Element::getFwVersion(uint8_t riscvVer[4], uint8_t spectVer[4]) {
    if (!riscvVer || !spectVer || !fwVersionRead_) {
        return false;
    }
    memcpy(riscvVer, riscvFw_, sizeof(riscvFw_));
    memcpy(spectVer, spectFw_, sizeof(spectFw_));
    return true;
}

/** \brief Global singleton instance of TROPIC secure-element implementation. */
static Tropic01Element g_secureElement;

/**
 * \brief Returns the singleton secure element service instance.
 */
ISecureElement* getSecureElementInstance() {
    return &g_secureElement;
}

} // namespace cdc::hal
