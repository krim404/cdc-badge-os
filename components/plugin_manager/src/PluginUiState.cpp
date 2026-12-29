#include "plugin_manager/PluginUiState.h"
#include "plugin_manager/PluginManager.h"
#include "plugin_manager/PluginDescription.h"
#include "cdc_core/ModuleRegistry.h"
#include "cdc_core/StringUtils.h"
#include "cdc_ui/ViewStack.h"
#include "host_str_conv.h"
#include "cdc_log.h"

#include <mbedtls/platform_util.h>

#include <algorithm>
#include <cstring>
#include <limits>
#include <string>

extern "C" void* plg_get_active_plugin(void);
extern "C" void plg_key_access_abort(void);

namespace cdc::plugin_manager {

namespace {

bool onViewStack(const cdc::ui::IView* view)
{
    auto& vs = cdc::ui::ViewStack::instance();
    for (uint8_t i = 0; i < vs.depth(); ++i) {
        if (vs.at(i) == view) return true;
    }
    return false;
}

constexpr const char* TAG = "PLG_UI";

/// user_data of the PIN entry action: digits confirmed, attempt limit reached.
constexpr uint32_t kPinConfirmed = 1;
constexpr uint32_t kPinLockedOut = 2;

cdc::ui::ConfirmView::Icon toConfirmIcon(uint8_t icon)
{
    switch (icon) {
        case UI_ICON_ERROR: return cdc::ui::ConfirmView::Icon::ERROR;
        case UI_ICON_ALERT: return cdc::ui::ConfirmView::Icon::WARNING;
        default:            return cdc::ui::ConfirmView::Icon::QUESTION;
    }
}

// Single recursive mutex shared by every plugin list view. Only one plugin
// list is the current top view at a time, and all edits target that list, so
// one process-lifetime lock suffices. It serialises the plg_tick-task buffer
// swaps against the UI-task render/key reads (see ListView::setEditMutex).
SemaphoreHandle_t listEditMutex()
{
    static SemaphoreHandle_t m = xSemaphoreCreateRecursiveMutex();
    return m;
}

// Same idea for the plugin canvas: host calls on the plg_tick task mutate the
// display list and arenas while the UI task replays them in render(). One
// process-lifetime lock, since only one plugin canvas exists at a time.
SemaphoreHandle_t canvasEditMutex()
{
    static SemaphoreHandle_t m = xSemaphoreCreateRecursiveMutex();
    return m;
}

// Guards the action queue: view callbacks fire on whichever task dispatches
// keys or changes the view stack, the plg_tick task drains the queue.
SemaphoreHandle_t actionQueueMutex()
{
    static SemaphoreHandle_t m = xSemaphoreCreateMutex();
    return m;
}

}  // namespace

PluginUiState& PluginUiState::instance() noexcept
{
    static PluginUiState s;
    return s;
}

// --- View-callback trampolines ---------------------------------------------

uint32_t PluginUiState::ListState::itemId(uint16_t index) const
{
    cdc::core::RecursiveMutexGuard guard(listEditMutex());
    return (index < count && item_ids) ? item_ids[index] : 0;
}

void PluginUiState::onListSelect(uint16_t index, void* userData)
{
    auto* state = static_cast<ListState*>(userData);
    if (!state) {
        auto& s = instance();
        state = s.list_.get();
    }
    if (!state) return;
    const uint32_t item_id = state->itemId(index);
    uint32_t action  = state->select_action_id;
    instance().queueAction(action, index, item_id);
}

int PluginUiState::setViewEmpty(const char* text)
{
    // The UI task reads the text under the stack mutex.
    cdc::ui::ViewStack::Guard guard(cdc::ui::ViewStack::Guard::WAIT_FOREVER);
    if (!list_ || !list_->view) return HOST_ERR_NOT_FOUND;
    if (!text || *text == '\0') {
        list_->view->setEmptyText(nullptr);
        list_->empty_buf.reset();
        return HOST_OK;
    }
    std::string cp = toDisplay(text);
    auto buf = psramAlloc<char>(cp.size() + 1);
    if (!buf) return HOST_ERR_NO_MEMORY;
    std::memcpy(buf.get(), cp.c_str(), cp.size() + 1);
    list_->view->setEmptyText(buf.get());
    list_->empty_buf = std::move(buf);
    return HOST_OK;
}

int PluginUiState::setViewFooter(const char* hint)
{
    // The UI task reads the text under the stack mutex.
    cdc::ui::ViewStack::Guard guard(cdc::ui::ViewStack::Guard::WAIT_FOREVER);
    auto* top = cdc::ui::ViewStack::instance().current();
    if (!top) return HOST_ERR_NOT_FOUND;

    PsramUniquePtr<char>* slot = nullptr;
    if (list_ && list_->view && top == list_->view.get())        slot = &list_->footer_buf;
    else if (confirm_.view && top == confirm_.view.get())        slot = &confirm_.footer_buf;
    else if (input_.t9_view && top == input_.t9_view.get())      slot = &input_.footer_buf;
    else if (input_.pin_view && top == input_.pin_view.get())    slot = &input_.footer_buf;
    else if (input_.slider_view && top == input_.slider_view.get()) slot = &input_.footer_buf;
    else if (input_.date_view && top == input_.date_view.get())  slot = &input_.footer_buf;
    else if (input_.time_view && top == input_.time_view.get())  slot = &input_.footer_buf;
    else if (input_.color_view && top == input_.color_view.get()) slot = &input_.footer_buf;
    else if (canvas_.view && top == canvas_.view.get())          slot = &canvas_.footer_buf;
    if (!slot) return HOST_ERR_NOT_FOUND;

    if (!hint || *hint == '\0') {
        top->setFooterHint(nullptr);
        slot->reset();
        return HOST_OK;
    }
    std::string cp = toDisplay(hint);
    auto buf = psramAlloc<char>(cp.size() + 1);
    if (!buf) return HOST_ERR_NO_MEMORY;
    std::memcpy(buf.get(), cp.c_str(), cp.size() + 1);
    top->setFooterHint(buf.get());
    *slot = std::move(buf);
    return HOST_OK;
}

int PluginUiState::setViewLifecycle(uint32_t hide_action_id, uint32_t show_action_id)
{
    auto* top = cdc::ui::ViewStack::instance().current();
    if (!ownsView(top)) return HOST_ERR_NOT_FOUND;
    return setViewHooks(top, hide_action_id, show_action_id) ? HOST_OK : HOST_ERR_NO_MEMORY;
}

bool PluginUiState::setViewHooks(cdc::ui::IView* view, uint32_t hide_action_id,
                                 uint32_t show_action_id)
{
    {
        // Lock order: stack mutex before actionQueueMutex(), as in the key dispatch.
        cdc::ui::ViewStack::Guard stackGuard(cdc::ui::ViewStack::Guard::WAIT_FOREVER);
        cdc::core::MutexGuard guard(actionQueueMutex());
        ViewHooks* slot = nullptr;
        for (auto& h : view_hooks_) {
            if (h.view == view) { slot = &h; break; }
        }
        // A slot is free once its view is gone from the plugin or the stack.
        for (auto& h : view_hooks_) {
            if (slot) break;
            if (!h.view || !ownsView(h.view) || !onViewStack(h.view)) slot = &h;
        }
        if (!slot) return false;
        *slot = ViewHooks{view, hide_action_id, show_action_id};
    }
    // setLifecycleHooks is a virtual IView no-op overridden by ViewBase, so the
    // view stores the hooks itself - no need to enumerate plugin view types.
    view->setLifecycleHooks(hide_action_id ? &onViewHide : nullptr,
                            show_action_id ? &onViewShow : nullptr, view);
    return true;
}

void PluginUiState::moveViewHooks(cdc::ui::IView* from, cdc::ui::IView* to)
{
    ViewHooks moved{};
    {
        cdc::core::MutexGuard guard(actionQueueMutex());
        for (auto& h : view_hooks_) {
            if (h.view == from) {
                moved = h;
                h = ViewHooks{};
                break;
            }
        }
    }
    if (!moved.view) return;
    from->setLifecycleHooks(nullptr, nullptr, nullptr);
    if (!setViewHooks(to, moved.hide_action, moved.show_action)) {
        LOG_W(TAG, "view hooks lost on replace, table full");
    }
}

void PluginUiState::resetForPluginStop()
{
    // The firmware screens of the plugin's SSH login request (host_api_key.cpp) go with it.
    plg_key_access_abort();
    PluginDescription::instance().reset();
    // Retract this plugin's own modal overlays (context menu / confirm) before
    // the backing view objects are reset below. showModal() stores a raw pointer
    // to these members, so one left on the stack would dangle and crash on the
    // next render once it is freed here. removeModal targets only these specific
    // views from anywhere in the stack, leaving system modals untouched.
    auto& vs = cdc::ui::ViewStack::instance();
    vs.removeModal(ctxmenu_.view.get());
    vs.removeModal(confirm_.view.get());
    if (list_) vs.remove(list_->view.get());
    for (const auto& l : list_graveyard_) {
        if (l) vs.remove(l->view.get());
    }
    retireInfo();
    info_graveyard_.clear();

    {
        cdc::ui::ViewStack::Guard guard(cdc::ui::ViewStack::Guard::WAIT_FOREVER);
        list_.reset();
        list_graveyard_.clear();
    }
    retireContextMenu();
    retireConfirm();
    retireInput();
    retireCanvas();
    ctxmenu_graveyard_.clear();
    confirm_graveyard_.clear();
    input_graveyard_.clear();
    canvas_graveyard_.clear();
    if (exclusive_token_) vs.releaseExclusive(exclusive_token_);
    exclusive_token_   = nullptr;
    inactivity_action_ = 0;
    inactivity_timeout_ms_ = 0;
    inactivity_fired_  = false;
    view_shown_.store(false);
    {
        cdc::core::MutexGuard guard(actionQueueMutex());
        view_hooks_.fill(ViewHooks{});
    }
    endPluginCall();
    // Last step: the removals above may have queued hooks of the stopped plugin.
    (void)takeActions();
}

namespace {
template <typename T>
void parkInGraveyard(std::vector<T>& graveyard, T& state, size_t max) {
    graveyard.push_back(std::move(state));
    state = T{};
    if (graveyard.size() > max) graveyard.erase(graveyard.begin());
}
}  // namespace

void PluginUiState::retireInput()
{
    auto& vs = cdc::ui::ViewStack::instance();
    vs.remove(input_.t9_view.get());
    vs.remove(input_.pin_view.get());
    vs.remove(input_.slider_view.get());
    vs.remove(input_.date_view.get());
    vs.remove(input_.time_view.get());
    vs.remove(input_.color_view.get());
    vs.remove(input_.icon_view.get());
    parkInGraveyard(input_graveyard_, input_, kGraveyardMax);
}

void PluginUiState::retireCanvas()
{
    cdc::ui::ViewStack::instance().remove(canvas_.view.get());
    parkInGraveyard(canvas_graveyard_, canvas_, kGraveyardMax);
}

void PluginUiState::retireConfirm()
{
    cdc::ui::ViewStack::instance().removeModal(confirm_.view.get());
    parkInGraveyard(confirm_graveyard_, confirm_, kGraveyardMax);
}

void PluginUiState::retireContextMenu()
{
    cdc::ui::ViewStack::instance().removeModal(ctxmenu_.view.get());
    parkInGraveyard(ctxmenu_graveyard_, ctxmenu_, kGraveyardMax);
}

void PluginUiState::retireInfo()
{
    cdc::ui::ViewStack::instance().remove(info_.view.get());
    parkInGraveyard(info_graveyard_, info_, kGraveyardMax);
}

bool PluginUiState::ownsList(const cdc::ui::IView* view) const
{
    if (!view) return false;
    // The list states change only under the stack mutex.
    cdc::ui::ViewStack::Guard guard(cdc::ui::ViewStack::Guard::WAIT_FOREVER);
    if (list_ && list_->view.get() == view) return true;
    for (const auto& l : list_graveyard_) {
        if (l && l->view.get() == view) return true;
    }
    return false;
}

bool PluginUiState::ownsView(const cdc::ui::IView* view) const
{
    if (!view) return false;
    if (ownsList(view)) return true;
    return input_.t9_view.get() == view || input_.pin_view.get() == view ||
           input_.slider_view.get() == view || input_.date_view.get() == view ||
           input_.time_view.get() == view || input_.color_view.get() == view ||
           canvas_.view.get() == view || confirm_.view.get() == view ||
           ctxmenu_.view.get() == view || info_.view.get() == view;
}

bool PluginUiState::callerMayUseUi()
{
    return PluginManager::instance().isForeground(static_cast<const Plugin*>(plg_get_active_plugin())) &&
           !cdc::core::ModuleRegistry::instance().isLocked();
}

bool PluginUiState::hasInputFocus(const void* plugin) const
{
    if (!PluginManager::instance().isForeground(static_cast<const Plugin*>(plugin)) ||
        cdc::core::ModuleRegistry::instance().isLocked()) {
        return false;
    }
    auto& vs = cdc::ui::ViewStack::instance();
    const void* owner = vs.exclusiveOwner();
    if (owner && owner != plugin) return false;
    return ownsView(vs.hasModal() ? vs.getModal() : vs.current());
}

void PluginUiState::onListMenu(uint16_t index, void* userData)
{
    auto* state = static_cast<ListState*>(userData);
    if (!state) {
        auto& s = instance();
        state = s.list_.get();
    }
    if (!state || state->menu_action_id == 0) return;
    instance().queueAction(state->menu_action_id, index, state->itemId(index));
}

void PluginUiState::onConfirmYes(void*)
{
    auto& s = instance();
    uint32_t action = s.confirm_.action_id;
    s.confirm_.action_id = 0;
    instance().queueAction(action, 0, 1);
}

void PluginUiState::onConfirmNo(void*)
{
    auto& s = instance();
    uint32_t action = s.confirm_.action_id;
    s.confirm_.action_id = 0;
    instance().queueAction(action, 0, 0);
}

void PluginUiState::onT9Save(const char* text)
{
    auto& s = instance();
    s.input_.last_text = text ? text : "";
    uint32_t action = s.input_.action_id;
    auto len = static_cast<uint32_t>(s.input_.last_text.size());
    s.input_.action_id = 0;
    instance().queueAction(action, len, 1);
}

bool PluginUiState::onPinVerify(const char* pin)
{
    // The plugin checks the entry and answers with pinEntryResult; the view
    // stays and takes no further entry until then. The digits move to last_text.
    auto& s = instance();
    if (s.input_.pin_pending) return true;
    s.input_.last_text = pin ? pin : "";
    s.input_.pin_pending = true;
    instance().queueAction(s.input_.action_id, static_cast<uint32_t>(s.input_.last_text.size()),
                           kPinConfirmed);
    return true;
}

void PluginUiState::onPinFailure(bool lockedOut)
{
    if (!lockedOut) return;
    auto& s = instance();
    cdc::ui::ViewStack::instance().remove(s.input_.pin_view.get());
    uint32_t action = s.input_.action_id;
    s.input_.action_id = 0;
    instance().queueAction(action, 0, kPinLockedOut);
}

int PluginUiState::pinEntryResult(bool correct)
{
    // The UI task edits the entry under the stack mutex.
    cdc::ui::ViewStack::Guard guard(cdc::ui::ViewStack::Guard::WAIT_FOREVER);
    auto* view = input_.pin_view.get();
    if (!view || !input_.pin_pending || !onViewStack(view)) {
        return HOST_ERR_NOT_FOUND;
    }
    input_.pin_pending = false;
    if (correct) {
        cdc::ui::ViewStack::instance().remove(view);
        input_.action_id = 0;
    } else {
        view->rejectEntry();
    }
    return HOST_OK;
}

void PluginUiState::onSliderSave(uint16_t value)
{
    auto& s = instance();
    s.input_.last_int = static_cast<int32_t>(value);
    s.input_.has_int = true;
    uint32_t action = s.input_.action_id;
    s.input_.action_id = 0;
    instance().queueAction(action, value, 1);
}

void PluginUiState::onDateSave(uint8_t day, uint8_t month, uint16_t year)
{
    auto& s = instance();
    s.input_.last_date = (static_cast<uint32_t>(year)  << 16) |
                        (static_cast<uint32_t>(month) <<  8) |
                         static_cast<uint32_t>(day);
    uint32_t action = s.input_.action_id;
    s.input_.action_id = 0;
    instance().queueAction(action, s.input_.last_date, 1);
}

void PluginUiState::onTimeSave(uint8_t hour, uint8_t minute)
{
    auto& s = instance();
    s.input_.last_time = static_cast<uint16_t>((hour << 8) | minute);
    uint32_t action = s.input_.action_id;
    s.input_.action_id = 0;
    instance().queueAction(action, s.input_.last_time, 1);
}

void PluginUiState::onColorSave(uint8_t r, uint8_t g, uint8_t b)
{
    auto& s = instance();
    uint32_t packed = (static_cast<uint32_t>(r) << 16)
                    | (static_cast<uint32_t>(g) << 8)
                    |  static_cast<uint32_t>(b);
    s.input_.last_int = static_cast<int32_t>(packed);
    s.input_.has_int = true;
    uint32_t action = s.input_.action_id;
    s.input_.action_id = 0;
    instance().queueAction(action, packed, 1);
}

void PluginUiState::onIconSave(cdc::ui::IconId icon, void*)
{
    auto& s = instance();
    const auto id = static_cast<uint16_t>(icon);
    s.input_.last_int = id;
    s.input_.has_int = true;
    uint32_t action = s.input_.action_id;
    s.input_.action_id = 0;
    s.queueAction(action, id, 1);
}

void PluginUiState::onIconCancel(void*)
{
    onInputCancel();
}

void PluginUiState::onInputCancel()
{
    // Cancel path for the self-popping input views (T9, slider, date, time,
    // color): the view already popped itself, so just report the dismissal with
    // idx = 0 and user_data = 0 (the confirm path uses user_data = 1).
    auto& s = instance();
    uint32_t action = s.input_.action_id;
    s.input_.action_id = 0;
    if (action) instance().queueAction(action, 0, 0);
}

void PluginUiState::onPinCancel()
{
    // PinEntryView leaves dismissal to its cancel callback, so pop it here
    // before reporting, mirroring host_ui_pop semantics for the other inputs.
    cdc::ui::ViewStack::instance().pop();
    auto& s = instance();
    uint32_t action = s.input_.action_id;
    s.input_.action_id = 0;
    s.input_.pin_pending = false;
    if (action) instance().queueAction(action, 0, 0);
}

void PluginUiState::pollInactivity(uint32_t nowMs)
{
    if (!inactivity_action_ || !inactivity_timeout_ms_) return;
    const uint32_t idle = cdc::ui::ViewStack::instance().idleMs(nowMs);
    if (idle < inactivity_timeout_ms_) {
        inactivity_fired_ = false;
        return;
    }
    if (inactivity_fired_) return;
    inactivity_fired_ = true;
    PluginManager::instance().dispatchAction(inactivity_action_, 0, 0);
}

void PluginUiState::onViewHide(void* userData)
{
    instance().queueViewHook(userData, true);
}

void PluginUiState::onViewShow(void* userData)
{
    instance().queueViewHook(userData, false);
}

void PluginUiState::queueViewHook(const void* view, bool hide)
{
    cdc::core::MutexGuard guard(actionQueueMutex());
    for (const auto& h : view_hooks_) {
        if (!h.view || h.view != view) continue;
        const uint32_t action = hide ? h.hide_action : h.show_action;
        if (action && !action_queue_.push({action, 0, 0})) {
            LOG_W(TAG, "plugin action %lu dropped, queue full",
                  static_cast<unsigned long>(action));
        }
        return;
    }
}

void PluginUiState::queueAction(uint32_t action_id, uint32_t idx, uint32_t data)
{
    cdc::core::MutexGuard guard(actionQueueMutex());
    if (!action_queue_.push({action_id, idx, data})) {
        LOG_W(TAG, "plugin action %lu dropped, queue full",
              static_cast<unsigned long>(action_id));
    }
}

void PluginUiState::queueButton(uint32_t code)
{
    auto& vs = cdc::ui::ViewStack::instance();
    const void* owner = vs.exclusiveOwner();
    if (owner && !PluginManager::instance().isForeground(static_cast<const Plugin*>(owner))) return;
    if (!ownsView(vs.hasModal() ? vs.getModal() : vs.current())) return;
    PluginAction a{code, 0, 0};
    a.button = true;
    cdc::core::MutexGuard guard(actionQueueMutex());
    if (!action_queue_.push(a)) LOG_W(TAG, "plugin button dropped, queue full");
}

PluginActionQueue::Batch PluginUiState::takeActions()
{
    cdc::core::MutexGuard guard(actionQueueMutex());
    return action_queue_.take();
}

bool PluginUiState::hasQueuedActions()
{
    cdc::core::MutexGuard guard(actionQueueMutex());
    return !action_queue_.empty();
}

void PluginUiState::beginPluginCall()
{
    if (callerMayUseUi() && !announce_held_.exchange(true)) cdc::ui::ViewStack::instance().holdAnnouncements();
}

void PluginUiState::endPluginCall()
{
    if (announce_held_.exchange(false)) cdc::ui::ViewStack::instance().releaseAnnouncements();
}

int PluginUiState::pushView(cdc::ui::IView* view)
{
    auto& stack = cdc::ui::ViewStack::instance();
    stack.push(view);
    if (!stack.contains(view)) return HOST_ERR_BUSY;
    view_shown_.store(true);
    return HOST_OK;
}

int PluginUiState::showModal(cdc::ui::IView* modal)
{
    auto& stack = cdc::ui::ViewStack::instance();
    stack.showModal(modal);
    return stack.isModalShown(modal) ? HOST_OK : HOST_ERR_BUSY;
}

void PluginUiState::onCanvasKey(char key, uint32_t focused_widget)
{
    uint32_t action = instance().canvas_.key_action_id;
    if (action) {
        instance().queueAction(
            action, focused_widget, static_cast<uint32_t>(static_cast<unsigned char>(key)));
    }
}

void PluginUiState::onCanvasLongPress(char key)
{
    uint32_t action = instance().canvas_.long_press_action_id;
    if (action) {
        instance().queueAction(
            action, 0, static_cast<uint32_t>(static_cast<unsigned char>(key)));
    }
}

void PluginUiState::onCanvasWidget(uint32_t widget_id, cdc::ui::CanvasView::WidgetEvent event)
{
    uint32_t action = instance().canvas_.widget_action_id;
    if (action) {
        instance().queueAction(
            action, widget_id, static_cast<uint32_t>(event));
    }
}

void PluginUiState::onCanvasAnim(uint32_t action_id, uint32_t handle, uint32_t ref_id)
{
    // The action id was supplied per tween/sprite playback (done_action_id),
    // so it goes out verbatim: plugin_on_action(action_id, handle, ref_id).
    if (action_id) {
        instance().queueAction(action_id, handle, ref_id);
    }
}

// --- View push API ----------------------------------------------------------

namespace {

void ctxCb0() { PluginUiState::instance().dispatchContextSelect(0); }
void ctxCb1() { PluginUiState::instance().dispatchContextSelect(1); }
void ctxCb2() { PluginUiState::instance().dispatchContextSelect(2); }
void ctxCb3() { PluginUiState::instance().dispatchContextSelect(3); }
void ctxCb4() { PluginUiState::instance().dispatchContextSelect(4); }
void ctxCb5() { PluginUiState::instance().dispatchContextSelect(5); }
void ctxCb6() { PluginUiState::instance().dispatchContextSelect(6); }
void ctxCb7() { PluginUiState::instance().dispatchContextSelect(7); }

constexpr void (*kCtxCallbacks[cdc::ui::ContextMenuView::MAX_ITEMS])() = {
    &ctxCb0, &ctxCb1, &ctxCb2, &ctxCb3,
    &ctxCb4, &ctxCb5, &ctxCb6, &ctxCb7,
};

}  // namespace

void PluginUiState::dispatchContextSelect(uint8_t idx)
{
    if (idx >= ctxmenu_.count) return;
    uint32_t item_id = ctxmenu_.item_ids ? ctxmenu_.item_ids[idx] : 0;
    uint32_t action  = ctxmenu_.select_action_id;
    instance().queueAction(action, idx, item_id);
}

int PluginUiState::pushContextMenu(const char* title, const ui_item_t* items, uint16_t count,
                                    uint32_t select_action_id)
{
    if (count == 0 || !items) return HOST_ERR_INVALID_ARG;
    if (count > cdc::ui::ContextMenuView::MAX_ITEMS) return HOST_ERR_INVALID_ARG;

    ContextMenuState next;
    std::string cpLabels[cdc::ui::ContextMenuView::MAX_ITEMS];
    size_t pool_bytes = 0;
    for (uint16_t i = 0; i < count; ++i) {
        cpLabels[i] = toDisplay(items[i].label);
        pool_bytes += cpLabels[i].size() + 1;
    }
    next.items       = psramAlloc<cdc::ui::ContextMenuItem>(count);
    next.string_pool = psramAlloc<char>(pool_bytes + 1);
    next.item_ids    = psramAlloc<uint32_t>(count);
    if (!next.items || !next.string_pool || !next.item_ids) {
        return HOST_ERR_NO_MEMORY;
    }

    char* dst = next.string_pool.get();
    for (uint16_t i = 0; i < count; ++i) {
        size_t n = cpLabels[i].size();
        std::memcpy(dst, cpLabels[i].c_str(), n);
        dst[n] = '\0';
        next.items[i].label    = dst;
        next.items[i].callback = kCtxCallbacks[i];
        next.item_ids[i]       = items[i].item_id;
        dst += n + 1;
    }
    next.count = count;
    next.select_action_id = select_action_id;
    if (title && *title) {
        std::string cpTitle = toDisplay(title);
        next.title_buf = psramAlloc<char>(cpTitle.size() + 1);
        if (!next.title_buf) return HOST_ERR_NO_MEMORY;
        std::memcpy(next.title_buf.get(), cpTitle.c_str(), cpTitle.size() + 1);
    }
    next.view = std::make_unique<cdc::ui::ContextMenuView>();
    next.view->setPluginOwned(true);
    next.view->init(next.title_buf ? next.title_buf.get() : "",
                    next.items.get(), static_cast<uint8_t>(count));

    retireContextMenu();
    ctxmenu_ = std::move(next);
    return showModal(ctxmenu_.view.get());
}

int PluginUiState::pushList(const char* title, const ui_item_t* items, uint16_t count,
                            uint32_t select_action_id, uint32_t menu_action_id,
                            bool replace_top)
{
    if (!title || (!items && count > 0)) return HOST_ERR_INVALID_ARG;

    auto next = std::make_unique<ListState>();
    if (count > 0) {
        next->items    = psramAlloc<cdc::ui::ListItem>(count);
        next->item_ids = psramAlloc<uint32_t>(count);
        if (!next->items || !next->item_ids) {
            return HOST_ERR_NO_MEMORY;
        }
        next->labels.reserve(count);
    }
    next->capacity = count;

    for (uint16_t i = 0; i < count; ++i) {
        std::string cp = toDisplay(items[i].label);
        auto buf = psramAlloc<char>(cp.size() + 1);
        if (!buf) return HOST_ERR_NO_MEMORY;
        std::memcpy(buf.get(), cp.c_str(), cp.size() + 1);
        // psramAlloc leaves the memory uninitialised: every field starts empty.
        next->items[i]              = cdc::ui::ListItem{};
        next->items[i].label        = buf.get();
        next->items[i].icon         = items[i].icon;
        next->items[i].iconDisabled = items[i].icon_disabled;
        next->items[i].userData     = next.get();
        next->item_ids[i]           = items[i].item_id;
        next->labels.push_back(std::move(buf));
    }
    next->count            = count;
    next->select_action_id = select_action_id;
    next->menu_action_id   = menu_action_id;
    std::string cpTitle = toDisplay(title);
    next->title_buf  = psramAlloc<char>(cpTitle.size() + 1);
    if (!next->title_buf) return HOST_ERR_NO_MEMORY;
    std::memcpy(next->title_buf.get(), cpTitle.c_str(), cpTitle.size() + 1);
    next->view = std::make_unique<cdc::ui::ListView>();
    next->view->setPluginOwned(true);
    next->view->setEditMutex(listEditMutex());
    next->view->init(next->title_buf.get(), next->items.get(), count);
    next->view->setOnSelect(&PluginUiState::onListSelect);
    if (menu_action_id != 0) next->view->setOnMenu(&PluginUiState::onListMenu);

    auto& stack = cdc::ui::ViewStack::instance();
    cdc::ui::IView* top = stack.current();
    if (replace_top && ownsList(top)) {
        moveViewHooks(top, next->view.get());
        stack.replace(next->view.get());
        if (!stack.contains(next->view.get())) {
            moveViewHooks(next->view.get(), top);
            return HOST_ERR_BUSY;
        }
    } else if (const int rc = pushView(next->view.get()); rc != HOST_OK) {
        return rc;
    }
    // ownsList() walks the list states on the UI task.
    cdc::ui::ViewStack::Guard guard(cdc::ui::ViewStack::Guard::WAIT_FOREVER);
    if (list_) {
        list_graveyard_.push_back(std::move(list_));
    }
    list_ = std::move(next);
    freeListsOffStack();
    return HOST_OK;
}

void PluginUiState::freeListsOffStack()
{
    // Plugin views enter the view stack only through this plugin's own host
    // calls, so a list that is off the stack now stays off and nothing
    // dispatches to it any more.
    const auto gone = std::stable_partition(
        list_graveyard_.begin(), list_graveyard_.end(),
        [](const std::unique_ptr<ListState>& l) { return l && onViewStack(l->view.get()); });
    {
        cdc::core::MutexGuard guard(actionQueueMutex());
        for (auto it = gone; it != list_graveyard_.end(); ++it) {
            for (auto& h : view_hooks_) {
                if (*it && h.view == (*it)->view.get()) h = ViewHooks{};
            }
        }
    }
    list_graveyard_.erase(gone, list_graveyard_.end());
}

int PluginUiState::updateListItem(uint16_t index, const ui_item_t* item)
{
    if (!item) return HOST_ERR_INVALID_ARG;
    if (!list_ || !list_->view || !list_->items || !list_->item_ids) {
        return HOST_ERR_NOT_FOUND;
    }
    if (index >= list_->count) return HOST_ERR_INVALID_ARG;

    // Only mutate while our list is the active top view.
    if (cdc::ui::ViewStack::instance().current() != list_->view.get()) {
        return HOST_ERR_NOT_FOUND;
    }

    // The packed string_pool labels cannot grow in place, so the new label
    // lives in a per-item override buffer owned by this ListState.
    std::string cp = toDisplay(item->label);
    auto buf = psramAlloc<char>(cp.size() + 1);
    if (!buf) return HOST_ERR_NO_MEMORY;
    std::memcpy(buf.get(), cp.c_str(), cp.size() + 1);

    {
        // Hold the list edit lock so the UI task does not read items_[index]
        // while its label pointer is being re-pointed at the new buffer.
        cdc::core::RecursiveMutexGuard guard(listEditMutex());
        list_->items[index].label        = buf.get();
        list_->items[index].icon         = item->icon;
        list_->items[index].iconDisabled = item->icon_disabled;
        list_->items[index].alt          = nullptr;
        list_->item_ids[index]           = item->item_id;
        list_->labels[index]             = std::move(buf);

        list_->view->updateItem(index);
    }
    return HOST_OK;
}

int PluginUiState::setListItemAlt(uint16_t index, const char* alt)
{
    if (!alt || strnlen(alt, HOST_UI_LIST_ALT_MAX + 1) > HOST_UI_LIST_ALT_MAX) return HOST_ERR_INVALID_ARG;
    if (!list_ || !list_->view || !list_->items) return HOST_ERR_NOT_FOUND;
    if (index >= list_->count) return HOST_ERR_INVALID_ARG;
    if (cdc::ui::ViewStack::instance().current() != list_->view.get()) {
        return HOST_ERR_NOT_FOUND;
    }

    // One buffer per row holds the label, its NUL, then the alt text.
    const std::string label = list_->items[index].label ? list_->items[index].label : "";
    const std::string cp = toDisplay(alt);
    auto buf = psramAlloc<char>(label.size() + 1 + cp.size() + 1);
    if (!buf) return HOST_ERR_NO_MEMORY;
    std::memcpy(buf.get(), label.c_str(), label.size() + 1);
    std::memcpy(buf.get() + label.size() + 1, cp.c_str(), cp.size() + 1);

    {
        cdc::core::RecursiveMutexGuard guard(listEditMutex());
        list_->items[index].label = buf.get();
        list_->items[index].alt   = buf.get() + label.size() + 1;
        list_->labels[index]      = std::move(buf);
        list_->view->updateItem(index);
    }
    return HOST_OK;
}

bool PluginUiState::growList(uint16_t need)
{
    if (!list_) return false;
    if (list_->capacity >= need) return true;

    uint16_t newCap = static_cast<uint16_t>(list_->capacity + list_->capacity / 2 + 8);
    if (newCap < need) newCap = need;
    if (newCap > cdc::ui::ListView::MAX_ITEMS) newCap = cdc::ui::ListView::MAX_ITEMS;

    auto ni  = psramAlloc<cdc::ui::ListItem>(newCap);
    auto nid = psramAlloc<uint32_t>(newCap);
    if (!ni || !nid) return false;
    for (uint16_t i = 0; i < newCap; ++i) {
        ni[i]  = i < list_->count ? list_->items[i] : cdc::ui::ListItem{};
        nid[i] = i < list_->count ? list_->item_ids[i] : 0;
    }
    list_->items    = std::move(ni);
    list_->item_ids = std::move(nid);
    list_->capacity = newCap;
    // The backing array moved, so the view must be re-pointed. This is the only
    // init on the insert path and amortises to O(log count) over many inserts.
    list_->view->preservePosition();
    list_->view->init(list_->title_buf ? list_->title_buf.get() : "",
                      list_->items.get(), list_->count);
    return true;
}

int PluginUiState::insertListItem(uint16_t index, const ui_item_t* item)
{
    if (!item) return HOST_ERR_INVALID_ARG;
    if (!list_ || !list_->view) {
        return HOST_ERR_NOT_FOUND;
    }
    if (cdc::ui::ViewStack::instance().current() != list_->view.get()) {
        return HOST_ERR_NOT_FOUND;
    }
    const uint16_t oldCount = list_->count;
    if (oldCount >= cdc::ui::ListView::MAX_ITEMS) return HOST_ERR_NO_MEMORY;
    if (index > oldCount) index = oldCount;

    std::string cp = toDisplay(item->label);
    auto buf = psramAlloc<char>(cp.size() + 1);
    if (!buf) return HOST_ERR_NO_MEMORY;
    std::memcpy(buf.get(), cp.c_str(), cp.size() + 1);

    {
        // Serialise with the UI task: it must not read items_ mid-shift.
        cdc::core::RecursiveMutexGuard guard(listEditMutex());
        if (!growList(static_cast<uint16_t>(oldCount + 1))) return HOST_ERR_NO_MEMORY;
        // Shift rows [index, oldCount) up by one within the capacity array.
        for (uint16_t r = oldCount; r > index; --r) {
            list_->items[r]    = list_->items[r - 1];
            list_->item_ids[r] = list_->item_ids[r - 1];
        }
        list_->labels.insert(list_->labels.begin() + index, std::move(buf));
        list_->items[index]              = cdc::ui::ListItem{};
        list_->items[index].label        = list_->labels[index].get();
        list_->items[index].icon         = item->icon;
        list_->items[index].iconDisabled = item->icon_disabled;
        list_->items[index].userData     = list_.get();
        list_->item_ids[index]           = item->item_id;
        list_->count = static_cast<uint16_t>(oldCount + 1);
        list_->view->insertItem(index);
    }
    return HOST_OK;
}

int PluginUiState::removeListItem(uint16_t index)
{
    if (!list_ || !list_->view || !list_->items || !list_->item_ids) {
        return HOST_ERR_NOT_FOUND;
    }
    if (cdc::ui::ViewStack::instance().current() != list_->view.get()) {
        return HOST_ERR_NOT_FOUND;
    }
    const uint16_t oldCount = list_->count;
    if (index >= oldCount) return HOST_ERR_INVALID_ARG;

    {
        // Serialise with the UI task: it must not read items_ mid-shift.
        cdc::core::RecursiveMutexGuard guard(listEditMutex());
        list_->labels.erase(list_->labels.begin() + index);
        // Shift rows (index, oldCount) down by one within the capacity array.
        for (uint16_t r = index; r + 1 < oldCount; ++r) {
            list_->items[r]    = list_->items[r + 1];
            list_->item_ids[r] = list_->item_ids[r + 1];
        }
        list_->count = static_cast<uint16_t>(oldCount - 1);
        list_->view->removeItem(index);
    }
    return HOST_OK;
}

int PluginUiState::pushConfirm(const char* text, uint8_t icon, uint32_t action_id)
{
    if (!text) return HOST_ERR_INVALID_ARG;
    retireConfirm();
    confirm_.view      = std::make_unique<cdc::ui::ConfirmView>();
    confirm_.view->setPluginOwned(true);
    confirm_.action_id = action_id;
    std::string cpText = toDisplay(text);
    confirm_.view->init(cpText.c_str(), toConfirmIcon(icon));
    confirm_.view->setOnConfirm(&PluginUiState::onConfirmYes, nullptr);
    confirm_.view->setOnCancel (&PluginUiState::onConfirmNo,  nullptr);
    return showModal(confirm_.view.get());
}

int PluginUiState::pushT9(const char* title, const char* initial,
                          uint16_t max_len, uint32_t action_id, bool masked)
{
    if (!title || max_len == 0) return HOST_ERR_INVALID_ARG;
    retireInput();
    input_.action_id = action_id;
    std::string cpTitle = toDisplay(title);
    input_.title_buf = psramAlloc<char>(cpTitle.size() + 1);
    if (!input_.title_buf) return HOST_ERR_NO_MEMORY;
    std::memcpy(input_.title_buf.get(), cpTitle.c_str(), cpTitle.size() + 1);
    input_.t9_view   = masked ? std::make_unique<cdc::ui::PasswordT9View>()
                              : std::make_unique<cdc::ui::T9InputView>();
    input_.t9_view->setPluginOwned(true);
    input_.t9_view->init(input_.title_buf.get(), initial, max_len);
    input_.t9_view->setOnSave(&PluginUiState::onT9Save);
    input_.t9_view->setOnCancel(&PluginUiState::onInputCancel);
    return pushView(input_.t9_view.get());
}

int PluginUiState::pushPin(const char* title, uint8_t max_len, uint8_t max_attempts,
                           uint32_t action_id)
{
    if (!title || max_len == 0) return HOST_ERR_INVALID_ARG;
    retireInput();
    input_.action_id = action_id;
    std::string cpTitle = toDisplay(title);
    input_.title_buf = psramAlloc<char>(cpTitle.size() + 1);
    if (!input_.title_buf) return HOST_ERR_NO_MEMORY;
    std::memcpy(input_.title_buf.get(), cpTitle.c_str(), cpTitle.size() + 1);
    input_.pin_view  = std::make_unique<cdc::ui::PinEntryView>();
    input_.pin_view->setPluginOwned(true);
    input_.pin_view->init(input_.title_buf.get(), max_len, max_attempts);
    input_.pin_view->setBadgePinBound(false);
    input_.pin_view->setOnVerify(&PluginUiState::onPinVerify);
    input_.pin_view->setOnCancel(&PluginUiState::onPinCancel);
    input_.pin_view->setOnFailure(&PluginUiState::onPinFailure);
    return pushView(input_.pin_view.get());
}

int PluginUiState::pushSlider(const char* title, int32_t min, int32_t max, int32_t init,
                              int32_t step, const char* unit, uint32_t action_id)
{
    constexpr int32_t kSliderMax = std::numeric_limits<uint16_t>::max();
    if (!title || min < 0 || max > kSliderMax || min >= max) return HOST_ERR_INVALID_ARG;
    const int32_t initial = std::clamp(init, min, max);
    const int32_t stepSize = std::clamp(step, int32_t{1}, max - min);
    retireInput();
    input_.action_id   = action_id;
    std::string cpTitle = toDisplay(title);
    input_.title_buf = psramAlloc<char>(cpTitle.size() + 1);
    if (!input_.title_buf) return HOST_ERR_NO_MEMORY;
    std::memcpy(input_.title_buf.get(), cpTitle.c_str(), cpTitle.size() + 1);
    std::string cpUnit = toDisplay(unit);
    input_.unit_buf = psramAlloc<char>(cpUnit.size() + 1);
    if (!input_.unit_buf) return HOST_ERR_NO_MEMORY;
    std::memcpy(input_.unit_buf.get(), cpUnit.c_str(), cpUnit.size() + 1);
    input_.slider_view = std::make_unique<cdc::ui::SliderView>();
    input_.slider_view->setPluginOwned(true);
    input_.slider_view->init(input_.title_buf.get(), static_cast<uint16_t>(min),
                             static_cast<uint16_t>(max), static_cast<uint16_t>(initial),
                             static_cast<uint16_t>(stepSize), input_.unit_buf.get());
    input_.slider_view->setOnSave(&PluginUiState::onSliderSave);
    input_.slider_view->setOnCancel(&PluginUiState::onInputCancel);
    return pushView(input_.slider_view.get());
}

int PluginUiState::pushDate(const char* title, uint8_t d, uint8_t m, uint16_t y,
                            uint32_t action_id)
{
    if (!title) return HOST_ERR_INVALID_ARG;
    retireInput();
    input_.action_id = action_id;
    std::string cpTitle = toDisplay(title);
    input_.title_buf = psramAlloc<char>(cpTitle.size() + 1);
    if (!input_.title_buf) return HOST_ERR_NO_MEMORY;
    std::memcpy(input_.title_buf.get(), cpTitle.c_str(), cpTitle.size() + 1);
    input_.date_view = std::make_unique<cdc::ui::DateInputView>();
    input_.date_view->setPluginOwned(true);
    input_.date_view->init(input_.title_buf.get(), d, m, y);
    input_.date_view->setOnConfirm(&PluginUiState::onDateSave);
    input_.date_view->setOnCancel(&PluginUiState::onInputCancel);
    return pushView(input_.date_view.get());
}

int PluginUiState::pushTime(const char* title, uint8_t h, uint8_t m, uint32_t action_id)
{
    if (!title) return HOST_ERR_INVALID_ARG;
    retireInput();
    input_.action_id = action_id;
    std::string cpTitle = toDisplay(title);
    input_.title_buf = psramAlloc<char>(cpTitle.size() + 1);
    if (!input_.title_buf) return HOST_ERR_NO_MEMORY;
    std::memcpy(input_.title_buf.get(), cpTitle.c_str(), cpTitle.size() + 1);
    input_.time_view = std::make_unique<cdc::ui::TimeInputView>();
    input_.time_view->setPluginOwned(true);
    input_.time_view->init(input_.title_buf.get(), h, m);
    input_.time_view->setOnConfirm(&PluginUiState::onTimeSave);
    input_.time_view->setOnCancel(&PluginUiState::onInputCancel);
    return pushView(input_.time_view.get());
}

int PluginUiState::pushInfo(const char* title, const char* body)
{
    if (!title || !body) return HOST_ERR_INVALID_ARG;
    retireInfo();
    info_.view = std::make_unique<cdc::ui::InfoView>();
    info_.view->setPluginOwned(true);
    info_.view->init(toDisplay(title).c_str(), toDisplay(body).c_str());
    return pushView(info_.view.get());
}

int PluginUiState::pushColorPicker(uint8_t r, uint8_t g, uint8_t b, uint32_t action_id)
{
    retireInput();
    input_.action_id  = action_id;
    input_.color_view = std::make_unique<cdc::ui::ColorPickerView>();
    input_.color_view->setPluginOwned(true);
    input_.color_view->init(r, g, b);
    input_.color_view->setOnSave(&PluginUiState::onColorSave);
    input_.color_view->setOnCancel(&PluginUiState::onInputCancel);
    return pushView(input_.color_view.get());
}

int PluginUiState::pushIconPicker(const char* title, uint16_t preselect, uint32_t action_id)
{
    if (!title) return HOST_ERR_INVALID_ARG;
    retireInput();
    input_.action_id = action_id;
    std::string cpTitle = toDisplay(title);
    input_.title_buf = psramAlloc<char>(cpTitle.size() + 1);
    if (!input_.title_buf) return HOST_ERR_NO_MEMORY;
    std::memcpy(input_.title_buf.get(), cpTitle.c_str(), cpTitle.size() + 1);
    input_.icon_view = std::make_unique<cdc::ui::IconPickerView>();
    input_.icon_view->setPluginOwned(true);
    input_.icon_view->init(input_.title_buf.get(), static_cast<cdc::ui::IconId>(preselect));
    input_.icon_view->setOnSelect(&PluginUiState::onIconSave);
    input_.icon_view->setOnCancel(&PluginUiState::onIconCancel);
    return pushView(input_.icon_view.get());
}

int PluginUiState::pushCanvas(const char* title, uint32_t key_action_id,
                               uint32_t widget_action_id)
{
    retireCanvas();

    if (title && *title) {
        std::string cp = toDisplay(title);
        canvas_.title_buf = psramAlloc<char>(cp.size() + 1);
        if (!canvas_.title_buf) return HOST_ERR_NO_MEMORY;
        std::memcpy(canvas_.title_buf.get(), cp.c_str(), cp.size() + 1);
    }

    canvas_.key_action_id    = key_action_id;
    canvas_.widget_action_id = widget_action_id;
    canvas_.view             = std::make_unique<cdc::ui::CanvasView>();
    canvas_.view->setPluginOwned(true);
    canvas_.view->setEditMutex(canvasEditMutex());
    canvas_.view->init(canvas_.title_buf.get());
    canvas_.view->setKeyCallback(key_action_id ? &PluginUiState::onCanvasKey : nullptr);
    canvas_.view->setWidgetCallback(&PluginUiState::onCanvasWidget);
    canvas_.view->setAnimCallback(&PluginUiState::onCanvasAnim);

    return pushView(canvas_.view.get());
}

int PluginUiState::setCanvasLongPressAction(uint32_t action_id)
{
    if (!canvas_.view) return HOST_ERR_NOT_FOUND;
    canvas_.long_press_action_id = action_id;
    canvas_.view->setLongPressCallback(action_id ? &PluginUiState::onCanvasLongPress : nullptr);
    return HOST_OK;
}

cdc::ui::CanvasView* PluginUiState::canvasView()
{
    return callerMayUseUi() ? canvas_.view.get() : nullptr;
}

void PluginUiState::commitCanvas(bool full_refresh)
{
    if (!canvas_.view) return;
    const bool full = canvas_.full_held || full_refresh;
    canvas_.commit_held = hold_commits_;
    canvas_.full_held   = hold_commits_ && full;
    if (!hold_commits_) canvas_.view->commit(full);
}

void PluginUiState::showHeldCanvas()
{
    if (canvas_.commit_held) commitCanvas(false);
}

int PluginUiState::acquireExclusive()
{
    void* plugin = plg_get_active_plugin();
    if (!plugin) return HOST_ERR_NO_CAPABILITY;
    if (!static_cast<Plugin*>(plugin)->manifest().capabilities.ui_exclusive) {
        return HOST_ERR_NO_CAPABILITY;
    }
    exclusive_token_ = plugin;
    return cdc::ui::ViewStack::instance().acquireExclusive(plugin, &onExclusiveCancel)
               ? HOST_OK : HOST_ERR_BUSY;
}

/**
 * \brief Cancel callback of the plugin's exclusive lock: releases the stack.
 *
 * Runs on the task of ViewStack::cancelExclusive(), with the stack mutex held
 * and the plugin as owner. exclusive_token_ stays set until the plugin
 * releases or stops.
 */
void PluginUiState::onExclusiveCancel()
{
    auto& vs = cdc::ui::ViewStack::instance();
    (void)vs.releaseExclusive(vs.exclusiveOwner());
}

int PluginUiState::releaseExclusive()
{
    if (!exclusive_token_) return HOST_ERR_NOT_FOUND;
    bool ok = cdc::ui::ViewStack::instance().releaseExclusive(exclusive_token_);
    exclusive_token_ = nullptr;
    return ok ? HOST_OK : HOST_ERR_GENERIC;
}

int PluginUiState::setInactivity(uint32_t timeout_ms, uint32_t action_id)
{
    // Plugin timer only; the system auto-lock timer in ViewStack is untouched.
    inactivity_action_     = action_id;
    inactivity_timeout_ms_ = action_id ? timeout_ms : 0;
    inactivity_fired_      = false;
    return HOST_OK;
}

int PluginUiState::consumeInputText(char* out, size_t out_size)
{
    if (!out || out_size == 0) return HOST_ERR_INVALID_ARG;
    // The input views store last_text from their key handlers, under the stack mutex.
    cdc::ui::ViewStack::Guard guard(cdc::ui::ViewStack::Guard::WAIT_FOREVER);
    // T9 and PIN input arrive as UTF-8.
    const size_t n = cdc::core::utf8PrefixLen(input_.last_text.c_str(), out_size - 1);
    std::memcpy(out, input_.last_text.data(), n);
    out[n] = '\0';
    mbedtls_platform_zeroize(input_.last_text.data(), input_.last_text.size());
    input_.last_text.clear();
    return static_cast<int>(n);
}

int PluginUiState::consumeInputInt(int32_t* out)
{
    if (!out) return HOST_ERR_INVALID_ARG;
    if (!input_.has_int) return HOST_ERR_NOT_FOUND;  // no int input pending
    *out = input_.last_int;
    input_.last_int = 0;
    input_.has_int = false;
    return HOST_OK;
}

}  // namespace cdc::plugin_manager
