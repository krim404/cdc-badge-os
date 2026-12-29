---
title: "ADR-0027: Light-sleep power policy with an RTC watchdog backstop"
description: The badge light-sleeps only on the lock screen without USB; every light sleep runs under an RTC watchdog.
sidebar:
  order: 27
---

**Status**: accepted
**Date**: 2026-12-14
**Source**: `components/cdc_os_ui/include/cdc_os_ui/SleepManager.h`; `components/cdc_os_ui/src/SleepManager.cpp`; `components/cdc_hal/src/SleepController.cpp`; `components/cdc_hal/src/PowerScaling.cpp`; `components/cdc_core/include/cdc_core/SleepBackstop.h`

## Context

On battery the badge must last a conference day, yet it must never miss a key, a USB host, a
charger change or an alarm. A light sleep that never wakes, or a wake path that hangs, leaves a
frozen badge with no way out but a power cycle. The board has no 32 kHz crystal; the RTC slow
clock runs from RC_FAST.

## Decision

- Awake, the CPU scales between 40 MHz and the configured maximum (`esp_pm`, automatic light
  sleep off). A `ESP_PM_CPU_FREQ_MAX` lock is held while USB is present. BLE uses controller
  modem sleep and a slow advertising interval (300 to 360 ms) while idle.
- Light sleep is entered explicitly and only from the lock screen: after 120 s
  (`LIGHT_SLEEP_TIMEOUT_MS`) without USB, without a sleep inhibitor (a plugin's
  `prevent_sleep`) and without a ringing alarm. Timer wakeups refresh the clock and sleep again;
  a key, USB, a due alarm or an unknown wakeup ends the loop. The timer wakeup follows the next
  alarm. The pins of the plugin triggers wake it too (ADR-0034).
- Before each light sleep the secure element goes to sleep (firmware 2.2.0 or newer, ADR-0028).
  The e-paper controller enters its deep sleep mode after every refresh.
- The CPU is powered down in light sleep (`CONFIG_PM_POWER_DOWN_CPU_IN_LIGHT_SLEEP`,
  `sleep_cpu_configure(true)` in `PowerScaling.cpp`); its retention memory comes from internal
  RAM, which the Wi-Fi code in flash and 4 static Wi-Fi TX buffers keep free.
- The main crystal is off in light sleep (`BT_CTRL_MAIN_XTAL_PU_DURING_LIGHT_SLEEP` is off), so
  the Bluetooth radio neither advertises nor scans while the badge sleeps.
- Every light-sleep entry arms the RTC watchdog with stage 0 set to a system reset: 40 s after the
  timer wakeup when the timer fits the watchdog range, otherwise 40 s of awake time. The loop
  disarms it when it ends. The backstop runs in every build; deep sleep never runs with it armed.
- RC_FAST stays powered in sleep while it drives the RTC slow clock, so the timer wakeup and the
  RTC watchdog keep running in sleep also after a reset other than power-on.

## Consequences

- Enables: battery life on the lock screen, and a badge that resets instead of freezing when a
  sleep or wake path hangs. The reset keeps RTC memory, so critical feedback reports survive it
  (ADR-0017).
- Must hold: code that must keep the badge awake on the lock screen takes a sleep inhibitor;
  every wake path finishes within the 40 s margin.
- Cost: no light sleep while USB is present or a plugin inhibits it.
