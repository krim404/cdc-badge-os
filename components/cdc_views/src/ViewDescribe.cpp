/**
 * \file ViewDescribe.cpp
 * \brief describe() overrides of the standard views.
 *
 * Each override reports what the view shows on screen. Entered PINs and
 * masked passwords are reported by length only; a revealed password is
 * spelled. A list entry reports what its icon says (itemAlt()), e.g. the
 * state of a checkbox entry, and its count bubble.
 */

#include "cdc_views/ColorPickerView.h"
#include "cdc_views/ConfirmView.h"
#include "cdc_views/ContextMenuView.h"
#include "cdc_views/DateInputView.h"
#include "cdc_views/IconPickerView.h"
#include "cdc_views/Icons.h"
#include "cdc_views/InfoView.h"
#include "cdc_views/ListView.h"
#include "cdc_views/MessageBox.h"
#include "cdc_views/PasswordT9View.h"
#include "cdc_views/PinEntryView.h"
#include "cdc_views/SliderView.h"
#include "cdc_views/T9InputView.h"
#include "cdc_views/TimeInputView.h"
#include "cdc_views/ToastView.h"
#include "cdc_core/Cp437.h"
#include "cdc_core/Raii.h"
#include "cdc_core/StringUtils.h"
#include "cdc_ui/I18n.h"
#include "cdc_ui/ListNav.h"
#include "mbedtls/platform_util.h"

#include <cstdio>

namespace cdc::ui {

/// Bytes of a formatted value line, terminator included.
static constexpr size_t VALUE_LINE_LEN = 96;

/**
 * \brief Spells UTF-8 secret text in password groups. The CP437 copy is made
 *        without allocating and wiped after use; a line break stays a unit,
 *        a character without a CP437 glyph is left out.
 */
static void spellSecret(IDescribeSink& sink, const char* utf8) {
    char cp437[T9InputView::MAX_TEXT_LEN + 1];
    core::cp437::fromUtf8(utf8, cp437, sizeof(cp437));
    sink.spelled(nullptr, cp437, SPELL_GROUP_PASSWORD, SpellMode::TEXT);
    mbedtls_platform_zeroize(cp437, sizeof(cp437));
}

void ListView::describe(IDescribeSink& sink, DescribeDetail detail) const {
    describeList(sink, detail);
    describeKeys(sink, detail);
}

void ListView::describeList(IDescribeSink& sink, DescribeDetail detail) const {
    cdc::core::RecursiveMutexGuard guard(editMutex_);
    const bool hasItems = items_ && itemCount_ > 0;
    const bool numbers = listNumbers();
    auto stateOf = [this, numbers](uint32_t i) {
        ItemState st;
        st.icon = items_[i].icon;
        st.iconDisabled = items_[i].iconDisabled;
        st.alt = itemAlt(items_[i]);
        st.count = items_[i].count;
        st.id = items_[i].id;
        st.visible = i >= scrollPos_ && i < static_cast<uint32_t>(scrollPos_) + visibleItems_;
        st.numbered = numbers;
        return st;
    };
    if (detail == DescribeDetail::FOCUS) {
        if (!hasItems) return;
        sink.focus(selection_, itemCount_);
        sink.item(selection_, items_[selection_].label, stateOf(selection_));
        return;
    }
    sink.title(title_);
    sink.role(DescribeRole::LIST);
    sink.focus(selection_, itemCount_);
    for (uint32_t i = 0; hasItems && i < itemCount_; ++i) {
        sink.item(static_cast<uint16_t>(i), items_[i].label, stateOf(i));
    }
    if (!hasItems) sink.text(emptyText_);
    sink.field("scroll", scrollPos_);
    sink.field("visible", visibleItems_);
}

void IconPickerView::describe(IDescribeSink& sink, DescribeDetail detail) const {
    char name[ICON_NAME_LEN];
    (void)iconName(selected(), name, sizeof(name));
    if (detail == DescribeDetail::FULL) {
        sink.title(title_);
        sink.role(DescribeRole::CUSTOM);
        sink.field("icon_id", static_cast<uint16_t>(selected()));
        sink.field("index", index_);
    }
    sink.value(name);
    describeKeys(sink, detail);
}

void T9InputView::describe(IDescribeSink& sink, DescribeDetail detail) const {
    if (detail == DescribeDetail::FULL) {
        sink.title(title_);
        sink.role(DescribeRole::INPUT);
        sink.field("len", len_);
        sink.field("max", maxLen_);
        sink.flag("pending", cursorActive_);
        sink.flag("keyboard", kbdMode_);
        sink.field("cursor", cursor_);
    }
    if (spelled_ && text_[0]) {
        spellSecret(sink, text_);
    } else {
        char shown[MAX_TEXT_LEN + 1];
        core::cp437::displaySafe(text_, shown, sizeof(shown));
        sink.value(shown[0] ? shown : tr("core.a11y_empty"));
        mbedtls_platform_zeroize(shown, sizeof(shown));
    }
    describeKeys(sink, detail);
}

void PasswordT9View::describe(IDescribeSink& sink, DescribeDetail detail) const {
    if (detail == DescribeDetail::FULL) {
        sink.title(title_);
        sink.role(DescribeRole::INPUT);
        sink.field("len", len_);
        sink.flag("revealed", revealed_);
    }
    if (revealed_) {
        spellSecret(sink, text_);
    } else {
        char line[VALUE_LINE_LEN];
        const unsigned chars = static_cast<unsigned>(core::utf8CharCount(text_, len_));
        snprintf(line, sizeof(line), tr(chars == 1 ? "core.a11y_char" : "core.a11y_chars"), chars);
        sink.value(line);
    }
    describeKeys(sink, detail);
}

void PinEntryView::describe(IDescribeSink& sink, DescribeDetail detail) const {
    char digits[VALUE_LINE_LEN];
    snprintf(digits, sizeof(digits), tr(length_ == 1 ? "core.a11y_digit" : "core.a11y_digits"),
             static_cast<unsigned>(length_));
    if (detail == DescribeDetail::FOCUS) {
        sink.value(digits);
        return;
    }
    sink.title(title_);
    sink.role(DescribeRole::PIN);
    sink.value(digits);
    char status[STATUS_LEN];
    sink.text(statusText(status, sizeof(status)));
    sink.field("digits", length_);
    sink.field("min", minLength_);
    sink.field("max", maxLength_);
    sink.field("attempts", attempts_);
    sink.flag("locked_out", lockedOut_);
    sink.field("block", static_cast<uint8_t>(block_));
    describeKeys(sink, detail);
}

/** \brief The list glyph whose meaning a severity icon shows; NONE for an icon without one. */
static IconId severityGlyph(bool error, bool warning) {
    if (error) return glyphIcon(GLYPH_ERROR);
    return warning ? glyphIcon(GLYPH_WARNING) : IconId::NONE;
}

/**
 * \brief Describes a dialog that wraps one message on screen: in FULL its
 *        role and what its severity icon says, then the message as the view
 *        holds it, so the lines it is wrapped into on screen do not split it.
 */
static void describeMessage(IDescribeSink& sink, DescribeDetail detail, DescribeRole role, IconId severity,
                            const char* message) {
    if (detail == DescribeDetail::FULL) {
        sink.role(role);
        sink.text(iconAlt(severity));
    }
    sink.text(message);
}

void ToastView::describe(IDescribeSink& sink, DescribeDetail detail) const {
    describeMessage(sink, detail, DescribeRole::NOTICE, severityGlyph(icon_ == Icon::ERROR, icon_ == Icon::ALERT),
                    message_);
    if (detail == DescribeDetail::FULL) {
        sink.flag("dismissible", dismissible_);
        sink.flag("expired", expired_);
    }
    describeKeys(sink, detail);
}

void ConfirmView::describe(IDescribeSink& sink, DescribeDetail detail) const {
    describeMessage(sink, detail, DescribeRole::CONFIRM,
                    severityGlyph(icon_ == Icon::ERROR, icon_ == Icon::WARNING), message_);
    describeKeys(sink, detail);
}

void MessageBox::describe(IDescribeSink& sink, DescribeDetail detail) const {
    describeMessage(sink, detail, DescribeRole::NOTICE,
                    severityGlyph(icon_ == MessageIcon::ERROR, icon_ == MessageIcon::WARNING), message_);
}

void InfoView::describe(IDescribeSink& sink, DescribeDetail detail) const {
    if (detail == DescribeDetail::FULL) {
        sink.title(titleBuf_);
        sink.role(DescribeRole::TEXT);
        sink.field("scroll", scrollLine_);
        sink.field("lines", totalLines_);
    }
    if (amendSource_) {
        describeLines(sink, amendSource_, amend_, amendCtx_);
    } else {
        sink.text(textBuf_ ? textBuf_.get() : nullptr);
    }
    describeKeys(sink, detail);
}

void ContextMenuView::describe(IDescribeSink& sink, DescribeDetail detail) const {
    if (detail == DescribeDetail::FOCUS) {
        if (itemCount_ == 0) return;
        ItemState st;
        st.numbered = listNumbers();
        sink.focus(selection_, itemCount_);
        sink.item(selection_, items_[selection_].label, st);
        return;
    }
    sink.title(title_);
    sink.role(DescribeRole::MENU);
    sink.focus(selection_, itemCount_);
    for (uint8_t i = 0; i < itemCount_; ++i) {
        sink.item(i, items_[i].label, ItemState{});
    }
    describeKeys(sink, detail);
}

/** \brief One field of a date or time entry. */
struct EntryField {
    const char* name;  ///< Debug field name.
    const char* key;   ///< I18n key of the spoken field with its value.
    unsigned value;
};

/**
 * \brief Describes a date or time entry: FULL reports title, role, the whole
 *        value and the current field with its value, FOCUS only the current
 *        field with its value.
 * \param whole The whole value as shown.
 */
template <size_t N>
static void describeFieldEntry(IDescribeSink& sink, DescribeDetail detail, const char* title, DescribeRole role,
                               const char* whole, const EntryField (&fields)[N], uint8_t current) {
    char line[VALUE_LINE_LEN];
    snprintf(line, sizeof(line), tr(fields[current].key), fields[current].value);
    if (detail == DescribeDetail::FOCUS) {
        sink.value(line);
        return;
    }
    sink.title(title);
    sink.role(role);
    sink.value(whole);
    sink.text(line);
    for (const EntryField& f : fields) sink.field(f.name, static_cast<int32_t>(f.value));
    sink.fieldStr("field", fields[current].name);
}

void DateInputView::describe(IDescribeSink& sink, DescribeDetail detail) const {
    const EntryField fields[] = {
        {"day", "core.a11y_day", day_}, {"month", "core.a11y_month", month_}, {"year", "core.a11y_year", year_}};
    char whole[VALUE_LINE_LEN];
    snprintf(whole, sizeof(whole), "%02u.%02u.%04u", fields[0].value, fields[1].value, fields[2].value);
    describeFieldEntry(sink, detail, title_, DescribeRole::DATE, whole, fields, static_cast<uint8_t>(currentField_));
    describeKeys(sink, detail);
}

void TimeInputView::describe(IDescribeSink& sink, DescribeDetail detail) const {
    const EntryField fields[] = {{"hour", "core.a11y_hour", hour_}, {"minute", "core.a11y_minute", minute_}};
    char whole[VALUE_LINE_LEN];
    snprintf(whole, sizeof(whole), "%02u:%02u", fields[0].value, fields[1].value);
    describeFieldEntry(sink, detail, title_, DescribeRole::TIME, whole, fields, static_cast<uint8_t>(currentField_));
    describeKeys(sink, detail);
}

void SliderView::describe(IDescribeSink& sink, DescribeDetail detail) const {
    if (detail == DescribeDetail::FULL) sink.role(DescribeRole::SLIDER);
    describeCaptured(sink, detail);
}

void ColorPickerView::describe(IDescribeSink& sink, DescribeDetail detail) const {
    uint8_t r = 0;
    uint8_t g = 0;
    uint8_t b = 0;
    currentColor(r, g, b);
    if (detail == DescribeDetail::FULL) {
        sink.role(DescribeRole::CUSTOM);
        sink.field("r", r);
        sink.field("g", g);
        sink.field("b", b);
        sink.field("brightness", value_);
        sink.field("x", cursorX_);
        sink.field("y", cursorY_);
    }
    char line[VALUE_LINE_LEN];
    snprintf(line, sizeof(line), tr("core.a11y_color"), static_cast<unsigned>(r),
             static_cast<unsigned>(g), static_cast<unsigned>(b), static_cast<unsigned>(value_));
    sink.value(line);
    describeKeys(sink, detail);
}

}  // namespace cdc::ui
