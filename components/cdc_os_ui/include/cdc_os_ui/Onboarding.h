#pragma once

/**
 * \file
 * \brief First-start onboarding: the step order and the NVS flag that records
 *        the offer. The views live in OnboardingUi.cpp.
 */

#include <cstdint>

namespace cdc::ui {

/// NVS namespace and key (u8, 1 once offered) of the flag that records that
/// the onboarding was offered. A full wipe erases it.
inline constexpr const char* ONBOARDING_NVS_NAMESPACE = "onboarding";
inline constexpr const char* ONBOARDING_NVS_KEY_OFFERED = "offered";

/** \brief Onboarding steps in the order they run. */
enum class OnboardingStep : uint8_t {
    PROMPT,    ///< "Start setup?"
    LANGUAGE,  ///< Language list
    NAME,      ///< Lock-screen name line (T9)
    TIMEZONE,  ///< Offset slider, then daylight saving time
    WIFI,      ///< Connect to a WiFi network? A connection also sets the clock over NTP.
    DATE,      ///< Date editor, when the WiFi step ended without a connection
    TIME,      ///< Time editor, after the date editor
    BEACON,    ///< Send the beacon?
    USB,       ///< USB services list
    WELCOME,   ///< QR code to the guide
    DONE,      ///< Onboarding closed
};

/**
 * \brief Step that follows \p step. A skipped step is followed by the same
 *        step as a completed one.
 * \param step Current step.
 * \param wifiConnected Whether the WIFI step ended with a connection; without
 *        one the clock is set by hand (DATE, TIME).
 */
constexpr OnboardingStep nextOnboardingStep(OnboardingStep step, bool wifiConnected) {
    switch (step) {
        case OnboardingStep::PROMPT:   return OnboardingStep::LANGUAGE;
        case OnboardingStep::LANGUAGE: return OnboardingStep::NAME;
        case OnboardingStep::NAME:     return OnboardingStep::TIMEZONE;
        case OnboardingStep::TIMEZONE: return OnboardingStep::WIFI;
        case OnboardingStep::WIFI:     return wifiConnected ? OnboardingStep::BEACON : OnboardingStep::DATE;
        case OnboardingStep::DATE:     return OnboardingStep::TIME;
        case OnboardingStep::TIME:     return OnboardingStep::BEACON;
        case OnboardingStep::BEACON:   return OnboardingStep::USB;
        case OnboardingStep::USB:      return OnboardingStep::WELCOME;
        case OnboardingStep::WELCOME:
        case OnboardingStep::DONE:     return OnboardingStep::DONE;
    }
    return OnboardingStep::DONE;
}

#if FEATURE_AGENT_DEBUG
/**
 * \brief Main-loop step (UI task): starts a run requested by
 *        debugRequestOnboarding() if the screen still allows it.
 */
void onboardingDebugProcess();

/**
 * \brief Requests the onboarding with its prompt at the next UI step, whatever
 *        the offered flag; the run leaves the flag unchanged. Any task may
 *        call it.
 * \return false while neither the lock screen nor the unlocked screen is
 *         shown; nothing is requested then.
 */
bool debugRequestOnboarding();
#endif

} // namespace cdc::ui
