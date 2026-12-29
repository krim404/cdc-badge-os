---
title: "ADR-0034: Plugin triggers with one waiting event, taken through the UART and GPIO calls"
description: A device or a level on a pin starts its plugin; the firmware keeps one event and hands it over through the calls the plugin uses anyway.
sidebar:
  order: 34
---

**Status**: accepted
**Date**: 2026-12-28
**Source**: `components/plugin_manager/include/plugin_manager/PluginTrigger.h`, `UartTrigger.h`, `GpioTrigger.h`, `TriggerCore.h`; `components/plugin_manager/src/PluginManager.cpp` (`startByTrigger`); `components/cdc_os_ui/src/TriggerAlertUi.cpp`; `components/cdc_os_ui/src/SleepManager.cpp`

## Context

A QR scanner, a button or a motion sensor on the Grove port or the header acts at any time, but a
plugin owns its pins only while it is loaded. A resident plugin costs RAM and ticks for a rare
event. A scan can hold a 2FA secret, an event can come on the locked or sleeping badge, and anybody
can cause one. A plugin that imports a host function the firmware lacks does not load.

## Decision

- The manifest entries `uart_trigger` (receive pin, baud rate, first bytes of a frame with a 16-bit
  length) and `gpio_trigger` (pin, edge, pull, debounce time) describe the event. The firmware
  knows no device model and never drives the pin; commands to a device stay in the plugin.
- Each of the two has one owner: the first plugin that declares it and is allowed, enabled and
  switched on. The permission page has a line of its own for each.
- A trigger listens without an entry in the pin lock table and closes when anybody claims the pin
  or, for the UART, opens the plugin UART.
- One event waits for at most 2 minutes. There is no host function for it, so the same plugin
  binary runs on firmware without triggers: `host_uart_read` returns the frame before the bytes of
  the line, and `host_gpio_watch` fires its action once with `HOST_GPIO_WATCH_STARTED`.
- The unlocked badge starts the owner in the foreground. The locked badge shows an alert that names
  neither content nor type of a scan; Y leads to the PIN entry, N drops the event. The event neither
  unlocks the badge nor confirms anything.
- A code still in front of a scanner does not count again until it was away for 2 s. The firmware
  recognises it by its length and a 32-bit hash.
- The active level wakes the badge from light sleep. A frame cut by the wakeup is dropped and the
  badge waits up to 3 s for the device to repeat it. After three wakeups or waiting events without
  an unlock the trigger rests until the unlock.

## Consequences

- Enables: a scan, a button or a sensor opens its plugin while no plugin runs in the background,
  also with an LED strip on the other Grove pin.
- Must hold: a UART device repeats its data while the badge wakes, with a pause of 100 ms before it,
  and sends a length header.
- Must hold: a wakeup window ends within the 40 s margin of the sleep backstop (ADR-0027).
- Cost with an owner: 14 KiB of PSRAM, the UART driver with a 1 KiB buffer in internal RAM and a poll
  per plugin tick for the UART; a pin interrupt and a poll for the pin. Without an owner there is no
  buffer, driver, interrupt or wakeup pin.
- Cost: the plugin sees the time it takes the event, not the time of arrival, and one code has to
  stay in front of the scanner for a second read when the badge sleeps.
