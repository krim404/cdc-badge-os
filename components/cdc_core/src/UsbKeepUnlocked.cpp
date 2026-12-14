/**
 * \file
 * \brief "Keep unlocked" mode of the USB credential applets.
 */

#include "cdc_core/UsbKeepUnlocked.h"
#include "cdc_core/feedback_report.h"

namespace cdc::core {

static constexpr uint32_t MS_PER_MIN = 60u * 1000u;

/**
 * \brief Returns the process-wide mode singleton.
 */
UsbKeepUnlocked& UsbKeepUnlocked::instance() {
    static UsbKeepUnlocked s_instance;
    return s_instance;
}

bool UsbKeepUnlocked::activate(bool hostEnumerated, uint32_t nowMs, uint16_t limitMin) {
    if (!hostEnumerated) return false;
    startMs_ = nowMs;
    limitMs_ = static_cast<uint32_t>(limitMin) * MS_PER_MIN;
    active_.store(true, std::memory_order_release);
    feedback_report(FEEDBACK_SVC_USB, FEEDBACK_OP_SETTINGS, FEEDBACK_OK);
    return true;
}

void UsbKeepUnlocked::tick(uint32_t nowMs) {
    if (!isActive() || limitMs_ == LIMIT_NONE) return;
    if (nowMs - startMs_ >= limitMs_) end();
}

} // namespace cdc::core
