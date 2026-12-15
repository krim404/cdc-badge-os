---
title: "ADR-0019: CCID APDUs run on a worker task; applets share response chaining"
description: The USB device task never runs an applet; long responses use one shared chaining helper.
sidebar:
  order: 19
---

**Status**: accepted
**Date**: 2026-12-14
**Source**: `components/cdc_scard/src/ccid_driver.cpp`; `components/cdc_scard/include/cdc_scard/resp_chain.h`; `components/cdc_scard/src/scard.cpp`

## Context

A smartcard APDU can run for seconds to minutes (RSA-4096 key generation, secure element and NVS
access, a touch confirmation). Run on the TinyUSB device task, it blocks every other USB class
(CDC console, HID, MSC) and the CCID time extension requests that keep libccid from timing out.
Responses longer than the host's Le window need ISO 7816-4 response chaining in OpenPGP, PIV and
OATH alike.

## Decision

- The USB device task only moves messages. A complete CCID message is handed to the `ccid`
  worker task (8 KB stack in internal RAM, idle priority), which runs `ccid_process_message` and
  with it the applet. While the worker is busy it owns the RX and TX buffers and the OUT endpoint
  stays unarmed.
- During processing an `esp_timer` sends a time extension request every second from the USB
  device task; the abort procedure also runs there. The worker hands the response back through
  `usbd_defer_func`.
- The worker marks the message as a running host operation (`HostOperation`), so the inactivity
  auto-lock waits for it.
- The applet dispatcher holds one mutex across the table, the selection and every applet
  callback; a callback never waits for the main task, except a touch confirmation that polls
  `scard_lock_wanted()`.
- Long responses go through `resp_chain` (SW 61xx, GET RESPONSE): the applet emits from its own
  buffer and clears the pending rest on every command other than GET RESPONSE.

## Consequences

- Enables: USB stays responsive during long card operations, and every applet chains responses
  the same way.
- Must hold: applet code never runs on the USB device task; the worker stack stays in internal
  RAM (NVS writes disable the cache that maps PSRAM).
- Cost: one more task stack in internal RAM.
