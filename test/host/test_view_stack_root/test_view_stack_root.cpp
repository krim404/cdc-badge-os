// Host unit tests for ViewStack contracts.
// The root callback (setOnRootReached), which the OS UI uses to lock the badge
// whenever the lock screen is the only view left:
//   - every path that leaves the root alone runs the callback exactly once:
//     pop, REQUEST_POP from a key, long press N, popToRoot, popToDepth,
//     popToAnchor and remove
//   - the callback sees the root as the only view and runs with the mutex held
//   - transitions that keep a view above the root, a refused pop, push and
//     replace do not run it
// Prompts (pushPrompt, showModalPrompt) and the key guard:
//   - a modal that closes onto the exclusive owner (a firmware prompt) makes
//     the stack ignore keys until all are released; onto a system
//     confirmation, view or modal, also until that is rendered
//   - a prompt is rendered before it returns and takes no key pressed before
//     it was shown: neither a buffered key, nor a held key before its release,
//     nor a key fetched earlier and dispatched late, nor a long press
//   - no prompt is shown over a PIN entry or when the stack refuses it
//   - a key that a plugin-owned layer received reaches the event bus as
//     KEY_PRESSED, a long press as KEY_LONG_PRESS, after it was handled,
//     unless the handling started ignoring keys (a firmware prompt that
//     closed); a key of a system layer never does; keysIgnored() follows the
//     ignore state
// pop() reports whether it popped.
// The inactivity time restarts on every short and long key press; showing a
// prompt (a host request such as a FIDO2 prompt) does not restart it.
// The exclusive owner:
//   - popToRoot, popToDepth and popToAnchor stop at a pop the owner refuses
//   - the owner may show a modal from its own key or long-press handler,
//     nobody else may
//   - cancelExclusive runs the cancel callback of the current owner, with the
//     mutex held, so the owner can release and clear the stack; it is a no-op
//     after release or for an owner without a callback
// Long press of N, the system cancel command:
//   - never reaches onLongPress(); a view cannot swallow it
//   - runs onCancel() of the top modal, else of the top view; REQUEST_POP
//     hides the modal or pops the view, CONSUMED leaves it to the view
//   - a prompt whose cancel hides itself (the transfer consent) closes
//     alone; the view below gets no cancel
//   - a modal that answers IGNORED (a sticky notice) stays shown and the
//     cancel goes on as if it were not there
//   - an exclusive owner is cancelled through its cancel callback; an owner
//     token that is not a view is released and the top view cancelled too
// Lifecycle hooks of a ViewBase view:
//   - hide runs when the view is covered and when it leaves the stack (pop,
//     long press N, remove); show runs when it is uncovered; replace keeps
//     them silent once they are cleared
// The unlocked screen (UnlockedView) on the real ViewStack, directly above the
// root and below the main menu:
//   - Y opens the main menu, which N leaves back to the unlocked screen
//     without locking; the digit keys do nothing
//   - 3 on a favorite tile opens the editor at its slot; on the status bar and
//     the light and alarm tiles it does nothing
//   - N and long N on the unlocked screen leave the root alone (lock), once
//   - the PIN entry is replaced by it without locking; the auto-lock from
//     deep in the menus locks once
//   - the auto-lock time left shows in whole minutes rounded up, "< 1" below
//     one minute, a held-off auto-lock as its own line; labels are text,
//     never formats; the view redraws only when the shown text changes
// The frame sequencer (FrameSequencer) and its users:
//   - a sequence plays a run of frames of a set forward or backward; a run of
//     length 0 or one that leaves the set does not start; a frame advances
//     only after the frame time and once it is on the panel, the last one
//     ends the sequence; the frame time is per sequence
//   - anyRunning() counts every running sequencer through start, end, stop,
//     finish, restart and destruction
//   - a sequence starts only with a display that is not failed and without a
//     modal
//   - the padlock animation (PadlockAnimation) plays its frames at its own
//     frame time: unlock from CLOSED up to the frame before OPEN, lock from
//     OPEN down to CLOSED
//   - on the unlocked screen the intermediate frames flush PARTIAL_LIGHT and
//     the final frame PARTIAL; Y and N end it without the final frame (the
//     menu or the lock comes at once), any other key shows the final frame at
//     once, and a modal covering the screen ends it at the final frame
//   - with custom frames (LockImage::frames(), stubbed here) the unlocked
//     screen plays them last to first with the same refresh rules
// Plugin pops and confirmations:
//   - popPluginViewsToDepth pops only plugin-owned views and stops at the
//     first system view, also an exclusive owner
//   - a plugin's pop (popPluginTopLayer) and repaint target (pluginTopLayer)
//     look through system notices, which stay shown: the plugin's modal goes
//     before its view; a system modal that is no notice, a system view, the
//     root and a pop the exclusive owner refuses stay
//   - topLayer() is the top modal, else the top view; listNavChanged() reaches
//     the top view and every shown modal and repaints
//   - a full modal stack drops its oldest modal that is not a confirmation
//     and refuses a new modal when all stacked modals are confirmations
//   - hasConfirmation sees confirmations among views and modals
//   - no plugin-owned view, replacement or modal is shown on the locked badge
//     or over a system confirmation or PIN entry
// The plugin frame:
//   - every plugin-owned layer, base view or modal, is followed by a 1 px black
//     rectangle on the outermost screen pixels, so a plugin that fills the
//     whole screen cannot cover it
//   - system views draw no frame; a system modal over a plugin view is drawn
//     after the frame of the plugin view
// Compiles components/cdc_ui/src/ViewStack.cpp and the padlock frames against
// the neighbouring `freertos/` shim. Logging, the event bus, the display, the
// lock-screen pictures and the drawing of the unlocked screen are stubbed here.
// Run with: pio test -e native

#include <initializer_list>
#include <vector>
#include <unity.h>

#include "cdc_hal/IKeypad.h"

int g_lockDepth = 0;

#include "../../../components/cdc_core/src/Cp437.cpp"
#include "../../../components/cdc_core/src/JsonWriter.cpp"
#include "../../../components/cdc_ui/src/ViewStack.cpp"
#include "../fakes/A11ySupport.h"
#include "../../../components/cdc_os_ui/src/views/PadlockAnimation.cpp"
#include "cdc_os_ui/views/UnlockedView.h"

void log_write(log_level_t, const char*, const char*, ...) {}

namespace cdc::core {
EventBus& EventBus::instance() {
    static EventBus bus;
    return bus;
}
int g_keysPublished = 0;
int g_longPressesPublished = 0;
bool EventBus::publish(EventType type, uint32_t) {
    if (type == EventType::KEY_PRESSED) ++g_keysPublished;
    if (type == EventType::KEY_LONG_PRESS) ++g_longPressesPublished;
    return true;
}
}  // namespace cdc::core

namespace cdc::ui {
// Drawing, tiles, context menus and the description are not under test.
void UnlockedView::render(bool) {}
const char* UnlockedView::getFooterHint() const { return ""; }
void UnlockedView::refreshFavorites() {}
void UnlockedView::checkCounts() {}
int s_activated = 0;
void UnlockedView::activateFocus() { ++s_activated; }
void UnlockedView::describe(IDescribeSink&, DescribeDetail) const {}

// Lock-screen pictures: no files, custom frames settable per test.
FrameSet s_customFrames;
void LockImage::refresh() {}
const FrameSet& LockImage::frames() { return s_customFrames; }
}  // namespace cdc::ui

using namespace cdc::ui;

namespace {

int s_drawSeq = 0;

/** \brief Display that records the last drawRect call and its draw order. */
class FakeDisplay : public cdc::hal::IDisplay {
public:
    static constexpr uint16_t kWidth = 296;
    static constexpr uint16_t kHeight = 128;

    bool init() override { return true; }
    bool start() override { return true; }
    void stop() override {}
    cdc::core::ServiceState getState() const override { return state; }
    const char* getName() const override { return "FakeDisplay"; }
    void clear() override {}
    void flush(cdc::hal::RefreshMode mode) override { ++flushes; lastMode = mode; }
    void flushSync(cdc::hal::RefreshMode mode) override { ++flushes; lastMode = mode; }
    uint32_t refreshesRequested() const override { return requested; }
    uint32_t refreshesCompleted() const override { return completed; }
    bool isBusy() const override { return false; }
    uint16_t getWidth() const override { return kWidth; }
    uint16_t getHeight() const override { return kHeight; }
    void setBacklight(uint16_t) override {}
    void saveBacklight() override {}
    uint16_t getBacklight() const override { return 0; }
    bool isBacklightOn() const override { return false; }
    void backlightOn() override {}
    void backlightOff() override {}
    void* getNativeHandle() override { return nullptr; }
    void showSplash(const char*) override {}
    void drawPixel(int16_t, int16_t, uint16_t) override {}
    void drawLine(int16_t, int16_t, int16_t, int16_t, uint16_t) override {}
    void drawRect(int16_t x, int16_t y, int16_t w, int16_t h, uint16_t color) override {
        ++rects;
        rectSeq = ++s_drawSeq;
        rx = x; ry = y; rw = w; rh = h; rcolor = color;
    }
    void fillRect(int16_t, int16_t, int16_t, int16_t, uint16_t) override {}
    void setCursor(int16_t, int16_t) override {}
    void setTextColor(uint16_t) override {}
    void setTextSize(uint8_t) override {}
    void setFont(const void*) override {}
    void print(const char*) override {}
    void printf(const char*, ...) override {}

    int rects = 0;
    int flushes = 0;
    cdc::hal::RefreshMode lastMode = cdc::hal::RefreshMode::FULL;
    uint32_t requested = 0;
    uint32_t completed = 0;
    cdc::core::ServiceState state = cdc::core::ServiceState::STARTED;
    int rectSeq = 0;
    int16_t rx = -1, ry = -1, rw = -1, rh = -1;
    uint16_t rcolor = 0xFFFF;
};

FakeDisplay s_display;

}  // namespace

namespace cdc::hal {
IDisplay* getDisplayInstance() { return &s_display; }
}  // namespace cdc::hal

namespace {

/** \brief Minimal view whose key handlers return a settable result. */
class FakeView : public IView {
public:
    explicit FakeView(const char* name) : name_(name) {}
    void onEnter(void*) override {}
    void onExit() override { ++exits; }
    void onResume() override {}
    void onListNavChanged() override { ++listNavChanges; }
    void render(bool) override { ++renders; renderSeq = ++s_drawSeq; }
    bool needsRender() const override { return dirty; }
    void markDirty() override { dirty = true; }
    void clearDirty() override { dirty = false; }
    InputResult onKey(char) override {
        ++keys;
        if (modalOnKey) ViewStack::instance().showModal(modalOnKey);
        if (ignoreOnKey) ViewStack::instance().ignoreKeysUntilRelease();
        return keyResult;
    }
    InputResult onLongPress(char) override { ++keys; return keyResult; }
    InputResult onCancel() override {
        ++cancels;
        if (hideOnCancel) ViewStack::instance().hideModal();
        return cancelResult;
    }
    bool isPinEntry() const override { return pinEntry; }
    bool isConfirmation() const override { return confirmation; }
    bool isNotice() const override { return notice; }
    bool isPluginOwned() const override { return pluginOwned; }
    const char* getName() const override { return name_; }

    InputResult keyResult = InputResult::IGNORED;
    InputResult cancelResult = InputResult::REQUEST_POP;
    IView* modalOnKey = nullptr;
    bool ignoreOnKey = false;
    bool hideOnCancel = false;  ///< onCancel() hides the top modal itself, like a consent prompt.
    bool dirty = false;
    bool pinEntry = false;
    bool confirmation = false;
    bool notice = false;
    bool pluginOwned = false;
    int exits = 0;
    int renders = 0;
    int renderSeq = 0;
    int keys = 0;
    int cancels = 0;
    int listNavChanges = 0;

private:
    const char* name_;
};

FakeView s_root("Root");
FakeView s_a("A");
FakeView s_b("B");
FakeView s_c("C");

/** \brief Keypad with a one-slot buffer and a settable "any key held" state. */
class FakeKeypad : public cdc::hal::IKeypad {
public:
    bool init() override { return true; }
    bool start() override { return true; }
    void stop() override {}
    cdc::core::ServiceState getState() const override { return cdc::core::ServiceState::STARTED; }
    const char* getName() const override { return "FakeKeypad"; }
    void poll() override {}
    bool isKeyPressed(cdc::hal::Key) const override { return held; }
    cdc::hal::Key getNextKey() override {
        cdc::hal::Key key = buffered;
        buffered = cdc::hal::Key::KEY_NONE;
        return key;
    }
    cdc::hal::KeyEvent getNextEvent() override { return {getNextKey(), false}; }
    bool hasKey() const override { return buffered != cdc::hal::Key::KEY_NONE; }
    bool anyKeyDown() const override { return held; }
    void setCallback(cdc::hal::KeyCallback) override {}
    void setLongPressEnabled(bool, uint32_t) override {}
    void setKeyLockArmed(bool) override {}
    bool isKeyLocked() const override { return false; }
    bool isKeyUnlockHeld() const override { return false; }
    void setPanicChordCallback(PanicChordCallback) override {}
    void prepareForSleep() override {}
    void recoverFromSleep() override {}
    void clearBuffer() override { buffered = cdc::hal::Key::KEY_NONE; }

    cdc::hal::Key buffered = cdc::hal::Key::KEY_NONE;
    bool held = false;
};

FakeKeypad s_keypad;

/** \brief One ui_process key pass: drain while ignored, else dispatch one key. */
void keyPass() {
    if (ViewStack::instance().drainIgnoredKeys(s_keypad)) return;
    cdc::hal::Key key = s_keypad.getNextKey();
    if (key != cdc::hal::Key::KEY_NONE) {
        ViewStack::instance().dispatchKey(static_cast<char>(key));
    }
}

int s_calls = 0;
uint8_t s_depthSeen = 0;
IView* s_topSeen = nullptr;
int s_lockDepthSeen = 0;

void onRoot() {
    ++s_calls;
    s_depthSeen = ViewStack::instance().depth();
    s_topSeen = ViewStack::instance().current();
    s_lockDepthSeen = g_lockDepth;
}

ViewStack& stack() { return ViewStack::instance(); }

/** \brief Pushes the given views above the root. */
void pushAll(std::initializer_list<IView*> views) {
    for (IView* v : views) stack().push(v);
}

}  // namespace

void setUp(void) {
    stack().setOnRootReached(nullptr);
    stack().releaseExclusive(stack().exclusiveOwner());
    if (stack().depth() == 0) stack().push(&s_root);
    while (stack().hasModal()) stack().hideModal();
    stack().popToRoot();
    s_keypad.buffered = cdc::hal::Key::KEY_NONE;
    s_keypad.held = false;
    stack().drainIgnoredKeys(s_keypad);
    for (FakeView* v : {&s_root, &s_a, &s_b, &s_c}) {
        v->keyResult = InputResult::IGNORED;
        v->cancelResult = InputResult::REQUEST_POP;
        v->modalOnKey = nullptr;
        v->ignoreOnKey = false;
        v->hideOnCancel = false;
        v->cancels = 0;
        v->dirty = false;
        v->pinEntry = false;
        v->confirmation = false;
        v->notice = false;
        v->pluginOwned = false;
        v->renders = 0;
        v->renderSeq = 0;
        v->keys = 0;
        v->listNavChanges = 0;
    }
    s_calls = 0;
    s_depthSeen = 0;
    s_topSeen = nullptr;
    s_lockDepthSeen = 0;
    cdc::core::g_keysPublished = 0;
    cdc::core::g_longPressesPublished = 0;
    s_display.rects = 0;
    s_display.requested = 0;
    s_display.completed = 0;
    s_display.state = cdc::core::ServiceState::STARTED;
    stack().setOnRootReached(onRoot);
}

void tearDown(void) {}

static void test_pop_to_root_runs_callback_once(void) {
    pushAll({&s_a});
    stack().pop();
    TEST_ASSERT_EQUAL_INT(1, s_calls);
    TEST_ASSERT_EQUAL_UINT8(1, s_depthSeen);
    TEST_ASSERT_EQUAL_PTR(&s_root, s_topSeen);
    TEST_ASSERT_GREATER_THAN_INT(0, s_lockDepthSeen);
    TEST_ASSERT_EQUAL_INT(0, g_lockDepth);
}

static void test_pop_above_root_does_not_run_callback(void) {
    pushAll({&s_a, &s_b});
    stack().pop();
    TEST_ASSERT_EQUAL_INT(0, s_calls);
    TEST_ASSERT_EQUAL_UINT8(2, stack().depth());
}

static void test_refused_pop_at_root_does_not_run_callback(void) {
    stack().pop();
    TEST_ASSERT_EQUAL_INT(0, s_calls);
    TEST_ASSERT_EQUAL_UINT8(1, stack().depth());
}

static void test_key_request_pop_runs_callback(void) {
    pushAll({&s_a});
    s_a.keyResult = InputResult::REQUEST_POP;
    stack().dispatchKey('N');
    TEST_ASSERT_EQUAL_INT(1, s_calls);
    TEST_ASSERT_EQUAL_PTR(&s_root, s_topSeen);
}

static void test_long_press_n_runs_callback(void) {
    pushAll({&s_a});
    stack().dispatchLongPress('N');
    TEST_ASSERT_EQUAL_INT(1, s_calls);
    TEST_ASSERT_EQUAL_PTR(&s_root, s_topSeen);
}

static void test_pop_to_root_from_deep_stack_runs_callback_once(void) {
    pushAll({&s_a, &s_b, &s_c});
    stack().popToRoot();
    TEST_ASSERT_EQUAL_INT(1, s_calls);
    TEST_ASSERT_EQUAL_UINT8(1, s_depthSeen);
}

static void test_pop_to_depth_and_anchor_run_callback(void) {
    pushAll({&s_a, &s_b});
    stack().popToDepth(2);
    TEST_ASSERT_EQUAL_INT(0, s_calls);
    stack().popToDepth(1);
    TEST_ASSERT_EQUAL_INT(1, s_calls);

    pushAll({&s_a, &s_b});
    stack().popToAnchor(&s_root);
    TEST_ASSERT_EQUAL_INT(2, s_calls);
    TEST_ASSERT_EQUAL_PTR(&s_root, s_topSeen);
}

static void test_remove_runs_callback_only_when_root_is_left_alone(void) {
    pushAll({&s_a, &s_b});
    stack().remove(&s_a);
    TEST_ASSERT_EQUAL_INT(0, s_calls);
    stack().remove(&s_b);
    TEST_ASSERT_EQUAL_INT(1, s_calls);
    TEST_ASSERT_EQUAL_UINT8(1, s_depthSeen);
    stack().remove(&s_root);
    TEST_ASSERT_EQUAL_INT(1, s_calls);
    TEST_ASSERT_EQUAL_UINT8(1, stack().depth());
}

static void test_pop_blocked_by_exclusive_owner_does_not_run_callback(void) {
    pushAll({&s_a});
    TEST_ASSERT_TRUE(stack().acquireExclusive(&s_b));
    stack().pop();
    TEST_ASSERT_EQUAL_INT(0, s_calls);
    TEST_ASSERT_EQUAL_UINT8(2, stack().depth());
    TEST_ASSERT_TRUE(stack().releaseExclusive(&s_b));
}

static void test_pop_to_helpers_stop_at_refused_pop(void) {
    pushAll({&s_a, &s_b});
    TEST_ASSERT_TRUE(stack().acquireExclusive(&s_c));
    stack().popToRoot();
    stack().popToDepth(1);
    stack().popToAnchor(&s_root);
    TEST_ASSERT_EQUAL_UINT8(3, stack().depth());
    TEST_ASSERT_EQUAL_INT(0, s_calls);
    TEST_ASSERT_TRUE(stack().releaseExclusive(&s_c));
}

// A plugin pops only its own views: the first system view above them stays,
// with everything below it, also when it is the exclusive owner.
static void test_pop_plugin_views_stops_at_system_view(void) {
    s_a.pluginOwned = true;
    s_c.pluginOwned = true;
    pushAll({&s_a, &s_b, &s_c});
    stack().popPluginViewsToDepth(1);
    TEST_ASSERT_EQUAL_UINT8(3, stack().depth());
    TEST_ASSERT_EQUAL_PTR(&s_b, stack().current());

    TEST_ASSERT_TRUE(stack().acquireExclusive(&s_b));
    stack().popPluginViewsToDepth(1);
    TEST_ASSERT_EQUAL_PTR(&s_b, stack().current());
    TEST_ASSERT_TRUE(stack().releaseExclusive(&s_b));

    s_b.pluginOwned = true;
    pushAll({&s_c});
    stack().popPluginViewsToDepth(2);
    TEST_ASSERT_EQUAL_UINT8(2, stack().depth());
    TEST_ASSERT_EQUAL_PTR(&s_a, stack().current());
    TEST_ASSERT_EQUAL_INT(0, s_calls);
}

// A plugin's pop looks through system notices: it closes the plugin's modal
// below them, then its view, and never the notice. A system modal that asks
// something, a system view or the root blocks it.
static void test_plugin_pop_looks_through_system_notices(void) {
    static FakeView notice("Notice");
    static FakeView pluginToast("PluginToast");
    static FakeView confirm("Confirm");
    notice.notice = true;
    pluginToast.notice = true;
    pluginToast.pluginOwned = true;
    s_a.pluginOwned = true;
    pushAll({&s_a});

    stack().showModal(&pluginToast);
    stack().showModal(&notice);
    TEST_ASSERT_EQUAL_PTR(&pluginToast, stack().pluginTopLayer());
    TEST_ASSERT_TRUE(stack().popPluginTopLayer());
    TEST_ASSERT_FALSE(stack().isModalShown(&pluginToast));
    TEST_ASSERT_TRUE(stack().isTopModal(&notice));
    TEST_ASSERT_EQUAL_PTR(&s_a, stack().pluginTopLayer());

    stack().showModal(&confirm);
    TEST_ASSERT_EQUAL_PTR(&confirm, stack().pluginTopLayer());
    TEST_ASSERT_FALSE(stack().popPluginTopLayer());
    TEST_ASSERT_EQUAL_UINT8(2, stack().depth());
    stack().removeModal(&confirm);

    TEST_ASSERT_TRUE(stack().acquireExclusive(&s_b));
    TEST_ASSERT_FALSE(stack().popPluginTopLayer());
    TEST_ASSERT_TRUE(stack().releaseExclusive(&s_b));

    TEST_ASSERT_TRUE(stack().popPluginTopLayer());
    TEST_ASSERT_EQUAL_UINT8(1, stack().depth());
    TEST_ASSERT_TRUE(stack().isTopModal(&notice));
    TEST_ASSERT_EQUAL_INT(1, s_calls);
    TEST_ASSERT_EQUAL_PTR(&s_root, stack().pluginTopLayer());
    TEST_ASSERT_FALSE(stack().popPluginTopLayer());

    pushAll({&s_b});
    TEST_ASSERT_FALSE(stack().popPluginTopLayer());
    TEST_ASSERT_EQUAL_PTR(&s_b, stack().current());
    TEST_ASSERT_TRUE(stack().isTopModal(&notice));
}

static void test_top_layer_and_list_nav_change(void) {
    static FakeView modal("Modal");
    pushAll({&s_a, &s_b});
    TEST_ASSERT_EQUAL_PTR(&s_b, stack().topLayer());
    stack().showModal(&modal);
    TEST_ASSERT_EQUAL_PTR(&modal, stack().topLayer());

    stack().listNavChanged();
    TEST_ASSERT_EQUAL_INT(0, s_a.listNavChanges);
    TEST_ASSERT_EQUAL_INT(1, s_b.listNavChanges);
    TEST_ASSERT_EQUAL_INT(1, modal.listNavChanges);
    TEST_ASSERT_TRUE(s_b.dirty);
    stack().removeModal(&modal);
    TEST_ASSERT_EQUAL_PTR(&s_b, stack().topLayer());
}

// A full modal stack drops its oldest modal that is not a confirmation; with
// only confirmations stacked a new modal, also a confirmation, is refused.
static void test_full_modal_stack_never_drops_a_confirmation(void) {
    static FakeView m[6] = {FakeView("M0"), FakeView("M1"), FakeView("M2"),
                            FakeView("M3"), FakeView("M4"), FakeView("M5")};
    for (FakeView& v : m) {
        v.confirmation = false;
        v.exits = 0;
    }
    m[0].confirmation = true;
    m[2].confirmation = true;
    for (int i = 0; i < ViewStack::MAX_MODAL_DEPTH; i++) stack().showModal(&m[i]);
    TEST_ASSERT_TRUE(stack().hasConfirmation());

    stack().showModal(&m[4]);
    TEST_ASSERT_FALSE(stack().isModalShown(&m[1]));
    TEST_ASSERT_EQUAL_INT(1, m[1].exits);
    TEST_ASSERT_TRUE(stack().isModalShown(&m[0]));
    TEST_ASSERT_TRUE(stack().isTopModal(&m[4]));

    m[3].confirmation = true;
    m[4].confirmation = true;
    stack().showModal(&m[5]);
    TEST_ASSERT_FALSE(stack().isModalShown(&m[5]));
    TEST_ASSERT_TRUE(stack().isTopModal(&m[4]));
    m[5].confirmation = true;
    stack().showModal(&m[5]);
    TEST_ASSERT_FALSE(stack().isModalShown(&m[5]));
    for (int i : {0, 2, 3, 4}) {
        TEST_ASSERT_TRUE(stack().isModalShown(&m[i]));
        TEST_ASSERT_EQUAL_INT(0, m[i].exits);
    }

    // A confirmation that is already stacked is lifted, not refused.
    stack().showModal(&m[0]);
    TEST_ASSERT_TRUE(stack().isTopModal(&m[0]));
    while (stack().hasModal()) stack().hideModal();
}

static void test_has_confirmation_sees_views_and_modals(void) {
    TEST_ASSERT_FALSE(stack().hasConfirmation());
    s_a.confirmation = true;
    pushAll({&s_a, &s_b});
    TEST_ASSERT_TRUE(stack().hasConfirmation());
    stack().popToRoot();
    TEST_ASSERT_FALSE(stack().hasConfirmation());
    stack().showModal(&s_a);
    TEST_ASSERT_TRUE(stack().hasConfirmation());
    stack().hideModal();
    TEST_ASSERT_FALSE(stack().hasConfirmation());
}

int s_cancels = 0;

/** \brief Cancel callback of an owner that hands the stack from s_a to s_b. */
void cancelOwner() {
    ++s_cancels;
    TEST_ASSERT_GREATER_THAN_INT(0, g_lockDepth);
    TEST_ASSERT_TRUE(stack().releaseExclusive(stack().exclusiveOwner()));
    stack().popToDepth(1);
}

static void test_cancel_exclusive_lets_owner_clear_the_stack(void) {
    s_cancels = 0;
    TEST_ASSERT_TRUE(stack().acquireExclusive(&s_a, cancelOwner));
    stack().push(&s_a);
    TEST_ASSERT_TRUE(stack().releaseExclusive(&s_a));
    TEST_ASSERT_TRUE(stack().acquireExclusive(&s_b, cancelOwner));
    stack().push(&s_b);

    stack().cancelExclusive();
    stack().popToRoot();
    TEST_ASSERT_EQUAL_INT(1, s_cancels);
    TEST_ASSERT_NULL(stack().exclusiveOwner());
    TEST_ASSERT_EQUAL_UINT8(1, stack().depth());
    TEST_ASSERT_EQUAL_INT(1, s_calls);
}

static void test_cancel_exclusive_without_callback_or_after_release(void) {
    s_cancels = 0;
    TEST_ASSERT_TRUE(stack().acquireExclusive(&s_a, cancelOwner));
    TEST_ASSERT_TRUE(stack().releaseExclusive(&s_a));
    stack().cancelExclusive();
    TEST_ASSERT_TRUE(stack().acquireExclusive(&s_a));
    stack().cancelExclusive();
    TEST_ASSERT_EQUAL_INT(0, s_cancels);
    TEST_ASSERT_EQUAL_PTR(&s_a, stack().exclusiveOwner());
    TEST_ASSERT_TRUE(stack().releaseExclusive(&s_a));
}

static void test_pop_reports_whether_it_popped(void) {
    TEST_ASSERT_FALSE(stack().pop());
    pushAll({&s_a, &s_b});
    TEST_ASSERT_TRUE(stack().acquireExclusive(&s_c));
    TEST_ASSERT_FALSE(stack().pop());
    TEST_ASSERT_TRUE(stack().releaseExclusive(&s_c));
    TEST_ASSERT_TRUE(stack().pop());
    TEST_ASSERT_EQUAL_PTR(&s_a, stack().current());
}

static void test_owner_shows_modal_from_its_key_handler(void) {
    pushAll({&s_a});
    TEST_ASSERT_TRUE(stack().acquireExclusive(&s_a));
    stack().showModal(&s_c);
    TEST_ASSERT_FALSE(stack().hasModal());

    s_a.modalOnKey = &s_c;
    s_a.keyResult = InputResult::CONSUMED;
    stack().dispatchKey('1');
    TEST_ASSERT_EQUAL_PTR(&s_c, stack().getModal());
    TEST_ASSERT_TRUE(stack().releaseExclusive(&s_a));
}

static void test_non_owner_key_handler_shows_no_modal(void) {
    pushAll({&s_a});
    TEST_ASSERT_TRUE(stack().acquireExclusive(&s_b));
    s_a.modalOnKey = &s_c;
    stack().dispatchKey('1');
    TEST_ASSERT_FALSE(stack().hasModal());
    TEST_ASSERT_TRUE(stack().releaseExclusive(&s_b));
}

static void test_long_n_closes_plain_view_it_cannot_swallow(void) {
    pushAll({&s_a, &s_b});
    s_b.keyResult = InputResult::CONSUMED;
    TEST_ASSERT_EQUAL(InputResult::CONSUMED, stack().dispatchLongPress('N'));
    TEST_ASSERT_EQUAL_INT(0, s_b.keys);
    TEST_ASSERT_EQUAL_INT(1, s_b.cancels);
    TEST_ASSERT_EQUAL_PTR(&s_a, stack().current());
}

static void test_long_n_runs_view_cancel_path(void) {
    pushAll({&s_a});
    s_a.cancelResult = InputResult::CONSUMED;
    stack().dispatchLongPress('N');
    TEST_ASSERT_EQUAL_INT(1, s_a.cancels);
    TEST_ASSERT_EQUAL_PTR(&s_a, stack().current());
    TEST_ASSERT_EQUAL_INT(0, s_calls);
}

static void test_long_n_cancels_top_modal_only(void) {
    pushAll({&s_a});
    stack().showModal(&s_b);
    stack().showModal(&s_c);
    stack().dispatchLongPress('N');
    TEST_ASSERT_EQUAL_INT(1, s_c.cancels);
    TEST_ASSERT_EQUAL_PTR(&s_b, stack().getModal());
    TEST_ASSERT_EQUAL_INT(0, s_b.cancels);
    TEST_ASSERT_EQUAL_INT(0, s_a.cancels);
    TEST_ASSERT_EQUAL_PTR(&s_a, stack().current());
}

static void test_long_n_on_prompt_that_hides_itself_leaves_view(void) {
    pushAll({&s_a, &s_b});
    s_c.hideOnCancel = true;
    s_c.cancelResult = InputResult::CONSUMED;
    stack().showModal(&s_c);
    stack().dispatchLongPress('N');
    TEST_ASSERT_EQUAL_INT(1, s_c.cancels);
    TEST_ASSERT_FALSE(stack().hasModal());
    TEST_ASSERT_EQUAL_INT(0, s_b.cancels);
    TEST_ASSERT_EQUAL_PTR(&s_b, stack().current());
}

static void test_long_n_passes_sticky_modal(void) {
    pushAll({&s_a, &s_b});
    s_c.cancelResult = InputResult::IGNORED;
    stack().showModal(&s_c);
    stack().dispatchLongPress('N');
    TEST_ASSERT_EQUAL_INT(1, s_c.cancels);
    TEST_ASSERT_EQUAL_PTR(&s_c, stack().getModal());
    TEST_ASSERT_EQUAL_INT(1, s_b.cancels);
    TEST_ASSERT_EQUAL_PTR(&s_a, stack().current());
}

static void test_long_n_on_root_pops_nothing(void) {
    stack().dispatchLongPress('N');
    TEST_ASSERT_EQUAL_INT(1, s_root.cancels);
    TEST_ASSERT_EQUAL_UINT8(1, stack().depth());
    TEST_ASSERT_EQUAL_INT(0, s_calls);
}

int s_ownerCancels = 0;

/** \brief Cancel callback of a view owner that denies and closes its flow. */
void cancelViewOwner() {
    ++s_ownerCancels;
    TEST_ASSERT_TRUE(stack().releaseExclusive(&s_b));
    stack().popToDepth(2);
}

/** \brief Cancel callback of an owner token that is not a view. */
void cancelTokenOwner() {
    ++s_ownerCancels;
    TEST_ASSERT_TRUE(stack().releaseExclusive(stack().exclusiveOwner()));
}

static void test_long_n_cancels_view_owner_through_its_callback(void) {
    s_ownerCancels = 0;
    pushAll({&s_a});
    TEST_ASSERT_TRUE(stack().acquireExclusive(&s_b, cancelViewOwner));
    stack().push(&s_b);
    stack().dispatchLongPress('N');
    TEST_ASSERT_EQUAL_INT(1, s_ownerCancels);
    TEST_ASSERT_EQUAL_INT(0, s_b.cancels);
    TEST_ASSERT_NULL(stack().exclusiveOwner());
    TEST_ASSERT_EQUAL_PTR(&s_a, stack().current());
}

static void test_long_n_releases_token_owner_and_closes_top_view(void) {
    static int token;
    s_ownerCancels = 0;
    pushAll({&s_a, &s_b});
    TEST_ASSERT_TRUE(stack().acquireExclusive(&token, cancelTokenOwner));
    stack().dispatchLongPress('N');
    TEST_ASSERT_EQUAL_INT(1, s_ownerCancels);
    TEST_ASSERT_EQUAL_INT(1, s_b.cancels);
    TEST_ASSERT_NULL(stack().exclusiveOwner());
    TEST_ASSERT_EQUAL_PTR(&s_a, stack().current());
}

static void test_push_and_replace_do_not_run_callback(void) {
    pushAll({&s_a});
    stack().replace(&s_b);
    stack().push(&s_c);
    TEST_ASSERT_EQUAL_INT(0, s_calls);
}

static void test_prompt_drops_key_buffered_before_it(void) {
    s_keypad.buffered = cdc::hal::Key::KEY_YES;
    s_a.dirty = true;
    TEST_ASSERT_TRUE(stack().pushPrompt(&s_a));
    TEST_ASSERT_EQUAL_PTR(&s_a, stack().current());
    TEST_ASSERT_EQUAL_INT(1, s_a.renders);
    keyPass();
    keyPass();
    TEST_ASSERT_EQUAL_INT(0, s_a.keys);
    TEST_ASSERT_FALSE(s_keypad.hasKey());
}

static void test_modal_prompt_ignores_held_key_until_release(void) {
    pushAll({&s_a});
    s_keypad.held = true;
    s_b.dirty = true;
    TEST_ASSERT_TRUE(stack().showModalPrompt(&s_b));
    TEST_ASSERT_EQUAL_PTR(&s_b, stack().getModal());
    TEST_ASSERT_EQUAL_INT(1, s_b.renders);

    keyPass();
    stack().dispatchKey('Y');
    TEST_ASSERT_EQUAL(InputResult::IGNORED, stack().dispatchLongPress('N'));
    TEST_ASSERT_EQUAL_INT(0, s_b.keys);
    TEST_ASSERT_EQUAL_PTR(&s_b, stack().getModal());

    s_keypad.held = false;
    keyPass();
    s_keypad.buffered = cdc::hal::Key::KEY_YES;
    keyPass();
    TEST_ASSERT_EQUAL_INT(1, s_b.keys);
}

static void test_key_fetched_before_prompt_is_dropped(void) {
    TEST_ASSERT_TRUE(stack().pushPrompt(&s_a));
    stack().dispatchKey('Y');
    TEST_ASSERT_EQUAL_INT(0, s_a.keys);
}

static void test_key_that_starts_ignoring_is_not_published(void) {
    s_a.pluginOwned = true;
    pushAll({&s_a});
    stack().dispatchKey('1');
    TEST_ASSERT_EQUAL_INT(1, cdc::core::g_keysPublished);

    s_a.ignoreOnKey = true;
    s_keypad.held = true;
    stack().dispatchKey('Y');
    TEST_ASSERT_EQUAL_INT(2, s_a.keys);
    TEST_ASSERT_EQUAL_INT(1, cdc::core::g_keysPublished);
    TEST_ASSERT_TRUE(stack().keysIgnored());

    s_a.ignoreOnKey = false;
    keyPass();
    TEST_ASSERT_TRUE(stack().keysIgnored());
    s_keypad.held = false;
    keyPass();
    TEST_ASSERT_FALSE(stack().keysIgnored());
    stack().dispatchKey('Y');
    TEST_ASSERT_EQUAL_INT(2, cdc::core::g_keysPublished);
}

static void test_no_prompt_over_pin_entry(void) {
    s_a.pinEntry = true;
    pushAll({&s_a});
    TEST_ASSERT_FALSE(stack().pushPrompt(&s_b));
    TEST_ASSERT_FALSE(stack().showModalPrompt(&s_c));
    TEST_ASSERT_EQUAL_PTR(&s_a, stack().current());
    TEST_ASSERT_FALSE(stack().hasModal());
    TEST_ASSERT_FALSE(stack().drainIgnoredKeys(s_keypad));
}

static void test_modal_closing_onto_owner_ignores_keys_until_release(void) {
    pushAll({&s_a, &s_b});
    stack().showModal(&s_c);
    TEST_ASSERT_TRUE(stack().acquireExclusive(&s_b));
    s_keypad.held = true;
    stack().hideModal();
    TEST_ASSERT_TRUE(stack().keysIgnored());
    keyPass();
    TEST_ASSERT_TRUE(stack().keysIgnored());
    s_keypad.held = false;
    keyPass();
    TEST_ASSERT_FALSE(stack().keysIgnored());

    TEST_ASSERT_TRUE(stack().releaseExclusive(&s_b));
    stack().showModal(&s_c);
    TEST_ASSERT_TRUE(stack().acquireExclusive(&s_b));
    stack().removeModal(&s_c);
    TEST_ASSERT_TRUE(stack().keysIgnored());
    stack().drainIgnoredKeys(s_keypad);
    TEST_ASSERT_TRUE(stack().releaseExclusive(&s_b));
}

static void test_modal_closing_onto_other_view_keeps_keys(void) {
    pushAll({&s_a});
    stack().showModal(&s_c);
    stack().hideModal();
    TEST_ASSERT_FALSE(stack().keysIgnored());
    stack().showModal(&s_c);
    TEST_ASSERT_TRUE(stack().acquireExclusive(&s_b));
    stack().removeModal(&s_c);
    TEST_ASSERT_FALSE(stack().keysIgnored());
    TEST_ASSERT_TRUE(stack().releaseExclusive(&s_b));
}

/** \brief Cancel callback of an exclusive prompt: closes it like a firmware prompt does. */
void closePromptLikeFirmware() {
    auto& vs = ViewStack::instance();
    vs.pop();
    vs.releaseExclusive(&s_b);
    vs.ignoreKeysUntilRelease();
}

static void test_key_that_closes_a_prompt_is_not_published(void) {
    pushAll({&s_a, &s_b});
    TEST_ASSERT_TRUE(stack().acquireExclusive(&s_b, closePromptLikeFirmware));
    s_b.keyResult = InputResult::CONSUMED;
    s_b.ignoreOnKey = true;
    stack().dispatchKey('Y');
    TEST_ASSERT_EQUAL_INT(0, cdc::core::g_keysPublished);
    stack().drainIgnoredKeys(s_keypad);
    TEST_ASSERT_TRUE(stack().releaseExclusive(&s_b));
}

static void test_long_press_that_closes_a_prompt_is_not_published(void) {
    s_a.pluginOwned = true;
    pushAll({&s_a});
    TEST_ASSERT_EQUAL(InputResult::IGNORED, stack().dispatchLongPress('1'));
    TEST_ASSERT_EQUAL_INT(1, cdc::core::g_longPressesPublished);

    stack().push(&s_b);
    TEST_ASSERT_TRUE(stack().acquireExclusive(&s_b, closePromptLikeFirmware));
    TEST_ASSERT_EQUAL(InputResult::CONSUMED, stack().dispatchLongPress('N'));
    TEST_ASSERT_EQUAL_PTR(&s_a, stack().current());
    TEST_ASSERT_NULL(stack().exclusiveOwner());
    TEST_ASSERT_TRUE(stack().keysIgnored());
    TEST_ASSERT_EQUAL_INT(1, cdc::core::g_longPressesPublished);
    stack().drainIgnoredKeys(s_keypad);
}

// A PIN digit stays with the system also when the PIN entry closes and a
// plugin view is on top again before the event queue drains.
static void test_keys_of_a_system_layer_are_not_published(void) {
    s_a.pluginOwned = true;
    s_b.pinEntry = true;
    pushAll({&s_a, &s_b});
    stack().dispatchKey('1');
    TEST_ASSERT_EQUAL(InputResult::IGNORED, stack().dispatchLongPress('1'));
    s_b.keyResult = InputResult::REQUEST_POP;
    stack().dispatchKey('Y');
    TEST_ASSERT_EQUAL_PTR(&s_a, stack().current());
    TEST_ASSERT_EQUAL_INT(0, cdc::core::g_keysPublished);
    TEST_ASSERT_EQUAL_INT(0, cdc::core::g_longPressesPublished);
}

static void test_revealed_confirmation_takes_keys_only_once_rendered(void) {
    s_a.confirmation = true;
    s_b.confirmation = true;
    pushAll({&s_a});
    stack().showModal(&s_b);
    stack().showModal(&s_c);
    for (FakeView* prompt : {&s_b, &s_a}) {
        stack().hideModal();
        keyPass();
        TEST_ASSERT_TRUE(stack().keysIgnored());
        stack().render();
        TEST_ASSERT_FALSE(prompt->dirty);
        keyPass();
        TEST_ASSERT_FALSE(stack().keysIgnored());
    }
}

static bool s_locked = false;

static void test_plugin_layer_never_covers_a_system_prompt(void) {
    static FakeView plugin("Plugin");
    plugin.pluginOwned = true;
    const auto refused = [] {
        stack().push(&plugin);
        stack().showModal(&plugin);
        return !stack().contains(&plugin);
    };

    pushAll({&s_a});
    s_a.pinEntry = true;
    TEST_ASSERT_TRUE(refused());
    s_a.pinEntry = false;
    s_a.confirmation = true;
    TEST_ASSERT_TRUE(refused());
    s_a.confirmation = false;

    // A view stays below a modal prompt; a modal would cover it.
    s_b.confirmation = true;
    stack().showModal(&s_b);
    stack().showModal(&plugin);
    TEST_ASSERT_FALSE(stack().contains(&plugin));
    stack().push(&plugin);
    TEST_ASSERT_TRUE(stack().isTopModal(&s_b));
    TEST_ASSERT_EQUAL_PTR(&plugin, stack().current());
    stack().remove(&plugin);
    stack().removeModal(&s_b);

    stack().setLockQuery([] { return s_locked; });
    s_locked = true;
    TEST_ASSERT_TRUE(refused());
    stack().replace(&plugin);
    TEST_ASSERT_EQUAL_PTR(&s_a, stack().current());
    s_locked = false;
    stack().push(&plugin);
    TEST_ASSERT_EQUAL_PTR(&plugin, stack().current());
    stack().setLockQuery(nullptr);
}

static void test_refused_prompt_shows_nothing(void) {
    TEST_ASSERT_TRUE(stack().acquireExclusive(&s_c));
    TEST_ASSERT_FALSE(stack().pushPrompt(&s_a));
    TEST_ASSERT_FALSE(stack().showModalPrompt(&s_b));
    TEST_ASSERT_EQUAL_UINT8(1, stack().depth());
    TEST_ASSERT_FALSE(stack().drainIgnoredKeys(s_keypad));
    TEST_ASSERT_TRUE(stack().releaseExclusive(&s_c));
}

static void assertFrameAfter(const FakeView& view) {
    TEST_ASSERT_EQUAL_INT(1, s_display.rects);
    TEST_ASSERT_GREATER_THAN_INT(view.renderSeq, s_display.rectSeq);
    TEST_ASSERT_EQUAL_INT16(0, s_display.rx);
    TEST_ASSERT_EQUAL_INT16(0, s_display.ry);
    TEST_ASSERT_EQUAL_INT16(FakeDisplay::kWidth, s_display.rw);
    TEST_ASSERT_EQUAL_INT16(FakeDisplay::kHeight, s_display.rh);
    TEST_ASSERT_EQUAL_HEX16(0x0000, s_display.rcolor);
}

static void test_plugin_view_gets_frame_over_its_content(void) {
    s_a.pluginOwned = true;
    pushAll({&s_a});
    s_a.dirty = true;
    stack().render(true);
    TEST_ASSERT_EQUAL_INT(1, s_a.renders);
    assertFrameAfter(s_a);
}

static void test_plugin_modal_gets_frame(void) {
    s_b.pluginOwned = true;
    stack().showModal(&s_b);
    s_display.rects = 0;
    s_b.dirty = true;
    stack().render(true);
    assertFrameAfter(s_b);
}

static void test_system_views_get_no_frame(void) {
    pushAll({&s_a});
    s_a.dirty = true;
    stack().render(true);
    TEST_ASSERT_EQUAL_INT(1, s_a.renders);
    TEST_ASSERT_EQUAL_INT(0, s_display.rects);

    stack().showModal(&s_b);
    s_b.dirty = true;
    stack().render(true);
    TEST_ASSERT_EQUAL_INT(1, s_b.renders);
    TEST_ASSERT_EQUAL_INT(0, s_display.rects);
}

/** \brief ViewBase view that counts its lifecycle hooks. */
class HookView : public ViewBase {
public:
    void render(bool) override {}
    InputResult onKey(char) override { return InputResult::IGNORED; }
    const char* getName() const override { return "Hook"; }
    void arm() { setLifecycleHooks(&onHide, &onShow, this); hides = 0; shows = 0; }
    static void onHide(void* self) { ++static_cast<HookView*>(self)->hides; }
    static void onShow(void* self) { ++static_cast<HookView*>(self)->shows; }
    int hides = 0;
    int shows = 0;
};

static void test_hide_hook_runs_when_view_leaves_stack(void) {
    HookView h;
    h.arm();
    stack().push(&h);
    stack().push(&s_a);
    TEST_ASSERT_EQUAL_INT(1, h.hides);
    TEST_ASSERT_TRUE(stack().pop());
    TEST_ASSERT_EQUAL_INT(1, h.shows);
    TEST_ASSERT_TRUE(stack().pop());
    TEST_ASSERT_EQUAL_INT(2, h.hides);

    h.arm();
    stack().push(&h);
    stack().dispatchLongPress('N');
    TEST_ASSERT_EQUAL_INT(1, h.hides);

    h.arm();
    pushAll({&h, &s_a});
    stack().remove(&h);
    TEST_ASSERT_EQUAL_INT(2, h.hides);
    TEST_ASSERT_EQUAL_INT(0, h.shows);
    stack().popToRoot();

    h.arm();
    stack().push(&h);
    h.setLifecycleHooks(nullptr, nullptr, nullptr);
    stack().replace(&s_a);
    TEST_ASSERT_EQUAL_INT(0, h.hides);
    stack().popToRoot();
}

static void test_system_modal_draws_over_plugin_frame(void) {
    s_a.pluginOwned = true;
    pushAll({&s_a});
    stack().showModal(&s_b);
    s_display.rects = 0;
    s_a.dirty = true;
    s_b.dirty = true;
    stack().render(true);
    assertFrameAfter(s_a);
    TEST_ASSERT_GREATER_THAN_INT(s_display.rectSeq, s_b.renderSeq);
}

static int s_inactivityTimeouts = 0;
static void onInactivityTimeout() { ++s_inactivityTimeouts; }

static void test_key_presses_restart_inactivity_prompts_do_not(void) {
    constexpr uint32_t kTimeoutMs = 1000;
    s_inactivityTimeouts = 0;
    stack().setInactivityTimeout(onInactivityTimeout, kTimeoutMs);
    pushAll({&s_a});
    stack().checkInactivity(1);
    stack().dispatchKey('5');
    stack().checkInactivity(900);
    stack().checkInactivity(1800);
    TEST_ASSERT_EQUAL_INT(0, s_inactivityTimeouts);
    stack().dispatchLongPress('5');
    stack().checkInactivity(2000);
    stack().checkInactivity(2900);
    TEST_ASSERT_EQUAL_INT(0, s_inactivityTimeouts);
    TEST_ASSERT_TRUE(stack().pushPrompt(&s_b));
    stack().checkInactivity(2000 + kTimeoutMs);
    TEST_ASSERT_EQUAL_INT(1, s_inactivityTimeouts);
    stack().setInactivityTimeout(nullptr, 0);
}

/** \brief Unlocked screen whose menu action pushes s_a as the main menu. */
UnlockedView s_unlocked;
void openFakeMainMenu() { stack().push(&s_a); }

/** \brief Stack of the unlocked badge: root, unlocked screen. */
void enterUnlocked() {
    s_unlocked.setOnOpenMenu(openFakeMainMenu);
    stack().push(&s_unlocked);
}

static void test_unlocked_y_opens_menu_n_returns_digits_do_nothing(void) {
    enterUnlocked();
    s_a.keyResult = InputResult::REQUEST_POP;  // the main menu's N
    for (int i = 0; i < 2; ++i) {
        stack().dispatchKey('Y');
        TEST_ASSERT_EQUAL_PTR(&s_a, stack().current());
        TEST_ASSERT_EQUAL_UINT8(3, stack().depth());
        stack().dispatchKey('N');
        TEST_ASSERT_EQUAL_PTR(&s_unlocked, stack().current());
    }
    for (char key : {'0', '5', '9', '3'}) {
        stack().dispatchKey(key);
        TEST_ASSERT_EQUAL_PTR(&s_unlocked, stack().current());
        TEST_ASSERT_EQUAL_UINT8(2, stack().depth());
    }
    TEST_ASSERT_EQUAL_INT(0, s_calls);
}

static void test_unlocked_y_acts_on_the_focus_and_entering_focuses_the_menu(void) {
    enterUnlocked();
    s_activated = 0;
    stack().dispatchKey('8');  // ends the padlock animation
    stack().dispatchKey('8');
    stack().dispatchKey('5');
    TEST_ASSERT_EQUAL_INT(0, s_activated);
    stack().dispatchKey('Y');
    TEST_ASSERT_EQUAL_INT(1, s_activated);
    TEST_ASSERT_EQUAL_PTR(&s_unlocked, stack().current());
    stack().dispatchKey('N');
    enterUnlocked();
    stack().dispatchKey('Y');
    TEST_ASSERT_EQUAL_INT(1, s_activated);
    TEST_ASSERT_EQUAL_PTR(&s_a, stack().current());
}

static void test_unlocked_3_edits_the_focused_favorite(void) {
    static std::vector<int> edited;
    edited.clear();
    s_unlocked.setOnEditFavorite([](uint8_t slot) { edited.push_back(slot); });
    enterUnlocked();
    stack().dispatchKey('8');  // ends the padlock animation
    stack().dispatchKey('8');
    for (int i = 0; i < UnlockedNav::TILE_ITEMS; ++i) stack().dispatchKey('4');
    for (int i = 0; i < UnlockedNav::TILE_ITEMS; ++i) {
        stack().dispatchKey('3');
        stack().dispatchKey('6');
    }
    stack().dispatchKey('2');
    stack().dispatchKey('3');
    TEST_ASSERT_TRUE((std::vector<int>{0, 1, 2, 3}) == edited);
    s_unlocked.setOnEditFavorite(nullptr);
    stack().dispatchKey('8');
    for (int i = 0; i < UnlockedNav::TILE_ITEMS; ++i) stack().dispatchKey('4');
}

static void test_unlocked_n_locks(void) {
    enterUnlocked();
    stack().dispatchKey('N');
    TEST_ASSERT_EQUAL_INT(1, s_calls);
    TEST_ASSERT_EQUAL_PTR(&s_root, s_topSeen);
}

static void test_unlocked_long_n_locks(void) {
    enterUnlocked();
    TEST_ASSERT_EQUAL(InputResult::CONSUMED, stack().dispatchLongPress('N'));
    TEST_ASSERT_EQUAL_INT(1, s_calls);
    TEST_ASSERT_EQUAL_UINT8(1, stack().depth());
}

static void test_unlocked_replaces_pin_entry_auto_lock_locks_once(void) {
    s_b.pinEntry = true;
    pushAll({&s_b});
    s_unlocked.setOnOpenMenu(openFakeMainMenu);
    stack().replace(&s_unlocked);
    TEST_ASSERT_EQUAL_UINT8(2, stack().depth());
    TEST_ASSERT_EQUAL_INT(0, s_calls);

    stack().dispatchKey('Y');
    pushAll({&s_c});
    stack().popToRoot();
    TEST_ASSERT_EQUAL_INT(1, s_calls);
}

static void test_unlocked_minutes_round_up(void) {
    constexpr uint32_t kTimeoutMs = 5 * UnlockedView::MS_PER_MINUTE;
    TEST_ASSERT_EQUAL_UINT32(kTimeoutMs, UnlockedView::autoLockRemainingMs(kTimeoutMs, 0));
    TEST_ASSERT_EQUAL_UINT32(kTimeoutMs - 1000, UnlockedView::autoLockRemainingMs(kTimeoutMs, 1000));
    TEST_ASSERT_EQUAL_UINT32(0, UnlockedView::autoLockRemainingMs(kTimeoutMs, kTimeoutMs));
    TEST_ASSERT_EQUAL_UINT32(0, UnlockedView::autoLockRemainingMs(kTimeoutMs, kTimeoutMs + 1));

    TEST_ASSERT_EQUAL_UINT32(5, UnlockedView::minutesShown(kTimeoutMs));
    TEST_ASSERT_EQUAL_UINT32(5, UnlockedView::minutesShown(4 * UnlockedView::MS_PER_MINUTE + 1));
    TEST_ASSERT_EQUAL_UINT32(4, UnlockedView::minutesShown(4 * UnlockedView::MS_PER_MINUTE));
    TEST_ASSERT_EQUAL_UINT32(2, UnlockedView::minutesShown(UnlockedView::MS_PER_MINUTE + 1));
    TEST_ASSERT_EQUAL_UINT32(1, UnlockedView::minutesShown(UnlockedView::MS_PER_MINUTE));
    TEST_ASSERT_EQUAL_UINT32(0, UnlockedView::minutesShown(UnlockedView::MS_PER_MINUTE - 1));
    TEST_ASSERT_EQUAL_UINT32(0, UnlockedView::minutesShown(0));
}

static void test_unlocked_auto_lock_line(void) {
    const UnlockedView::AutoLockLabels en = {"Locks in", "min", "Auto-lock off"};
    const UnlockedView::AutoLockLabels de = {"Sperrt in", "Min.", "Auto-Sperre aus"};
    char line[64];
    UnlockedView::formatAutoLockLine(line, sizeof(line), false, 4, en);
    TEST_ASSERT_EQUAL_STRING("Locks in 4 min", line);
    UnlockedView::formatAutoLockLine(line, sizeof(line), false, 4, de);
    TEST_ASSERT_EQUAL_STRING("Sperrt in 4 Min.", line);
    UnlockedView::formatAutoLockLine(line, sizeof(line), false, 0, de);
    TEST_ASSERT_EQUAL_STRING("Sperrt in < 1 Min.", line);
    UnlockedView::formatAutoLockLine(line, sizeof(line), true, 4, de);
    TEST_ASSERT_EQUAL_STRING("Auto-Sperre aus", line);

    const UnlockedView::AutoLockLabels hostile = {"%s%n", "%d", "%x%n"};
    UnlockedView::formatAutoLockLine(line, sizeof(line), false, 3, hostile);
    TEST_ASSERT_EQUAL_STRING("%s%n 3 %d", line);
    UnlockedView::formatAutoLockLine(line, sizeof(line), true, 3, hostile);
    TEST_ASSERT_EQUAL_STRING("%x%n", line);

    char shortLine[6];
    UnlockedView::formatAutoLockLine(shortLine, sizeof(shortLine), false, 4, en);
    TEST_ASSERT_EQUAL_STRING("Locks", shortLine);
}

static void test_unlocked_redraws_only_when_text_changes(void) {
    UnlockedView view;
    view.setAutoLock(false, 5 * UnlockedView::MS_PER_MINUTE, false);
    TEST_ASSERT_TRUE(view.needsRender());
    view.clearDirty();
    view.setAutoLock(false, 4 * UnlockedView::MS_PER_MINUTE + 1, false);
    TEST_ASSERT_FALSE(view.needsRender());
    view.setAutoLock(false, 4 * UnlockedView::MS_PER_MINUTE, false);
    TEST_ASSERT_TRUE(view.needsRender());
    view.clearDirty();
    view.setAutoLock(false, 4 * UnlockedView::MS_PER_MINUTE, true);
    TEST_ASSERT_TRUE(view.needsRender());
    view.clearDirty();
    view.setAutoLock(true, 4 * UnlockedView::MS_PER_MINUTE, true);
    TEST_ASSERT_TRUE(view.needsRender());
    view.clearDirty();
    view.setAutoLock(true, 1, true);
    TEST_ASSERT_FALSE(view.needsRender());
}

using cdc::hal::RefreshMode;
using Step = FrameSequencer::Step;
constexpr uint32_t FRAME_MS = FrameSequencer::DEFAULT_FRAME_MS;
constexpr uint32_t PADLOCK_MS = PadlockAnimation::FRAME_MS;
constexpr uint8_t PADLOCK_FRAME_COUNT = PadlockAnimation::FRAME_COUNT;

uint8_t frameIndex(PadlockFrame f) { return static_cast<uint8_t>(f); }

/** \brief A set of \p count frames; only the count matters to the sequencer. */
FrameSet frameSet(uint8_t count) {
    static const uint8_t pixel = 0;
    static const uint8_t* const bitmaps[8] = {&pixel, &pixel, &pixel, &pixel,
                                              &pixel, &pixel, &pixel, &pixel};
    FrameSet set;
    set.bitmaps = bitmaps;
    set.count = count;
    set.width = 1;
    set.height = 1;
    return set;
}

/** \brief Plays \p seq to its end at FRAME_MS steps and records the frames shown. */
std::vector<uint8_t> playAll(FrameSequencer& seq, uint32_t frameMs = FRAME_MS) {
    std::vector<uint8_t> shown;
    uint32_t now = 100;
    seq.tick(now, true);
    while (seq.running()) {
        shown.push_back(seq.frame());
        now += frameMs;
        seq.tick(now, true);
    }
    return shown;
}

/** \brief The padlock body names the firmware; every body has its own frames. */
static void test_padlock_body_tells_the_firmware_kind() {
    using cdc::ui::PadlockBody;
    TEST_ASSERT_TRUE(PadlockAnimation::bodyFor(false, false) == PadlockBody::RELEASE);
    TEST_ASSERT_TRUE(PadlockAnimation::bodyFor(false, true) == PadlockBody::SECURE);
    TEST_ASSERT_TRUE(PadlockAnimation::bodyFor(true, false) == PadlockBody::DEBUG);
    TEST_ASSERT_TRUE(PadlockAnimation::bodyFor(true, true) == PadlockBody::DEBUG);
    const FrameSet& release = PadlockAnimation::frames(PadlockBody::RELEASE);
    const FrameSet& debug = PadlockAnimation::frames(PadlockBody::DEBUG);
    const FrameSet& secure = PadlockAnimation::frames(PadlockBody::SECURE);
    TEST_ASSERT_EQUAL_PTR(&release, &PadlockAnimation::frames());
    constexpr size_t BYTES = (PadlockAnimation::WIDTH + 7) / 8 * PadlockAnimation::HEIGHT;
    for (uint8_t i = 0; i < PadlockAnimation::FRAME_COUNT; ++i) {
        TEST_ASSERT_NOT_EQUAL(0, std::memcmp(release.bitmaps[i], debug.bitmaps[i], BYTES));
        TEST_ASSERT_NOT_EQUAL(0, std::memcmp(release.bitmaps[i], secure.bitmaps[i], BYTES));
        TEST_ASSERT_NOT_EQUAL(0, std::memcmp(debug.bitmaps[i], secure.bitmaps[i], BYTES));
    }
}

static void test_padlock_unlock_sequence_waits_for_time_and_panel(void) {
    FrameSequencer anim;
    TEST_ASSERT_FALSE(anim.running());
    TEST_ASSERT_EQUAL(Step::NONE, anim.tick(0, true));

    TEST_ASSERT_TRUE(PadlockAnimation::start(anim, PadlockAnimation::Direction::UNLOCK));
    TEST_ASSERT_TRUE(anim.running());
    TEST_ASSERT_EQUAL_UINT8(frameIndex(PadlockFrame::CLOSED), anim.frame());
    constexpr uint32_t t0 = 0xFFFFFF00u;  // the clock wraps during the sequence
    TEST_ASSERT_EQUAL(Step::NONE, anim.tick(t0, true));  // starts the frame time
    TEST_ASSERT_EQUAL(Step::NONE, anim.tick(t0 + PADLOCK_MS - 1, true));
    TEST_ASSERT_EQUAL(Step::NONE, anim.tick(t0 + PADLOCK_MS, false));
    TEST_ASSERT_EQUAL(Step::FRAME, anim.tick(t0 + PADLOCK_MS + 5, true));
    TEST_ASSERT_EQUAL_UINT8(frameIndex(PadlockFrame::CLOSED) + 1, anim.frame());
    // Each frame is due on the schedule of the whole sequence, not after the
    // late start of the frame before.
    uint32_t t = t0 + PADLOCK_MS;
    for (int frame = frameIndex(PadlockFrame::CLOSED) + 2; frame < frameIndex(PadlockFrame::OPEN); ++frame) {
        TEST_ASSERT_EQUAL(Step::NONE, anim.tick(t + PADLOCK_MS - 1, true));
        t += PADLOCK_MS;
        TEST_ASSERT_EQUAL(Step::FRAME, anim.tick(t, true));
        TEST_ASSERT_EQUAL_UINT8(frame, anim.frame());
    }
    TEST_ASSERT_EQUAL(Step::NONE, anim.tick(t + PADLOCK_MS - 1, true));
    TEST_ASSERT_EQUAL(Step::DONE, anim.tick(t + PADLOCK_MS, true));
    TEST_ASSERT_EQUAL_UINT32(t0 + (PADLOCK_FRAME_COUNT - 1) * PADLOCK_MS, t + PADLOCK_MS);  // the final frame on time
    TEST_ASSERT_FALSE(anim.running());
    TEST_ASSERT_EQUAL(Step::NONE, anim.tick(t + 10 * PADLOCK_MS, true));
}

static void test_padlock_lock_sequence_and_stop(void) {
    FrameSequencer anim;
    PadlockAnimation::start(anim, PadlockAnimation::Direction::LOCK);
    std::vector<uint8_t> expected;
    for (int frame = frameIndex(PadlockFrame::OPEN); frame >= frameIndex(PadlockFrame::CLOSED); --frame) {
        expected.push_back(static_cast<uint8_t>(frame));
    }
    TEST_ASSERT_TRUE(expected == playAll(anim, PADLOCK_MS));
    TEST_ASSERT_FALSE(anim.running());

    PadlockAnimation::start(anim, PadlockAnimation::Direction::LOCK);
    anim.stop();
    TEST_ASSERT_FALSE(anim.running());
    TEST_ASSERT_EQUAL(Step::NONE, anim.tick(100 + 10 * FRAME_MS, true));
    TEST_ASSERT_FALSE(anim.finish(RefreshMode::PARTIAL));
}

static void test_sequence_runs_forward_or_backward_inside_the_set(void) {
    FrameSequencer seq;
    const FrameSet four = frameSet(4);
    TEST_ASSERT_TRUE(seq.start(four, 0, 3));
    TEST_ASSERT_TRUE((std::vector<uint8_t>{0, 1, 2}) == playAll(seq));
    TEST_ASSERT_TRUE(seq.start(four, 3, 4, true));
    TEST_ASSERT_TRUE((std::vector<uint8_t>{3, 2, 1, 0}) == playAll(seq));
    TEST_ASSERT_TRUE(seq.start(four, 2, 1, true));
    TEST_ASSERT_TRUE((std::vector<uint8_t>{2}) == playAll(seq));

    // Runs that do not fit the set, and empty runs, play nothing.
    TEST_ASSERT_FALSE(seq.start(four, 0, 0));
    TEST_ASSERT_FALSE(seq.start(four, 4, 1));
    TEST_ASSERT_FALSE(seq.start(four, 1, 4));
    TEST_ASSERT_FALSE(seq.start(four, 2, 4, true));
    TEST_ASSERT_FALSE(seq.start(frameSet(0), 0, 1));
    TEST_ASSERT_FALSE(seq.running());

    // A failed start ends a running sequence.
    TEST_ASSERT_TRUE(seq.start(four, 0, 2));
    TEST_ASSERT_FALSE(seq.start(four, 0, 5));
    TEST_ASSERT_FALSE(seq.running());
}

static void test_sequence_frame_time_is_per_sequence(void) {
    FrameSequencer seq;
    constexpr uint32_t slow = 3 * FRAME_MS;
    seq.start(frameSet(2), 0, 2, false, slow);
    seq.tick(0, true);
    TEST_ASSERT_EQUAL(Step::NONE, seq.tick(FRAME_MS, true));
    TEST_ASSERT_EQUAL(Step::NONE, seq.tick(slow - 1, true));
    TEST_ASSERT_EQUAL(Step::FRAME, seq.tick(slow, true));
    TEST_ASSERT_TRUE((std::vector<uint8_t>{0, 1}) == ([] {
        FrameSequencer s;
        s.start(frameSet(2), 0, 2, false, 50);
        return playAll(s, 50);
    })());
}

static void test_any_running_counts_every_sequencer(void) {
    TEST_ASSERT_FALSE(FrameSequencer::anyRunning());
    FrameSequencer a;
    {
        FrameSequencer b;
        a.start(frameSet(3), 0, 3);
        b.start(frameSet(3), 0, 1);
        TEST_ASSERT_TRUE(FrameSequencer::anyRunning());
        a.start(frameSet(3), 0, 2);  // a restart is still one running sequence
        a.stop();
        TEST_ASSERT_TRUE(FrameSequencer::anyRunning());  // b runs
    }  // b is destroyed while running
    TEST_ASSERT_FALSE(FrameSequencer::anyRunning());

    a.start(frameSet(3), 0, 1);
    playAll(a);
    TEST_ASSERT_FALSE(FrameSequencer::anyRunning());
    a.start(frameSet(3), 0, 2);
    TEST_ASSERT_TRUE(a.finish(RefreshMode::PARTIAL));
    TEST_ASSERT_FALSE(FrameSequencer::anyRunning());
    a.stop();
    TEST_ASSERT_FALSE(FrameSequencer::anyRunning());
}

static void test_padlock_allowed_only_on_healthy_display_without_modal(void) {
    TEST_ASSERT_TRUE(FrameSequencer::allowed(&s_display, false));
    TEST_ASSERT_FALSE(FrameSequencer::allowed(&s_display, true));
    TEST_ASSERT_FALSE(FrameSequencer::allowed(nullptr, false));
    s_display.state = cdc::core::ServiceState::ERROR;
    TEST_ASSERT_FALSE(FrameSequencer::allowed(&s_display, false));
}

/** \brief Renders the root once so no refresh request is left over. */
void settleRoot() {
    s_root.dirty = true;
    stack().render();
    s_display.flushes = 0;
}

static void test_unlocked_animation_light_frames_then_partial(void) {
    settleRoot();
    enterUnlocked();
    TEST_ASSERT_TRUE(s_unlocked.padlockAnimating());
    stack().render();
    TEST_ASSERT_EQUAL_INT(1, s_display.flushes);
    TEST_ASSERT_EQUAL(RefreshMode::PARTIAL_LIGHT, s_display.lastMode);

    stack().dispatchTick(1000);
    s_display.requested = 7;  // the closed padlock is still on its way to the panel
    s_display.completed = 6;
    uint32_t now = 1000 + 2 * PADLOCK_MS;
    stack().dispatchTick(now);
    TEST_ASSERT_FALSE(stack().needsRender());
    s_display.completed = 7;
    stack().dispatchTick(now);
    stack().render();
    TEST_ASSERT_EQUAL_INT(2, s_display.flushes);
    TEST_ASSERT_EQUAL(RefreshMode::PARTIAL_LIGHT, s_display.lastMode);
    TEST_ASSERT_TRUE(s_unlocked.padlockAnimating());

    // Frame 1 was overdue and skipped; the further lift and swing frames follow.
    for (int flushes = 3; flushes < PADLOCK_FRAME_COUNT - 1; ++flushes) {
        now += PADLOCK_MS;
        stack().dispatchTick(now);
        TEST_ASSERT_TRUE(s_unlocked.padlockAnimating());
        stack().render();
        TEST_ASSERT_EQUAL_INT(flushes, s_display.flushes);
        TEST_ASSERT_EQUAL(RefreshMode::PARTIAL_LIGHT, s_display.lastMode);
    }

    now += PADLOCK_MS;
    stack().dispatchTick(now);
    TEST_ASSERT_FALSE(s_unlocked.padlockAnimating());
    TEST_ASSERT_EQUAL_UINT32(1000 + (PADLOCK_FRAME_COUNT - 1) * PADLOCK_MS, now);  // on time
    stack().render();
    TEST_ASSERT_EQUAL_INT(PADLOCK_FRAME_COUNT - 1, s_display.flushes);
    TEST_ASSERT_EQUAL(RefreshMode::PARTIAL, s_display.lastMode);

    stack().dispatchTick(now + 10 * PADLOCK_MS);
    TEST_ASSERT_FALSE(stack().needsRender());
}

static void test_unlocked_y_during_animation_opens_menu_without_final_frame(void) {
    settleRoot();
    enterUnlocked();
    stack().render();
    stack().dispatchKey('Y');
    TEST_ASSERT_FALSE(s_unlocked.padlockAnimating());
    TEST_ASSERT_EQUAL_PTR(&s_a, stack().current());
    s_a.dirty = true;
    stack().render();
    TEST_ASSERT_EQUAL_INT(2, s_display.flushes);  // the first frame, then the menu
    TEST_ASSERT_EQUAL(RefreshMode::PARTIAL, s_display.lastMode);
}

static void test_unlocked_n_during_animation_locks_without_final_frame(void) {
    settleRoot();
    enterUnlocked();
    stack().render();
    stack().dispatchKey('N');
    TEST_ASSERT_FALSE(s_unlocked.padlockAnimating());
    TEST_ASSERT_EQUAL_INT(1, s_calls);
    TEST_ASSERT_EQUAL_PTR(&s_root, stack().current());

    settleRoot();
    enterUnlocked();
    stack().render();
    stack().dispatchLongPress('N');
    TEST_ASSERT_FALSE(s_unlocked.padlockAnimating());
    TEST_ASSERT_EQUAL_INT(2, s_calls);
}

static void test_unlocked_other_key_shows_final_frame_at_once(void) {
    settleRoot();
    enterUnlocked();
    stack().render();
    stack().dispatchKey('5');
    TEST_ASSERT_FALSE(s_unlocked.padlockAnimating());
    TEST_ASSERT_EQUAL_PTR(&s_unlocked, stack().current());
    stack().render();
    TEST_ASSERT_EQUAL_INT(2, s_display.flushes);
    TEST_ASSERT_EQUAL(RefreshMode::PARTIAL, s_display.lastMode);

    settleRoot();
    stack().pop();
    enterUnlocked();
    stack().render();
    stack().dispatchLongPress('7');
    TEST_ASSERT_FALSE(s_unlocked.padlockAnimating());
    TEST_ASSERT_TRUE(s_unlocked.needsRender());
}

static void test_unlocked_animation_skipped_or_ended_by_modal_and_failed_display(void) {
    s_display.state = cdc::core::ServiceState::ERROR;
    enterUnlocked();
    TEST_ASSERT_FALSE(s_unlocked.padlockAnimating());
    TEST_ASSERT_EQUAL(RefreshMode::PARTIAL, s_unlocked.preferredEnterRefresh());
    stack().pop();

    s_display.state = cdc::core::ServiceState::STARTED;
    stack().showModal(&s_c);
    enterUnlocked();
    TEST_ASSERT_FALSE(s_unlocked.padlockAnimating());
    stack().pop();
    stack().hideModal();

    enterUnlocked();
    TEST_ASSERT_TRUE(s_unlocked.padlockAnimating());
    stack().render();
    stack().showModal(&s_c);
    TEST_ASSERT_FALSE(s_unlocked.padlockAnimating());
    TEST_ASSERT_TRUE(s_unlocked.needsRender());
}

static void test_unlocked_custom_frames_play_backward_then_partial(void) {
    s_customFrames = frameSet(3);
    settleRoot();
    enterUnlocked();
    TEST_ASSERT_TRUE(s_unlocked.padlockAnimating());
    uint32_t now = 1000;
    for (int frame = 0; frame < 3; ++frame) {  // frames 2, 1 and 0
        TEST_ASSERT_TRUE(s_unlocked.padlockAnimating());
        stack().render();
        TEST_ASSERT_EQUAL(RefreshMode::PARTIAL_LIGHT, s_display.lastMode);
        stack().dispatchTick(now);
        now += FRAME_MS;
        stack().dispatchTick(now);
    }
    TEST_ASSERT_FALSE(s_unlocked.padlockAnimating());
    stack().render();
    TEST_ASSERT_EQUAL_INT(4, s_display.flushes);
    TEST_ASSERT_EQUAL(RefreshMode::PARTIAL, s_display.lastMode);

    // Y during the custom frames opens the menu without the final frame.
    settleRoot();
    stack().pop();
    enterUnlocked();
    stack().render();
    stack().dispatchKey('Y');
    TEST_ASSERT_FALSE(s_unlocked.padlockAnimating());
    TEST_ASSERT_EQUAL_PTR(&s_a, stack().current());
    s_customFrames = FrameSet();
}

int main(int, char**) {
    UNITY_BEGIN();
    RUN_TEST(test_pop_to_root_runs_callback_once);
    RUN_TEST(test_pop_above_root_does_not_run_callback);
    RUN_TEST(test_refused_pop_at_root_does_not_run_callback);
    RUN_TEST(test_key_request_pop_runs_callback);
    RUN_TEST(test_long_press_n_runs_callback);
    RUN_TEST(test_pop_to_root_from_deep_stack_runs_callback_once);
    RUN_TEST(test_pop_to_depth_and_anchor_run_callback);
    RUN_TEST(test_remove_runs_callback_only_when_root_is_left_alone);
    RUN_TEST(test_pop_blocked_by_exclusive_owner_does_not_run_callback);
    RUN_TEST(test_pop_to_helpers_stop_at_refused_pop);
    RUN_TEST(test_cancel_exclusive_lets_owner_clear_the_stack);
    RUN_TEST(test_cancel_exclusive_without_callback_or_after_release);
    RUN_TEST(test_pop_reports_whether_it_popped);
    RUN_TEST(test_owner_shows_modal_from_its_key_handler);
    RUN_TEST(test_non_owner_key_handler_shows_no_modal);
    RUN_TEST(test_long_n_closes_plain_view_it_cannot_swallow);
    RUN_TEST(test_long_n_runs_view_cancel_path);
    RUN_TEST(test_long_n_cancels_top_modal_only);
    RUN_TEST(test_long_n_on_prompt_that_hides_itself_leaves_view);
    RUN_TEST(test_long_n_passes_sticky_modal);
    RUN_TEST(test_long_n_on_root_pops_nothing);
    RUN_TEST(test_long_n_cancels_view_owner_through_its_callback);
    RUN_TEST(test_long_n_releases_token_owner_and_closes_top_view);
    RUN_TEST(test_push_and_replace_do_not_run_callback);
    RUN_TEST(test_prompt_drops_key_buffered_before_it);
    RUN_TEST(test_modal_prompt_ignores_held_key_until_release);
    RUN_TEST(test_key_fetched_before_prompt_is_dropped);
    RUN_TEST(test_key_that_starts_ignoring_is_not_published);
    RUN_TEST(test_no_prompt_over_pin_entry);
    RUN_TEST(test_modal_closing_onto_owner_ignores_keys_until_release);
    RUN_TEST(test_modal_closing_onto_other_view_keeps_keys);
    RUN_TEST(test_key_that_closes_a_prompt_is_not_published);
    RUN_TEST(test_long_press_that_closes_a_prompt_is_not_published);
    RUN_TEST(test_keys_of_a_system_layer_are_not_published);
    RUN_TEST(test_revealed_confirmation_takes_keys_only_once_rendered);
    RUN_TEST(test_plugin_layer_never_covers_a_system_prompt);
    RUN_TEST(test_refused_prompt_shows_nothing);
    RUN_TEST(test_plugin_view_gets_frame_over_its_content);
    RUN_TEST(test_plugin_modal_gets_frame);
    RUN_TEST(test_system_views_get_no_frame);
    RUN_TEST(test_system_modal_draws_over_plugin_frame);
    RUN_TEST(test_hide_hook_runs_when_view_leaves_stack);
    RUN_TEST(test_key_presses_restart_inactivity_prompts_do_not);
    RUN_TEST(test_unlocked_y_opens_menu_n_returns_digits_do_nothing);
    RUN_TEST(test_unlocked_y_acts_on_the_focus_and_entering_focuses_the_menu);
    RUN_TEST(test_unlocked_3_edits_the_focused_favorite);
    RUN_TEST(test_unlocked_n_locks);
    RUN_TEST(test_unlocked_long_n_locks);
    RUN_TEST(test_unlocked_replaces_pin_entry_auto_lock_locks_once);
    RUN_TEST(test_unlocked_minutes_round_up);
    RUN_TEST(test_unlocked_auto_lock_line);
    RUN_TEST(test_unlocked_redraws_only_when_text_changes);
    RUN_TEST(test_padlock_body_tells_the_firmware_kind);
    RUN_TEST(test_padlock_unlock_sequence_waits_for_time_and_panel);
    RUN_TEST(test_padlock_lock_sequence_and_stop);
    RUN_TEST(test_sequence_runs_forward_or_backward_inside_the_set);
    RUN_TEST(test_sequence_frame_time_is_per_sequence);
    RUN_TEST(test_any_running_counts_every_sequencer);
    RUN_TEST(test_padlock_allowed_only_on_healthy_display_without_modal);
    RUN_TEST(test_unlocked_animation_light_frames_then_partial);
    RUN_TEST(test_unlocked_y_during_animation_opens_menu_without_final_frame);
    RUN_TEST(test_unlocked_n_during_animation_locks_without_final_frame);
    RUN_TEST(test_unlocked_other_key_shows_final_frame_at_once);
    RUN_TEST(test_unlocked_animation_skipped_or_ended_by_modal_and_failed_display);
    RUN_TEST(test_unlocked_custom_frames_play_backward_then_partial);
    RUN_TEST(test_pop_plugin_views_stops_at_system_view);
    RUN_TEST(test_plugin_pop_looks_through_system_notices);
    RUN_TEST(test_top_layer_and_list_nav_change);
    RUN_TEST(test_full_modal_stack_never_drops_a_confirmation);
    RUN_TEST(test_has_confirmation_sees_views_and_modals);
    return UNITY_END();
}
