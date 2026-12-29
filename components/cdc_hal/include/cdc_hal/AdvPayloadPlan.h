#pragma once

/**
 * \file AdvPayloadPlan.h
 * \brief Pure rule that splits the advertised fields between the advertising
 *        PDU and the scan response.
 */

#include <cstddef>
#include <cstdint>

namespace cdc::hal {

/// Payload of a legacy advertising PDU or scan response (Core Spec Vol 6, Part B, 2.3).
inline constexpr size_t ADV_PAYLOAD_MAX = 31;
/// Length and type byte of every AD structure.
inline constexpr size_t AD_HEADER_LEN = 2;
/// Longest device name a scan response holds.
inline constexpr size_t ADV_NAME_MAX = ADV_PAYLOAD_MAX - AD_HEADER_LEN;

/// What the advertising PDU carries besides flags, appearance and 16-bit
/// UUIDs; the scan response carries the name and the UUIDs left out.
struct AdvPayloadPlan {
    uint8_t primary128 = 0;  ///< Leading 128-bit UUIDs
    bool name = false;
    bool txPower = false;
};

/**
 * \brief Fills the advertising PDU in the order of importance: 128-bit
 *        service UUIDs, the name, the TX power.
 * \param appearance An appearance is advertised.
 * \param num16 Number of 16-bit service UUIDs, at most 4.
 * \param num128 Number of 128-bit service UUIDs.
 * \param nameLen Length of the name in bytes.
 */
constexpr AdvPayloadPlan planAdvPayload(bool appearance, uint8_t num16, uint8_t num128, size_t nameLen) {
    constexpr size_t kFlags = AD_HEADER_LEN + 1;
    constexpr size_t kTxPower = AD_HEADER_LEN + 1;
    constexpr size_t kAppearance = AD_HEADER_LEN + 2;
    constexpr size_t kUuid16 = 2;
    constexpr size_t kUuid128 = 16;

    size_t left = ADV_PAYLOAD_MAX - kFlags;
    if (appearance) left -= kAppearance;
    if (num16 > 0) left -= AD_HEADER_LEN + num16 * kUuid16;

    AdvPayloadPlan plan;
    while (plan.primary128 < num128 && left >= AD_HEADER_LEN + (plan.primary128 + 1) * kUuid128) {
        ++plan.primary128;
    }
    if (plan.primary128 > 0) left -= AD_HEADER_LEN + plan.primary128 * kUuid128;
    plan.name = plan.primary128 == num128 && left >= AD_HEADER_LEN + nameLen;
    if (plan.name) left -= AD_HEADER_LEN + nameLen;
    plan.txPower = left >= kTxPower;
    return plan;
}

}  // namespace cdc::hal
