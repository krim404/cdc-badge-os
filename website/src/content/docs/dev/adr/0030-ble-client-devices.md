---
title: "ADR-0030: BLE client devices with class drivers"
description: The badge uses paired BLE devices as central and GATT client through one client layer in core and a driver per device class in a module; the keyboard is the first class.
sidebar:
  order: 30
---

**Status**: accepted
**Date**: 2026-12-14
**Source**: `components/cdc_bleclient/include/cdc_bleclient/BleClientManager.h`, `IBleClientDriver.h`, `BleClientRegistry.h`; `components/mod_blekbd/`; `components/cdc_ui/include/cdc_ui/KeyboardInput.h`; `components/cdc_views/src/T9InputView.cpp`

## Context

The badge already acts as central for badge-to-badge transfers and the
scan-list name lookup, but each of them drives its own short-lived link.
Using a device such as a BLE keyboard needs more: pairing from the badge,
a persisted list of devices, reconnecting them after sleep and on every
return into range, and the GATT work of the device class. More classes
(remote controls, sensors) are expected, and a later plugin host API should
reach them without each feature building its own link handling. The
controller has two connection slots (ADR-0008), five host bonds, one pairing
prompt at a time, and one GATT client state per connection.

## Decision

- A core component, `cdc_bleclient`, owns BLE client devices. Its
  `BleClientManager` keeps a registry of paired devices (identity address,
  class, name, auto-reconnect), one NVS record per slot in namespace
  `cdc_bleclt`, 4 slots, a fixed record format that refuses what does not
  decode. It keeps **one client link at a time**: it pairs a new device, or
  reconnects the next paired one, and hands the secured link to the driver of
  its class.
- Modules register drivers (`IBleClientDriver`): a device class, a match on
  advertising data (an appearance, or the service UUID without any
  appearance), and the GATT work on a secured link (discovery, reads,
  subscriptions, notifications). The manager calls a driver only for its own
  link, on the NimBLE host task, without a lock held; a driver touches no
  view. A driver reports a finished setup (`linkReady`) or an unusable device
  (`linkUnusable`).
- Pairing a client device uses the host pairing path: LE Secure Connections
  with a MITM-authenticated method and the existing pairing prompt. The
  keyboard class admits passkey entry only, the badge displays the code
  (`initiateSecurity(conn, passkeyOnly)`): a keyboard has no display to
  compare a code with. The prompt takes
  <kbd>Y</kbd> only from the badge keypad. The bond is a host bond (counts
  against the 5, shows under Paired devices). A new device enters the
  registry only after its driver reported ready; a pairing that ends before
  deletes the new bond. A device in the registry never counts as a host
  (`setClientDeviceCheck()`), also when it connects to the badge as central.
- Reconnects run on the main task, only while the badge is awake and
  Bluetooth is on, as **background connects**
  (`IBluetoothController::connectInBackground`): windows of 2.5 s every
  6 s that give way to every scan and to `connect()`. A central connect
  needs a connection slot; when both are taken, the oldest incoming link
  that is neither encrypted, bonded nor in use gives way
  (`oldestStrangerLink()`, `cdc_hal/LinkClaim.h`).
- The GATT client state (discovery, CCCD search, long read) is kept per
  connection slot, so a transfer and a client link do not disturb each
  other.
- Input devices hand their input to the main task through a bounded queue
  (`KeyboardInput`, 32 events). The main task dispatches it through the view
  stack under the keypad's rules: dropped while a feedback report waits,
  cleared while a new prompt ignores keys, a long Escape is the long N
  (ADR-0021), and a confirmation never takes Y from it.
- The keyboard is the first class (`mod_blekbd`): HID over GATT host with the
  boot protocol when the keyboard offers it, else the report protocol with
  the keyboard report found in the Report Map; US and German layouts.
  While a keyboard is connected, `T9InputView` is a full-screen editor;
  callers do not change.

## Consequences

- Enables: further device classes as drivers without new link, pairing or
  persistence code; a plugin host API can sit on top of the manager and the
  driver interface (list and connect devices, a plugin-side driver for its
  own class), which this decision does not provide yet.
- Must hold: one client link at a time; drivers stay on the host task and
  out of the UI; every confirmation needs the badge keypad; the registry
  record format only changes with a new format byte, and an old record is
  then refused, not migrated.
- Cost: while a paired device is away, advertising pauses during the
  reconnect windows, so hosts and badges connecting to the badge may wait a
  few seconds longer; a client device takes one of the two connection slots
  and one of the five host bonds; keyboards without Secure Connections or
  with "Just Works" pairing are refused; the first keys after a sleep are
  lost.
