---
title: "ADR-0029: Known badges in a bond store apart from the host bonds"
description: Badge-to-badge transfer peers keep their NimBLE bond in a separate known-badge store behind the NimBLE store callbacks; host bonds are untouched.
sidebar:
  order: 29
---

**Status**: accepted
**Date**: 2026-12-14
**Source**: `components/cdc_hal/include/cdc_hal/KnownBadgeTable.h`; `components/cdc_hal/src/BluetoothController.cpp` (`storeRead`, `storeWrite`, `storeSecurity`, `storeDelete`, `setBadgePairing`); `components/cdc_msg/src/MessageTransfer.cpp` (`Securing`, `applyKnown`)

## Context

A badge-to-badge transfer encrypts its link with an LE Secure Connections numeric-comparison
pairing. Pairing afresh on every transfer makes the user compare a code each time, and the
consent prompt can only show the unverified beacon name of the offer. The host bonds (computer,
phone, BLE keyboard) live in the NimBLE NVS store, which holds 5 bonds (`CONFIG_BT_NIMBLE_MAX_BONDS`)
and evicts the oldest when full; every NimBLE helper that enumerates bonds, and the badge's own
eviction, walks that whole store. Each peer identity key a bond stores takes an entry in the
controller's resolving list, which hosts with private addresses need.

## Decision

- The first transfer over a badge pairing that succeeds keeps its NimBLE bond as a **known
  badge**; a later transfer encrypts with the stored key before the offer and shows no code. The
  consent prompt stays, labelled with the stored name.
- Known badges live in a table of their own (32 committed entries plus one pending entry per
  connection, PSRAM), persisted as one NVS blob per slot in namespace `cdc_kbadge`. A commit
  beyond 32 evicts the entry with the oldest commit.
- `BluetoothController` installs NimBLE store callbacks in front of the NimBLE NVS store. Security
  records of a peer with a known-badge entry or a badge pairing mark go to the table; its CCCD,
  CSFC and RPA records are not kept; everything else, including every iteration over all peers,
  goes to the NimBLE store unchanged. The table never answers with `BLE_HS_ESTORE_CAP`, so a badge
  never triggers the host-bond eviction.
- A security record is stored only for a pairing the user accepted, under an address without a
  bond (`cdc_hal/BondGate.h`). A known badge that pairs again keeps its committed key and name
  until a transfer over the new key succeeds.
- A badge pairing exchanges no identity keys (stack-wide key distribution `ENC` only while such a
  link is connected); a pairing of another connection in that time is refused.
- A known badge never counts as a bonded peer for data the badge sends only to a paired host.
- A known badge sighted within 60 minutes stays a send target while asleep: a send to a known
  badge waits 35 s, one background-search period, for the target's search window, and a peer
  connected at the end of that window keeps the target awake until its transfer ends. Sightings
  are tracked once, in RAM, in the known-badge table.

## Consequences

- Enables: code-free repeat transfers authenticated by NimBLE's own encryption, with no
  application-level crypto scheme and no change to the NimBLE configuration or sources.
- Host pairing, the 5-bond limit, **Paired devices**, **Forget all bonds** and the resolving list
  stay as they were.
- Must hold: no unaccepted or unauthenticated pairing writes, replaces, evicts or deletes a bond;
  a link whose record was refused is dropped, and its peer address is never used.
- Must hold: badges advertise with a fixed address (no RPA), since their bonds carry no IRK; the
  store callbacks route by address only and take a leaf lock under the NimBLE host lock.
- Cost: a host cannot pair while a transfer link is connected; known-badge keys sit in NVS like
  host bonds (unencrypted in the shipped build); a peer that copies a known badge's address can
  make a send to it fail, after which the next send asks for the code again.
