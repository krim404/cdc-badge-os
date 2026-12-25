// Host unit tests for the description of the views that wrap one message on
// screen (ConfirmView, ToastView, MessageBox, InfoView):
//   - the message is described as the view holds it, one logical line, not
//     in the lines the screen wraps it into
//   - the keys of a confirmation and of a toast with a footer hint go out
//     through the key formatter ("Keys: Y Approve, N Deny"), never as the raw
//     bracketed hint
//   - a prompt of a host request takes Y only after its minimum time on screen
//   - an InfoView describes its text unwrapped and still scrolls the lines
//     the screen wraps it into
// Compiles the four views and their describe() overrides (ViewDescribe.cpp)
// with the speech output text sink against the host shims and the
// neighbouring `goodisplay/` shim, MessageBox.cpp in its own unit
// (message_box.cpp) for its file-local names; the view stack, the display
// and the drawing helpers are stubbed here. Run with: pio test -e native

#include <unity.h>

#include <string>

int g_lockDepth = 0;

#include "../../../components/cdc_core/src/Cp437.cpp"
#include "../../../components/cdc_views/src/ConfirmView.cpp"
#include "../../../components/cdc_views/src/InfoView.cpp"
#include "cdc_views/MessageBox.h"
#include "../../../components/cdc_views/src/ToastView.cpp"
#include "../../../components/cdc_views/src/ViewDescribe.cpp"
#include "../../../components/cdc_views/src/IconAlt.cpp"
#include "../../../components/cdc_views/src/Icons.cpp"
#include "../../../components/cdc_ui/src/AltText.cpp"
#include "../../../components/cdc_ui/src/Describe.cpp"
#include "../../../components/cdc_ui/src/TextCapture.cpp"
#include "../../../components/cdc_ui/src/TextDescribeSink.cpp"
#include "../fakes/A11yI18n.h"

void log_write(log_level_t, const char*, const char*, ...) {}

namespace cdc::hal {
IDisplay* getDisplayInstance() { return nullptr; }
}  // namespace cdc::hal

namespace cdc::ui {
ViewStack& ViewStack::instance() {
    static ViewStack stack;
    return stack;
}
void ViewStack::showModal(IView*) {}
bool ViewStack::showModalPrompt(IView*) { return true; }
void ViewStack::hideModal() {}
void ViewStack::removeModal(IView*) {}
void ViewStack::push(IView*, void*) {}
void ViewStack::render(bool) {}
bool ViewStack::isModalShown(const IView*) const { return false; }
ListNav listNav() { return ListNav::SCROLL; }
const char* PinEntryView::statusText(char* out, size_t) const { return out; }
void ColorPickerView::currentColor(uint8_t&, uint8_t&, uint8_t&) const {}

namespace render {
void drawDialogFrame(Gdey029T94*, int, int, int, int) {}
int drawWrapped(Adafruit_GFX*, const char*, int, int, int, int, int maxLines) { return maxLines; }
void drawHeaderLeft(Gdey029T94*, const char*, int, int, uint16_t, int) {}
void drawFooterBar(Gdey029T94*, uint16_t, uint16_t, const char*, const char*, bool) {}
void drawScrollIndicator(Gdey029T94*, int, int, int, uint16_t, uint16_t, uint16_t) {}
void printText(Adafruit_GFX*, const char*) {}
void printTruncated(Adafruit_GFX*, const char*, int) {}
}  // namespace render
}  // namespace cdc::ui

using namespace cdc::ui;

namespace {

/// Longer than one line of any of the message views.
constexpr char kMessage[] =
    "Speech output uses Bluetooth. Turn it off anyway? BLE and keyboard output pause until restart.";
constexpr size_t kOut = 1024;
char s_out[kOut];

std::string described(const IView& view, DescribeDetail detail = DescribeDetail::FULL) {
    TextDescribeSink sink(s_out, sizeof(s_out), detail);
    view.describe(sink, detail);
    return std::string(s_out, sink.size());
}

}  // namespace

void setUp() {}
void tearDown() {}

void test_confirmation_reads_its_message_whole_and_its_keys_formatted() {
    ConfirmView confirm;
    confirm.init(kMessage);
    TEST_ASSERT_EQUAL_STRING((std::string(kMessage) + "\nKeys: Y Approve, N Deny\n").c_str(),
                             described(confirm).c_str());
    TEST_ASSERT_EQUAL_STRING((std::string(kMessage) + "\n").c_str(),
                             described(confirm, DescribeDetail::FOCUS).c_str());
}

void test_confirmation_reads_what_its_warning_icon_says() {
    ConfirmView confirm;
    confirm.init("Delete?", ConfirmView::Icon::WARNING);
    TEST_ASSERT_EQUAL_STRING("warning\nDelete?\nKeys: Y Approve, N Deny\n", described(confirm).c_str());
}

void test_prompt_takes_a_yes_only_after_its_minimum_time() {
    int answers = 0;
    const auto count = [](void* n) { ++*static_cast<int*>(n); };
    ConfirmView confirm;
    confirm.init("Release code?");
    confirm.setOnConfirm(count, &answers);
    s_fakeTimeUs = 5000000;
    TEST_ASSERT_TRUE(confirm.showPrompt());
    s_fakeTimeUs += ConfirmView::PROMPT_MIN_SHOWN_MS * 1000LL - 1;
    TEST_ASSERT_EQUAL(InputResult::CONSUMED, confirm.onKey(KEY_YES));
    TEST_ASSERT_EQUAL_INT(0, answers);
    s_fakeTimeUs += 1;
    confirm.onKey(KEY_YES);
    TEST_ASSERT_EQUAL_INT(1, answers);
    s_fakeTimeUs = 0;
}

/** \brief Toast with a key hint of its own, like the notice of a received transfer. */
class HintedToast : public ToastView {
public:
    const char* getFooterHint() const override { return tr("core.hint_open_close"); }
};

void test_toast_reads_its_message_and_its_hint_as_keys() {
    ToastView toast;
    toast.init(kMessage);
    TEST_ASSERT_EQUAL_STRING((std::string(kMessage) + "\n").c_str(), described(toast).c_str());
    HintedToast hinted;
    hinted.init("Contact (vCard)\nfrom QA-A");
    TEST_ASSERT_EQUAL_STRING("Contact (vCard)\nfrom QA-A\nKeys: Y Open, N Close\n", described(hinted).c_str());
}

void test_message_box_reads_its_message_whole() {
    MessageBox box;
    box.init(kMessage, MessageIcon::ERROR);
    TEST_ASSERT_EQUAL_STRING((std::string("error\n") + kMessage + "\n").c_str(), described(box).c_str());
}

void test_info_view_reads_its_text_unwrapped_and_scrolls_the_wrapped_lines() {
    std::string text;
    for (int i = 0; i < 4; ++i) text += kMessage + std::string(i < 3 ? " " : "");
    InfoView info;
    info.init("Help", text.c_str());
    TEST_ASSERT_EQUAL_STRING(("Help\n" + text + "\nKeys: 2/8 Scroll, N Back\n").c_str(), described(info).c_str());
    // Four messages wrap into more lines than the view shows: it scrolls.
    TEST_ASSERT_EQUAL(InputResult::CONSUMED, info.onLongPress(KEY_DOWN));

    info.init("Help", kMessage);  // three wrapped lines fit the view
    TEST_ASSERT_EQUAL(InputResult::IGNORED, info.onLongPress(KEY_DOWN));
}

int main(int, char**) {
    UNITY_BEGIN();
    RUN_TEST(test_confirmation_reads_its_message_whole_and_its_keys_formatted);
    RUN_TEST(test_confirmation_reads_what_its_warning_icon_says);
    RUN_TEST(test_prompt_takes_a_yes_only_after_its_minimum_time);
    RUN_TEST(test_toast_reads_its_message_and_its_hint_as_keys);
    RUN_TEST(test_message_box_reads_its_message_whole);
    RUN_TEST(test_info_view_reads_its_text_unwrapped_and_scrolls_the_wrapped_lines);
    return UNITY_END();
}
