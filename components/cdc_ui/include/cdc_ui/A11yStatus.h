/**
 * \file A11yStatus.h
 * \brief The status line of the speech output: what the status bar shows,
 *        which the screen announcements leave out as decoration.
 */

#pragma once

#include <cstddef>

namespace cdc::ui::a11y {

/// Bytes of the status line, terminator included.
inline constexpr size_t STATUS_LINE_CAP = 96;

/**
 * \brief Writes the status line in the UI language, CP437: time and date
 *        (or that the clock is not set), battery level and whether it charges
 *        (or that there is no battery).
 * \param cap Size of \p out, at least 1.
 * \return Bytes written without the terminator.
 */
size_t statusLine(char* out, size_t cap);

}  // namespace cdc::ui::a11y
