#pragma once

#include <atomic>
#include <cstddef>
#include <cstdint>

#include "esp_err.h"

namespace cdc::core {

/**
 * \brief Reason the system entered lockdown.
 */
enum class LockdownReason : uint8_t {
    NONE = 0,
    TR01_ALARM_MODE,    /**< TROPIC01 reported ALARM bit (tamper/protocol violation). */
    TR01_UNREACHABLE,   /**< TROPIC01 not reachable: no SPI device, bus unavailable, or chip busy on every session attempt. */
    TR01_INIT_FAILED,   /**< TROPIC01 could not be initialized, or every session attempt failed. */
    NVS_UNREADABLE,     /**< NVS cannot be initialized, read or wiped at boot. */
    BOOT_STEP_FAILED,   /**< A boot step the stored data depends on failed; the detail names it. */
};

/** \brief Detail buffer of a stored lockdown, terminator included. */
inline constexpr size_t kLockdownDetailLen = 48;

/** \brief Lockdown stored in NVS by the shutdown sequence. */
struct LockdownRecord {
    LockdownReason reason;
    char detail[kLockdownDetailLen]; /**< Empty when none was given; truncated. */
};

/**
 * \brief Global lockdown latch.
 *
 * Any task may call \ref triggerLockdown to mark the system as compromised.
 * The lockdown is monotonic: once set it cannot be cleared except by a power
 * cycle / hard reset.
 *
 * Boot calls \ref enforceIfLocked once hardware and display are up, the main
 * loop at the top of every iteration. The shutdown sequence stores reason and
 * detail in NVS (one write, read back with \ref readLastLockdown), runs the
 * optional UI handler (drawn from main context), then calls
 * \c esp_deep_sleep_start with no wake source enabled. Other tasks check
 * \ref isLocked to fail-fast their own operations.
 */
class SystemLock {
public:
    /** \brief UI handler invoked from main context just before deep sleep. */
    using ShutdownHandler = void (*)(LockdownReason reason, const char* detail);

    static SystemLock& instance();

    /** \brief Returns a short English description of \p reason. */
    static const char* reasonText(LockdownReason reason);

    /**
     * \brief Reads the lockdown stored by the last shutdown sequence.
     * \param out Receives the record on success.
     * \return \c ESP_OK, \c ESP_ERR_NVS_NOT_FOUND when no lockdown was stored
     *         since the last NVS wipe, or another NVS error.
     */
    static esp_err_t readLastLockdown(LockdownRecord* out);

    /** \brief Returns true once a lockdown has been latched. */
    bool isLocked() const { return locked_.load(std::memory_order_acquire); }

    /** \brief Reason captured at the first \ref triggerLockdown call. */
    LockdownReason getReason() const { return reason_.load(std::memory_order_acquire); }

    /**
     * \brief Returns the optional detail string captured at the first
     *        \ref triggerLockdown call, or \c nullptr if none was provided.
     *        Caller must ensure pointed-to memory has static lifetime.
     */
    const char* getDetail() const { return detail_.load(std::memory_order_acquire); }

    /**
     * \brief Latches the lockdown flag. Idempotent. Task context only (it
     *        logs).
     * \param reason Reason to record; ignored if already locked.
     * \param detail Optional pointer to a string literal with static lifetime
     *               describing the specific failure (for example
     *               `lt_ret_verbose(ret)` or `"PSA crypto init failed"`).
     */
    void triggerLockdown(LockdownReason reason, const char* detail = nullptr);

    /**
     * \brief Installs an optional UI handler invoked just before deep sleep.
     *        Must be set from main task before main loop starts polling.
     * \param handler Function pointer, or nullptr to clear.
     */
    void setShutdownHandler(ShutdownHandler handler);

    /**
     * \brief If locked, runs the shutdown sequence and never returns.
     *        Otherwise returns immediately. Call from the main task only.
     */
    void enforceIfLocked();

private:
    SystemLock() = default;
    [[noreturn]] void performShutdown();
    static void storeRecord(LockdownReason reason, const char* detail);

    std::atomic<bool> locked_{false};
    std::atomic<LockdownReason> reason_{LockdownReason::NONE};
    std::atomic<const char*> detail_{nullptr};
    std::atomic<ShutdownHandler> handler_{nullptr};
};

} // namespace cdc::core
