/**
 * \file host_api_fs.cpp
 * \brief Sandboxed file storage for plugins on the plugins FAT partition.
 *
 * Each plugin gets a private directory `/vfat/data/<id>/` derived from the
 * active plugin's id. The plugin only ever passes a bare filename; the host
 * builds the full path and rejects anything that could escape the folder, so
 * cross-plugin and out-of-sandbox access is physically impossible. Gated on
 * the `vfat` capability. Writes are refused with HOST_ERR_NO_MEMORY once they
 * would exceed the per-plugin limits in StorageQuota.h. The file viewers
 * (host_fs_view*) show a view and follow the plugin UI rule: HOST_ERR_BUSY
 * unless the caller is the foreground plugin and the badge is unlocked. Both
 * Markdown viewers of the host API show through showPluginMarkdown, whose
 * links follow PluginLinkPolicy.h.
 */

#include "plugin_manager/host_api.h"
#include "plugin_manager/Plugin.h"
#include "plugin_manager/PluginLinkPolicy.h"
#include "plugin_manager/PluginStorage.h"
#include "plugin_manager/PluginUiState.h"
#include "plugin_manager/Raii.h"
#include "plugin_manager/StorageQuota.h"
#include "cdc_core/Raii.h"
#include "cdc_ui/I18n.h"
#include "cdc_ui/ViewStack.h"
#include "cdc_views/HtmlViewerHook.h"
#include "cdc_views/ImageView.h"
#include "cdc_views/MarkdownView.h"
#include "cdc_views/ToastView.h"
#include "host_markdown.h"
#include "host_str_conv.h"

#include <cstdint>
#include <cstdio>
#include <cstring>
#include <string>
#include <strings.h>
#include <sys/stat.h>
#include <dirent.h>

extern "C" void* plg_get_active_plugin(void);

namespace {

/// Resolve (and create) the active plugin's private data directory.
int resolveDir(std::string& out)
{
    auto* plugin = static_cast<cdc::plugin_manager::Plugin*>(plg_get_active_plugin());
    if (!plugin) return HOST_ERR_GENERIC;
    if (!plugin->manifest().capabilities.vfat) return HOST_ERR_NO_CAPABILITY;

    out = cdc::plugin_manager::PluginStorage::dataDir(plugin->id());
    mkdir(out.substr(0, out.rfind('/')).c_str(), 0755);  // the data folder of all plugins
    mkdir(out.c_str(), 0755);
    return HOST_OK;
}

/// Resolve a sandboxed full path for `name`. Capability is checked first.
int resolvePath(const char* name, std::string& out)
{
    std::string dir;
    int rc = resolveDir(dir);
    if (rc != HOST_OK) return rc;
    if (!cdc::plugin_manager::isSandboxName(name)) return HOST_ERR_INVALID_ARG;
    out = dir + "/" + name;
    return HOST_OK;
}

/// Shows the first ImageView::MAX_ENCODED_BYTES of the file at `path` in a
/// plugin-owned image view titled `title` (CP437).
/// \return HOST_OK, HOST_ERR_NOT_FOUND if the file cannot be opened,
///         HOST_ERR_NO_MEMORY, or HOST_ERR_BUSY if the view stack refused the view.
int showSandboxImage(const std::string& path, const char* title)
{
    auto f = cdc::core::openFile(path.c_str(), "rb");
    if (!f) return HOST_ERR_NOT_FOUND;
    constexpr size_t kMax = cdc::ui::ImageView::MAX_ENCODED_BYTES;
    auto buf = cdc::plugin_manager::psramAlloc<uint8_t>(kMax);
    if (!buf) return HOST_ERR_NO_MEMORY;
    const size_t len = std::fread(buf.get(), 1, kMax, f.get());
    return cdc::ui::showImage(title, buf.get(), len, true)
               ? HOST_OK : HOST_ERR_BUSY;
}

// Capabilities and folder of the plugin whose Markdown the shared view shows.
bool s_markdownHttp = false;
bool s_markdownVfat = false;
std::string s_markdownDir;

bool markdownLinkActive(bool image, const char* target)
{
    return cdc::plugin_manager::pluginLinkActive(image, target, s_markdownHttp, s_markdownVfat);
}

void openMarkdownLink(bool image, const char* target)
{
    if (!image) {
        if (auto open = cdc::ui::urlOpener()) open(target);
    } else if (showSandboxImage(s_markdownDir + "/" + target, target) != HOST_OK) {
        cdc::ui::showToastError(cdc::ui::tr("core.failed"));
    }
}

constexpr cdc::ui::MarkdownView::LinkRule kMarkdownLinkRule{markdownLinkActive, openMarkdownLink};

/// Quota bytes held by the files next to the sandboxed `path`, except the file
/// itself. An unreadable folder counts as full.
uint64_t usedByOthers(const std::string& path)
{
    const size_t slash = path.rfind('/');
    const std::string dir = path.substr(0, slash);
    const char* self = path.c_str() + slash + 1;
    DIR* d = opendir(dir.c_str());
    if (!d) return UINT64_MAX;
    uint64_t used = 0;
    for (struct dirent* e = readdir(d); e != nullptr; e = readdir(d)) {
        if (strcasecmp(e->d_name, self) == 0) continue;
        struct stat st;
        const std::string entry = dir + "/" + e->d_name;
        const uint64_t size = (stat(entry.c_str(), &st) == 0) ? static_cast<uint64_t>(st.st_size) : 0;
        used += cdc::plugin_manager::fileQuotaBytes(size);
    }
    closedir(d);
    return used;
}

}  // namespace

namespace cdc::plugin_manager {

bool showPluginMarkdown(const char* title, const std::string& body)
{
    auto* plugin = static_cast<Plugin*>(plg_get_active_plugin());
    std::string dir;
    const bool vfat = resolveDir(dir) == HOST_OK;
    {
        // The shown viewer reads these from its key handler.
        cdc::ui::ViewStack::Guard guard(cdc::ui::ViewStack::Guard::WAIT_FOREVER);
        s_markdownHttp = plugin && plugin->manifest().capabilities.http;
        s_markdownVfat = vfat;
        s_markdownDir = std::move(dir);
    }
    return cdc::ui::showMarkdown(title, body.c_str(), body.size(), true, &kMarkdownLinkRule) != nullptr;
}

}  // namespace cdc::plugin_manager

extern "C" {

int host_fs_write(const char* name, const uint8_t* data, size_t len)
{
    if (!data && len > 0) return HOST_ERR_INVALID_ARG;
    std::string path;
    int rc = resolvePath(name, path);
    if (rc != HOST_OK) return rc;
    if (!cdc::plugin_manager::fileWriteFits(usedByOthers(path), len)) return HOST_ERR_NO_MEMORY;

    auto f = cdc::core::openFile(path.c_str(), "wb");
    if (!f) return HOST_ERR_GENERIC;
    if (len > 0 && std::fwrite(data, 1, len, f.get()) != len) return HOST_ERR_GENERIC;
    return HOST_OK;
}

int host_fs_read(const char* name, uint8_t* buf, size_t* len)
{
    if (!buf || !len) return HOST_ERR_INVALID_ARG;
    std::string path;
    int rc = resolvePath(name, path);
    if (rc != HOST_OK) return rc;

    auto f = cdc::core::openFile(path.c_str(), "rb");
    if (!f) return HOST_ERR_NOT_FOUND;
    *len = std::fread(buf, 1, *len, f.get());
    return HOST_OK;
}

int host_fs_remove(const char* name)
{
    std::string path;
    int rc = resolvePath(name, path);
    if (rc != HOST_OK) return rc;
    return (std::remove(path.c_str()) == 0) ? HOST_OK : HOST_ERR_NOT_FOUND;
}

int host_fs_size(const char* name, size_t* out)
{
    if (!out) return HOST_ERR_INVALID_ARG;
    std::string path;
    int rc = resolvePath(name, path);
    if (rc != HOST_OK) return rc;

    struct stat st;
    if (stat(path.c_str(), &st) != 0) return HOST_ERR_NOT_FOUND;
    *out = static_cast<size_t>(st.st_size);
    return HOST_OK;
}

int host_fs_list(char* out, size_t* out_len)
{
    if (!out_len) return HOST_ERR_INVALID_ARG;
    std::string dir;
    int rc = resolveDir(dir);
    if (rc != HOST_OK) return rc;

    DIR* d = opendir(dir.c_str());
    if (!d) return HOST_ERR_NOT_FOUND;

    size_t written = 0;
    const size_t max = (out ? *out_len : 0);
    for (struct dirent* e = readdir(d); e != nullptr; e = readdir(d)) {
        if (e->d_name[0] == '.') continue;
        size_t need = std::strlen(e->d_name) + 1;
        if (out && (written + need) <= max) {
            std::memcpy(out + written, e->d_name, need - 1);
            out[written + need - 1] = '\n';
        }
        written += need;
    }
    closedir(d);
    *out_len = written;
    return HOST_OK;
}

int host_fs_view(const char* name)
{
    if (!cdc::plugin_manager::PluginUiState::callerMayUseUi()) return HOST_ERR_BUSY;
    std::string path;
    int rc = resolvePath(name, path);
    if (rc != HOST_OK) return rc;

    auto f = cdc::core::openFile(path.c_str(), "rb");
    if (!f) return HOST_ERR_NOT_FOUND;

    // Match the on-screen text viewer's capacity (InfoView buffer).
    constexpr size_t VIEW_MAX = 2048;
    std::string content;
    content.resize(VIEW_MAX);
    size_t n = std::fread(&content[0], 1, VIEW_MAX - 1, f.get());
    content.resize(n);
    // Files and filenames are UTF-8; host_ui_push_info converts to display.
    return host_ui_push_info(name, content.c_str());
}

int host_fs_view_image(const char* name)
{
    if (!cdc::plugin_manager::PluginUiState::callerMayUseUi()) return HOST_ERR_BUSY;
    std::string path;
    int rc = resolvePath(name, path);
    if (rc != HOST_OK) return rc;

    std::string title = cdc::plugin_manager::toDisplay(name);
    return showSandboxImage(path, title.c_str());
}

int host_fs_view_markdown(const char* name)
{
    if (!cdc::plugin_manager::PluginUiState::callerMayUseUi()) return HOST_ERR_BUSY;
    std::string path;
    int rc = resolvePath(name, path);
    if (rc != HOST_OK) return rc;

    auto f = cdc::core::openFile(path.c_str(), "rb");
    if (!f) return HOST_ERR_NOT_FOUND;

    constexpr size_t MD_MAX = cdc::ui::MarkdownView::MAX_SOURCE;
    std::string content;
    content.resize(MD_MAX);
    size_t n = std::fread(&content[0], 1, MD_MAX - 1, f.get());
    content.resize(n);

    std::string title = cdc::plugin_manager::toDisplay(name);
    return cdc::plugin_manager::showPluginMarkdown(title.c_str(), cdc::plugin_manager::toDisplay(content.c_str()))
               ? HOST_OK : HOST_ERR_BUSY;
}

}  // extern "C"
