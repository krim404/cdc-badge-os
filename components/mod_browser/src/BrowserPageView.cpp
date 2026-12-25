#include "BrowserPageView.h"

#include "BrowserController.h"
#include "BrowserExtractTypes.h"
#include "Url.h"

#include "cdc_ui/I18n.h"

#include <cstdio>
#include <cstring>

namespace cdc::browser {

using cdc::ui::InputResult;

namespace {

constexpr size_t kFooterChars = 48;  ///< Characters of the footer line in the built-in font.
constexpr size_t kFooterGap = 2;     ///< Spaces MarkdownView puts between the footer text and the hint.

}  // namespace

void BrowserPageView::setFooterText(const char* text)
{
    const size_t used = std::strlen(getFooterHint()) + kFooterGap;
    if (!urlForLine(text, kFooterChars > used ? kFooterChars - used : 0, footer_, sizeof(footer_))) {
        std::snprintf(footer_, sizeof(footer_), "%s", text);
    }
}

void BrowserPageView::setUrlFooter() { setFooterText(url_); }

void BrowserPageView::loadDoc(const char* title, const char* src, size_t len, const char* url,
                              uint8_t formLines)
{
    formLines_ = formLines;
    cdc::ui::MarkdownView::init(title, src, len);  // calls rebuildInteractive()
    std::strncpy(url_, url ? url : "", sizeof(url_) - 1);
    url_[sizeof(url_) - 1] = '\0';
    setUrlFooter();
}

void BrowserPageView::rebuildInteractive()
{
    clearInteract();
    const uint16_t rows = mdRowCount();
    const char* t = nullptr;
    uint16_t len = 0;
    bool first = false;
    uint32_t off = 0;

    // The form controls are the last formLines_ non-empty lines of the page.
    uint16_t formStart = rows;
    for (uint16_t seen = 0, i = rows; i > 0 && seen < formLines_; --i) {
        mdRowInfo(static_cast<uint16_t>(i - 1), t, len, first, off);
        if (first && len > 0) {
            ++seen;
            formStart = static_cast<uint16_t>(i - 1);
        }
    }

    // Links in document order, then the form's checkboxes (field order) and its submit.
    uint16_t linkOrd = 0;
    uint16_t checkOrd = 0;
    for (uint16_t i = 0; i < rows; ++i) {
        mdRowInfo(i, t, len, first, off);
        for (uint16_t j = 0; j < len; ++j) {
            if (t[j] == kLinkStart) addInteract(i, Interact::Link, linkOrd++, off + j);
        }
        if (i < formStart || !first || len < 3 || t[0] != '[' || t[2] != ']') continue;
        if (t[1] == '>') addInteract(i, Interact::Submit, 0, 0);
        else if (t[1] == ' ' || t[1] == 'x' || t[1] == 'X')
            addInteract(i, Interact::Check, checkOrd++, off + 1);
    }
}

void BrowserPageView::activateSelected()
{
    const InteractRef* it = selectedRef();
    if (!it) return;
    switch (it->kind) {
        case Interact::Link:
            browserFollowLink(it->id);
            break;
        case Interact::Check: {
            bool nowChecked = flipCheckChar(it->srcOff);
            browserSetFormCheckbox(it->id, nowChecked);
            markDirty();
            break;
        }
        case Interact::Submit:
            browserSubmitForm();
            break;
        case Interact::Image:  // browser pages register no image elements
            break;
    }
}

void BrowserPageView::updateFooterForSelection()
{
    const InteractRef* it = selectedRef();
    char target[kUrlCap] = {0};
    bool shown = false;
    if (it && it->kind == Interact::Link) {
        shown = browserLinkInfo(it->id, nullptr, 0, target, sizeof(target));
    } else if (it && it->kind == Interact::Submit) {
        shown = browserFormAction(target, sizeof(target));
    }
    if (shown) {
        setFooterText(target);
    } else {
        setUrlFooter();
    }
    markDirty();
}

InputResult BrowserPageView::onKey(char key)
{
    switch (key) {
        case '6':
            cycleInteractive(+1);
            updateFooterForSelection();
            return InputResult::CONSUMED;
        case '4':
            cycleInteractive(-1);
            updateFooterForSelection();
            return InputResult::CONSUMED;
        case 'Y':
            if (selectedRef()) activateSelected();
            else browserOpenLinks();  // nothing selected -> the full links list
            return InputResult::CONSUMED;
        case '3':
            browserOpenPageMenu();
            return InputResult::CONSUMED;
        case 'N':
            if (browserHistoryBack()) return InputResult::CONSUMED;
            return InputResult::REQUEST_POP;
        default:
            return cdc::ui::MarkdownView::onKey(key);  // 2/8 scroll etc.
    }
}

InputResult BrowserPageView::onCancel()
{
    return InputResult::REQUEST_POP;
}

const char* BrowserPageView::getFooterHint() const
{
    return cdc::ui::tr(selectedRef() ? "mod_browser.hint_selected" : "mod_browser.hint_page");
}

}  // namespace cdc::browser
