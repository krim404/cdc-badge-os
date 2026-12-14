/**
 * \file ChargerDecode.h
 * \brief Decoding of BQ25895 register values (REG00 to REG14) for DBG CHARGER.
 *
 * Pure functions on register bytes that were read elsewhere.
 */

#pragma once

#include "cdc_core/JsonWriter.h"

#include <cstdint>

namespace cdc::agent_debug {

/** \brief Number of charger registers, REG00 to REG14. */
static constexpr uint8_t kChargerRegCount = 0x15;

/** \brief Address of the fault register; reading it clears latched faults. */
static constexpr uint8_t kChargerFaultReg = 0x0C;

/** \brief Origin of a charger sample in the event ring (event field a8). */
enum class ChargerSamplePhase : uint8_t { Watch = 0, BeforeSleep = 1, AfterWake = 2 };

/**
 * \brief Charger registers packed into the two words of a ring event.
 *
 * a: REG00 | REG02 << 8 | REG04 << 16 | REG07 << 24.
 * b: REG0B | REG0E << 8 | REG11 << 16 | REG12 << 24.
 */
struct ChargerSample {
    uint32_t a;
    uint32_t b;
};

/** \brief Highest REG00 input current limit in mA at which DBG SLEEP runs without FORCE. */
static constexpr int32_t kDebugSleepMaxIinlimMa = 500;

/** \brief Decision of debugSleepGuard(). */
enum class SleepGuard : uint8_t { Allowed, ChargerUnreadable, InputNotLimited };

/**
 * \brief Decides whether DBG SLEEP may start with the charger in this state.
 *
 * Allowed without force only if IINLIM is at most kDebugSleepMaxIinlimMa.
 *
 * \param regs kChargerRegCount register bytes indexed by address, or nullptr
 *             if the registers could not be read.
 * \param force Whether the request carries FORCE; skips the check.
 */
SleepGuard debugSleepGuard(const uint8_t* regs, bool force);

/** \brief Packs the sampled registers of a full register array. */
ChargerSample packChargerSample(const uint8_t* regs);

/**
 * \brief Returns whether configuration or status differs between two samples.
 *
 * Compares REG00, REG02 without CONV_START, REG04, REG07 and REG0B. The ADC
 * registers REG0E, REG11 and REG12 are not compared.
 */
bool chargerSampleChanged(const ChargerSample& previous, const ChargerSample& current);

/** \brief Writes "ichg_ma", "iinlim_ma" and "en_ilim" of a packed sample. */
void writeChargerSampleJson(core::JsonWriter& w, const ChargerSample& sample);

/**
 * \brief Writes the raw registers and the decoded fields.
 * \param w Writer positioned inside an open JSON object.
 * \param regs kChargerRegCount register bytes indexed by address.
 * \param faultRead Whether regs[kChargerFaultReg] holds a value that was read.
 */
void writeChargerJson(core::JsonWriter& w, const uint8_t* regs, bool faultRead);

}  // namespace cdc::agent_debug
