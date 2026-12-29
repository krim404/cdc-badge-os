#pragma once

// Compile-time module default-enabled map (edit before build)
//
// Lists every module with its factory-default activation state for a fresh
// install (no NVS entry yet). User toggles persist independently in NVS and
// are not affected by this map.
//
// Module names must match the module runtime name (IModule::getName()), which
// also matches the entry in main/CMakeLists.txt MODULES. The generated
// modules_init.gen.h fails the build when the map and MODULES differ.

namespace cdc::module_defaults {

// X("module_name", default_enabled)
#define MODULE_DEFAULT_MAP(X) \
    X("mod_2fa",        true)  \
    X("mod_fido2",      true)  \
    X("mod_password",   true)  \
    X("mod_gpg",        true)  \
    X("mod_piv",        true)  \
    X("mod_hsmauth",    true)  \
    X("mod_sao",        true)  \
    X("mod_rtc",        true)  \
    X("mod_vcard",      true)  \
    X("mod_ble_serial", false) \
    X("mod_nvsedit",    true)  \
    X("mod_blehid",     true)  \
    X("mod_blekbd",     true)  \
    X("mod_usbhid",     false) \
    X("mod_otphid",     false) \
    X("mod_vfat",       true)  \
    X("mod_browser",    true)  \
    X("mod_msc",        false)

struct ModuleDefault {
    const char* name;
    bool enabled;
};

#define MODULE_DEFAULT_ENTRY(n, en) { n, en },
inline constexpr ModuleDefault kModuleDefaults[] = {
    MODULE_DEFAULT_MAP(MODULE_DEFAULT_ENTRY)
};
#undef MODULE_DEFAULT_ENTRY

constexpr bool sameName(const char* a, const char* b) {
    while (*a != '\0' && *a == *b) {
        ++a;
        ++b;
    }
    return *a == *b;
}

/// Returns the map entry for a module name, or nullptr if the name is not listed.
constexpr const ModuleDefault* findModuleDefault(const char* name) {
    for (const auto& e : kModuleDefaults) {
        if (sameName(e.name, name)) return &e;
    }
    return nullptr;
}

/// True if a module name has an entry in the map.
constexpr bool isListed(const char* name) {
    return findModuleDefault(name) != nullptr;
}

} // namespace cdc::module_defaults
