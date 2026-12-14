#pragma once

#include <cstddef>
#include <cstdint>

namespace cdc::ui {

/** \brief Weekday mask of a repeating alarm: bit n is weekday n of struct tm
 *         (0 = Sunday). 0 marks a one-shot alarm. */
constexpr uint8_t ALARM_DAYS_ONCE = 0x00;
constexpr uint8_t ALARM_DAYS_DAILY = 0x7F;
constexpr uint8_t ALARM_DAYS_WORKDAYS = 0x3E;  ///< Monday to Friday
constexpr uint8_t ALARM_DAYS_WEEKEND = 0x41;   ///< Saturday and Sunday

/** \brief Longest alarm label in CP437 characters. */
constexpr size_t ALARM_LABEL_MAX = 32;
/** \brief Longest owner (plugin id) in characters. */
constexpr size_t ALARM_OWNER_MAX = 32;

/** \brief When an alarm rings. */
struct AlarmTime {
    int64_t onceAt = 0;   ///< Unix time of a one-shot alarm (days == ALARM_DAYS_ONCE)
    uint8_t hour = 0;     ///< Local hour of a repeating alarm, 0-23
    uint8_t minute = 0;   ///< Local minute of a repeating alarm, 0-59
    uint8_t days = ALARM_DAYS_ONCE;
};

/** \brief Wall clock as the scheduler sees it. */
struct AlarmClock {
    int64_t now = 0;        ///< Unix seconds
    int32_t tzOffsetS = 0;  ///< Local time minus UTC, seconds
    bool set = false;       ///< Clock set; no alarm rings otherwise
};

/** \brief One stored alarm. A slot with id 0 is free. */
struct AlarmEntry {
    AlarmTime time;
    int64_t handledUntil;  ///< Occurrences at or before this Unix time do not ring
    int64_t snoozeUntil;   ///< Unix time of a pending snooze, 0 if none
    uint32_t id;
    bool enabled;
    char label[ALARM_LABEL_MAX + 1];  ///< Printable CP437
    char owner[ALARM_OWNER_MAX + 1];  ///< Plugin id, empty for an alarm of the user
};

/**
 * \brief Alarm table and its scheduling rules, free of platform code.
 *
 * Times are Unix seconds; local time is Unix time plus a fixed timezone
 * offset. An alarm rings once per occurrence: it is due while
 * `occurrence <= now < occurrence + CATCH_UP_S`; older occurrences are
 * missed. Adding, editing and enabling an alarm count every occurrence up to
 * that moment as handled. While the clock is not set no alarm can be added,
 * edited or enabled, none is due and no event is next. The user and all
 * plugins share CAPACITY alarms. The table is owned by the caller, which also
 * serialises access.
 */
class AlarmSchedule {
public:
    static constexpr uint8_t CAPACITY = 64;  ///< Alarms of the user and all plugins together
    static constexpr int64_t SNOOZE_S = 5 * 60;
    static constexpr int64_t CATCH_UP_S = 10 * 60;

    /** \brief Whole persistent state, stored as one blob. */
    struct Table {
        uint32_t lastId;
        AlarmEntry entries[CAPACITY];
    };

    /** \brief Schedules the alarms in \p table, which must outlive it. */
    explicit AlarmSchedule(Table& table) : table_(table) {}

    Table& table() { return table_; }
    const Table& table() const { return table_; }

    /** \brief Whether \p t is a valid time: hour, minute and weekday mask in
     *         range, a one-shot time after \p now. */
    static bool isValid(const AlarmTime& t, int64_t now);

    /**
     * \brief Adds an enabled alarm.
     * \param owner Plugin id, nullptr or empty for the user.
     * \param label UTF-8, sanitized by sanitizeLabel(); nullptr for none.
     * \return New id, 0 if the clock is not set, \p t is invalid or the
     *         table is full.
     */
    uint32_t add(const char* owner, const AlarmTime& t, const char* label, const AlarmClock& clock);

    /** \brief Replaces time and label of alarm \p id and enables it.
     *  \return false if the clock is not set, the alarm does not exist or \p t
     *          is invalid. */
    bool edit(uint32_t id, const AlarmTime& t, const char* label, const AlarmClock& clock);

    /** \brief Removes alarm \p id if \p owner owns it; nullptr matches every owner. */
    bool remove(const char* owner, uint32_t id);

    /** \brief Removes every alarm of plugin \p owner. \return Number removed. */
    uint8_t removeOwner(const char* owner);

    /** \brief Removes every alarm of the user and of all plugins. \return Number removed. */
    uint8_t removeAll();

    /** \brief Enables or disables alarm \p id; disabling drops a snooze.
     *  \return false if the alarm does not exist, or for enabling while the
     *          clock is not set or a one-shot alarm whose time has passed. */
    bool setEnabled(uint32_t id, bool enabled, const AlarmClock& clock);

    /** \brief Alarm \p id, nullptr if none. */
    const AlarmEntry* find(uint32_t id) const;

    /** \brief Whether all CAPACITY slots are taken. */
    bool isFull() const;

    /** \brief Whether an alarm is due. */
    bool isDue(const AlarmClock& clock) const;

    /** \brief Marks the first due alarm as rung. \return It, nullptr if none is due. */
    const AlarmEntry* fire(const AlarmClock& clock);

    /** \brief Rings alarm \p id again SNOOZE_S after \p now. */
    void snooze(uint32_t id, int64_t now);

    /** \brief Ends a rung alarm: a one-shot alarm of the user is disabled, one
     *         of a plugin removed; a repeating alarm stays. */
    void finish(uint32_t id);

    /** \brief Finishes every enabled one-shot alarm, except \p ringingId, that
     *         can no longer ring: its time and any snooze lie at least
     *         CATCH_UP_S in the past. Nothing happens while the clock is not set.
     *  \return Number of alarms finished. */
    uint8_t finishExpired(const AlarmClock& clock, uint32_t ringingId);

    /** \brief Earliest occurrence or snooze after the current time, 0 if none. */
    int64_t nextEvent(const AlarmClock& clock) const;

    /** \brief Earliest occurrence or snooze of alarm \p e after the current
     *         time, 0 if none or \p e is disabled. */
    static int64_t nextEvent(const AlarmEntry& e, const AlarmClock& clock);

    /** \brief First time after \p now at local \p hour:\p minute on a day of
     *         \p days. \return 0 if \p days is empty. */
    static int64_t nextTime(uint8_t hour, uint8_t minute, uint8_t days, int64_t now,
                            int32_t tzOffsetS);

    /** \brief Local hour and minute of Unix time \p t. */
    static void localHourMinute(int64_t t, int32_t tzOffsetS, uint8_t& hour, uint8_t& minute);

    /** \brief Converts UTF-8 \p utf8 to CP437, drops control characters and
     *         cuts it to ALARM_LABEL_MAX characters. */
    static void sanitizeLabel(const char* utf8, char (&out)[ALARM_LABEL_MAX + 1]);

private:
    AlarmEntry* findMutable(uint32_t id);
    int dueIndex(const AlarmClock& clock) const;
    static bool isPlugin(const AlarmEntry& e) { return e.owner[0] != '\0'; }

    Table& table_;
};

} // namespace cdc::ui
