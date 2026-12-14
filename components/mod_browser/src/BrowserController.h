#pragma once

#include "cdc_ui/IView.h"

#include <cstddef>

/**
 * \file BrowserController.h
 * \brief Coordinator hooks for the browser flow (entry, navigation, menus).
 *
 * Implemented in BrowserController.cpp over static view instances and PSRAM
 * working buffers. The page view (BrowserPageView) and the module call these.
 */

namespace cdc::browser {

/// \brief Build and return the browser home view (bookmarks + "Open webpage") and
///        start the captive-portal probe.
cdc::ui::IView* browserEntryView();

/// \brief Enter the browser and load \p url (registered as the cdc::ui URL opener).
/// \p url is UTF-8. Safe from any task: the request is started by the next
/// browserPoll(), after a running probe, and dropped while the badge is locked.
void browserOpenUrl(const char* url);

/// \brief Open the in-page links list (Y on a page).
void browserOpenLinks();

/// \brief Open the page context menu (3 on a page).
void browserOpenPageMenu();

/// \brief Navigate one step back in history.
/// \return true if the key is handled: it navigated, or a page is still loading.
bool browserHistoryBack();

/// \brief Number of links collected on the current page.
uint16_t browserLinkCount();

/// \brief Fill the CP437 label and target URL of link \p idx.
/// \return false if out of range or while a page loads.
bool browserLinkInfo(uint16_t idx, char* labelOut, size_t labelCap, char* hrefOut, size_t hrefCap);

/// \brief Fill the CP437 target URL of the current page's form.
/// \return false if the page has no form or while a page loads.
bool browserFormAction(char* out, size_t cap);

/// \brief Load the target of link \p idx (in-view selection follow).
void browserFollowLink(uint16_t idx);

/// \brief Set the checked state of the \p ordinal-th checkbox field of the current form.
void browserSetFormCheckbox(uint16_t ordinal, bool checked);

/// \brief Submit the current page's form: POST the urlencoded fields, or for a
///        GET form load the action URL with them as its query.
void browserSubmitForm();

/// \brief Cancel a running load and leave the browser, returning to the view it
///        was entered from (Tools menu or file explorer).
void exitBrowser();

/// \brief Poll the async fetch worker: completes a finished load, starts a
///        queued request and frees the working buffers once the browser is
///        closed. Call from the UI tick.
void browserPoll();

/// \brief Drop the running or finished fetch, its loading toast and a queued
///        request; a fetch still in progress stops at its next step and its
///        result is discarded.
void browserCancel();

/// \brief Render an in-memory HTML document (e.g. a local file) in a scrollable view.
/// \p title and \p html are UTF-8. Registered as the cdc::ui HTML viewer hook.
void browserShowLocalHtml(const char* title, const char* html, size_t len);

}  // namespace cdc::browser
