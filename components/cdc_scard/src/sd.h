/**
 * \file sd.h
 * \brief What the dispatcher needs from the Security Domain applet.
 */
#pragma once

#include "cdc_scard/security_domain.h"

#include <cstddef>
#include <cstdint>

namespace cdc::scard::sd {

/** \brief scp::handshake() while the Security Domain is selected: counts failures for the reset. */
int handshake(const apdu_t& a, uint8_t* resp, size_t respMax);

}  // namespace cdc::scard::sd
