/**
 * \file plugin_lifecycle.h
 * \brief Lifecycle exports a CDC Badge plugin must (and may) provide.
 *
 * A plugin is a WebAssembly module that the badge loads from its plugins
 * partition. The functions below are imported by the host from the WASM
 * module's export table. At load time the host checks the type of every
 * lifecycle export it calls and rejects a module whose type differs.
 */

#pragma once
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* REQUIRED - API level compatibility. The host reads major, minor and the
   optional patch (0 without the export) at load and refuses a plugin whose
   major differs from HOST_API_LEVEL_MAJOR or whose (minor, patch) is above
   (HOST_API_LEVEL_MINOR, HOST_API_LEVEL_PATCH). */
uint16_t plugin_required_api_major(void);
uint16_t plugin_required_api_minor(void);
uint16_t plugin_required_api_patch(void);   /* OPTIONAL */

/* REQUIRED - lifecycle */
int plugin_init  (void);                /* once after load */
int plugin_deinit(void);                /* before unload */
int plugin_on_enter(void);              /* user opens the plugin */
int plugin_on_exit (void);              /* user leaves the plugin */

/* OPTIONAL - event handlers, omit if not used */
int plugin_on_action(uint32_t action_id, uint32_t selected_idx, uint32_t user_data);
int plugin_on_button(uint32_t button_code);   /* key pressed while a view of this foreground
                                                 plugin has the input focus; code = key char */
int plugin_on_event (uint32_t event_type, uint32_t event_value);   /* once per event that matches
                                                 one of the plugin's host_event_subscribe masks,
                                                 after the subscription's plugin_on_action */
int plugin_on_tick  (uint64_t uptime_ms);
int plugin_on_cmd   (uint32_t len);     /* host pushed a command; pull via host_cmd_consume, answer via
                                           host_cmd_reply; return 0 or a negative HOST_ERR_* code */

/* OPTIONAL - declare this export if any prerequisite uses on_fail=callback.
   prereq_id is the index in the manifest's prerequisites list, error_code a
   negative HOST_ERR_* code. Return 0 to start anyway, non-zero to abort. */
int plugin_on_prerequisite_failed(uint32_t prereq_id, uint32_t error_code);

#ifdef __cplusplus
}
#endif

