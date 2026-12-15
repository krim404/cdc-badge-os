---
title: "ADR-0021: Long press of N is the system cancel"
description: ViewStack turns a long N into a cancel of the topmost interaction; no view can override it.
sidebar:
  order: 21
---

**Status**: accepted
**Date**: 2026-12-14
**Source**: `components/cdc_ui/include/cdc_ui/ViewStack.h` (`dispatchLongPress`); `components/cdc_ui/src/ViewStack.cpp`; `components/cdc_ui/include/cdc_ui/IView.h` (`onCancel`)

## Context

System views, module views, plugin views, modals, PIN entry, wizards and prompts each had their
own way out. A user stuck in any flow, including one drawn by a plugin, needs one gesture that
always leaves it.

## Decision

A long press of N is a system command handled centrally in `ViewStack::dispatchLongPress`. It
never reaches `IView::onLongPress`.

- It cancels the top modal, else the exclusive owner of the view stack through its cancel
  callback, else the top view, through `IView::onCancel()`.
- `onCancel()` returns `REQUEST_POP` (the default: hide the modal or pop the view, never the
  root), `CONSUMED` when the view closed itself through its cancel path, or `IGNORED` from a modal
  that is only a state notice, which passes the cancel on.
- The long N passes where other keys are dropped: while a feedback report waits (ADR-0017). A
  ringing alarm stops on a long N (ADR-0023).

## Consequences

- Enables: a guaranteed exit from every flow, the same for system, module and plugin views.
- Must hold: views with a cancel callback implement it in `onCancel()`; no view interprets a long
  N itself.
- Cost: a long N is unavailable as an application gesture.
