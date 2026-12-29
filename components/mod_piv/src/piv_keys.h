/*
 * PIV hardware backend: wires piv_backend_t to the secure element, cdc_core/Crypto.h
 * and Rsa.h (software keys, management key), cdc_core/KeyStore.h (software keys,
 * objects), PinManager, the own PIV PIN (piv_pin.h) and the touch confirmation
 * (cdc_views/TouchConfirm.h).
 */

#pragma once
#include "cdc_core/IModule.h"
#include "cdc_views/TouchConfirm.h"

namespace cdc::mod_piv {

/**
 * \brief Initializes the PIV backend for the assigned slot range.
 *
 * Loads or first-boot-initializes the on-card state (GUID, CCC id, serial,
 * default management key), and installs the backend so piv_applet() can
 * serve APDUs.
 *
 * \param range Slot range assigned to mod_piv (ECC: 9A, 9C, 9E; R-Memory:
 *              state, 9D, retired keys).
 * \return true on success, also with a damaged or lost state, which RESET repairs.
 */
bool piv_init(const core::IModule::SlotRange& range);

/**
 * \brief PIV RESET without a prompt: erases every key and object and restores
 *        the factory state. Works while the module is stopped. Caller holds the
 *        dispatcher lock.
 * \return true when everything is erased and the state is stored.
 */
bool piv_reset();

/**
 * \brief Touch confirmation the backend waits for; the module shows its
 *        prompts on the main task.
 */
ui::TouchConfirm& piv_touch();

/** \brief True while PIV has its own PIN and PUK instead of the badge PIN. */
bool piv_own_pin_active();

/**
 * \brief Turns the own PIN on, with the factory PIN and PUK, or back to the
 *        badge PIN; only the badge menu calls it. Reports the outcome to the
 *        badge user as a policy change. Caller holds the dispatcher lock
 *        (scard_run_exclusive).
 */
bool piv_set_own_pin(bool on);

} // namespace cdc::mod_piv
