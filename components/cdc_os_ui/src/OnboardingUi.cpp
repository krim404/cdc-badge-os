/**
 * \file
 * \brief First-start onboarding: a step host view that asks the yes/no steps
 *        itself and opens the regular settings views for the others
 *        (language list, name input, timezone slider, WiFi setup flow, USB
 *        services), then a welcome screen with a QR code to the guide.
 */

#include "AppUiInternal.h"
#include "cdc_os_ui/Onboarding.h"
#include "cdc_os_ui/SettingsHandlers.h"
#include "cdc_os_ui/WifiHandlers.h"
#include "cdc_os_ui/views/LockScreenView.h"
#include "cdc_core/Cp437.h"
#include "cdc_core/Raii.h"
#include "cdc_msg/MessageTransfer.h"
#include "cdc_views/KeyCodes.h"
#include "cdc_views/QRCodeView.h"
#include "cdc_log.h"
#include "nvs.h"

#include <atomic>
#include <string>

namespace cdc::ui {

namespace {

const char* TAG = "Onboarding";

/// Target of the QR code on the welcome screen.
constexpr const char* GUIDE_URL = "https://krim404.github.io/cdc-badge-os/";

/**
 * \brief Welcome screen: QR code to the guide beside a welcome text; any key
 *        closes it.
 */
class WelcomeQrView : public QRCodeView {
public:
    InputResult onKey(char key) override {
        (void)key;
        return InputResult::REQUEST_POP;
    }
    const char* getName() const override { return "WelcomeQrView"; }
};

/**
 * \brief Step host of the onboarding. Shows the prompt and the yes/no steps
 *        as pages; for the other steps it opens the settings view and moves
 *        on once it is the top view again with no question open over it.
 *        Taken off the stack (end, long N, lock), it ends the run and returns
 *        a WiFi hold it still has.
 */
class OnboardingView : public InfoView {
public:
    /**
     * \brief Prepares a run at the prompt.
     * \param recordOffer Whether answering the prompt stores the offered flag.
     */
    void start(bool recordOffer);

    /** \brief Result of the WiFi connection request of the WIFI step. */
    void onWifiResult(WifiRequestResult result);

    /** \brief Name saved in the NAME step, UTF-8. */
    void onNameSaved(const char* text);

    /** \brief Whether the run shows its language step. */
    bool inLanguageStep() const { return step_ == OnboardingStep::LANGUAGE; }

    /**
     * \brief Pushes a run closed in its language step again, with its texts
     *        taken from the new language, and continues with the step after it.
     */
    void resumeAfterLanguage();

    InputResult onKey(char key) override;
    void onTick(uint32_t nowMs) override;
    void onExit() override;
    const char* getName() const override { return "OnboardingView"; }

private:
    void enter(OnboardingStep step);
    void showPage(const char* textKey);
    void openNameInput();
    void openWelcome();
    void recordOffered();
    void releaseWifi();

    OnboardingStep step_ = OnboardingStep::DONE;
    bool recordOffer_ = false;
    bool childOpen_ = false;
    bool waitingForWifi_ = false;
    bool wifiHeld_ = false;
    std::string name_;
    WelcomeQrView welcome_;
};

OnboardingView s_onboarding;

/** \brief WifiConnectionFn of the WIFI step. */
void onWifiConnection(WifiRequestResult result, void* userData) {
    static_cast<OnboardingView*>(userData)->onWifiResult(result);
}

/** \brief T9 save callback of the NAME step. */
void onNameInputSaved(const char* text) {
    s_onboarding.onNameSaved(text);
}

void OnboardingView::start(bool recordOffer) {
    recordOffer_ = recordOffer;
    childOpen_ = false;
    waitingForWifi_ = false;
    wifiHeld_ = false;
    name_.clear();
    enter(OnboardingStep::PROMPT);
}

void OnboardingView::resumeAfterLanguage() {
    childOpen_ = false;
    waitingForWifi_ = false;
    showPage("core.onboarding_prompt");
    ViewStack::instance().push(this);
    enter(nextOnboardingStep(OnboardingStep::LANGUAGE, false));
}

void OnboardingView::showPage(const char* textKey) {
    init(ui::tr("core.onboarding_title"), ui::tr(textKey));
    setHint(ui::tr("core.onboarding_hint"));
}

void OnboardingView::enter(OnboardingStep step) {
    step_ = step;
    switch (step) {
        case OnboardingStep::PROMPT:
            showPage("core.onboarding_prompt");
            break;
        case OnboardingStep::LANGUAGE:
            childOpen_ = true;
            showLanguageMenu(ui::tr("core.onboarding_more_languages"));
            break;
        case OnboardingStep::NAME:
            childOpen_ = true;
            openNameInput();
            break;
        case OnboardingStep::TIMEZONE:
            childOpen_ = true;
            showTimezoneSlider();
            break;
        case OnboardingStep::WIFI:
            showPage("core.onboarding_wifi");
            break;
        case OnboardingStep::DATE:
            childOpen_ = true;
            showDateInput();
            break;
        case OnboardingStep::TIME:
            childOpen_ = true;
            showTimeInput();
            break;
        case OnboardingStep::BEACON:
            showPage("core.onboarding_beacon");
            setHint(ui::tr("core.onboarding_yes_no_hint"));
            break;
        case OnboardingStep::USB:
            childOpen_ = true;
            showUsbServicesSetup();
            break;
        case OnboardingStep::WELCOME:
            childOpen_ = true;
            openWelcome();
            break;
        case OnboardingStep::DONE:
            ViewStack::instance().pop();
            break;
    }
}

void OnboardingView::openNameInput() {
    char stored[LockScreenView::MAX_TEXT_LEN] = {};
    const bool hasName = settings::loadDisplayField(settings::DISPLAY_FIELD_NAME, stored, sizeof(stored));
    // The badge text is stored as CP437, the T9 view edits UTF-8.
    const std::string initial = hasName ? core::cp437::toUtf8(stored) : std::string();
    showT9Input(ui::tr("core.name"), initial.c_str(), onNameInputSaved, LockScreenView::MAX_TEXT_LEN);
}

void OnboardingView::openWelcome() {
    welcome_.init(GUIDE_URL, ui::tr("core.onboarding_welcome_title"), ui::tr("core.onboarding_welcome_text"));
    welcome_.setHint(ui::tr("core.onboarding_any_key"));
    ViewStack::instance().push(&welcome_);
}

void OnboardingView::onNameSaved(const char* text) {
    if (!settings::saveBadgeName(text)) showToastError(ui::tr("core.failed"));
    name_ = text ? text : "";
}

void OnboardingView::onWifiResult(WifiRequestResult result) {
    const bool connected = result == WifiRequestResult::CONNECTED;
    if (!waitingForWifi_) {
        if (connected) WifiHandlers::instance().release();
        return;
    }
    waitingForWifi_ = false;
    if (connected) {
        wifiHeld_ = true;
        syncTimeOverWifi();
        releaseWifi();
    }
    enter(nextOnboardingStep(OnboardingStep::WIFI, connected));
}

void OnboardingView::releaseWifi() {
    if (!wifiHeld_) return;
    wifiHeld_ = false;
    WifiHandlers::instance().release();
}

void OnboardingView::recordOffered() {
    if (!recordOffer_) return;
    core::NvsScope nvs(ONBOARDING_NVS_NAMESPACE, NVS_READWRITE);
    if (!nvs || nvs_set_u8(nvs, ONBOARDING_NVS_KEY_OFFERED, 1) != ESP_OK || nvs.commit() != ESP_OK) {
        LOG_W(TAG, "Offered flag not stored");
    }
}

InputResult OnboardingView::onKey(char key) {
    if (key != KEY_YES && key != KEY_NO) return InfoView::onKey(key);
    const bool yes = key == KEY_YES;

    switch (step_) {
        case OnboardingStep::PROMPT:
            recordOffered();
            if (!yes) return InputResult::REQUEST_POP;
            break;
        case OnboardingStep::WIFI:
            if (waitingForWifi_) return InputResult::CONSUMED;
            if (yes) {
                waitingForWifi_ = true;
                requestWifiConnection(onWifiConnection, this);
                return InputResult::CONSUMED;
            }
            break;
        case OnboardingStep::BEACON: {
            auto& transfer = msg::MessageTransfer::instance();
            if (yes && !name_.empty()) transfer.setBeaconName(name_.c_str());
            if (!transfer.setBeaconEnabled(yes)) showToastError(ui::tr("core.ble_start_failed"));
            break;
        }
        default:
            return InputResult::CONSUMED;
    }
    enter(nextOnboardingStep(step_, false));
    return InputResult::CONSUMED;
}

void OnboardingView::onTick(uint32_t nowMs) {
    InfoView::onTick(nowMs);
    if (!childOpen_) return;
    // The timezone step ends with the daylight saving question over this view.
    const IView* modal = ViewStack::instance().getModal();
    if (modal && !modal->isNotice()) return;
    childOpen_ = false;
    enter(nextOnboardingStep(step_, false));
}

void OnboardingView::onExit() {
    InfoView::onExit();
    step_ = OnboardingStep::DONE;
    childOpen_ = false;
    waitingForWifi_ = false;
    releaseWifi();
}

#if FEATURE_AGENT_DEBUG
/// Stack depth of the unlocked screen, which lies on the lock screen (the root).
constexpr uint8_t UNLOCKED_SCREEN_DEPTH = 2;

std::atomic<bool> s_debugRunRequested{false};

/** \brief Whether the lock screen or the unlocked screen is shown, with nothing over it. */
bool homeScreenShown() {
    const auto& stack = ViewStack::instance();
    if (stack.hasModal()) return false;
    return stack.depth() == 1 || (stack.depth() == UNLOCKED_SCREEN_DEPTH && !isBadgeLocked());
}
#endif

} // namespace

void startOnboarding(bool recordOffer) {
    s_onboarding.start(recordOffer);
    ViewStack::instance().push(&s_onboarding);
}

bool onboardingInLanguageStep() {
    return s_onboarding.inLanguageStep();
}

void resumeOnboardingAfterLanguage() {
    s_onboarding.resumeAfterLanguage();
}

bool onboardingOffered() {
    core::NvsScope nvs(ONBOARDING_NVS_NAMESPACE, NVS_READONLY);
    uint8_t offered = 0;
    return nvs && nvs_get_u8(nvs, ONBOARDING_NVS_KEY_OFFERED, &offered) == ESP_OK && offered != 0;
}

#if FEATURE_AGENT_DEBUG
void onboardingDebugProcess() {
    if (!s_debugRunRequested.exchange(false)) return;
    if (homeScreenShown()) startOnboarding(false);
}

bool debugRequestOnboarding() {
    if (!homeScreenShown()) return false;
    s_debugRunRequested = true;
    return true;
}
#endif

} // namespace cdc::ui
