/*
 * PIV hardware backend: wires piv_backend_t to the secure element, cdc_core/Crypto.h
 * (software keys 9D and retired slots, management key), NVS (certificates),
 * PinManager and the touch confirmation (cdc_views/TouchConfirm.h).
 */

#pragma once
#include "cdc_core/IModule.h"
#include "cdc_views/TouchConfirm.h"

namespace cdc::mod_piv {

/**
 * \brief Initializes the PIV backend for the assigned slot range.
 *
 * Loads or first-boot-initializes the on-card state (GUID, CCC id, serial,
 * default 3DES management key), and installs the backend so piv_applet() can
 * serve APDUs.
 *
 * \param range Slot range assigned to mod_piv (ECC: 9A, 9C, 9E; R-Memory:
 *              state, 9D, retired keys).
 * \return true on success.
 */
bool piv_init(const core::IModule::SlotRange& range);

/**
 * \brief Touch confirmation the backend waits for; the module shows its
 *        prompts on the main task.
 */
ui::TouchConfirm& piv_touch();

} // namespace cdc::mod_piv
