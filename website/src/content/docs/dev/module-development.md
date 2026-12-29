---
title: Developing a module
description: The self-contained module pattern, the single registration point, the IModule/ModuleBase lifecycle, and where views, i18n and NVS belong.
sidebar:
  order: 3
---

A module is a self-contained feature (2FA, FIDO2, password vault, vCard, ...)
that lives entirely under `components/mod_<name>/`. The firmware core never
references a module: modules register themselves at boot and contribute menu
items, views, i18n strings and serial commands from the inside. Deleting a
module folder and removing its name from one CMake list is enough to remove it
completely.

This page uses `mod_sao` as the worked example because it is the smallest
complete module in the tree.

## What a module is

The module contract is the `IModule` interface
(`components/cdc_core/include/cdc_core/IModule.h:55`). `IModule` extends
`IService` (`components/cdc_core/include/cdc_core/IService.h:27`), which defines
the lifecycle every service shares:

| Method | Purpose | Source |
| --- | --- | --- |
| `bool init()` | One-time initialization, called once during boot | `IService.h:35` |
| `bool start()` | Begin operation; callable after `init()` or `stop()` | `IService.h:41` |
| `void stop()` | Reversible stop/cleanup | `IService.h:46` |
| `ServiceState getState() const` | Current lifecycle state | `IService.h:51` |
| `const char* getName() const` | Name for logging and lookup | `IService.h:56` |

The lifecycle states are `UNINITIALIZED`, `INITIALIZED`, `STARTED`, `STOPPED`,
`ERROR` (`IService.h:10`).

`IModule` adds module-specific virtuals on top. `getVersion()` is the only
extra pure-virtual (`IModule.h:77`); the rest are optional overrides with
default no-op or empty implementations:

| Method | Default | Source |
| --- | --- | --- |
| `const char* getVersion() const` | pure virtual (required) | `IModule.h:77` |
| `uint8_t getMenuItems(ModuleMenuItem*, uint8_t)` | returns 0 | `IModule.h:120` |
| `ui::IView* getEntryView()` | returns `nullptr` | `IModule.h:129` |
| `uint8_t getLockScreenContextItems(LockScreenContextItem*, uint8_t)` | returns 0 | `IModule.h:137` |
| `void onUnlock()` / `void onLock()` | no-op | `IModule.h:145`, `IModule.h:153` |
| `void quiesce()`, called for every started module before a full wipe | no-op | `IModule.h` |
| `void onUsbConnect()` / `void onUsbDisconnect()` | no-op | `IModule.h:158`, `IModule.h:164` |
| `void onTick(uint32_t nowMs)` | no-op | `IModule.h:170` |
| `bool exportBackup(cJSON*)` / `BackupResult importBackup(const cJSON*)` | no-op | `IModule.h:100`, `IModule.h:112` |
| `void setSlotRange(const SlotRange&)` / `SlotRequest getSlotRequest() const` | no-op / empty | `IModule.h:176`, `IModule.h:182` |

The `onUnlock`, `onLock`, `onUsbConnect`, `onUsbDisconnect` and `onTick`
callbacks are driven by the registry, which fans the corresponding events out
to every started module (`ModuleRegistry.h:150-159`); `onLock` reaches every
registered module, started or not. The registry also publishes
`SYSTEM_UNLOCK` / `SYSTEM_LOCK` on the `EventBus`. `onUnlock` follows a
successful PIN entry, `onLock` every return to the lock screen (<kbd>N</kbd>
on the unlocked screen, the auto-lock, the anti-block lock). `onLock` runs
synchronously in the lock transition; the `SYSTEM_LOCK` event
is queued and dropped when the queue is full, so work that must not miss a
lock belongs in `onLock`. A module that needs the current state asks
`ModuleRegistry::instance().isLocked()`.
`onUsbConnect` follows the TinyUSB mount callback, which publishes
`POWER_USB_CONNECTED` on the bus. `onUsbDisconnect` follows
`POWER_USB_DISCONNECTED`, which the charger driver publishes when USB input
power is lost (the USB controller does not sense an unplugged cable) and the
TinyUSB unmount callback publishes when the host deconfigures the badge; both
can report the same detach. The main loop forwards both events to the registry.
`onTick` is dispatched once per main-loop iteration.

## ModuleBase: lifecycle boilerplate

Most modules do not implement the state-machine plumbing themselves.
`ModuleBase` (`components/cdc_core/include/cdc_core/ModuleBase.h:20`) is a
non-templated base that stores `state_` and `name_`, implements `getName()`,
`getState()`, and provides standard `start()` / `stop()` transitions:

- `ModuleBase::start()` only succeeds from `INITIALIZED` or `STOPPED` and moves
  to `STARTED` (`ModuleBase.h:49`).
- `ModuleBase::stop()` moves to `STOPPED` (`ModuleBase.h:61`).

A `ModuleBase` subclass implements `init()` (initialization is always
module-specific) and either inherits `start()`/`stop()` unchanged or overrides
them, calling the base for the state transition while adding its own work
(`ModuleBase.h:8-18`).

:::note[mod_sao is a ModuleBase subclass]
The worked example `mod_sao` derives from `core::ModuleBase`
(`components/mod_sao/include/mod_sao/SaoModule.h`) and passes its name to the
base constructor. It inherits `getName()`, `getState()` and `stop()`, implements
`init()` and `getVersion()`, and overrides `start()` to call `ModuleBase::start()`
for the state transition before bringing up its hardware
(`components/mod_sao/src/SaoModule.cpp`).
:::

## The single registration point

Adding a module to the build is one edit: append the component name to the
`MODULES` list in `main/CMakeLists.txt:8`. That list does three things:

1. It is spliced into the `main` component's `REQUIRES` so the module links
   (`main/CMakeLists.txt:30`).
2. CMake generates `modules_init.gen.h` at configure time, emitting an
   `extern "C" void <module>_register();` declaration plus a call inside
   `modules_register_all()` for every entry (`main/CMakeLists.txt:33-49`).
3. Boot calls `modules_register_all()` followed by
   `ModuleRegistry::runAllInitializers()` (`main/main.cpp:520-523`).

Each module must therefore export exactly one C-linkage entry point named
`mod_<name>_register`. For the example:

```cpp
extern "C" void mod_sao_register() {
    cdc::core::ModuleRegistry::instance().registerInitializer([]() {
        auto& module = cdc::mod_sao::SaoModule::instance();
        module.init();
    });
}
```

(`components/mod_sao/src/SaoModule.cpp:80-85`)

The entry point does not initialize the module directly. It registers a
deferred initializer with the registry (`ModuleRegistry.h:42`,
`ModuleRegistry.cpp:37`). All initializers run later, after the system is ready
(NVS, I18n, TropicStorage), from `runAllInitializers()`
(`ModuleRegistry.cpp:51-103`).

:::note[Module init runs after TropicStorage]
Modules read slot-map metadata during their `init()`, so `runAllInitializers()`
requires `TropicStorage` to be `STARTED` and aborts module init otherwise
(`ModuleRegistry.cpp:52-60`). The boot sequence brings TropicStorage up in
`initSystemServices()` before `initModules()` (`main/main.cpp:624`,
`main/main.cpp:631`). This is init ordering, not a security gate: a secure
element that fails to come up is handled one layer down, where the HAL locks the
device instead of letting boot continue.
:::

## Boot order: init, then start

`runAllInitializers()` only calls each module's `init()` (via the registered
initializer). The registry then decides what starts:

1. Run every initializer, which calls `init()` on its module
   (`ModuleRegistry.cpp:64-68`).
2. Verify every registered module has an entry in `module_defaults.h`; a
   `getName()` without an entry is logged as an error (`ModuleRegistry.cpp:72-77`).
3. Load the persisted disabled-module list from NVS
   (`ModuleRegistry.cpp:80`).
4. Stop any disabled module that started itself during `init()`
   (`ModuleRegistry.cpp:86-91`).
5. Call `startModule(i)` for exactly the enabled set
   (`ModuleRegistry.cpp:92-96`).

Inside `init()`, a module registers itself with the registry and reports
`INITIALIZED`. The example:

```cpp
bool SaoModule::init() {
    LOG_I(TAG, "Initializing SAO module");
    registerStrings();
    core::ModuleRegistry::instance().registerModule(this);
    state_ = core::ServiceState::INITIALIZED;
    return true;
}
```

(`components/mod_sao/src/SaoModule.cpp:35-41`)

`registerModule()` stores the instance, applies its slot request and logs the
registration (`ModuleRegistry.cpp:110-134`). Registration is rejected on a
duplicate name (`ModuleRegistry.cpp:122-127`).

### What `start()` and `stop()` own

A disabled module is initialized but never started, so `init()` prepares
private state only. Everything a module offers to the rest of the firmware is
registered in `start()` and withdrawn in `stop()` (`IModule.h`):

| Offered in `start()` | Withdrawn in `stop()` |
|----------------------|-----------------------|
| Typed service: `ServiceRegistry::provide<T>(type, this)` | `ServiceRegistry::withdraw<T>(type, this)` |
| Serial commands: `getCommandRegistry().registerCommand(...)` | `getCommandRegistry().unregisterModule(group)` |
| Message-transfer handler: `MessageTransfer::registerHandler(mime, ...)` | `MessageTransfer::unregisterHandler(mime)` |
| UI hooks: `setHtmlViewer`, `setUrlOpener`, `setImageOpener` | the same setter with `nullptr` |
| GATT services: `IBluetoothController::registerGattService` | `unregisterGattService` |
| CCID applets: `scard_register_applet` | `scard_unregister_applet` |

A disabled or stopped module therefore offers no service, no serial command and
no transfer handler, and a module stopped and started again at runtime (Expert
menu, `MODULE DISABLE` / `MODULE ENABLE`) offers everything again. Entries in
the USB services list (`UsbServiceManager::registerModuleService`) are the
exception: they are registered in `init()`, because that list is how a disabled
USB module is enabled.

CCID applets run on the CCID worker task while module start and stop run on the
main task. The dispatcher (`cdc_scard/applet.h`) holds one lock over its applet
table and every applet callback, so `scard_register_applet` and
`scard_unregister_applet` wait for an APDU in progress. Once
`scard_unregister_applet` returns, the dispatcher never calls that applet again,
and `stop()` may release state the applet uses. A long command (RSA key
generation) therefore delays a module stop until it finishes. Applet callbacks
must not wait for the main task or a lock it holds: a prompt an applet needs is
queued and shown from the module's `onTick()`, as the OATH, OpenPGP and PIV
touch confirmations (`TouchPrompt`) do. An applet module calls `scard_usb_acquire()` and registers its applet
whenever that succeeds; when the USB endpoint budget keeps the CCID interface
out of the descriptor, the CCID entry in USB Services shows it as unavailable
(`[--]`), and selecting the entry retries the registration.

## Default-enabled map

Every module name in `MODULES` must also appear in the compile-time
default-enabled map, `main/module_defaults.h:16`. Each `X("module_name",
default_enabled)` row gives the factory-default activation state for a fresh
install with no NVS toggle yet:

```c
#define MODULE_DEFAULT_MAP(X) \
    X("mod_2fa",        true)  \
    ...
    X("mod_usbhid",     false) \
    X("mod_otphid",     false) \
    X("mod_vfat",       true)  \
    X("mod_browser",    true)  \
    X("mod_msc",        false)
```

(`main/module_defaults.h:16-31`)

The name string must match `IModule::getName()`, which also matches the
`MODULES` entry (`main/module_defaults.h:9-11`). User toggles persist
independently in NVS and do not change this map
(`main/module_defaults.h:5-6`). The generated `modules_init.gen.h` holds a
`static_assert` per `MODULES` entry and one for the map size, so a module
missing from the map, or a map entry without a module, fails the build
(`main/CMakeLists.txt`). A registered module whose `getName()` has no map entry
is logged at error level (`ModuleRegistry.cpp:72-77`).

## What belongs inside the module

Everything a module needs lives in its own component. Nothing module-specific
goes into `cdc_*` core.

### Menu items and views

A module surfaces itself in the UI by returning `ModuleMenuItem` records from
`getMenuItems()`. Each item carries a label, a sort priority, a view factory or
action callback, a `MenuLocation` and a stable `id` (`IModule.h:30-39`). The available
locations are `MAIN_MENU`, `TOOLS_MENU`, `SETTINGS_MENU`, `BLUETOOTH_MENU`,
`WIFI_MENU`, `USB_MENU`, `EXPERT_MENU` (`IModule.h:17-25`). The registry
collects items per location and sorts them by priority
(`ModuleRegistry.h:127`). Pick the location by what the entry is: an app goes
into `MAIN_MENU`, an action or tool into `TOOLS_MENU`, configuration into
`SETTINGS_MENU`, or into the menu of its transport (`BLUETOOTH_MENU`,
`WIFI_MENU`, `USB_MENU`, all under Settings), and an advanced or risky tool
into `EXPERT_MENU`. The example contributes one item under Tools:

```cpp
uint8_t SaoModule::getMenuItems(core::ModuleMenuItem* items, uint8_t maxItems) {
    if (!items || maxItems == 0) return 0;
    items[0] = {
        ui::tr("mod_sao.title"),
        120,
        getInfoView,
        nullptr,
        getName(),
        core::MenuLocation::TOOLS_MENU,
        nullptr,
        "tool.sao"
    };
    return 1;
}
```

(`components/mod_sao/src/SaoModule.cpp:68-81`)

The last field, `id`, is the stable menu action id of the item
(`core::ModuleMenuItem::id`). It must be unique over all menu items, the
built-in ones included, and keep its value across releases: favorites of the
unlocked screen store it, and the menu action registry
(`components/cdc_os_ui/include/cdc_os_ui/MenuActions.h`) resolves it to the
item of a started module. Name it after the place and the action, for example
`tool.2fa`, `tool.passwords`, `usb.msc` or `expert.nvs_editor`. An item
without an id (`nullptr`) cannot become a favorite. See
[ADR-0031](/dev/adr/0031-stable-menu-ids-and-favorites/).

The view factory returns an `IView*` (`IModule.h:32`). The example keeps its
view object static inside the module and fills it on demand
(`SaoModule.cpp:21-28`). Module-specific views live in the module, not in
`cdc_views`; `cdc_views` is only for reusable views (see
[UI framework & display](/dev/ui-framework/)).

### I18n strings

A module ships its English strings as a `static constexpr I18nEntry[]` table and
registers it in `init()` via
`I18n::instance().registerEnglishTable(table, count)`
(`components/cdc_ui/include/cdc_ui/I18n.h:118`). The entries are stored by
pointer, so the table must stay alive for the firmware lifetime; rodata
literals are fine (`I18n.h:108-118`). The example:

```cpp
constexpr ui::I18nEntry kStrings[] = {
    {"mod_sao.title", "SAO"},
};

static void registerStrings() {
    ui::I18n::instance().registerEnglishTable(kStrings, std::size(kStrings));
}
```

(`components/mod_sao/src/SaoModule.cpp:13-19`)

Module keys use the `mod_<name>.*` convention (`I18n.h:28`). At display time
text is looked up with `ui::tr("mod_sao.title")` (`I18n.h:228`). Non-English
translations live in the per-language files of `assets/i18n` (compiled into the
firmware) and the overlay files on the plugins FAT, not in the module (see
[Languages](/power/languages/)). Add the keys of a prompt the user confirms for
security to `SECURITY_TEXT_KEYS` in `components/cdc_ui/src/SecurityTexts.h`, so
that an overlay file cannot change them.

### NVS namespace

Every module name starts with the prefix `"mod_"` (`ModuleRegistry.h:58`), and a
module persists state under an NVS namespace equal to its module name (for
example `mod_vcard`), so a module name has at most 15 characters. When a module
is removed from the build, the registry finds its name neither registered nor in
`module_defaults.h` and erases that namespace on the next boot (`ModuleRegistry.cpp:429-500`), so a
deleted module leaves no orphaned NVS data behind. Data a module keeps in a
namespace with another name is not covered by this cleanup.

## CMakeLists for a module

A module's `CMakeLists.txt` is a normal `idf_component_register` that lists its
sources, its `include` dir and its `REQUIRES`. The example:

```cmake
idf_component_register(
    SRCS
        "src/SaoModule.cpp"
        "src/sao.cpp"
    INCLUDE_DIRS
        "include"
    REQUIRES
        cdc_core
        cdc_ui
        cdc_views
        cdc_hal
        cdc_log
)
```

(`components/mod_sao/CMakeLists.txt:3-15`)

:::caution[BLE-using modules]
This is the BLE-specific case of the general rule that modules reach hardware
only through HAL interfaces, never the driver (see
[Architecture](/dev/architecture/)). BLE is singled out because NimBLE is the
easiest HAL to bypass and the most damaging to bypass: its GAP event handler
must be singular, so a second handler causes connection-state conflicts. A
module that uses Bluetooth must NOT add `bt` to its `REQUIRES` and must not touch
NimBLE directly; it uses `IBluetoothController` only.
:::

## Checklist for a new module

1. Create `components/mod_<name>/` with `CMakeLists.txt`,
   `include/mod_<name>/<Name>Module.h` and `src/<Name>Module.cpp`.
2. Derive the module class from `ModuleBase` (or `IModule`), implement `init()`
   and `getVersion()`, override the lifecycle callbacks you need.
3. Export `extern "C" void mod_<name>_register()` that registers a deferred
   initializer calling your module's `init()`
   (`SaoModule.cpp:80-85`).
4. In `init()`: register your English i18n table, call
   `ModuleRegistry::instance().registerModule(this)`, set state to
   `INITIALIZED` (`SaoModule.cpp:35-41`). Register services, serial commands,
   transfer handlers and hooks in `start()` and withdraw them in `stop()`
   (see [What `start()` and `stop()` own](#what-start-and-stop-own)).
5. Add `mod_<name>` to `MODULES` in `main/CMakeLists.txt:8`.
6. Add `X("mod_<name>", <true|false>)` to `MODULE_DEFAULT_MAP` in
   `main/module_defaults.h:16`.
7. Keep all views, i18n strings, NVS access and helpers inside the component.
