---
title: "ADR-0023: Alarm service with one shared pool of 64 alarms"
description: The firmware stores and rings every alarm; the user and all plugins share 64 entries.
sidebar:
  order: 23
---

**Status**: accepted
**Date**: 2026-12-14
**Source**: `components/cdc_os_ui/include/cdc_os_ui/AlarmService.h`; `components/cdc_os_ui/include/cdc_os_ui/AlarmSchedule.h` (`CAPACITY`); `components/plugin_manager/include/plugin_manager/host_api.h` (`HOST_ALARM_MAX`)

## Context

Time-based alarms come from the user (Alarms menu, `ALARM` shell command) and from plugins
(capability `alarm`). An alarm must ring whether or not its plugin is loaded, also on the locked
badge and from light sleep, and the table must fit the memory budget.

## Decision

- `AlarmService` owns one alarm table for the user and all plugins: `AlarmSchedule::CAPACITY = 64`
  entries in PSRAM, stored as one blob in NVS namespace `alarm`. There is no per-plugin quota.
- An alarm entry carries its owner (plugin id, empty for the user); a plugin sees and changes only
  its own alarms. Uninstalling a plugin deletes its alarms.
- The service rings a due alarm on the main task: the frontlight blinks and the alarm view shows
  over every view, the lock screen included. Y or a long N stops it, N snoozes it for 5 minutes,
  and it stops by itself after 5 minutes. The plugin is not notified.
- Without a set clock no alarm rings and none can be added, edited or enabled.
- The service sets the light-sleep timer wakeup to the next alarm.

## Consequences

- Enables: plugin alarms without resident plugins, and one place for every ringing rule.
- Must hold: `HOST_ALARM_MAX` equals `AlarmSchedule::CAPACITY`; ViewStack is never called with
  the alarm mutex held.
- Cost: one plugin can fill the pool and leave no room for the user or other plugins.
