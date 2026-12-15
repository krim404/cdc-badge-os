/**
 * IconPickerView Implementation
 *
 * Grid of the built-in icons, COLUMNS x ROWS per page.
 */

#include "cdc_views/IconPickerView.h"
#include "cdc_views/KeyCodes.h"
#include "cdc_views/LayoutConstants.h"
#include "cdc_views/RenderHelpers.h"
#include "cdc_ui/I18n.h"
#include "cdc_ui/ViewStack.h"
#include "cdc_hal/IDisplay.h"
#include <goodisplay/gdey029T94.h>

#include <cstdio>

using cdc::ui::layout::FOOTER_HEIGHT;

namespace cdc::ui {

namespace {

/// Title row: text top and the rule below it.
constexpr int TITLE_X = 4;
constexpr int TITLE_Y = 1;
constexpr int TITLE_RULE_Y = 10;
/// Grid: cell pitch, first cell top, and the icon inset in a cell.
constexpr int CELL_PITCH = 20;
constexpr int GRID_Y = 11;
constexpr int ICON_INSET = (CELL_PITCH - ICON_SIZE) / 2;
/// Page counter ("2/4") right in the title row.
constexpr int PAGE_RIGHT_MARGIN = 4;
constexpr size_t FOOTER_LEN = 48;
constexpr size_t PAGE_LEN = 12;

/// Height of the 296x128 panel.
constexpr int PANEL_HEIGHT = 128;
static_assert(GRID_Y + IconPickerView::ROWS * CELL_PITCH <= PANEL_HEIGHT - FOOTER_HEIGHT,
              "grid must end above the footer");

} // namespace

void IconPickerView::init(const char* title, IconId preselect) {
    title_ = title;
    index_ = iconValid(preselect) ? iconPickerIndex(preselect) : 0;
    onSelect_ = nullptr;
    selectUserData_ = nullptr;
    onCancel_ = nullptr;
    cancelUserData_ = nullptr;
    dirty_ = true;
}

void IconPickerView::move(int delta) {
    const int last = static_cast<int>(iconPickerCount()) - 1;
    int next = static_cast<int>(index_) + delta;
    if (next < 0) next = 0;
    if (next > last) next = last;
    if (next == index_) return;
    index_ = static_cast<uint16_t>(next);
    dirty_ = true;
}

InputResult IconPickerView::onKey(char key) {
    switch (key) {
        case KEY_LEFT:  move(-1); return InputResult::CONSUMED;
        case KEY_RIGHT: move(1); return InputResult::CONSUMED;
        case KEY_UP:    move(-COLUMNS); return InputResult::CONSUMED;
        case KEY_DOWN:  move(COLUMNS); return InputResult::CONSUMED;
        case KEY_YES: {
            const IconId icon = selected();
            ViewStack::instance().pop();
            if (onSelect_) onSelect_(icon, selectUserData_);
            return InputResult::CONSUMED;
        }
        case KEY_NO:
            return onCancel();
        default:
            return InputResult::IGNORED;
    }
}

InputResult IconPickerView::onCancel() {
    ViewStack::instance().pop();
    if (onCancel_) onCancel_(cancelUserData_);
    return InputResult::CONSUMED;
}

const char* IconPickerView::getFooterHint() const {
    return tr("core.hint_ok_back");
}

void IconPickerView::render(bool partial) {
    (void)partial;
    hal::IDisplay* display = hal::getDisplayInstance();
    if (!display) return;
    auto* gfx = static_cast<Gdey029T94*>(display->getNativeHandle());
    if (!gfx) return;
    const uint16_t width = display->getWidth();
    const uint16_t height = display->getHeight();

    gfx->fillScreen(EPD_WHITE);
    gfx->setTextSize(1);
    gfx->setTextWrap(false);
    gfx->setTextColor(EPD_BLACK);

    const uint16_t count = iconPickerCount();
    const uint16_t pages = (count + PER_PAGE - 1) / PER_PAGE;
    const uint16_t page = index_ / PER_PAGE;
    char pageText[PAGE_LEN];
    std::snprintf(pageText, sizeof(pageText), "%u/%u", static_cast<unsigned>(page + 1),
                  static_cast<unsigned>(pages));
    int16_t x1 = 0;
    int16_t y1 = 0;
    uint16_t pw = 0;
    uint16_t ph = 0;
    gfx->getTextBounds(pageText, 0, 0, &x1, &y1, &pw, &ph);
    gfx->setCursor(TITLE_X, TITLE_Y);
    render::printTruncated(gfx, title_ ? title_ : "", width - TITLE_X - pw - 2 * PAGE_RIGHT_MARGIN);
    gfx->setCursor(width - PAGE_RIGHT_MARGIN - pw, TITLE_Y);
    gfx->print(pageText);
    gfx->drawFastHLine(0, TITLE_RULE_Y, width, EPD_BLACK);

    const int gridX = (width - COLUMNS * CELL_PITCH) / 2;
    const uint16_t first = page * PER_PAGE;
    for (uint16_t i = first; i < count && i < first + PER_PAGE; ++i) {
        const int cell = i - first;
        const int x = gridX + (cell % COLUMNS) * CELL_PITCH;
        const int y = GRID_Y + (cell / COLUMNS) * CELL_PITCH;
        const bool sel = i == index_;
        if (sel) gfx->fillRect(x, y, CELL_PITCH, CELL_PITCH, EPD_BLACK);
        drawIcon(gfx, x + ICON_INSET, y + ICON_INSET, iconPickerAt(i), sel ? EPD_WHITE : EPD_BLACK);
    }

    char name[ICON_NAME_LEN];
    (void)iconName(selected(), name, sizeof(name));
    char prefix[FOOTER_LEN];
    std::snprintf(prefix, sizeof(prefix), "%s  ", name);
    render::drawFooterBar(gfx, width, height, prefix, getFooterHint(), true);
    dirty_ = false;
}

} // namespace cdc::ui
