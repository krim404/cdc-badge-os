/**
 * \file
 * \brief View-stack implementation with recursive mutex.
 *
 * The ViewStack is touched from multiple FreeRTOS contexts (UI task, USB
 * CTAP-HID task, BLE callback task) so the underlying storage needs a
 * synchronization primitive. The public API is reentrant: view callbacks
 * fired from inside dispatchKey/dispatchLongPress/dispatchTick legitimately
 * call back into push/pop/showModal/hideModal on the same task. A
 * FreeRTOS recursive mutex is therefore required - a plain mutex would
 * self-deadlock the UI task as soon as the first key is dispatched.
 */

#include "cdc_ui/ViewStack.h"
#include "cdc_ui/A11yAnnouncer.h"
#include "cdc_ui/DescriptionAmends.h"
#include "cdc_ui/TextCapture.h"
#if FEATURE_AGENT_DEBUG
#include "cdc_ui/JsonDescribeSink.h"
#endif
#include "cdc_core/EventBus.h"
#include "cdc_hal/IDisplay.h"
#include "cdc_hal/IKeypad.h"
#include "cdc_log.h"

static const char* TAG = "ViewStack";

static_assert(cdc::ui::TextCapture::SLOTS >= 1 + cdc::ui::ViewStack::MAX_MODAL_DEPTH,
              "the text capture keeps every layer: the base view and each modal");

// Long press of this key is the system cancel command.
static constexpr char KEY_CANCEL = 'N';

namespace cdc::ui {

/**
 * \brief Drops what a layer leaves behind when it enters or leaves the
 *        stack: its captured text, its amended description and what the
 *        announcer keeps of it.
 */
static void forgetLayer(const IView* layer) {
    TextCapture::instance().forget(layer);
    AmendedDescriptions::forget(layer);
    A11yAnnouncer::instance().forget(layer);
}

/**
 * \brief Returns the stronger of two refresh modes.
 *
 * RefreshMode is declared strongest-first (FULL=0 ... PARTIAL_LIGHT=3), so the
 * smaller underlying value wins.
 */
static hal::RefreshMode strongerRefresh(hal::RefreshMode a, hal::RefreshMode b) {
    return static_cast<uint8_t>(a) < static_cast<uint8_t>(b) ? a : b;
}

/**
 * \brief Reset the shared GFX text state to the defaults before a view renders.
 *
 * All views draw onto the same display singleton, so a view that leaves a large
 * font or an inverted color set (e.g. a plugin canvas replaying its display list
 * at 24 pt) would otherwise leak that state into the next view rendered on top
 * (the T9 editor, a menu, a toast). Resetting here once means individual views no
 * longer need their own defensive reset.
 */
static constexpr uint16_t kBlack = 0x0000;  // EPD_BLACK

static void resetTextState(hal::IDisplay* display) {
    if (!display) return;
    display->setFont(nullptr);           // built-in 6x8 glcdfont
    display->setTextSize(1);
    display->setTextColor(kBlack);
}

/**
 * \brief Returns singleton view-stack instance.
 */
ViewStack& ViewStack::instance() {
    static ViewStack instance;
    instance.ensureMutex();
    return instance;
}

/**
 * \brief Lazily creates the FreeRTOS mutex on first access.
 */
void ViewStack::ensureMutex() {
    if (!mutex_) {
        mutex_ = xSemaphoreCreateRecursiveMutex();
    }
}

namespace {

/** \brief Scoped lock guard for the recursive ViewStack mutex. */
class StackLock {
public:
    explicit StackLock(SemaphoreHandle_t m) : m_(m) {
        if (m_) xSemaphoreTakeRecursive(m_, portMAX_DELAY);
    }
    ~StackLock() {
        if (m_) xSemaphoreGiveRecursive(m_);
    }
    StackLock(const StackLock&) = delete;
    StackLock& operator=(const StackLock&) = delete;
private:
    SemaphoreHandle_t m_;
};

} // anonymous namespace

ViewStack::Guard::Guard(uint32_t timeoutMs)
    : held_(xSemaphoreTakeRecursive(ViewStack::instance().mutex_,
                                    timeoutMs == WAIT_FOREVER ? portMAX_DELAY : pdMS_TO_TICKS(timeoutMs)) == pdTRUE) {}

ViewStack::Guard::~Guard() {
    if (held_) xSemaphoreGiveRecursive(ViewStack::instance().mutex_);
}

// ---------------------------------------------------------------------------
// Unlocked helpers. Caller MUST hold mutex_.
// ---------------------------------------------------------------------------

void ViewStack::escalatePending_unlocked(hal::RefreshMode mode) {
    pendingRefresh_ = strongerRefresh(pendingRefresh_, mode);
}

/** \brief True for a firmware layer that asks the user to confirm or deny. */
static bool isSystemConfirmation(const IView* layer) {
    return layer && !layer->isPluginOwned() && layer->isConfirmation();
}

/** \brief True for a firmware layer that no plugin layer may cover: a confirmation or a PIN entry. */
static bool isSystemPrompt(const IView* layer) {
    return isSystemConfirmation(layer) || (layer && !layer->isPluginOwned() && layer->isPinEntry());
}

/**
 * \brief The one rule for when a plugin may show a layer (setLockQuery()).
 * \param layer Layer about to be shown.
 * \param modal true for a modal, false for a view that becomes the top view.
 * \return true if \p layer is plugin-owned and the badge is locked or the
 *         layer would cover a firmware prompt, PIN entry or, as a view, text
 *         input.
 */
bool ViewStack::refusesPluginLayer_unlocked(const IView* layer, bool modal) const {
    if (!layer->isPluginOwned()) return false;
    IView* top = (depth_ == 0) ? nullptr : stack_[depth_ - 1];
    bool refused = (lockQuery_ && lockQuery_()) || isSystemPrompt(top);
    if (modal) {
        for (uint8_t i = 0; i < modalDepth_; ++i) refused = refused || isSystemPrompt(modals_[i]);
    } else {
        refused = refused || (top && !top->isPluginOwned() && top->asT9Input());
    }
    if (refused) LOG_W(TAG, "plugin layer '%s' refused", layer->getName());
    return refused;
}

void ViewStack::setLockQuery(LockQuery query) {
    StackLock lock(mutex_);
    lockQuery_ = query;
}

void ViewStack::push_unlocked(IView* view, void* context) {
    if (!view) {
        LOG_W(TAG, "Attempted to push null view");
        return;
    }
    if (refusesPluginLayer_unlocked(view, false)) return;
    if (exclusiveOwner_ && exclusiveOwner_ != view) {
        LOG_W(TAG, "push('%s') blocked: exclusive lock held by %p",
              view->getName(), exclusiveOwner_);
        return;
    }
    if (depth_ >= MAX_DEPTH) {
        LOG_E(TAG, "ViewStack overflow (max %d)", MAX_DEPTH);
        return;
    }

    if (depth_ > 0 && stack_[depth_ - 1]) {
        stack_[depth_ - 1]->onPause();  // counterpart to onResume() on pop
    }
    stack_[depth_++] = view;
    enter_unlocked(view);
    view->onEnter(context);
    // Transitions render as partials by default; ghosting is bounded by the
    // HAL escalation chain. The entering view may request a stronger mode.
    escalatePending_unlocked(view->preferredEnterRefresh());

    LOG_D(TAG, "Pushed view '%s' (depth=%d)", view->getName(), depth_);
}

/**
 * \return true if a view was popped, false if the root is alone or the
 *         exclusive owner refused the pop.
 */
bool ViewStack::pop_unlocked() {
    if (depth_ <= 1) {
        LOG_W(TAG, "Cannot pop root view");
        return false;
    }

    IView* top = stack_[depth_ - 1];
    if (exclusiveOwner_ && exclusiveOwner_ != top) {
        LOG_W(TAG, "pop blocked: exclusive lock held by %p (top='%s')",
              exclusiveOwner_, top ? top->getName() : "(null)");
        return false;
    }

    depth_--;
    if (top) {
        top->onExit();
        forgetLayer(top);
        LOG_D(TAG, "Popped view '%s' (depth=%d)", top->getName(), depth_);
    }
    stack_[depth_] = nullptr;

    if (depth_ > 0 && stack_[depth_ - 1]) {
        topResumed_ = modalDepth_ == 0;
        stack_[depth_ - 1]->onResume();
        // The revealed view repaints over the popped one; honor its preference.
        escalatePending_unlocked(stack_[depth_ - 1]->preferredEnterRefresh());
    }
    if (depth_ == 1 && rootCallback_) rootCallback_();
    return true;
}

void ViewStack::remove_unlocked(IView* view) {
    if (!view) return;
    int idx = -1;
    for (uint8_t i = 1; i < depth_; ++i) {
        if (stack_[i] == view) { idx = i; break; }
    }
    if (idx < 0) return;

    const bool wasTop = (idx == depth_ - 1);
    view->onExit();
    forgetLayer(view);
    LOG_D(TAG, "Removing view '%s' (depth=%d)", view->getName(), depth_ - 1);
    for (uint8_t i = static_cast<uint8_t>(idx); i + 1 < depth_; ++i) {
        stack_[i] = stack_[i + 1];
    }
    depth_--;
    stack_[depth_] = nullptr;
    needsCompositeRepaint_ = true;
    if (wasTop && depth_ > 0 && stack_[depth_ - 1]) {
        topResumed_ = modalDepth_ == 0;
        stack_[depth_ - 1]->onResume();
        escalatePending_unlocked(stack_[depth_ - 1]->preferredEnterRefresh());
    }
    if (depth_ == 1 && rootCallback_) rootCallback_();
}

void ViewStack::remove(IView* view) {
    StackLock lock(mutex_);
    remove_unlocked(view);
}

/**
 * \brief Repaints what a removed modal covered. When it uncovers the exclusive
 *        owner of the stack or a firmware confirmation, view or modal, keys
 *        are ignored until all are released and the confirmation is on the
 *        panel, so a key that closed the modal or was meant for it never
 *        reaches the prompt.
 */
void ViewStack::revealAfterModal_unlocked() {
    needsCompositeRepaint_ = true;
    const IView* top = topLayer_unlocked();
    promptRevealed_ = isSystemConfirmation(top);
    if (promptRevealed_ || (top && exclusiveOwner_ == top)) keysIgnored_ = true;
    if (modalDepth_ > 0) {
        modals_[modalDepth_ - 1]->markDirty();
        return;
    }
    IView* view = (depth_ == 0) ? nullptr : stack_[depth_ - 1];
    if (!view) return;
    topEntered_ = topEntered_ || baseEntered_;
    baseEntered_ = false;
    view->onResume();
    view->markDirty();
    escalatePending_unlocked(view->preferredEnterRefresh());
}

void ViewStack::hideModal_unlocked() {
    if (modalDepth_ == 0) return;

    IView* top = modals_[--modalDepth_];
    modals_[modalDepth_] = nullptr;
    LOG_D(TAG, "Hiding modal '%s' (depth=%d)", top->getName(), modalDepth_);
    top->onExit();
    forgetLayer(top);
    topResumed_ = true;

    // The dismissed modal must be erased and whatever it covered repainted:
    // rebuild the framebuffer composite bottom-up. A partial flush covers the
    // whole panel, so erasure is correct without a full refresh; ghost residue
    // is bounded by the HAL escalation chain.
    revealAfterModal_unlocked();
}

void ViewStack::removeModal_unlocked(IView* modal) {
    if (!modal) return;
    int idx = -1;
    for (uint8_t i = 0; i < modalDepth_; ++i) {
        if (modals_[i] == modal) { idx = i; break; }
    }
    if (idx < 0) return;

    modal->onExit();
    forgetLayer(modal);
    if (idx == modalDepth_ - 1) topResumed_ = true;
    LOG_D(TAG, "Removing modal '%s' (depth=%d)", modal->getName(), modalDepth_ - 1);
    for (uint8_t i = static_cast<uint8_t>(idx); i + 1 < modalDepth_; ++i) {
        modals_[i] = modals_[i + 1];
    }
    modalDepth_--;
    modals_[modalDepth_] = nullptr;

    revealAfterModal_unlocked();
}

// ---------------------------------------------------------------------------
// Public API. Each entry point acquires the mutex once.
// ---------------------------------------------------------------------------

void ViewStack::push(IView* view, void* context) {
    StackLock lock(mutex_);
    push_unlocked(view, context);
}

bool ViewStack::pop() {
    StackLock lock(mutex_);
    return pop_unlocked();
}

void ViewStack::replace(IView* view, void* context) {
    StackLock lock(mutex_);
    if (!view) {
        LOG_W(TAG, "Attempted to replace with null view");
        return;
    }
    if (depth_ == 0) {
        push_unlocked(view, context);
        return;
    }

    IView* top = stack_[depth_ - 1];
    if (exclusiveOwner_ && exclusiveOwner_ != view && exclusiveOwner_ != top) {
        LOG_W(TAG, "replace('%s') blocked: exclusive lock held by %p",
              view->getName(), exclusiveOwner_);
        return;
    }
    if (refusesPluginLayer_unlocked(view, false)) return;

    if (top) {
        top->onExit();
        forgetLayer(top);
        LOG_D(TAG, "Replaced view '%s'", top->getName());
    }

    stack_[depth_ - 1] = view;
    enter_unlocked(view);
    view->onEnter(context);
    escalatePending_unlocked(view->preferredEnterRefresh());

    LOG_D(TAG, "Replaced with view '%s'", view->getName());
}

void ViewStack::popToRoot() {
    StackLock lock(mutex_);
    while (depth_ > 1) {
        if (!pop_unlocked()) break;
    }
}

void ViewStack::popToAnchor(IView* anchor) {
    StackLock lock(mutex_);
    while (depth_ > 1) {
        IView* cur = stack_[depth_ - 1];
        if (cur == anchor) break;
        if (!pop_unlocked()) break;
    }
}

void ViewStack::popToDepth(uint8_t targetDepth) {
    StackLock lock(mutex_);
    while (depth_ > targetDepth && depth_ > 1) {
        if (!pop_unlocked()) break;
    }
}

void ViewStack::popPluginViewsToDepth(uint8_t targetDepth) {
    StackLock lock(mutex_);
    while (depth_ > targetDepth && depth_ > 1) {
        IView* top = stack_[depth_ - 1];
        if (!top || !top->isPluginOwned() || !pop_unlocked()) break;
    }
}

bool ViewStack::hasPluginOwnedView() const {
    StackLock lock(mutex_);
    for (uint8_t i = 0; i < depth_; ++i) {
        if (stack_[i] && stack_[i]->isPluginOwned()) return true;
    }
    return false;
}

IView* ViewStack::pluginTopLayer() const {
    StackLock lock(mutex_);
    for (uint8_t i = modalDepth_; i > 0; --i) {
        IView* modal = modals_[i - 1];
        if (modal->isPluginOwned() || !modal->isNotice()) return modal;
    }
    return depth_ == 0 ? nullptr : stack_[depth_ - 1];
}

bool ViewStack::popPluginTopLayer() {
    StackLock lock(mutex_);
    IView* top = pluginTopLayer();
    if (!top || !top->isPluginOwned()) return false;
    if (isModalShown(top)) {
        removeModal_unlocked(top);
        return true;
    }
    return pop_unlocked();
}

IView* ViewStack::current() const {
    StackLock lock(mutex_);
    if (depth_ == 0) return nullptr;
    return stack_[depth_ - 1];
}

IView* ViewStack::at(uint8_t idx) const {
    StackLock lock(mutex_);
    if (idx >= depth_) return nullptr;
    return stack_[idx];
}

void ViewStack::dispatchKey(char key) {
    StackLock lock(mutex_);
    if (keysIgnored_) return;
    resetInactivityTimer();
    A11yAnnouncer::instance().noteInput();
    const bool toPlugin = topIsPluginOwned_unlocked();

    if (modalDepth_ > 0) {
        // Input stays on the top modal and never falls through to the view (or
        // lower modals) behind it.
        InputResult result = modals_[modalDepth_ - 1]->onKey(key);
        if (result == InputResult::REQUEST_POP) {
            hideModal_unlocked();
        }
    } else if (IView* view = (depth_ == 0) ? nullptr : stack_[depth_ - 1]) {
        keyTarget_ = view;
        InputResult result = view->onKey(key);
        keyTarget_ = nullptr;
        if (result == InputResult::REQUEST_POP) {
            pop_unlocked();
        }
    }

    if (toPlugin && !keysIgnored_) {
        cdc::core::EventBus::instance().publish(cdc::core::EventType::KEY_PRESSED,
                                                static_cast<uint8_t>(key));
    }
}

void ViewStack::dispatchKeyboard(const KeyboardEvent& ev) {
    StackLock lock(mutex_);
    if (keysIgnored_) return;
    resetInactivityTimer();
    A11yAnnouncer::instance().noteInput();

    const bool modal = modalDepth_ > 0;
    IView* target = topLayer_unlocked();
    if (!target) return;
    const bool toPlugin = target->isPluginOwned();

    if (!modal) keyTarget_ = target;
    InputResult result = target->onKeyboard(ev);
    char key = 0;
    if (result == InputResult::IGNORED) {
        key = keypadKeyFor(ev);
        // A confirmation takes Y only from the badge keypad.
        if (key == keypad_key::YES && target->isConfirmation()) key = 0;
        if (key != 0) result = target->onKey(key);
    }
    keyTarget_ = nullptr;
    if (result == InputResult::REQUEST_POP) {
        if (modal) {
            hideModal_unlocked();
        } else {
            pop_unlocked();
        }
    }

    if (key != 0 && toPlugin && !keysIgnored_) {
        cdc::core::EventBus::instance().publish(cdc::core::EventType::KEY_PRESSED,
                                                static_cast<uint8_t>(key));
    }
}

InputResult ViewStack::dispatchLongPress(char key) {
    StackLock lock(mutex_);
    if (keysIgnored_) return InputResult::IGNORED;
    resetInactivityTimer();
    A11yAnnouncer::instance().noteInput();
    const bool toPlugin = topIsPluginOwned_unlocked();
    const InputResult result = longPress_unlocked(key);
    // A press on a system layer, or one that started ignoring keys, stays with the system.
    if (toPlugin && !keysIgnored_) {
        cdc::core::EventBus::instance().publish(cdc::core::EventType::KEY_LONG_PRESS,
                                                static_cast<uint8_t>(key));
    }
    return result;
}

/** \brief dispatchLongPress() without the lock, the ignore check and the event. */
InputResult ViewStack::longPress_unlocked(char key) {
    if (key == KEY_CANCEL) {
        cancelTop_unlocked();
        return InputResult::CONSUMED;
    }

    if (modalDepth_ > 0) {
        InputResult result = modals_[modalDepth_ - 1]->onLongPress(key);
        if (result == InputResult::REQUEST_POP) hideModal_unlocked();
        return result;
    }

    IView* view = (depth_ == 0) ? nullptr : stack_[depth_ - 1];
    if (!view) {
        return InputResult::IGNORED;
    }
    keyTarget_ = view;
    InputResult result = view->onLongPress(key);
    keyTarget_ = nullptr;
    if (result == InputResult::REQUEST_POP) pop_unlocked();
    return result;
}

/**
 * \brief Runs the cancel path of whatever has the input: the topmost modal
 *        that is a cancel target, else the exclusive owner, else the top view.
 *
 * A modal whose onCancel() returns IGNORED (a sticky notice) is skipped and
 * stays shown.
 * An exclusive owner with a cancel callback is cancelled through it. If that
 * releases the stack and leaves the top view in place (an owner token that is
 * not a view), the top view is cancelled as well.
 */
void ViewStack::cancelTop_unlocked() {
    for (uint8_t i = modalDepth_; i > 0; --i) {
        IView* modal = modals_[i - 1];
        InputResult result = modal->onCancel();
        if (result == InputResult::IGNORED) continue;
        if (result == InputResult::REQUEST_POP) removeModal_unlocked(modal);
        return;
    }

    IView* top = (depth_ == 0) ? nullptr : stack_[depth_ - 1];
    if (exclusiveOwner_ && exclusiveCancel_) {
        const uint8_t modalsBefore = modalDepth_;
        cancelExclusive();
        IView* now = (depth_ == 0) ? nullptr : stack_[depth_ - 1];
        if (exclusiveOwner_ || now != top || modalDepth_ != modalsBefore) return;
    }
    if (!top) return;

    keyTarget_ = top;
    InputResult result = top->onCancel();
    keyTarget_ = nullptr;
    if (result != InputResult::CONSUMED && depth_ > 1) pop_unlocked();
}

void ViewStack::ignoreKeysUntilRelease() {
    StackLock lock(mutex_);
    keysIgnored_ = true;
}

bool ViewStack::drainIgnoredKeys(hal::IKeypad& keypad) {
    StackLock lock(mutex_);
    if (!keysIgnored_) return false;
    // A press queued before the keypad reports idle is cleared with the rest.
    const bool keyDown = keypad.anyKeyDown();
    keypad.clearBuffer();
    if (!keyDown && !(promptRevealed_ && needsRender())) keysIgnored_ = false;
    return true;
}

bool ViewStack::pushPrompt(IView* prompt) {
    return showPrompt(prompt, false);
}

bool ViewStack::showModalPrompt(IView* prompt) {
    return showPrompt(prompt, true);
}

/**
 * \brief Shows a prompt, renders it synchronously and then ignores keys until
 *        all are released, all under the stack mutex.
 * \param prompt Prompt view.
 * \param modal true shows it as the top modal, false pushes it.
 * \return false if a PIN entry is the current view or the stack refused it.
 */
bool ViewStack::showPrompt(IView* prompt, bool modal) {
    StackLock lock(mutex_);
    IView* top = (depth_ == 0) ? nullptr : stack_[depth_ - 1];
    if (!prompt || (top && top->isPinEntry())) return false;

    if (modal) {
        showModal(prompt);
        if (getModal() != prompt) return false;
    } else {
        push_unlocked(prompt, nullptr);
        if (depth_ == 0 || stack_[depth_ - 1] != prompt) return false;
    }
    render(true);
    keysIgnored_ = true;
    return true;
}

void ViewStack::dispatchTick(uint32_t nowMs) {
    StackLock lock(mutex_);
    nowMs_ = nowMs;
    if (modalDepth_ > 0) {
        modals_[modalDepth_ - 1]->onTick(nowMs);
    }
    IView* view = (depth_ == 0) ? nullptr : stack_[depth_ - 1];
    if (view) {
        view->onTick(nowMs);
    }
    if (announceDeferred_ && !announcementsHeld_unlocked() && !needsRender()) announce_unlocked();
}

void ViewStack::render(bool synchronous) {
    StackLock lock(mutex_);
    IView* view = (depth_ == 0) ? nullptr : stack_[depth_ - 1];
    if (!view) {
        return;
    }

    hal::IDisplay* display = hal::getDisplayInstance();
    // A revealed prompt takes keys only once the panel shows it.
    synchronous = synchronous || promptRevealed_;
    promptRevealed_ = false;

    if (modalDepth_ > 0) {
        // Modals own the screen and stack on top of the base view. Repaint the
        // base first (when dirty or on a composite repaint, e.g. after a modal
        // was dismissed) and then draw every modal bottom-to-top in the same
        // pass, so the composite stays correct and nothing of a gone modal lingers.
        bool baseDirty = view->needsRender();
        bool anyModalDirty = false;
        for (uint8_t i = 0; i < modalDepth_; ++i) {
            if (modals_[i]->needsRender()) { anyModalDirty = true; break; }
        }
        if (!baseDirty && !anyModalDirty && !needsCompositeRepaint_) {
            return;
        }
        if (baseDirty || needsCompositeRepaint_) {
            renderLayer_unlocked(view, false, display);
        }
        for (uint8_t i = 0; i < modalDepth_; ++i) {
            renderLayer_unlocked(modals_[i], true, display);
        }
        if (display) {
            // The composite repaint fixes the framebuffer; the flush itself
            // stays PARTIAL unless something escalated pendingRefresh_.
            hal::RefreshMode mode = strongerRefresh(pendingRefresh_, hal::RefreshMode::PARTIAL);
            if (synchronous) display->flushSync(mode);
            else             display->flush(mode);
        }
        needsCompositeRepaint_ = false;
        pendingRefresh_ = hal::RefreshMode::PARTIAL_LIGHT;
        announce_unlocked();
        return;
    }

    if (!view->needsRender()) {
        return;
    }
    renderLayer_unlocked(view, false, display);

    hal::RefreshMode mode = strongerRefresh(
        pendingRefresh_,
        view->prefersLightRefresh() ? hal::RefreshMode::PARTIAL_LIGHT : hal::RefreshMode::PARTIAL);
    if (display) {
        if (synchronous) display->flushSync(mode);
        else             display->flush(mode);
    }
    pendingRefresh_ = hal::RefreshMode::PARTIAL_LIGHT;
    announce_unlocked();
}

void ViewStack::renderLayer_unlocked(IView* layer, bool partial, hal::IDisplay* display) {
    resetTextState(display);
    TextCapture& capture = TextCapture::instance();
    capture.begin(layer);
    layer->render(partial);
    capture.end();
    layer->clearDirty();
    if (layer->isPluginOwned()) drawPluginFrame(display);
}

void ViewStack::enter_unlocked(IView* layer) {
    forgetLayer(layer);
    if (layer != topLayer_unlocked()) {
        baseEntered_ = true;
        return;
    }
    topEntered_ = true;
    topResumed_ = false;
}

IView* ViewStack::topLayer_unlocked() const {
    if (modalDepth_ > 0) return modals_[modalDepth_ - 1];
    return depth_ > 0 ? stack_[depth_ - 1] : nullptr;
}

bool ViewStack::topIsPluginOwned_unlocked() const {
    const IView* top = topLayer_unlocked();
    return top && top->isPluginOwned();
}

IView* ViewStack::topLayer() const {
    StackLock lock(mutex_);
    return topLayer_unlocked();
}

bool ViewStack::announcementsHeld_unlocked() const {
    const IView* top = topLayer_unlocked();
    return announceHold_ > 0 && top && top->isPluginOwned() && nowMs_ - holdSinceMs_ < ANNOUNCE_HOLD_MAX_MS;
}

void ViewStack::announce_unlocked() {
    announceDeferred_ = announcementsHeld_unlocked();
    if (announceDeferred_) return;
    A11yAnnouncer& announcer = A11yAnnouncer::instance();
    const bool entered = topEntered_;
    const bool resumed = topResumed_;
    topEntered_ = false;
    topResumed_ = false;
    if (!announcer.enabled()) return;
    announcer.update(topLayer_unlocked(), entered, resumed);
}

void ViewStack::announceDrawn() {
    StackLock lock(mutex_);
    A11yAnnouncer::instance().noteDrawn(topLayer_unlocked());
    announce_unlocked();
}

void ViewStack::holdAnnouncements() {
    StackLock lock(mutex_);
    if (announceHold_++ == 0) holdSinceMs_ = nowMs_;
}

void ViewStack::releaseAnnouncements() {
    StackLock lock(mutex_);
    if (announceHold_ == 0 || --announceHold_ > 0) return;
    if (!needsRender()) announce_unlocked();
}

void ViewStack::requestRepaint() {
    StackLock lock(mutex_);
    if (depth_ > 0) stack_[depth_ - 1]->markDirty();
    if (modalDepth_ > 0) needsCompositeRepaint_ = true;
}

void ViewStack::listNavChanged() {
    StackLock lock(mutex_);
    if (depth_ > 0) stack_[depth_ - 1]->onListNavChanged();
    for (uint8_t i = 0; i < modalDepth_; ++i) modals_[i]->onListNavChanged();
    requestRepaint();
}

void ViewStack::drawPluginFrame(hal::IDisplay* display) {
    if (!display) return;
    display->drawRect(0, 0, display->getWidth(), display->getHeight(), kBlack);
}

bool ViewStack::needsRender() const {
    StackLock lock(mutex_);
    for (uint8_t i = 0; i < modalDepth_; ++i) {
        if (modals_[i]->needsRender()) return true;
    }
    IView* view = (depth_ == 0) ? nullptr : stack_[depth_ - 1];
    return view && view->needsRender();
}

void ViewStack::showModal(IView* modal) {
    StackLock lock(mutex_);
    if (!modal) return;
    if (exclusiveOwner_ && exclusiveOwner_ != keyTarget_) {
        LOG_W(TAG, "showModal('%s') blocked: exclusive lock held by %p",
              modal->getName(), exclusiveOwner_);
        return;
    }
    if (refusesPluginLayer_unlocked(modal, true)) return;

    // If this modal is already stacked, lift it back to the top rather than
    // duplicating it (the shared toast/confirm singletons get re-shown in place).
    bool restacked = false;
    for (uint8_t i = 0; i < modalDepth_; ++i) {
        if (modals_[i] == modal) {
            for (uint8_t j = i + 1; j < modalDepth_; ++j) modals_[j - 1] = modals_[j];
            modalDepth_--;
            restacked = true;
            break;
        }
    }

    // Stack full: drop the oldest modal that is not a confirmation. A
    // confirmation is never displaced; with only confirmations the new modal
    // is refused.
    bool topDropped = false;
    if (modalDepth_ >= MAX_MODAL_DEPTH) {
        uint8_t drop = 0;
        while (drop < modalDepth_ && modals_[drop]->isConfirmation()) ++drop;
        if (drop == modalDepth_) {
            LOG_W(TAG, "showModal('%s') refused: modal stack full of confirmations",
                  modal->getName());
            return;
        }
        topDropped = drop == modalDepth_ - 1;
        modals_[drop]->onExit();
        forgetLayer(modals_[drop]);
        for (uint8_t i = drop + 1; i < modalDepth_; ++i) modals_[i - 1] = modals_[i];
        modalDepth_--;
    }

    // Stacking on top of an existing modal, or re-showing a modal whose size
    // may have changed, repaints the composite bottom-up so the layering in the
    // framebuffer stays correct. The flush itself remains a partial; ghost
    // hygiene comes from the HAL escalation chain.
    if (modalDepth_ > 0 || restacked) needsCompositeRepaint_ = true;

    if (modalDepth_ > 0) {
        if (!topDropped) modals_[modalDepth_ - 1]->onPause();  // already covered otherwise
    } else {
        IView* base = (depth_ == 0) ? nullptr : stack_[depth_ - 1];
        if (base) base->onPause();  // counterpart to onResume() in hideModal
    }
    modals_[modalDepth_++] = modal;
    enter_unlocked(modal);
    modal->onEnter(nullptr);
    LOG_D(TAG, "Showing modal '%s' (depth=%d)", modal->getName(), modalDepth_);
}

void ViewStack::hideModal() {
    StackLock lock(mutex_);
    hideModal_unlocked();
}

void ViewStack::removeModal(IView* modal) {
    StackLock lock(mutex_);
    removeModal_unlocked(modal);
}

bool ViewStack::isTopModal(const IView* modal) const {
    StackLock lock(mutex_);
    return modalDepth_ > 0 && modals_[modalDepth_ - 1] == modal;
}

bool ViewStack::isPinEntryOpen() const {
    StackLock lock(mutex_);
    return depth_ > 0 && stack_[depth_ - 1] && stack_[depth_ - 1]->isPinEntry();
}

bool ViewStack::hasConfirmation() const {
    StackLock lock(mutex_);
    for (uint8_t i = 0; i < modalDepth_; ++i) {
        if (modals_[i]->isConfirmation()) return true;
    }
    for (uint8_t i = 0; i < depth_; ++i) {
        if (stack_[i] && stack_[i]->isConfirmation()) return true;
    }
    return false;
}

bool ViewStack::isModalShown(const IView* modal) const {
    StackLock lock(mutex_);
    for (uint8_t i = 0; i < modalDepth_; ++i) {
        if (modals_[i] == modal) return true;
    }
    return false;
}

bool ViewStack::contains(const IView* layer) const {
    StackLock lock(mutex_);
    for (uint8_t i = 0; i < depth_; ++i) {
        if (stack_[i] == layer) return true;
    }
    return isModalShown(layer);
}

void ViewStack::forceRefresh(hal::RefreshMode mode) {
    StackLock lock(mutex_);
    escalatePending_unlocked(mode);
    // Make the request self-sufficient: mark the top-most visible surface
    // dirty so the next render pass actually flushes.
    if (modalDepth_ > 0) {
        modals_[modalDepth_ - 1]->markDirty();
    } else if (depth_ > 0 && stack_[depth_ - 1]) {
        stack_[depth_ - 1]->markDirty();
    }
}

void ViewStack::setInactivityTimeout(InactivityCallback callback, uint32_t timeoutMs) {
    StackLock lock(mutex_);
    inactivityCallback_ = callback;
    inactivityTimeoutMs_ = timeoutMs;
    lastActivityMs_ = 0;
    LOG_D(TAG, "Inactivity timeout set: %lu ms", timeoutMs);
}

void ViewStack::resetInactivityTimer() {
    StackLock lock(mutex_);
    lastActivityMs_ = 0;
}

uint32_t ViewStack::idleMs(uint32_t nowMs) const {
    StackLock lock(mutex_);
    if (!lastActivityMs_) return 0;
    // Signed: callers on other tasks may pass a time older than lastActivityMs_.
    const int32_t idle = static_cast<int32_t>(nowMs - lastActivityMs_);
    return idle > 0 ? static_cast<uint32_t>(idle) : 0;
}

void ViewStack::checkInactivity(uint32_t nowMs) {
    InactivityCallback cb = nullptr;
    bool triggered = false;
    uint32_t elapsedForLog = 0;

    {
        StackLock lock(mutex_);
        if (inactivityTimeoutMs_ == 0 || !inactivityCallback_) {
            return;
        }
        if (lastActivityMs_ == 0) {
            lastActivityMs_ = nowMs;
            return;
        }
        uint32_t elapsed = nowMs - lastActivityMs_;
        if (elapsed >= inactivityTimeoutMs_) {
            cb = inactivityCallback_;
            triggered = true;
            elapsedForLog = elapsed;
            lastActivityMs_ = nowMs;
        }
    }

    if (cb && triggered) {
        LOG_I(TAG, "Inactivity timeout triggered after %lu ms", elapsedForLog);
        cb();
    }
}

void ViewStack::setOnRootReached(RootCallback callback) {
    StackLock lock(mutex_);
    rootCallback_ = callback;
}

bool ViewStack::acquireExclusive(const void* owner, ExclusiveCancel onCancel) {
    StackLock lock(mutex_);
    if (!owner) {
        LOG_W(TAG, "acquireExclusive called with null owner");
        return false;
    }
    if (exclusiveOwner_ && exclusiveOwner_ != owner) {
        LOG_W(TAG, "Exclusive lock already held by %p, refusing %p", exclusiveOwner_, owner);
        return false;
    }
    exclusiveOwner_ = owner;
    exclusiveCancel_ = onCancel;
    LOG_D(TAG, "Exclusive lock acquired by %p", owner);
    return true;
}

void ViewStack::cancelExclusive() {
    StackLock lock(mutex_);
    if (exclusiveOwner_ && exclusiveCancel_) {
        LOG_I(TAG, "Cancelling exclusive owner %p", exclusiveOwner_);
        exclusiveCancel_();
    }
}

bool ViewStack::releaseExclusive(const void* owner) {
    StackLock lock(mutex_);
    if (!exclusiveOwner_) {
        return false;
    }
    if (exclusiveOwner_ != owner) {
        LOG_W(TAG, "releaseExclusive: owner mismatch (held=%p, caller=%p)",
              exclusiveOwner_, owner);
        return false;
    }
    LOG_D(TAG, "Exclusive lock released by %p", owner);
    exclusiveOwner_ = nullptr;
    exclusiveCancel_ = nullptr;
    return true;
}

bool ViewStack::describeLayer(const IView* layer, IDescribeSink& sink, DescribeDetail detail,
                              uint32_t timeoutMs) const {
    if (!layer || xSemaphoreTakeRecursive(mutex_, pdMS_TO_TICKS(timeoutMs)) != pdTRUE) return false;
    const bool found = contains(layer);
    if (found) layer->describe(sink, detail);
    xSemaphoreGiveRecursive(mutex_);
    return found;
}

#if FEATURE_AGENT_DEBUG
bool ViewStack::describe(core::JsonWriter& w, uint32_t timeoutMs, bool withTop) const {
    if (xSemaphoreTakeRecursive(mutex_, pdMS_TO_TICKS(timeoutMs)) != pdTRUE) return false;

    w.key("depth");
    w.num(depth_);
    w.key("stack");
    w.beginArray();
    for (uint8_t i = 0; i < depth_; ++i) w.str(stack_[i]->getName());
    w.endArray();
    w.key("modals");
    w.beginArray();
    for (uint8_t i = 0; i < modalDepth_; ++i) w.str(modals_[i]->getName());
    w.endArray();
    w.key("exclusive");
    w.boolean(exclusiveOwner_ != nullptr);

    if (withTop) {
        const IView* top = nullptr;
        if (modalDepth_ > 0) top = modals_[modalDepth_ - 1];
        else if (depth_ > 0) top = stack_[depth_ - 1];
        w.key("top");
        if (top) {
            w.beginObject();
            w.key("name");
            w.str(top->getName());
            JsonDescribeSink sink(w);
            describeView(*top, sink, DescribeDetail::FULL);
            sink.finish();
            w.endObject();
        } else {
            w.null();
        }
    }

    xSemaphoreGiveRecursive(mutex_);
    return true;
}

bool ViewStack::debugNeedsRender(uint32_t timeoutMs, bool& dirty) const {
    if (xSemaphoreTakeRecursive(mutex_, pdMS_TO_TICKS(timeoutMs)) != pdTRUE) return false;
    dirty = needsRender();
    xSemaphoreGiveRecursive(mutex_);
    return true;
}
#endif

} // namespace cdc::ui
