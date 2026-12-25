/**
 * \file host_markdown.h
 * \brief Internal: the Markdown viewer as the plugin host API shows it.
 */

#pragma once

#include <string>

namespace cdc::plugin_manager {

/**
 * \brief Shows Markdown for the calling plugin in a plugin-owned view.
 *
 * Links follow \ref pluginLinkActive for the caller's capabilities: URL links
 * open in the browser, image links open the named file of the plugin's own
 * folder in the image viewer; every other link is plain text.
 * \param title Header title (CP437), or nullptr.
 * \param body Markdown source (CP437).
 * \return false if the view stack refused the view.
 */
bool showPluginMarkdown(const char* title, const std::string& body);

}  // namespace cdc::plugin_manager
