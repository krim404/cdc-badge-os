#pragma once

/**
 * \file NumberEntry.h
 * \brief The entry number typed on the keypad and the page keys of a list in
 *        list navigation NUMBERS (cdc_ui/ListNav.h).
 */

#include "cdc_ui/KeyboardInput.h"

#include <cstdint>

namespace cdc::ui {

/**
 * \brief A list that NumberEntry operates: its entries, numbered from 1, the
 *        selection and the scroll position. ListView and ContextMenuView
 *        implement it.
 */
class NumberedList {
public:
    virtual uint16_t entryCount() const = 0;
    virtual uint16_t selectedEntry() const = 0;
    /** \brief Selects entry \p index and scrolls it into view. */
    virtual void selectEntry(uint16_t index) = 0;
    /** \brief Rows the list shows at once: the entries of one page. */
    virtual uint8_t visibleRows() const = 0;
    /** \brief Shows the rows from entry \p first on. */
    virtual void scrollTo(uint16_t first) = 0;

protected:
    ~NumberedList() = default;
};

/**
 * \brief The entry number typed so far and the digit and page keys of a
 *        list in list navigation NUMBERS, shared by ListView and
 *        ContextMenuView.
 *
 * Entries are numbered from 1. There is no timeout: the number ends by
 * itself once no longer number fits the list (n * 10 > count), or on clear().
 */
class NumberEntry {
public:
    /**
     * \brief Handles digit key \p key ('0' to '9'): types the number and
     *        selects its entry, or with no number typed pages forward on 0.
     *        A digit that selects the entry already selected has its FOCUS
     *        announced again (A11yAnnouncer::repeatFocus()), since no
     *        description changes; an invalid number is announced and keeps
     *        the typed number.
     */
    void onDigit(NumberedList& list, char key);

    /**
     * \brief Handles a long press: a digit (longPressIsDigit()) as onDigit(),
     *        long 0 pages back.
     * \return Whether it took the key.
     */
    bool onLongPress(NumberedList& list, char key);

    /**
     * \brief Handles a key of an external keyboard: the up and down arrows
     *        select the entry before or after the selection, with wrap-around,
     *        and end the typed number. Its digit keys stay digits
     *        (keypadKeyFor()).
     * \return Whether it took the key.
     */
    bool onKeyboard(NumberedList& list, const KeyboardEvent& ev);

    /// Whether a number is being typed.
    bool active() const { return typed_ != 0; }

    /// Ends the typed number.
    void clear() { typed_ = 0; }

    /**
     * \brief Ends the footer report of an invalid number; called on every key.
     * \return Whether the footer changed.
     */
    bool dismiss() {
        const bool was = rejected_;
        rejected_ = false;
        return was;
    }

    /**
     * \brief Footer of the list: "No entry 13" after an invalid number, else
     *        the running input "No. 2_", else nullptr.
     * \return Text in a buffer shared by all lists, valid until the next call.
     */
    const char* footer() const;

    /**
     * \brief Whether a long press of \p key counts as its digit: every digit
     *        but 0 (page back), 3 (context menu) and 5 (repeat the screen).
     */
    static constexpr bool longPressIsDigit(char key) {
        return key >= '1' && key <= '9' && key != '3' && key != '5';
    }

private:
    /// What a digit did.
    enum class Result : uint8_t {
        PAGE,     ///< 0 with no number typed: the list pages forward.
        SELECT,   ///< The list selects entry number_ - 1.
        INVALID,  ///< No entry has number_; announced, the typed number stays.
    };

    /** \brief Adds digit \p digit (0 to 9) to the typed number of a list of \p count entries. */
    Result push(uint8_t digit, uint16_t count);

    /** \brief Selects the first entry of the next or previous page and shows that page. */
    static void page(NumberedList& list, bool forward);

    uint16_t typed_ = 0;
    uint16_t number_ = 0;  ///< Number of the last push() that selected or was invalid.
    bool rejected_ = false;
};

/**
 * \brief First entry of the page after the one holding \p selection; pages of
 *        \p page entries count from entry 0. After the last page: 0.
 */
constexpr uint16_t nextPageStart(uint16_t selection, uint16_t count, uint8_t page) {
    const uint32_t next = (selection / page + 1u) * page;
    return next < count ? static_cast<uint16_t>(next) : 0;
}

/**
 * \brief First entry of the page before the one holding \p selection. Before
 *        the first page: the last page.
 */
constexpr uint16_t previousPageStart(uint16_t selection, uint16_t count, uint8_t page) {
    const uint16_t start = static_cast<uint16_t>(selection / page * page);
    if (start >= page) return static_cast<uint16_t>(start - page);
    return count > 0 ? static_cast<uint16_t>((count - 1) / page * page) : 0;
}

/**
 * \brief Scroll position that shows the page starting at \p start with as
 *        many rows filled as the list has.
 */
constexpr uint16_t pageScroll(uint16_t start, uint16_t count, uint8_t page) {
    return count > page && start > count - page ? static_cast<uint16_t>(count - page) : start;
}

}  // namespace cdc::ui
