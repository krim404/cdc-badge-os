---
title: Architecture
description: The CDC Badge OS component model, the core services, hardware abstraction, the UI stack, messaging and plugins, plus the module isolation rules and the IModule lifecycle.
sidebar:
  order: 1
---

CDC Badge OS is organized as a set of ESP-IDF components with a strict layering: hardware sits behind interfaces in `cdc_hal`, shared services live in `cdc_core`, the UI framework builds on top, and self-contained feature modules plug in without the core ever referencing them.

## Core: `cdc_core`

`cdc_core` holds the cross-cutting services that everything else depends on.

### Service lifecycle (`IService`)

Every long-lived component (HAL drivers and modules alike) implements `IService` (`cdc_core/IService.h`). The contract is four methods plus identity:

- `init()`: one-time initialization, called once during boot.
- `start()`: begin operation; callable after `init()` or `stop()`.
- `stop()`: reversible pause and cleanup.
- `getState()`: returns the current `ServiceState`.
- `getName()`: a name for logging.

`ServiceState` moves through `UNINITIALIZED`, `INITIALIZED`, `STARTED`, `STOPPED`, and `ERROR`. The constructor is meant to be lightweight and must not touch hardware.

### ServiceRegistry

`ServiceRegistry` (`cdc_core/ServiceRegistry.h`) is a statically allocated service locator (no heap, `MAX_SERVICES = 24`). It is a Meyer's singleton and offers two access patterns:

- Named services: `registerService("display", &display)` and `get<IDisplay>("display")`, used for the core HAL services.
- Typed services: `provide<T>(ServiceType, &impl)`, `withdraw<T>(ServiceType, &impl)` and `request<T>(ServiceType)` for optional inter-module dependencies. A module provides its typed services in `start()` and withdraws them in `stop()`; `withdraw` clears the slot only while it still holds that provider. `ServiceType` currently enumerates `KEYBOARD` (BLE keyboard), `WIRED_KEYBOARD` (USB keyboard, preferred by `getKeyboard()`), `CHALLENGE_RESPONDER`, `CLIPBOARD`, and `NOTIFICATION`. `IKeyboardProvider::typeString()` is the auto-type of the user: it stops the speech output's typing on the keyboard first; the speech output itself types with `typeStringUntil()`.

It also drives bulk lifecycle: `initAll()`, `startAll()`, and `stopAll()` (the last in reverse order).

### EventBus

`EventBus` (`cdc_core/EventBus.h`) is a publish/subscribe bus backed by a FreeRTOS queue (`MAX_HANDLERS = 16`, default queue size 32, the queue allocated once in `init()`). Publishing is ISR-safe (`publish(event, fromISR)`); handlers are not invoked at publish time but drained from the main loop by `process()`, which dispatches only the events queued when it starts; events published by a handler wait for the next call. A full queue drops new events, so lock handling runs synchronously in `IModule::onLock`, not on the bus. Subscribers pass a bitmask of `EventType` values (0 means all). Published events cover input (`KEY_PRESSED`, `KEY_RELEASED`, `KEY_LONG_PRESS`), USB power and bus state (`POWER_USB_CONNECTED`, `POWER_USB_DISCONNECTED`, `USB_SUSPENDED`), charging start and stop (`POWER_CHARGING`), system (`SYSTEM_LOCK`, `SYSTEM_UNLOCK`, `SYSTEM_SLEEP_INCOMING`), Bluetooth links, pairing and consent (`BLE_CONNECTED`, `BLE_DISCONNECTED`, `BLE_PAIRING_REQUEST`, `BLE_CONSENT_REQUEST`, `BLE_EXCHANGE_COMPLETE`), a one-second `TIMER_TICK`, `DISPLAY_REFRESH`, battery levels from the battery policy (`POWER_BATTERY_LOW`, `POWER_BATTERY_CRITICAL`, `cdc_core/BatteryPolicy.h`), and generic `MODULE_EVENT` / `MODULE_ERROR`. `SYSTEM_SLEEP` and `SYSTEM_WAKE` are defined but not published.

### ModuleRegistry

`ModuleRegistry` (`cdc_core/ModuleRegistry.h`) manages all feature modules (`MAX_MODULES = 24`). Responsibilities:

- Registration and lifecycle (`registerModule`, `initAll`, `startAll`, `startModule`, `stopAll`).
- Module enable/disable that persists across reboot. Disabled modules are stored in NVS as a comma-separated list of module names, so the setting is robust against module ordering changes.
- Menu item collection from modules, filtered by `MenuLocation` and sorted by priority, plus lock-screen context items.
- Event fan-out to modules: `dispatchUnlock`, `dispatchLock`, `dispatchUsbConnect`, `dispatchUsbDisconnect`, `dispatchTick`.
- The badge lock state (`isLocked`): locked from boot, cleared by `dispatchUnlock`, set again by `dispatchLock`, which the UI calls on every return to the lock screen (the root of the `ViewStack`). The USB credential applets ask `usb_applets_locked()` instead: locked while `isLocked()` holds and the USB keep-unlocked mode (`UsbKeepUnlocked`, RAM only) is not active. The mode starts from the badge PIN entry with an enumerated USB host and ends on USB unmount or suspend (from the TinyUSB callbacks), a lock other than the inactivity auto-lock, the N+Y chord, a restart or its time limit.
- Slot-map validation and per-module error reporting (`reportModuleError`, `retryModule`, `getModuleStatusLabel`).
- NVS cleanup for modules that no longer exist (`cleanupOrphanedModuleData`). Module names start with `mod_`, and a module's NVS namespace is its module name.

### PinManager

`PinManager` (`cdc_core/PinManager.h`) manages every device PIN in TROPIC01 R-Memory slot 0, with the payload covered by a slot-0 attestation signature so a tampered or unreadable record keeps every PIN blocked rather than falling back to defaults. It distinguishes a Badge/FIDO2 PIN (RAM-only retry counter with a recovery timer that doubles per persisted consecutive lockout, capped and never terminal, so a crash mid-verify cannot brick the badge) from OpenPGP PW1/PW3, which use smartcard semantics where reaching zero retries is terminal until an admin reset.

:::note[R-Memory slot byte size is firmware-dependent]
The secure element exposes 512 R-Memory slots. The usable payload bytes per slot
depend on the TROPIC01 application firmware: 444 bytes are guaranteed on every
supported version (`RMEM_SLOT_SIZE`), while firmware 2.0 and newer report 475
(`RMEM_SLOT_SIZE_MAX`); both constants live in `cdc_hal/ISecureElement.h`. The
driver reads the size the chip reports at runtime and clamps it into that range
(`Tropic01Element.cpp`). Static slot layouts use the 444-byte floor so they stay
valid if the chip is reflashed with older firmware. Treat `main/tropic_slot_map.h`
as authoritative for the slot layout.
:::

### Crypto layer

`cdc_core/Crypto.h` (namespace `cdc::crypto`) is the interface to every cryptographic primitive the firmware runs in software: hashes, HMAC, HKDF, PBKDF2, AES-CBC, AES-GCM, triple DES, P-256, P-384, X25519 and Ed25519. It sits on the PSA Crypto API of Mbed TLS; Ed25519 comes from libsodium. A key is imported for one call and destroyed after it. Every function that can fail returns `false` on an error; a caller treats that as a mismatch and does not use the output. ECDSA signatures are deterministic (RFC 6979) and raw `r || s`.

`cdc_core/Rsa.h` holds the RSA keys of 1024 to 4096 bits that OpenPGP and PIV store: build from primes, generate, sign, decrypt and the raw private operation. Private operations are blinded and checked with the public key before a result leaves the function. `cdc_core/X509.h` writes small X.509 certificates for attestation; the caller signs them.

Two places use the library directly: `src/Crypto.cpp` and `src/Rsa.cpp`. AES with a 24-byte key runs in software with lookup tables, because the accelerator has no such keys; it is meant for the PIV management key only. TLS, base64 and the parsing of foreign certificates are not part of the layer, and keys inside the TROPIC01 are used through `ISecureElement`. PSA keeps its keys in one store for all tasks, so `CONFIG_MBEDTLS_THREADING_C` has to stay enabled. `DBG CRYPTO` of the [agent firmware](/dev/agent-debug/#crypto-self-test-dbg-crypto) checks the layer on the badge.

### Main-task watchdog

The main loop (`runMainLoopIteration()` in `main/main.cpp`) runs the shell, the
UI, the module ticks, the inactivity lock and the lockdown check. The
main-task watchdog (`cdc_core/MainWatchdog.h`) restarts the badge when the
main loop has not completed a pass for 90 s (`kMainWatchdogTimeoutMs`). Every
pass feeds it; a periodic check on the `esp_timer` task (every 5 s) aborts
with `esp_system_abort()` once the time ran out, which writes a core dump to
flash and restarts. The watchdog starts before the plugin system and is fed
before every autoloaded plugin, so a plugin that blocks the boot
and escapes the time limits of plugin calls ends in the same restart. The check first writes a marker into RTC memory: the next
boot logs "Reset by the main-task watchdog" with the stalled time, skips the
plugin autoload once (a resident plugin that blocks the main task would
otherwise restart the badge on every boot), and the agent build adds a
`MAIN_WATCHDOG` event to its event ring.

The ESP-IDF task watchdog (TWDT, 15 s, panic with core dump) watches what the
main-task watchdog cannot: every check feeds a TWDT user `main_wdt`, so a
blocked `esp_timer` task ends in a panic too, and the TinyUSB device task
(`usbd`) feeds it on every pass of its loop, at least once a second. The main
task is no TWDT user of its own, since the TWDT has one timeout for every
watched task. The idle task check is off: CPU-bound work on the main task
(PBKDF2 of a backup) keeps the idle task of CPU 0 from running for longer than
15 s.

A pause (`MainWatchdogPause`, nesting, from any task) excludes waits that are
long by design and bounded elsewhere:

| Pause | Why |
| --- | --- |
| Backup export and import (`BackupManager`) | Exclusive on the main task by design; PBKDF2 and the module sections take as long as they take. |
| Light sleep (sleep controller callbacks: before the sleep, after the wakeup) | The main loop and the `esp_timer` check stop; the sleep backstop (`SleepBackstop.h`) covers a sleep or wakeup that hangs. |
| `scard_register_applet`, `scard_unregister_applet`, `scard_run_exclusive` | The main task waits for the APDU in progress on the CCID worker, up to minutes for an RSA-4096 key generation; a touch prompt gives up at once. |
| OpenPGP state lock (`StateGuard` in `openpgp.cpp`) | Same wait for the CCID worker from the GPG menu and shell. |

Not paused, and shorter than the timeout: a WiFi connection on the main task
(connect timeout at most 60 s plus 1 s, then NTP 10 s), WiFi and Bluetooth scans
(10 s and 9 s), the factory reset wipe (it restarts the badge anyway; an
interrupted wipe is completed at the next boot). Plugin calls are not paused:
the plugin manager ends a call on the main task after 75 s at the latest (see
[Time limits of a call](/dev/plugin-sdk/#time-limits-of-a-call)). FIDO2, CCID APDUs and USB run on their own tasks.

A restart by the watchdog is a software reset: RTC memory and the feedback
history survive; an NVS or secure element write running on another task at
that moment is cut as by any reset (NVS is designed to survive that).

## Hardware abstraction: `cdc_hal`

`cdc_hal` exposes hardware only through pure-virtual interfaces, each extending `core::IService`. Drivers implement them; the rest of the firmware depends on the interface, never the driver. The interfaces are:

| Interface | Hardware / role |
| --- | --- |
| `IDisplay` | E-paper display. `RefreshMode` is `FULL`, `PARTIAL`, or `PARTIAL_LIGHT` (the last is for tiny low-churn updates such as the lock-screen clock and is never promoted to a full refresh). |
| `IKeypad` | Button input, with a `KeyCallback` for key events. |
| `IPowerManager` | Battery and charger (BQ25895); `PowerSource` is `BATTERY`, `USB`, or `UNKNOWN`. |
| `ISecureElement` | TROPIC01: ECC key storage (32 slots), ECDSA/EdDSA signing, R-Memory (512 slots), hardware TRNG. |
| `IBluetoothController` | BLE GAP/GATT controller. Advertises at the slow interval (300 to 360 ms) unless a caller holds a `FAST_ADV_*` reason through `setFastAdvertising()` (transfer or scan, BLE serial, BLE HID), then at 30 to 60 ms. |
| `IWifiController` | WiFi stack initialization and connection management. |
| `ISleepController` | Light sleep (CPU paused, fast wake) and deep sleep (full power down, reset on wake). Every light sleep arms the RTC watchdog backstop (`cdc_core/SleepBackstop.h`); the sleep loop disarms it. A light-sleep interval of a minute or more is aligned to the wall-clock minute (`lightSleepTimerUs()`). Light and deep sleep put the secure element to sleep. |
| `IRtc` | ESP32-S3 internal RTC; time survives light sleep but not deep sleep or power cycles. |
| `II2cBus`, `ISpiBus`, `IEspHardware` | Shared buses and ESP-specific hardware helpers. |

`cdc_hal/PowerScaling.h` is not an interface but two functions: `powerScalingInit()` starts dynamic frequency scaling (40 MHz to `CONFIG_ESP_DEFAULT_CPU_FREQ_MHZ`, no automatic light sleep) and the CPU power-down in light sleep at boot, and `powerScalingSetUsbPresent()`, called on every main loop pass, holds an `ESP_PM_CPU_FREQ_MAX` lock while USB is present. ESP-IDF holds an `ESP_PM_CPU_FREQ_MAX` lock for every core that is not in its idle task and takes it on interrupt entry, so tasks and ISRs run at the maximum frequency and the minimum applies only while both cores idle. TinyUSB takes no lock of its own; the IDF drivers in use do (SPI master and I2C per transfer, RMT while a channel is enabled, Bluetooth and Wi-Fi while their radio is awake, all `ESP_PM_APB_FREQ_MAX`). A new driver or peripheral that needs a fixed clock takes its own lock with `esp_pm_lock_create()`.

## UI framework: `cdc_ui`

`cdc_ui` is the UI core that everything above the HAL builds on.

- `IView` (`cdc_ui/IView.h`): the base for all screens. Each view has lifecycle hooks (`onEnter`, `onExit`, `onResume`, `onPause`) and returns an `InputResult` (`CONSUMED`, `IGNORED`, `REQUEST_POP`, `REQUEST_PUSH`) from input handling.
- `ViewStack` (`cdc_ui/ViewStack.h`): a singleton navigation stack (`MAX_DEPTH = 20`) supporting `push`, `pop`, `replace`, and modal overlays.
- `I18n` (`cdc_ui/I18n.h`): internationalization. English fallbacks are registered in code as `I18nEntry` tables (in rodata, always available); other languages live as flat `/vfat/system/i18n/lang_<code>.json` files parsed into a PSRAM-backed table at runtime. Lookup falls back to English, then to `?<key>` if even English is missing.
- `LayoutSetting` (`cdc_ui/LayoutSetting.h`): the keyboard layout settings, `host()` for the BLE and USB keyboards and `external()` for keyboards connected to the badge. Each loads the keyboard map `kbd_<code>.json` of its choice (parsed by `cdc_keyboard/KeyMap.h`, built-in maps listed with the built-in languages in `cdc_ui/src/BuiltinLanguages.h`) into a `keyboard::SharedKeyMap`; the host map is `keyboard::hostKeyMap()`, which every keyboard engine types with. `applyAll()` runs after every language change and language download.

## Reusable views: `cdc_views`

`cdc_views` provides reusable, self-contained view components built on `IView`: list, slider, PIN entry, T9 text input, QR code, confirm, context menu, color picker, toast, and others. Modules and the OS UI compose these rather than drawing screens by hand.

## OS UI: `cdc_os_ui`

`cdc_os_ui` is the OS-level UI: lock screen, settings, sleep management, backup, and the top-level app loop (`AppUi`). `ui_init(const UiDeps&)` wires it to the HAL through a `UiDeps` struct holding pointers to `IDisplay`, `IKeypad`, `IPowerManager`, `ISleepController`, and `ISecureElement`; `ui_process(nowMs)` runs the per-loop input, timer, and render work; `ui_on_modules_ready()` rebuilds menus once modules have registered.

## Serial and USB

- `serial_cmd`: `SerialCmd` is the serial command processor (input buffering and line editing, command dispatch via `ICommandRegistry`, optional authentication, special input modes). `Console` is the printf-style I/O abstraction that works over USB CDC, UART, or BLE UART.
- `usb_badge`: `usb_cdc` brings up the TinyUSB CDC serial interface; `usb_hid` builds the composite device where modules contribute HID/CCID interfaces. The USB interface descriptor types are owned by `cdc_core/UsbManager.h` and re-exported for the C-style apply API.

## Messaging: `cdc_msg`

`cdc_msg` is a generic badge-to-badge BLE message transfer service. `MessageTransfer` is a headless core (no UI dependency) that sends a typed payload (MIME type plus bytes) to a nearby badge over a MIME-typed GATT profile, with the link encrypted by a numeric-comparison badge pairing; the first successful transfer over it keeps the bond as a known badge in a store apart from the host bonds, so later transfers between the two badges encrypt with the stored key. `MessageHandlerRegistry` maps MIME types to delivery callbacks (`DeliverFn`) and the consent description shown to the user; it is fixed-size with no dynamic allocation. Received payloads are treated as untrusted and must be validated by the handler.

## Plugins: `plugin_manager`

`plugin_manager` discovers, loads, runs, and unloads sandboxed WASM plugins on top of the `wamr_runtime` component. At most one foreground plugin runs at a time; a plugin can declare `background` (keeps running and ticking after the user leaves its view) or `autoload` (loaded into the background at boot). Plugins are stored on the `vfat` FAT partition, mounted at `/vfat`, under the `system/` subfolder (`/vfat/system/<id>.wasm`). The host API they call is documented in [Host API](/api/).

## Module isolation and the IModule lifecycle

Modules are self-contained features. The architectural rule is one-directional: `cdc_core` (and the rest of the core) never references any `mod_*` component. A scan of `cdc_core` for module names returns nothing, which keeps modules independently removable.

### IModule

A module implements `IModule` (`cdc_core/IModule.h`), which extends `IService` and adds the module-facing surface:

- `getVersion()` returns the module version string.
- Lifecycle hooks called by `ModuleRegistry`: `onUnlock`, `onLock`, `onUsbConnect`, `onUsbDisconnect`, and `onTick(nowMs)` for periodic background work.
- UI contribution: `getMenuItems(items, max)` returns `ModuleMenuItem` entries tagged with a `MenuLocation` (`MAIN_MENU`, `TOOLS_MENU`, `SETTINGS_MENU`, `BLUETOOTH_MENU`, `WIFI_MENU`, `EXPERT_MENU`); `getEntryView()` returns the main view; `getLockScreenContextItems` adds lock-screen actions.
- Backup: `exportBackup(cJSON*)` writes semantic records (never raw slot or NVS blobs) and `importBackup(const cJSON*)` restores them best-effort, returning a `BackupResult` tally. Both default to no-ops, so a module that does not implement them is simply absent from the backup.
- Secure-element slots: `getSlotRequest()` declares ECC and R-Memory needs from the compile-time memory map, and `setSlotRange()` receives the assigned range.

### ModuleBase

Most modules derive from `ModuleBase` (`cdc_core/ModuleBase.h`) rather than `IModule` directly. It stores the name and state and provides the standard `start()` / `stop()` transitions (`start()` is valid only from `INITIALIZED` or `STOPPED`), so a concrete module typically implements only `init()` and its feature logic.

To add a module, see [Build and flash](/dev/build-system/): the only registration point is the MODULES list in `main/CMakeLists.txt`.
