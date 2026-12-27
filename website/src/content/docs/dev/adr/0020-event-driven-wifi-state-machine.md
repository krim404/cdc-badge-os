---
title: "ADR-0020: Event-driven WiFi station state machine"
description: Station connection state lives in a driver-free state machine fed by driver events and a periodic tick.
sidebar:
  order: 20
---

**Status**: accepted
**Date**: 2026-12-14
**Source**: `components/cdc_hal/include/cdc_hal/WifiStateMachine.h`; `components/cdc_hal/src/WifiController.cpp`; `test/host/test_wifi_state_machine`

## Context

Station connection handling depends on asynchronous ESP-IDF events (connected, disconnected, got
IP, lost IP, scan done) arriving on the event task while the UI, the shell and plugins request
connects, disconnects and scans from their own tasks. Retry, reconnect and scan rules spread over
event handlers and callers cannot be tested off the device and race each other.

## Decision

- `WifiStateMachine` owns the station connection state. It has no driver or RTOS types and
  drives the driver only through the `WifiLink` interface, so host tests run it directly.
- `WifiController` feeds it the driver events and a 250 ms `esp_timer` tick, under one machine
  mutex; `enable`, `disable`, `connect` and `disconnect` run under a separate recursive lifecycle
  mutex. Waiters block on an event group bit set after each machine step.
- Rules: `begin()` opens a session and starts an attempt; within the attempt a drop is retried at
  once up to `MAX_RETRY` (5) times, and without an address by the deadline the session ends in
  `CONNECTION_FAILED`. A rejected password stays the reported reason through later unspecific
  drops and the deadline. Once an address was assigned, a lost link is retried after a delay that
  doubles from 1 s up to 300 s for as long as the session lasts. `end()` closes the session and
  no event reconnects afterwards.
- `holdForScan()` keeps the driver from associating until `releaseScan()`, so a scan can run
  while a connection is pending.

## Consequences

- Enables: deterministic, host-tested connect, reconnect and scan behaviour.
- Must hold: no code outside the controller calls the station connect or disconnect driver
  functions; every state change goes through the machine under its mutex.
- Cost: the 250 ms tick runs while WiFi is enabled.
