/*
 * ISO/IEC 7816-4 response chaining for applets.
 *
 * A response longer than the host's Le window goes out in parts: SW 61xx
 * announces the rest, GET RESPONSE (INS C0) fetches it. The applet builds its
 * response in an own buffer and hands it to resp_chain_emit. The unsent rest
 * stays in that buffer until GET RESPONSE drains it or resp_chain_clear drops
 * it; an applet calls resp_chain_clear for every command except GET RESPONSE,
 * so a rest never outlives the command that follows it. Sent bytes are wiped
 * from the buffer.
 */

#pragma once
#include <stdint.h>
#include <stddef.h>

#include "cdc_scard/apdu.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef struct {
    uint8_t *buf;  // response buffer, owned by the applet
    size_t len;    // bytes of the pending response in buf, 0 when none
    size_t pos;    // first unsent byte
} resp_chain_t;

// Sends buf[0, len) with SW 9000, or its first part with SW 61xx when it
// exceeds the Le window (Ne, or 256 when le is 0) or resp_max - 2. resp_max
// is at least 2. Returns the response length including SW1-SW2.
int resp_chain_emit(resp_chain_t *chain, size_t len, uint32_t le,
                    uint8_t *resp, size_t resp_max);

// Answers GET RESPONSE: the next part of the pending response with 61xx or,
// for the last part, 9000. 6A86 when P1-P2 is not 0000, 6985 when nothing is
// pending. Returns the response length including SW1-SW2.
int resp_chain_get_response(resp_chain_t *chain, const apdu_t *apdu,
                            uint8_t *resp, size_t resp_max);

// Drops and wipes the pending response.
void resp_chain_clear(resp_chain_t *chain);

#ifdef __cplusplus
}
#endif
