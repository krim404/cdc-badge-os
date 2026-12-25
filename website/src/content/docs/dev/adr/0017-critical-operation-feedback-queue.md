---
title: "ADR-0017: One prioritized feedback queue for critical operations"
description: Every critical operation reports its outcome once into a queue the main task shows as toasts.
sidebar:
  order: 17
---

**Status**: accepted
**Date**: 2026-12-14
**Source**: `components/cdc_core/include/cdc_core/feedback_report.h`; `components/cdc_core/include/cdc_core/FeedbackQueue.h`; `components/cdc_core/include/cdc_core/Feedback.h`; `components/cdc_os_ui/include/cdc_os_ui/FeedbackPresenter.h`

## Context

USB hosts, the shell, BLE and plugins can trigger signatures, key changes, PIN checks and resets
while the user looks at the badge, also on the locked badge. The user must see every such
operation, whatever its result. Reports come from many tasks on both cores (CCID worker, fido2
task, NimBLE host, plugin task, main task) and must never block them or the UI.

## Decision

The function that performs a critical operation calls `feedback_report()` once, where the
outcome is known. Every entry point (GUI, shell, USB applet, plugin) reaches that same function.
Pure reads report nothing.

- `feedback_report()` only queues (`Feedback::post`, a bounded update under a mutex). The main
  task takes one report at a time and shows it as a toast (`feedbackPresenterTick`).
- Critical reports (private-key use, key creation, import, export and deletion, PIN or credential
  changes and failed checks, resets, backups, received transfers, policy changes, lock refusals, shell
  authentication, a USB data connection) are never dropped or hidden. More than 6 waiting ones
  collapse into one summary that counts them. Info reports (a successful service PIN check, a
  settings change) are dropped beyond 3.
- Ordering and merging (`FeedbackQueue`): critical before info, oldest first; equal reports
  coalesce; a successful PIN check merges into the critical report of the same service it
  authorizes, so one operation shows one toast.
- Operations a host repeats per connection (OATH codes) report through
  `feedback_report_session`: only the first success of a host session shows; failures always show.
- Critical reports are also kept in RTC memory until shown, so a software reset or crash before
  they were shown queues them again on the next boot.
- Presenter rules: a report shows only while no prompt holds the view stack, no frame animation
  plays and no self-ending toast is on screen. The toast takes no key and stays its full time from
  the completed refresh that shows it. While a report waits, the main task drops keys, except a
  long press of N (ADR-0021).
- Reports never take the keypad for long, because a USB host can cause them at will. While a
  badge PIN entry is open they stay queued, a shown one leaves the screen, and every key reaches
  the entry. After 3 reports in a row the next one waits 3 s, and keys pass meanwhile
  (`FeedbackPacer`).

## Consequences

- Enables: one consistent, complete on-badge record of security-relevant actions regardless of
  the interface that triggered them.
- Must hold: new critical operations report at the single point where their outcome is known,
  not at each caller; no reporting path waits for the UI.
- Cost: toasts queue behind each other during bursts, and keys are dropped while a report waits,
  except in the cases above.
