/**
 * \file
 * \brief Settings > Bluetooth: "Connect device" (scan for devices a client
 *        driver handles and pair one) and "Connected devices" (the paired
 *        client devices: connect, disconnect, forget).
 */

#include "AppUiInternal.h"
#include "cdc_bleclient/BleClientManager.h"
#include "cdc_core/Cp437.h"
#include "cdc_hal/IBluetoothController.h"
#include "cdc_views/KeyCodes.h"
#include "cdc_views/RenderHelpers.h"
#include "cdc_log.h"

#include <cstdio>
#include <cstring>
#include "esp_attr.h"
#include "esp_timer.h"

namespace cdc::ui {

namespace {

const char* TAG = "BleClientUi";

using bleclient::BleClientManager;
using bleclient::IBleClientDriver;

constexpr uint8_t MAX_SCAN = hal::IBluetoothController::MAX_SCAN_RESULTS;
constexpr uint8_t MAX_DEVICES = bleclient::BleClientRegistry::CAPACITY;
constexpr uint32_t SCAN_TIMEOUT_MS = 8000;
/// The candidate list opens at the latest this long after the scan started.
constexpr uint32_t SCAN_DEADLINE_MS = SCAN_TIMEOUT_MS + 1000;
constexpr size_t LABEL_SIZE = 48;
constexpr size_t STATUS_SIZE = 64;

// --- Candidate scan ---------------------------------------------------------

/// A scanned device with the driver that handles it.
struct Candidate {
    const hal::BleScanResult* device;
    const IBleClientDriver* driver;
};

EXT_RAM_BSS_ATTR hal::BleScanResult s_scan[MAX_SCAN];
EXT_RAM_BSS_ATTR Candidate s_candidates[MAX_SCAN];
EXT_RAM_BSS_ATTR ListItem s_candidateItems[MAX_SCAN];
uint8_t s_candidateCount = 0;
ListView* s_candidateView = nullptr;
bool s_scanPending = false;
uint32_t s_scanStartMs = 0;

// --- Pairing status ---------------------------------------------------------

/**
 * \brief Shows the progress of a client pairing; the code prompt appears over
 *        it. N cancels the pairing.
 */
class BleClientPairView : public ViewBase {
public:
    void start(const Candidate& c) {
        core::cp437::displaySafe(c.device->name, name_, sizeof(name_));
        shown_ = BleClientManager::PairState::IDLE;
        dirty_ = true;
    }

    void onTick(uint32_t nowMs) override {
        (void)nowMs;
        const auto state = BleClientManager::instance().pairState();
        if (state == BleClientManager::PairState::DONE) {
            BleClientManager::instance().endPairing();
            ViewStack::instance().pop();
            showToastSuccess(tr("core.blec_paired"));
            return;
        }
        if (state == BleClientManager::PairState::FAILED) {
            BleClientManager::instance().endPairing();
            ViewStack::instance().pop();
            showToastError(tr("core.blec_pair_failed"));
            return;
        }
        if (state != shown_) {
            shown_ = state;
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
        gfx->setTextColor(EPD_BLACK);
        gfx->setTextSize(1);
        render::drawHeaderLeft(gfx, tr("core.blec_connect"), MARGIN, TITLE_Y, width);
        gfx->fillRect(0, NAME_Y - 2, width, height - NAME_Y - FOOTER_RESERVE, EPD_WHITE);
        gfx->setCursor(MARGIN, NAME_Y);
        render::printText(gfx, name_);
        gfx->setCursor(MARGIN, STATUS_Y);
        render::printText(gfx, tr(shown_ == BleClientManager::PairState::SECURING
                                      ? "core.blec_pairing"
                                      : "core.blec_connecting"));
        render::drawFooterBar(gfx, width, height, nullptr, tr("core.hint_back"), true);
        dirty_ = false;
    }

    InputResult onKey(char key) override {
        if (key != KEY_NO) return InputResult::IGNORED;
        BleClientManager::instance().endPairing();
        return InputResult::REQUEST_POP;
    }

    InputResult onCancel() override {
        BleClientManager::instance().endPairing();
        return InputResult::REQUEST_POP;
    }

    const char* getName() const override { return "BleClientPairView"; }

private:
    static constexpr int MARGIN = 10;
    static constexpr int TITLE_Y = 5;
    static constexpr int NAME_Y = 40;
    static constexpr int STATUS_Y = 60;
    static constexpr int FOOTER_RESERVE = 16;

    char name_[sizeof(hal::BleScanResult::name)] = {};
    BleClientManager::PairState shown_ = BleClientManager::PairState::IDLE;
};

BleClientPairView s_pairView;

/**
 * \brief Renders a candidate: signal bars, class, name, RSSI.
 */
bool renderCandidateRow(Gdey029T94* gfx, const ListItem& item, uint16_t index, int x, int y, int w,
                        int h, bool selected, void* userCtx) {
    (void)index;
    (void)h;
    (void)userCtx;
    if (!gfx || !item.userData) return false;
    const auto* c = static_cast<const Candidate*>(item.userData);
    gfx->setFont(nullptr);
    gfx->setTextSize(1);
    const int baseline = y + 6;
    drawSignalBars(gfx, x + 4, baseline - 6, c->device->rssi, selected, BLE_SIGNAL_RANGE);
    gfx->setCursor(x + 22, baseline);
    render::printText(gfx, item.label);
    char rssi[8];
    snprintf(rssi, sizeof(rssi), "%d", c->device->rssi);
    int16_t x1, y1;
    uint16_t rw, rh;
    gfx->getTextBounds(rssi, 0, 0, &x1, &y1, &rw, &rh);
    gfx->setCursor(x + w - rw - 4, baseline);
    gfx->print(rssi);
    return true;
}

EXT_RAM_BSS_ATTR char s_candidateLabels[MAX_SCAN][LABEL_SIZE];

void onCandidateSelect(uint16_t index, void* userData) {
    (void)userData;
    if (index >= s_candidateCount) return;
    auto& mgr = BleClientManager::instance();
    if (mgr.linkBusy()) {
        showToastError(tr("core.blec_busy"));
        return;
    }
    if (!mgr.pair(*s_candidates[index].device)) {
        showToastError(tr(mgr.registryFull() ? "core.blec_full" : "core.blec_pair_failed"));
        return;
    }
    s_pairView.start(s_candidates[index]);
    ViewStack::instance().push(&s_pairView);
}

/**
 * \brief Lists the devices of the finished scan that a driver handles.
 */
void showCandidates() {
    auto* ble = hal::getBluetoothControllerInstance();
    const uint8_t n = ble ? ble->getScanResults(s_scan, MAX_SCAN) : 0;
    hideToast();

    s_candidateCount = 0;
    auto& mgr = BleClientManager::instance();
    for (uint8_t i = 0; i < n; ++i) {
        const IBleClientDriver* driver = mgr.driverFor(s_scan[i]);
        if (!driver) continue;
        s_candidates[s_candidateCount++] = {&s_scan[i], driver};
    }
    // Strongest signal first.
    for (uint8_t i = 0; i < s_candidateCount; ++i) {
        for (uint8_t j = i + 1; j < s_candidateCount; ++j) {
            if (s_candidates[j].device->rssi > s_candidates[i].device->rssi) {
                const Candidate t = s_candidates[i];
                s_candidates[i] = s_candidates[j];
                s_candidates[j] = t;
            }
        }
    }
    LOG_I(TAG, "%u of %u scanned devices have a driver", s_candidateCount, n);
    if (s_candidateCount == 0) {
        showToastInfo(tr("core.ble_no_devices"));
        return;
    }

    for (uint8_t i = 0; i < s_candidateCount; ++i) {
        char name[sizeof(hal::BleScanResult::name)];
        core::cp437::displaySafe(s_candidates[i].device->name, name, sizeof(name));
        snprintf(s_candidateLabels[i], LABEL_SIZE, "%s: %s", s_candidates[i].driver->classLabel(), name);
        s_candidateItems[i] = {s_candidateLabels[i], 0, false, &s_candidates[i]};
    }
    if (!s_candidateView) {
        s_candidateView = new ListView();
        s_candidateView->setItemRenderer(renderCandidateRow, nullptr);
        s_candidateView->setOnSelect(onCandidateSelect);
    }
    s_candidateView->init(tr("core.blec_connect"), s_candidateItems, s_candidateCount);
    ViewStack::instance().push(s_candidateView);
}

// --- Paired devices ---------------------------------------------------------

BleClientManager::DeviceInfo s_devices[MAX_DEVICES];
ListItem s_deviceItems[MAX_DEVICES];
EXT_RAM_BSS_ATTR char s_deviceLabels[MAX_DEVICES][LABEL_SIZE];
uint8_t s_deviceCount = 0;
ListView* s_deviceView = nullptr;

/// Actions on one device.
enum class DeviceAction : uint8_t { STATUS, CONNECT, FORGET };
constexpr uint8_t DEVICE_ACTION_COUNT = 3;
ListItem s_actionItems[DEVICE_ACTION_COUNT];
EXT_RAM_BSS_ATTR char s_actionStatus[STATUS_SIZE];
EXT_RAM_BSS_ATTR char s_actionTitle[LABEL_SIZE];
ListView* s_actionView = nullptr;
int s_actionSlot = -1;

void rebuildDeviceList();

const char* classLabelOf(uint8_t classId) {
    const IBleClientDriver* d = BleClientManager::instance().driverOfClass(classId);
    return d ? d->classLabel() : tr("core.blec_unknown_class");
}

/**
 * \brief Builds the actions of the selected device: status, connect or
 *        disconnect, forget.
 */
void buildActions() {
    const BleClientManager::DeviceInfo* info = nullptr;
    for (uint8_t i = 0; i < s_deviceCount; ++i) {
        if (s_devices[i].slot == s_actionSlot) info = &s_devices[i];
    }
    if (!info || !s_actionView) return;

    if (!info->bonded) {
        snprintf(s_actionStatus, sizeof(s_actionStatus), "%s", tr("core.blec_not_paired"));
    } else if (!info->connected ||
               !BleClientManager::instance().describe(info->slot, s_actionStatus, sizeof(s_actionStatus))) {
        snprintf(s_actionStatus, sizeof(s_actionStatus), "%s",
                 tr(info->connected ? "core.blec_connected" : "core.ble_not_connected"));
    }
    const bool on = info->device.autoReconnect;
    s_actionItems[0] = {s_actionStatus, 0, false, nullptr};
    s_actionItems[1] = {tr(on ? "core.blec_disconnect" : "core.blec_reconnect"), 0, !info->bonded,
                        nullptr};
    s_actionItems[2] = {tr("core.blec_forget"), 0, false, nullptr};
    s_actionView->init(s_actionTitle, s_actionItems, DEVICE_ACTION_COUNT);
}

void onForgetConfirmed(void*) {
    BleClientManager::instance().forget(s_actionSlot);
    showToastSuccess(tr("core.deleted"));
    if (ViewStack::instance().current() == s_actionView) ViewStack::instance().pop();
    rebuildDeviceList();
}

void onActionSelect(uint16_t index, void* userData) {
    (void)userData;
    const BleClientManager::DeviceInfo* info = nullptr;
    for (uint8_t i = 0; i < s_deviceCount; ++i) {
        if (s_devices[i].slot == s_actionSlot) info = &s_devices[i];
    }
    if (!info) return;
    switch (static_cast<DeviceAction>(index)) {
        case DeviceAction::STATUS:
            return;
        case DeviceAction::CONNECT: {
            if (!info->bonded) {
                showToastError(tr("core.blec_not_paired"));
                return;
            }
            const bool on = !info->device.autoReconnect;
            BleClientManager::instance().setConnected(s_actionSlot, on);
            showToastInfo(tr(on ? "core.blec_reconnecting" : "core.blec_disconnected"));
            rebuildDeviceList();
            s_actionView->preservePosition();
            buildActions();
            return;
        }
        case DeviceAction::FORGET:
            askConfirm(tr("core.ble_forget_one"), onForgetConfirmed);
            return;
    }
}

void onDeviceSelect(uint16_t index, void* userData) {
    (void)userData;
    if (index >= s_deviceCount) return;
    s_actionSlot = s_devices[index].slot;
    snprintf(s_actionTitle, sizeof(s_actionTitle), "%s", s_deviceLabels[index]);
    if (!s_actionView) {
        s_actionView = new ListView();
        s_actionView->setOnSelect(onActionSelect);
    }
    buildActions();
    ViewStack::instance().push(s_actionView);
}

void rebuildDeviceList() {
    s_deviceCount = BleClientManager::instance().devices(s_devices, MAX_DEVICES);
    for (uint8_t i = 0; i < s_deviceCount; ++i) {
        char name[bleclient::ClientDevice::NAME_SIZE];
        core::cp437::displaySafe(s_devices[i].device.name, name, sizeof(name));
        snprintf(s_deviceLabels[i], LABEL_SIZE, "%s: %s", classLabelOf(s_devices[i].device.classId), name);
        s_deviceItems[i] = {s_deviceLabels[i], static_cast<uint8_t>(s_devices[i].connected ? '*' : 0),
                            !s_devices[i].bonded, nullptr};
        s_deviceItems[i].alt = s_devices[i].connected ? tr("core.connected") : nullptr;
    }
    if (s_deviceView) {
        s_deviceView->preservePosition();
        s_deviceView->init(tr("core.blec_devices"), s_deviceItems, s_deviceCount);
        s_deviceView->setEmptyText(tr("core.blec_no_devices"));
    }
}

}  // namespace

void showBleClientConnect() {
    auto* ble = hal::getBluetoothControllerInstance();
    if (!ble || !ble->isEnabled()) {
        showToastError(tr("core.hw_not_available"));
        return;
    }
    auto& mgr = BleClientManager::instance();
    if (mgr.linkBusy()) {
        showToastError(tr("core.blec_busy"));
        return;
    }
    if (s_scanPending) return;
    showToastInfo(tr("core.ble_scanning"), 0);
    if (!ble->startScan(SCAN_TIMEOUT_MS)) {
        hideToast();
        showToastError(tr("core.failed"));
        return;
    }
    s_scanPending = true;
    s_scanStartMs = static_cast<uint32_t>(esp_timer_get_time() / 1000);
}

void showBleClientDevices() {
    auto* ble = hal::getBluetoothControllerInstance();
    if (!ble || !ble->isEnabled()) {
        showToastError(tr("core.hw_not_available"));
        return;
    }
    if (!s_deviceView) {
        s_deviceView = new ListView();
        s_deviceView->setOnSelect(onDeviceSelect);
    }
    rebuildDeviceList();
    s_deviceView->init(tr("core.blec_devices"), s_deviceItems, s_deviceCount);
    s_deviceView->setEmptyText(tr("core.blec_no_devices"));
    ViewStack::instance().push(s_deviceView);
}

void bleClientMenuProcess(uint32_t nowMs) {
    if (!s_scanPending) return;
    auto* ble = hal::getBluetoothControllerInstance();
    // Y or N on the scanning toast cancels the scan.
    if (!isToastShown()) {
        s_scanPending = false;
        if (ble) ble->stopScan();
        return;
    }
    // Signed: the scan start is stamped after this tick's nowMs was taken.
    if (ble && !ble->isScanComplete() &&
        static_cast<int32_t>(nowMs - s_scanStartMs) <= static_cast<int32_t>(SCAN_DEADLINE_MS)) {
        return;
    }
    s_scanPending = false;
    showCandidates();
}

}  // namespace cdc::ui
