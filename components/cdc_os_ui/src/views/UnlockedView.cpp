/**
 * \file
 * \brief Drawing of the unlocked screen; its input handling and state are
 *        inline in UnlockedView.h.
 */

#include "cdc_os_ui/views/UnlockedView.h"
#include "cdc_os_ui/views/LockScreenView.h"
#include "cdc_ui/I18n.h"
#include "cdc_views/Fonts.h"
#include "cdc_views/RenderHelpers.h"
#include "cdc_hal/IDisplay.h"

#include <goodisplay/gdey029T94.h>
#include <iterator>

namespace cdc::ui {

namespace {

// Text column right of the padlock; texts are centered in it.
constexpr int TEXT_LEFT = 66;
constexpr int TEXT_RIGHT_MARGIN = 5;
constexpr int TITLE_BASELINE_Y = 60;
constexpr int AUTO_LOCK_BASELINE_Y = 82;
constexpr int USB_BASELINE_Y = 100;

// Left edge of the padlock box, left of the text column.
constexpr int16_t PADLOCK_X = 8;
static_assert(PADLOCK_X + PadlockAnimation::WIDTH <= TEXT_LEFT, "padlock box must stay left of the text");

/** \brief Draws \p text centered in the text column in the largest fitting font. */
void drawInColumn(Gdey029T94* gfx, uint16_t width, const char* text, int baselineY,
                  const GFXfont* const* fonts, size_t count) {
    if (!text || !text[0]) return;
    const int columnW = width - TEXT_LEFT - TEXT_RIGHT_MARGIN;
    const GFXfont* font = render::pickFontThatFits(gfx, text, columnW, fonts, count, true);
    int16_t x1 = 0;
    int16_t y1 = 0;
    uint16_t w = 0;
    uint16_t h = 0;
    render::measureText(gfx, text, font, 0, 0, &x1, &y1, &w, &h);
    gfx->setCursor(TEXT_LEFT + (columnW - w) / 2, baselineY);
    render::drawText(gfx, text, font);
}

} // namespace

void UnlockedView::autoLockLine(char* out, size_t outSize) const {
    formatAutoLockLine(out, outSize, autoLockOff_, minutes_,
                       {tr("core.locks_in"), tr("core.locks_in_unit"), tr("core.auto_lock_off")});
}

void UnlockedView::render(bool partial) {
    (void)partial;
    hal::IDisplay* display = hal::getDisplayInstance();
    if (!display) return;
    auto* gfx = static_cast<Gdey029T94*>(display->getNativeHandle());
    if (!gfx) return;

    gfx->fillScreen(EPD_WHITE);
    if (statusBar_) statusBar_->renderStatusBar(gfx);
    if (animation_.running() && customFrames_) {
        animation_.draw(gfx, LockImage::SCREEN_X, LockImage::SCREEN_Y);
        LockScreenView::renderFooterHint(gfx, getFooterHint());
        return;
    }
    if (animation_.running()) {
        animation_.draw(gfx, PADLOCK_X, PadlockAnimation::SCREEN_Y);
    } else {
        PadlockAnimation::draw(gfx, PADLOCK_X, PadlockAnimation::SCREEN_Y, PadlockFrame::OPEN);
    }

    static const GFXfont* const TITLE_FONTS[] = {
        getGfxFont(FontId::Bold12pt),
        getGfxFont(FontId::Bold9pt),
        getGfxFont(FontId::Builtin),
    };
    static const GFXfont* const LINE_FONTS[] = {
        getGfxFont(FontId::Bold9pt),
        getGfxFont(FontId::Builtin),
    };
    const uint16_t width = display->getWidth();
    drawInColumn(gfx, width, tr("core.unlocked"), TITLE_BASELINE_Y, TITLE_FONTS,
                 std::size(TITLE_FONTS));
    char line[LINE_LEN];
    autoLockLine(line, sizeof(line));
    drawInColumn(gfx, width, line, AUTO_LOCK_BASELINE_Y, LINE_FONTS, std::size(LINE_FONTS));
    if (usbKeptUnlocked_) {
        drawInColumn(gfx, width, tr("core.usb_applets_unlocked"), USB_BASELINE_Y, LINE_FONTS,
                     std::size(LINE_FONTS));
    }

    LockScreenView::renderFooterHint(gfx, getFooterHint());
}

const char* UnlockedView::getFooterHint() const {
    return tr("core.hint_unlocked");
}

#if FEATURE_AGENT_DEBUG
void UnlockedView::describe(core::JsonWriter& w) const {
    IView::describe(w);
    w.key("title");
    w.strCp437(tr("core.unlocked"));
    char line[LINE_LEN];
    autoLockLine(line, sizeof(line));
    w.key("auto_lock");
    w.strCp437(line);
    w.key("usb_unlocked");
    w.boolean(usbKeptUnlocked_);
    w.key("padlock_animating");
    w.boolean(animation_.running());
}
#endif

} // namespace cdc::ui
