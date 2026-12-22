// Host unit tests for the text of the speech output:
//   - the text sink writes one UTF-8 line per element: a list with its count
//     (singular for one entry), every entry numbered and the selected one
//     marked; FOCUS writes the focused entry with its position, or in list
//     navigation NUMBERS its number first ("12, Bluetooth"); an entry reads
//     its alt text and count bubble ("3 Inbox, unread, count 2"); date and
//     time entries carry their own role word
//   - footer hints read "Keys: X label, Y label": brackets dropped, a colon
//     after a key dropped, keys in a row kept as one item, a label glued to
//     its key ("[Y]OK") read apart
//   - a prefix (Notice:, Question:) starts the first line
//   - CP437 view text becomes UTF-8, control characters become spaces; a full
//     buffer stops the output and stays terminated
// State markers in view text read as words ("[x]" checked), spelled text
// keeps them as characters.
// Icon alt texts (AltText.cpp, IconAlt.cpp): the table names the icons with a meaning and
// leaves decoration silent; a list entry's own alt text overrides the table,
// "" silences it, a crossed-out icon reads "disabled", an entry without an icon
// reads none, the active mark on a switch label that names its state
// ("Bluetooth: on") reads none.
// The capture of drawn text (TextCapture):
//   - characters join into lines in reading order; a gap inside a run is a
//     space, a gap of more than a cell separates runs with ", "; a character
//     drawn twice on its cell counts once
//   - a filled rectangle erases the characters inside it; a render that
//     repaints part of a layer keeps the rest of its text
//   - FOCUS reports the lines the last render added or changed
//   - nothing is captured while capturing is off, from another drawing
//     instance, or from a view whose capturesText() is false (PIN, password);
//     forget() wipes a capture
//   - decoration (status bar) is not captured; the footer is reported as keys
//     in FULL only
//   - an amendment keeps, drops, replaces or spells a line in order; the
//     recorder reads a description and replays it unchanged; amended lines
//     of a text (describeLines) spell a value under its label and leave the
//     text unchanged; a value with a line break drops the lines it continues
//     on; a line that shows a code is spelled in two groups
// The agent JSON sink writes all text() calls as one "text" and all spelled()
// calls as one "spelled".
// Compiles the cdc_ui text sink, text capture, recorder and JSON sink with the
// English I18n of fakes/A11yI18n.h. Run with: pio test -e native

#include <unity.h>

#include <string>

int g_lockDepth = 0;

#include "../../../components/cdc_core/src/Cp437.cpp"
#include "../../../components/cdc_core/src/JsonWriter.cpp"
#include "../../../components/cdc_ui/src/DescriptionRecorder.cpp"
#include "../../../components/cdc_ui/src/JsonDescribeSink.cpp"
#include "../../../components/cdc_ui/src/TextCapture.cpp"
#include "../../../components/cdc_ui/src/Describe.cpp"
#include "../../../components/cdc_ui/src/TextDescribeSink.cpp"
#include "../../../components/cdc_ui/src/AltText.cpp"
#include "../../../components/cdc_views/src/IconAlt.cpp"
#include "../fakes/A11yI18n.h"

using namespace cdc::ui;

namespace {

constexpr size_t kOut = 1024;
constexpr int16_t kGlyph = 6;    // built-in font advance at text size 1
constexpr int16_t kAscent = 7;   // built-in font baseline below the top
char s_out[kOut];
int s_display;                   // stands in for the display's drawing instance
int s_otherSurface;              // another drawing instance, e.g. a plugin surface

/** \brief View that draws its lines through the capture hooks. */
class DrawnView : public IView {
public:
    void onEnter(void*) override {}
    void onExit() override {}
    void onResume() override {}
    void render(bool) override {}
    bool needsRender() const override { return false; }
    void markDirty() override {}
    void clearDirty() override {}
    InputResult onKey(char) override { return InputResult::IGNORED; }
    const char* getName() const override { return "DrawnView"; }
    bool capturesText() const override { return captures; }

    bool captures = true;
};

void drawText(int16_t x, int16_t y, const char* s, const void* gfx = &s_display) {
    for (; *s; ++s, x += kGlyph) {
        TextCapture::onText(gfx, x, y, y + kAscent, kGlyph, static_cast<uint8_t>(*s), true);
    }
}

void fill(int16_t x, int16_t y, int16_t w, int16_t h) { TextCapture::onFill(&s_display, x, y, w, h); }

std::string fullText(const IView& view, DescribeDetail detail = DescribeDetail::FULL) {
    TextDescribeSink sink(s_out, sizeof(s_out), detail);
    view.describe(sink, detail);
    return s_out;
}

std::string keys(const char* hint) {
    TextDescribeSink sink(s_out, sizeof(s_out), DescribeDetail::FULL);
    sink.keys(hint);
    return s_out;
}

}  // namespace

void setUp() {
    TextCapture::instance().setTarget(&s_display);
    TextCapture::instance().setEnabled(false);
    TextCapture::instance().setEnabled(true);
}

void tearDown() {}

void test_list_full_numbers_every_entry_and_marks_the_selection() {
    TextDescribeSink sink(s_out, sizeof(s_out), DescribeDetail::FULL);
    sink.title("Settings");
    sink.role(DescribeRole::LIST);
    sink.focus(1, 3);
    sink.item(0, "WLAN", ItemState{});
    sink.item(1, "Bluetooth", ItemState{});
    ItemState marked;
    marked.alt = "unread";
    marked.count = 2;
    sink.item(2, "Inbox", marked);
    TEST_ASSERT_EQUAL_STRING(
        "Settings\nList, 3 entries\n1 WLAN\n2 Bluetooth, selected\n3 Inbox, unread, count 2\n", s_out);

    TextDescribeSink single(s_out, sizeof(s_out), DescribeDetail::FULL);
    single.role(DescribeRole::MENU);
    single.focus(0, 1);
    TEST_ASSERT_EQUAL_STRING("Menu, 1 entry\n", s_out);
}

void test_list_focus_reads_the_entry_and_its_position() {
    TextDescribeSink sink(s_out, sizeof(s_out), DescribeDetail::FOCUS);
    sink.focus(1, 3);
    sink.item(1, "Bluetooth", ItemState{});
    TEST_ASSERT_EQUAL_STRING("Bluetooth, 2 of 3\n", s_out);
}

void test_icon_alt_table_names_meaning_and_leaves_decoration_silent() {
    TEST_ASSERT_EQUAL_STRING("active", iconAlt(glyphIcon(GLYPH_ACTIVE)));
    TEST_ASSERT_EQUAL_STRING("favorite", iconAlt(glyphIcon(GLYPH_FAVORITE)));
    TEST_ASSERT_EQUAL_STRING("error", iconAlt(glyphIcon(GLYPH_ERROR)));
    TEST_ASSERT_EQUAL_STRING("warning", iconAlt(glyphIcon(GLYPH_WARNING)));
    TEST_ASSERT_EQUAL_STRING("installed", iconAlt(glyphIcon(GLYPH_INSTALLED)));
    TEST_ASSERT_NULL(iconAlt(glyphIcon(0x10)));  // a play arrow only decorates
    TEST_ASSERT_NULL(iconAlt(IconId::LOCK));     // so does a bitmap icon
    TEST_ASSERT_NULL(iconAlt(IconId::NONE));
}

void test_list_item_alt_overrides_the_table() {
    ListItem item{"Testkonto", GLYPH_ACTIVE};
    TEST_ASSERT_EQUAL_STRING("active", itemAlt(item));
    item.iconDisabled = true;
    TEST_ASSERT_EQUAL_STRING("disabled", itemAlt(item));
    TEST_ASSERT_NULL(itemAlt(ListItem{"No entries", 0, true}));  // nothing drawn, nothing crossed out
    TEST_ASSERT_NULL(itemAlt(ListItem{"Bluetooth: on", GLYPH_ACTIVE}));
    TEST_ASSERT_NULL(itemAlt(ListItem{"Send beacon: OFF", GLYPH_ACTIVE}));
    TEST_ASSERT_EQUAL_STRING("active", itemAlt(ListItem{"Disconnect", GLYPH_ACTIVE}));
    TEST_ASSERT_EQUAL_STRING("active", itemAlt(ListItem{"Mode: online", GLYPH_ACTIVE}));
    TEST_ASSERT_EQUAL_STRING("warning", itemAlt(ListItem{"Bluetooth: on", GLYPH_WARNING}));
    item.alt = "unread";
    TEST_ASSERT_EQUAL_STRING("unread", itemAlt(item));
    item.alt = "";
    TEST_ASSERT_EQUAL_STRING("", itemAlt(item));
    TEST_ASSERT_NULL(itemAlt(ListItem{"Plain"}));

    TextDescribeSink sink(s_out, sizeof(s_out), DescribeDetail::FOCUS);
    ItemState st;
    st.alt = "";
    sink.focus(1, 5);
    sink.item(1, "Testkonto", st);
    TEST_ASSERT_EQUAL_STRING("Testkonto, 2 of 5\n", s_out);

    char json[kOut];
    cdc::core::JsonWriter w(json, sizeof(json));
    w.beginObject();
    JsonDescribeSink jsonSink(w);
    ItemState unread;
    unread.alt = "unread";
    unread.count = 2;
    jsonSink.item(0, "Inbox", unread);
    jsonSink.finish();
    w.endObject();
    TEST_ASSERT_EQUAL_STRING("{\"items\":[{\"label\":\"Inbox\",\"alt\":\"unread\",\"count\":2}]}", json);
}

void test_state_markers_read_as_words_but_spelled_text_stays() {
    TextDescribeSink sink(s_out, sizeof(s_out), DescribeDetail::FULL);
    sink.text("[x] 07:00 Mo-Fr\n[ ] Sa\nFIDO2 [ON]\n[--] CCID");
    TEST_ASSERT_EQUAL_STRING("checked 07:00 Mo-Fr\nunchecked Sa\nFIDO2 On\nInactive CCID\n", s_out);

    TextDescribeSink spelled(s_out, sizeof(s_out), DescribeDetail::FULL);
    spelled.spelled(nullptr, "[x]", 0, SpellMode::TEXT);
    TEST_ASSERT_EQUAL_STRING("symbol [, x, symbol ]\n", s_out);
}

void test_numbered_focus_reads_number_then_entry() {
    TextDescribeSink sink(s_out, sizeof(s_out), DescribeDetail::FOCUS);
    ItemState st;
    st.numbered = true;
    sink.focus(11, 25);
    sink.item(11, "Bluetooth", st);
    TEST_ASSERT_EQUAL_STRING("12, Bluetooth\n", s_out);
}

void test_date_and_time_have_their_role_word() {
    TextDescribeSink sink(s_out, sizeof(s_out), DescribeDetail::FULL);
    sink.role(DescribeRole::DATE);
    sink.role(DescribeRole::TIME);
    TEST_ASSERT_EQUAL_STRING("Date input\nTime input\n", s_out);
}

void test_footer_hints_read_as_keys() {
    TEST_ASSERT_EQUAL_STRING("Keys: Y OK, N Back\n", keys("[Y] OK [N] Back").c_str());
    TEST_ASSERT_EQUAL_STRING("Keys: 0-9 4/6 hold Field, Y OK, N Delete\n",
                             keys("[0-9] [4/6 hold] Field [Y] OK [N] Delete").c_str());
    TEST_ASSERT_EQUAL_STRING("Keys: Key: unlock, 3 Menu\n", keys("Key: unlock [3]: Menu").c_str());
    TEST_ASSERT_EQUAL_STRING("Keys: 1-9 No, 0 Page, 3 hold Menu, Y OK, N Back\n",
                             keys("[1-9]No [0]Page [3 hold]Menu [Y]OK [N]Back").c_str());
}

void test_prefix_starts_the_first_line() {
    TextDescribeSink sink(s_out, sizeof(s_out), DescribeDetail::FULL);
    sink.prefix(tr("core.a11y_question"));
    sink.text("Delete entry?\n\nWLAN");
    TEST_ASSERT_EQUAL_STRING("Question: Delete entry?\nWLAN\n", s_out);
}

void test_view_text_becomes_terminal_safe_utf8() {
    TextDescribeSink sink(s_out, sizeof(s_out), DescribeDetail::FULL);
    sink.value("Gr\x81\xE1" "e\x1B[2J");
    TEST_ASSERT_EQUAL_STRING("Gr\xC3\xBC\xC3\x9F" "e [2J\n", s_out);
}

void test_full_buffer_stops_and_stays_terminated() {
    char small[8];
    TextDescribeSink sink(small, sizeof(small), DescribeDetail::FULL);
    sink.text("Bluetooth");
    TEST_ASSERT_TRUE(sink.overflowed());
    TEST_ASSERT_EQUAL_STRING("Bluetoo", small);
}

void test_capture_joins_characters_in_reading_order() {
    static DrawnView view;
    TextCapture& capture = TextCapture::instance();
    capture.begin(&view);
    drawText(10, 40, "second");
    drawText(10, 10, "First");
    drawText(10 + 6 * kGlyph, 10, "word");      // one cell gap: a space
    drawText(10 + 14 * kGlyph, 10, "right");    // a wider gap: another run
    drawText(10, 10, "First");                  // drawn again on the same cells (bold)
    capture.end();
    TEST_ASSERT_EQUAL_STRING("First word, right\nsecond\n", fullText(view).c_str());
}

void test_fill_erases_and_partial_render_keeps_the_rest() {
    static DrawnView view;
    TextCapture& capture = TextCapture::instance();
    capture.begin(&view);
    drawText(0, 0, "Title");
    drawText(0, 20, "Row one");
    drawText(0, 40, "Status: idle");
    capture.end();

    capture.begin(&view);
    fill(0, 18, 120, 12);  // clears the row, redraws it
    drawText(0, 20, "Row two");
    capture.end();
    TEST_ASSERT_EQUAL_STRING("Title\nRow two\nStatus: idle\n", fullText(view).c_str());
    TEST_ASSERT_EQUAL_STRING("Row two\n", fullText(view, DescribeDetail::FOCUS).c_str());

    capture.begin(&view);
    fill(0, 0, 296, 128);  // a full repaint starts empty
    drawText(0, 0, "Title");
    capture.end();
    TEST_ASSERT_EQUAL_STRING("Title\n", fullText(view).c_str());
    TEST_ASSERT_EQUAL_STRING("", fullText(view, DescribeDetail::FOCUS).c_str());

    capture.forget(&view);
    TEST_ASSERT_EQUAL_STRING("", fullText(view).c_str());
}

void test_nothing_is_captured_off_target_or_from_secret_views() {
    static DrawnView pin;
    pin.captures = false;
    TextCapture& capture = TextCapture::instance();
    capture.begin(&pin);
    drawText(0, 0, "1234");
    capture.end();
    DescriptionRecorder recorder;
    pin.describe(recorder, DescribeDetail::FULL);
    TEST_ASSERT_EQUAL_UINT(0, recorder.size());

    static DrawnView view;
    capture.begin(&view);
    drawText(0, 0, "Marquee", &s_otherSurface);
    drawText(0, 20, "Shown");
    capture.end();
    TEST_ASSERT_EQUAL_STRING("Shown\n", fullText(view).c_str());

    capture.setEnabled(false);
    TEST_ASSERT_EQUAL_STRING("", fullText(view).c_str());
    capture.begin(&view);
    drawText(0, 0, "Hidden");
    capture.end();
    TEST_ASSERT_EQUAL_STRING("", fullText(view).c_str());
}

void test_decoration_is_skipped_and_footer_is_keys_in_full_only() {
    static DrawnView view;
    TextCapture& capture = TextCapture::instance();
    capture.begin(&view);
    {
        TextCapture::Scope decoration(TextCapture::Mark::DECORATION);
        drawText(0, 0, "12:05 87%");
    }
    drawText(0, 20, "Volume 3");
    {
        TextCapture::Scope footer(TextCapture::Mark::FOOTER);
        drawText(0, 116, "[Y] OK [N] Back");
    }
    capture.end();
    TEST_ASSERT_EQUAL_STRING("Volume 3\nKeys: Y OK, N Back\n", fullText(view).c_str());
    TEST_ASSERT_EQUAL_STRING("Volume 3\n", fullText(view, DescribeDetail::FOCUS).c_str());
}

/** \brief Whether the line of \p len bytes at \p line is \p text. */
bool lineIs(const char* line, size_t len, const char* text) {
    return len == strlen(text) && strncmp(line, text, len) == 0;
}

LineAmendment amendCodeLines(const char* line, size_t len, const void*) {
    if (lineIs(line, len, "Code 123 456")) return {LineAmendment::Kind::SPELL, "123456", SPELL_GROUP_CODE};
    if (lineIs(line, len, "***")) return {LineAmendment::Kind::DROP};
    if (lineIs(line, len, "AB")) return {LineAmendment::Kind::REPLACE, "Account B"};
    return {};
}

/** \brief Drawn view whose own describe amends its captured lines. */
class AmendedView : public DrawnView {
public:
    void describe(IDescribeSink& sink, DescribeDetail detail) const override {
        describeCaptured(sink, detail, amendCodeLines, nullptr);
    }
};

void test_amendment_spells_drops_and_replaces_lines_in_order() {
    static AmendedView view;
    TextCapture& capture = TextCapture::instance();
    capture.begin(&view);
    drawText(0, 0, "AB");
    drawText(0, 20, "Code 123 456");
    drawText(0, 40, "***");
    drawText(0, 60, "Valid 20 s");
    capture.end();
    TEST_ASSERT_EQUAL_STRING("Account B\n1, 2, 3\n4, 5, 6\nValid 20 s\n", fullText(view).c_str());

    DescriptionRecorder recorder;
    view.describe(recorder, DescribeDetail::FULL);
    TEST_ASSERT_EQUAL_UINT(3, recorder.size());  // text, spelled, text
    TEST_ASSERT_EQUAL(DescriptionRecorder::Kind::SPELLED, recorder.at(1).kind);
    TEST_ASSERT_EQUAL_STRING("123456", recorder.at(1).text);
    TextDescribeSink sink(s_out, sizeof(s_out), DescribeDetail::FULL);
    recorder.replay(sink);
    TEST_ASSERT_EQUAL_STRING("Account B\n1, 2, 3\n4, 5, 6\nValid 20 s\n", s_out);
    recorder.clear();
    TEST_ASSERT_EQUAL_UINT(0, recorder.size());

    char json[kOut];
    cdc::core::JsonWriter w(json, sizeof(json));
    w.beginObject();
    JsonDescribeSink jsonSink(w);
    view.describe(jsonSink, DescribeDetail::FULL);
    jsonSink.finish();
    w.endObject();
    TEST_ASSERT_EQUAL_STRING(
        "{\"text\":\"Account B\\u000aValid 20 s\",\"spelled\":\"123456\"}", json);
}

/** \brief Spells the whole line. */
LineAmendment spellLine(const char*, size_t, const void*) {
    return {LineAmendment::Kind::SPELL, nullptr, SPELL_GROUP_CODE};
}

void test_amended_text_spells_a_value_under_its_label() {
    const char text[] = "Title: Mail\nPassword: Pa5!x\nURL: example.org";
    const LabeledValue password{text, "Password", "Pa5!x", SPELL_GROUP_PASSWORD};
    TextDescribeSink sink(s_out, sizeof(s_out), DescribeDetail::FULL);
    describeLines(sink, text, spellLabeledLine, &password);
    TEST_ASSERT_EQUAL_STRING("Title: Mail\nPassword\ncapital P, a, 5, symbol !\nx\nURL: example.org\n", s_out);

    const char broken[] = "Password: ab\ncd\nURL: x";
    const LabeledValue twoLines{broken, "Password", "ab\ncd", SPELL_GROUP_PASSWORD};
    TextDescribeSink brokenSink(s_out, sizeof(s_out), DescribeDetail::FULL);
    describeLines(brokenSink, broken, spellLabeledLine, &twoLines);
    TEST_ASSERT_EQUAL_STRING("Password\na, b, line break, c\nd\nURL: x\n", s_out);

    const ShownValue passkey{"123 456", "123456"};
    TextDescribeSink shownSink(s_out, sizeof(s_out), DescribeDetail::FULL);
    describeLines(shownSink, "Pair?\n123 456", spellShownLine, &passkey);
    TEST_ASSERT_EQUAL_STRING("Pair?\n1, 2, 3\n4, 5, 6\n", s_out);

    TextDescribeSink lineSink(s_out, sizeof(s_out), DescribeDetail::FULL);
    describeLines(lineSink, "123456\n789", spellLine, nullptr);
    TEST_ASSERT_EQUAL_STRING("1, 2, 3\n4, 5, 6\n7, 8, 9\n", s_out);
}

int main(int, char**) {
    UNITY_BEGIN();
    RUN_TEST(test_list_full_numbers_every_entry_and_marks_the_selection);
    RUN_TEST(test_list_focus_reads_the_entry_and_its_position);
    RUN_TEST(test_icon_alt_table_names_meaning_and_leaves_decoration_silent);
    RUN_TEST(test_list_item_alt_overrides_the_table);
    RUN_TEST(test_state_markers_read_as_words_but_spelled_text_stays);
    RUN_TEST(test_numbered_focus_reads_number_then_entry);
    RUN_TEST(test_date_and_time_have_their_role_word);
    RUN_TEST(test_footer_hints_read_as_keys);
    RUN_TEST(test_prefix_starts_the_first_line);
    RUN_TEST(test_view_text_becomes_terminal_safe_utf8);
    RUN_TEST(test_full_buffer_stops_and_stays_terminated);
    RUN_TEST(test_capture_joins_characters_in_reading_order);
    RUN_TEST(test_fill_erases_and_partial_render_keeps_the_rest);
    RUN_TEST(test_nothing_is_captured_off_target_or_from_secret_views);
    RUN_TEST(test_decoration_is_skipped_and_footer_is_keys_in_full_only);
    RUN_TEST(test_amendment_spells_drops_and_replaces_lines_in_order);
    RUN_TEST(test_amended_text_spells_a_value_under_its_label);
    return UNITY_END();
}
