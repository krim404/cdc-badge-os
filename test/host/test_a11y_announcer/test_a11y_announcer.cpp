// Host unit tests for the speech output announcer on the real ViewStack:
//   - a layer that enters (view pushed, modal shown, the same modal shown
//     again) is announced in FULL after its render
//   - on the same layer only the changed FOCUS text is announced, and only
//     after a key: the changed drawn lines, or the focused entry of a view
//     with its own description; a change without input stays silent unless
//     the view asked for it; a key that changes the icon of the focused entry
//     announces the entry with what its icon now says; an alt text that a
//     commit changes is announced after a key, an unchanged one is not
//   - a render that changes no text announces nothing
//   - a layer that becomes the top again is announced in short: title, role
//     with count, focused entry
//   - a notice starts with "Notice:", a confirmation with "Question:"
//   - a view pushed under a notice leaves the notice unannounced, even with
//     a plugin flush, and is announced in FULL once the notice leaves
//   - repeat() announces the top layer in FULL again and counts the repeats;
//     with the status line it adds time and date (or that the clock is not
//     set), battery and charging (or that there is none); show() writes it
//     with the announcements off; nothing is announced while they are off
//   - repeatFocus() announces the unchanged FOCUS text once more
// Compiles components/cdc_ui/src/ViewStack.cpp with the speech output parts
// (fakes/A11ySupport.h) against the host shims; logging, the event
// bus and the display are stubbed here. Run with: pio test -e native

#include <unity.h>

#include <string>

int g_lockDepth = 0;

#include "../../../components/cdc_core/src/Cp437.cpp"
#include "../../../components/cdc_ui/src/ViewStack.cpp"
#include "../fakes/A11ySupport.h"
#include "../../../components/cdc_views/src/IconAlt.cpp"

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

namespace {

int s_display;  // stands in for the display's drawing instance
constexpr int16_t kGlyph = 6;
constexpr int16_t kAscent = 7;
constexpr int16_t kLinePitch = 16;
constexpr uint8_t kMaxLines = 4;
char s_out[A11yAnnouncer::TEXT_CAP];

/** \brief View that draws its lines through the capture hooks. */
class DrawnView : public IView {
public:
    explicit DrawnView(const char* name) : name_(name) {}
    void onEnter(void*) override { dirty = true; }
    void onExit() override {}
    void onResume() override { dirty = true; }
    void render(bool) override {
        TextCapture::onFill(&s_display, 0, 0, 296, 128);
        for (uint8_t i = 0; i < kMaxLines && lines[i]; ++i) {
            const int16_t y = static_cast<int16_t>(i * kLinePitch);
            int16_t x = 0;
            for (const char* p = lines[i]; *p; ++p, x += kGlyph) {
                TextCapture::onText(&s_display, x, y, y + kAscent, kGlyph, static_cast<uint8_t>(*p), true);
            }
        }
    }
    bool needsRender() const override { return dirty; }
    void markDirty() override { dirty = true; }
    void clearDirty() override { dirty = false; }
    InputResult onKey(char) override { return InputResult::IGNORED; }
    bool isConfirmation() const override { return confirmation; }
    bool isNotice() const override { return notice; }
    const char* getName() const override { return name_; }

    const char* lines[kMaxLines] = {};
    bool dirty = true;
    bool confirmation = false;
    bool notice = false;

private:
    const char* name_;
};

/** \brief List with its own description: focus and entries with what their icons say. */
class ListLikeView : public DrawnView {
public:
    static constexpr uint16_t kCount = 3;
    ListLikeView() : DrawnView("ListLikeView") {}
    void describe(IDescribeSink& sink, DescribeDetail detail) const override {
        if (detail == DescribeDetail::FULL) {
            sink.title("Settings");
            sink.role(DescribeRole::LIST);
        }
        sink.focus(selection, kCount);
        for (uint16_t i = 0; i < kCount; ++i) {
            ItemState st;
            st.alt = itemAlt(items[i]);
            if (detail == DescribeDetail::FULL || i == selection) sink.item(i, items[i].label, st);
        }
    }
    uint16_t selection = 0;
    ListItem items[kCount] = {{"WLAN"}, {"Bluetooth"}, {"Display"}};
};

DrawnView s_root("Root");
DrawnView s_volume("Volume");
DrawnView s_toast("Toast");
DrawnView s_confirm("Confirm");
ListLikeView s_list;

std::string announced() {
    const size_t n = A11yAnnouncer::instance().take(s_out, sizeof(s_out));
    return std::string(s_out, n);
}

void renderAgain(DrawnView& view) {
    view.markDirty();
    ViewStack::instance().render();
}

/** \brief A key that the top view ignores, then the render it causes. */
void pressKey(DrawnView& view) {
    ViewStack::instance().dispatchKey('5');
    renderAgain(view);
}

}  // namespace

void setUp() {
    TextCapture::instance().setTarget(&s_display);
    ViewStack& stack = ViewStack::instance();
    while (stack.hasModal()) stack.hideModal();
    if (stack.depth() == 0) stack.push(&s_root);
    stack.popToRoot();
    s_root.lines[0] = "Locked";
    s_volume.lines[0] = "Volume";
    s_volume.lines[1] = "Level 3";
    s_list.selection = 0;
    s_list.items[1] = {"Bluetooth"};
    s_toast.lines[0] = "Saved";
    s_toast.notice = true;
    s_confirm.lines[0] = "Delete entry?";
    s_confirm.lines[1] = "[Y] Yes [N] No";
    s_confirm.confirmation = true;
    stack.render();
    A11yAnnouncer::instance().setEnabled(false);
    A11yAnnouncer::instance().setEnabled(true);
    (void)announced();
}

void tearDown() {}

void test_new_layer_is_announced_in_full() {
    ViewStack::instance().push(&s_volume);
    ViewStack::instance().render();
    TEST_ASSERT_EQUAL_STRING("Volume\nLevel 3\n", announced().c_str());
}

void test_changed_line_is_announced_alone_after_a_key() {
    ViewStack::instance().push(&s_volume);
    ViewStack::instance().render();
    (void)announced();
    s_volume.lines[1] = "Level 4";
    pressKey(s_volume);
    TEST_ASSERT_EQUAL_STRING("Level 4\n", announced().c_str());
}

void test_change_without_input_stays_silent_unless_requested() {
    ViewStack::instance().push(&s_volume);
    ViewStack::instance().render();
    (void)announced();
    s_volume.lines[1] = "29 s";
    renderAgain(s_volume);
    TEST_ASSERT_EQUAL_STRING("", announced().c_str());
    s_volume.lines[1] = "New code";
    A11yAnnouncer::instance().requestFocusAnnouncement();
    renderAgain(s_volume);
    TEST_ASSERT_EQUAL_STRING("New code\n", announced().c_str());
}

void test_render_without_change_announces_nothing() {
    ViewStack::instance().push(&s_volume);
    ViewStack::instance().render();
    (void)announced();
    pressKey(s_volume);
    TEST_ASSERT_EQUAL_STRING("", announced().c_str());
}

void test_own_description_announces_the_focused_entry() {
    ViewStack::instance().push(&s_list);
    ViewStack::instance().render();
    TEST_ASSERT_EQUAL_STRING("Settings\nList, 3 entries\n1 WLAN, selected\n2 Bluetooth\n3 Display\n",
                             announced().c_str());
    s_list.selection = 1;
    pressKey(s_list);
    TEST_ASSERT_EQUAL_STRING("Bluetooth, 2 of 3\n", announced().c_str());
}

void test_icon_state_change_of_the_focused_entry_is_announced() {
    s_list.items[1].icon = GLYPH_ACTIVE;
    s_list.selection = 1;
    ViewStack::instance().push(&s_list);
    ViewStack::instance().render();
    TEST_ASSERT_EQUAL_STRING("Settings\nList, 3 entries\n1 WLAN\n2 Bluetooth, active, selected\n3 Display\n",
                             announced().c_str());
    s_list.items[1].icon = 0;  // the key toggles the entry off
    pressKey(s_list);
    TEST_ASSERT_EQUAL_STRING("Bluetooth, 2 of 3\n", announced().c_str());
    s_list.items[1].alt = "unread";
    pressKey(s_list);
    TEST_ASSERT_EQUAL_STRING("Bluetooth, unread, 2 of 3\n", announced().c_str());
    s_list.items[1].iconDisabled = true;  // a tick changes nothing the user did
    renderAgain(s_list);
    TEST_ASSERT_EQUAL_STRING("", announced().c_str());
}

void test_alt_text_a_commit_changes_is_announced_after_a_key() {
    ViewStack::instance().push(&s_volume);
    ViewStack::instance().render();
    (void)announced();
    DescriptionAmends amends;
    auto bindAlt = [&amends](const char* alt) {
        amends.clear();
        (void)amends.set(DescriptionAmends::Part::ALT, DescriptionAmends::NO_LINE,
                         DescriptionAmends::Op::REPLACE, alt, nullptr, 0, SpellMode::TEXT);
        AmendedDescriptions::bind(&s_volume, amends);
    };
    bindAlt("10:30 Opening, favorite");
    pressKey(s_volume);
    TEST_ASSERT_EQUAL_STRING("10:30 Opening, favorite\n", announced().c_str());
    bindAlt("10:30 Opening, favorite");  // committed again unchanged
    pressKey(s_volume);
    TEST_ASSERT_EQUAL_STRING("", announced().c_str());
    bindAlt("11:00 Keynote");
    renderAgain(s_volume);  // no key: silent
    TEST_ASSERT_EQUAL_STRING("", announced().c_str());
    bindAlt("11:30 Talk");
    pressKey(s_volume);
    TEST_ASSERT_EQUAL_STRING("11:30 Talk\n", announced().c_str());
    AmendedDescriptions::forget(&s_volume);
}

void test_notice_and_confirmation_carry_their_prefix() {
    ViewStack::instance().showModal(&s_toast);
    ViewStack::instance().render();
    TEST_ASSERT_EQUAL_STRING("Notice: Saved\n", announced().c_str());
    s_toast.lines[0] = "Saved again";
    ViewStack::instance().showModal(&s_toast);  // shown again: a new toast
    ViewStack::instance().render();
    TEST_ASSERT_EQUAL_STRING("Notice: Saved again\n", announced().c_str());
    ViewStack::instance().showModal(&s_confirm);
    ViewStack::instance().render();
    TEST_ASSERT_EQUAL_STRING("Question: Delete entry?\n[Y] Yes [N] No\n", announced().c_str());
}

void test_view_entered_under_a_notice_is_announced_once_it_shows() {
    ViewStack::instance().showModal(&s_toast);
    ViewStack::instance().render();
    TEST_ASSERT_EQUAL_STRING("Notice: Saved\n", announced().c_str());
    ViewStack::instance().push(&s_volume);  // a plugin's first view under its loading toast
    ViewStack::instance().announceDrawn();  // the plugin's flush
    ViewStack::instance().render();
    TEST_ASSERT_EQUAL_STRING("", announced().c_str());
    ViewStack::instance().removeModal(&s_toast);
    ViewStack::instance().render();
    TEST_ASSERT_EQUAL_STRING("Volume\nLevel 3\n", announced().c_str());
}

void test_returning_to_a_layer_announces_it_in_short() {
    s_list.selection = 1;
    ViewStack::instance().push(&s_list);
    ViewStack::instance().push(&s_volume);
    ViewStack::instance().render();
    (void)announced();
    ViewStack::instance().pop();
    ViewStack::instance().render();
    TEST_ASSERT_EQUAL_STRING("Settings\nList, 3 entries\n2 Bluetooth, selected\n", announced().c_str());

    ViewStack::instance().showModal(&s_toast);
    ViewStack::instance().render();
    (void)announced();
    ViewStack::instance().hideModal();
    ViewStack::instance().render();
    TEST_ASSERT_EQUAL_STRING("Settings\nList, 3 entries\n2 Bluetooth, selected\n", announced().c_str());
}

void test_repeat_and_show_write_the_full_text() {
    ViewStack::instance().push(&s_volume);
    ViewStack::instance().render();
    (void)announced();
    A11yAnnouncer::instance().repeat();
    TEST_ASSERT_EQUAL_STRING("Volume\nLevel 3\n", announced().c_str());

    A11yAnnouncer::instance().setEnabled(false);
    s_volume.lines[1] = "Level 5";
    pressKey(s_volume);
    TEST_ASSERT_EQUAL_STRING("", announced().c_str());
    char shown[A11yAnnouncer::TEXT_CAP];
    const size_t n = A11yAnnouncer::instance().show(shown, sizeof(shown));
    TEST_ASSERT_EQUAL_STRING("Volume\nLevel 5\n", std::string(shown, n).c_str());
    TEST_ASSERT_FALSE(TextCapture::instance().enabled());
}

void test_repeat_adds_the_status_line() {
    ViewStack::instance().push(&s_volume);
    ViewStack::instance().render();
    (void)announced();
    const uint32_t repeats = A11yAnnouncer::instance().repeatCount();
    g_rtc.set = true;
    g_rtc.time = "14:05";
    g_rtc.date = "2026-12-22";
    g_power.batteryPresent = true;
    g_power.percent = 80;
    g_power.charge = cdc::hal::ChargeStatus::FAST_CHARGE;
    A11yAnnouncer::instance().repeat(true);
    TEST_ASSERT_EQUAL_STRING("Volume\nLevel 3\nTime 14:05, date 2026-12-22, battery 80%, charging\n",
                             announced().c_str());
    TEST_ASSERT_EQUAL_UINT32(repeats + 1, A11yAnnouncer::instance().repeatCount());

    g_rtc.set = false;
    g_power.batteryPresent = false;
    char line[a11y::STATUS_LINE_CAP];
    a11y::statusLine(line, sizeof(line));
    TEST_ASSERT_EQUAL_STRING("Clock not set, no battery", line);
    g_power.batteryPresent = true;
    g_power.charge = cdc::hal::ChargeStatus::CHARGE_DONE;
    a11y::statusLine(line, sizeof(line));
    TEST_ASSERT_EQUAL_STRING("Clock not set, battery 80%", line);
}

void test_repeat_focus_announces_the_unchanged_focus() {
    s_list.selection = 1;
    ViewStack::instance().push(&s_list);
    ViewStack::instance().render();
    (void)announced();
    pressKey(s_list);
    TEST_ASSERT_EQUAL_STRING("", announced().c_str());
    A11yAnnouncer::instance().repeatFocus();
    pressKey(s_list);
    TEST_ASSERT_EQUAL_STRING("Bluetooth, 2 of 3\n", announced().c_str());
    pressKey(s_list);
    TEST_ASSERT_EQUAL_STRING("", announced().c_str());
}

int main(int, char**) {
    UNITY_BEGIN();
    RUN_TEST(test_new_layer_is_announced_in_full);
    RUN_TEST(test_changed_line_is_announced_alone_after_a_key);
    RUN_TEST(test_change_without_input_stays_silent_unless_requested);
    RUN_TEST(test_render_without_change_announces_nothing);
    RUN_TEST(test_own_description_announces_the_focused_entry);
    RUN_TEST(test_icon_state_change_of_the_focused_entry_is_announced);
    RUN_TEST(test_alt_text_a_commit_changes_is_announced_after_a_key);
    RUN_TEST(test_notice_and_confirmation_carry_their_prefix);
    RUN_TEST(test_view_entered_under_a_notice_is_announced_once_it_shows);
    RUN_TEST(test_returning_to_a_layer_announces_it_in_short);
    RUN_TEST(test_repeat_and_show_write_the_full_text);
    RUN_TEST(test_repeat_adds_the_status_line);
    RUN_TEST(test_repeat_focus_announces_the_unchanged_focus);
    return UNITY_END();
}
