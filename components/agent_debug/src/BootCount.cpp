/**
 * \file BootCount.cpp
 * \brief Counter of consecutive boots that did not reach the main loop.
 */

#include "BootCount.h"

namespace cdc::agent_debug {

static bool bootCountValid(const BootCountStore& s) {
    return s.magic == kBootCountMagic && s.failed <= kMaxFailedBoots &&
           s.armed <= static_cast<uint8_t>(BootFail::Hang);
}

bool bootCountStart(BootCountStore& s) {
    if (!bootCountValid(s)) s = {kBootCountMagic, 0, 0};
    if (s.failed >= kMaxFailedBoots) {
        s = {kBootCountMagic, 0, 0};
        return true;
    }
    ++s.failed;
    return false;
}

BootFail bootCountReached(BootCountStore& s) {
    const auto armed = static_cast<BootFail>(s.armed);
    if (armed == BootFail::None) s.failed = 0;
    return armed;
}

}  // namespace cdc::agent_debug
