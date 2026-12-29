/**
 * \file PluginSerialCommands.cpp
 * \brief Serial console commands for managing installed plugins:
 *        LIST, INFO, START, STOP, ENABLE, DISABLE, DELETE, CMD, UPLOAD,
 *        UPLOAD_AOT, UPLOAD_META, UPLOAD_LANG, ABORT, DEBUG, FEATURES,
 *        SHOP_SOURCE, SHOP_LIST, SHOP_INSTALL, and the LANG commands INFO,
 *        SET, RELOAD, SOURCE, CATALOG, DOWNLOAD.
 *
 * Upload uses a chunked protocol with CRC32 per chunk and ACK/NACK retries.
 * While an upload session is active, a byte interceptor takes all input of
 * the uploading transport until the announced size has arrived. The command
 * registry ends the upload when that transport's session ends or no byte
 * arrives for ICommandRegistry::BYTE_MODE_IDLE_LIMIT_MS.
 *
 *   > PLUGIN UPLOAD <id> <total_size> wasm|meta
 *   < READY
 *   > <chunk_idx> <crc32> <hex_bytes>
 *   < ACK <chunk_idx>      |   NACK <chunk_idx> <reason>
 *   ... repeat ...
 *   > END
 *   < OK <total_bytes>
 */

#include "plugin_manager/CmdReply.h"
#include "plugin_manager/PluginManager.h"
#include "plugin_manager/PluginStorage.h"
#include "plugin_manager/PluginInstall.h"
#include "plugin_manager/PluginShop.h"
#include "plugin_manager/LanguageDownload.h"
#include "plugin_manager/PluginManifest.h"
#include "serial_cmd/ICommandRegistry.h"
#include "serial_cmd/SubCommand.h"
#include "serial_cmd/Console.h"
#include "serial_cmd/SerialCmd.h"
#include "cdc_core/Raii.h"
#include "cdc_core/JsonWriter.h"
#include "cdc_core/Cp437.h"
#include "cdc_core/StringUtils.h"
#include "cdc_ui/I18n.h"
#include "cdc_views/ToastView.h"
#include "cdc_ui/LanguageCode.h"
#include "cdc_ui/ViewStack.h"
#include "cdc_log.h"
#include "esp_log.h"
#include "esp_heap_caps.h"

#include <algorithm>
#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <cstdint>
#include <string>
#include <sys/stat.h>

namespace cdc::plugin_manager {

static const char* TAG = "PLG_CMD";
static const char* CMD_MODULE = "plugin_manager";

namespace {

struct UploadSession {
    bool                 active = false;
    std::string          id;
    std::string          target_path;   // .wasm or .meta or .lang
    std::string          tmp_path;      // stagedPath(target_path)
    size_t               total_size = 0;
    size_t               received   = 0;
    uint32_t             expected_crc = 0;
    uint32_t             running_crc  = 0xffffffffu;
    PluginFileKind       kind = PluginFileKind::Wasm;  // meaningful only with an id
    bool                 write_failed = false;
    ::cdc::core::FilePtr fp;
};

static UploadSession s_upload{};

// A language reload waits for processLangReload() while a confirmation view
// is open.
std::atomic<bool> s_langReloadPending{false};

enum class LangReload : uint8_t { DONE, FAILED, DEFERRED };

// Main task: reloads the language overlays, which frees every translated
// string and closes the views that show one. While a confirmation view is
// open the reload stays pending instead.
LangReload reloadLang() {
    if (cdc::ui::ViewStack::instance().hasConfirmation()) {
        s_langReloadPending.store(true);
        return LangReload::DEFERRED;
    }
    s_langReloadPending.store(false);
    // The translation table changes only under the stack mutex.
    cdc::ui::ViewStack::Guard guard(cdc::ui::ViewStack::Guard::WAIT_FOREVER);
    return cdc::ui::I18n::instance().loadOverlay() ? LangReload::DONE : LangReload::FAILED;
}

// CRC-32 (IEEE 802.3) byte-wise update so we can checksum the stream as it
// arrives in the ISR/CDC callback, without buffering the entire payload.
static inline uint32_t crc32_update(uint32_t crc, uint8_t b) {
    crc ^= b;
    for (int i = 0; i < 8; ++i) {
        crc = (crc >> 1) ^ (0xedb88320u & -(crc & 1));
    }
    return crc;
}

// Longest PLUGIN CMD status line: "ERR handler -2147483648 truncated".
static constexpr size_t CMD_STATUS_LINE_MAX = 48;

void send(const char* line) {
    ::cdc::serial::Console::print(line);
    ::cdc::serial::Console::print("\r\n");
}
// Prints one formatted line. Control characters in it, from manifest or
// catalog text, become '?': no argument can break the line or reach the
// terminal as an escape sequence.
void sendf(const char* fmt, ...)
{
    char buf[256];
    char safe[sizeof(buf)];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(buf, sizeof(buf), fmt, ap);
    va_end(ap);
    ::cdc::core::copyTerminalSafe(buf, safe, sizeof(safe));
    send(safe);
}

// Longest line of a JSON list (PLUGIN LIST, PLUGIN SHOP_LIST, LANG CATALOG).
constexpr size_t JSON_LINE_MAX = 2048;

// Prints one element of a JSON list on its own line, safe for a terminal like sendf().
void sendJsonElement(const cdc::core::JsonWriter& w, bool last)
{
    auto safe = ::cdc::core::psramAlloc<char>(JSON_LINE_MAX);
    if (!safe) { send("ERR no_mem"); return; }
    ::cdc::core::copyTerminalSafe(w.c_str(), safe.get(), JSON_LINE_MAX);
    ::cdc::serial::Console::print("  ");
    ::cdc::serial::Console::print(safe.get());
    send(last ? "" : ",");
}

// 256-byte page-aligned write buffer for binary upload streaming.
// `s_byte_buffer_pos` is reset to 0 by abort_upload() and start_upload().
static uint8_t s_byte_buffer[256];
static size_t  s_byte_buffer_pos = 0;

// Drops the partial file and all upload state. Also the ByteModeEnded
// callback the command registry calls when it ends the upload.
void abort_upload()
{
    s_upload.fp.reset();
    if (!s_upload.tmp_path.empty()) std::remove(s_upload.tmp_path.c_str());
    s_upload = UploadSession{};
    s_byte_buffer_pos = 0;
    cdc::serial::getCommandRegistry().setByteInterceptor(nullptr);
}

// Reports the outcome of a plugin file upload; uploads without a plugin id
// (core language overlay, generic file) report nothing.
static void reportUpload(bool ok)
{
    if (s_upload.id.empty()) return;
    PluginManager::reportSettingsChange(PluginManager::instance().displayName(s_upload.id), ok);
}

// Byte-streaming finaliser - called after `total_size` payload bytes have
// been received. Verifies that every byte reached the partial file, the
// whole-stream CRC and, for a manifest, PluginManifest::parse() and
// CapabilityChecker::validate(), then moves the partial file over the target and clears all
// upload state. The target stays untouched unless the new file is complete.
static void finalize_upload()
{
    const bool closed = ::cdc::core::closeFile(s_upload.fp);
    if (s_upload.write_failed || !closed) {
        send("ERR write_failed");
        reportUpload(false);
        abort_upload();
        return;
    }

    if (s_upload.received != s_upload.total_size) {
        sendf("ERR size_mismatch %u/%u",
              static_cast<unsigned>(s_upload.received),
              static_cast<unsigned>(s_upload.total_size));
        reportUpload(false);
        abort_upload();
        return;
    }

    const uint32_t actual_crc = s_upload.running_crc ^ 0xffffffffu;
    if (actual_crc != s_upload.expected_crc) {
        sendf("ERR crc_mismatch got=%08X want=%08X",
              static_cast<unsigned>(actual_crc),
              static_cast<unsigned>(s_upload.expected_crc));
        reportUpload(false);
        abort_upload();
        return;
    }

    const bool plugin_file = !s_upload.id.empty();
    if (plugin_file && s_upload.kind == PluginFileKind::Meta) {
        PluginManifest manifest;
        std::string detail;
        const ManifestCheck check = checkStagedManifest(s_upload.tmp_path, s_upload.id, manifest, detail);
        if (check != ManifestCheck::Ok) {
            if (check == ManifestCheck::Invalid) send("ERR manifest_invalid");
            else sendf("ERR manifest_rejected %s", detail.c_str());
            reportUpload(false);
            abort_upload();
            return;
        }
    }

    const bool committed = plugin_file
        ? commitPluginFile(s_upload.id, s_upload.kind, s_upload.tmp_path)
        : ::cdc::core::commitFile(s_upload.tmp_path.c_str(), s_upload.target_path.c_str());
    if (!committed) {
        send("ERR rename_failed");
        reportUpload(false);
        abort_upload();
        return;
    }

    sendf("OK %u", static_cast<unsigned>(s_upload.total_size));
    reportUpload(true);

    s_upload = UploadSession{};
}

// Byte interceptor: receives every byte from the serial CDC stream while the
// upload session is active. Buffers in 256-byte page-aligned blocks before
// calling fwrite() to keep filesystem syscalls cheap on FAT.

static inline void flush_byte_buffer()
{
    if (s_byte_buffer_pos == 0) return;
    if (!s_upload.fp ||
        std::fwrite(s_byte_buffer, 1, s_byte_buffer_pos, s_upload.fp.get()) != s_byte_buffer_pos) {
        s_upload.write_failed = true;
    }
    s_byte_buffer_pos = 0;
}

extern "C" void upload_byte(uint8_t b)
{
    if (!s_upload.active) return;

    // Keep the auth session alive without forcing the host to send periodic
    // commands.
    cdc::serial::SerialCmd::touchAuthSession();

    s_byte_buffer[s_byte_buffer_pos++] = b;
    s_upload.running_crc = crc32_update(s_upload.running_crc, b);
    s_upload.received++;

    if (s_byte_buffer_pos >= sizeof(s_byte_buffer)) {
        flush_byte_buffer();
    }

    if (s_upload.received >= s_upload.total_size) {
        flush_byte_buffer();
        cdc::serial::getCommandRegistry().setByteInterceptor(nullptr);
        finalize_upload();
    }
}

void cmdList(const char*)
{
    auto ids = PluginManager::instance().listInstalledIds();
    auto line = ::cdc::core::psramAlloc<char>(JSON_LINE_MAX);
    if (!line) { send("ERR no_mem"); return; }
    send("[");
    for (size_t i = 0; i < ids.size(); ++i) {
        std::string name = ids[i];
        std::string version;
        if (auto mf = PluginManager::instance().getManifest(ids[i])) {
            version = mf->version;
            auto it = mf->i18n_meta.find("name");
            if (it != mf->i18n_meta.end() && !it->second.by_lang.empty()) {
                auto by = it->second.by_lang.find(mf->default_language);
                if (by != it->second.by_lang.end()) name = by->second;
                else                                name = it->second.by_lang.begin()->second;
            }
        }
        // An entry whose manifest texts do not fit goes without them.
        cdc::core::JsonWriter w(line.get(), JSON_LINE_MAX);
        for (const bool texts : {true, false}) {
            w = cdc::core::JsonWriter(line.get(), JSON_LINE_MAX);
            w.beginObject();
            w.key("id");       w.str(ids[i].c_str());
            w.key("name");     w.str(texts ? name.c_str() : ids[i].c_str());
            w.key("version");  w.str(texts ? version.c_str() : "");
            w.key("disabled"); w.boolean(PluginManager::instance().isPluginDisabled(ids[i]));
            w.endObject();
            if (!w.overflowed()) break;
        }
        sendJsonElement(w, i + 1 == ids.size());
    }
    send("]");
}

// Plugin ids become file names under the system folder.
bool validPluginId(const char* id)
{
    return isValidPluginId(id);
}

std::string joinNames(const std::vector<std::string>& names)
{
    std::string s;
    for (const auto& n : names) { if (!s.empty()) s += ','; s += n; }
    return s;
}

void cmdInfo(const char* args)
{
    if (!args || !*args) { send("ERR missing_id"); return; }
    if (!validPluginId(args)) { send("ERR invalid_id"); return; }
    std::string id = args;
    auto mf = PluginManager::instance().getManifest(id);
    if (!mf) { send("ERR not_found"); return; }
    sendf("id:           %s", mf->id.c_str());
    sendf("version:      %s", mf->version.c_str());
    sendf("author:       %s", mf->author.c_str());
    sendf("api_level:    %s", mf->host_api_level_min.c_str());
    sendf("linear_kb:    %u", static_cast<unsigned>(mf->linear_memory_kb));
    sendf("disabled:     %s",
          PluginManager::instance().isPluginDisabled(id) ? "yes" : "no");
    sendf("confirmed:    %s", PluginStorage::isConfirmed(id) ? "yes" : "no");

    const auto& c = mf->capabilities;

    const std::string caps = requestedCapabilityNames(c);
    sendf("caps:         %s", caps.empty() ? "-" : caps.c_str());

    auto joinPins = [](const std::vector<uint8_t>& v) {
        std::string s;
        char num[8];
        for (uint8_t p : v) {
            if (!s.empty()) s += ',';
            snprintf(num, sizeof(num), "%u", static_cast<unsigned>(p));
            s += num;
        }
        return s;
    };

    // Concrete resource requests (printed only when present).
    if (!c.gpio_pins.empty())         sendf("gpio_pins:    %s", joinPins(c.gpio_pins).c_str());
    if (!c.pwm_pins.empty())          sendf("pwm_pins:     %s", joinPins(c.pwm_pins).c_str());
    if (!c.adc_pins.empty())          sendf("adc_pins:     %s", joinPins(c.adc_pins).c_str());
    if (!c.i2c_bus.empty())           sendf("i2c_bus:      %s", joinPins(c.i2c_bus).c_str());
    if (!c.rmem.empty())              sendf("rmem:         %s", joinNames(c.rmem).c_str());
    if (!c.ecc.empty())               sendf("ecc:          %s", joinNames(c.ecc).c_str());
    if (!c.ble_service_uuids.empty()) sendf("ble_uuids:    %s", joinNames(c.ble_service_uuids).c_str());
    if (!c.nvs_namespace.empty())     sendf("nvs_ns:       %s", c.nvs_namespace.c_str());
    if (!c.provides.empty())          sendf("provides:     %s", joinNames(c.provides).c_str());

    if (c.uart_trigger) {
        sendf("uart_trigger: rx=%u baud=%lu %s", static_cast<unsigned>(c.uart_trigger->rx_pin),
              static_cast<unsigned long>(c.uart_trigger->baud),
              PluginStorage::triggerEnabled(id) ? "on" : "off");
    }

    if (c.gpio_trigger) {
        sendf("gpio_trigger: pin=%u %s debounce=%u %s", static_cast<unsigned>(c.gpio_trigger->pin),
              c.gpio_trigger->rising ? "rising" : "falling", static_cast<unsigned>(c.gpio_trigger->debounce_ms),
              PluginStorage::triggerEnabled(id) ? "on" : "off");
    }

    // Prerequisites: name + on-fail policy.
    sendf("prereqs:      %u", static_cast<unsigned>(mf->prerequisites.size()));
    for (const auto& p : mf->prerequisites) {
        if (p.on_fail.empty()) {
            sendf("  - %s", p.name.c_str());
        } else {
            sendf("  - %s (on_fail=%s)", p.name.c_str(), p.on_fail.c_str());
        }
    }
}

void cmdDelete(const char* args)
{
    if (!args || !*args) { send("ERR missing_id"); return; }
    if (!validPluginId(args)) { send("ERR invalid_id"); return; }
    std::string id = args;
    send(PluginManager::instance().uninstallPlugin(id) ? "OK" : "ERR delete_failed");
}

void cmdDisable(const char* args)
{
    if (!args || !*args) { send("ERR missing_id"); return; }
    if (!validPluginId(args)) { send("ERR invalid_id"); return; }
    if (!PluginManager::instance().setPluginDisabled(args, true)) {
        send("ERR not_found");
        return;
    }
    sendf("OK disabled %s", args);
}

void cmdEnable(const char* args)
{
    if (!args || !*args) { send("ERR missing_id"); return; }
    if (!validPluginId(args)) { send("ERR invalid_id"); return; }
    if (!PluginManager::instance().setPluginDisabled(args, false)) {
        send("ERR not_found");
        return;
    }
    sendf("OK enabled %s", args);
}

void cmdStart(const char* args)
{
    if (!args || !*args) { send("ERR missing_id"); return; }
    if (!validPluginId(args)) { send("ERR invalid_id"); return; }
    auto res = PluginManager::instance().startPlugin(args);
    if (res == StartResult::Ok) {
        sendf("OK started %s", args);
    } else if (res == StartResult::PluginDisabled) {
        sendf("ERR disabled %s", args);
    } else if (res == StartResult::PermissionsUnconfirmed) {
        sendf("ERR unconfirmed %s", args);
    } else {
        sendf("ERR start %d %s", static_cast<int>(res), args);
    }
}

void cmdStop(const char*)
{
    if (PluginManager::instance().stopActivePlugin()) send("OK");
    else send("ERR no_active_plugin");
}

void cmdCmd(const char* args)
{
    if (!args || !*args) { send("ERR missing_id"); return; }

    char id_buf[64] = {0};
    int  consumed = 0;
    std::sscanf(args, "%63s%n", id_buf, &consumed);
    if (id_buf[0] == '\0') { send("ERR missing_id"); return; }
    if (!validPluginId(id_buf)) { send("ERR invalid_id"); return; }

    const char* cmd = args + consumed;
    while (*cmd == ' ') ++cmd;
    std::string id = id_buf;

    if (PluginManager::instance().isPluginDisabled(id)) {
        sendf("ERR disabled %s", id.c_str());
        return;
    }

    auto reply_buf = ::cdc::core::psramAlloc<char>(CMD_REPLY_MAX);
    if (!reply_buf) { send("ERR no_mem"); return; }
    CmdReply reply(reply_buf.get(), CMD_REPLY_MAX);

    // A plugin that is not loaded runs headless for this command only.
    const StartResult res = PluginManager::instance().loadForCommand(id);
    if (res == StartResult::PluginDisabled) {
        sendf("ERR disabled %s", id.c_str());
        return;
    }
    if (res == StartResult::PermissionsUnconfirmed) {
        sendf("ERR unconfirmed %s", id.c_str());
        return;
    }
    if (res != StartResult::Ok && res != StartResult::PluginAlreadyRunning) {
        sendf("ERR start %d %s", static_cast<int>(res), id.c_str());
        return;
    }
    const bool started_here = res == StartResult::Ok;

    // The shell line is CP437, plugins take UTF-8.
    const std::string utf8 = ::cdc::core::cp437::toUtf8(cmd);
    const CmdResult result = PluginManager::instance().dispatchCmd(id, utf8.c_str(), utf8.size(), reply);
    reply.forEachLine([](const char* line, size_t len) {
        ::cdc::serial::Console::printf("%s%.*s\r\n", CMD_REPLY_LINE_PREFIX,
                                       static_cast<int>(len), line);
    });
    char status[CMD_STATUS_LINE_MAX];
    formatCmdStatus(result, reply.truncated(), status, sizeof(status));
    send(status);

    // Only release what this command loaded; a plugin already running stays
    // running, and one that asked to stay resident keeps its queued work.
    if (started_here) (void)PluginManager::instance().releaseCommandLoad(id);
}

// Shared by every upload path (plugin wasm/meta/lang, core lang overlay,
// generic file): the caller fills s_upload.target_path, the id and the
// kind, then this checks the target and the free space, opens the .partial
// temp, resets the byte counters, installs the streaming interceptor and
// answers READY. It is all one vFAT file write.
void arm_upload(uint32_t crc)
{
    // The host is the sole writer while it holds the volume over USB MSC.
    if (PluginStorage::hostActive()) { send("ERR msc_active"); return; }

    struct stat st;
    if (stat(s_upload.target_path.c_str(), &st) == 0 && S_ISDIR(st.st_mode)) {
        send("ERR target_is_dir");
        return;
    }
    if (!hasRoomFor(s_upload.total_size)) {
        send("ERR no_space");
        return;
    }

    s_upload.received     = 0;
    s_upload.write_failed = false;
    s_upload.running_crc  = 0xffffffffu;
    s_upload.expected_crc = crc;
    s_upload.tmp_path     = stagedPath(s_upload.target_path);
    s_upload.fp = ::cdc::core::openFile(s_upload.tmp_path.c_str(), "wb");
    if (!s_upload.fp) { send("ERR cannot_open"); return; }
    s_byte_buffer_pos = 0;
    s_upload.active = true;
    cdc::serial::getCommandRegistry().setByteInterceptor(upload_byte, abort_upload, s_upload.total_size);
    send("READY");
}

// Parses "<id> <total_size> <crc32_hex>". Derives the target path from the
// kind, then arms the shared upload.
void start_upload(const char* args, PluginFileKind kind)
{
    if (s_upload.active) { send("ERR upload_in_progress"); return; }

    char id_buf[64] = {0};
    unsigned long total_size = 0;
    unsigned long crc_arg = 0;
    int parsed = std::sscanf(args, "%63s %lu %lx", id_buf, &total_size, &crc_arg);
    if (parsed < 2 || total_size == 0) {
        send("ERR usage:_PLUGIN_UPLOAD_<id>_<size>_<crc32_hex>");
        return;
    }
    if (!validPluginId(id_buf)) { send("ERR invalid_id"); return; }

    s_upload.id       = id_buf;
    s_upload.total_size = static_cast<size_t>(total_size);
    s_upload.kind     = kind;
    s_upload.target_path = pluginFilePath(s_upload.id, kind);

    arm_upload(static_cast<uint32_t>(crc_arg));
}

void cmdUpload    (const char* args) { start_upload(args, PluginFileKind::Wasm); }
void cmdUploadAot (const char* args) { start_upload(args, PluginFileKind::Aot);  }
void cmdUploadMeta(const char* args) { start_upload(args, PluginFileKind::Meta); }
void cmdUploadLang(const char* args) { start_upload(args, PluginFileKind::Lang); }

void cmdAbort(const char*)
{
    if (!s_upload.active) { send("OK no_upload"); return; }
    abort_upload();
    send("ABORTED");
}

void cmdDebug(const char*)
{
    static bool s_debug_enabled = false;
    s_debug_enabled = !s_debug_enabled;
    auto level = s_debug_enabled ? ESP_LOG_DEBUG : ESP_LOG_INFO;
    static const char* const PLUGIN_TAGS[] = {
        "PLG_CMD", "PLG_MGR", "PLG_STO", "PLG_UI", "PLG_PRE", "PLG_MAN",
        "PLUGIN", "GPIO_CMD", "WamrImports",
    };
    for (auto* t : PLUGIN_TAGS) esp_log_level_set(t, level);
    esp_log_level_set("host_*", level);

    if (!s_debug_enabled) {
        send("OK plugin debug DISABLED");
        return;
    }

    sendf("OK plugin debug ENABLED");
    auto& pm = PluginManager::instance();
    sendf("--- plugin status ---");
    sendf("active_plugin:    %s",
          pm.hasActivePlugin() ? pm.activePluginId().c_str() : "(none)");
    sendf("installed_count:  %u",
          static_cast<unsigned>(pm.listInstalledIds().size()));
    sendf("psram_free:       %u KB",
          static_cast<unsigned>(heap_caps_get_free_size(MALLOC_CAP_SPIRAM) / 1024));
    sendf("internal_free:    %u KB",
          static_cast<unsigned>(heap_caps_get_free_size(MALLOC_CAP_INTERNAL) / 1024));
    sendf("upload_active:    %s", s_upload.active ? "yes" : "no");
}

void cmdLangInfo(const char*)
{
    auto& i18n = cdc::ui::I18n::instance();
    sendf("lang:    %s", i18n.getLanguageCode().c_str());
    sendf("dir:     %s", cdc::ui::I18n::OVERLAY_DIR);
    sendf("avail:   %u", static_cast<unsigned>(i18n.availableOverlayLanguages().size()));
    for (const auto& c : i18n.availableOverlayLanguages()) {
        sendf("  - %s", c.code.c_str());
    }
}

/**
 * \brief LANG SET <code> - switches the UI language like Settings > Language:
 *        "en" or a code that LANG INFO lists. Switching closes every open view
 *        that shows text, so it is refused while a confirmation is open.
 */
void cmdLangSet(const char* args)
{
    auto& i18n = cdc::ui::I18n::instance();
    const auto& avail = i18n.availableOverlayLanguages();
    const bool known = std::strcmp(args, "en") == 0 ||
                       std::any_of(avail.begin(), avail.end(),
                                   [args](const auto& lang) { return lang.code == args; });
    if (!known) { send("ERR unknown_language"); return; }
    if (cdc::ui::ViewStack::instance().hasConfirmation()) { send("ERR confirmation_open"); return; }
    bool set = false;
    {
        // The translation table changes only under the stack mutex.
        cdc::ui::ViewStack::Guard guard(cdc::ui::ViewStack::Guard::WAIT_FOREVER);
        set = i18n.setLanguageCode(args);
    }
    if (!set) { send("ERR failed"); return; }
    PluginManager::instance().reloadActiveLangOverlay();
    send("OK");
}

void cmdLangReload(const char*)
{
    switch (reloadLang()) {
        case LangReload::DONE:     send("OK"); break;
        case LangReload::FAILED:   send("ERR reload_failed"); break;
        case LangReload::DEFERRED: send("OK deferred"); break;
    }
}

void cmdFeatures(const char*)
{
    auto& mgr = PluginManager::instance();
    size_t count = 0;
    for (const auto& id : mgr.listInstalledIds()) {
        auto mf = mgr.getManifest(id);
        if (!mf) continue;
        for (const auto& feat : mf->capabilities.provides) {
            sendf("%s %s%s%s", feat.c_str(), id.c_str(),
                  mgr.isPluginDisabled(id) ? " [disabled]" : "",
                  mgr.isLoaded(id) ? " [loaded]" : "");
            ++count;
        }
    }
    if (count == 0) send("(no features provided by installed plugins)");
}

// Progress lines of a shop download: one per this share of a file, in percent.
constexpr uint32_t SHOP_PROGRESS_STEP_PCT = 25;
constexpr uint64_t PERCENT = 100;
// PLUGIN SHOP_SOURCE argument that returns to the default source.
constexpr const char* SHOP_DEFAULT_ARG = "default";

// Prints "ERR <token>", with the detail of `job` when `withDetail`.
void sendShopError(const shop::ShopJob& job, shop::Error err, bool withDetail)
{
    const std::string& detail = job.errorDetail();
    if (withDetail && !detail.empty()) {
        sendf("ERR %s %s", shop::errorToken(err), detail.c_str());
    } else {
        sendf("ERR %s", shop::errorToken(err));
    }
}

// The shop job a shell command waits for; the shell runs one command at a time.
struct ShopWait {
    shop::ShopJob* job = nullptr;
    void (*onConfirm)(bool sessionOpen) = nullptr;  // answers the confirm step
    void (*onDone)() = nullptr;                     // prints the result of a job without error
    std::string arg;                                // argument of the command, for onDone
    bool confirmed = false;
    const char* lastLabel = nullptr;
    uint64_t lastStep = 0;
};
ShopWait s_shopWait;

// Rest of a shop command, once per main loop pass: prints
// "PROGRESS <file> <received>/<size>" per SHOP_PROGRESS_STEP_PCT of each file,
// answers the confirm step and prints the result. PluginManager runs the file
// system steps of the job. When the session of the command ends, by a lock for
// example, the job finishes without output.
bool finishShopCommand()
{
    ShopWait& w = s_shopWait;
    const bool open = cdc::serial::SerialCmd::commandSessionOpen();
    if (open) cdc::serial::SerialCmd::touchAuthSession();
    const shop::Phase phase = w.job->phase();
    if (phase == shop::Phase::Confirm && !w.confirmed && w.onConfirm) {
        w.confirmed = true;
        w.onConfirm(open);
    }
    const uint32_t size = w.job->fileSize();
    if (open && phase == shop::Phase::Download && size > 0) {
        const char* label = w.job->fileLabel();
        const uint32_t received = w.job->fileReceived();
        const uint64_t step = received * PERCENT / size / SHOP_PROGRESS_STEP_PCT;
        if (label != w.lastLabel || step != w.lastStep) {
            w.lastLabel = label;
            w.lastStep = step;
            sendf("PROGRESS %s %u/%u", label, static_cast<unsigned>(received), static_cast<unsigned>(size));
        }
    }
    if (w.job->busy()) return false;
    if (!open) {
        send("ERR session_closed");
    } else if (w.job->error() != shop::Error::None) {
        sendShopError(*w.job, w.job->error(), true);
    } else {
        w.onDone();
    }
    w = {};
    return true;
}

// Lets the running command end with the job it started.
void waitShopJob(shop::ShopJob& job, void (*onConfirm)(bool), void (*onDone)(), const char* arg = "")
{
    s_shopWait = {};
    s_shopWait.job = &job;
    s_shopWait.onConfirm = onConfirm;
    s_shopWait.onDone = onDone;
    s_shopWait.arg = arg;
    cdc::serial::SerialCmd::finishLater(&finishShopCommand);
}

// Confirm step of PLUGIN SHOP_INSTALL: prints the requested capabilities and
// installs; declines once the session has ended.
void confirmShopInstall(bool sessionOpen)
{
    auto& shop = PluginShop::instance();
    if (!sessionOpen) { shop.confirm(false); return; }
    const PluginCapabilities& c = shop.stagedManifest().capabilities;
    const std::string caps = requestedCapabilityNames(c);
    sendf("caps: %s", caps.empty() ? "-" : caps.c_str());
    if (!c.provides.empty()) sendf("provides: %s", joinNames(c.provides).c_str());
    if (c.uart_trigger) sendf("uart_trigger: starts by data on GPIO %u", static_cast<unsigned>(c.uart_trigger->rx_pin));
    if (c.gpio_trigger) sendf("gpio_trigger: starts by GPIO %u", static_cast<unsigned>(c.gpio_trigger->pin));
    shop.confirm(true);
}

// <cmd> [<url>|default]: shows, sets or resets a catalog source.
void cmdSource(shop::SourceSetting& source, const char* args)
{
    if (!args || !*args) {
        const std::string url = source.get();
        sendf("source:  %s%s", url.c_str(), source.isDefault() ? " (default)" : "");
        sendf("catalog: %s", shop::catalogUrl(url.c_str()).c_str());
        return;
    }
    if (std::strcmp(args, SHOP_DEFAULT_ARG) == 0) {
        send(source.reset() ? "OK" : "ERR nvs");
        return;
    }
    if (!shop::isValidSource(args)) { send("ERR invalid_source"); return; }
    send(source.set(args) ? "OK" : "ERR nvs");
}

// PLUGIN SHOP_SOURCE [<url>|default]: shows, sets or resets the shop source.
// Setting a source other than the default warns on the badge and in the reply.
void cmdShopSource(const char* args)
{
    auto& source = PluginShop::instance().source();
    cmdSource(source, args);
    if (args && *args && std::strcmp(args, SHOP_DEFAULT_ARG) != 0 && !source.isDefault()) {
        send("WARNING: install plugins only from sources you trust; a plugin can misuse the data and access it is granted");
        cdc::ui::showToastAlertSticky(cdc::ui::tr("core.shop_source_warning"));
    }
}

// Writes one catalog entry of PLUGIN SHOP_LIST as a JSON object.
void writeShopEntry(cdc::core::JsonWriter& w, const shop::CatalogEntry& e, bool withDescription)
{
    const auto mf = PluginManager::instance().getManifest(e.id);
    const shop::InstallState state = shop::installState(mf ? mf->version.c_str() : nullptr, e.version.c_str());
    w.beginObject();
    w.key("id");        w.str(e.id.c_str());
    w.key("name");      w.str(e.name.c_str());
    w.key("version");   w.str(e.version.c_str());
    w.key("installed"); w.str(mf ? mf->version.c_str() : nullptr);
    w.key("state");
    w.str(state == shop::InstallState::NotInstalled ? "new"
          : state == shop::InstallState::Installed  ? "installed"
                                                    : "update");
    if (withDescription) { w.key("description"); w.str(e.description.c_str()); }
    w.endObject();
}

// Prints the loaded plugin catalog as a JSON array, one entry per line.
void printShopCatalog()
{
    auto& shop = PluginShop::instance();
    auto line = ::cdc::core::psramAlloc<char>(JSON_LINE_MAX);
    if (!line) { send("ERR no_mem"); return; }
    const auto& entries = shop.catalog();
    send("[");
    for (size_t i = 0; i < entries.size(); ++i) {
        cdc::core::JsonWriter w(line.get(), JSON_LINE_MAX);
        writeShopEntry(w, entries[i], true);
        if (w.overflowed()) {
            w = cdc::core::JsonWriter(line.get(), JSON_LINE_MAX);
            writeShopEntry(w, entries[i], false);
        }
        sendJsonElement(w, i + 1 == entries.size());
    }
    send("]");
}

// PLUGIN SHOP_LIST: loads the catalog and prints it.
void cmdShopList(const char*)
{
    auto& shop = PluginShop::instance();
    const PluginShop::Error started = shop.startCatalog();
    if (started != PluginShop::Error::None) { sendShopError(shop, started, false); return; }
    waitShopJob(shop, nullptr, &printShopCatalog);
}

void printShopInstalled()
{
    sendf("OK installed %s %s", s_shopWait.arg.c_str(), PluginShop::instance().jobEntry().version.c_str());
}

// PLUGIN SHOP_INSTALL <id>: installs or updates plugin <id> from the shop.
void cmdShopInstall(const char* args)
{
    if (!args || !*args) { send("ERR missing_id"); return; }
    if (!validPluginId(args)) { send("ERR invalid_id"); return; }
    auto& shop = PluginShop::instance();
    const PluginShop::Error started = shop.startInstall(args);
    if (started != PluginShop::Error::None) { sendShopError(shop, started, false); return; }
    waitShopJob(shop, &confirmShopInstall, &printShopInstalled, args);
}

// LANG SOURCE [<url>|default]: shows, sets or resets the language catalog source.
void cmdLangSource(const char* args)
{
    cmdSource(LanguageDownload::instance().source(), args);
}

// Prints the loaded language catalog as a JSON array, one entry per line.
void printLangCatalog()
{
    auto& job = LanguageDownload::instance();
    auto line = ::cdc::core::psramAlloc<char>(JSON_LINE_MAX);
    if (!line) { send("ERR no_mem"); return; }
    const auto& entries = job.catalog();
    send("[");
    for (size_t i = 0; i < entries.size(); ++i) {
        const auto& e = entries[i];
        cdc::core::JsonWriter w(line.get(), JSON_LINE_MAX);
        w.beginObject();
        w.key("code");      w.str(e.code.c_str());
        w.key("name");      w.str(e.name.c_str());
        w.key("size");      w.num(e.file.size);
        w.key("installed"); w.boolean(LanguageDownload::isInstalled(e.code));
        w.endObject();
        sendJsonElement(w, i + 1 == entries.size());
    }
    send("]");
}

// LANG CATALOG: loads the language catalog and prints it.
void cmdLangCatalog(const char*)
{
    auto& job = LanguageDownload::instance();
    const shop::Error started = job.startCatalog();
    if (started != shop::Error::None) { sendShopError(job, started, false); return; }
    waitShopJob(job, nullptr, &printLangCatalog);
}

void printLangInstalled()
{
    switch (LanguageDownload::instance().activation()) {
        case LanguageDownload::Activation::Done:    sendf("OK %s", s_shopWait.arg.c_str()); break;
        case LanguageDownload::Activation::Pending: send("OK deferred"); break;
        case LanguageDownload::Activation::Failed:
        case LanguageDownload::Activation::None:    send("ERR reload_failed"); break;
    }
}

// LANG DOWNLOAD <code>: installs language <code> from the catalog and switches to it.
void cmdLangDownload(const char* args)
{
    if (!args || !*args) { send("ERR missing_code"); return; }
    if (!cdc::ui::isValidLanguageCode(args)) { send("ERR invalid_code"); return; }
    auto& job = LanguageDownload::instance();
    const shop::Error started = job.startInstall(args);
    if (started != shop::Error::None) { sendShopError(job, started, false); return; }
    waitShopJob(job, nullptr, &printLangInstalled, args);
}

const cdc::serial::SubCommand kPluginSubs[] = {
    {"LIST",        "",                              "List installed plugins (JSON)",                     cmdList},
    {"INFO",        "<id>",                          "Show manifest details for one plugin",              cmdInfo},
    {"START",       "<id>",                          "Start a plugin",                                    cmdStart},
    {"STOP",        "",                              "Stop the currently active plugin",                  cmdStop},
    {"CMD",         "<id> <args>",                   "Forward a command, print the plugin reply",         cmdCmd},
    {"DISABLE",     "<id>",                          "Disable a plugin and unload it from RAM",           cmdDisable},
    {"ENABLE",      "<id>",                          "Enable a disabled plugin",                          cmdEnable},
    {"DELETE",      "<id>",                          "Delete wasm + meta + lang files for plugin",        cmdDelete},
    {"UPLOAD",      "<id> <size> <crc32_hex>",       "Upload .wasm payload (binary stream)",              cmdUpload},
    {"UPLOAD_AOT",  "<id> <size> <crc32_hex>",       "Upload .aot payload (binary stream)",               cmdUploadAot},
    {"UPLOAD_META", "<id> <size> <crc32_hex>",       "Upload .meta payload (binary stream)",              cmdUploadMeta},
    {"UPLOAD_LANG", "<id> <size> <crc32_hex>",       "Upload .lang payload (binary stream)",              cmdUploadLang},
    {"ABORT",       "",                              "Abort an active upload session",                    cmdAbort},
    {"DEBUG",       "",                              "Toggle verbose plugin/host_* logging",              cmdDebug},
    {"FEATURES",    "",                              "List external features provided by installed plugins", cmdFeatures},
    {"SHOP_SOURCE", "[<https_url>|default]",         "Show, set or reset the plugin shop source",         cmdShopSource},
    {"SHOP_LIST",   "",                              "Load the shop catalog, list it (JSON)",             cmdShopList},
    {"SHOP_INSTALL", "<id>",                         "Install or update a plugin from the shop",          cmdShopInstall},
    {nullptr, nullptr, nullptr, nullptr},
};
void cmdPluginDispatch(const char* args) {
    cdc::serial::dispatchSubCommand("PLUGIN", args, kPluginSubs);
}

const cdc::serial::SubCommand kLangSubs[] = {
    {"INFO",   "",       "Show active language and available overlays",     cmdLangInfo},
    {"SET",    "<code>", "Switch the UI language (en or an available overlay)", cmdLangSet},
    {"RELOAD", "",       "Rescan + reload overlays from /vfat/system/i18n/", cmdLangReload},
    {"SOURCE", "[<https_url>|default]", "Show, set or reset the language catalog source", cmdLangSource},
    {"CATALOG", "",      "Load the language catalog, list it (JSON)",       cmdLangCatalog},
    {"DOWNLOAD", "<code>", "Install a language from the catalog, switch to it", cmdLangDownload},
    {nullptr, nullptr, nullptr, nullptr},
};
void cmdLangDispatch(const char* args) {
    cdc::serial::dispatchSubCommand("LANG", args, kLangSubs);
}

}  // namespace

bool beginFileReceive(const char* abs_path, size_t size, uint32_t crc)
{
    if (!abs_path || size == 0) { send("ERR bad_args"); return false; }
    if (s_upload.active)        { send("ERR upload_in_progress"); return false; }
    s_upload.id          = "";
    s_upload.total_size  = size;
    s_upload.target_path = abs_path;
    arm_upload(crc);
    return s_upload.active;
}

void processLangReload()
{
    if (s_langReloadPending.load()) (void)reloadLang();
}

void registerPluginSerialCommands()
{
    auto& reg = cdc::serial::getCommandRegistry();
    reg.registerCommand({"PLUGIN",
                         "Plugin manager: LIST/INFO/START/STOP/ENABLE/DISABLE/DELETE/UPLOAD/UPLOAD_META/UPLOAD_LANG/ABORT/DEBUG/FEATURES/SHOP_SOURCE/SHOP_LIST/SHOP_INSTALL",
                         cmdPluginDispatch, CMD_MODULE, true, kPluginSubs});
    reg.registerCommand({"FEATURE_LIST",
                         "List external features provided by installed plugins",
                         cmdFeatures, CMD_MODULE, true, nullptr});
    reg.registerCommand({"LANG",
                         "i18n overlay: INFO/SET/RELOAD/SOURCE/CATALOG/DOWNLOAD",
                         cmdLangDispatch, CMD_MODULE, true, kLangSubs});
    LOG_I(TAG, "PLUGIN and LANG serial commands registered");
}

}  // namespace cdc::plugin_manager
