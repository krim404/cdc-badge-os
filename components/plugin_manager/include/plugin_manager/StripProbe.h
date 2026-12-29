/**
 * \file StripProbe.h
 * \brief Observer of the pixel strip frames, agent debug builds only.
 */

#pragma once

#include "cdc_core/feature_flags.h"

#if FEATURE_AGENT_DEBUG

#include "esp_err.h"
#include "esp_pm.h"

#include <cstdint>

namespace cdc::plugin_manager {

/** \brief One strip frame; the pixels are red, green and blue in the order the
 *         strip driver gets them, null if no copy exists. */
struct StripFrame {
    const uint8_t* rgb;
    uint16_t       count;
    uint8_t        gpio;
    bool           hasWhite;
};

/** \brief Both calls run in the sending task with the strip mutex and the flash lock held. */
struct StripProbe {
    /** \brief Before the frame. Returns the lock to hold for it, null for none. */
    esp_pm_lock_handle_t (*before)(const StripFrame& frame, esp_pm_lock_handle_t normal);
    /** \brief After the frame, once that lock is released. */
    void (*after)(const StripFrame& frame, esp_err_t err);
};

/**
 * \brief Installs or, with null, removes the probe. No probe call runs any
 *        more once this returns true.
 * \return false if the strip stayed busy; the probe is unchanged.
 */
bool setStripProbe(const StripProbe* probe);

}  // namespace cdc::plugin_manager

#endif  // FEATURE_AGENT_DEBUG
