---
title: "ADR-0022: Frame sequencer for e-paper animations, exposed to plugins"
description: One core component paces short 1-bit flip-book animations on the panel for views and plugins.
sidebar:
  order: 22
---

**Status**: accepted
**Date**: 2026-12-14
**Source**: `components/cdc_views/include/cdc_views/FrameSequencer.h`; `components/plugin_manager/include/plugin_manager/host_api.h` (`host_frames_*`); `components/cdc_os_ui/include/cdc_os_ui/LockImage.h`

## Context

The padlock animation on unlock and lock, custom lock-screen frames and plugin animations all
need frames that are actually on the panel before the next one is drawn. An e-paper partial
refresh takes most of a second; drawing frames faster coalesces them away, and every frame counted
as a normal partial would drive the ghost escalation (ADR-0014).

## Decision

`cdc::ui::FrameSequencer` in `cdc_views` is the one animation component for all views.

- A sequence is a run of frames of a `FrameSet` (1-bit bitmaps or a draw callback), forward or
  backward. It keeps its total time: frame i is due i frame times after the first, the final frame
  length frame times after it. The next frame goes out once it is due and the panel completed
  every requested refresh, so a frame on the panel stays at least until the next one is due. When
  the panel falls behind, the intermediate frames that are already overdue are skipped and the
  sequence ends on time, or with the first refresh that completes after that. The final frame is
  always shown. This holds for every sequence: the padlock, the `lock_N.png` frames and plugin
  sequences.
- Intermediate frames use `PARTIAL_LIGHT` (never escalated, not counted toward
  `settleRefresh()`); the final frame uses the mode the view passes, for example
  `settleRefresh()`.
- A key or a covering view or modal skips to the final frame; leaving the view stops the
  sequence. No sequence starts under a modal or while the display is failed.
- No feedback toast shows while any sequence runs (`FrameSequencer::anyRunning()`).
- Plugins reach it through `host_frames_set`, `host_frames_play`, `host_frames_skip`,
  `host_frames_stop` and `host_frames_state` on a canvas (up to 16 frames, 200 ms to 60 s per
  frame), with `EVENT_FRAMES_DONE` at the end.
- The lock screen plays `lock_1.png` to `lock_4.png` from the root of the vFAT volume as its
  custom lock and unlock animation.

## Consequences

- Enables: flash-free animations with a fixed total time on any panel, the same for firmware and
  plugins.
- Must hold: views that animate use the sequencer instead of their own timers; the host API and
  the SDK header change together (ADR-0007).
- Cost: on a slow panel a short frame time shows fewer frames than the set holds; an animation
  that needs every frame uses a frame time of at least one partial refresh (800 ms, the default).
  A plugin animation that never ends holds feedback toasts back until the user presses a key or
  leaves the view.
