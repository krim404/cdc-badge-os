#pragma once

#include "cdc_views/MarkdownView.h"

/**
 * \file BrowserPageView.h
 * \brief Page renderer: a MarkdownView with browser navigation keys.
 *
 * Keys: 2/8 scroll (inherited), 4/6 select the previous/next interactive element
 * (link, form checkbox, submit), Y activates it (follow / toggle / submit) or,
 * with nothing selected, opens the full links list. 3 = context menu, N (short)
 * = history back (or pop to bookmarks), N (long) = pop the page (to bookmarks).
 * The footer names the keys after the current URL, the selected link's target,
 * or the selected submit control's form target.
 *
 * Interactive elements come only from the browser: links are the kLinkStart
 * markers (the n-th marker is link n of the page's link table) and form
 * controls are the last formLines lines of the source. Page text that looks
 * like a checkbox or a submit control is not interactive.
 */

namespace cdc::browser {

class BrowserPageView : public cdc::ui::MarkdownView {
public:
    /// \brief Render a CP437 source as the current page and set the footer URL.
    /// \param formLines Number of form control lines at the end of \p src.
    void loadDoc(const char* title, const char* src, size_t len, const char* url, uint8_t formLines);

    cdc::ui::InputResult onKey(char key) override;
    cdc::ui::InputResult onCancel() override;  ///< Pops the page one level.
    const char* getFooterHint() const override;
    const char* getName() const override { return "BrowserPageView"; }

protected:
    void rebuildInteractive() override;  ///< Links + form checkboxes/submit, in document order.
    void activateSelected() override;    ///< Follow link / toggle checkbox / submit form.
    const char* footerContext() const override { return footer_; }  ///< URL or selected target.

private:
    void setFooterText(const char* text);  ///< Footer text; a URL as urlForLine() writes it beside the key hint.
    void setUrlFooter();              ///< Restore the footer to the page URL.
    void updateFooterForSelection();  ///< Footer shows the selected link's or form's target.

    char footer_[96] = {0};
    char url_[256] = {0};            ///< Current page URL (for footer + selection reset).
    uint8_t formLines_ = 0;          ///< Form control lines at the end of the page.
};

}  // namespace cdc::browser
