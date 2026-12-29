#include "mod_2fa/OathStore.h"
#include "plugin_manager/PluginManager.h"
#include "plugin_manager/PluginCounts.h"
#include "plugin_manager/HttpStats.h"
#include "plugin_manager/host_api.h"
#include "plugin_manager/CapabilityChecker.h"
#include "plugin_manager/Plugin.h"
#include "plugin_manager/Prerequisites.h"
#include "plugin_manager/WamrImports.h"
#include "wamr_runtime/Wamr.h"
#include "cdc_ui/I18n.h"
#include "cdc_log.h"
#include "cdc_views/ToastView.h"

#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/semphr.h"
#include "esp_timer.h"
#include "esp_system.h"

#include "plugin_manager/LockscreenRegistry.h"
#include "plugin_manager/PluginSerialCommands.h"
#include "plugin_manager/PluginShop.h"
#include "plugin_manager/LanguageDownload.h"
#include "plugin_manager/PluginUiState.h"
#include "plugin_manager/GpioTrigger.h"
#include "plugin_manager/UartTrigger.h"
#include "plugin_manager/PluginDescription.h"
#include "cdc_ui/A11yAnnouncer.h"
#include "cdc_ui/ViewStack.h"
#include "cdc_core/MainWatchdog.h"
#include "cdc_core/ModuleRegistry.h"
#include "cdc_core/Raii.h"
#include "cdc_core/feedback_report.h"
#include "cdc_os_ui/AlarmService.h"
#include "cdc_os_ui/SleepManager.h"

extern "C" {
#include "bh_log.h"
void* plg_get_active_plugin(void);
}

extern "C" void plg_ble_pump(void);
extern "C" void plg_ble_on_unload(void* plugin);
extern "C" void plg_msg_pump(void);
extern "C" void plg_msg_on_unload(void* plugin);
extern "C" void plg_msg_init(void);
extern "C" void plg_ext_feature_pump(void);
extern "C" void plg_ext_feature_on_unload(void* plugin);
extern "C" void plg_surface_on_unload(void* plugin);
extern "C" void plg_net_pump(void);
extern "C" void plg_http_pump(void);
extern "C" void plg_key_pump(void);
extern "C" void plg_key_main_pump(void);
extern "C" void plg_net_on_unload(void* plugin);
extern "C" void plg_gpio_on_unload(void* plugin);
extern "C" void plg_pixel_strip_on_unload(void* plugin);
extern "C" void plg_uart_on_unload(void* plugin);
extern "C" void plg_spi_on_unload(void* plugin);
extern "C" void plg_gpio_pump(void);
extern "C" void plg_uart_pump(void);
extern "C" void plg_http_on_unload(void* plugin);
extern "C" void plg_socket_on_unload(void* plugin);
extern "C" void plg_event_on_unload(void* plugin);
extern "C" void plg_wifi_on_unload(void* plugin);
extern "C" void plg_event_init(void);
extern "C" void plg_pixel_strip_init(void);
extern "C" bool plg_event_subscribed(const void* plugin, uint32_t event_type);
extern "C" void plg_ui_on_lock(void);
extern "C" void plg_lockscreen_on_lock(void);
extern "C" void plg_nvs_on_uninstall(const char* ns);
extern "C" void plg_se_on_uninstall(const char* id);

#include <algorithm>
#include <cerrno>
#include <cstdio>
#include <cstring>
#include <map>
#include <utility>

namespace cdc::plugin_manager {

static const char* TAG = "PLG_MGR";

namespace {

constexpr uint32_t   TICK_INTERVAL_MS = 50;
constexpr uint32_t   TICK_GAP_MS      = 10;  ///< Pause after a tick that took longer than the interval.
constexpr uint32_t   TICK_STACK_BYTES = 12288;
constexpr UBaseType_t TICK_PRIORITY    = 5;
/// Display time of the toast that a demoted plugin keeps running.
constexpr uint16_t   kBackgroundToastMs = 1800;

void invokeDeinit(Plugin& plugin)
{
    int32_t rc = 0;
    if (!plugin.callI("plugin_deinit", {}, &rc)) {
        LOG_W(TAG, "plugin_deinit missing for %s", plugin.id().c_str());
    } else if (rc != 0) {
        LOG_W(TAG, "plugin_deinit returned %ld for %s",
              static_cast<long>(rc), plugin.id().c_str());
    }
}

// Reflect a plugin's sleep inhibitor into the SleepManager. The id string
// (stable for the plugin's lifetime in RAM) is used as the inhibitor reason,
// so it must be released before the plugin is unloaded.
void applySleepInhibitor(const Plugin& plugin, bool on)
{
    auto& sm = cdc::ui::SleepManager::instance();
    if (on) {
        // Only a prevent_sleep plugin holds an inhibitor; it may release and
        // take it again via host_set_sleep_inhibit.
        if (!plugin.manifest().capabilities.prevent_sleep) return;
        sm.addSleepInhibitor(plugin.id().c_str());
    } else {
        // Always release on unload. removeSleepInhibitor is a no-op when no
        // matching inhibitor is held.
        sm.removeSleepInhibitor(plugin.id().c_str());
    }
}

// Releases one host API family's resources of a plugin that is being unloaded.
using UnloadHook = void (*)(void* plugin);

// The release hook of every host API family that keeps per-plugin state.
constexpr UnloadHook kUnloadHooks[] = {
    &clearLockscreenRegistrationFor,
    &plg_ble_on_unload,
    &plg_msg_on_unload,
    &plg_ext_feature_on_unload,
    &plg_surface_on_unload,
    &plg_net_on_unload,
    &plg_pixel_strip_on_unload,   // before gpio: frees the RMT channel, then its pin
    &plg_uart_on_unload,          // before gpio: deletes the driver, then frees its pins
    &plg_spi_on_unload,           // before gpio: frees the bus, then its pins
    &plg_gpio_on_unload,
    &plg_http_on_unload,
    &plg_socket_on_unload,
    &plg_event_on_unload,
    &plg_wifi_on_unload,
};

// Releases the plugin's exclusive UI lock, then pops plugin views down to
// `depth`. The pops stop at the first system view (prompt, PIN entry,
// confirmation), at the root and at a pop another exclusive owner refuses;
// resetForPluginStop() removes the plugin's own views wherever they are.
void popPluginViews(uint8_t depth)
{
    // HOST_ERR_NOT_FOUND only means the plugin holds no lock.
    (void)PluginUiState::instance().releaseExclusive();
    cdc::ui::ViewStack::instance().popPluginViewsToDepth(depth);
}

struct ScopedLock {
    SemaphoreHandle_t m;
    bool taken = false;
    explicit ScopedLock(SemaphoreHandle_t s, uint32_t timeout_ms = 1000) : m(s) {
        if (m) taken = xSemaphoreTakeRecursive(m, pdMS_TO_TICKS(timeout_ms)) == pdTRUE;
    }
    ~ScopedLock() { if (taken && m) xSemaphoreGiveRecursive(m); }
    explicit operator bool() const { return taken; }
};

/// `meta.*` entries of the plugins' translation files in one UI language, by
/// plugin id, valid while the volume has not changed since they were read.
struct MetaOverlayCache {
    std::string                      lang;
    uint32_t                         volume_changes = 0;
    std::map<std::string, LangTable> by_id;
};

/// Entries kept at most; more plugins than this empty the cache when it is full.
constexpr size_t kMetaOverlayCacheMax = 32;
constexpr char   kMetaKeyPrefix[]     = "meta.";
/// Text bytes (keys and values) kept per plugin at most; further entries fall
/// back to the manifest's texts.
constexpr size_t kMetaOverlayMaxBytes = 8 * 1024;
/// Bytes of a plugin name the message index keeps for the consent prompt.
constexpr size_t kIndexNameMaxBytes   = 64;

MetaOverlayCache s_metaOverlays;

SemaphoreHandle_t metaOverlayMutex()
{
    static SemaphoreHandle_t m = xSemaphoreCreateMutex();
    return m;
}

}  // namespace

PluginManager& PluginManager::instance() noexcept
{
    static PluginManager s;
    return s;
}

PluginManager::PluginManager() = default;
PluginManager::~PluginManager() = default;

bool PluginManager::init()
{
    if (initialised_) return true;

    bh_log_set_verbose_level(BH_LOG_LEVEL_FATAL);

    if (!cdc::wamr::init())          { LOG_E(TAG, "WAMR init failed");    return false; }
    if (!PluginStorage::mount())     { LOG_E(TAG, "FAT mount failed");    return false; }
    if (!register_host_imports())    { LOG_E(TAG, "imports failed");      return false; }
    ::cdc::ui::A11yAnnouncer::instance().setPluginNameOf(&PluginDescription::nameOf);

    call_mutex_ = xSemaphoreCreateRecursiveMutex();
    if (!call_mutex_) { LOG_E(TAG, "plugin mutex create failed"); return false; }
    run_mutex_ = xSemaphoreCreateMutex();
    if (!run_mutex_) { LOG_E(TAG, "plugin run mutex create failed"); return false; }
    list_mutex_ = xSemaphoreCreateMutex();
    if (!list_mutex_) { LOG_E(TAG, "plugin list mutex create failed"); return false; }

    auto ids = PluginStorage::listPluginIds();
    LOG_I(TAG, "PluginManager ready: %u plugin(s) installed",
          static_cast<unsigned>(ids.size()));

    if (!msg_index_mutex_) msg_index_mutex_ = xSemaphoreCreateMutex();
    rebuildMessageIndex();
    plg_msg_init();  // wire the deferred message-handler resolver into cdc_msg
    plg_event_init();
    plg_pixel_strip_init();

    initialised_ = true;
    startTickTask();
    loadAutoloadPlugins();
    return true;
}

void PluginManager::deinit()
{
    stopTickTask();
    stopActivePlugin();

    {
        ScopedLock l(static_cast<SemaphoreHandle_t>(call_mutex_));
        while (!background_.empty()) {
            Plugin& p = *background_.back();
            (void)p.callI("plugin_on_exit");
            teardownPlugin(p, /*runWasmDeinit=*/true);
        }
    }

    if (call_mutex_) {
        vSemaphoreDelete(static_cast<SemaphoreHandle_t>(call_mutex_));
        call_mutex_ = nullptr;
    }
    unregister_host_imports();
    PluginStorage::unmount();
    cdc::wamr::deinit();
    initialised_ = false;
}

std::vector<std::string> PluginManager::listInstalledIds() const
{
    return PluginStorage::listPluginIds();
}

std::optional<PluginManifest>
PluginManager::getManifest(const std::string& id) const
{
    return readManifest(PluginStorage::metaPath(id), id);
}

std::optional<PluginManifest>
PluginManager::readManifest(const std::string& path, const std::string& id)
{
    std::string buf;
    if (!::cdc::core::readFile(path.c_str(), PluginManifest::MAX_BYTES, buf)) return std::nullopt;
    return parseManifest(buf, id);
}

std::optional<PluginManifest>
PluginManager::parseManifest(const std::string& buf, const std::string& id)
{
    PluginManifest out;
    if (!PluginManifest::parse(buf.data(), buf.size(), out)) return std::nullopt;
    if (out.id != id) return std::nullopt;   // the manifest must name the plugin it belongs to
    return out;
}

std::string PluginManager::displayName(const std::string& id) const
{
    const auto mf = getManifest(id);
    return mf ? localizedName(*mf) : id;
}

std::string PluginManager::localizedName(const PluginManifest& mf)
{
    return mf.displayName(::cdc::ui::I18n::instance().getLanguageCode(), metaOverlay(mf.id));
}

LangTable PluginManager::metaOverlay(const std::string& id)
{
    const std::string lang = ::cdc::ui::I18n::instance().getLanguageCode();
    const uint32_t changes = PluginStorage::changeCount();
    cdc::core::MutexGuard guard(metaOverlayMutex());
    MetaOverlayCache& cache = s_metaOverlays;
    if (cache.lang != lang || cache.volume_changes != changes) {
        cache.by_id.clear();
        cache.lang = lang;
        cache.volume_changes = changes;
    }
    const auto hit = cache.by_id.find(id);
    if (hit != cache.by_id.end()) return hit->second;

    LangTable all;
    // A plugin without a readable translation file keeps the manifest's texts.
    (void)Plugin::readLangTable(PluginStorage::langPath(id), lang, all);
    LangTable meta;
    size_t bytes = 0;
    for (auto& entry : all) {
        if (entry.key.rfind(kMetaKeyPrefix, 0) != 0) continue;
        bytes += entry.key.size() + entry.value.size();
        if (bytes > kMetaOverlayMaxBytes) break;
        meta.push_back(std::move(entry));
    }
    if (cache.by_id.size() >= kMetaOverlayCacheMax) cache.by_id.clear();
    cache.by_id.emplace(id, meta);
    return meta;
}

void PluginManager::reportSettingsChange(const std::string& name, bool ok)
{
    feedback_report_detail(FEEDBACK_SVC_PLUGIN, FEEDBACK_OP_SETTINGS, ok ? FEEDBACK_OK : FEEDBACK_FAILED,
                           name.c_str());
}

bool PluginManager::isPluginDisabled(const std::string& id) const
{
    return PluginStorage::isDisabled(id);
}

bool PluginManager::setPluginDisabled(const std::string& id, bool disabled)
{
    const auto mf = getManifest(id);
    // A loaded plugin can be disabled without a readable manifest.
    if (!mf && !(disabled && isLoaded(id))) return false;
    const bool marked = PluginStorage::setDisabled(id, disabled);
    // A USB host can delete the marker file, so the confirmation in NVS goes with it.
    // Without the marker, while a USB host holds the volume, the cleared
    // confirmation keeps the plugin from starting again unasked.
    const bool cleared = !disabled || PluginStorage::clearConfirmed(id);
    const bool stored = marked && cleared;
    reportSettingsChange(mf ? localizedName(*mf) : id, stored);
    if (disabled) {
        noteConfirmed(id, PluginStorage::hasConfirmation(id));
        (void)unloadFromRam(id);
    }
    return stored;
}

bool PluginManager::setTriggerEnabled(const std::string& id, bool enabled)
{
    const bool stored = PluginStorage::setTriggerEnabled(id, enabled);
    if (stored) {
        cdc::core::MutexGuard guard(static_cast<SemaphoreHandle_t>(msg_index_mutex_));
        for (auto& candidate : trigger_index_) {
            if (candidate.id == id) candidate.enabled = enabled;
        }
        applyTriggerOwners();
    }
    reportSettingsChange(displayName(id), stored);
    return stored;
}

StartResult PluginManager::startPlugin(const std::string& id_ref)
{
    ScopedLock lock(static_cast<SemaphoreHandle_t>(call_mutex_));
    if (!lock) return StartResult::Busy;
    const std::string id = id_ref;

    if (cdc::core::ModuleRegistry::instance().isLocked()) {
        LOG_W(TAG, "plugin %s not started: badge locked", id.c_str());
        return StartResult::Locked;
    }

    if (isPluginDisabled(id)) {
        LOG_W(TAG, "plugin %s is disabled", id.c_str());
        return StartResult::PluginDisabled;
    }

    if (active_ && active_->id() == id) {
        if (!active_->callI("plugin_on_enter") && active_->lastCallTrapped()) {
            handleTrap(*active_, "plugin_on_enter");
            return StartResult::PluginOnEnterFailed;
        }
        return StartResult::Ok;
    }

    if (active_) retireActive(/*demote=*/true);

    // If the plugin is already running in the background, promote it
    // to foreground without reloading.
    auto it = std::find_if(background_.begin(), background_.end(),
                           [&](const std::unique_ptr<Plugin>& p) {
                               return p && p->id() == id;
                           });
    if (it != background_.end()) {
        std::unique_ptr<Plugin> plugin;
        {
            auto guard = listGuard();
            plugin = std::move(*it);
            background_.erase(it);
        }
        plugin->kept_for_residency = false;

        plugin_base_depth_ = cdc::ui::ViewStack::instance().depth();
        int32_t enter_rc = 0;
        if (!callOnEnter(*plugin, enter_rc)) {
            if (plugin->lastCallTrapped()) {
                LOG_E(TAG, "plugin_on_enter trapped for %s: %s", id.c_str(),
                      plugin->lastTrapMessage());
                popPluginViews(plugin_base_depth_);
                PluginUiState::instance().resetForPluginStop();
                teardownPlugin(*plugin, /*runWasmDeinit=*/false);
            } else {
                LOG_E(TAG, "plugin_on_enter missing for %s", id.c_str());
                auto guard = listGuard();
                background_.push_back(std::move(plugin));   // keep it as background
            }
            return StartResult::PluginOnEnterFailed;
        }
        {
            auto guard = listGuard();
            active_ = std::move(plugin);
        }
        LOG_I(TAG, "plugin %s promoted bg->fg", id.c_str());
        return StartResult::Ok;
    }

    PluginImage image;
    const StartResult loadable = checkLoadable(id, image);
    if (loadable != StartResult::Ok) return loadable;

    auto plugin = std::make_unique<Plugin>();
    if (!plugin->load(id, std::move(image))) {
        LOG_E(TAG, "Plugin::load failed for %s", id.c_str());
        teardownPlugin(*plugin, /*runWasmDeinit=*/false);
        return StartResult::WamrLoadFailed;
    }
    plugin->loadLangOverlay();
    // Before plugin_init, so a host_set_sleep_inhibit there decides.
    applySleepInhibitor(*plugin, true);

    int32_t init_rc = 0;
    if (!plugin->callI("plugin_init", {}, &init_rc) || init_rc != 0) {
        LOG_E(TAG, "plugin_init failed for %s (rc=%ld)", id.c_str(),
              static_cast<long>(init_rc));
        teardownPlugin(*plugin, /*runWasmDeinit=*/!plugin->lastCallTrapped());
        return StartResult::PluginInitFailed;
    }

    std::string failed_name, on_fail;
    PrereqResult pr = Prerequisites::walk(*plugin, failed_name, on_fail);
    if (pr == PrereqResult::HardFailed) {
        LOG_E(TAG, "prerequisite '%s' aborted start of %s",
              failed_name.c_str(), id.c_str());
        teardownPlugin(*plugin, /*runWasmDeinit=*/!plugin->lastCallTrapped());
        return StartResult::PrerequisiteFailed;
    }

    static cdc::ui::ToastView s_loading_toast;
    char loading_msg[80];
    {
        const auto& meta = plugin->manifest().i18n_meta;
        const char* display = id.c_str();
        auto it = meta.find("name");
        if (it != meta.end() && !it->second.by_lang.empty()) {
            display = it->second.by_lang.begin()->second.c_str();
        }
        std::snprintf(loading_msg, sizeof(loading_msg), "%s\n%s",
                      cdc::ui::tr("core.plugin_loading"), display);
    }
    s_loading_toast.init(loading_msg, cdc::ui::ToastView::Icon::TASK, 0, true);
    cdc::ui::ViewStack::instance().showModal(&s_loading_toast);
    cdc::ui::ViewStack::instance().render(true);  // paint loading toast before the blocking plugin_on_enter

    // Wherever it sits: plugin_on_enter may have shown a modal above it.
    auto hide_loading = []() { cdc::ui::ViewStack::instance().removeModal(&s_loading_toast); };

    plugin_base_depth_ = cdc::ui::ViewStack::instance().depth();
    int32_t enter_rc = 0;
    if (!callOnEnter(*plugin, enter_rc)) {
        hide_loading();
        if (plugin->lastCallTrapped()) {
            LOG_E(TAG, "plugin_on_enter trapped for %s: %s", id.c_str(),
                  plugin->lastTrapMessage());
        } else {
            LOG_E(TAG, "plugin_on_enter export missing for %s", id.c_str());
        }
        popPluginViews(plugin_base_depth_);
        PluginUiState::instance().resetForPluginStop();
        teardownPlugin(*plugin, /*runWasmDeinit=*/!plugin->lastCallTrapped());
        return StartResult::PluginOnEnterFailed;
    }
    hide_loading();
    if (enter_rc != 0) {
        LOG_W(TAG, "plugin_on_enter returned %ld for %s",
              static_cast<long>(enter_rc), id.c_str());
    }

    {
        auto guard = listGuard();
        active_ = std::move(plugin);
    }
    LOG_I(TAG, "plugin %s started", id.c_str());
    return StartResult::Ok;
}

StartResult PluginManager::checkLoadable(const std::string& id, PluginImage& image)
{
    std::string meta;
    std::optional<PluginManifest> manifest;
    if (::cdc::core::readFile(PluginStorage::metaPath(id).c_str(), PluginManifest::MAX_BYTES, meta)) {
        manifest = parseManifest(meta, id);
    }
    if (!manifest) {
        LOG_W(TAG, "manifest missing/invalid for %s", id.c_str());
        return StartResult::ManifestInvalid;
    }
    image.manifest = std::move(*manifest);

    std::optional<PluginStorage::Fingerprint> fp;
    if (PluginStorage::hasConfirmation(id) &&
        ::cdc::core::readFile(PluginStorage::binaryPath(id).c_str(), PluginStorage::MAX_BINARY_BYTES,
                              image.binary)) {
        fp = PluginStorage::fingerprintOf(image.binary, meta);
    }
    if (!fp || !PluginStorage::isConfirmed(id, *fp)) {
        LOG_W(TAG, "plugin %s: permissions not confirmed", id.c_str());
        noteConfirmed(id, false);
        if (const std::string other = messageTypeRival(id, image.manifest); !other.empty()) {
            LOG_W(TAG, "plugin %s refused: confirmed plugin %s handles one of its message types",
                  id.c_str(), other.c_str());
            return StartResult::CapabilityRejected;
        }
        return StartResult::PermissionsUnconfirmed;
    }
    noteConfirmed(id, true);

    auto check = CapabilityChecker::validate(image.manifest);
    if (check.ok()) check = checkClaims(id, image.manifest);
    if (!check.ok()) {
        LOG_W(TAG, "capability check failed for %s: %s",
              id.c_str(), check.detail.c_str());
        return StartResult::CapabilityRejected;
    }
    return StartResult::Ok;
}

StartResult PluginManager::loadForCommand(const std::string& id)
{
    ScopedLock lock(static_cast<SemaphoreHandle_t>(call_mutex_));
    if (!lock) return StartResult::Busy;
    if (isLoaded(id)) return StartResult::PluginAlreadyRunning;
    if (cdc::core::ModuleRegistry::instance().isLocked()) {
        LOG_W(TAG, "plugin %s not loaded: badge locked", id.c_str());
        return StartResult::Locked;
    }
    if (isPluginDisabled(id)) return StartResult::PluginDisabled;

    PluginImage image;
    const StartResult loadable = checkLoadable(id, image);
    if (loadable != StartResult::Ok) return loadable;
    return loadIntoBackground(id, std::move(image));
}

bool PluginManager::callOnEnter(Plugin& p, int32_t& rc)
{
    PluginDescription::instance().nameLayer(nullptr, displayName(p.id()).c_str());
    entering_ = &p;
    const bool returned = p.callI("plugin_on_enter", {}, &rc);
    entering_ = nullptr;
    return returned;
}

void PluginManager::requestStopActivePlugin()
{
    pending_stop_.store(true, std::memory_order_release);
}

bool PluginManager::stopActivePlugin()
{
    ScopedLock lock(static_cast<SemaphoreHandle_t>(call_mutex_));
    if (!lock) return false;
    if (!active_) return false;
    LOG_I(TAG, "stopping plugin %s", active_->id().c_str());
    retireActive(/*demote=*/true);
    return true;
}

void PluginManager::retireActive(bool demote)
{
    Plugin& p = *active_;
    const bool trapped = !p.callI("plugin_on_exit") && p.lastCallTrapped();

    // Pop the plugin's views and reset its UI state before changing residency
    // or tearing the instance down, so no live view references a freed or
    // demoted plugin. On a locked badge the stack holds only system views.
    if (!cdc::core::ModuleRegistry::instance().isLocked()) popPluginViews(plugin_base_depth_);
    PluginUiState::instance().resetForPluginStop();

    // A background service that asked to stay resident is demoted instead of
    // unloaded. Capability alone is only permission.
    if (!trapped && demote && p.manifest().capabilities.background && p.residentRequested()) {
        auto guard = listGuard();
        p.kept_for_residency = true;
        background_.push_back(std::move(active_));
    } else {
        teardownPlugin(p, /*runWasmDeinit=*/!trapped);
    }
}

bool PluginManager::releaseCommandLoad(const std::string& id)
{
    // Held across check and unload when free, so no plugin call changes the
    // residency in between; when busy, unloadFromRam queues the unload.
    ScopedLock lock(static_cast<SemaphoreHandle_t>(call_mutex_));
    {
        auto guard = listGuard();
        Plugin* p = findLoaded(id);
        if (p && p->residentRequested()) {
            const auto& caps = p->manifest().capabilities;
            if (caps.background || caps.autoload) {
                LOG_I(TAG, "plugin %s stays resident", id.c_str());
                p->kept_for_residency = true;
                return false;
            }
        }
    }
    return unloadFromRam(id);
}

void PluginManager::unloadDroppedResidents()
{
    // No wait: a running plugin call keeps the plugin until a later tick.
    ScopedLock lock(static_cast<SemaphoreHandle_t>(call_mutex_), 0);
    if (!lock) return;
    for (;;) {
        std::string id;
        {
            auto guard = listGuard();
            for (const auto& p : background_) {
                if (p->kept_for_residency && !p->residentRequested()) {
                    id = p->id();
                    break;
                }
            }
        }
        if (id.empty()) return;
        LOG_I(TAG, "plugin %s dropped its residency, unloading", id.c_str());
        (void)unloadFromRam(id);
    }
}

bool PluginManager::unloadFromRam(const std::string& id)
{
    ScopedLock lock(static_cast<SemaphoreHandle_t>(call_mutex_));
    if (!lock) {
        LOG_W(TAG, "plugin call running, unload of %s queued", id.c_str());
        queueUnload(&id);
        return true;
    }
    if (active_ && active_->id() == id) {
        LOG_I(TAG, "unloading active plugin %s from RAM", id.c_str());
        retireActive(/*demote=*/false);
        return true;
    }
    auto it = std::find_if(background_.begin(), background_.end(),
                           [&](const std::unique_ptr<Plugin>& p) {
                               return p && p->id() == id;
                           });
    if (it == background_.end()) return false;
    LOG_I(TAG, "unloading background plugin %s from RAM", id.c_str());
    teardownPlugin(**it, /*runWasmDeinit=*/true);
    return true;
}

bool PluginManager::uninstallPlugin(const std::string& id)
{
    if (!isValidPluginId(id.c_str())) return false;
    if (PluginStorage::hostActive()) {
        LOG_W(TAG, "plugin %s not uninstalled: a USB host holds the volume", id.c_str());
        feedback_report_detail(FEEDBACK_SVC_PLUGIN, FEEDBACK_OP_KEY_DELETE, FEEDBACK_FAILED, id.c_str());
        return false;
    }
    (void)unloadFromRam(id);
    const auto mf = getManifest(id);
    const std::string name = mf ? localizedName(*mf) : id;
    const std::string ns = mf ? nvsNamespaceFor(id, *mf) : nvsNamespacePrefix(id);
    if (!PluginStorage::clearConfirmed(id)) {
        LOG_E(TAG, "confirmation of plugin %s not erased", id.c_str());
    }
    noteConfirmed(id, false);
    if (!PluginStorage::setTriggerEnabled(id, true)) {
        LOG_W(TAG, "trigger switch of plugin %s not erased", id.c_str());
    }
    if (const std::string other = confirmedNamespaceRival(id, ns); other.empty()) {
        plg_nvs_on_uninstall(ns.c_str());
    } else {
        LOG_W(TAG, "NVS namespace %s kept, plugin %s uses it", ns.c_str(), other.c_str());
    }
    plg_se_on_uninstall(id.c_str());
    bool removed = true;
    for (const std::string& path : {PluginStorage::wasmPath(id), PluginStorage::aotPath(id),
                                    PluginStorage::metaPath(id), PluginStorage::langPath(id),
                                    PluginStorage::disabledPath(id)}) {
        errno = 0;
        if (std::remove(path.c_str()) != 0 && errno != ENOENT) {
            LOG_E(TAG, "%s not deleted", path.c_str());
            removed = false;
        }
    }
    if (!PluginStorage::removeDataDir(id)) {
        LOG_W(TAG, "data folder of plugin %s not fully deleted", id.c_str());
    }
    cdc::ui::AlarmService::instance().removeOwner(id.c_str());
    cdc::mod_2fa::OathStore::instance().clearOwners(id.c_str());
    (void)PluginCounts::instance().set(id.c_str(), 0);  // logs a failed write
    if (removed) LOG_I(TAG, "uninstalled plugin %s", id.c_str());
    feedback_report_detail(FEEDBACK_SVC_PLUGIN, FEEDBACK_OP_KEY_DELETE, removed ? FEEDBACK_OK : FEEDBACK_FAILED,
                           name.c_str());
    return removed;
}

void PluginManager::unloadAllFromRam()
{
    PluginTrigger::discardAll();
    ScopedLock lock(static_cast<SemaphoreHandle_t>(call_mutex_));
    if (!lock) {
        LOG_W(TAG, "plugin call running, unload of all plugins queued");
        queueUnload(nullptr);
        return;
    }
    if (active_) {
        if (!cdc::core::ModuleRegistry::instance().isLocked()) popPluginViews(plugin_base_depth_);
        PluginUiState::instance().resetForPluginStop();
    }
    // All leave the lists before the first teardown: a release hook calls only
    // into plugins that are still listed.
    std::vector<std::unique_ptr<Plugin>> doomed;
    {
        auto guard = listGuard();
        doomed.swap(background_);
        if (active_) doomed.push_back(std::move(active_));
    }
    for (auto& p : doomed) {
        LOG_I(TAG, "unloading plugin %s from RAM", p->id().c_str());
        teardownPlugin(*p, /*runWasmDeinit=*/false);
    }
}

std::unique_ptr<Plugin> PluginManager::takeLoaded(const Plugin& p)
{
    auto guard = listGuard();
    if (active_.get() == &p) return std::move(active_);
    const auto it = std::find_if(background_.begin(), background_.end(),
                                 [&p](const std::unique_ptr<Plugin>& b) { return b.get() == &p; });
    if (it == background_.end()) return nullptr;
    std::unique_ptr<Plugin> taken = std::move(*it);
    background_.erase(it);
    return taken;
}

void PluginManager::teardownPlugin(Plugin& p, bool runWasmDeinit)
{
    if (runWasmDeinit) invokeDeinit(p);
    const std::unique_ptr<Plugin> owned = takeLoaded(p);
    applySleepInhibitor(p, false);
    for (UnloadHook hook : kUnloadHooks) hook(&p);
    Prerequisites::release(p);
    cdc::core::MutexGuard run(static_cast<SemaphoreHandle_t>(run_mutex_));
    p.unload();
}

void PluginManager::queueUnload(const std::string* id)
{
    cdc::core::MutexGuard run(static_cast<SemaphoreHandle_t>(run_mutex_));
    auto* running = static_cast<Plugin*>(plg_get_active_plugin());
    if (running && (!id || running->id() == *id)) {
        LOG_W(TAG, "terminating the running call of %s", running->id().c_str());
        running->terminate("terminated by user");
    }
    if (id) {
        pending_unloads_.push_back(*id);
    } else {
        pending_unload_all_ = true;
    }
}

void PluginManager::runQueuedUnloads()
{
    std::vector<std::string> ids;
    bool all = false;
    {
        cdc::core::MutexGuard run(static_cast<SemaphoreHandle_t>(run_mutex_));
        ids.swap(pending_unloads_);
        all = pending_unload_all_;
        pending_unload_all_ = false;
    }
    if (all) unloadAllFromRam();
    for (const std::string& id : ids) (void)unloadFromRam(id);
}

void PluginManager::handleTrap(Plugin& p, const char* fn)
{
    if (p.inCall()) {
        LOG_E(TAG, "plugin '%s' trapped in nested %s, the running call traps with it",
              p.id().c_str(), fn);
        return;
    }
    LOG_E(TAG, "==================== PLUGIN TRAP ====================");
    LOG_E(TAG, "plugin '%s' trapped in %s", p.id().c_str(), fn);
    LOG_E(TAG, "  reason : %s", p.lastTrapMessage());
    LOG_E(TAG, "  action : force-unload + release all held resources");
    const std::string name = displayName(p.id());

    if (&p == active_.get()) {
        popPluginViews(plugin_base_depth_);
        PluginUiState::instance().resetForPluginStop();
    }
    teardownPlugin(p, /*runWasmDeinit=*/false);
    feedback_report_detail(FEEDBACK_SVC_PLUGIN, FEEDBACK_OP_RUN, FEEDBACK_FAILED, name.c_str());
    LOG_E(TAG, "=====================================================");
}

bool PluginManager::reloadBackgroundPlugin(const std::string& id)
{
    if (isPluginDisabled(id)) return false;

    auto manifest = getManifest(id);
    if (!manifest || !manifest->capabilities.background) return false;

    // background:true is not "start at boot": only refresh an instance that is
    // already running in the background so it picks up a freshly uploaded
    // binary. An idle plugin stays unloaded until the user starts it manually.
    ScopedLock lock(static_cast<SemaphoreHandle_t>(call_mutex_));
    if (!lock) return false;
    if (!isRunningInBackground(id)) return false;
    (void)unloadFromRam(id);
    PluginImage image;
    if (checkLoadable(id, image) != StartResult::Ok ||
        loadIntoBackground(id, std::move(image)) != StartResult::Ok) {
        return false;
    }
    LOG_I(TAG, "background plugin %s reloaded", id.c_str());
    return true;
}

StartResult PluginManager::loadIntoBackground(const std::string& id, PluginImage image)
{
    auto plugin = std::make_unique<Plugin>();
    if (!plugin->load(id, std::move(image))) {
        LOG_E(TAG, "bg load %s: load failed", id.c_str());
        teardownPlugin(*plugin, /*runWasmDeinit=*/false);
        return StartResult::WamrLoadFailed;
    }
    plugin->loadLangOverlay();
    // Before plugin_init, so a host_set_sleep_inhibit there decides.
    applySleepInhibitor(*plugin, true);
    int32_t init_rc = 0;
    if (!plugin->callI("plugin_init", {}, &init_rc) || init_rc != 0) {
        LOG_E(TAG, "bg load %s: plugin_init failed (rc=%ld)", id.c_str(),
              static_cast<long>(init_rc));
        teardownPlugin(*plugin, /*runWasmDeinit=*/!plugin->lastCallTrapped());
        return StartResult::PluginInitFailed;
    }
    std::string failed_name, on_fail;
    PrereqResult pr = Prerequisites::walk(*plugin, failed_name, on_fail);
    if (pr == PrereqResult::HardFailed) {
        LOG_E(TAG, "bg load %s: prereq '%s' aborted", id.c_str(), failed_name.c_str());
        teardownPlugin(*plugin, /*runWasmDeinit=*/!plugin->lastCallTrapped());
        return StartResult::PrerequisiteFailed;
    }
    {
        auto guard = listGuard();
        background_.push_back(std::move(plugin));
    }
    return StartResult::Ok;
}

void PluginManager::loadAutoloadPlugins()
{
    // A plugin that crashes or blocks the badge would restart it on every boot.
    const esp_reset_reason_t reset = esp_reset_reason();
    if (reset == ESP_RST_PANIC || reset == ESP_RST_TASK_WDT || reset == ESP_RST_INT_WDT) {
        LOG_W(TAG, "autoload skipped: the badge restarted after a crash (reset reason %d)",
              static_cast<int>(reset));
        return;
    }
    auto ids = PluginStorage::listPluginIds();
    ScopedLock lock(static_cast<SemaphoreHandle_t>(call_mutex_));
    if (!lock) return;
    for (const auto& id : ids) {
        auto mf = getManifest(id);
        if (!mf || !mf->capabilities.autoload) continue;
        if (isPluginDisabled(id)) {
            LOG_I(TAG, "autoload %s skipped: disabled", id.c_str());
            continue;
        }
        if (isLoaded(id)) continue;

        PluginImage image;
        if (checkLoadable(id, image) != StartResult::Ok || !image.manifest.capabilities.autoload) {
            LOG_W(TAG, "autoload %s rejected", id.c_str());
            continue;
        }
        // Runs on the main task before the main loop: every plugin gets the full timeout.
        cdc::core::mainWatchdogFeed();
        if (loadIntoBackground(id, std::move(image)) == StartResult::Ok) {
            // Autoload is opt-in: plugin_init ran (its chance to call
            // host_set_resident(true)); keep it resident only if it did.
            // Autoload residency does NOT require the `background` capability -
            // an autoload plugin is a headless boot resident by definition,
            // unlike the foreground-exit demotion path (stopActivePlugin),
            // which needs `background && residentRequested()`.
            if (!background_.empty() && background_.back()->residentRequested()) {
                background_.back()->kept_for_residency = true;
                LOG_I(TAG, "autoloaded plugin %s (resident)", id.c_str());
            } else {
                LOG_I(TAG, "autoload %s: no set_resident(true), not staying resident",
                      id.c_str());
                unloadFromRam(id);
            }
        } else {
            LOG_W(TAG, "autoload of %s failed", id.c_str());
        }
    }
}

void PluginManager::rebuildMessageIndex()
{
    std::vector<std::string> mimes, mids, names;
    std::vector<bool> confirmed;
    std::vector<std::string> feats, fids;
    std::vector<bool> featConfirmed;
    std::vector<TriggerCandidate> triggers;
    for (const auto& id : PluginStorage::listPluginIds()) {
        if (isPluginDisabled(id)) continue;  // a disabled plugin can't be activated
        auto mf = getManifest(id);
        if (!mf || !CapabilityChecker::validate(*mf).ok()) continue;  // can't be loaded either
        const bool hasTypes = !mf->capabilities.message_types.empty();
        const bool hasTrigger = mf->capabilities.uart_trigger || mf->capabilities.gpio_trigger;
        const bool idConfirmed = (hasTypes || !mf->capabilities.provides.empty() || hasTrigger) &&
                                 PluginStorage::isConfirmed(id);
        const std::string name = hasTypes ? localizedName(*mf).substr(0, kIndexNameMaxBytes) : std::string();
        for (const auto& mt : mf->capabilities.message_types) {
            mimes.push_back(mt);
            mids.push_back(id);
            names.push_back(name);
            confirmed.push_back(idConfirmed);
        }
        for (const auto& feat : mf->capabilities.provides) {
            feats.push_back(feat);
            fids.push_back(id);
            featConfirmed.push_back(idConfirmed);
        }
        if (hasTrigger) {
            triggers.push_back({id, idConfirmed, PluginStorage::triggerEnabled(id),
                                mf->capabilities.uart_trigger, mf->capabilities.gpio_trigger});
        }
    }
    auto* m = static_cast<SemaphoreHandle_t>(msg_index_mutex_);
    if (m) xSemaphoreTake(m, portMAX_DELAY);
    msg_index_mime_.swap(mimes);
    msg_index_id_.swap(mids);
    msg_index_name_.swap(names);
    msg_index_confirmed_.swap(confirmed);
    feat_index_name_.swap(feats);
    feat_index_id_.swap(fids);
    feat_index_confirmed_.swap(featConfirmed);
    trigger_index_.swap(triggers);
    applyTriggerOwners();
    if (m) xSemaphoreGive(m);
}

void PluginManager::applyTriggerOwners()
{
    const int uart = uartTriggerOwner(trigger_index_);
    UartTrigger::instance().configure(uart < 0 ? std::string() : trigger_index_[uart].id,
                                      uart < 0 ? UartTriggerSpec{} : *trigger_index_[uart].uart);
    const int gpio = gpioTriggerOwner(trigger_index_);
    GpioTrigger::instance().configure(gpio < 0 ? std::string() : trigger_index_[gpio].id,
                                      gpio < 0 ? GpioTriggerSpec{} : *trigger_index_[gpio].gpio);
}

void PluginManager::maybeRefreshMessageIndex()
{
    uint32_t now = static_cast<uint32_t>(esp_timer_get_time() / 1000);
    if (now - last_index_refresh_ms_ < 2000) return;
    last_index_refresh_ms_ = now;
    std::string sig;
    for (const auto& id : PluginStorage::listPluginIds()) { sig += id; sig.push_back(','); }
    if (!index_dirty_.exchange(false) && sig == installed_sig_) return;
    installed_sig_ = sig;
    rebuildMessageIndex();
}

bool PluginManager::messageTypeInstalled(const char* mime) const
{
    if (!mime) return false;
    auto* m = static_cast<SemaphoreHandle_t>(msg_index_mutex_);
    // Called from the BLE host task: never wait indefinitely. On contention,
    // fail closed (treat as not-installed -> the offer is auto-declined).
    if (m && xSemaphoreTake(m, pdMS_TO_TICKS(20)) != pdTRUE) return false;
    bool found = false;
    for (const auto& mt : msg_index_mime_) {
        if (mt == mime) { found = true; break; }
    }
    if (m) xSemaphoreGive(m);
    return found;
}

int PluginManager::messageIndexFind(const char* mime) const
{
    int found = -1;
    for (size_t i = 0; i < msg_index_mime_.size(); ++i) {
        if (msg_index_mime_[i] != mime) continue;
        if (msg_index_confirmed_[i]) return static_cast<int>(i);
        if (found < 0) found = static_cast<int>(i);
    }
    return found;
}

bool PluginManager::messageTypeOwner(const char* mime, char* id, size_t idSize, char* name,
                                     size_t nameSize, bool* confirmed) const
{
    if (!mime || !id || idSize == 0 || !name || nameSize == 0 || !confirmed) return false;
    id[0] = '\0';
    name[0] = '\0';
    auto* m = static_cast<SemaphoreHandle_t>(msg_index_mutex_);
    // Called from the BLE host task: never wait indefinitely; fail closed.
    if (m && xSemaphoreTake(m, pdMS_TO_TICKS(20)) != pdTRUE) return false;
    const int i = messageIndexFind(mime);
    if (i >= 0) {
        if (msg_index_id_[i].size() < idSize) std::strcpy(id, msg_index_id_[i].c_str());
        std::strncpy(name, msg_index_name_[i].c_str(), nameSize - 1);
        name[nameSize - 1] = '\0';
        *confirmed = msg_index_confirmed_[i];
    }
    if (m) xSemaphoreGive(m);
    return i >= 0;
}

void PluginManager::noteConfirmed(const std::string& id, bool confirmed)
{
    auto* m = static_cast<SemaphoreHandle_t>(msg_index_mutex_);
    if (m) xSemaphoreTake(m, portMAX_DELAY);
    for (size_t i = 0; i < msg_index_id_.size(); ++i) {
        if (msg_index_id_[i] == id) msg_index_confirmed_[i] = confirmed;
    }
    for (size_t i = 0; i < feat_index_id_.size(); ++i) {
        if (feat_index_id_[i] == id) feat_index_confirmed_[i] = confirmed;
    }
    for (auto& candidate : trigger_index_) {
        if (candidate.id == id) candidate.confirmed = confirmed;
    }
    applyTriggerOwners();
    if (m) xSemaphoreGive(m);
}

bool PluginManager::featureInstalled(const char* feature) const
{
    if (!feature) return false;
    auto* m = static_cast<SemaphoreHandle_t>(msg_index_mutex_);
    if (m && xSemaphoreTake(m, pdMS_TO_TICKS(20)) != pdTRUE) return false;
    bool found = false;
    for (const auto& name : feat_index_name_) {
        if (name == feature) { found = true; break; }
    }
    if (m) xSemaphoreGive(m);
    return found;
}

std::string PluginManager::featureProviderId(const char* feature) const
{
    if (!feature) return {};
    std::string id;
    auto* m = static_cast<SemaphoreHandle_t>(msg_index_mutex_);
    // Same bounded, fail-closed policy as featureInstalled(): the two run
    // back-to-back on the same path, so both must use the 20 ms timeout or a
    // caller could see "available" then "no provider". On contention return
    // no provider (empty id), matching the not-found result.
    if (m && xSemaphoreTake(m, pdMS_TO_TICKS(20)) != pdTRUE) return {};
    for (size_t i = 0; i < feat_index_name_.size(); ++i) {
        if (feat_index_name_[i] != feature) continue;
        if (id.empty() || feat_index_confirmed_[i]) id = feat_index_id_[i];
        if (feat_index_confirmed_[i]) break;
    }
    if (m) xSemaphoreGive(m);
    return id;
}

bool PluginManager::activateForMessage(const std::string& id)
{
    if (id.empty()) return false;

    ScopedLock lock(static_cast<SemaphoreHandle_t>(call_mutex_));
    if (!lock) return false;
    if (isLoaded(id)) return true;  // already running: its handler is live
    if (isPluginDisabled(id)) return false;
    PluginImage image;
    if (checkLoadable(id, image) != StartResult::Ok) return false;
    return loadIntoBackground(id, std::move(image)) == StartResult::Ok;
}

CapabilityCheckResult PluginManager::checkClaims(const std::string& id,
                                                 const PluginManifest& mf) const
{
    const std::string ns = nvsNamespaceFor(id, mf);
    // Allowed plugins listed before `id` own the features they provide, as in featureProviderId.
    bool listed_before = true;
    for (const std::string& other_id : listInstalledIds()) {
        if (other_id == id) {
            listed_before = false;
            continue;
        }
        // Only a plugin the user allowed claims anything; a disabled one keeps its namespace.
        if (!PluginStorage::hasConfirmation(other_id) && !isPluginDisabled(other_id)) continue;
        auto other = getManifest(other_id);
        if (!other) continue;
        if (nvsNamespaceConflict(id, ns, other_id, nvsNamespaceFor(other_id, *other))) {
            return { CapabilityResult::NvsNamespaceConflict,
                     "nvs_namespace '" + ns + "' already claimed by " + other_id };
        }
        if (!listed_before || isPluginDisabled(other_id)) continue;
        for (const std::string& feat : mf.capabilities.provides) {
            const auto& theirs = other->capabilities.provides;
            if (std::find(theirs.begin(), theirs.end(), feat) != theirs.end()) {
                return { CapabilityResult::FeatureAlreadyProvided,
                         "feature '" + feat + "' already provided by " + other_id };
            }
        }
    }
    return { CapabilityResult::Ok, {} };
}

std::string PluginManager::messageTypeRival(const std::string& id, const PluginManifest& mf) const
{
    const auto& types = mf.capabilities.message_types;
    if (types.empty()) return {};
    for (const std::string& other_id : listInstalledIds()) {
        if (other_id == id) continue;
        const auto other = getManifest(other_id);
        if (!other) continue;
        const auto& theirs = other->capabilities.message_types;
        if (std::find_first_of(types.begin(), types.end(), theirs.begin(), theirs.end()) != types.end() &&
            PluginStorage::isConfirmed(other_id)) {
            return other_id;
        }
    }
    return {};
}

std::string PluginManager::confirmedNamespaceRival(const std::string& id, const std::string& ns) const
{
    for (const std::string& other_id : listInstalledIds()) {
        if (other_id == id || !PluginStorage::hasConfirmation(other_id)) continue;
        const auto other = getManifest(other_id);
        if (other && nvsNamespaceConflict(id, ns, other_id, nvsNamespaceFor(other_id, *other))) return other_id;
    }
    return {};
}

uint8_t PluginManager::getLockscreenItems(LockscreenItem* out, uint8_t max) const
{
    LockscreenRegistration regs[8];
    const uint8_t n = collectLockscreenItems(regs, sizeof(regs) / sizeof(regs[0]));
    const std::string lang = ::cdc::ui::I18n::instance().getLanguageCode();

    auto guard = listGuard();
    uint8_t copied = 0;
    for (uint8_t i = 0; i < n && copied < max; ++i) {
        const Plugin* p = findLoaded(static_cast<const Plugin*>(regs[i].plugin));
        if (!p) continue;   // registration of a plugin that is being unloaded
        LockscreenItem& item = out[copied++];
        std::snprintf(item.plugin_id, sizeof(item.plugin_id), "%s", p->id().c_str());
        item.action_id = regs[i].action_id;

        const char* label = p->trKey(regs[i].label_key);                 // lang overlay
        if (!label) {
            // Fallback: manifest i18n.strings.<key>.<lang|en|first>
            const auto& strings = p->manifest().i18n_strings;
            auto it = strings.find(regs[i].label_key);
            if (it != strings.end()) {
                auto pick = [&](const std::string& l) -> const char* {
                    auto lit = it->second.by_lang.find(l);
                    return lit != it->second.by_lang.end() ? lit->second.c_str() : nullptr;
                };
                label = pick(lang);
                if (!label) label = pick("en");
                if (!label && !it->second.by_lang.empty())
                    label = it->second.by_lang.begin()->second.c_str();
            }
        }
        if (!label) label = regs[i].label_key;
        std::snprintf(item.label, sizeof(item.label), "%s", label);
    }
    return copied;
}

void PluginManager::triggerLockscreenItem(const LockscreenItem& item)
{
    ScopedLock lock(static_cast<SemaphoreHandle_t>(call_mutex_));
    if (!lock) return;
    dispatchActionTo(findLoaded(item.plugin_id), item.action_id, 0, 0);
}

Plugin* PluginManager::findLoaded(const std::string& id) const
{
    if (active_ && active_->id() == id) return active_.get();
    for (const auto& p : background_) if (p->id() == id) return p.get();
    return nullptr;
}

const Plugin* PluginManager::findLoaded(const Plugin* p) const
{
    if (p && active_.get() == p) return p;
    for (const auto& b : background_) if (b.get() == p) return p;
    return nullptr;
}

cdc::core::MutexGuard PluginManager::listGuard() const
{
    return cdc::core::MutexGuard(static_cast<SemaphoreHandle_t>(list_mutex_));
}

bool PluginManager::hasActivePlugin() const
{
    auto guard = listGuard();
    return active_ != nullptr;
}

std::string PluginManager::activePluginId() const
{
    auto guard = listGuard();
    return active_ ? active_->id() : std::string{};
}

bool PluginManager::isLoaded(const std::string& id) const
{
    auto guard = listGuard();
    return findLoaded(id) != nullptr;
}

bool PluginManager::isRunningInBackground(const std::string& id) const
{
    auto guard = listGuard();
    for (const auto& p : background_) if (p->id() == id) return true;
    return false;
}

bool PluginManager::activePluginIsBackground() const
{
    auto guard = listGuard();
    return active_ && active_->manifest().capabilities.background && active_->residentRequested();
}

bool PluginManager::activePluginPreventsSleep() const
{
    auto guard = listGuard();
    return active_ && active_->manifest().capabilities.prevent_sleep;
}

bool PluginManager::hasBackgroundPlugin() const
{
    auto guard = listGuard();
    return !background_.empty();
}

void PluginManager::dispatchButton(uint32_t button_code)
{
    ScopedLock lock(static_cast<SemaphoreHandle_t>(call_mutex_));
    if (!lock) return;
    if (!active_ || !active_->hasExport("plugin_on_button")) return;
    int32_t rc = 0;
    (void)active_->callI("plugin_on_button",
                         {static_cast<int32_t>(button_code)}, &rc);
    if (active_->lastCallTrapped()) handleTrap(*active_, "plugin_on_button");
}

void PluginManager::dispatchAction(uint32_t action_id, uint32_t idx, uint32_t user_data)
{
    ScopedLock lock(static_cast<SemaphoreHandle_t>(call_mutex_));
    if (!lock) return;
    if (!active_) return;
    int32_t rc = 0;
    (void)active_->callI("plugin_on_action",
                         {static_cast<int32_t>(action_id),
                          static_cast<int32_t>(idx),
                          static_cast<int32_t>(user_data)}, &rc);
    if (active_->lastCallTrapped()) handleTrap(*active_, "plugin_on_action");
}

void PluginManager::dispatchActionTo(Plugin* plugin, uint32_t action_id,
                                     uint32_t idx, uint32_t user_data)
{
    if (!plugin) return;
    ScopedLock lock(static_cast<SemaphoreHandle_t>(call_mutex_));
    if (!lock) return;

    if (!findLoaded(plugin)) return;  // stale subscription, plugin no longer loaded

    int32_t rc = 0;
    (void)plugin->callI("plugin_on_action",
                        {static_cast<int32_t>(action_id),
                         static_cast<int32_t>(idx),
                         static_cast<int32_t>(user_data)}, &rc);
    if (plugin->lastCallTrapped()) handleTrap(*plugin, "plugin_on_action");
}

void PluginManager::dispatchTick(uint64_t uptime_ms)
{
    ScopedLock lock(static_cast<SemaphoreHandle_t>(call_mutex_));
    if (!lock) return;
    const auto actions = PluginUiState::instance().takeActions();
    for (size_t i = 0; i < actions.count; ++i) {
        const PluginAction& a = actions.items[i];
        if (a.button) {
            dispatchButton(a.id);
        } else {
            // Every action of a run is delivered; the canvas is not shown between them.
            auto& ui = PluginUiState::instance();
            const bool more = actions.repeats(i);
            ui.holdCanvasCommits(more);
            dispatchAction(a.id, a.idx, a.data);
            if (!more) ui.showHeldCanvas();
        }
    }
    int32_t rc = 0;
    const int32_t hi = static_cast<int32_t>(uptime_ms >> 32);
    const int32_t lo = static_cast<int32_t>(uptime_ms & 0xFFFFFFFFu);
    if (active_) {
        const HttpTickSpan span;
        (void)active_->callI("plugin_on_tick", {lo, hi}, &rc);
        if (active_->lastCallTrapped()) handleTrap(*active_, "plugin_on_tick");
    }
    forEachBackground([&](Plugin& p) {
        (void)p.callI("plugin_on_tick", {lo, hi}, &rc);
        if (p.lastCallTrapped()) handleTrap(p, "plugin_on_tick");
    });
    plg_ble_pump();
    plg_msg_pump();
    plg_net_pump();
    plg_http_pump();
    plg_key_pump();
    plg_gpio_pump();
    plg_uart_pump();
}

void PluginManager::processMainTask()
{
    plg_ext_feature_pump();
    plg_key_main_pump();
    processLangReload();
    PluginShop::instance().process();
    LanguageDownload::instance().process();
    stopActiveWithoutViews();
    startByTrigger();
}

void PluginManager::startByTrigger()
{
    if (cdc::core::ModuleRegistry::instance().isLocked()) return;
    for (PluginTrigger* trigger : PluginTrigger::all()) {
        if (!trigger->pending()) continue;
        const std::string id = trigger->pendingStart();
        if (id.empty()) continue;
        if (activePluginId() == id) {
            trigger->startDone();
            continue;
        }
        auto& stack = cdc::ui::ViewStack::instance();
        // A notice stays on top of the plugin; an animation ends once the plugin covers its view.
        cdc::ui::IView* top = stack.current();
        const cdc::ui::IView* layer = stack.pluginTopLayer();
        if ((layer != top && !layer->isNotice()) || stack.exclusiveOwner() || stack.isPinEntryOpen() ||
            stack.hasConfirmation()) {
            return;
        }
        if (hasActivePlugin() || (top && top->asT9Input())) {
            if (trigger->takeNotice()) cdc::ui::showToastInfo(cdc::ui::tr(trigger->waitingKey()));
            continue;
        }
        stack.ignoreKeysUntilRelease();
        const StartResult result = startPlugin(id);
        if (result == StartResult::Busy || result == StartResult::Locked) return;
        trigger->startDone();
        if (result != StartResult::Ok) {
            trigger->discard();
            cdc::ui::showToastError(cdc::ui::tr("core.plugin_start_failed"));
        }
        return;
    }
}

void PluginManager::stopActiveWithoutViews()
{
    if (cdc::core::ModuleRegistry::instance().isLocked()) return;
    ScopedLock lock(static_cast<SemaphoreHandle_t>(call_mutex_), 0);
    if (!lock || !active_) return;
    auto& ui = PluginUiState::instance();
    if (!ui.viewShown() || ui.hasQueuedActions() || cdc::ui::ViewStack::instance().hasPluginOwnedView()) return;
    const bool background = activePluginIsBackground();
    (void)stopActivePlugin();
    if (background) cdc::ui::showToastInfo(cdc::ui::tr("core.plugin_bg_running"), kBackgroundToastMs);
}

void PluginManager::dispatchEventAll(uint32_t event_type, uint32_t value)
{
    ScopedLock lock(static_cast<SemaphoreHandle_t>(call_mutex_));
    if (!lock) return;
    auto wants = [event_type](const Plugin& p) {
        return plg_event_subscribed(&p, event_type) && p.hasExport("plugin_on_event");
    };
    const std::initializer_list<int32_t> args = {static_cast<int32_t>(event_type),
                                                 static_cast<int32_t>(value)};
    int32_t rc = 0;
    if (active_ && wants(*active_)) {
        (void)active_->callI("plugin_on_event", args, &rc);
        if (active_->lastCallTrapped()) handleTrap(*active_, "plugin_on_event");
    }
    forEachBackground([&](Plugin& p) {
        if (!wants(p)) return;
        (void)p.callI("plugin_on_event", args, &rc);
        if (p.lastCallTrapped()) handleTrap(p, "plugin_on_event");
    });
}

CmdResult PluginManager::dispatchCmd(const std::string& id, const char* cmd, size_t len,
                                     CmdReply& reply)
{
    CmdResult result;
    ScopedLock lock(static_cast<SemaphoreHandle_t>(call_mutex_));
    if (!lock) return result;

    Plugin* target = (active_ && active_->id() == id) ? active_.get() : nullptr;
    if (!target) {
        for (auto& p : background_) if (p->id() == id) { target = p.get(); break; }
    }
    if (!target || !target->hasExport("plugin_on_cmd")) return result;

    pending_cmd_.assign(cmd ? cmd : "", len);
    reply.bind(target);
    cmd_reply_ = &reply;
    const bool returned = target->callI("plugin_on_cmd", {static_cast<int32_t>(len)}, &result.rc);
    cmd_reply_ = nullptr;
    reply.unbind();
    pending_cmd_.clear();
    result.outcome = returned ? CmdOutcome::Returned : CmdOutcome::Trapped;
    if (target->lastCallTrapped()) handleTrap(*target, "plugin_on_cmd");
    return result;
}

int PluginManager::consumeCmd(const void* caller, char* out, size_t out_size)
{
    if (!cmd_reply_ || !cmd_reply_->isBoundTo(caller)) return HOST_ERR_BUSY;
    if (!out || out_size == 0) return HOST_ERR_INVALID_ARG;
    size_t n = pending_cmd_.size();
    if (n >= out_size) n = out_size - 1;
    std::memcpy(out, pending_cmd_.data(), n);
    out[n] = '\0';
    pending_cmd_.clear();
    return static_cast<int>(n);
}

int PluginManager::replyCmd(const void* caller, const char* data, size_t len)
{
    return cmd_reply_ ? cmd_reply_->append(caller, data, len) : HOST_ERR_BUSY;
}

void PluginManager::forEachPlugin(const std::function<bool(Plugin&)>& visitor)
{
    ScopedLock lock(static_cast<SemaphoreHandle_t>(call_mutex_));
    if (!lock) return;
    if (active_) { if (!visitor(*active_)) return; }
    for (auto& p : background_) {
        if (!visitor(*p)) return;
    }
}

void PluginManager::reloadActiveLangOverlay()
{
    ScopedLock lock(static_cast<SemaphoreHandle_t>(call_mutex_));
    if (!lock) return;
    if (active_) active_->loadLangOverlay();
    for (auto& p : background_) p->loadLangOverlay();
}

void PluginManager::closeUiForLock()
{
    ScopedLock lock(static_cast<SemaphoreHandle_t>(call_mutex_));
    if (!lock) {
        pending_stop_.store(true, std::memory_order_release);
        return;
    }
    (void)stopActivePlugin();
    plg_ui_on_lock();
    plg_lockscreen_on_lock();
}

void PluginManager::tickTaskTrampoline(void* arg)
{
    static_cast<PluginManager*>(arg)->tickTaskLoop();
    vTaskDelete(nullptr);
}

void PluginManager::tickTaskLoop()
{
    TickType_t last = xTaskGetTickCount();
    while (!tick_stop_) {
        vTaskDelayUntil(&last, pdMS_TO_TICKS(TICK_INTERVAL_MS));
        if (tick_stop_) break;
        runQueuedUnloads();
        unloadDroppedResidents();
        maybeRefreshMessageIndex();
        if (pending_stop_.exchange(false, std::memory_order_acq_rel) &&
            cdc::core::ModuleRegistry::instance().isLocked()) {
            closeUiForLock();
        }
        PluginUiState::instance().pollInactivity(static_cast<uint32_t>(esp_timer_get_time() / 1000));
        dispatchTick(esp_timer_get_time() / 1000);
        // After a tick longer than the interval the main task gets the call lock for a moment.
        const TickType_t interval = pdMS_TO_TICKS(TICK_INTERVAL_MS);
        const TickType_t now = xTaskGetTickCount();
        if (now - last >= interval) last = now - interval + pdMS_TO_TICKS(TICK_GAP_MS);
    }
}

bool PluginManager::onTickTask() const
{
    return xTaskGetCurrentTaskHandle() == tick_task_;
}

void PluginManager::startTickTask()
{
    if (tick_task_) return;
    tick_stop_ = false;
    TaskHandle_t handle = nullptr;
    if (xTaskCreate(&PluginManager::tickTaskTrampoline,
                    "plg_tick", TICK_STACK_BYTES, this,
                    TICK_PRIORITY, &handle) != pdPASS) {
        LOG_E(TAG, "failed to spawn plg_tick task");
        return;
    }
    tick_task_ = handle;
}

void PluginManager::stopTickTask()
{
    if (!tick_task_) return;
    tick_stop_ = true;
    // The task self-deletes after its next wake-up.
    // Wait briefly so it doesn't reference us after we go away.
    vTaskDelay(pdMS_TO_TICKS(TICK_INTERVAL_MS * 2));
    tick_task_ = nullptr;
}

}  // namespace cdc::plugin_manager
