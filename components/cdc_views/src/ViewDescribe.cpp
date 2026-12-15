/**
 * \file ViewDescribe.cpp
 * \brief describe() overrides of the standard views (agent debug interface).
 *
 * Each override reports what the view shows on screen. Entered PINs and
 * masked passwords are reported by length only. A list item icon is its
 * CP437 glyph, e.g. the state of a checkbox entry.
 */

#include "cdc_views/ColorPickerView.h"
#include "cdc_views/ConfirmView.h"
#include "cdc_views/ContextMenuView.h"
#include "cdc_views/DateInputView.h"
#include "cdc_views/IconPickerView.h"
#include "cdc_views/InfoView.h"
#include "cdc_views/ListView.h"
#include "cdc_views/MessageBox.h"
#include "cdc_views/PasswordT9View.h"
#include "cdc_views/PinEntryView.h"
#include "cdc_views/SliderView.h"
#include "cdc_views/T9InputView.h"
#include "cdc_views/TimeInputView.h"
#include "cdc_views/ToastView.h"
#include "cdc_core/Raii.h"

namespace cdc::ui {

void ListView::describe(core::JsonWriter& w) const {
    cdc::core::RecursiveMutexGuard guard(editMutex_);
    IView::describe(w);
    describeList(w);
}

void ListView::describeList(core::JsonWriter& w) const {
    cdc::core::RecursiveMutexGuard guard(editMutex_);
    w.key("title");
    w.strCp437(title_);
    w.key("count");
    w.num(itemCount_);
    w.key("sel");
    w.num(selection_);
    w.key("scroll");
    w.num(scrollPos_);
    w.key("visible");
    w.num(visibleItems_);
    w.key("items");
    w.beginArray();
    for (uint32_t i = scrollPos_;
         items_ && i < itemCount_ && i < static_cast<uint32_t>(scrollPos_) + visibleItems_; ++i) {
        w.beginObject();
        w.key("label");
        w.strCp437(items_[i].label);
        if (items_[i].icon) {
            const char glyph[] = {static_cast<char>(items_[i].icon), '\0'};
            w.key("icon");
            w.strCp437(glyph);
        }
        if (items_[i].iconDisabled) {
            w.key("icon_disabled");
            w.boolean(true);
        }
        if (items_[i].id) {
            w.key("id");
            w.str(items_[i].id);
        }
        w.endObject();
    }
    w.endArray();
}

void IconPickerView::describe(core::JsonWriter& w) const {
    IView::describe(w);
    w.key("title");
    w.strCp437(title_);
    char name[ICON_NAME_LEN];
    (void)iconName(selected(), name, sizeof(name));
    w.key("icon");
    w.str(name);
    w.key("icon_id");
    w.num(static_cast<uint16_t>(selected()));
    w.key("index");
    w.num(index_);
}

void T9InputView::describe(core::JsonWriter& w) const {
    IView::describe(w);
    w.key("title");
    w.strCp437(title_);
    w.key("text");
    w.str(text_);
    w.key("len");
    w.num(len_);
    w.key("max");
    w.num(maxLen_);
    w.key("pending");
    w.boolean(cursorActive_);
    w.key("keyboard");
    w.boolean(kbdMode_);
    w.key("cursor");
    w.num(cursor_);
}

void PasswordT9View::describe(core::JsonWriter& w) const {
    IView::describe(w);
    w.key("title");
    w.strCp437(title_);
    w.key("len");
    w.num(len_);
    w.key("revealed");
    w.boolean(revealed_);
    if (revealed_) {
        w.key("text");
        w.str(text_);
    }
}

void PinEntryView::describe(core::JsonWriter& w) const {
    IView::describe(w);
    w.key("title");
    w.strCp437(title_);
    w.key("digits");
    w.num(length_);
    w.key("min");
    w.num(minLength_);
    w.key("max");
    w.num(maxLength_);
    w.key("attempts");
    w.num(attempts_);
    w.key("locked_out");
    w.boolean(lockedOut_);
    w.key("block");
    w.num(static_cast<uint8_t>(block_));
}

void ConfirmView::describe(core::JsonWriter& w) const {
    IView::describe(w);
    w.key("message");
    w.strCp437(message_);
}

void ToastView::describe(core::JsonWriter& w) const {
    IView::describe(w);
    w.key("message");
    w.strCp437(message_);
    w.key("dismissible");
    w.boolean(dismissible_);
    w.key("expired");
    w.boolean(expired_);
}

void MessageBox::describe(core::JsonWriter& w) const {
    IView::describe(w);
    w.key("message");
    w.strCp437(message_);
}

void InfoView::describe(core::JsonWriter& w) const {
    IView::describe(w);
    w.key("title");
    w.strCp437(titleBuf_);
    w.key("text");
    w.strCp437(textBuf_ ? textBuf_.get() : nullptr);
    w.key("scroll");
    w.num(scrollLine_);
    w.key("lines");
    w.num(totalLines_);
}

void ContextMenuView::describe(core::JsonWriter& w) const {
    IView::describe(w);
    w.key("title");
    w.strCp437(title_);
    w.key("count");
    w.num(itemCount_);
    w.key("sel");
    w.num(selection_);
    w.key("items");
    w.beginArray();
    for (uint8_t i = 0; i < itemCount_; ++i) {
        w.beginObject();
        w.key("label");
        w.strCp437(items_[i].label);
        w.endObject();
    }
    w.endArray();
}

void SliderView::describe(core::JsonWriter& w) const {
    IView::describe(w);
    w.key("title");
    w.strCp437(title_);
    w.key("value");
    w.num(value_);
    w.key("shown");
    w.num(static_cast<int32_t>(value_) + displayOffset_);
    w.key("min");
    w.num(minValue_);
    w.key("max");
    w.num(maxValue_);
    w.key("step");
    w.num(step_);
    w.key("unit");
    w.strCp437(unit_);
    if (value_ == 0 && zeroLabel_) {
        w.key("zero_label");
        w.strCp437(zeroLabel_);
    }
}

void DateInputView::describe(core::JsonWriter& w) const {
    static constexpr const char* kFieldNames[] = {"day", "month", "year"};
    IView::describe(w);
    w.key("title");
    w.strCp437(title_);
    w.key("day");
    w.num(day_);
    w.key("month");
    w.num(month_);
    w.key("year");
    w.num(year_);
    w.key("field");
    w.str(kFieldNames[static_cast<uint8_t>(currentField_)]);
}

void TimeInputView::describe(core::JsonWriter& w) const {
    static constexpr const char* kFieldNames[] = {"hour", "minute"};
    IView::describe(w);
    w.key("title");
    w.strCp437(title_);
    w.key("hour");
    w.num(hour_);
    w.key("minute");
    w.num(minute_);
    w.key("field");
    w.str(kFieldNames[static_cast<uint8_t>(currentField_)]);
}

void ColorPickerView::describe(core::JsonWriter& w) const {
    IView::describe(w);
    uint8_t r = 0;
    uint8_t g = 0;
    uint8_t b = 0;
    currentColor(r, g, b);
    w.key("r");
    w.num(r);
    w.key("g");
    w.num(g);
    w.key("b");
    w.num(b);
    w.key("brightness");
    w.num(value_);
    w.key("x");
    w.num(cursorX_);
    w.key("y");
    w.num(cursorY_);
}

}  // namespace cdc::ui
