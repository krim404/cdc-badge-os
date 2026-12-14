/**
 * \file
 * \brief Alarms menu: list of all alarms, adding, editing, enabling and
 *        deleting.
 *
 * Adding and editing run time (TimeInputView), repeat (one-shot, daily,
 * Monday to Friday, weekend, custom days from a checkbox list) and an
 * optional label (T9). Alarms of plugins can only be enabled, disabled and
 * deleted here. "Delete all" at the end of a non-empty list deletes every
 * alarm, those of plugins included. The `ALARM` serial command offers the
 * same functions, adding alarms of the user only, and stops or snoozes the
 * ringing alarm.
 */

#include "AppUiInternal.h"
#include "cdc_os_ui/AlarmCommandSyntax.h"
#include "cdc_os_ui/AlarmService.h"
#include "cdc_core/Cp437.h"
#include "cdc_core/Raii.h"
#include "cdc_views/TimeInputView.h"
#include "plugin_manager/CmdReply.h"
#include "plugin_manager/PluginManager.h"
#include "serial_cmd/Console.h"
#include "serial_cmd/ICommandRegistry.h"
#include "serial_cmd/SubCommand.h"

#include <cstdint>
#include <cstdio>
#include <cstring>
#include <ctime>
#include <new>
#include <string>

namespace cdc::ui {

namespace {

constexpr uint8_t DAYS_PER_WEEK = 7;
/** \brief Weekdays (bit numbers of the day mask) in display order, Monday first. */
constexpr uint8_t DAY_ORDER[DAYS_PER_WEEK] = {1, 2, 3, 4, 5, 6, 0};
/** \brief Short day names, indexed by weekday (0 = Sunday). */
constexpr const char* DAY_KEYS[DAYS_PER_WEEK] = {
    "core.day_sun", "core.day_mon", "core.day_tue", "core.day_wed",
    "core.day_thu", "core.day_fri", "core.day_sat",
};

constexpr uint8_t LIST_ROWS = AlarmSchedule::CAPACITY + 2;  ///< alarms, "New alarm" and "Delete all"
constexpr size_t ROW_LEN = 96;
constexpr size_t REPEAT_LEN = 32;
constexpr size_t DAY_ROW_LEN = 16;
constexpr const char* CHECKED = "[x]";
constexpr const char* UNCHECKED = "[ ]";

/** \brief Repeat choices, in list order. */
struct RepeatChoice {
    const char* labelKey;
    uint8_t days;
};
constexpr RepeatChoice REPEAT_CHOICES[] = {
    {"core.alarm_once", ALARM_DAYS_ONCE},
    {"core.alarm_daily", ALARM_DAYS_DAILY},
    {"core.alarm_workdays", ALARM_DAYS_WORKDAYS},
    {"core.alarm_weekend", ALARM_DAYS_WEEKEND},
};
constexpr uint8_t REPEAT_PRESETS = sizeof(REPEAT_CHOICES) / sizeof(REPEAT_CHOICES[0]);
constexpr uint8_t REPEAT_CUSTOM = REPEAT_PRESETS;  ///< "Custom days" row
constexpr uint8_t REPEAT_ROWS = REPEAT_PRESETS + 1;

enum class EntryAction : uint8_t { TOGGLE, EDIT, DELETE };
constexpr uint8_t ENTRY_ACTIONS_MAX = 3;

/** \brief Alarm being added (id 0) or edited. */
struct Draft {
    uint32_t id = 0;
    uint8_t hour = 0;
    uint8_t minute = 0;
    uint8_t days = ALARM_DAYS_ONCE;
    char label[ALARM_LABEL_MAX + 1] = {};
};

ListView* s_list = nullptr;
/** \brief Snapshot of the alarm list, in PSRAM. */
struct ListBuffers {
    ListItem rows[LIST_ROWS];
    char rowText[LIST_ROWS][ROW_LEN];
    AlarmEntry entries[AlarmSchedule::CAPACITY];
};
core::PsramUniquePtr<ListBuffers> s_bufStore;
ListBuffers* s_buf = nullptr;
uint8_t s_entryCount = 0;

ListView* s_entryMenu = nullptr;
ListItem s_entryItems[ENTRY_ACTIONS_MAX];
EntryAction s_entryActions[ENTRY_ACTIONS_MAX];
char s_entryTitle[ROW_LEN];
uint32_t s_entryId = 0;

TimeInputView* s_timeInput = nullptr;
ListView* s_repeatList = nullptr;
ListItem s_repeatItems[REPEAT_ROWS];
ListView* s_dayList = nullptr;
ListItem s_dayItems[DAYS_PER_WEEK + 1];  ///< days and "OK"
char s_dayText[DAYS_PER_WEEK][DAY_ROW_LEN];
T9InputView* s_labelInput = nullptr;
Draft s_draft;

void rebuildList();

/** \brief Repeat of \p days as shown in the list. */
void formatRepeat(uint8_t days, char* out, size_t len) {
    for (const RepeatChoice& c : REPEAT_CHOICES) {
        if (c.days == days) {
            snprintf(out, len, "%s", tr(c.labelKey));
            return;
        }
    }
    size_t used = 0;
    out[0] = '\0';
    for (uint8_t day : DAY_ORDER) {
        if ((days & (1u << day)) == 0) continue;
        const int n = snprintf(out + used, len - used, "%s%s", used ? "," : "", tr(DAY_KEYS[day]));
        if (n < 0 || static_cast<size_t>(n) >= len - used) return;
        used += static_cast<size_t>(n);
    }
}

/** \brief List row of alarm \p e: state, time, repeat, label, plugin name. */
void formatRow(const AlarmEntry& e, char* out, size_t len) {
    uint8_t hour = 0;
    uint8_t minute = 0;
    AlarmService::instance().localTime(e, hour, minute);
    char repeat[REPEAT_LEN];
    formatRepeat(e.time.days, repeat, sizeof(repeat));
    int n = snprintf(out, len, "%s %02u:%02u %s", e.enabled ? CHECKED : UNCHECKED, hour, minute, repeat);
    if (n >= 0 && static_cast<size_t>(n) < len && e.label[0]) {
        n += snprintf(out + n, len - n, " %s", e.label);
    }
    if (n >= 0 && static_cast<size_t>(n) < len && e.owner[0]) {
        const std::string name = core::cp437::fromUtf8(
            plugin_manager::PluginManager::instance().displayName(e.owner).c_str());
        snprintf(out + n, len - n, " (%s)", name.c_str());
    }
}

const AlarmEntry* selectedEntry() {
    for (uint8_t i = 0; i < s_entryCount; ++i) {
        if (s_buf->entries[i].id == s_entryId) return &s_buf->entries[i];
    }
    return nullptr;
}

/** \brief Text of a failed change: the clock notice while the clock is not
 *         set, else the text of \p key. */
const char* failureText(const char* key) {
    return tr(AlarmService::instance().isClockSet() ? key : "core.alarm_clock_not_set");
}

/** \brief Shows the clock notice and returns false while the clock is not set. */
bool requireClock() {
    if (AlarmService::instance().isClockSet()) return true;
    showToastAlert(tr("core.alarm_clock_not_set"), TOAST_DURATION_LONG_MS);
    return false;
}

/** \brief Back to the refreshed alarm list with a toast. */
void returnToList(const char* toast, bool ok) {
    rebuildList();
    ViewStack::instance().popToAnchor(s_list);
    if (ok) {
        showToastSuccess(toast, TOAST_DURATION_SHORT_MS);
    } else {
        showToastError(toast, TOAST_DURATION_MEDIUM_MS);
    }
}

// --- Add / edit wizard ------------------------------------------------------

void onLabelSaved(const char* text) {
    auto& service = AlarmService::instance();
    const AlarmTime t = service.userTime(s_draft.hour, s_draft.minute, s_draft.days);
    if (s_draft.id == 0) {
        const bool ok = service.add(nullptr, t, text) != 0;
        returnToList(ok ? tr("core.saved") : failureText("core.alarm_full"), ok);
    } else {
        const bool ok = service.edit(s_draft.id, t, text);
        returnToList(ok ? tr("core.saved") : failureText("core.failed"), ok);
    }
}

void pushLabelInput() {
    if (!s_labelInput) s_labelInput = new T9InputView();
    const std::string utf8 = core::cp437::toUtf8(s_draft.label);
    s_labelInput->init(tr("core.alarm_label"), utf8.c_str(), ALARM_LABEL_MAX);
    s_labelInput->setOnSave(onLabelSaved);
    ViewStack::instance().push(s_labelInput);
}

void updateDayRow(uint8_t row) {
    const uint8_t day = DAY_ORDER[row];
    snprintf(s_dayText[row], DAY_ROW_LEN, "%s %s",
             (s_draft.days & (1u << day)) ? CHECKED : UNCHECKED, tr(DAY_KEYS[day]));
    s_dayItems[row] = {s_dayText[row], 0, false, nullptr};
}

void onDaySelect(uint16_t index, void* userData) {
    (void)userData;
    if (index < DAYS_PER_WEEK) {
        s_draft.days ^= static_cast<uint8_t>(1u << DAY_ORDER[index]);
        updateDayRow(static_cast<uint8_t>(index));
        s_dayList->updateItem(index);
        return;
    }
    if (s_draft.days == ALARM_DAYS_ONCE) {
        showToastError(tr("core.alarm_no_days"), TOAST_DURATION_MEDIUM_MS);
        return;
    }
    pushLabelInput();
}

void pushDayList() {
    if (!s_dayList) s_dayList = new ListView();
    for (uint8_t row = 0; row < DAYS_PER_WEEK; ++row) updateDayRow(row);
    s_dayItems[DAYS_PER_WEEK] = {tr("core.ok"), 0, false, nullptr};
    s_dayList->init(tr("core.alarm_custom_days"), s_dayItems, DAYS_PER_WEEK + 1);
    s_dayList->setOnSelect(onDaySelect);
    ViewStack::instance().push(s_dayList);
}

void onRepeatSelect(uint16_t index, void* userData) {
    (void)userData;
    if (index < REPEAT_PRESETS) {
        s_draft.days = REPEAT_CHOICES[index].days;
        pushLabelInput();
    } else if (index == REPEAT_CUSTOM) {
        pushDayList();
    }
}

void onTimeConfirmed(uint8_t hour, uint8_t minute) {
    s_draft.hour = hour;
    s_draft.minute = minute;
    if (!s_repeatList) s_repeatList = new ListView();
    uint16_t selection = REPEAT_CUSTOM;
    for (uint8_t i = 0; i < REPEAT_PRESETS; ++i) {
        s_repeatItems[i] = {tr(REPEAT_CHOICES[i].labelKey), 0, false, nullptr};
        if (REPEAT_CHOICES[i].days == s_draft.days) selection = i;
    }
    s_repeatItems[REPEAT_CUSTOM] = {tr("core.alarm_custom_days"), 0, false, nullptr};
    s_repeatList->init(tr("core.alarm_repeat"), s_repeatItems, REPEAT_ROWS);
    s_repeatList->setOnSelect(onRepeatSelect);
    s_repeatList->setSelection(selection);
    ViewStack::instance().push(s_repeatList);
}

void startWizard(const char* title) {
    if (!s_timeInput) s_timeInput = new TimeInputView();
    s_timeInput->init(title, s_draft.hour, s_draft.minute);
    s_timeInput->setOnConfirm(onTimeConfirmed);
    ViewStack::instance().push(s_timeInput);
}

// --- Entry actions ----------------------------------------------------------

void onDeleteConfirmed(void* userData) {
    (void)userData;
    const bool ok = AlarmService::instance().remove(nullptr, s_entryId);
    returnToList(tr(ok ? "core.deleted" : "core.failed"), ok);
}

void onDeleteAllConfirmed(void* userData) {
    (void)userData;
    const bool ok = AlarmService::instance().removeAll() > 0;
    returnToList(tr(ok ? "core.deleted" : "core.failed"), ok);
}

void confirmDeleteAll() {
    char question[ROW_LEN];
    snprintf(question, sizeof(question), tr("core.alarm_delete_all_q"), static_cast<unsigned>(s_entryCount));
    showConfirm(question, onDeleteAllConfirmed, nullptr, ConfirmView::Icon::WARNING);
}

void onEntryAction(uint16_t index, void* userData) {
    (void)userData;
    const AlarmEntry* e = selectedEntry();
    if (!e || index >= ENTRY_ACTIONS_MAX) return;
    switch (s_entryActions[index]) {
        case EntryAction::TOGGLE: {
            const bool ok = AlarmService::instance().setEnabled(e->id, !e->enabled);
            returnToList(ok ? tr("core.saved") : failureText("core.failed"), ok);
            break;
        }
        case EntryAction::EDIT:
            if (!requireClock()) break;
            s_draft = Draft{};
            s_draft.id = e->id;
            AlarmService::instance().localTime(*e, s_draft.hour, s_draft.minute);
            s_draft.days = e->time.days;
            std::memcpy(s_draft.label, e->label, sizeof(s_draft.label));
            startWizard(tr("core.edit"));
            break;
        case EntryAction::DELETE:
            showConfirm(tr("core.alarm_delete_q"), onDeleteConfirmed, nullptr,
                        ConfirmView::Icon::WARNING);
            break;
    }
}

void showEntryMenu(const AlarmEntry& e, const char* title) {
    if (!s_entryMenu) s_entryMenu = new ListView();
    s_entryId = e.id;
    snprintf(s_entryTitle, sizeof(s_entryTitle), "%s", title);

    uint8_t n = 0;
    auto addAction = [&n](EntryAction action, const char* labelKey) {
        s_entryActions[n] = action;
        s_entryItems[n] = {tr(labelKey), 0, false, nullptr};
        ++n;
    };
    addAction(EntryAction::TOGGLE, e.enabled ? "core.disable" : "core.enable");
    if (e.owner[0] == '\0') addAction(EntryAction::EDIT, "core.edit");
    addAction(EntryAction::DELETE, "core.delete");

    s_entryMenu->init(s_entryTitle, s_entryItems, n);
    s_entryMenu->setOnSelect(onEntryAction);
    ViewStack::instance().push(s_entryMenu);
}

// --- Alarm list -------------------------------------------------------------

void onListSelect(uint16_t index, void* userData) {
    (void)userData;
    if (index < s_entryCount) {
        showEntryMenu(s_buf->entries[index], s_buf->rowText[index]);
        return;
    }
    if (index > s_entryCount) {
        confirmDeleteAll();
        return;
    }
    if (!requireClock()) return;
    if (s_entryCount >= AlarmSchedule::CAPACITY) {
        showToastError(tr("core.alarm_full"), TOAST_DURATION_MEDIUM_MS);
        return;
    }
    s_draft = Draft{};
    startWizard(tr("core.alarm_new"));
}

void rebuildList() {
    s_entryCount = AlarmService::instance().list(s_buf->entries, AlarmSchedule::CAPACITY, nullptr);
    for (uint8_t i = 0; i < s_entryCount; ++i) {
        formatRow(s_buf->entries[i], s_buf->rowText[i], ROW_LEN);
        s_buf->rows[i] = {s_buf->rowText[i], 0, false, nullptr};
    }
    snprintf(s_buf->rowText[s_entryCount], ROW_LEN, "+ %s", tr("core.alarm_new"));
    s_buf->rows[s_entryCount] = {s_buf->rowText[s_entryCount], 0, false, nullptr};
    auto rows = static_cast<uint16_t>(s_entryCount + 1);
    if (s_entryCount > 0) s_buf->rows[rows++] = {tr("core.alarm_delete_all"), 0, false, nullptr};
    s_list->init(tr("core.alarms"), s_buf->rows, rows);
}

/** \brief Rebuilds the list from the stored alarms whenever it is shown again,
 *         keeping the selection. */
void onListShown(void* userData) {
    (void)userData;
    s_list->preservePosition();
    rebuildList();
}

// --- Serial: ALARM (AUTH-gated, hardcoded English) --------------------------

using serial::Console;

constexpr const char* OWNER_USER = "system";
constexpr const char* OWNER_PLUGIN_PREFIX = "plugin:";
constexpr const char* NO_NEXT = "-";
constexpr size_t NEXT_LEN = sizeof("YYYY-MM-DDTHH:MM");

void replyOk() {
    Console::printf("OK\r\n");
}

void replyError(const char* reason) {
    Console::printf("ERR %s\r\n", reason);
}

/** \brief Next ring of \p e as local `YYYY-MM-DDTHH:MM`, NO_NEXT if none. */
void formatNext(const AlarmEntry& e, const AlarmClock& clock, char (&out)[NEXT_LEN]) {
    const int64_t next = AlarmSchedule::nextEvent(e, clock);
    const time_t local = static_cast<time_t>(next + clock.tzOffsetS);
    struct tm t = {};
    if (next == 0 || !gmtime_r(&local, &t) || strftime(out, sizeof(out), "%Y-%m-%dT%H:%M", &t) == 0) {
        snprintf(out, sizeof(out), "%s", NO_NEXT);
    }
}

/** \brief Parses the alarm id argument; replies the error and returns false
 *         if it is not a number. */
bool parseId(const char* args, uint32_t& id) {
    unsigned long value = 0;
    if (!serial::parseNumberArg(args, UINT32_MAX, value)) {
        replyError("bad_id");
        return false;
    }
    id = static_cast<uint32_t>(value);
    return true;
}

void cmdAlarmList(const char* args) {
    (void)args;
    auto& service = AlarmService::instance();
    const auto entries = core::psramAlloc<AlarmEntry>(AlarmSchedule::CAPACITY);
    if (!entries) {
        replyError("no_mem");
        return;
    }
    const uint8_t n = service.list(entries.get(), AlarmSchedule::CAPACITY, nullptr);
    const AlarmClock clock = service.clock();
    for (uint8_t i = 0; i < n; ++i) {
        const AlarmEntry& e = entries[i];
        uint8_t hour = 0;
        uint8_t minute = 0;
        service.localTime(e, hour, minute);
        char days[alarm_cmd::DAYS_TEXT_MAX];
        alarm_cmd::formatDays(e.time.days, days);
        char next[NEXT_LEN];
        formatNext(e, clock, next);
        const std::string label = core::cp437::toUtf8(e.label);
        Console::printf("%s%lu %02u:%02u %s %s %s%s %s%s%s\r\n", plugin_manager::CMD_REPLY_LINE_PREFIX,
                        static_cast<unsigned long>(e.id), hour, minute, days, e.enabled ? "on" : "off",
                        e.owner[0] ? OWNER_PLUGIN_PREFIX : OWNER_USER, e.owner, next,
                        label.empty() ? "" : " ", label.c_str());
    }
    replyOk();
}

void cmdAlarmAdd(const char* args) {
    alarm_cmd::AddArgs parsed;
    switch (alarm_cmd::parseAdd(args, parsed)) {
        case alarm_cmd::AddError::NONE: break;
        case alarm_cmd::AddError::TIME: replyError("bad_time"); return;
        case alarm_cmd::AddError::DAYS: replyError("bad_days"); return;
        case alarm_cmd::AddError::LABEL: replyError("label_too_long"); return;
    }
    auto& service = AlarmService::instance();
    if (!service.isClockSet()) {
        replyError("clock_not_set");
        return;
    }
    // The shell line is CP437, the alarm service takes a UTF-8 label.
    const std::string label = core::cp437::toUtf8(parsed.label);
    const uint32_t id = service.add(nullptr, service.userTime(parsed.hour, parsed.minute, parsed.days),
                                    label.c_str());
    if (id == 0) {
        replyError("full");
        return;
    }
    Console::printf("OK %lu\r\n", static_cast<unsigned long>(id));
}

void cmdAlarmDel(const char* args) {
    uint32_t id = 0;
    if (!parseId(args, id)) return;
    if (AlarmService::instance().remove(nullptr, id)) {
        replyOk();
    } else {
        replyError("not_found");
    }
}

/** \brief ALARM CLEAR: the same change as "Delete all" in the list. */
void cmdAlarmClear(const char* args) {
    (void)args;
    Console::printf("OK %u\r\n", static_cast<unsigned>(AlarmService::instance().removeAll()));
}

/** \brief ALARM ON / OFF: the same change as the entry menu toggle. */
void setAlarmEnabled(const char* args, bool enabled) {
    uint32_t id = 0;
    if (!parseId(args, id)) return;
    auto& service = AlarmService::instance();
    AlarmEntry e;
    if (!service.find(id, e)) {
        replyError("not_found");
        return;
    }
    if (enabled && !service.isClockSet()) {
        replyError("clock_not_set");
        return;
    }
    if (service.setEnabled(id, enabled)) {
        replyOk();
    } else {
        replyError(enabled ? "passed" : "not_found");
    }
}

void cmdAlarmOn(const char* args) {
    setAlarmEnabled(args, true);
}

void cmdAlarmOff(const char* args) {
    setAlarmEnabled(args, false);
}

/** \brief ALARM SNOOZE / STOP: the same action as N and Y on the alarm view. */
void endRingingAlarm(void (AlarmService::*action)()) {
    auto& service = AlarmService::instance();
    if (!service.isRinging()) {
        replyError("not_ringing");
        return;
    }
    (service.*action)();
    replyOk();
}

void cmdAlarmSnooze(const char* args) {
    (void)args;
    endRingingAlarm(&AlarmService::snooze);
}

void cmdAlarmStop(const char* args) {
    (void)args;
    endRingingAlarm(&AlarmService::stop);
}

const serial::SubCommand kAlarmSubs[] = {
    {"LIST",   "",                          "List alarms: id time repeat on|off owner next label", cmdAlarmList},
    {"ADD",    "<HH:MM> [<repeat> [<label>]]", "Add an alarm; repeat once|daily|weekdays|weekend|Mo,Tu,...", cmdAlarmAdd},
    {"DEL",    "<id>",                      "Delete an alarm",                     cmdAlarmDel},
    {"CLEAR",  "",                          "Delete all alarms, plugin alarms included", cmdAlarmClear},
    {"ON",     "<id>",                      "Enable an alarm",                     cmdAlarmOn},
    {"OFF",    "<id>",                      "Disable an alarm",                    cmdAlarmOff},
    {"SNOOZE", "",                          "Snooze the ringing alarm",            cmdAlarmSnooze},
    {"STOP",   "",                          "Stop the ringing alarm",              cmdAlarmStop},
    {nullptr, nullptr, nullptr, nullptr},
};

void cmdAlarm(const char* args) {
    serial::dispatchSubCommand("ALARM", args, kAlarmSubs);
}

} // namespace

/**
 * \brief Shows the alarm list; without a set clock a notice says that no
 *        alarm rings or can be set.
 */
void showAlarmMenu() {
    if (!s_buf) {
        s_bufStore = core::psramAlloc<ListBuffers>(1);
        if (!s_bufStore) {
            showToastError(tr("core.failed"), TOAST_DURATION_MEDIUM_MS);
            return;
        }
        s_buf = new (s_bufStore.get()) ListBuffers{};
    }
    if (!s_list) s_list = new ListView();
    rebuildList();
    s_list->setOnSelect(onListSelect);
    s_list->setLifecycleHooks(nullptr, onListShown, nullptr);
    ViewStack::instance().push(s_list);
    if (!AlarmService::instance().isClockSet()) {
        showToastAlert(tr("core.alarm_clock_not_set"), TOAST_DURATION_LONG_MS);
    }
}

/**
 * \brief Registers the AUTH-gated ALARM serial command.
 */
void registerAlarmSerialCommand() {
    serial::getCommandRegistry().registerCommand(
        {"ALARM", "Alarms: LIST/ADD/DEL/CLEAR/ON/OFF/SNOOZE/STOP", cmdAlarm, "alarm", true, kAlarmSubs});
}

} // namespace cdc::ui
