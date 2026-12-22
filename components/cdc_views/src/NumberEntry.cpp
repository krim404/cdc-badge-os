/**
 * \file NumberEntry.cpp
 * \brief The entry number typed on the keypad.
 */

#include "cdc_views/NumberEntry.h"
#include "cdc_ui/A11yAnnouncer.h"
#include "cdc_ui/I18n.h"

#include <cstdio>

namespace cdc::ui {

/// Bytes of the footer of a list in list navigation NUMBERS, terminator included.
static constexpr size_t FOOTER_LEN = 48;
/// Footer text of the list on top; one list renders at a time.
static char s_footer[FOOTER_LEN];

NumberEntry::Result NumberEntry::push(uint8_t digit, uint16_t count) {
    if (digit == 0 && typed_ == 0) return Result::PAGE;
    number_ = static_cast<uint16_t>(typed_ * 10u + digit);
    if (number_ > count) {
        rejected_ = true;
        A11yAnnouncer::instance().announce(footer());
        return Result::INVALID;
    }
    typed_ = number_ * 10u > count ? 0 : number_;
    return Result::SELECT;
}

void NumberEntry::onDigit(NumberedList& list, char key) {
    switch (push(static_cast<uint8_t>(key - '0'), list.entryCount())) {
        case Result::PAGE:
            page(list, true);
            break;
        case Result::SELECT: {
            const uint16_t index = static_cast<uint16_t>(number_ - 1);
            if (index == list.selectedEntry()) A11yAnnouncer::instance().repeatFocus();
            list.selectEntry(index);
            break;
        }
        case Result::INVALID:
            break;
    }
}

bool NumberEntry::onLongPress(NumberedList& list, char key) {
    if (longPressIsDigit(key)) {
        onDigit(list, key);
        return true;
    }
    if (key != '0') return false;
    page(list, false);
    return true;
}

bool NumberEntry::onKeyboard(NumberedList& list, const KeyboardEvent& ev) {
    using Kind = KeyboardEvent::Kind;
    if (ev.kind != Kind::UP && ev.kind != Kind::DOWN) return false;
    clear();
    const uint16_t count = list.entryCount();
    if (count == 0) return true;
    const uint16_t selection = list.selectedEntry();
    const uint32_t next = ev.kind == Kind::DOWN ? selection + 1u : selection + count - 1u;
    list.selectEntry(static_cast<uint16_t>(next % count));
    return true;
}

void NumberEntry::page(NumberedList& list, bool forward) {
    const uint16_t count = list.entryCount();
    if (count == 0) return;
    const uint8_t rows = list.visibleRows();
    const uint16_t selection = list.selectedEntry();
    const uint16_t first = forward ? nextPageStart(selection, count, rows) : previousPageStart(selection, count, rows);
    list.selectEntry(first);
    list.scrollTo(pageScroll(first, count, rows));
}

const char* NumberEntry::footer() const {
    if (rejected_) {
        snprintf(s_footer, sizeof(s_footer), tr("core.list_no_entry"), static_cast<unsigned>(number_));
    } else if (typed_ != 0) {
        snprintf(s_footer, sizeof(s_footer), tr("core.list_number_input"), static_cast<unsigned>(typed_));
    } else {
        return nullptr;
    }
    return s_footer;
}

}  // namespace cdc::ui
