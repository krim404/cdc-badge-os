/**
 * \file
 * \brief Drawing of the ringing-alarm view; its input handling is inline in
 *        AlarmView.h.
 */

#include "cdc_os_ui/views/AlarmView.h"
#include "cdc_ui/I18n.h"
#include "cdc_views/Fonts.h"
#include "cdc_views/RenderHelpers.h"
#include "cdc_hal/IDisplay.h"

#include <goodisplay/gdey029T94.h>
#include <cstring>
#include <iterator>

namespace cdc::ui {

namespace {

constexpr int TITLE_Y = 5;
constexpr int TIME_BASELINE_Y = 72;
constexpr int LABEL_BASELINE_Y = 98;
constexpr int SIDE_MARGIN = 10;

/** \brief Draws \p text centered at \p baselineY in the largest fitting font. */
void drawCentered(Gdey029T94* gfx, uint16_t width, const char* text, int baselineY,
                  const GFXfont* const* fonts, size_t count) {
    if (!text[0]) return;
    const GFXfont* font =
        render::pickFontThatFits(gfx, text, width - 2 * SIDE_MARGIN, fonts, count, true);
    int16_t x1 = 0;
    int16_t y1 = 0;
    uint16_t w = 0;
    uint16_t h = 0;
    render::measureText(gfx, text, font, 0, 0, &x1, &y1, &w, &h);
    gfx->setCursor((width - w) / 2, baselineY);
    render::drawText(gfx, text, font);
}

} // namespace

void AlarmView::setAlarm(const char* hhmm, const char* label) {
    std::strncpy(time_, hhmm ? hhmm : "", TIME_LEN);
    time_[TIME_LEN] = '\0';
    std::strncpy(label_, label ? label : "", ALARM_LABEL_MAX);
    label_[ALARM_LABEL_MAX] = '\0';
    dirty_ = true;
}

void AlarmView::render(bool partial) {
    (void)partial;
    hal::IDisplay* display = hal::getDisplayInstance();
    if (!display) return;
    auto* gfx = static_cast<Gdey029T94*>(display->getNativeHandle());
    if (!gfx) return;

    const uint16_t width = display->getWidth();
    const uint16_t height = display->getHeight();

    gfx->fillScreen(EPD_WHITE);
    gfx->setFont(nullptr);
    gfx->setTextColor(EPD_BLACK);
    gfx->setTextSize(1);
    render::drawHeaderCentered(gfx, tr("core.alarm"), TITLE_Y, width);

    static const GFXfont* const TIME_FONTS[] = {getGfxFont(FontId::Bold24pt)};
    static const GFXfont* const LABEL_FONTS[] = {
        getGfxFont(FontId::Bold12pt),
        getGfxFont(FontId::Bold9pt),
        getGfxFont(FontId::Builtin),
    };
    drawCentered(gfx, width, time_, TIME_BASELINE_Y, TIME_FONTS, std::size(TIME_FONTS));
    drawCentered(gfx, width, label_, LABEL_BASELINE_Y, LABEL_FONTS, std::size(LABEL_FONTS));

    gfx->setFont(nullptr);
    render::drawFooterBar(gfx, width, height, nullptr, getFooterHint(), true);
}

const char* AlarmView::getFooterHint() const {
    return tr("core.hint_alarm");
}

} // namespace cdc::ui
