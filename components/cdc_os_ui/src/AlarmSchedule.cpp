/**
 * \file
 * \brief Alarm table and scheduling rules (occurrences, catch-up window,
 *        snooze, owner limits, label sanitizing).
 */

#include "cdc_os_ui/AlarmSchedule.h"
#include "cdc_core/Cp437.h"

#include <cstdint>
#include <cstring>

namespace cdc::ui {

namespace {

constexpr int64_t DAY_S = 24 * 60 * 60;
constexpr int64_t HOUR_S = 60 * 60;
constexpr int64_t MINUTE_S = 60;
constexpr uint8_t HOURS_PER_DAY = 24;
constexpr uint8_t MINUTES_PER_HOUR = 60;
constexpr int64_t DAYS_PER_WEEK = 7;
/** \brief Weekday of day 0 of the Unix epoch (1970-01-01, a Thursday). */
constexpr int64_t EPOCH_WEEKDAY = 4;
constexpr uint32_t MAX_ID = INT32_MAX;

int64_t floorDiv(int64_t a, int64_t b) {
    const int64_t q = a / b;
    return (a % b != 0 && a < 0) ? q - 1 : q;
}

uint8_t weekdayOf(int64_t day) {
    return static_cast<uint8_t>(((day + EPOCH_WEEKDAY) % DAYS_PER_WEEK + DAYS_PER_WEEK) % DAYS_PER_WEEK);
}

bool onDay(uint8_t days, int64_t day) {
    return (days & (1u << weekdayOf(day))) != 0;
}

int64_t timeOfDay(const AlarmTime& t) {
    return t.hour * HOUR_S + t.minute * MINUTE_S;
}

/** \brief Latest occurrence of repeating \p t at or before \p now, 0 if none. */
int64_t previousTime(const AlarmTime& t, int64_t now, int32_t tzOffsetS) {
    const int64_t today = floorDiv(now + tzOffsetS, DAY_S);
    for (int64_t d = 0; d <= DAYS_PER_WEEK; ++d) {
        const int64_t day = today - d;
        const int64_t at = day * DAY_S + timeOfDay(t) - tzOffsetS;
        if (at <= now && onDay(t.days, day)) return at;
    }
    return 0;
}

bool snoozeDue(const AlarmEntry& e, int64_t now) {
    return e.snoozeUntil != 0 && e.snoozeUntil <= now && now - e.snoozeUntil < AlarmSchedule::CATCH_UP_S;
}

/** \brief Occurrence of \p e that is due at \p now, 0 if none. */
int64_t dueOccurrence(const AlarmEntry& e, int64_t now, int32_t tzOffsetS) {
    const int64_t at = e.time.days == ALARM_DAYS_ONCE ? e.time.onceAt
                                                      : previousTime(e.time, now, tzOffsetS);
    const bool due = at > e.handledUntil && at <= now && now - at < AlarmSchedule::CATCH_UP_S;
    return due ? at : 0;
}

void copyOwner(const char* owner, char (&out)[ALARM_OWNER_MAX + 1]) {
    std::strncpy(out, owner ? owner : "", ALARM_OWNER_MAX);
    out[ALARM_OWNER_MAX] = '\0';
}

bool ownerMatches(const AlarmEntry& e, const char* owner) {
    return std::strncmp(e.owner, owner ? owner : "", ALARM_OWNER_MAX) == 0;
}

/** \brief Makes \p at the new \p next if it lies after \p now and before \p next. */
void considerNext(int64_t at, int64_t now, int64_t& next) {
    if (at > now && (next == 0 || at < next)) next = at;
}

/** \brief Removes every alarm of \p table for which \p match holds. \return Number removed. */
template <typename Match>
uint8_t removeMatching(AlarmSchedule::Table& table, Match match) {
    uint8_t removed = 0;
    for (AlarmEntry& e : table.entries) {
        if (e.id != 0 && match(e)) {
            e = AlarmEntry{};
            ++removed;
        }
    }
    return removed;
}

} // namespace

bool AlarmSchedule::isValid(const AlarmTime& t, int64_t now) {
    if (t.days == ALARM_DAYS_ONCE) return t.onceAt > now;
    return t.hour < HOURS_PER_DAY && t.minute < MINUTES_PER_HOUR && t.days <= ALARM_DAYS_DAILY;
}

uint32_t AlarmSchedule::add(const char* owner, const AlarmTime& t, const char* label,
                            const AlarmClock& clock) {
    if (!clock.set || !isValid(t, clock.now)) return 0;

    for (AlarmEntry& e : table_.entries) {
        if (e.id != 0) continue;
        e = AlarmEntry{};
        table_.lastId = table_.lastId >= MAX_ID ? 1 : table_.lastId + 1;
        e.id = table_.lastId;
        copyOwner(owner, e.owner);
        e.time = t;
        e.handledUntil = clock.now;
        e.enabled = true;
        sanitizeLabel(label, e.label);
        return e.id;
    }
    return 0;
}

bool AlarmSchedule::edit(uint32_t id, const AlarmTime& t, const char* label,
                         const AlarmClock& clock) {
    AlarmEntry* e = findMutable(id);
    if (!clock.set || !e || !isValid(t, clock.now)) return false;
    e->time = t;
    e->handledUntil = clock.now;
    e->snoozeUntil = 0;
    e->enabled = true;
    sanitizeLabel(label, e->label);
    return true;
}

bool AlarmSchedule::remove(const char* owner, uint32_t id) {
    AlarmEntry* e = findMutable(id);
    if (!e || (owner && !ownerMatches(*e, owner))) return false;
    *e = AlarmEntry{};
    return true;
}

uint8_t AlarmSchedule::removeOwner(const char* owner) {
    if (!owner || owner[0] == '\0') return 0;
    return removeMatching(table_, [owner](const AlarmEntry& e) { return ownerMatches(e, owner); });
}

uint8_t AlarmSchedule::removeAll() {
    return removeMatching(table_, [](const AlarmEntry&) { return true; });
}

bool AlarmSchedule::setEnabled(uint32_t id, bool enabled, const AlarmClock& clock) {
    AlarmEntry* e = findMutable(id);
    if (!e || (enabled && (!clock.set || !isValid(e->time, clock.now)))) return false;
    if (enabled && !e->enabled) e->handledUntil = clock.now;
    if (!enabled) e->snoozeUntil = 0;
    e->enabled = enabled;
    return true;
}

const AlarmEntry* AlarmSchedule::find(uint32_t id) const {
    if (id == 0) return nullptr;
    for (const AlarmEntry& e : table_.entries) {
        if (e.id == id) return &e;
    }
    return nullptr;
}

AlarmEntry* AlarmSchedule::findMutable(uint32_t id) {
    return const_cast<AlarmEntry*>(find(id));
}

bool AlarmSchedule::isFull() const {
    for (const AlarmEntry& e : table_.entries) {
        if (e.id == 0) return false;
    }
    return true;
}

int AlarmSchedule::dueIndex(const AlarmClock& clock) const {
    if (!clock.set) return -1;
    for (int i = 0; i < CAPACITY; ++i) {
        const AlarmEntry& e = table_.entries[i];
        if (e.id == 0 || !e.enabled) continue;
        if (snoozeDue(e, clock.now) || dueOccurrence(e, clock.now, clock.tzOffsetS) != 0) return i;
    }
    return -1;
}

bool AlarmSchedule::isDue(const AlarmClock& clock) const {
    return dueIndex(clock) >= 0;
}

const AlarmEntry* AlarmSchedule::fire(const AlarmClock& clock) {
    const int i = dueIndex(clock);
    if (i < 0) return nullptr;
    AlarmEntry& e = table_.entries[i];
    if (snoozeDue(e, clock.now)) {
        e.snoozeUntil = 0;
    } else {
        e.handledUntil = dueOccurrence(e, clock.now, clock.tzOffsetS);
    }
    return &e;
}

void AlarmSchedule::snooze(uint32_t id, int64_t now) {
    if (AlarmEntry* e = findMutable(id)) e->snoozeUntil = now + SNOOZE_S;
}

void AlarmSchedule::finish(uint32_t id) {
    AlarmEntry* e = findMutable(id);
    if (!e || e->time.days != ALARM_DAYS_ONCE) return;
    if (isPlugin(*e)) {
        *e = AlarmEntry{};
    } else {
        e->enabled = false;
    }
}

uint8_t AlarmSchedule::finishExpired(const AlarmClock& clock, uint32_t ringingId) {
    if (!clock.set) return 0;
    auto passed = [&clock](int64_t at) { return clock.now - at >= CATCH_UP_S; };
    uint8_t finished = 0;
    for (AlarmEntry& e : table_.entries) {
        if (e.id == 0 || e.id == ringingId || !e.enabled || e.time.days != ALARM_DAYS_ONCE) continue;
        if (!passed(e.time.onceAt) || (e.snoozeUntil != 0 && !passed(e.snoozeUntil))) continue;
        finish(e.id);
        ++finished;
    }
    return finished;
}

int64_t AlarmSchedule::nextEvent(const AlarmEntry& e, const AlarmClock& clock) {
    if (!clock.set || e.id == 0 || !e.enabled) return 0;
    int64_t next = 0;
    considerNext(e.snoozeUntil, clock.now, next);
    if (e.time.days == ALARM_DAYS_ONCE) {
        if (e.time.onceAt > e.handledUntil) considerNext(e.time.onceAt, clock.now, next);
    } else {
        considerNext(nextTime(e.time.hour, e.time.minute, e.time.days, clock.now, clock.tzOffsetS),
                     clock.now, next);
    }
    return next;
}

int64_t AlarmSchedule::nextEvent(const AlarmClock& clock) const {
    int64_t next = 0;
    for (const AlarmEntry& e : table_.entries) {
        considerNext(nextEvent(e, clock), clock.now, next);
    }
    return next;
}

int64_t AlarmSchedule::nextTime(uint8_t hour, uint8_t minute, uint8_t days, int64_t now,
                                int32_t tzOffsetS) {
    AlarmTime t;
    t.hour = hour;
    t.minute = minute;
    const int64_t today = floorDiv(now + tzOffsetS, DAY_S);
    for (int64_t d = 0; d <= DAYS_PER_WEEK; ++d) {
        const int64_t day = today + d;
        const int64_t at = day * DAY_S + timeOfDay(t) - tzOffsetS;
        if (at > now && onDay(days, day)) return at;
    }
    return 0;
}

void AlarmSchedule::localHourMinute(int64_t t, int32_t tzOffsetS, uint8_t& hour, uint8_t& minute) {
    const int64_t local = t + tzOffsetS;
    const int64_t secondOfDay = local - floorDiv(local, DAY_S) * DAY_S;
    hour = static_cast<uint8_t>(secondOfDay / HOUR_S);
    minute = static_cast<uint8_t>((secondOfDay % HOUR_S) / MINUTE_S);
}

void AlarmSchedule::sanitizeLabel(const char* utf8, char (&out)[ALARM_LABEL_MAX + 1]) {
    core::cp437::displaySafe(utf8, out, sizeof(out));
}

} // namespace cdc::ui
