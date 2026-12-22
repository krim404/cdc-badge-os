/**
 * \file
 * \brief USB HID keyboard module: lifecycle, keyboard-provider arbitration and UI.
 */

#include "mod_usbhid/UsbHidModule.h"
#include "mod_usbhid/UsbHidKeyboard.h"
#include "cdc_core/IKeyboardProvider.h"
#include "cdc_core/ModuleRegistry.h"
#include "cdc_core/ServiceRegistry.h"
#include "cdc_core/UsbManager.h"
#include "cdc_core/UsbServiceManager.h"
#include "cdc_ui/I18n.h"
#include "cdc_ui/ViewStack.h"
#include "cdc_views/ListView.h"
#include "cdc_views/ToastView.h"
#include "cdc_views/RenderHelpers.h"
#include "cdc_hal/IDisplay.h"
#include "cdc_os_ui/KeyboardLayoutUi.h"
#include "cdc_ui/LayoutSetting.h"
#include "cdc_log.h"
#include "serial_cmd/ICommandRegistry.h"
#include "serial_cmd/SubCommand.h"
#include "serial_cmd/Console.h"
#include <goodisplay/gdey029T94.h>

static const char* TAG = "USBHID";

namespace cdc::mod_usbhid {

/** \brief Command group name of the USB keyboard shell command. */
static constexpr const char* CMD_MODULE = "usbhid";

constexpr ui::I18nEntry kStrings[] = {
    {"mod_usbhid.title",          "USB Keyboard"},
    {"mod_usbhid.connection",     "Connection"},
    {"mod_usbhid.waiting",        "Waiting for host"},
    {"mod_usbhid.not_registered", "Not active"},
};

static void registerStrings() {
    ui::I18n::instance().registerEnglishTable(kStrings, std::size(kStrings));
}

/** \brief Status view showing USB HID connection state, Unicode method and keyboard layout. */
class UsbHidStatusView : public ui::ViewBase {
public:
    void onEnter(void* context) override {
        (void)context;
        dirty_ = true;
    }

    void onTick(uint32_t nowMs) override {
        if (nowMs - lastUpdate_ >= 1000) {
            lastUpdate_ = nowMs;
            markDirty();
        }
    }

    void render(bool partial) override {
        auto* display = hal::getDisplayInstance();
        if (!display) return;
        auto* gfx = static_cast<Gdey029T94*>(display->getNativeHandle());
        if (!gfx) return;

        const uint16_t width = display->getWidth();
        const uint16_t height = display->getHeight();

        if (!partial) gfx->fillScreen(EPD_WHITE);
        gfx->setFont(nullptr);  // 6x8 built-in (CP437)
        gfx->setTextColor(EPD_BLACK);
        gfx->setTextSize(1);

        ui::render::drawHeaderLeft(gfx, ui::tr("mod_usbhid.title"), 8, 6, width);

        auto& kb = UsbHidKeyboard::instance();

        gfx->setCursor(8, 30);
        ui::render::printText(gfx, ui::tr("mod_usbhid.connection"));
        ui::render::printText(gfx, ": ");
        const char* state = kb.isConnected()       ? ui::tr("core.connected")
                            : kb.isRegistered()     ? ui::tr("mod_usbhid.waiting")
                                                    : ui::tr("mod_usbhid.not_registered");
        ui::render::printText(gfx, state);

        gfx->setCursor(8, 48);
        ui::render::printText(gfx, ui::tr("core.unicode_method"));
        ui::render::printText(gfx, ": ");
        ui::render::printText(gfx, ui::unicodeMethodLabel(kb.getUnicodeMethod()));

        gfx->setCursor(8, 66);
        ui::render::printText(gfx, ui::tr("core.kbd_layout"));
        ui::render::printText(gfx, ": ");
        ui::render::printText(gfx, ui::LayoutSetting::host().label().c_str());

        ui::render::drawFooterBar(gfx, width, height, nullptr, getFooterHint());
        clearDirty();
    }

    ui::InputResult onKey(char key) override {
        if (key == 'N') return ui::InputResult::REQUEST_POP;
        return ui::InputResult::IGNORED;
    }

    const char* getName() const override { return "UsbHidStatusView"; }
    const char* getFooterHint() const override { return ui::tr("core.hint_back"); }

private:
    uint32_t lastUpdate_ = 0;
};

/** \brief Static UI objects for USB HID menu navigation. */
static ui::ListView s_menuView;
static UsbHidStatusView s_statusView;
static bool s_viewsInitialized = false;

enum MenuItem {
    MENU_STATUS = 0,
    MENU_UNICODE,
    MENU_LAYOUT,
    MENU_COUNT
};

static ui::ListItem s_menuItems[MENU_COUNT];

/** \brief Handles top-level USB HID menu selection. */
static void onMenuSelect(uint16_t index, void* userData) {
    (void)userData;
    switch (index) {
        case MENU_STATUS:
            ui::ViewStack::instance().push(&s_statusView);
            break;
        case MENU_UNICODE:
            ui::openUnicodeMethodMenu(UsbHidKeyboard::instance());
            break;
        case MENU_LAYOUT:
            ui::openKeyboardLayoutMenu(ui::LayoutSetting::host(), ui::tr("core.kbd_layout"));
            break;
    }
}

/** \brief Builds the top-level USB HID menu entries. */
static void rebuildMenu() {
    s_menuItems[MENU_STATUS] = {ui::tr("core.status"), 0, false, nullptr};
    s_menuItems[MENU_UNICODE] = {ui::tr("core.unicode_method"), 0, false, nullptr};
    s_menuItems[MENU_LAYOUT] = {ui::tr("core.kbd_layout"), 0, false, nullptr};
    s_menuView.init(ui::tr("mod_usbhid.title"), s_menuItems, MENU_COUNT);
}

/** \brief USBHID UNICODE [method] - the Unicode input method, like its menu. */
static void cmdUnicode(const char* args) { ui::unicodeMethodCommand(UsbHidKeyboard::instance(), "USBHID", args); }

/** \brief USBHID LAYOUT [AUTO|US|<code>] - the host keyboard layout, like its menu. */
static void cmdLayout(const char* args) { ui::keyboardLayoutCommand(ui::LayoutSetting::host(), "USBHID", args); }

static const serial::SubCommand kUsbHidSubs[] = {
    {"UNICODE", ui::UNICODE_COMMAND_ARGS, ui::UNICODE_COMMAND_HELP, cmdUnicode},
    {"LAYOUT", ui::LAYOUT_COMMAND_ARGS, ui::HOST_LAYOUT_COMMAND_HELP, cmdLayout},
    {nullptr, nullptr, nullptr, nullptr},
};

static void cmdUsbHid(const char* args) { serial::dispatchSubCommand("USBHID", args, kUsbHidSubs); }

UsbHidModule& UsbHidModule::instance() {
    static UsbHidModule inst;
    return inst;
}

bool UsbHidModule::init() {
    LOG_I(TAG, "Initializing USB HID keyboard module");
    registerStrings();
    core::ModuleRegistry::instance().registerModule(this);
    core::UsbServiceManager::instance().registerModuleService("kbd", "mod_usbhid.title",
                                                              getName(), {1, 0}, "otphid");
    state_ = core::ServiceState::INITIALIZED;
    return true;
}

bool UsbHidModule::start() {
    if (state_ != core::ServiceState::INITIALIZED &&
        state_ != core::ServiceState::STOPPED) {
        return false;
    }

    if (!UsbHidKeyboard::instance().registerUsb()) {
        // No endpoint slot and no CCID interface to borrow one from. Return
        // false cleanly; the Expert menu classifies this as UsbBudgetFull and
        // shows core.usb_no_free_slot.
        LOG_W(TAG, "Start aborted: no free USB HID slot");
        return false;
    }

    core::ServiceRegistry::instance().provide<core::IKeyboardProvider>(
        core::ServiceType::WIRED_KEYBOARD, &UsbHidKeyboard::instance());
    if (!serial::getCommandRegistry().registerCommand(
            {"USBHID", "USB keyboard: UNICODE/LAYOUT", cmdUsbHid, CMD_MODULE, true, kUsbHidSubs})) {
        LOG_W(TAG, "USBHID command not registered");
    }

    state_ = core::ServiceState::STARTED;
    return true;
}

void UsbHidModule::stop() {
    serial::getCommandRegistry().unregisterModule(CMD_MODULE);
    core::ServiceRegistry::instance().withdraw<core::IKeyboardProvider>(
        core::ServiceType::WIRED_KEYBOARD, &UsbHidKeyboard::instance());
    UsbHidKeyboard::instance().unregisterUsb();
    state_ = core::ServiceState::STOPPED;
}

uint8_t UsbHidModule::getMenuItems(core::ModuleMenuItem* items, uint8_t maxItems) {
    if (!items || maxItems == 0) return 0;

    items[0] = {ui::tr("mod_usbhid.title"), 56, []() -> ui::IView* {
        if (!s_viewsInitialized) {
            s_menuView.setOnSelect(onMenuSelect);
            s_viewsInitialized = true;
        }
        rebuildMenu();
        return &s_menuView;
    }, nullptr, "mod_usbhid", core::MenuLocation::USB_MENU, nullptr, "usb.keyboard"};

    return 1;
}

} // namespace cdc::mod_usbhid

/**
 * \brief Registers the USB HID keyboard module with the global module registry.
 */
extern "C" void mod_usbhid_register() {
    cdc::core::ModuleRegistry::instance().registerInitializer([]() {
        auto& module = cdc::mod_usbhid::UsbHidModule::instance();
        module.init();
        // Default-disabled: ModuleRegistry starts it only when enabled.
    });
}
