#pragma once

#include "cdc_os_ui/AlarmSchedule.h"
#include "cdc_core/Raii.h"

#include <freertos/FreeRTOS.h>
#include <freertos/semphr.h>
#include <cstdint>
#include <optional>
#include <utility>

namespace cdc::hal {
class IRtc;
class ISleepController;
}

namespace cdc::ui {

/**
 * \brief Stored alarms and the ringing alarm.
 *
 * Owns the alarm table (in PSRAM; NVS namespace "alarm", one blob) and rings
 * due alarms: the frontlight blinks at full brightness and the alarm view shows
 * over every view, the lock screen included. While an exclusive owner holds the
 * view stack the frontlight blinks and the view follows once the owner releases
 * it. Removing or disabling the ringing alarm ends its ring at once, without
 * snoozing or finishing it. Without a set clock no alarm rings and none can be
 * added, edited or enabled. Without the table (allocation failed) there are no alarms. The data
 * functions are safe from any task; poll() runs on the main task. ViewStack is
 * never called with the internal mutex held.
 */
class AlarmService {
public:
    /** \brief Ringing without a reaction ends after this time. */
    static constexpr uint32_t RING_TIMEOUT_MS = 5 * 60 * 1000;
    static_assert(RING_TIMEOUT_MS / 1000 < AlarmSchedule::CATCH_UP_S,
                  "an alarm that falls due while another rings must still be due when that one ends");
    /** \brief Half period of the frontlight blinking. */
    static constexpr uint32_t BLINK_HALF_PERIOD_MS = 250;

    static AlarmService& instance();

    /** \brief Loads the stored alarms; call once before any other function. */
    void init(hal::IRtc* rtc, hal::ISleepController* sleep);

    /**
     * \brief Main-task tick: rings a due alarm, blinks the frontlight, shows
     *        the alarm view and sets the sleep wakeup time to the next alarm.
     * \param nowMs Monotonic milliseconds.
     */
    void poll(uint32_t nowMs);

    /** \brief Whether an alarm is due and not yet ringing. */
    bool isDue() const;

    /** \brief Whether an alarm rings. */
    bool isRinging() const;

    /** \brief Stops the ringing alarm (Y, long N, timeout). */
    void stop();

    /** \brief Stops the ringing alarm and rings it again in AlarmSchedule::SNOOZE_S. */
    void snooze();

    /** \brief Whether the clock is set, the condition to ring, add, edit or
     *         enable an alarm. */
    bool isClockSet() const;

    /** \brief Current wall clock as the scheduler sees it. */
    AlarmClock clock() const;

    /** \brief Time of a user alarm at local \p hour:\p minute: the next such
     *         time for a one-shot alarm (\p days == ALARM_DAYS_ONCE). */
    AlarmTime userTime(uint8_t hour, uint8_t minute, uint8_t days) const;

    /** \brief Local hour and minute at which alarm \p e rings. */
    void localTime(const AlarmEntry& e, uint8_t& hour, uint8_t& minute) const;

    /** \brief See AlarmSchedule::isValid() at the current time. */
    bool isValid(const AlarmTime& t) const;

    /** \brief See AlarmSchedule::add(); stores the table. */
    uint32_t add(const char* owner, const AlarmTime& t, const char* label);

    /** \brief See AlarmSchedule::edit(); stores the table. */
    bool edit(uint32_t id, const AlarmTime& t, const char* label);

    /** \brief See AlarmSchedule::remove(); stores the table. */
    bool remove(const char* owner, uint32_t id);

    /** \brief See AlarmSchedule::removeOwner(); stores the table. */
    uint8_t removeOwner(const char* owner);

    /** \brief See AlarmSchedule::removeAll(); stores the table once. */
    uint8_t removeAll();

    /** \brief See AlarmSchedule::setEnabled(); stores the table. */
    bool setEnabled(uint32_t id, bool enabled);

    /**
     * \brief Copies alarms in table order.
     * \param owner Plugin id whose alarms are copied, nullptr for all alarms.
     * \return Number copied, at most \p max.
     */
    uint8_t list(AlarmEntry* out, uint8_t max, const char* owner) const;

    /** \brief Copies alarm \p id to \p out. \return false if it does not exist. */
    bool find(uint32_t id, AlarmEntry& out) const;

    /** \brief Unix time of the next ring of any alarm, 0 if none rings or the clock is not set. */
    int64_t nextRing() const;

private:
    AlarmService() = default;

    int64_t now() const;
    int32_t tzOffsetS() const;
    void save() const;
    /** \brief How a ring ends: the alarm is done, snoozed, or was removed or
     *         disabled while it rang. */
    enum class RingEnd : uint8_t { STOP, SNOOZE, DROP };

    void startRing(const AlarmEntry& e, uint32_t nowMs);
    void endRing(RingEnd how, uint32_t onlyId = 0);
    uint32_t orphanedRing() const;
    template <typename Change>
    auto applyChange(Change change) -> decltype(change(std::declval<AlarmSchedule&>()));
    bool viewOnStack() const;

    hal::IRtc* rtc_ = nullptr;
    hal::ISleepController* sleep_ = nullptr;
    SemaphoreHandle_t mutex_ = nullptr;
    core::PsramUniquePtr<AlarmSchedule::Table> table_;
    std::optional<AlarmSchedule> schedule_;
    bool ringing_ = false;
    uint32_t ringingId_ = 0;
    uint32_t ringStartMs_ = 0;
    bool lightOn_ = false;
};

} // namespace cdc::ui
