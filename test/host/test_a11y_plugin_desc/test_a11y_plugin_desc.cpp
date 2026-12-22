// Host unit tests for the plugin description API (host_ui_desc_*,
// host_ui_announce) behind PluginDescription, on the real ViewStack:
//   - begin() reads only the plugin's own top layer: a system view or modal
//     on top is refused and leaves nothing to read; a system notice is
//     looked through
//   - get() reads the prefilled default description: drawn lines, title,
//     also of a layer begin() had to draw first
//   - commit() binds the amendments to the layer: a spelled line follows the
//     screen in FULL and FOCUS, title and alt text go out for a layer without
//     them, a dropped line is left out
//   - the binding ends when the layer leaves the stack; a commit for a layer
//     that left binds nothing
//   - a layer shown while announcements are held is announced with the
//     description committed before the release; a hold defers only a
//     plugin-owned top layer and ends after ANNOUNCE_HOLD_MAX_MS
//   - text drawn outside render() is captured and its first drawing is
//     announced without input
//   - announce() reaches the speech output at most once per interval
//   - every announcement of a plugin-owned layer and of announce() starts
//     with "Plugin <name>:", the name of its plugin (nameLayer()), and no
//     amendment removes it
//   - announce() and amend() refuse texts over the host_api.h caps
// Run with: pio test -e native

#include <unity.h>

#include <string>

int g_lockDepth = 0;

#include "../../../components/cdc_core/src/Cp437.cpp"
#include "../../../components/cdc_ui/src/ViewStack.cpp"
#include "../fakes/A11ySupport.h"
#include "../../../components/plugin_manager/src/PluginDescription.cpp"

void log_write(log_level_t, const char*, const char*, ...) {}

namespace cdc::core {
EventBus& EventBus::instance() {
    static EventBus bus;
    return bus;
}
bool EventBus::publish(EventType, uint32_t) { return true; }
}  // namespace cdc::core

namespace cdc::hal {
IDisplay* getDisplayInstance() { return nullptr; }
}  // namespace cdc::hal

using namespace cdc::ui;
using cdc::plugin_manager::PluginDescription;

namespace {

int s_display;  // stands in for the display's drawing instance
constexpr int16_t kGlyph = 6;
constexpr int16_t kAscent = 7;
constexpr int16_t kLinePitch = 16;
constexpr uint8_t kMaxLines = 4;
constexpr uint32_t kIntervalMs = HOST_UI_ANNOUNCE_INTERVAL_MS;
char s_out[A11yAnnouncer::TEXT_CAP];

/** \brief Draws \p text as one line of glyphs at \p row through the capture hooks. */
void drawLine(uint8_t row, const char* text) {
    const int16_t y = static_cast<int16_t>(row * kLinePitch);
    int16_t x = 0;
    for (const char* p = text; *p; ++p, x += kGlyph) {
        TextCapture::onText(&s_display, x, y, y + kAscent, kGlyph, static_cast<uint8_t>(*p), true);
    }
}

/** \brief View that draws its lines through the capture hooks. */
class DrawnView : public IView {
public:
    explicit DrawnView(const char* name) : name_(name) {}
    void onEnter(void*) override { dirty = true; }
    void onExit() override {}
    void onResume() override { dirty = true; }
    void render(bool) override {
        TextCapture::onFill(&s_display, 0, 0, 296, 128);
        for (uint8_t i = 0; i < kMaxLines && lines[i]; ++i) drawLine(i, lines[i]);
    }
    bool needsRender() const override { return dirty; }
    void markDirty() override { dirty = true; }
    void clearDirty() override { dirty = false; }
    InputResult onKey(char) override { return InputResult::IGNORED; }
    bool isConfirmation() const override { return confirmation; }
    bool isNotice() const override { return notice; }
    bool isPluginOwned() const override { return pluginOwned; }
    const char* getName() const override { return name_; }

    const char* lines[kMaxLines] = {};
    bool dirty = true;
    bool confirmation = false;
    bool notice = false;
    bool pluginOwned = false;

private:
    const char* name_;
};

DrawnView s_root("Root");
DrawnView s_codeView("PluginCode");
DrawnView s_otherView("PluginOther");
DrawnView s_systemConfirm("SystemConfirm");
DrawnView s_systemToast("SystemToast");

/** \brief The calling plugin owns its two views and nothing else. */
bool ownsPluginViews(const IView* layer) {
    return layer == &s_codeView || layer == &s_otherView;
}

std::string announced() {
    const size_t n = A11yAnnouncer::instance().take(s_out, sizeof(s_out));
    return std::string(s_out, n);
}

std::string shown() {
    const size_t n = A11yAnnouncer::instance().show(s_out, sizeof(s_out));
    return std::string(s_out, n);
}

std::string part(uint8_t which, uint16_t index = 0) {
    char out[256];
    const int n = PluginDescription::instance().get(&ownsPluginViews, which, index, out, sizeof(out));
    return n < 0 ? std::string("<") + std::to_string(n) + ">" : std::string(out, static_cast<size_t>(n));
}

void pushAndRender(DrawnView& view) {
    ViewStack::instance().push(&view);
    ViewStack::instance().render();
}

/** \brief Spells body line 1 as a code named "Code" in groups of three. */
void spellCodeLine() {
    TEST_ASSERT_EQUAL(2, PluginDescription::instance().begin(&ownsPluginViews));
    PluginDescription& desc = PluginDescription::instance();
    TEST_ASSERT_EQUAL(HOST_OK,
                      desc.amend(&ownsPluginViews, UI_DESC_LINE, 1, UI_DESC_SPELL, "", "Code", SPELL_GROUP_CODE));
    TEST_ASSERT_EQUAL(HOST_OK, PluginDescription::instance().commit(&ownsPluginViews));
}

}  // namespace

void setUp() {
    TextCapture::instance().setTarget(&s_display);
    ViewStack& stack = ViewStack::instance();
    while (stack.hasModal()) stack.hideModal();
    if (stack.depth() == 0) stack.push(&s_root);
    stack.popToRoot();
    PluginDescription::instance().reset();
    PluginDescription::instance().nameLayer(nullptr, "Demo");
    A11yAnnouncer::instance().setPluginNameOf(&PluginDescription::nameOf);
    s_root.lines[0] = "Locked";
    s_codeView.lines[0] = "Account";
    s_codeView.lines[1] = "123 456";
    s_codeView.pluginOwned = true;
    s_otherView.pluginOwned = true;
    s_systemConfirm.lines[0] = "Allow key use?";
    s_systemConfirm.confirmation = true;
    s_systemToast.lines[0] = "Saved";
    s_systemToast.notice = true;
    stack.render();
    A11yAnnouncer::instance().setEnabled(false);
    A11yAnnouncer::instance().setEnabled(true);
    (void)announced();
}

void tearDown() {}

void test_begin_refuses_a_system_layer_on_top() {
    pushAndRender(s_codeView);
    ViewStack::instance().showModal(&s_systemConfirm);
    ViewStack::instance().render();
    TEST_ASSERT_EQUAL(HOST_ERR_NOT_FOUND, PluginDescription::instance().begin(&ownsPluginViews));
    TEST_ASSERT_EQUAL_STRING("<-4>", part(UI_DESC_TEXT).c_str());
    TEST_ASSERT_EQUAL(HOST_ERR_NOT_FOUND,
                      PluginDescription::instance().amend(&ownsPluginViews, UI_DESC_LINE, 0, UI_DESC_DROP, "", "", 0));
    TEST_ASSERT_EQUAL(HOST_ERR_NOT_FOUND, PluginDescription::instance().commit(&ownsPluginViews));
}

void test_begin_refuses_a_view_the_plugin_does_not_own() {
    s_otherView.pluginOwned = false;
    pushAndRender(s_systemConfirm);
    TEST_ASSERT_EQUAL(HOST_ERR_NOT_FOUND, PluginDescription::instance().begin(&ownsPluginViews));
    TEST_ASSERT_EQUAL_STRING("<-4>", part(UI_DESC_LINE, 0).c_str());
}

void test_begin_looks_through_a_system_notice() {
    pushAndRender(s_codeView);
    ViewStack::instance().showModal(&s_systemToast);
    ViewStack::instance().render();
    TEST_ASSERT_EQUAL(2, PluginDescription::instance().begin(&ownsPluginViews));
    TEST_ASSERT_EQUAL_STRING("Account\n123 456\n", part(UI_DESC_TEXT).c_str());
}

void test_get_reads_the_prefilled_default() {
    pushAndRender(s_codeView);
    TEST_ASSERT_EQUAL(2, PluginDescription::instance().begin(&ownsPluginViews));
    TEST_ASSERT_EQUAL_STRING("Account", part(UI_DESC_LINE, 0).c_str());
    TEST_ASSERT_EQUAL_STRING("123 456", part(UI_DESC_LINE, 1).c_str());
    TEST_ASSERT_EQUAL_STRING("<-4>", part(UI_DESC_LINE, 2).c_str());
    TEST_ASSERT_EQUAL_STRING("<-4>", part(UI_DESC_TITLE).c_str());
}

void test_begin_draws_a_layer_not_drawn_yet() {
    ViewStack::instance().push(&s_codeView);
    TEST_ASSERT_EQUAL(2, PluginDescription::instance().begin(&ownsPluginViews));
    TEST_ASSERT_EQUAL_STRING("123 456", part(UI_DESC_LINE, 1).c_str());
}

void test_spelled_line_follows_the_screen() {
    pushAndRender(s_codeView);
    (void)announced();
    spellCodeLine();
    TEST_ASSERT_EQUAL_STRING("Plugin Demo: Account\nCode\n1, 2, 3\nspace, 4, 5\n6\n", shown().c_str());

    s_codeView.lines[1] = "654321";
    ViewStack::instance().dispatchKey('5');
    s_codeView.markDirty();
    ViewStack::instance().render();
    TEST_ASSERT_EQUAL_STRING("Plugin Demo: Code\n6, 5, 4\n3, 2, 1\n", announced().c_str());
}

void test_title_alt_and_dropped_line() {
    pushAndRender(s_codeView);
    TEST_ASSERT_EQUAL(2, PluginDescription::instance().begin(&ownsPluginViews));
    PluginDescription& desc = PluginDescription::instance();
    TEST_ASSERT_EQUAL(HOST_OK, desc.amend(&ownsPluginViews, UI_DESC_TITLE, 0, UI_DESC_REPLACE, "Key", "", 0));
    TEST_ASSERT_EQUAL(HOST_OK, desc.amend(&ownsPluginViews, UI_DESC_LINE, 0, UI_DESC_DROP, "", "", 0));
    TEST_ASSERT_EQUAL(HOST_OK,
                      desc.amend(&ownsPluginViews, UI_DESC_ALT, 0, UI_DESC_REPLACE, "QR code of the key", "", 0));
    TEST_ASSERT_EQUAL(HOST_ERR_INVALID_ARG, desc.amend(&ownsPluginViews, UI_DESC_ALT, 0, UI_DESC_SPELL, "x", "", 0));
    TEST_ASSERT_EQUAL(HOST_ERR_INVALID_ARG, desc.amend(&ownsPluginViews, UI_DESC_TEXT, 0, UI_DESC_REPLACE, "", "", 0));
    TEST_ASSERT_EQUAL(HOST_OK, desc.commit(&ownsPluginViews));
    TEST_ASSERT_EQUAL_STRING("Plugin Demo: Key\n123 456\nQR code of the key\n", shown().c_str());
}

void test_binding_ends_when_the_layer_leaves() {
    pushAndRender(s_codeView);
    spellCodeLine();
    ViewStack::instance().pop();
    pushAndRender(s_codeView);
    TEST_ASSERT_EQUAL_STRING("Plugin Demo: Account\n123 456\n", shown().c_str());

    TEST_ASSERT_EQUAL(2, PluginDescription::instance().begin(&ownsPluginViews));
    TEST_ASSERT_EQUAL(HOST_OK,
                      PluginDescription::instance().amend(&ownsPluginViews, UI_DESC_LINE, 1, UI_DESC_DROP, "", "", 0));
    ViewStack::instance().pop();
    TEST_ASSERT_EQUAL(HOST_ERR_NOT_FOUND, PluginDescription::instance().commit(&ownsPluginViews));
    TEST_ASSERT_NULL(AmendedDescriptions::find(&s_codeView));
}

void test_held_layer_is_announced_with_its_committed_description() {
    ViewStack::instance().holdAnnouncements();
    pushAndRender(s_codeView);
    TEST_ASSERT_EQUAL_STRING("", announced().c_str());
    spellCodeLine();
    ViewStack::instance().releaseAnnouncements();
    TEST_ASSERT_EQUAL_STRING("Plugin Demo: Account\nCode\n1, 2, 3\nspace, 4, 5\n6\n", announced().c_str());
}

void test_hold_defers_only_a_plugin_layer_and_ends_in_time() {
    constexpr uint32_t kStartMs = 1000;
    ViewStack& stack = ViewStack::instance();
    stack.dispatchTick(kStartMs);
    stack.holdAnnouncements();
    stack.showModal(&s_systemConfirm);
    stack.render();
    TEST_ASSERT_EQUAL_STRING("Question: Allow key use?\n", announced().c_str());
    stack.hideModal();
    stack.render();
    (void)announced();

    pushAndRender(s_codeView);
    stack.dispatchTick(kStartMs + ViewStack::ANNOUNCE_HOLD_MAX_MS - 1);
    TEST_ASSERT_EQUAL_STRING("", announced().c_str());
    stack.dispatchTick(kStartMs + ViewStack::ANNOUNCE_HOLD_MAX_MS);
    TEST_ASSERT_EQUAL_STRING("Plugin Demo: Account\n123 456\n", announced().c_str());
    stack.releaseAnnouncements();
    TEST_ASSERT_EQUAL_STRING("", announced().c_str());
}

void test_text_drawn_outside_render_is_announced() {
    s_otherView.lines[0] = "Score 0";
    pushAndRender(s_otherView);
    TEST_ASSERT_EQUAL_STRING("Plugin Demo: Score 0\n", announced().c_str());

    TextCapture& capture = TextCapture::instance();
    capture.begin(&s_otherView);
    drawLine(1, "Level 1");
    capture.end();
    capture.begin(&s_otherView, true);
    drawLine(2, "Lives 3");
    capture.end();
    ViewStack::instance().announceDrawn();
    TEST_ASSERT_EQUAL_STRING("Plugin Demo: Level 1\nLives 3\n", announced().c_str());

    capture.begin(&s_otherView);
    drawLine(1, "Level 2");
    capture.end();
    ViewStack::instance().announceDrawn();
    TEST_ASSERT_EQUAL_STRING("", announced().c_str());
    TEST_ASSERT_EQUAL_STRING("Plugin Demo: Score 0\nLevel 2\nLives 3\n", shown().c_str());
}

void test_announce_is_rate_limited() {
    pushAndRender(s_codeView);
    (void)announced();
    PluginDescription& desc = PluginDescription::instance();
    TEST_ASSERT_EQUAL(HOST_OK, desc.announce(&ownsPluginViews, "Game over", 10000));
    TEST_ASSERT_EQUAL(HOST_ERR_BUSY, desc.announce(&ownsPluginViews, "Again", 10000 + kIntervalMs - 1));
    TEST_ASSERT_EQUAL(HOST_OK, desc.announce(&ownsPluginViews, "Score 5", 10000 + kIntervalMs));
    TEST_ASSERT_EQUAL_STRING("Plugin Demo: Game over\nPlugin Demo: Score 5\n", announced().c_str());

    ViewStack::instance().showModal(&s_systemConfirm);
    ViewStack::instance().render();
    (void)announced();
    TEST_ASSERT_EQUAL(HOST_ERR_NOT_FOUND, desc.announce(&ownsPluginViews, "Press Y", 20000));
}

void test_texts_over_the_caps_are_refused() {
    pushAndRender(s_codeView);
    PluginDescription& desc = PluginDescription::instance();
    const std::string announcement(HOST_UI_ANNOUNCE_MAX + 1, 'a');
    TEST_ASSERT_EQUAL(HOST_ERR_INVALID_ARG, desc.announce(&ownsPluginViews, announcement.c_str(), 30000));
    TEST_ASSERT_EQUAL(HOST_ERR_INVALID_ARG, desc.announce(&ownsPluginViews, "", 30000));
    TEST_ASSERT_EQUAL(2, desc.begin(&ownsPluginViews));
    const std::string text(HOST_UI_DESC_AMEND_BYTES, 'a');
    TEST_ASSERT_EQUAL(HOST_ERR_INVALID_ARG,
                      desc.amend(&ownsPluginViews, UI_DESC_TITLE, 0, UI_DESC_REPLACE, text.c_str(), "", 0));
    TEST_ASSERT_EQUAL(HOST_ERR_INVALID_ARG,
                      desc.amend(&ownsPluginViews, UI_DESC_LINE, 1, UI_DESC_SPELL, "", text.c_str(), 0));
    TEST_ASSERT_EQUAL(HOST_OK, desc.amend(&ownsPluginViews, UI_DESC_TITLE, 0, UI_DESC_REPLACE,
                                          text.substr(1).c_str(), "", 0));
}

void test_a_layer_named_on_its_own_keeps_its_plugin_name() {
    PluginDescription::instance().nameLayer(&s_otherView, "Pinger");
    s_otherView.lines[0] = "Ping";
    pushAndRender(s_otherView);
    TEST_ASSERT_EQUAL_STRING("Plugin Pinger: Ping\n", announced().c_str());
    pushAndRender(s_codeView);
    TEST_ASSERT_EQUAL_STRING("Plugin Demo: Account\n123 456\n", announced().c_str());
    PluginDescription::instance().nameLayer(&s_otherView, "Demo");
}

int main(int, char**) {
    UNITY_BEGIN();
    RUN_TEST(test_begin_refuses_a_system_layer_on_top);
    RUN_TEST(test_begin_refuses_a_view_the_plugin_does_not_own);
    RUN_TEST(test_begin_looks_through_a_system_notice);
    RUN_TEST(test_get_reads_the_prefilled_default);
    RUN_TEST(test_begin_draws_a_layer_not_drawn_yet);
    RUN_TEST(test_spelled_line_follows_the_screen);
    RUN_TEST(test_title_alt_and_dropped_line);
    RUN_TEST(test_binding_ends_when_the_layer_leaves);
    RUN_TEST(test_held_layer_is_announced_with_its_committed_description);
    RUN_TEST(test_hold_defers_only_a_plugin_layer_and_ends_in_time);
    RUN_TEST(test_text_drawn_outside_render_is_announced);
    RUN_TEST(test_announce_is_rate_limited);
    RUN_TEST(test_texts_over_the_caps_are_refused);
    RUN_TEST(test_a_layer_named_on_its_own_keeps_its_plugin_name);
    return UNITY_END();
}
