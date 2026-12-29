---
title: "Plugins: overview"
description: Sandboxed WebAssembly plugins on the CDC Badge, how they are isolated, and the capability-gated security model.
sidebar:
  order: 1
---

The CDC Badge runs third-party plugins as sandboxed WebAssembly (WASM) modules. Plugins are **not** compiled into the firmware: they are uploaded to the badge as ordinary files and executed inside an in-firmware WASM runtime, so installing or removing one never requires a reflash.

## What a plugin is

A plugin is a WASM binary plus a small JSON manifest. The runtime is the WebAssembly Micro Runtime (WAMR), pinned to version 2.4.4. It is built in Fast Interpreter mode with the ahead-of-time (AOT) loader enabled and JIT disabled. All WAMR allocations are routed through a custom allocator that lives in PSRAM, so a plugin's linear memory does not compete with the badge's scarce internal RAM.

Each plugin reaches the firmware only through the host API (the `host_*` functions). It cannot call into firmware internals, link against badge code, or touch hardware directly. Everything it is allowed to do is mediated by that API and gated by its manifest.

## Where plugins live

Plugins are stored on a dedicated FAT-FS partition labelled `vfat`, mounted at `/vfat`. The partition is **6 MB** (`0x600000`). The first start formats it. An [update from 0.9.4](/start/first-flash/#before-an-update-from-094-copy-your-files) empties it. Plugin files live in the `system/` subfolder (`/vfat/system/`), so the partition root stays free for user files.

A single plugin is made up of these files under `/vfat/system/`:

| File | Purpose |
| --- | --- |
| `<id>.wasm` | The WebAssembly binary (required). |
| `<id>.meta` | The JSON manifest: id, version, capabilities, resources (required). |
| `<id>.aot` | Optional AOT-compiled binary. Only a firmware built with `FEATURE_PLUGIN_AOT` loads it, in preference to `<id>.wasm`; the release firmware ignores it. |
| `<id>.lang` | Optional translation overlay for the plugin's UI strings. |
| `<id>.disabled` | Marker file written when a plugin is disabled. |

A plugin is only recognised when **both** `<id>.wasm` and `<id>.meta` are present.

## Sandbox and isolation model

- **Memory isolation:** each plugin instance gets its own WASM linear memory in PSRAM, starting at the module's own memory declaration and grown on demand up to the manifest's `linear_memory_kb` (default 64, range 16 to 4096 KB, rounded up to whole 64 KB pages). A module that starts above that limit does not load. The firmware zeroes the linear memory when it unloads the plugin, and the old block each time the memory grows. The operand and frame stack is a fixed 64 KB per instance.
- **Load checks:** a module may import only host functions of the `cdc` module that the firmware provides, and may not carry a start function or a `__wasm_call_ctors` / `__post_instantiate` export (code that would run before `plugin_init`).
- **API-only access:** a plugin can only call the published host API. There is no shared address space with the firmware and no direct peripheral access. The firmware rejects a plugin whose lifecycle exports (`plugin_init`, `plugin_on_tick`, ...) do not have the types the SDK defines.
- **Capability gating:** every sensitive operation (WiFi, BLE, the secure element, GPIO, file access, and so on) is unlocked only if the manifest requests the matching capability. The firmware validates the manifest before the plugin is allowed to run.
- **Hardware safety:** GPIO, PWM, ADC, and I2C requests are checked against a fixed allow and block list, so a plugin cannot drive a pin wired to the display, the secure element, the charger, USB, PSRAM, or flash. See [What plugins can do](/power/plugins/capabilities/).
- **API-level compatibility:** the manifest declares the host API level it was built for. The firmware refuses to load a plugin whose major level differs, or whose minor level is newer than the firmware provides. A plugin for an older minor level loads, with a warning on its permission page. This firmware exposes host API level **0.9**.

:::note
Plugins are starting points for hardware bring-up and badge customisation, not a trusted-compute boundary for secrets. They run with the capabilities their manifest requests. The first time you start a new or changed plugin, the badge shows those permissions once and starts it only after you allow them with Y, so only allow plugins you trust.
:::

## Next steps

- [Installing plugins](/power/plugins/install/): the web installer, the `tools/upload.py` CLI, and the serial commands.
- [Managing plugins](/power/plugins/manage/): start, stop, disable, delete, and the background and autoload residency model.
- [What plugins can do](/power/plugins/capabilities/): the host capability families and the GPIO/I2C safety policy.
- [Host API reference](/dev/host-api/) and the [plugin SDK](/dev/plugin-sdk/) for writing your own.
