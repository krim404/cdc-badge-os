/**
 * \file DescribeSink.h
 * \brief Semantic description of a view: what IView::describe() reports and
 *        the sinks it reports to (text for speech output, JSON for the agent
 *        debug interface).
 *
 * Every string a view passes is CP437 display text, the encoding the panel
 * shows. A sink converts it for its output.
 */

#pragma once

#include <cstddef>
#include <cstdint>

namespace cdc::ui {

/** \brief What a view is. */
enum class DescribeRole : uint8_t {
    LIST,     ///< Scrollable list of entries.
    MENU,     ///< Context menu.
    TEXT,     ///< Text to read.
    CONFIRM,  ///< Question that the user answers with a key.
    NOTICE,   ///< Message that asks nothing (toast).
    INPUT,    ///< Text entry.
    DATE,     ///< Date entry.
    TIME,     ///< Time entry.
    PIN,      ///< PIN entry.
    SLIDER,   ///< Value chosen in a range.
    CUSTOM,   ///< Anything else.
};

/** \brief How much of a view describe() reports. */
enum class DescribeDetail : uint8_t {
    FULL,   ///< Everything the screen shows.
    FOCUS,  ///< Only what input changes: the focused entry, a value, a digit count.
            ///< Never a value that changes by itself over time, such as a countdown.
};

/** \brief How spelled() reads letters. */
enum class SpellMode : uint8_t {
    TEXT,  ///< Letters with their case: a password, a code.
    HEX,   ///< Hex digits without a case word: a fingerprint.
};

/// Separator of the parts of one spoken line: runs of drawn text, spelled
/// characters, key hints, an entry and its alt text.
inline constexpr char PART_SEPARATOR[] = ", ";

/// Characters per spelled group of a password.
inline constexpr uint8_t SPELL_GROUP_PASSWORD = 4;
/// Characters per spelled group of a six-digit code (TOTP, passkey), as shown: 3+3.
inline constexpr uint8_t SPELL_GROUP_CODE = 3;

/** \brief State of a list entry. */
struct ItemState {
    uint8_t icon = 0;           ///< CP437 glyph in front of the label, 0 for none.
    bool iconDisabled = false;  ///< The glyph is drawn crossed out.
    const char* alt = nullptr;  ///< What the icon says ("unread"), CP437; nullptr or "" for none.
    uint16_t count = 0;         ///< Count bubble of the entry, 0 for none.
    const char* id = nullptr;   ///< Stable menu action id, nullptr if none.
    bool visible = true;        ///< The entry is on screen.
    bool numbered = false;      ///< The entry is picked by its number (list navigation NUMBERS).
};

/** \brief What happens to one captured line in IView::describeCaptured(). */
struct LineAmendment {
    enum class Kind : uint8_t {
        KEEP,     ///< The line stays as drawn.
        DROP,     ///< The line is left out, e.g. masked or decorative text.
        SPELL,    ///< `text`, or the line when nullptr, goes out spelled in groups of `group`.
        REPLACE,  ///< `text` goes out in place of the line.
    };
    Kind kind = Kind::KEEP;
    const char* text = nullptr;  ///< CP437; must stay valid until describeCaptured() returns.
    uint8_t group = 0;
    const char* label = nullptr;  ///< SPELL: name of the value, CP437, or nullptr.
    SpellMode mode = SpellMode::TEXT;  ///< SPELL: how letters are read.
};

/**
 * \brief Decides on one captured line.
 * \param line The line as drawn, CP437, not terminated: it points into the
 *        text describeLines() reads.
 * \param len Bytes of \p line.
 * \param ctx Context passed to describeCaptured().
 */
using LineAmend = LineAmendment (*)(const char* line, size_t len, const void* ctx);

/** \brief A secret drawn as a line of its own, the context of spellShownLine(). */
struct ShownValue {
    const char* shown;  ///< The line as drawn, CP437.
    const char* value;  ///< CP437 characters to spell, nullptr for the drawn line itself.
};

/**
 * \brief Spells the line that equals ShownValue::shown in two groups, as a
 *        code is shown (3+3 for six digits).
 * \param ctx A ShownValue.
 */
LineAmendment spellShownLine(const char* line, size_t len, const void* ctx);

/** \brief A secret drawn as "<label>: <value>" in a text, the context of spellLabeledLine(). */
struct LabeledValue {
    const char* text;   ///< The text whose lines are amended.
    const char* label;  ///< CP437 label as drawn before ": ", also spoken before the value.
    const char* value;  ///< CP437 characters to spell.
    uint8_t group;      ///< Characters per spelled group.
    SpellMode mode = SpellMode::TEXT;
};

/**
 * \brief Spells LabeledValue::value at the line of LabeledValue::text that
 *        starts with its label and drops the lines that a line break in the
 *        value continues on.
 * \param ctx A LabeledValue.
 */
LineAmendment spellLabeledLine(const char* line, size_t len, const void* ctx);

class IDescribeSink;

/**
 * \brief Reports lines of text through \p amend, in order: kept and
 *        replaced lines go out joined as one text(), a spelled line as
 *        spelled(). The lines are joined in a buffer of the text capture,
 *        so with \p amend it reports nothing while the capture is off.
 * \param text CP437 lines separated by '\n' (core::forEachLine()).
 * \param amend Decides on each line, nullptr reports \p text as one text().
 * \param ctx Passed to \p amend.
 */
void describeLines(IDescribeSink& sink, const char* text, LineAmend amend, const void* ctx);

/**
 * \brief Receiver of a view description.
 *
 * A view reports in this order, each call optional: title(), role(),
 * focus(), item(), text(), value(), spelled(), keys(); the debug-only fields
 * at any point. The debug-only fields exist for the agent build
 * (FEATURE_AGENT_DEBUG) only; in every other build they compile to nothing.
 */
class IDescribeSink {
public:
    virtual ~IDescribeSink() = default;

    virtual void role(DescribeRole r) = 0;
    virtual void title(const char* s) = 0;
    /** \brief Body text or message; '\n' separates lines. */
    virtual void text(const char* s) = 0;
    /** \brief Position of the focused entry; comes before the entries. */
    virtual void focus(uint16_t index, uint16_t count) = 0;
    virtual void item(uint16_t index, const char* label, const ItemState& st) = 0;
    /** \brief Current value: slider, date, entered text, "3 digits". */
    virtual void value(const char* s) = 0;
    /**
     * \brief A secret or code that must be read one character at a time
     *        (TOTP code, password, passkey).
     * \param label Name of the value, or nullptr.
     * \param s The characters.
     * \param group Characters per group, 0 for one group.
     * \param mode How letters are read.
     */
    virtual void spelled(const char* label, const char* s, uint8_t group, SpellMode mode) = 0;
    /** \brief Footer hint with the keys of the view. */
    virtual void keys(const char* footerHint) = 0;

#if FEATURE_AGENT_DEBUG
    /** \brief Debug-only number; the text sink ignores it. */
    virtual void field(const char* key, int32_t v) = 0;
    /** \brief Debug-only flag; the text sink ignores it. */
    virtual void flag(const char* key, bool v) = 0;
    /** \brief Debug-only string; the text sink ignores it. */
    virtual void fieldStr(const char* key, const char* s) = 0;
#else
    void field(const char*, int32_t) {}
    void flag(const char*, bool) {}
    void fieldStr(const char*, const char*) {}
#endif
};

/** \brief Sink that ignores every call; a sink that takes only some parts overrides those. */
class NullDescribeSink : public IDescribeSink {
public:
    void role(DescribeRole) override {}
    void title(const char*) override {}
    void text(const char*) override {}
    void focus(uint16_t, uint16_t) override {}
    void item(uint16_t, const char*, const ItemState&) override {}
    void value(const char*) override {}
    void spelled(const char*, const char*, uint8_t, SpellMode) override {}
    void keys(const char*) override {}
#if FEATURE_AGENT_DEBUG
    void field(const char*, int32_t) override {}
    void flag(const char*, bool) override {}
    void fieldStr(const char*, const char*) override {}
#endif
};

}  // namespace cdc::ui
