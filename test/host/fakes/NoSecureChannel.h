/**
 * \file NoSecureChannel.h
 * \brief A dispatcher without keys for a secure channel: every handshake fails.
 *
 * Include it in the source file that compiles scard.cpp. test_secure_channel
 * checks the real channel.
 */
#pragma once

#include "../../../components/cdc_scard/src/scp.h"
#include "../../../components/cdc_scard/src/sd.h"

namespace cdc::scard::scp {
bool isHandshake(const apdu_t&) { return false; }
int handshake(const apdu_t&, uint8_t* resp, size_t) { return static_cast<int>(apdu_sw(resp, 0x6A88)); }
void abandonHandshake() {}
bool open() { return false; }
void end() {}
Unwrapped unwrap(const apdu_t&, Command*) { return Unwrapped::Failed; }
uint8_t* responseBuffer() { return nullptr; }
int wrap(size_t, uint32_t, uint8_t*, size_t) { return -1; }
bool responsePending() { return false; }
int nextResponse(const apdu_t&, uint8_t*, size_t) { return -1; }
}  // namespace cdc::scard::scp

namespace cdc::scard::sd {
int handshake(const apdu_t& a, uint8_t* resp, size_t respMax) { return scp::handshake(a, resp, respMax); }
}  // namespace cdc::scard::sd

extern "C" const scard_applet_t* scard_sd_applet(void) {
    static const scard_applet_t none = {};
    return &none;
}
