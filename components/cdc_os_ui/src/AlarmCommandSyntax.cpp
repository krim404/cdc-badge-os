/**
 * \file
 * \brief Argument syntax of the `ALARM` shell command: time, repeat word and
 *        label of `ALARM ADD`, repeat word of `ALARM LIST`.
 */

#include "cdc_os_ui/AlarmCommandSyntax.h"
#include "cdc_os_ui/AlarmSchedule.h"

#include <cstring>
#include <strings.h>

namespace cdc::ui::alarm_cmd {

namespace {

constexpr uint8_t HOURS_PER_DAY = 24;
constexpr uint8_t MINUTES_PER_HOUR = 60;
constexpr uint8_t DAYS_PER_WEEK = 7;
constexpr size_t DAY_NAME_LEN = 2;
constexpr char DAY_SEPARATOR = ',';
constexpr size_t CLOCK_LEN = sizeof("HH:MM") - 1;
constexpr int DECIMAL_BASE = 10;

/** \brief Day names, indexed by weekday (0 = Sunday). */
constexpr const char* DAY_NAMES[DAYS_PER_WEEK] = {"Su", "Mo", "Tu", "We", "Th", "Fr", "Sa"};
/** \brief Weekdays in list order, Monday first. */
constexpr uint8_t DAY_ORDER[DAYS_PER_WEEK] = {1, 2, 3, 4, 5, 6, 0};

struct Preset {
    const char* name;
    uint8_t days;
};
constexpr Preset PRESETS[] = {
    {"once", ALARM_DAYS_ONCE},
    {"daily", ALARM_DAYS_DAILY},
    {"weekdays", ALARM_DAYS_WORKDAYS},
    {"weekend", ALARM_DAYS_WEEKEND},
};

bool isBlank(char c) {
    return c == ' ' || c == '\t';
}

bool isDigit(char c) {
    return c >= '0' && c <= '9';
}

const char* skipBlanks(const char* s) {
    while (isBlank(*s)) ++s;
    return s;
}

/** \brief Weekday named by the DAY_NAME_LEN characters at \p s, -1 if none. */
int dayOf(const char* s) {
    for (uint8_t day = 0; day < DAYS_PER_WEEK; ++day) {
        if (strncasecmp(s, DAY_NAMES[day], DAY_NAME_LEN) == 0) return day;
    }
    return -1;
}

/** \brief Parses `HH:MM` ending at the end of the text or a blank. */
bool parseClock(const char* s, uint8_t& hour, uint8_t& minute, const char*& rest) {
    if (!isDigit(s[0]) || !isDigit(s[1]) || s[2] != ':' || !isDigit(s[3]) || !isDigit(s[4])) return false;
    if (s[CLOCK_LEN] != '\0' && !isBlank(s[CLOCK_LEN])) return false;
    const int h = (s[0] - '0') * DECIMAL_BASE + (s[1] - '0');
    const int m = (s[3] - '0') * DECIMAL_BASE + (s[4] - '0');
    if (h >= HOURS_PER_DAY || m >= MINUTES_PER_HOUR) return false;
    hour = static_cast<uint8_t>(h);
    minute = static_cast<uint8_t>(m);
    rest = s + CLOCK_LEN;
    return true;
}

} // namespace

bool parseDays(const char* token, size_t len, uint8_t& days) {
    for (const Preset& p : PRESETS) {
        if (std::strlen(p.name) == len && strncasecmp(token, p.name, len) == 0) {
            days = p.days;
            return true;
        }
    }
    uint8_t mask = 0;
    size_t i = 0;
    while (true) {
        if (len - i < DAY_NAME_LEN) return false;
        const int day = dayOf(token + i);
        if (day < 0 || (mask & (1u << day)) != 0) return false;
        mask |= static_cast<uint8_t>(1u << day);
        i += DAY_NAME_LEN;
        if (i == len) break;
        if (token[i] != DAY_SEPARATOR) return false;
        ++i;
    }
    days = mask;
    return true;
}

void formatDays(uint8_t days, char (&out)[DAYS_TEXT_MAX]) {
    for (const Preset& p : PRESETS) {
        if (p.days == days) {
            std::strncpy(out, p.name, sizeof(out) - 1);
            out[sizeof(out) - 1] = '\0';
            return;
        }
    }
    size_t used = 0;
    out[0] = '\0';
    for (uint8_t day : DAY_ORDER) {
        if ((days & (1u << day)) == 0) continue;
        if (used != 0) out[used++] = DAY_SEPARATOR;
        std::memcpy(out + used, DAY_NAMES[day], DAY_NAME_LEN);
        used += DAY_NAME_LEN;
        out[used] = '\0';
    }
}

AddError parseAdd(const char* args, AddArgs& out) {
    AddArgs parsed;
    const char* s = skipBlanks(args);
    if (!parseClock(s, parsed.hour, parsed.minute, s)) return AddError::TIME;
    s = skipBlanks(s);
    if (*s == '\0') {
        out = parsed;
        return AddError::NONE;
    }
    const char* word = s;
    while (*s != '\0' && !isBlank(*s)) ++s;
    if (!parseDays(word, static_cast<size_t>(s - word), parsed.days)) return AddError::DAYS;
    parsed.label = skipBlanks(s);
    if (std::strlen(parsed.label) > ALARM_LABEL_MAX) return AddError::LABEL;
    out = parsed;
    return AddError::NONE;
}

} // namespace cdc::ui::alarm_cmd
