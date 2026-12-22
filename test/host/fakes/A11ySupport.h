/**
 * \file
 * \brief The speech output parts ViewStack.cpp links against (announcer,
 *        status line, text capture, text sink, recorder, amended
 *        descriptions), compiled for a host test, with the English I18n of
 *        A11yI18n.h and a clock and power supply the test sets (g_rtc,
 *        g_power).
 *
 * Include it after ViewStack.cpp.
 */
#pragma once

#include "../../../components/cdc_ui/src/A11yAnnouncer.cpp"
#include "../../../components/cdc_ui/src/A11yStatus.cpp"
#include "../../../components/cdc_ui/src/DescriptionAmends.cpp"
#include "../../../components/cdc_ui/src/DescriptionRecorder.cpp"
#include "../../../components/cdc_ui/src/TextCapture.cpp"
#include "../../../components/cdc_ui/src/Describe.cpp"
#include "../../../components/cdc_ui/src/TextDescribeSink.cpp"
#include "../../../components/cdc_ui/src/AltText.cpp"
#include "A11yI18n.h"
#include "PowerManagerModel.h"
#include "RtcModel.h"

RtcModel g_rtc;
PowerManagerModel g_power;

namespace cdc::hal {
IRtc* getRtcInstance() { return &g_rtc; }
IPowerManager* getPowerManagerInstance() { return &g_power; }
}  // namespace cdc::hal
