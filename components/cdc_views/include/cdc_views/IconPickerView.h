#pragma once

#include "cdc_ui/IView.h"
#include "cdc_views/Icons.h"

#include <cstdint>

namespace cdc::ui {

/**
 * IconPickerView - Grid of the built-in icons (Icons.h)
 *
 * Shows the icons in picker order (iconPickerAt()): the bitmap icons, then
 * the CP437 glyphs, COLUMNS x ROWS per page. The footer names the selected
 * icon.
 *
 * Keys:
 *   4 / 6 = previous / next icon
 *   2 / 8 = icon above / below
 *   Y     = select (pops, then the select callback)
 *   N     = cancel (pops, then the cancel callback); long N as well
 */
class IconPickerView : public ViewBase {
public:
    static constexpr uint8_t COLUMNS = 14;
    static constexpr uint8_t ROWS = 5;
    static constexpr uint8_t PER_PAGE = COLUMNS * ROWS;

    /** \brief Icon chosen; the picker has popped itself. */
    using SelectCallback = void (*)(IconId icon, void* userData);
    /** \brief Picker left without a choice; the picker has popped itself. */
    using CancelCallback = void (*)(void* userData);

    /**
     * \brief Sets title and selection and clears the callbacks.
     * \param title CP437 title; the pointer is stored.
     * \param preselect Icon selected first; an invalid one selects the first icon.
     */
    void init(const char* title, IconId preselect);

    void setOnSelect(SelectCallback callback, void* userData = nullptr) {
        onSelect_ = callback;
        selectUserData_ = userData;
    }
    void setOnCancel(CancelCallback callback, void* userData = nullptr) {
        onCancel_ = callback;
        cancelUserData_ = userData;
    }

    IconId selected() const { return iconPickerAt(index_); }

    void render(bool partial) override;
    InputResult onKey(char key) override;
    InputResult onCancel() override;
    const char* getName() const override { return "IconPickerView"; }
    const char* getFooterHint() const override;
    void describe(IDescribeSink& sink, DescribeDetail detail) const override;
    bool capturesText() const override { return false; }

private:
    /** \brief Moves the selection by \p delta icons, clamped to the list. */
    void move(int delta);

    const char* title_ = nullptr;
    uint16_t index_ = 0;
    SelectCallback onSelect_ = nullptr;
    void* selectUserData_ = nullptr;
    CancelCallback onCancel_ = nullptr;
    void* cancelUserData_ = nullptr;
};

} // namespace cdc::ui
