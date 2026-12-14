#include "plugin_manager/Plugin.h"
#include "plugin_manager/CapabilityChecker.h"
#include "plugin_manager/PluginStorage.h"
#include "plugin_manager/host_api.h"
#include "cdc_core/JsonScan.h"
#include "cdc_core/Raii.h"
#include "cdc_core/feature_flags.h"
#include "cdc_ui/I18n.h"
#include "cJSON.h"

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
#include <cstdio>
#include <cstring>
#include <iterator>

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

// Per-call WASM instruction budget. Caps a runaway or hostile guest loop so the
// call traps with an exception and returns instead of hanging the plugin tick
// task forever. Generous enough that legitimate per-tick work (e.g. a few Olm
// session establishes in one tick) never reaches it. Host functions do not
// count against it.
constexpr int kInstrLimit = 500'000'000;

// WebAssembly page size in KB.
constexpr uint32_t kWasmPageKb = 64;

// Native module the plugin manager registers the host API under (WamrImports.cpp).
constexpr char kHostModule[] = "cdc";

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
// firmware provides.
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

// WASM bytecode can be hundreds of KB. Keep it in PSRAM so it does not chew
// into internal SRAM, which is the project-wide bottleneck (see CLAUDE.md).
[[nodiscard]] bool load_bytecode_psram(const std::string& path,
                                       PsramUniquePtr<uint8_t>& out,
                                       std::size_t& out_len)
{
    out.reset();
    out_len = 0;

    auto fp = ::cdc::core::openFile(path.c_str(), "rb");
    if (!fp) return false;
    std::fseek(fp.get(), 0, SEEK_END);
    long n = std::ftell(fp.get());
    if (n <= 0) return false;
    std::fseek(fp.get(), 0, SEEK_SET);

    auto buf = psramAlloc<uint8_t>(static_cast<std::size_t>(n));
    if (!buf) return false;

    if (std::fread(buf.get(), 1, n, fp.get()) != static_cast<std::size_t>(n)) {
        return false;
    }
    out     = std::move(buf);
    out_len = static_cast<std::size_t>(n);
    return true;
}

constexpr std::size_t kMaxLifecycleParams = 3;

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

bool Plugin::load(const std::string& id, const PluginManifest& manifest)
{
    id_       = id;
    manifest_ = manifest;

    if (!load_bytecode_psram(PluginStorage::binaryPath(id), bytecode_, bytecode_len_)) {
        plg_log_error("plugin: failed to read plugin binary into PSRAM");
        return false;
    }

#if !FEATURE_PLUGIN_AOT
    // WAMR auto-detects AOT images by header; without the AOT feature only
    // sandboxed bytecode may run, whatever the file is called.
    if (wasm_runtime_get_file_package_type(bytecode_.get(), static_cast<uint32_t>(bytecode_len_))
        != Wasm_Module_Bytecode) {
        plg_log_error("plugin: native AOT images are not accepted (FEATURE_PLUGIN_AOT=0)");
        unload();
        return false;
    }
#endif

    char err_buf[128] = {0};
    module_.reset(wasm_runtime_load(bytecode_.get(),
                                    static_cast<uint32_t>(bytecode_len_),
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
    if (runsCodeOnInstantiate(module_.get(), bytecode_.get(), bytecode_len_)) {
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

    if (!requiredApiSupported()) {
        unload();
        return false;
    }
    return true;
}

bool Plugin::requiredApiSupported()
{
    int32_t major = 0;
    int32_t minor = 0;
    if (!callI("plugin_required_api_major", {}, &major) ||
        !callI("plugin_required_api_minor", {}, &minor)) {
        plg_log_error("plugin: plugin_required_api_major/_minor missing or trapped");
        return false;
    }
    const auto api_major = static_cast<uint16_t>(major);
    const auto api_minor = static_cast<uint16_t>(minor);
    if (!hostApiLevelSupported(api_major, api_minor)) {
        char buf[96];
        std::snprintf(buf, sizeof(buf), "plugin: needs host API %u.%u, firmware provides %s",
                      api_major, api_minor, HOST_API_LEVEL_STR);
        plg_log_error(buf);
        return false;
    }
    return true;
}

void Plugin::terminate() noexcept
{
    if (module_inst_) wasm_runtime_terminate(module_inst_.get());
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
    bytecode_.reset();
    bytecode_len_ = 0;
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
        const bool returned = wasm_runtime_call_wasm(exec_env_.get(), fn, argc, argv);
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
    return ok;
}

bool Plugin::loadLangOverlay(const char* path)
{
    langOverlay_.clear();
    langOverlayLang_.clear();

    std::string default_path;
    if (!path || !*path) {
        default_path = PluginStorage::langPath(id_);
        path = default_path.c_str();
    }

    auto fp = ::cdc::core::openFile(path, "rb");
    if (!fp) return false;

    std::fseek(fp.get(), 0, SEEK_END);
    long size = std::ftell(fp.get());
    std::fseek(fp.get(), 0, SEEK_SET);
    if (size <= 0 || size > 256 * 1024) {
        plg_log_warn("plugin: lang file size invalid");
        return false;
    }

    auto buf = ::cdc::core::psramAlloc<char>(static_cast<std::size_t>(size) + 1);
    if (!buf) return false;
    if (std::fread(buf.get(), 1, size, fp.get()) != static_cast<size_t>(size)) {
        return false;
    }
    buf.get()[size] = '\0';
    if (!cdc::core::jsonDepthWithinLimit(buf.get(), static_cast<std::size_t>(size))) {
        plg_log_warn("plugin: lang file nested too deep");
        return false;
    }

    cJSON* root = cJSON_Parse(buf.get());
    if (!root) {
        plg_log_warn("plugin: lang file JSON parse failed");
        return false;
    }

    cJSON* translations = cJSON_GetObjectItemCaseSensitive(root, "translations");
    if (!translations || !cJSON_IsObject(translations)) {
        cJSON_Delete(root);
        return false;
    }

    const std::string& active = ::cdc::ui::I18n::instance().getLanguageCode();
    if (active == "en") {
        cJSON_Delete(root);
        return true;
    }

    cJSON* lang_obj = cJSON_GetObjectItemCaseSensitive(translations, active.c_str());
    if (!lang_obj || !cJSON_IsObject(lang_obj)) {
        cJSON_Delete(root);
        return true;
    }

    cJSON* entry = nullptr;
    cJSON_ArrayForEach(entry, lang_obj) {
        if (!cJSON_IsString(entry) || !entry->string || !entry->valuestring) continue;
        langOverlay_.push_back({entry->string, entry->valuestring});
    }
    std::sort(langOverlay_.begin(), langOverlay_.end(),
              [](const OverlayEntry& a, const OverlayEntry& b) {
                  return a.key < b.key;
              });
    langOverlayLang_ = active;

    cJSON_Delete(root);
    return true;
}

const char* Plugin::trKey(const char* key) const noexcept
{
    if (!key || langOverlay_.empty()) return nullptr;
    auto it = std::lower_bound(
        langOverlay_.begin(), langOverlay_.end(), key,
        [](const OverlayEntry& e, const char* k) { return e.key < k; });
    if (it != langOverlay_.end() && it->key == key) return it->value.c_str();
    return nullptr;
}

}  // namespace cdc::plugin_manager
