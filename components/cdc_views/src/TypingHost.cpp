/**
 * \file
 * \brief Choice and display of the host that receives typed text.
 */

#include "cdc_views/TypingHost.h"
#include "cdc_views/ListView.h"
#include "cdc_views/ToastView.h"
#include "cdc_hal/IBluetoothController.h"
#include "cdc_ui/I18n.h"
#include "cdc_ui/ViewStack.h"

#include <algorithm>
#include <cstdio>

namespace cdc::ui {

using core::IKeyboardProvider;

namespace {

/// Hosts the list offers; the badge holds fewer connections.
constexpr uint8_t MAX_HOSTS = 4;
/// Longest hint the footer shows, with its terminator.
constexpr size_t HINT_SIZE = 64;

IKeyboardProvider::TypingHost s_hosts[MAX_HOSTS];
char s_labels[MAX_HOSTS][hal::BLE_ADDR_TEXT_SIZE];
ListItem s_items[MAX_HOSTS];
void (*s_onChosen)(void*) = nullptr;
void* s_userData = nullptr;

ListView& hostView() {
    static ListView view;
    return view;
}

void onHostSelect(uint16_t index, void*) {
    if (ViewStack::instance().current() != &hostView() || index >= MAX_HOSTS) return;
    ViewStack::instance().pop();
    auto* kb = core::getKeyboard();
    if (!kb || !kb->chooseTypingHost(s_hosts[index])) {
        showToastError(tr("core.ble_not_connected"));
        return;
    }
    s_onChosen(s_userData);
}

}  // namespace

bool chooseTypingHost(const IKeyboardProvider& kb, void (*onChosen)(void*), void* userData) {
    const uint8_t count = std::min(kb.typingHosts(s_hosts, MAX_HOSTS), MAX_HOSTS);
    if (count <= 1) return false;
    for (uint8_t i = 0; i < count; ++i) {
        hal::formatBleAddr(s_hosts[i].addr, s_labels[i]);
        s_items[i] = {s_labels[i]};
    }
    s_onChosen = onChosen;
    s_userData = userData;
    hostView().init(tr("core.type_host_title"), s_items, count);
    hostView().setOnSelect(onHostSelect);
    ViewStack::instance().push(&hostView());
    return true;
}

const char* typeHint(const IKeyboardProvider& kb, const char* plainKey, const char* hostKey) {
    IKeyboardProvider::TypingHost host;
    if (kb.typingHosts(&host, 1) != 1) return tr(plainKey);
    static char hint[HINT_SIZE];
    char addr[hal::BLE_ADDR_TEXT_SIZE];
    hal::formatBleAddr(host.addr, addr);
    snprintf(hint, sizeof(hint), tr(hostKey), addr);
    return hint;
}

} // namespace cdc::ui
