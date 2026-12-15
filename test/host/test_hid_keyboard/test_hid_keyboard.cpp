// Host unit tests for the BLE keyboard driver's pure parts (mod_blekbd):
//   - the Report Map parser finds the keyboard input report (report ID,
//     length, modifier and key offsets) next to a consumer report, also
//     without report IDs; bitmap (NKRO), mouse and truncated maps are refused
//   - a report of another length is refused
//   - US and German layouts: letters, Shift, Caps Lock, the QWERTZ Y/Z swap,
//     umlauts, AltGr (@, €, {, |), the keypad, editing keys, Ctrl and GUI
//     suppress characters
//   - the decoder counts a key when it appears, ignores held keys and
//     rollover reports, toggles Caps Lock and turns Escape into a short or a
//     long (system cancel) Escape on release
//   - keyboard events map to keypad keys for views without keyboard handling
// Run with: pio test -e native

#include <unity.h>

#include <cstring>
#include <initializer_list>
#include <string>

#include "../../../components/mod_blekbd/src/HidReportParser.cpp"
#include "../../../components/mod_blekbd/src/KeyTranslator.cpp"

using namespace cdc::mod_blekbd;
using cdc::ui::KeyboardEvent;
using Kind = KeyboardEvent::Kind;

namespace {

constexpr uint8_t kShift = 0x02;
constexpr uint8_t kCtrl = 0x01;
constexpr uint8_t kRightAlt = 0x40;
constexpr uint8_t kLeftAlt = 0x04;
constexpr uint8_t kGui = 0x08;

const uint8_t kKeyboardWithConsumer[] = {
    0x05, 0x01, 0x09, 0x06, 0xA1, 0x01,              // Generic Desktop, Keyboard, Application
    0x85, 0x01,                                      // Report ID 1
    0x05, 0x07, 0x19, 0xE0, 0x29, 0xE7, 0x15, 0x00, 0x25, 0x01,
    0x75, 0x01, 0x95, 0x08, 0x81, 0x02,              // 8 modifier bits
    0x95, 0x01, 0x75, 0x08, 0x81, 0x01,              // reserved byte
    0x95, 0x05, 0x75, 0x01, 0x05, 0x08, 0x19, 0x01, 0x29, 0x05, 0x91, 0x02,  // LED output
    0x95, 0x01, 0x75, 0x03, 0x91, 0x01,
    0x95, 0x06, 0x75, 0x08, 0x15, 0x00, 0x25, 0x65,
    0x05, 0x07, 0x19, 0x00, 0x29, 0x65, 0x81, 0x00,  // 6 key array
    0xC0,
    0x05, 0x0C, 0x09, 0x01, 0xA1, 0x01, 0x85, 0x02,  // Consumer Control, Report ID 2
    0x15, 0x00, 0x26, 0xFF, 0x03, 0x19, 0x00, 0x2A, 0xFF, 0x03,
    0x75, 0x10, 0x95, 0x01, 0x81, 0x00, 0xC0,
};

const uint8_t kKeyboardNoReportId[] = {
    0x05, 0x01, 0x09, 0x06, 0xA1, 0x01,
    0x05, 0x07, 0x19, 0xE0, 0x29, 0xE7, 0x15, 0x00, 0x25, 0x01, 0x75, 0x01, 0x95, 0x08, 0x81, 0x02,
    0x95, 0x05, 0x75, 0x08, 0x19, 0x00, 0x29, 0x65, 0x81, 0x00,  // 5 keys right after the modifiers
    0xC0,
};

const uint8_t kKeyboardBitmap[] = {
    0x05, 0x01, 0x09, 0x06, 0xA1, 0x01, 0x85, 0x01,
    0x05, 0x07, 0x19, 0xE0, 0x29, 0xE7, 0x15, 0x00, 0x25, 0x01, 0x75, 0x01, 0x95, 0x08, 0x81, 0x02,
    0x19, 0x00, 0x29, 0x67, 0x95, 0x68, 0x81, 0x02,  // 104 key bits
    0xC0,
};

const uint8_t kMouse[] = {
    0x05, 0x01, 0x09, 0x02, 0xA1, 0x01, 0x09, 0x01, 0xA1, 0x00,
    0x05, 0x09, 0x19, 0x01, 0x29, 0x03, 0x15, 0x00, 0x25, 0x01, 0x95, 0x03, 0x75, 0x01, 0x81, 0x02,
    0x95, 0x01, 0x75, 0x05, 0x81, 0x01,
    0x05, 0x01, 0x09, 0x30, 0x09, 0x31, 0x15, 0x81, 0x25, 0x7F, 0x75, 0x08, 0x95, 0x02, 0x81, 0x06,
    0xC0, 0xC0,
};

KeyModifiers mods(uint8_t m, bool caps = false) {
    return modifiersOf(m, caps);
}

/// \brief Text of a translated key, or "" when it has none.
std::string text(KeyLayout layout, uint8_t usage, uint8_t m, bool caps = false) {
    KeyboardEvent ev;
    if (!translateKey(layout, usage, mods(m, caps), &ev) || ev.kind != Kind::TEXT) return "";
    return ev.text;
}

KeyboardReport report(uint8_t m, std::initializer_list<uint8_t> keys) {
    KeyboardReport r;
    r.modifiers = m;
    r.keyCount = BOOT_KEYS_COUNT;
    uint8_t i = 0;
    for (uint8_t k : keys) r.keys[i++] = k;
    return r;
}

}  // namespace

void setUp() {}
void tearDown() {}

void test_report_map_keyboard_with_consumer_report() {
    const KeyboardReportLayout l = parseKeyboardReportMap(kKeyboardWithConsumer, sizeof(kKeyboardWithConsumer));
    TEST_ASSERT_TRUE(l.found);
    TEST_ASSERT_EQUAL_UINT8(1, l.reportId);
    TEST_ASSERT_EQUAL_UINT8(8, l.length);
    TEST_ASSERT_EQUAL_UINT8(0, l.modifierOffset);
    TEST_ASSERT_EQUAL_UINT8(2, l.keysOffset);
    TEST_ASSERT_EQUAL_UINT8(6, l.keysCount);
}

void test_report_map_without_report_id() {
    const KeyboardReportLayout l = parseKeyboardReportMap(kKeyboardNoReportId, sizeof(kKeyboardNoReportId));
    TEST_ASSERT_TRUE(l.found);
    TEST_ASSERT_EQUAL_UINT8(0, l.reportId);
    TEST_ASSERT_EQUAL_UINT8(6, l.length);
    TEST_ASSERT_EQUAL_UINT8(1, l.keysOffset);
    TEST_ASSERT_EQUAL_UINT8(5, l.keysCount);

    const uint8_t data[] = {kShift, 0x04, 0x05, 0, 0, 0};
    KeyboardReport r;
    TEST_ASSERT_TRUE(readKeyboardReport(l, data, sizeof(data), &r));
    TEST_ASSERT_EQUAL_UINT8(kShift, r.modifiers);
    TEST_ASSERT_EQUAL_UINT8(5, r.keyCount);
    TEST_ASSERT_EQUAL_UINT8(0x05, r.keys[1]);
    TEST_ASSERT_FALSE(readKeyboardReport(l, data, sizeof(data) - 1, &r));
}

void test_report_map_refusals() {
    TEST_ASSERT_FALSE(parseKeyboardReportMap(kKeyboardBitmap, sizeof(kKeyboardBitmap)).found);
    TEST_ASSERT_FALSE(parseKeyboardReportMap(kMouse, sizeof(kMouse)).found);
    TEST_ASSERT_FALSE(parseKeyboardReportMap(kKeyboardWithConsumer, 30).found);
    TEST_ASSERT_FALSE(parseKeyboardReportMap(nullptr, 0).found);
}

void test_boot_report() {
    const KeyboardReportLayout l = bootReportLayout();
    const uint8_t data[] = {kCtrl, 0, 0x04, 0x05, 0x06, 0x07, 0x08, 0x09};
    KeyboardReport r;
    TEST_ASSERT_TRUE(readKeyboardReport(l, data, sizeof(data), &r));
    TEST_ASSERT_EQUAL_UINT8(kCtrl, r.modifiers);
    TEST_ASSERT_EQUAL_UINT8(6, r.keyCount);
    TEST_ASSERT_EQUAL_UINT8(0x09, r.keys[5]);
}

void test_us_layout() {
    TEST_ASSERT_EQUAL_STRING("a", text(KeyLayout::US, 0x04, 0).c_str());
    TEST_ASSERT_EQUAL_STRING("A", text(KeyLayout::US, 0x04, kShift).c_str());
    TEST_ASSERT_EQUAL_STRING("A", text(KeyLayout::US, 0x04, 0, true).c_str());
    TEST_ASSERT_EQUAL_STRING("a", text(KeyLayout::US, 0x04, kShift, true).c_str());
    TEST_ASSERT_EQUAL_STRING("y", text(KeyLayout::US, 0x1C, 0).c_str());
    TEST_ASSERT_EQUAL_STRING("@", text(KeyLayout::US, 0x1F, kShift).c_str());
    TEST_ASSERT_EQUAL_STRING("1", text(KeyLayout::US, 0x1E, 0, true).c_str());
    TEST_ASSERT_EQUAL_STRING("\"", text(KeyLayout::US, 0x34, kShift).c_str());
    TEST_ASSERT_EQUAL_STRING(" ", text(KeyLayout::US, 0x2C, 0).c_str());
    TEST_ASSERT_EQUAL_STRING(".", text(KeyLayout::US, 0x63, 0).c_str());
    TEST_ASSERT_EQUAL_STRING("7", text(KeyLayout::US, 0x5F, 0).c_str());
    // Right Alt types nothing on US.
    TEST_ASSERT_EQUAL_STRING("", text(KeyLayout::US, 0x14, kRightAlt).c_str());
}

void test_german_layout() {
    TEST_ASSERT_EQUAL_STRING("z", text(KeyLayout::DE, 0x1C, 0).c_str());
    TEST_ASSERT_EQUAL_STRING("Y", text(KeyLayout::DE, 0x1D, kShift).c_str());
    TEST_ASSERT_EQUAL_STRING("\xC3\xB6", text(KeyLayout::DE, 0x33, 0).c_str());          // ö
    TEST_ASSERT_EQUAL_STRING("\xC3\x84", text(KeyLayout::DE, 0x34, kShift).c_str());     // Ä
    TEST_ASSERT_EQUAL_STRING("\xC3\x9C", text(KeyLayout::DE, 0x2F, 0, true).c_str());    // Ü
    TEST_ASSERT_EQUAL_STRING("\xC3\x9F", text(KeyLayout::DE, 0x2D, 0).c_str());          // ß
    TEST_ASSERT_EQUAL_STRING("\"", text(KeyLayout::DE, 0x1F, kShift).c_str());
    TEST_ASSERT_EQUAL_STRING("&", text(KeyLayout::DE, 0x23, kShift).c_str());
    TEST_ASSERT_EQUAL_STRING("@", text(KeyLayout::DE, 0x14, kRightAlt).c_str());
    TEST_ASSERT_EQUAL_STRING("@", text(KeyLayout::DE, 0x14, kCtrl | kLeftAlt).c_str());
    TEST_ASSERT_EQUAL_STRING("\xE2\x82\xAC", text(KeyLayout::DE, 0x08, kRightAlt).c_str());  // €
    TEST_ASSERT_EQUAL_STRING("{", text(KeyLayout::DE, 0x24, kRightAlt).c_str());
    TEST_ASSERT_EQUAL_STRING("\\", text(KeyLayout::DE, 0x2D, kRightAlt).c_str());
    TEST_ASSERT_EQUAL_STRING("|", text(KeyLayout::DE, 0x64, kRightAlt).c_str());
    TEST_ASSERT_EQUAL_STRING("<", text(KeyLayout::DE, 0x64, 0).c_str());
    TEST_ASSERT_EQUAL_STRING("-", text(KeyLayout::DE, 0x38, 0).c_str());
    TEST_ASSERT_EQUAL_STRING(",", text(KeyLayout::DE, 0x63, 0).c_str());
    TEST_ASSERT_EQUAL_STRING("", text(KeyLayout::DE, 0x1C, kRightAlt).c_str());
}

void test_command_modifiers_and_edit_keys() {
    TEST_ASSERT_EQUAL_STRING("", text(KeyLayout::US, 0x06, kCtrl).c_str());
    TEST_ASSERT_EQUAL_STRING("", text(KeyLayout::US, 0x06, kGui).c_str());
    TEST_ASSERT_EQUAL_STRING("", text(KeyLayout::DE, 0x06, kLeftAlt).c_str());

    KeyboardEvent ev;
    TEST_ASSERT_TRUE(translateKey(KeyLayout::US, 0x28, mods(kShift), &ev));
    TEST_ASSERT_EQUAL(Kind::ENTER, ev.kind);
    TEST_ASSERT_TRUE(ev.shift);
    TEST_ASSERT_TRUE(translateKey(KeyLayout::DE, 0x4C, mods(kCtrl), &ev));
    TEST_ASSERT_EQUAL(Kind::DELETE, ev.kind);
    TEST_ASSERT_TRUE(translateKey(KeyLayout::US, 0x4A, mods(0), &ev));
    TEST_ASSERT_EQUAL(Kind::HOME, ev.kind);
    TEST_ASSERT_TRUE(translateKey(KeyLayout::US, 0x52, mods(0), &ev));
    TEST_ASSERT_EQUAL(Kind::UP, ev.kind);
    TEST_ASSERT_FALSE(translateKey(KeyLayout::US, 0x3A, mods(0), &ev));  // F1
    TEST_ASSERT_FALSE(translateKey(KeyLayout::US, 0x29, mods(0), &ev));  // Escape: decoder only
}

void test_decoder_presses_and_rollover() {
    KeyDecoder d;
    KeyboardEvent ev[KeyDecoder::MAX_EVENTS];
    TEST_ASSERT_EQUAL_UINT8(1, d.feed(KeyLayout::US, report(0, {0x04}), 0, ev));
    TEST_ASSERT_EQUAL_STRING("a", ev[0].text);
    // Held a, new b: only b.
    TEST_ASSERT_EQUAL_UINT8(1, d.feed(KeyLayout::US, report(0, {0x04, 0x05}), 10, ev));
    TEST_ASSERT_EQUAL_STRING("b", ev[0].text);
    // Rollover report: nothing, state kept.
    TEST_ASSERT_EQUAL_UINT8(0, d.feed(KeyLayout::US, report(0, {0x01, 0x01, 0x01}), 20, ev));
    TEST_ASSERT_EQUAL_UINT8(0, d.feed(KeyLayout::US, report(0, {0x04, 0x05}), 30, ev));
    // Release all, press a again.
    TEST_ASSERT_EQUAL_UINT8(0, d.feed(KeyLayout::US, report(0, {}), 40, ev));
    TEST_ASSERT_EQUAL_UINT8(1, d.feed(KeyLayout::US, report(kShift, {0x04}), 50, ev));
    TEST_ASSERT_EQUAL_STRING("A", ev[0].text);
}

void test_decoder_caps_lock() {
    KeyDecoder d;
    KeyboardEvent ev[KeyDecoder::MAX_EVENTS];
    TEST_ASSERT_EQUAL_UINT8(0, d.feed(KeyLayout::DE, report(0, {0x39}), 0, ev));
    TEST_ASSERT_EQUAL_UINT8(0, d.feed(KeyLayout::DE, report(0, {}), 10, ev));
    TEST_ASSERT_EQUAL_UINT8(1, d.feed(KeyLayout::DE, report(0, {0x33}), 20, ev));
    TEST_ASSERT_EQUAL_STRING("\xC3\x96", ev[0].text);  // Ö
    d.reset();
    TEST_ASSERT_EQUAL_UINT8(0, d.feed(KeyLayout::DE, report(0, {}), 30, ev));
    TEST_ASSERT_EQUAL_UINT8(1, d.feed(KeyLayout::DE, report(0, {0x33}), 40, ev));
    TEST_ASSERT_EQUAL_STRING("\xC3\xB6", ev[0].text);  // ö
}

void test_decoder_escape_short_and_long() {
    KeyDecoder d;
    KeyboardEvent ev[KeyDecoder::MAX_EVENTS];
    TEST_ASSERT_EQUAL_UINT8(0, d.feed(KeyLayout::US, report(0, {0x29}), 1000, ev));
    TEST_ASSERT_EQUAL_UINT8(1, d.feed(KeyLayout::US, report(0, {}), 1000 + KeyDecoder::LONG_PRESS_MS - 1, ev));
    TEST_ASSERT_EQUAL(Kind::ESCAPE, ev[0].kind);

    TEST_ASSERT_EQUAL_UINT8(0, d.feed(KeyLayout::US, report(0, {0x29}), 5000, ev));
    TEST_ASSERT_EQUAL_UINT8(0, d.feed(KeyLayout::US, report(0, {0x29}), 5400, ev));
    TEST_ASSERT_EQUAL_UINT8(1, d.feed(KeyLayout::US, report(0, {}), 5000 + KeyDecoder::LONG_PRESS_MS, ev));
    TEST_ASSERT_EQUAL(Kind::CANCEL, ev[0].kind);
}

void test_keypad_equivalents() {
    KeyboardEvent ev;
    ev.kind = Kind::TEXT;
    std::strcpy(ev.text, "7");
    TEST_ASSERT_EQUAL_CHAR('7', cdc::ui::keypadKeyFor(ev));
    std::strcpy(ev.text, "a");
    TEST_ASSERT_EQUAL_CHAR(0, cdc::ui::keypadKeyFor(ev));
    std::strcpy(ev.text, "\xC3\xB6");
    TEST_ASSERT_EQUAL_CHAR(0, cdc::ui::keypadKeyFor(ev));
    ev.kind = Kind::ENTER;
    TEST_ASSERT_EQUAL_CHAR('Y', cdc::ui::keypadKeyFor(ev));
    ev.kind = Kind::ESCAPE;
    TEST_ASSERT_EQUAL_CHAR('N', cdc::ui::keypadKeyFor(ev));
    ev.kind = Kind::BACKSPACE;
    TEST_ASSERT_EQUAL_CHAR('N', cdc::ui::keypadKeyFor(ev));
    ev.kind = Kind::UP;
    TEST_ASSERT_EQUAL_CHAR('2', cdc::ui::keypadKeyFor(ev));
    ev.kind = Kind::DOWN;
    TEST_ASSERT_EQUAL_CHAR('8', cdc::ui::keypadKeyFor(ev));
    ev.kind = Kind::LEFT;
    TEST_ASSERT_EQUAL_CHAR('4', cdc::ui::keypadKeyFor(ev));
    ev.kind = Kind::RIGHT;
    TEST_ASSERT_EQUAL_CHAR('6', cdc::ui::keypadKeyFor(ev));
    ev.kind = Kind::HOME;
    TEST_ASSERT_EQUAL_CHAR(0, cdc::ui::keypadKeyFor(ev));
}

int main(int, char**) {
    UNITY_BEGIN();
    RUN_TEST(test_report_map_keyboard_with_consumer_report);
    RUN_TEST(test_report_map_without_report_id);
    RUN_TEST(test_report_map_refusals);
    RUN_TEST(test_boot_report);
    RUN_TEST(test_us_layout);
    RUN_TEST(test_german_layout);
    RUN_TEST(test_command_modifiers_and_edit_keys);
    RUN_TEST(test_decoder_presses_and_rollover);
    RUN_TEST(test_decoder_caps_lock);
    RUN_TEST(test_decoder_escape_short_and_long);
    RUN_TEST(test_keypad_equivalents);
    return UNITY_END();
}
