/**
 * \file Plugin.h
 * \brief Owned WAMR module instance + per-plugin state.
 *
 * One Plugin object exists per currently running plugin. Holds the loaded
 * bytecode buffer (in PSRAM), the WAMR module + instance handles, the parsed
 * manifest, and the list of host resources (WiFi, BLE, GPIO pins, ...) that
 * were acquired during prerequisite setup so they can be released in reverse
 * order on exit. All owned resources use RAII wrappers - the destructor is
 * the only cleanup path.
 */

#pragma once

#include "plugin_manager/PluginManifest.h"
#include "plugin_manager/Raii.h"

#include <cstddef>
#include <cstdint>
#include <initializer_list>
#include <memory>
#include <set>
#include <string>
#include <vector>

// Forward-declare WAMR types here so consumers of this header don't pull in
// wasm_export.h (which clashes with cdc_log's log_level_t).
struct WASMModuleCommon;
struct WASMModuleInstanceCommon;
struct WASMExecEnv;

namespace cdc::plugin_manager {

struct WasmModuleDeleter {
    void operator()(WASMModuleCommon* m) const noexcept;
};
struct WasmInstanceDeleter {
    void operator()(WASMModuleInstanceCommon* m) const noexcept;
};
struct WasmExecEnvDeleter {
    void operator()(WASMExecEnv* e) const noexcept;
};

using WasmModulePtr   = std::unique_ptr<WASMModuleCommon, WasmModuleDeleter>;
using WasmInstancePtr = std::unique_ptr<WASMModuleInstanceCommon, WasmInstanceDeleter>;
using WasmExecEnvPtr  = std::unique_ptr<WASMExecEnv, WasmExecEnvDeleter>;

/// The files of one plugin as read together from the volume: what the approval
/// check covers is what Plugin::load() runs.
struct PluginImage {
    PluginManifest manifest;
    std::string    binary;
};

class Plugin {
public:
    Plugin() noexcept;
    ~Plugin();

    Plugin(const Plugin&)            = delete;
    Plugin& operator=(const Plugin&) = delete;
    Plugin(Plugin&&) noexcept            = default;
    Plugin& operator=(Plugin&&) noexcept = default;

    /**
     * \brief Take the bytecode of \p image + instantiate the module. Does NOT run plugin_init
     *        yet - the manager handles ordering of init + prerequisites.
     *        The manifest's linear_memory_kb, rounded up to whole 64 KB pages,
     *        caps the linear memory (memory.grow beyond it returns -1).
     *        Fails if the module imports anything other than host functions of
     *        the `cdc` module with at most one result, has a start function or a __wasm_call_ctors /
     *        __post_instantiate export, starts with more linear memory than
     *        the cap, if a lifecycle export the host calls has a type other than
     *        the one in plugin_lifecycle.h, or if plugin_required_api_major /
     *        _minor are missing or, with the optional _patch, name a host API
     *        level this firmware does not provide (hostApiLevelSupported).
     *        These version exports are module code with the whole host API, so
     *        after a failure the caller releases the plugin's host resources
     *        (PluginManager::teardownPlugin).
     */
    [[nodiscard]] bool load(const std::string& id, PluginImage image);

    /// Zero the linear memory, destroy the WAMR instance and free the
    /// bytecode buffer. Idempotent.
    void unload() noexcept;

    /**
     * \brief Call a lifecycle export of plugin_lifecycle.h by name.
     *
     * A host function may re-enter the running instance (a nested call). A
     * trap in a nested call stays pending: the instance runs no further export,
     * and the outer call traps as soon as the host function returns.
     * A call that exceeds the limits of PluginCallLimit.h traps with "call
     * time limit exceeded".
     *
     * \param name Lifecycle export name.
     * \param args Argument cells; an i64 parameter takes two, low word first.
     * \param out_i32 Receives the i32 return value when non-null.
     * \return false if name is not a lifecycle export, the export is missing
     *         or the call trapped.
     */
    [[nodiscard]] bool callI(const char* name,
                             std::initializer_list<int32_t> args = {},
                             int32_t* out_i32 = nullptr);

    /// Make the running (or next) call of this instance trap with \p reason.
    /// Safe from another task while that call runs. The fast interpreter
    /// notices it at the next branch or function call and when a host function
    /// returns (WAMR_BUILD_THREAD_MGR).
    void terminate(const char* reason) noexcept;

    /// True while a callI() of this instance is running.
    [[nodiscard]] bool inCall() const noexcept { return call_depth_ > 0; }

    [[nodiscard]] bool hasExport(const char* name) const;

    /// True if the most recent callI() failed because the WASM module trapped
    /// or a nested trap was still pending (as opposed to a missing export).
    /// Reset on every callI().
    [[nodiscard]] bool lastCallTrapped() const noexcept { return last_call_trapped_; }

    /// WAMR exception text captured by the last trapping callI(). Empty string
    /// if the last call did not trap.
    [[nodiscard]] const char* lastTrapMessage() const noexcept { return last_trap_; }

    [[nodiscard]] const PluginManifest& manifest() const noexcept { return manifest_; }
    [[nodiscard]] const std::string&    id()       const noexcept { return id_; }
    [[nodiscard]] bool                  isLoaded() const noexcept
    {
        return module_inst_ != nullptr;
    }

    /**
     * \brief Load the plugin's translation overlay from disk, see readLangTable().
     *
     * Keeps the UI language's key/value pairs for lookup via `trKey()`. A
     * missing or invalid file is non-fatal: lookups fall back to the
     * manifest's strings.
     *
     * \param path Filesystem path, defaults to PluginStorage::langPath(id).
     * \return false for a missing or invalid file.
     */
    bool loadLangOverlay(const char* path = nullptr);

    /**
     * \brief Look up a plugin-local translation key in the loaded overlay.
     * \param key Plugin-local key (e.g. "toggle_ok").
     * \return Pointer into the overlay storage, or nullptr if not found.
     *         Stable until the next `loadLangOverlay()` call.
     */
    [[nodiscard]] const char* trKey(const char* key) const noexcept;

    /**
     * \brief Reads the entries of language \p lang from the translation file
     *        at \p path (parseLangTable()).
     * \param out Receives the entries; empty for "en", whose texts the
     *        manifest holds, and for a missing or invalid file.
     * \return false for a missing or invalid file of a language other than "en".
     */
    static bool readLangTable(const std::string& path, const std::string& lang, LangTable& out);

    // Resources acquired during prerequisite setup; released in reverse order
    // by PluginManager on exit. Stored as opaque prerequisite names for now.
    std::vector<std::string> acquired_prereqs;

    /// WiFi holds taken with host_wifi_request and not yet released; the
    /// unload hook returns the rest.
    uint32_t wifi_holds = 0;

    /// Whether the plugin has asked (via host_set_resident) to stay loaded in
    /// the background. A `background`/`autoload` capability is only permission;
    /// the plugin must set this to actually remain resident. Default false.
    [[nodiscard]] bool residentRequested() const noexcept { return resident_requested_; }
    void setResidentRequested(bool on) noexcept { resident_requested_ = on; }

    /// In the background slot only for its residency (autoloaded, demoted from
    /// the foreground, or kept after a PLUGIN CMD): the tick task unloads it
    /// once it drops the residency. A user start clears it.
    bool kept_for_residency = false;

private:
    /// The plugin binary as WAMR takes it.
    uint8_t* bytecodeData() { return reinterpret_cast<uint8_t*>(bytecode_.data()); }

    /// Read plugin_required_api_major/_minor/_patch (0 without the export)
    /// and check them against the host.
    [[nodiscard]] bool requiredApiSupported();

    std::string             id_;
    PluginManifest          manifest_;
    /// The plugin binary; WAMR reads it while the module is loaded.
    std::string             bytecode_;
    WasmModulePtr           module_;
    WasmInstancePtr         module_inst_;
    WasmExecEnvPtr          exec_env_;

    // Per-plugin translation overlay, sorted by key. Loaded from `<id>.lang`.
    // Active language only; reload on language switch.
    LangTable                 langOverlay_;
    std::string               langOverlayLang_;

    std::set<std::string>     missingExports_;

    uint32_t call_depth_    = 0;   // callI() frames of this instance on the stack
    bool last_call_trapped_ = false;
    bool resident_requested_ = false;
    char last_trap_[160]    = {0};
};

}  // namespace cdc::plugin_manager
