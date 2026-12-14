#pragma once

#include <atomic>
#include <cstdint>

namespace cdc::core {

/**
 * \brief "Keep unlocked" mode of the USB credential applets.
 *
 * While the mode is active, usb_applets_locked() reports the applets unlocked
 * even though the badge itself is locked. The mode starts only while a USB host
 * has enumerated the badge and ends on end() (USB disconnect, bus suspend,
 * manual lock) or once its time limit has passed. It is held in RAM only, so a
 * restart ends it.
 *
 * activate() and tick() run on the main task; end() and isActive() are safe
 * from any task.
 */
class UsbKeepUnlocked {
public:
    /** \brief Time limit value that never ends the mode. */
    static constexpr uint16_t LIMIT_NONE = 0;
    /** \brief Time limit preset, in minutes. */
    static constexpr uint16_t LIMIT_DEFAULT_MIN = 60;
    /** \brief Largest settable time limit, in minutes. */
    static constexpr uint16_t LIMIT_MAX_MIN = 480;
    /** \brief Granularity of the time limit setting, in minutes. */
    static constexpr uint16_t LIMIT_STEP_MIN = 15;

    static UsbKeepUnlocked& instance();

    /**
     * \brief Starts the mode, or restarts its time limit while it is active.
     * \param hostEnumerated Whether a USB host has enumerated the badge and the
     *        bus is not suspended; without one the mode is not started.
     * \param nowMs Current monotonic time in milliseconds.
     * \param limitMin Time limit in minutes, LIMIT_NONE for no limit.
     * \return `true` if the mode was started; `false` without a host, in
     *         which case an active mode is left as it is.
     */
    bool activate(bool hostEnumerated, uint32_t nowMs, uint16_t limitMin);

    /** \brief Ends the mode. No effect while it is not active. */
    void end() { active_.store(false, std::memory_order_release); }

    /**
     * \brief Ends the mode once its time limit has passed.
     * \param nowMs Current monotonic time in milliseconds.
     */
    void tick(uint32_t nowMs);

    /** \brief Returns whether the mode is active. */
    bool isActive() const { return active_.load(std::memory_order_acquire); }

private:
    std::atomic<bool> active_{false};
    uint32_t startMs_ = 0;
    uint32_t limitMs_ = 0;
};

} // namespace cdc::core
