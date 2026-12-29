/**
 * \file PluginManager.h
 * \brief Discovers, loads, runs and unloads WASM plugins on the badge.
 *
 * One PluginManager singleton (PluginManager::instance()). At most one
 * foreground plugin (the one the user is currently looking at) runs at any
 * given time. A plugin declaring `capabilities.background = true` keeps
 * running (and ticking in parallel with the foreground) after the user leaves
 * its view, instead of being unloaded. A plugin declaring
 * `capabilities.autoload = true` is loaded into the background at boot unless
 * the user has disabled it or the badge restarted after a crash or watchdog.
 */

#pragma once

#include "cdc_core/DebugProbe.h"
#include "plugin_manager/CapabilityChecker.h"
#include "plugin_manager/CmdReply.h"
#include "plugin_manager/Plugin.h"
#include "plugin_manager/PluginId.h"
#include "plugin_manager/PluginManifest.h"
#include "plugin_manager/PluginStorage.h"

#include <atomic>
#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <vector>

namespace cdc::plugin_manager {

enum class StartResult {
    Ok,
    PluginAlreadyRunning,
    ManifestMissing,
    ManifestInvalid,
    CapabilityRejected,
    WamrLoadFailed,
    WamrInstantiateFailed,
    PluginInitFailed,
    PrerequisiteFailed,
    PluginOnEnterFailed,
    Busy,
    PluginDisabled,
    PermissionsUnconfirmed,  ///< new or changed plugin; the user has not confirmed it
    Locked,                  ///< the badge is locked; plugins start only when unlocked
};

class PluginManager {
public:
    [[nodiscard]] static PluginManager& instance() noexcept;

    [[nodiscard]] bool init();
    void deinit();

    [[nodiscard]] std::vector<std::string>     listInstalledIds() const;
    /// Parsed `<id>.meta`; nullopt when missing, invalid or naming another id.
    [[nodiscard]] std::optional<PluginManifest> getManifest(const std::string& id) const;
    /// Parsed manifest file `path` of plugin `id`; nullopt when missing,
    /// invalid or naming another id.
    [[nodiscard]] static std::optional<PluginManifest> readManifest(const std::string& path,
                                                                    const std::string& id);
    /// Parsed manifest text `buf` of plugin `id`; nullopt when invalid or
    /// naming another id.
    [[nodiscard]] static std::optional<PluginManifest> parseManifest(const std::string& buf,
                                                                     const std::string& id);
    /// \brief Name of installed plugin `id` in the UI language (UTF-8), see
    ///        localizedName(); `id` when it has no manifest.
    [[nodiscard]] std::string                   displayName(const std::string& id) const;
    /// \brief Name of the plugin of manifest `mf` in the UI language (UTF-8):
    ///        `meta.name` of the plugin's translation file (metaOverlay()),
    ///        else the fallbacks of PluginManifest::displayName().
    [[nodiscard]] static std::string            localizedName(const PluginManifest& mf);
    /// \brief The `meta.*` entries of plugin `id`'s translation file in the UI
    ///        language; empty for English and without a readable file. Cached
    ///        per plugin until the UI language changes or the volume is written
    ///        (PluginStorage::changeCount()). Safe to call from any task.
    [[nodiscard]] static LangTable              metaOverlay(const std::string& id);
    /// \brief Reports an install, enable, disable or uninstall of the plugin
    ///        named `name` (its localizedName()) as FEEDBACK_SVC_PLUGIN /
    ///        FEEDBACK_OP_SETTINGS.
    static void                                 reportSettingsChange(const std::string& name, bool ok);
    /// Checks plugin `id` with manifest `mf` against the other installed
    /// plugins the user allowed or disabled: NvsNamespaceConflict if one has
    /// the same NVS namespace (nvsNamespaceConflict()), FeatureAlreadyProvided
    /// if an allowed plugin listed before `id` already provides one of its
    /// `provides` features (that plugin is the feature's provider).
    [[nodiscard]] CapabilityCheckResult checkClaims(const std::string& id,
                                                    const PluginManifest& mf) const;

    /// \brief True if any installed plugin's manifest declares this MIME type
    ///        for message transfer. Reads a cached index; safe to call from the
    ///        BLE host task.
    [[nodiscard]] bool messageTypeInstalled(const char* mime) const;
    /// \brief Installed plugin that declares this MIME type for message
    ///        transfer, from the cached index; safe to call from the BLE host
    ///        task (fails closed on contention).
    /// \param id Receives its id, empty if it exceeds \p idSize.
    /// \param name Receives its display name (UTF-8), truncated to \p nameSize.
    /// \param confirmed Receives whether the user confirmed its permissions.
    /// \return false if no installed plugin declares \p mime.
    bool messageTypeOwner(const char* mime, char* id, size_t idSize, char* name, size_t nameSize,
                          bool* confirmed) const;
    /// \brief Load + start (headless) an installed plugin that handles a
    ///        message type, so its message handler becomes live. Must run on the
    ///        plugin tick task. \return true if the plugin is now loaded.
    bool activateForMessage(const std::string& id);
    /// \brief True if any installed plugin's manifest `provides` this external
    ///        feature. Reads the cached index (same mutex as the MIME index).
    [[nodiscard]] bool featureInstalled(const char* feature) const;
    /// \brief Installed plugin id providing this external feature, or empty;
    ///        one with confirmed permissions first.
    [[nodiscard]] std::string featureProviderId(const char* feature) const;
    [[nodiscard]] bool                         isPluginDisabled(const std::string& id) const;
    /// Writes or removes the disabled marker. Disabling also unloads the plugin
    /// and erases the confirmation of its permissions, so the first start after
    /// enabling it asks for them again.
    bool                                       setPluginDisabled(const std::string& id,
                                                                 bool disabled);

    /// The user's switch for the triggers of plugin `id` (PluginTrigger.h).
    /// Off lets go of the pins and drops a waiting event at once.
    /// \return false when it was not stored.
    bool                                       setTriggerEnabled(const std::string& id, bool enabled);
    /// Re-reads the manifests for the index of message types, features and
    /// triggers within a few seconds. Called after the files or the
    /// confirmation of a plugin changed.
    void                                       requestIndexRefresh() { index_dirty_.store(true); }

    [[nodiscard]] StartResult startPlugin(const std::string& id);
    /// \brief Load installed plugin `id` headless into the background slot for
    ///        one command dispatch: no view, no plugin_on_enter, the foreground
    ///        plugin and the view stack stay as they are. Runs the same checks
    ///        as startPlugin. The caller releases it with releaseCommandLoad.
    /// \return StartResult::Ok when loaded here, PluginAlreadyRunning when it
    ///         was loaded already, else the reason it was not loaded.
    [[nodiscard]] StartResult loadForCommand(const std::string& id);
    /// \brief Release plugin `id` after the command loadForCommand loaded it
    ///        for: unload it from RAM unless it has asked to stay resident
    ///        (host_set_resident(true)) and its manifest declares the
    ///        `background` or `autoload` capability. A resident plugin stays in
    ///        the background slot until it drops the residency; the tick task
    ///        then unloads it, unless the user started it in between.
    /// \return true if it was unloaded or the unload is queued (see unloadFromRam).
    bool                      releaseCommandLoad(const std::string& id);
    bool                      stopActivePlugin();
    /// Unload a plugin from RAM regardless of foreground/background slot,
    /// keeping its files on disk. This is the forced-stop entry point for a
    /// resident background plugin. While a plugin call holds the plugin lock
    /// for more than a second, the unload is queued for the tick task and a
    /// running call of this plugin is terminated (see queueUnload). Returns
    /// true if the plugin was unloaded or the unload is queued.
    bool                      unloadFromRam(const std::string& id);
    /// Unload from RAM (if loaded), erase the plugin's permission confirmation,
    /// NVS namespace, R-Mem slots and ECC keys, delete its stored files
    /// (wasm/aot/meta/lang/disabled), its data folder data/<id> and its alarms.
    /// The namespace stays while another confirmed plugin has the same one.
    /// Returns false for an invalid id and while a USB host holds the volume,
    /// which touch nothing, and when a stored file was not deleted.
    bool                      uninstallPlugin(const std::string& id);
    /// Force-unload every loaded plugin (foreground + background) from RAM,
    /// keeping files on disk. Runs no plugin code (no plugin_on_exit, no
    /// plugin_deinit), drops the active plugin's views, and tears down all host
    /// resources per instance. Used by the anti-block instant lock and the full
    /// wipe. While a plugin call holds the plugin lock for
    /// more than a second, the running call is terminated and the unload is
    /// queued for the tick task.
    void                      unloadAllFromRam();
    /// Force a background plugin to be re-loaded from disk. Called after an
    /// upload overwrites the WASM so the running instance picks up the new
    /// binary without a reboot.
    bool                      reloadBackgroundPlugin(const std::string& id);
    /// Asynchronous stop request from locking the badge. The tick task stops
    /// the foreground plugin and closes the plugin modals while the badge is
    /// locked; a request that finds the badge unlocked again does nothing.
    void                      requestStopActivePlugin();
    /// Whether the caller runs on the plugin tick task; every other plugin
    /// call runs on the main task.
    [[nodiscard]] bool        onTickTask() const;
    [[nodiscard]] bool        hasActivePlugin() const;
    [[nodiscard]] std::string activePluginId()  const;
#if FEATURE_AGENT_DEBUG
    /// Name of the task holding the plugin call lock, or nullptr while it is free.
    [[nodiscard]] const char* debugCallHolder() const { return core::debugMutexHolderName(call_mutex_); }
#endif
    /// View-stack depth recorded just before the active plugin's plugin_on_enter,
    /// i.e. the depth of the views below the plugin. The plugin's first view sits
    /// at pluginBaseDepth() + 1; host_ui_pop_to_plugin collapses down to it.
    [[nodiscard]] uint8_t     pluginBaseDepth() const noexcept { return plugin_base_depth_; }
    /// True if a plugin with `id` is loaded in RAM (foreground or background).
    [[nodiscard]] bool        isLoaded(const std::string& id) const;
    /// True if a plugin with `id` is currently resident in the background slot.
    [[nodiscard]] bool        isRunningInBackground(const std::string& id) const;
    /// True if at least one plugin is currently resident in the background slot.
    [[nodiscard]] bool        hasBackgroundPlugin() const;
    /// True if the foreground plugin declares `capabilities.background` and has
    /// requested residency (host_set_resident), i.e. it keeps running after the
    /// user leaves its view instead of being unloaded.
    [[nodiscard]] bool        activePluginIsBackground() const;
    /// True if the foreground plugin declares `capabilities.prevent_sleep`,
    /// meaning it must stay permanently in the foreground: the idle auto-lock
    /// must not fire while it runs. Derived from the live `active_` slot, so it
    /// reverts to false on its own the moment the plugin leaves the foreground
    /// (no inhibitor flag that could leak).
    [[nodiscard]] bool        activePluginPreventsSleep() const;
    /// True if `p` is the foreground (user-visible) plugin instance, or the
    /// plugin whose plugin_on_enter runs to become it.
    [[nodiscard]] bool        isForeground(const Plugin* p) const noexcept
    {
        return p && (active_.get() == p || entering_ == p);
    }

    /// Call plugin_on_button(button_code) on the foreground plugin if it exports
    /// it. Fed from the key presses PluginUiState::queueButton recorded.
    void dispatchButton(uint32_t button_code);
    void dispatchAction(uint32_t action_id, uint32_t idx, uint32_t user_data);
    /// Dispatch plugin_on_action to a specific plugin (e.g. event-bus subscriber).
    /// No-op if the plugin pointer is no longer in foreground or background.
    void dispatchActionTo(Plugin* plugin, uint32_t action_id, uint32_t idx, uint32_t user_data);
    /// Deliver the actions queued by the plugin views (PluginUiState) to the
    /// foreground plugin, then run plugin_on_tick of every loaded plugin and
    /// the host pumps.
    void dispatchTick(uint64_t uptime_ms);

    /// Plugin work that changes the foreground and so runs on the main (UI)
    /// task, once per main loop pass: starts the provider of a stashed
    /// external-feature job and delivers the job to it, opens and aborts the
    /// screens of a key access request (host_api_key.cpp), runs a pending
    /// language reload (processLangReload()), runs the file system steps of
    /// the plugin shop (PluginShop::process()) and of the language download
    /// with its activation (LanguageDownload::process()), stops a foreground plugin
    /// the user has left (stopActiveWithoutViews()) and starts the plugin a
    /// waiting trigger event is for (startByTrigger()).
    void processMainTask();

    /// Forward a command string to the plugin identified by `id` (foreground
    /// or background). Buffers the string and fires the optional
    /// `plugin_on_cmd(len)` export, which the plugin reads back via
    /// \ref consumeCmd and answers via \ref replyCmd into `reply`, bound to
    /// that plugin for the duration of the call. Outcome NoHandler if no loaded
    /// plugin with that id exports `plugin_on_cmd`.
    CmdResult dispatchCmd(const std::string& id, const char* cmd, size_t len, CmdReply& reply);

    /// Copy the buffered command string into `out` and clear it. Called from
    /// plugin `caller` (host_cmd_consume) inside its `plugin_on_cmd` handler.
    /// Returns the number of bytes copied, HOST_ERR_BUSY unless `caller` is the
    /// plugin of the running dispatchCmd, or another negative HOST_ERR_* code.
    int  consumeCmd(const void* caller, char* out, size_t out_size);

    /// Append text from plugin `caller` (host_cmd_reply) to the reply of the
    /// running dispatchCmd. \return CmdReply::append; HOST_ERR_BUSY when no
    /// command is being dispatched.
    int  replyCmd(const void* caller, const char* data, size_t len);

    /// Call plugin_on_event(event_type, value) on every loaded plugin that
    /// exports it and has a host_event subscription receiving this event (key
    /// events: only while one of its views has focus, see host_api_event.cpp).
    void dispatchEventAll(uint32_t event_type, uint32_t value);

    /// Iterate foreground + background plugins. Visitor returns false to stop.
    void forEachPlugin(const std::function<bool(Plugin&)>& visitor);

    /// Lockscreen quick-action contributed by a (background) plugin.
    /// `label` is already resolved against the plugin's manifest / lang
    /// overlay for the active language. `plugin_id` names the owner and is
    /// round-tripped back through `triggerLockscreenItem`.
    struct LockscreenItem {
        char     plugin_id[PLUGIN_ID_MAX_LEN + 1];
        char     label[40];
        uint32_t action_id;
    };

    /// Snapshot of all plugin lockscreen items, copied under the plugin list
    /// lock. Safe from any task. Returns the number written.
    uint8_t getLockscreenItems(LockscreenItem* out, uint8_t max) const;

    /// Fire `plugin_on_action(item.action_id, 0, 0)` on the plugin named by
    /// `item.plugin_id` if it is still loaded.
    void triggerLockscreenItem(const LockscreenItem& item);

    /// Re-read the active plugin's `<id>.lang` file for the current language.
    /// Called by the UI after the user switches language so plugin strings
    /// follow the active locale without restarting the plugin. No-op if no
    /// plugin is active.
    void reloadActiveLangOverlay();

private:
    PluginManager();
    ~PluginManager();
    PluginManager(const PluginManager&) = delete;
    PluginManager& operator=(const PluginManager&) = delete;

    void startTickTask();
    void stopTickTask();
    static void tickTaskTrampoline(void* arg);
    void tickTaskLoop();

    /// Stop the foreground plugin of the unlocked badge once it has shown a
    /// view and none of its views is left on the view stack, however it was
    /// started. A resident background plugin is demoted with a toast that it
    /// keeps running. Waits while a plugin call runs or an action is queued,
    /// so a handler can push the follow-up view of a popped one first.
    /// Runs on the main task.
    void stopActiveWithoutViews();

    /// Start the owner of a trigger for its waiting event, once per event and
    /// only on the unlocked badge. Waits while a prompt or menu is open, not
    /// for a notice or an animation. While another plugin or a text input is
    /// in front, a toast says that an event waits. Runs on the main task.
    void startByTrigger();

    /// Close the plugin UI of the locked badge: stop the foreground plugin
    /// (a resident background plugin is demoted) and take the plugin toast and
    /// lockscreen alert off the screen. Runs on the tick task; requests itself
    /// again when call_mutex_ is busy.
    void closeUiForLock();

    /// Release every host resource the plugin holds (sleep inhibitor, then the
    /// unload hook of every host API family in kUnloadHooks, then prerequisites)
    /// and unload the WASM instance. A plugin in active_ or background_ leaves
    /// its slot before the first release and is destroyed on return; one in
    /// neither stays the caller's. Does NOT call plugin_on_exit. A release hook
    /// may run code of another loaded plugin, which may unload that plugin.
    /// Caller must hold call_mutex_.
    /// \param runWasmDeinit run the plugin's own plugin_deinit first; pass false
    ///        for a trapped instance (no further WASM execution on a faulted module).
    void teardownPlugin(Plugin& p, bool runWasmDeinit);

    /// Take `p` out of active_ or background_; nullptr if it is in neither.
    std::unique_ptr<Plugin> takeLoaded(const Plugin& p);

    /// Call `fn` on the background plugins. `fn` may unload any of them.
    /// Caller must hold call_mutex_.
    template <typename Fn>
    void forEachBackground(Fn&& fn)
    {
        for (size_t i = 0; i < background_.size();) {
            const Plugin* p = background_[i].get();
            fn(*background_[i]);
            if (i < background_.size() && background_[i].get() == p) ++i;
        }
    }

    /// Run plugin_on_enter of `p`, which counts as the foreground plugin
    /// meanwhile. \return false if the export is missing or trapped.
    bool callOnEnter(Plugin& p, int32_t& rc);

    /// Take the foreground plugin out of active_: run plugin_on_exit, pop its
    /// views down to pluginBaseDepth() (unlocked badge only) and reset the
    /// plugin UI state, then demote it to the background if `demote` is set and
    /// it asked to stay resident, else tear it down. A trap in plugin_on_exit
    /// tears it down without plugin_deinit. The views below the plugin stay, so
    /// retiring never reaches the root view (which locks the badge).
    /// Caller must hold call_mutex_ and active_.
    void retireActive(bool demote);

    /// Reads installed plugin `id` into `image` and checks that it may be
    /// loaded: its manifest parses, the user confirmed exactly the files read
    /// (noted in the message index), and its capabilities pass and collide with
    /// no other installed plugin. An unconfirmed plugin that shares a message
    /// type with a confirmed one (messageTypeRival()) is CapabilityRejected, so
    /// the user is never asked to confirm it.
    StartResult checkLoadable(const std::string& id, PluginImage& image);

    /// Installed plugin with confirmed permissions that declares one of the
    /// message types of `mf`, the manifest of plugin `id`, or empty.
    [[nodiscard]] std::string messageTypeRival(const std::string& id, const PluginManifest& mf) const;

    /// Installed plugin with confirmed permissions that keeps plugin `id` from
    /// owning NVS namespace `ns` (nvsNamespaceConflict()), or empty.
    [[nodiscard]] std::string confirmedNamespaceRival(const std::string& id, const std::string& ns) const;

    /// Unload every background plugin kept only for its residency (autoloaded,
    /// demoted from the foreground, or kept by releaseCommandLoad) that has dropped the
    /// residency since. Tick task only, between plugin calls; skips the round
    /// while a plugin call runs.
    void unloadDroppedResidents();

    /// Queue the unload of plugin `id` (nullptr: of every plugin) for the tick
    /// task and terminate the plugin call that holds call_mutex_ when it
    /// belongs to that plugin (any plugin for nullptr). A terminated call traps
    /// at its next branch or host-call return, and the tick task unloads the
    /// plugin. Called without call_mutex_.
    void queueUnload(const std::string* id);
    /// Run the unloads queueUnload recorded. Tick task only.
    void runQueuedUnloads();

    /// Loaded plugin (foreground or background) with `id`, or nullptr.
    /// Caller holds call_mutex_ or list_mutex_.
    [[nodiscard]] Plugin*       findLoaded(const std::string& id) const;
    /// `p` if it is a loaded plugin, else nullptr (compares only, never
    /// dereferences `p`). Caller holds call_mutex_ or list_mutex_.
    [[nodiscard]] const Plugin* findLoaded(const Plugin* p) const;
    /// Holds list_mutex_ for the lifetime of the returned guard.
    [[nodiscard]] cdc::core::MutexGuard listGuard() const;

    /// Verbose-log a trapped plugin and force-unload it from whichever slot holds
    /// it (skips further WASM: no plugin_on_exit, no plugin_deinit); `p` is
    /// destroyed. Caller must hold call_mutex_ and iterate background_ only with
    /// forEachBackground().
    /// While a call of the plugin is still running (the trap was in a nested
    /// call), only logs: that call traps as well and its caller unloads.
    /// \param fn Name of the export that trapped, for the diagnostic banner.
    void handleTrap(Plugin& p, const char* fn);

    /// Load, init and run prerequisites for a plugin straight into the
    /// background slot (headless: no foreground view, no plugin_on_enter).
    /// \p image comes from checkLoadable().
    /// Caller must hold call_mutex_. Returns StartResult::Ok on success.
    StartResult loadIntoBackground(const std::string& id, PluginImage image);

    /// At boot, start every installed plugin whose manifest declares
    /// `capabilities.autoload` as a resident background instance. Plugins
    /// without the flag stay unloaded until the user starts them manually.
    /// Skipped for the boot after a crash or watchdog restart. Runs on the main
    /// task; a plugin that blocks is ended by the limits of PluginCallLimit.h.
    void loadAutoloadPlugins();

    /// Rebuild the MIME-type -> plugin-id index from the installed manifests
    /// that pass CapabilityChecker::validate().
    void rebuildMessageIndex();
    /// Index entry of `mime`, that of a confirmed plugin first, or -1. Caller
    /// holds msg_index_mutex_.
    [[nodiscard]] int messageIndexFind(const char* mime) const;
    /// Gives each trigger to the plugin that uartTriggerOwner() and
    /// gpioTriggerOwner() pick.
    /// Caller holds msg_index_mutex_.
    void applyTriggerOwners();
    /// Records in the message index whether plugin `id` has confirmed permissions.
    void noteConfirmed(const std::string& id, bool confirmed);
    /// Throttled refresh of the message index when the installed set changed
    /// or requestIndexRefresh() asked for it.
    void maybeRefreshMessageIndex();

    std::unique_ptr<Plugin>              active_;       // foreground (user-visible)
    const Plugin*                        entering_ = nullptr;  // in plugin_on_enter, see isForeground
    std::vector<std::unique_ptr<Plugin>> background_;   // resident plugins: kept after exit, autoload, message receivers
    std::string                          pending_cmd_;  // buffered for plugin_on_cmd pull
    CmdReply*                            cmd_reply_ = nullptr;  // set only during dispatchCmd
    void*                                tick_task_  = nullptr;  // FreeRTOS TaskHandle_t
    void*                                call_mutex_ = nullptr;  // FreeRTOS SemaphoreHandle_t
    // Guards pending_unloads_/pending_unload_all_ and orders Plugin::terminate
    // of the running plugin before its Plugin::unload (teardownPlugin).
    void*                                run_mutex_  = nullptr;  // FreeRTOS SemaphoreHandle_t
    std::vector<std::string>             pending_unloads_;
    // Guards every change of active_/background_ (writers also hold
    // call_mutex_) and the readers on other tasks (the public getters and
    // getLockscreenItems). Held only briefly, never across a plugin call.
    void*                                list_mutex_ = nullptr;  // FreeRTOS SemaphoreHandle_t
    bool                                 pending_unload_all_ = false;
    volatile bool                        tick_stop_  = false;
    std::atomic<bool>                    pending_stop_{false};
    bool initialised_ = false;
    uint8_t                              plugin_base_depth_ = 0;

    // MIME-type -> plugin-id index for auto-starting handler plugins on demand.
    // Guarded by msg_index_mutex_ (read from the BLE host task). Parallel arrays.
    void*                    msg_index_mutex_ = nullptr;  // FreeRTOS SemaphoreHandle_t
    std::vector<std::string> msg_index_mime_;
    std::vector<std::string> msg_index_id_;
    std::vector<std::string> msg_index_name_;       // display name of msg_index_id_
    std::vector<bool>        msg_index_confirmed_;  // permissions confirmed
    // External-feature -> plugin-id index, rebuilt together with the MIME index
    // and guarded by the same mutex. Parallel arrays.
    std::vector<std::string> feat_index_name_;
    std::vector<std::string> feat_index_id_;
    std::vector<bool>        feat_index_confirmed_;  // permissions confirmed
    /// Plugins with a trigger, rebuilt together with the index and guarded by the same mutex.
    std::vector<TriggerCandidate> trigger_index_;
    std::atomic<bool>        index_dirty_{false};
    std::string              installed_sig_;
    uint32_t                 last_index_refresh_ms_ = 0;
};

}  // namespace cdc::plugin_manager
