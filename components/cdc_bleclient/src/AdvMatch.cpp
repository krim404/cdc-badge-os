/**
 * \file
 * \brief Matching of advertising data against what a client driver handles.
 */

#include "cdc_bleclient/IBleClientDriver.h"

namespace cdc::bleclient {

bool matchesAdvertisement(const AdvMatch& match, const uint8_t* advData, uint8_t len) {
    uint16_t appearance = 0;
    const bool hasAppearance = hal::BleAdvParser::findAppearance(advData, len, &appearance);
    if (hasAppearance) {
        for (uint8_t i = 0; i < match.appearanceCount; ++i) {
            if (match.appearances[i] == appearance) return true;
        }
        return false;
    }
    return match.serviceUuid16 != 0 &&
           hal::BleAdvParser::findServiceUuid16(advData, len, match.serviceUuid16);
}

}  // namespace cdc::bleclient
