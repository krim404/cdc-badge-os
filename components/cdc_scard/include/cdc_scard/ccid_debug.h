#pragma once

#include "cdc_core/feature_flags.h"

#if FEATURE_AGENT_DEBUG
#include "cdc_core/JsonWriter.h"

/**
 * \brief Writes the CCID bulk pipe state and the USB controller registers of
 *        the CCID endpoints as JSON members (agent debug build only).
 * \param w Writer inside an open object.
 */
void ccid_driver_debug_describe(cdc::core::JsonWriter& w);
#endif
