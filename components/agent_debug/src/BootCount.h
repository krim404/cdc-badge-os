/**
 * \file BootCount.h
 * \brief Counter of consecutive boots that did not reach the main loop.
 *
 * The store lives in RTC memory and survives software reset, panic and
 * watchdog reset. After power-on its memory holds arbitrary bytes;
 * bootCountStart() validates it.
 */

#pragma once

#include <cstdint>

namespace cdc::agent_debug {

/** \brief Validity marker of an initialized store ("BGRD"). */
static constexpr uint32_t kBootCountMagic = 0x42475244;

/**
 * \brief Consecutive boots that did not reach the main loop after which the
 *        next boot enters the ROM download mode.
 */
static constexpr uint8_t kMaxFailedBoots = 3;

/** \brief Failure provoked at the main loop entry of every boot while armed. */
enum class BootFail : uint8_t {
    None = 0,
    Panic = 1,  ///< abort()
    Hang = 2,   ///< blocks the main task until the boot deadline resets the chip
};

struct BootCountStore {
    uint32_t magic;
    uint8_t failed;  ///< Boots started since the main loop was last reached, the current one included.
    uint8_t armed;   ///< BootFail value; cleared together with the counter when the escape fires.
};

/**
 * \brief Counts a starting boot.
 * \param s Store, possibly holding arbitrary bytes.
 * \return true if the kMaxFailedBoots boots before this one did not reach the
 *         main loop. The store is then cleared and the caller enters the ROM
 *         download mode.
 */
bool bootCountStart(BootCountStore& s);

/**
 * \brief Called when the main loop is reached.
 * \return The armed failure the caller provokes now. None means the boot
 *         counts as good and the counter is cleared.
 */
BootFail bootCountReached(BootCountStore& s);

}  // namespace cdc::agent_debug
