#pragma once

#include <cstddef>
#include <cstdint>

/**
 * \file
 * \brief Argument syntax of the `ALARM` shell command, free of platform code.
 *
 * Repeat word: `once`, `daily`, `weekdays` (Monday to Friday), `weekend` or a
 * comma list of the days `Mo`, `Tu`, `We`, `Th`, `Fr`, `Sa`, `Su`, each at
 * most once; case-insensitive.
 */

namespace cdc::ui::alarm_cmd {

/** \brief Buffer size of the longest repeat word. */
constexpr size_t DAYS_TEXT_MAX = sizeof("Mo,Tu,We,Th,Fr,Sa,Su");

/** \brief Arguments of `ALARM ADD <HH:MM> [<days> [<label>]]`. */
struct AddArgs {
    uint8_t hour = 0;
    uint8_t minute = 0;
    uint8_t days = 0;        ///< Weekday mask, ALARM_DAYS_ONCE without a repeat word
    const char* label = "";  ///< Rest of the line, points into the parsed text
};

/** \brief Outcome of parseAdd(). */
enum class AddError : uint8_t {
    NONE,
    TIME,   ///< Missing or not `HH:MM` with hour 00-23 and minute 00-59
    DAYS,   ///< Not a repeat word
    LABEL,  ///< Label longer than ALARM_LABEL_MAX characters
};

/**
 * \brief Parses a repeat word.
 * \param token Start of the word, not terminated.
 * \param len Length of the word.
 * \param days Output: weekday mask, written only on success.
 * \return true for a valid repeat word.
 */
bool parseDays(const char* token, size_t len, uint8_t& days);

/** \brief Repeat word of weekday mask \p days: the preset name where one
 *         matches, else the day list from Monday on. */
void formatDays(uint8_t days, char (&out)[DAYS_TEXT_MAX]);

/**
 * \brief Parses the arguments of `ALARM ADD`.
 * \param args Arguments after `ADD`, leading blanks allowed. The label is the
 *        text after the repeat word, kept as it is.
 * \param out Output, written only on success.
 */
AddError parseAdd(const char* args, AddArgs& out);

} // namespace cdc::ui::alarm_cmd
