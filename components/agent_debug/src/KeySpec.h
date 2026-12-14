/**
 * \file KeySpec.h
 * \brief Parsers for the key specification of DBG KEY and the key sequence
 *        of DBG KEYS.
 */

#pragma once

#include "cdc_hal/IKeypad.h"
#include <cstddef>
#include <cstdint>

namespace cdc::agent_debug {

/** \brief Maximum number of keys held together. */
static constexpr uint8_t kMaxChordKeys = 2;

/** \brief Hold times in milliseconds. */
static constexpr uint32_t kTapHoldMs = 100;
static constexpr uint32_t kChordHoldMs = 120;
static constexpr uint32_t kLongHoldMs = 1000;
static constexpr uint32_t kMinHoldMs = 50;
static constexpr uint32_t kMaxHoldMs = 10000;

/** \brief Parsed key press: one key or a chord, plus the hold time. */
struct KeySpec {
    hal::Key keys[kMaxChordKeys];
    uint8_t count;
    uint32_t holdMs;
};

/**
 * \brief Parses a key specification.
 *
 * Grammar: `<key>[+<key>][:L|:<ms>]` with keys `0`-`9`, `Y`, `N`. Without a
 * suffix a single key is held for kTapHoldMs and a chord for kChordHoldMs;
 * `:L` holds for kLongHoldMs; `:<ms>` must be at least kMinHoldMs and is
 * clamped to kMaxHoldMs.
 *
 * \param spec Null-terminated specification, e.g. "5", "5:L", "5:1500", "N+Y".
 * \param out Parsed result, valid only on success.
 * \return false on an unknown key, a repeated key, a hold time below
 *         kMinHoldMs or trailing characters.
 */
bool parseKeySpec(const char* spec, KeySpec& out);

/** \brief Maximum number of steps of one DBG KEYS sequence. */
static constexpr uint8_t kMaxKeySteps = 64;

/** \brief Longest wait step in milliseconds. */
static constexpr uint32_t kMaxWaitMs = 10000;

/**
 * \brief Parses a key sequence: steps separated by single spaces.
 *
 * A step is a key specification (see parseKeySpec()) or a wait `~<ms>` of 1
 * to kMaxWaitMs milliseconds, returned with count 0 and holdMs set to the wait.
 *
 * \param text Null-terminated sequence, e.g. "4 4 3 ~2300 3 N+Y".
 * \param out Receives the steps.
 * \param max Capacity of out.
 * \param count Receives the number of steps.
 * \return false on an empty sequence, more than max steps, an invalid step or
 *         a leading, trailing or doubled space.
 */
bool parseKeySequence(const char* text, KeySpec* out, uint8_t max, uint8_t& count);

}  // namespace cdc::agent_debug
