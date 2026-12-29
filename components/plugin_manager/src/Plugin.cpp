#include "plugin_manager/Plugin.h"
#include "plugin_manager/CapabilityChecker.h"
#include "plugin_manager/PluginStorage.h"
#include "plugin_manager/PluginUiState.h"
#include "plugin_manager/host_api.h"
#include "PluginCallGuard.h"
#include "cdc_core/Raii.h"
#include "cdc_core/feature_flags.h"
#include "cdc_ui/I18n.h"
#include "cdc_ui/PsramCjson.h"

extern "C" {
#include "wasm_export.h"
void plg_log_debug(const char* msg);
void plg_log_info (const char* msg);
void plg_log_warn (const char* msg);
void plg_log_error(const char* msg);
void plg_set_active_plugin(void* plugin);
void* plg_get_active_plugin(void);
}

#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <iterator>
#include <utility>

namespace cdc::plugin_manager {

void WasmModuleDeleter::operator()(WASMModuleCommon* m) const noexcept
{
    if (m) wasm_runtime_unload(m);
}

void WasmInstanceDeleter::operator()(WASMModuleInstanceCommon* m) const noexcept
{
    if (m) wasm_runtime_deinstantiate(m);
}

void WasmExecEnvDeleter::operator()(WASMExecEnv* e) const noexcept
{
    if (e) wasm_runtime_destroy_exec_env(e);
}

Plugin::Plugin() noexcept = default;
Plugin::~Plugin()         = default;

namespace {

// Per-call WASM instruction budget, a second bound next to the time limits of
// PluginCallGuard. Host functions do not count against it. Generous enough that
// legitimate per-tick work (e.g. a few Olm session establishes in one tick)
// never reaches it.
constexpr int kInstrLimit = 500'000'000;

// WebAssembly page size in KB.
constexpr uint32_t kWasmPageKb = 64;

// Native module the plugin manager registers the host API under (WamrImports.cpp).
constexpr char kHostModule[] = "cdc";

// Most results a host function returns.
constexpr uint32_t kMaxHostResults = 1;

// Section id of the WebAssembly start section and size of the module header
// (magic + version).
constexpr uint8_t     kStartSectionId = 8;
constexpr std::size_t kWasmHeaderLen  = 8;

// Exports WAMR runs on its own while it instantiates a module.
constexpr const char* kInstantiationExports[] = {"__post_instantiate", "__wasm_call_ctors"};

// Reads one unsigned LEB128 u32 at code[pos]; false if it runs past len.
[[nodiscard]] bool readLeb32(const uint8_t* code, std::size_t len, std::size_t& pos, uint32_t& out)
{
    constexpr uint32_t kMaxShift = 35;   // a u32 takes at most 5 LEB128 bytes
    out = 0;
    for (uint32_t shift = 0; shift < kMaxShift && pos < len; shift += 7) {
        const uint8_t b = code[pos++];
        out |= static_cast<uint32_t>(b & 0x7F) << shift;
        if (!(b & 0x80)) return true;
    }
    return false;
}

// True if the WebAssembly bytecode carries a start section.
[[nodiscard]] bool hasStartSection(const uint8_t* code, std::size_t len)
{
    std::size_t pos = kWasmHeaderLen;
    while (pos < len) {
        const uint8_t id = code[pos++];
        uint32_t size = 0;
        if (!readLeb32(code, len, pos, size) || size > len - pos) return false;
        if (id == kStartSectionId) return true;
        pos += size;
    }
    return false;
}

// True if WAMR would run module code while instantiating: a start section or
// one of the instantiation exports. Such code would run before plugin_init,
// without an active plugin and without the instruction budget.
[[nodiscard]] bool runsCodeOnInstantiate(wasm_module_t module, const uint8_t* code, std::size_t len)
{
    if (wasm_runtime_get_file_package_type(code, static_cast<uint32_t>(len)) == Wasm_Module_Bytecode &&
        hasStartSection(code, len)) {
        return true;
    }
    const int32_t n = wasm_runtime_get_export_count(module);
    for (int32_t i = 0; i < n; ++i) {
        wasm_export_t e;
        wasm_runtime_get_export_type(module, i, &e);
        for (const char* name : kInstantiationExports) {
            if (std::strcmp(e.name, name) == 0) return true;
        }
    }
    return false;
}

// True if every import is a host function of the `cdc` module that the
// firmware provides, declared with at most one result.
[[nodiscard]] bool importsResolved(wasm_module_t module)
{
    const int32_t n = wasm_runtime_get_import_count(module);
    for (int32_t i = 0; i < n; ++i) {
        wasm_import_t imp;
        wasm_runtime_get_import_type(module, i, &imp);
        if (imp.kind != WASM_IMPORT_EXPORT_KIND_FUNC || !imp.linked ||
            std::strcmp(imp.module_name, kHostModule) != 0) {
            char buf[128];
            std::snprintf(buf, sizeof(buf), "plugin: import '%s.%s' is not a host function",
                          imp.module_name, imp.name);
            plg_log_error(buf);
            return false;
        }
        // The signature check of WAMR covers the first result only.
        if (wasm_func_type_get_result_count(imp.u.func_type) > kMaxHostResults) {
            char buf[128];
            std::snprintf(buf, sizeof(buf), "plugin: import '%s' declares more than one result", imp.name);
            plg_log_error(buf);
            return false;
        }
    }
    return true;
}

// Size of the instance's default linear memory in bytes, 0 without one. WAMR
// folds the memory of a module without memory.grow into one page of the whole
// size, so pages alone do not give the size.
[[nodiscard]] uint64_t linearMemoryBytes(wasm_module_inst_t inst)
{
    wasm_memory_inst_t mem = wasm_runtime_get_default_memory(inst);
    return mem ? wasm_memory_get_cur_page_count(mem) * wasm_memory_get_bytes_per_page(mem) : 0;
}

constexpr std::size_t kMaxLifecycleParams = 3;
/// Largest plugin language file in bytes.
constexpr std::size_t kMaxLangFileBytes = 256 * 1024;

// Wasm type of a lifecycle export the host calls. Every one returns one i32.
struct LifecycleExport {
    const char*    name;
    uint32_t       param_count;
    wasm_valkind_t params[kMaxLifecycleParams];
};

// The exports of plugin_lifecycle.h that the host calls, with their Wasm types.
constexpr LifecycleExport kLifecycleExports[] = {
    {"plugin_required_api_major", 0, {}},
    {"plugin_required_api_minor", 0, {}},
    {"plugin_required_api_patch", 0, {}},
    {"plugin_init",      0, {}},
    {"plugin_deinit",    0, {}},
    {"plugin_on_enter",  0, {}},
    {"plugin_on_exit",   0, {}},
    {"plugin_on_action", 3, {WASM_I32, WASM_I32, WASM_I32}},
    {"plugin_on_button", 1, {WASM_I32}},
    {"plugin_on_event",  2, {WASM_I32, WASM_I32}},
    {"plugin_on_tick",   1, {WASM_I64}},
    {"plugin_on_cmd",    1, {WASM_I32}},
    {"plugin_on_prerequisite_failed", 2, {WASM_I32, WASM_I32}},
};

[[nodiscard]] bool isLifecycleExport(const char* name)
{
    return std::any_of(std::begin(kLifecycleExports), std::end(kLifecycleExports),
                       [name](const LifecycleExport& e) { return std::strcmp(e.name, name) == 0; });
}

[[nodiscard]] bool hasLifecycleType(wasm_module_inst_t inst, wasm_function_inst_t fn,
                                    const LifecycleExport& e)
{
    if (wasm_func_get_param_count(fn, inst) != e.param_count ||
        wasm_func_get_result_count(fn, inst) != 1) {
        return false;
    }
    wasm_valkind_t params[kMaxLifecycleParams];
    wasm_valkind_t result;
    wasm_func_get_param_types(fn, inst, params);
    wasm_func_get_result_types(fn, inst, &result);
    return result == WASM_I32 && std::equal(params, params + e.param_count, e.params);
}

// True if every lifecycle export the module provides has the type the host calls it with.
[[nodiscard]] bool lifecycleExportsValid(wasm_module_inst_t inst)
{
    for (const auto& e : kLifecycleExports) {
        wasm_function_inst_t fn = wasm_runtime_lookup_function(inst, e.name);
        if (fn && !hasLifecycleType(inst, fn, e)) {
            char buf[96];
            std::snprintf(buf, sizeof(buf), "plugin: export '%s' has the wrong type", e.name);
            plg_log_error(buf);
            return false;
        }
    }
    return true;
}

}  // namespace

bool Plugin::load(const std::string& id, PluginImage image)
{
    id_       = id;
    manifest_ = std::move(image.manifest);
    bytecode_ = std::move(image.binary);

#if !FEATURE_PLUGIN_AOT
    // WAMR auto-detects AOT images by header; without the AOT feature only
    // sandboxed bytecode may run, whatever the file is called.
    if (wasm_runtime_get_file_package_type(bytecodeData(), static_cast<uint32_t>(bytecode_.size()))
        != Wasm_Module_Bytecode) {
        plg_log_error("plugin: native AOT images are not accepted (FEATURE_PLUGIN_AOT=0)");
        unload();
        return false;
    }
#endif

    char err_buf[128] = {0};
    module_.reset(wasm_runtime_load(bytecodeData(),
                                    static_cast<uint32_t>(bytecode_.size()),
                                    err_buf, sizeof(err_buf)));
    if (!module_) {
        plg_log_error("plugin: wasm_runtime_load failed");
        plg_log_error(err_buf);
        unload();
        return false;
    }

    if (!importsResolved(module_.get())) {
        unload();
        return false;
    }
    if (runsCodeOnInstantiate(module_.get(), bytecodeData(), bytecode_.size())) {
        plg_log_error("plugin: modules with a start function or __wasm_call_ctors / "
                      "__post_instantiate export are not accepted");
        unload();
        return false;
    }

    const uint32_t stack_bytes = 64 * 1024;
    // The manifest's linear_memory_kb, rounded up to whole pages, caps the
    // linear memory: memory.grow beyond it returns -1.
    const uint32_t max_pages = (manifest_.linear_memory_kb + kWasmPageKb - 1) / kWasmPageKb;

    InstantiationArgs args{};
    args.default_stack_size = stack_bytes;
    // host_managed_heap_size stays 0: a WAMR app heap would take over
    // __heap_base, which the Rust allocator owns (it grows linear memory
    // with memory.grow itself).
    args.host_managed_heap_size = 0;
    args.max_memory_pages       = max_pages;
    module_inst_.reset(wasm_runtime_instantiate_ex(module_.get(), &args, err_buf, sizeof(err_buf)));
    if (!module_inst_) {
        plg_log_error("plugin: wasm_runtime_instantiate failed");
        plg_log_error(err_buf);
        unload();
        return false;
    }

    // WAMR keeps a module's initial memory even above max_memory_pages.
    constexpr uint64_t kBytesPerKb = 1024;
    if (const uint64_t initial_kb = linearMemoryBytes(module_inst_.get()) / kBytesPerKb;
        initial_kb > static_cast<uint64_t>(max_pages) * kWasmPageKb) {
        char buf[128];
        std::snprintf(buf, sizeof(buf),
                      "plugin: module starts with %u KB linear memory, manifest allows %u KB",
                      static_cast<unsigned>(initial_kb),
                      static_cast<unsigned>(manifest_.linear_memory_kb));
        plg_log_error(buf);
        unload();
        return false;
    }

    if (!lifecycleExportsValid(module_inst_.get())) {
        unload();
        return false;
    }

    exec_env_.reset(wasm_runtime_create_exec_env(module_inst_.get(), stack_bytes));
    if (!exec_env_) {
        plg_log_error("plugin: wasm_runtime_create_exec_env failed");
        unload();
        return false;
    }

    return requiredApiSupported();
}

bool Plugin::requiredApiSupported()
{
    int32_t major = 0;
    int32_t minor = 0;
    int32_t patch = 0;
    if (!callI("plugin_required_api_major", {}, &major) ||
        !callI("plugin_required_api_minor", {}, &minor)) {
        plg_log_error("plugin: plugin_required_api_major/_minor missing or trapped");
        return false;
    }
    if (hasExport("plugin_required_api_patch") && !callI("plugin_required_api_patch", {}, &patch)) {
        plg_log_error("plugin: plugin_required_api_patch trapped");
        return false;
    }
    const HostApiLevel level{static_cast<uint16_t>(major), static_cast<uint16_t>(minor),
                             static_cast<uint16_t>(patch)};
    if (!hostApiLevelSupported(level)) {
        plg_log_error(("plugin: " + hostApiLevelMismatchText(level)).c_str());
        return false;
    }
    return true;
}

void Plugin::terminate(const char* reason) noexcept
{
    if (module_inst_) wasm_runtime_set_exception(module_inst_.get(), reason);
}

bool Plugin::hasExport(const char* name) const
{
    if (!isLoaded() || !name) return false;
    return wasm_runtime_lookup_function(module_inst_.get(), name) != nullptr;
}

void Plugin::unload() noexcept
{
    // RAII order: exec_env -> module_inst -> module -> bytecode.
    exec_env_.reset();
    // Linear memory goes back to the shared heap zeroed.
    if (module_inst_) {
        wasm_memory_inst_t mem = wasm_runtime_get_default_memory(module_inst_.get());
        if (void* base = mem ? wasm_memory_get_base_address(mem) : nullptr) {
            std::memset(base, 0, linearMemoryBytes(module_inst_.get()));
        }
    }
    module_inst_.reset();
    module_.reset();
    std::string().swap(bytecode_);
    acquired_prereqs.clear();
}

bool Plugin::callI(const char* name,
                   std::initializer_list<int32_t> args,
                   int32_t* out_i32)
{
    if (!isLoaded()) return false;

    // callI runs only lifecycle exports, whose types load() has checked.
    if (!isLifecycleExport(name)) {
        char buf[96];
        std::snprintf(buf, sizeof(buf), "plugin: '%s' is not a lifecycle export", name);
        plg_log_error(buf);
        return false;
    }

    // WAMR uses argv as both input slots and the return-value slot, so it
    // must hold at least max(argc, 1) uint32_t.
    constexpr std::size_t kMaxArgs = 8;
    if (args.size() > kMaxArgs) {
        plg_log_error("plugin: callI argument overflow");
        return false;
    }
    uint32_t argv[kMaxArgs + 1] = {0};
    std::size_t i = 0;
    for (int32_t a : args) argv[i++] = static_cast<uint32_t>(a);
    const uint32_t argc = static_cast<uint32_t>(args.size());

    // An instance whose nested call trapped runs nothing until the outermost
    // call has returned with that trap.
    if (wasm_runtime_get_exception(module_inst_.get())) {
        last_call_trapped_ = true;
        return false;
    }

    void* prev_active = plg_get_active_plugin();
    plg_set_active_plugin(this);
    if (!inCall()) PluginUiState::instance().beginPluginCall();
    wasm_runtime_set_instruction_count_limit(exec_env_.get(), kInstrLimit);
    bool ok = true;
    last_call_trapped_ = false;
    wasm_function_inst_t fn = wasm_runtime_lookup_function(module_inst_.get(), name);
    if (!fn) {
        // Optional exports may be missing; a caller that needs one logs the failure.
        if (missingExports_.insert(name).second) {
            char buf[96];
            std::snprintf(buf, sizeof(buf), "plugin: missing export '%s'", name);
            plg_log_debug(buf);
        }
        ok = false;
    } else {
        ++call_depth_;
        bool returned;
        {
            const PluginCallGuard guard(*this, std::strcmp(name, "plugin_on_enter") == 0);
            returned = wasm_runtime_call_wasm(exec_env_.get(), fn, argc, argv);
        }
        // terminate() may strike between the return of the export and the end of the guard.
        returned = returned && !wasm_runtime_get_exception(module_inst_.get());
        --call_depth_;
        if (!returned) {
            const char* exc = wasm_runtime_get_exception(module_inst_.get());
            std::snprintf(last_trap_, sizeof(last_trap_), "%s", exc ? exc : "unknown trap");
            last_call_trapped_ = true;
            char buf[256];
            std::snprintf(buf, sizeof(buf), "plugin: call '%s' failed: %s", name, last_trap_);
            plg_log_error(buf);
            // A nested trap stays set, so the outer call traps as soon as the
            // host function that re-entered the plugin returns.
            if (!inCall()) wasm_runtime_clear_exception(module_inst_.get());
            ok = false;
        } else if (out_i32) {
            *out_i32 = static_cast<int32_t>(argv[0]);
        }
    }
    plg_set_active_plugin(prev_active);
    if (!inCall()) PluginUiState::instance().endPluginCall();
    return ok;
}

bool Plugin::loadLangOverlay(const char* path)
{
    const std::string& active = ::cdc::ui::I18n::instance().getLanguageCode();
    const bool ok = readLangTable(path && *path ? std::string(path) : PluginStorage::langPath(id_),
                                  active, langOverlay_);
    langOverlayLang_ = langOverlay_.empty() ? std::string() : active;
    return ok;
}

bool Plugin::readLangTable(const std::string& path, const std::string& lang, LangTable& out)
{
    out.clear();
    if (lang == "en") return true;

    std::string text;
    if (!::cdc::core::readFile(path.c_str(), kMaxLangFileBytes, text)) {
        plg_log_warn("plugin: lang file missing, unreadable or size invalid");
        return false;
    }
    ::cdc::ui::PsramCjsonScope cjson_psram;
    if (!parseLangTable(text.data(), text.size(), lang, out)) {
        plg_log_warn("plugin: lang file invalid");
        return false;
    }
    return true;
}

const char* Plugin::trKey(const char* key) const noexcept
{
    const std::string* value = findLangEntry(langOverlay_, key);
    return value ? value->c_str() : nullptr;
}

}  // namespace cdc::plugin_manager
