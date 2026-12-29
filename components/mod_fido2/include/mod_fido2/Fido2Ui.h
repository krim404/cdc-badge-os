#pragma once

#include "mod_fido2/fido2.h"
#include "cdc_ui/IView.h"

namespace cdc::mod_fido2 {

void fido2_ui_init();
cdc::ui::IView* fido2_ui_get_list_view();
const char* fido2_ui_get_label();

/**
 * \brief User-presence callback of the FIDO2 core (fido2 task). Posts the
 *        request to the main task and blocks until fido2_ui_tick() closed it.
 */
fido2_user_presence_result_t fido2_ui_user_presence_callback(
    const char* rp_id,
    fido2_action_t action,
    const char* user_name,
    bool identifies_badge
);

/**
 * \brief Shows a posted user-presence request and ends an open prompt on host
 *        cancel or timeout. Main task only.
 * \param nowMs Current time in milliseconds.
 */
void fido2_ui_tick(uint32_t nowMs);

/**
 * \brief Forcibly denies a posted or open user-presence request. Main task only.
 * \return true if a request was pending and got denied, false otherwise.
 */
bool fido2_ui_abort_prompt();

/**
 * \brief True while a user-presence request of a USB host is posted or shown.
 *        Safe from any task.
 */
bool fido2_ui_request_pending();

} // namespace cdc::mod_fido2
