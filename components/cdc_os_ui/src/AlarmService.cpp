/**
 * \file
 * \brief Stored alarms, ringing (frontlight blinking, alarm view) and the
 *        sleep wakeup time of the next alarm.
 */

#include "cdc_os_ui/AlarmService.h"
#include "cdc_os_ui/views/AlarmView.h"
#include "cdc_ui/ViewStack.h"
#include "cdc_core/Raii.h"
#include "cdc_hal/IDisplay.h"
#include "cdc_hal/IRtc.h"
#include "cdc_hal/ISleepController.h"
#include "cdc_log.h"
#include "nvs.h"

#include <cstdio>
#include <new>
#include <cstring>

static const char* TAG = "Alarm";

namespace cdc::ui {

namespace {

constexpr const char* NVS_NAMESPACE = "alarm";
constexpr const char* NVS_KEY_TABLE = "table";
constexpr int32_t SECONDS_PER_HOUR = 60 * 60;

/** \brief View of the ringing alarm. */
AlarmView s_view;

} // namespace

AlarmService& AlarmService::instance() {
    static AlarmService s_instance;
    return s_instance;
}

void AlarmService::init(hal::IRtc* rtc, hal::ISleepController* sleep) {
    rtc_ = rtc;
    sleep_ = sleep;
    if (!mutex_) mutex_ = xSemaphoreCreateMutex();
    s_view.setActions([] { instance().stop(); }, [] { instance().snooze(); });

    core::MutexGuard guard(mutex_);
    if (schedule_) return;
    table_ = core::psramAlloc<AlarmSchedule::Table>(1);
    if (!table_) {
        LOG_E(TAG, "No memory for the alarm table, alarms disabled");
        return;
    }
    AlarmSchedule::Table* table = new (table_.get()) AlarmSchedule::Table{};
    schedule_.emplace(*table);

    core::NvsScope nvs(NVS_NAMESPACE, NVS_READONLY);
    if (!nvs) return;
    size_t len = sizeof(*table);
    const esp_err_t err = nvs_get_blob(nvs, NVS_KEY_TABLE, table, &len);
    if (err != ESP_OK || len != sizeof(*table)) {
        if (err != ESP_ERR_NVS_NOT_FOUND) LOG_W(TAG, "Alarm table not loaded: %s", esp_err_to_name(err));
        new (table) AlarmSchedule::Table{};
    }
}

int64_t AlarmService::now() const {
    return rtc_ ? static_cast<int64_t>(rtc_->getTimestamp()) : 0;
}

int32_t AlarmService::tzOffsetS() const {
    return rtc_ ? rtc_->getTimezoneOffset() * SECONDS_PER_HOUR : 0;
}

bool AlarmService::isClockSet() const {
    return rtc_ && rtc_->isTimeSet();
}

AlarmClock AlarmService::clock() const {
    AlarmClock c;
    c.now = now();
    c.tzOffsetS = tzOffsetS();
    c.set = isClockSet();
    return c;
}

/**
 * \brief Stores the table. Caller holds the mutex.
 */
void AlarmService::save() const {
    core::NvsScope nvs(NVS_NAMESPACE, NVS_READWRITE);
    esp_err_t err = nvs.status();
    if (err == ESP_OK) err = nvs_set_blob(nvs, NVS_KEY_TABLE, &schedule_->table(), sizeof(schedule_->table()));
    if (err == ESP_OK) err = nvs.commit();
    if (err != ESP_OK) LOG_E(TAG, "Alarm table not stored: %s", esp_err_to_name(err));
}

void AlarmService::poll(uint32_t nowMs) {
    bool showView = false;
    bool timedOut = false;
    {
        core::MutexGuard guard(mutex_);
        if (!schedule_) return;
        const AlarmClock c = clock();
        if (!ringing_) {
            if (const AlarmEntry* e = schedule_->fire(c)) {
                startRing(*e, nowMs);
                save();
            }
        }
        if (schedule_->finishExpired(c, ringing_ ? ringingId_ : 0) > 0) save();
        if (sleep_) sleep_->setWakeupTime(static_cast<time_t>(schedule_->nextEvent(c)));

        if (ringing_) {
            const uint32_t elapsed = nowMs - ringStartMs_;
            timedOut = elapsed >= RING_TIMEOUT_MS;
            const bool on = (elapsed / BLINK_HALF_PERIOD_MS) % 2 == 0;
            if (!timedOut && on != lightOn_) {
                hal::alertBacklight(on);
                lightOn_ = on;
            }
        }
        showView = ringing_ && !timedOut;
    }

    if (timedOut) {
        endRing(RingEnd::STOP);
        return;
    }
    auto& stack = ViewStack::instance();
    if (showView && !stack.exclusiveOwner() && !viewOnStack()) {
        (void)stack.pushPrompt(&s_view);
    }
}

/**
 * \brief Starts ringing alarm \p e. Caller holds the mutex.
 */
void AlarmService::startRing(const AlarmEntry& e, uint32_t nowMs) {
    ringing_ = true;
    ringingId_ = e.id;
    ringStartMs_ = nowMs;
    lightOn_ = false;

    uint8_t hour = 0;
    uint8_t minute = 0;
    localTime(e, hour, minute);
    char hhmm[sizeof("255:255")];
    snprintf(hhmm, sizeof(hhmm), "%02u:%02u", hour, minute);
    s_view.setAlarm(hhmm, e.label);
    LOG_I(TAG, "Alarm %lu rings", static_cast<unsigned long>(e.id));
}

/**
 * \brief Ends the ringing alarm, restores the frontlight and removes the view.
 * \param how STOP finishes the alarm, SNOOZE rings it again after the snooze
 *        time, DROP leaves the table as it is.
 * \param onlyId Nonzero: end only the ring of this alarm, otherwise do
 *        nothing. Zero: remove the view also when no alarm rings.
 */
void AlarmService::endRing(RingEnd how, uint32_t onlyId) {
    {
        core::MutexGuard guard(mutex_);
        if (onlyId != 0 && (!ringing_ || ringingId_ != onlyId)) return;
        if (ringing_) {
            ringing_ = false;
            if (how == RingEnd::SNOOZE) {
                schedule_->snooze(ringingId_, now());
                save();
            } else if (how == RingEnd::STOP) {
                schedule_->finish(ringingId_);
                save();
            }
            hal::restoreBacklight();
        }
    }
    ViewStack::instance().remove(&s_view);
}

/**
 * \brief Id of the ringing alarm once it no longer exists or is disabled,
 *        0 otherwise. Caller holds the mutex.
 */
uint32_t AlarmService::orphanedRing() const {
    if (!ringing_) return 0;
    const AlarmEntry* e = schedule_->find(ringingId_);
    return (e && e->enabled) ? 0 : ringingId_;
}

/**
 * \brief Runs \p change on the schedule under the mutex, stores the table when
 *        it returns nonzero and then ends the ring of an alarm the change
 *        removed or disabled.
 * \return The result of \p change, zero without a table.
 */
template <typename Change>
auto AlarmService::applyChange(Change change) -> decltype(change(std::declval<AlarmSchedule&>())) {
    decltype(change(std::declval<AlarmSchedule&>())) result{};
    uint32_t orphan = 0;
    {
        core::MutexGuard guard(mutex_);
        if (!schedule_) return result;
        result = change(*schedule_);
        if (result) {
            save();
            orphan = orphanedRing();
        }
    }
    if (orphan != 0) endRing(RingEnd::DROP, orphan);
    return result;
}

void AlarmService::stop() {
    endRing(RingEnd::STOP);
}

void AlarmService::snooze() {
    endRing(RingEnd::SNOOZE);
}

bool AlarmService::viewOnStack() const {
    auto& stack = ViewStack::instance();
    for (uint8_t i = 0; i < stack.depth(); ++i) {
        if (stack.at(i) == &s_view) return true;
    }
    return false;
}

bool AlarmService::isDue() const {
    core::MutexGuard guard(mutex_);
    return schedule_ && !ringing_ && schedule_->isDue(clock());
}

bool AlarmService::isRinging() const {
    core::MutexGuard guard(mutex_);
    return ringing_;
}

AlarmTime AlarmService::userTime(uint8_t hour, uint8_t minute, uint8_t days) const {
    AlarmTime t;
    t.hour = hour;
    t.minute = minute;
    t.days = days;
    if (days == ALARM_DAYS_ONCE) {
        t.onceAt = AlarmSchedule::nextTime(hour, minute, ALARM_DAYS_DAILY, now(), tzOffsetS());
    }
    return t;
}

void AlarmService::localTime(const AlarmEntry& e, uint8_t& hour, uint8_t& minute) const {
    if (e.time.days == ALARM_DAYS_ONCE) {
        AlarmSchedule::localHourMinute(e.time.onceAt, tzOffsetS(), hour, minute);
    } else {
        hour = e.time.hour;
        minute = e.time.minute;
    }
}

bool AlarmService::isValid(const AlarmTime& t) const {
    return AlarmSchedule::isValid(t, now());
}

uint32_t AlarmService::add(const char* owner, const AlarmTime& t, const char* label) {
    core::MutexGuard guard(mutex_);
    if (!schedule_) return 0;
    const uint32_t id = schedule_->add(owner, t, label, clock());
    if (id != 0) save();
    return id;
}

bool AlarmService::edit(uint32_t id, const AlarmTime& t, const char* label) {
    core::MutexGuard guard(mutex_);
    const bool ok = schedule_ && schedule_->edit(id, t, label, clock());
    if (ok) save();
    return ok;
}

bool AlarmService::remove(const char* owner, uint32_t id) {
    return applyChange([&](AlarmSchedule& s) { return s.remove(owner, id); });
}

uint8_t AlarmService::removeOwner(const char* owner) {
    return applyChange([&](AlarmSchedule& s) { return s.removeOwner(owner); });
}

uint8_t AlarmService::removeAll() {
    return applyChange([](AlarmSchedule& s) { return s.removeAll(); });
}

bool AlarmService::setEnabled(uint32_t id, bool enabled) {
    return applyChange([&](AlarmSchedule& s) { return s.setEnabled(id, enabled, clock()); });
}

uint8_t AlarmService::list(AlarmEntry* out, uint8_t max, const char* owner) const {
    core::MutexGuard guard(mutex_);
    uint8_t n = 0;
    if (!schedule_) return 0;
    for (const AlarmEntry& e : schedule_->table().entries) {
        if (n >= max) break;
        if (e.id == 0) continue;
        if (owner && std::strncmp(e.owner, owner, ALARM_OWNER_MAX) != 0) continue;
        out[n++] = e;
    }
    return n;
}

bool AlarmService::find(uint32_t id, AlarmEntry& out) const {
    core::MutexGuard guard(mutex_);
    const AlarmEntry* e = schedule_ ? schedule_->find(id) : nullptr;
    if (e) out = *e;
    return e != nullptr;
}

int64_t AlarmService::nextRing() const {
    core::MutexGuard guard(mutex_);
    const AlarmClock c = clock();
    return schedule_ && c.set ? schedule_->nextEvent(c) : 0;
}

} // namespace cdc::ui
