---
title: UI framework & display
description: IView, the ViewStack and its modal stack, input dispatch, the reusable views, the CP437 text pipeline, and the e-paper refresh modes.
sidebar:
  order: 4
---

The badge UI is a stack of views drawn to a 296x128 e-paper panel. This page
covers the `IView` contract, the `ViewStack` that navigates between views and
overlays modals, how key input is dispatched, the reusable views in
`cdc_views`, the critical CP437 text-drawing rule, and the e-paper refresh
modes.

## IView: the view contract

Every screen implements `IView`
(`components/cdc_ui/include/cdc_ui/IView.h`). The contract has four groups:

| Group | Methods | Source |
| --- | --- | --- |
| Lifecycle | `onEnter(void*)`, `onExit()`, `onResume()`, `onPause()` | `IView.h` |
| Rendering | `render(bool partial)`, `needsRender()`, `markDirty()`, `clearDirty()` | `IView.h` |
| Input | `onKey(char)`, `onLongPress(char)` | `IView.h` |
| Periodic / chrome / identity | `onTick(uint32_t)`, `getFooterHint()`, `setFooterHint(const char*)`, `getName()` | `IView.h` |

`onEnter` is called when a view is pushed or becomes top; `onResume` when a
child is popped and it becomes visible again; `onPause` when it is covered by
another view or modal; `onExit` when it is removed. `render(bool partial)` takes
a partial-vs-full hint.

`ViewBase` also exposes `setLifecycleHooks(onHide, onShow, userData)`: opaque
callbacks fired from `onPause` and `onExit` (hide) and `onResume` (show), so a
caller can react to its view being covered, removed or shown again without each
view type knowing about it; an override of these methods calls the `ViewBase`
version. `PluginUiState` uses this to back the `host_ui_set_view_lifecycle`
plugin host call on the plugin's own views only: each view keeps its own action
ids, the hooks only queue the plugin's action, and the plugin tick task delivers
it after the running plugin call has returned.

`setPluginOwned(bool)` marks a view as shown on behalf of a plugin;
`PluginUiState`, the plugin toast, info and alert calls, and the plugin image
and Markdown viewers (`showImage` and `showMarkdown` with `pluginOwned`) set it
on every view they show. `ViewStack::render` draws the plugin frame
(`ViewStack::drawPluginFrame`, a 1 px black rectangle on the outermost screen
pixels) right after each plugin-owned layer, so the frame lies over that layer
and under any system modal above it. System views never set the mark and never
get the frame. A plugin's `host_ui_pop` and `host_ui_repaint` address
`ViewStack::pluginTopLayer()`: the topmost modal, looking through system
notices (`IView::isNotice()`: a toast such as a feedback toast or the USB drive
write indicator, which stays shown), else the top view; a system layer there
answers `HOST_ERR_BUSY` or `HOST_ERR_NOT_FOUND`.

`onKey` and `onLongPress` return an `InputResult` (`IView.h`):

| Value | Meaning |
| --- | --- |
| `CONSUMED` | Handled, may need re-render |
| `IGNORED` | Not handled |
| `REQUEST_POP` | View wants to be popped (back/cancel) |
| `REQUEST_PUSH` | Defined but not evaluated: the stack treats it like `CONSUMED`; a view pushes a child itself |

`ViewBase` (`IView.h`) is the default base: it manages the dirty flag,
stores a title and footer override, and provides default lifecycle handlers
that mark the view dirty on enter/resume (`IView.h`). A view that
animates or updates every tick must call `markDirty()` itself in `onTick()`
(`IView.h`).

## ViewStack: navigation

`ViewStack` is the singleton navigation stack
(`components/cdc_ui/include/cdc_ui/ViewStack.h`,
`components/cdc_ui/src/ViewStack.cpp`). Maximum depth is 20
(`ViewStack.h`).

| Operation | Behaviour | Source |
| --- | --- | --- |
| `push(view, ctx)` | Push and call `onEnter` | `ViewStack.cpp` |
| `pop()` | Pop top, `onExit` it, `onResume` the new top; never pops the root; returns whether it popped | `ViewStack.cpp` |
| `replace(view, ctx)` | Swap the top view in place | `ViewStack.cpp` |
| `popToRoot()` | Pop down to the root view | `ViewStack.cpp` |
| `popToAnchor(anchor)` | Pop until `anchor` is current | `ViewStack.cpp` |
| `popToDepth(n)` | Pop until depth is at most `n` | `ViewStack.cpp` |
| `current()` / `at(i)` / `depth()` | Inspect the stack | `ViewStack.cpp`, `ViewStack.h` |

`pop()` refuses to remove the last view (`ViewStack.cpp`). Whenever a pop
or `remove()` leaves the root view alone, the stack runs the callback set with
`setOnRootReached()` synchronously, with its mutex held; the OS UI locks the
badge there, because the root view is the lock screen. Transitions
render as partials by default; ghosting is bounded by the HAL escalation chain
(see [ADR-0014](/dev/adr/0014-epaper-refresh-escalation/)). On push/pop/replace
the stack escalates the pending refresh with the entering (or revealed) view's
`preferredEnterRefresh()`: the default is `PARTIAL`, `ImageView` demands `FULL`
and `CanvasView` demands `FAST` for a clean first paint, and the lock screen
returns `IDisplay::settleRefresh()` (`FULL` once
`FEATURE_EPD_SETTLE_AFTER_REFRESHES` PARTIAL or FAST refreshes ran since the
last FULL). While their frame animation (`FrameSequencer`, playing the
padlock or the custom lock frames) starts, the unlocked screen and the lock
screen return `PARTIAL_LIGHT` instead, and the animation requests the view's
mode with its final frame (`PARTIAL` for the unlocked screen, the settle
refresh named at the start for the lock screen).
Any view can escalate
the next render at any time with `ViewStack::forceRefresh(mode)` or
`forceFullRefresh()`.

The stack is guarded by a FreeRTOS **recursive** mutex because it is touched
from multiple tasks (UI task, USB CTAP-HID task, BLE callback task) and because
view callbacks fired from inside `dispatchKey`/`dispatchTick` legitimately call
back into `push`/`pop`/`showModal` on the same task (`ViewStack.cpp`).

### Exclusive lock

A caller (for example a FIDO2 prompt) can take exclusive ownership of the stack
with `acquireExclusive(owner)` (`ViewStack.h`, `ViewStack.cpp`). While
held, `push`/`pop`/`replace`/`showModal` from anyone other than the owner are
rejected with a warning (`ViewStack.cpp`). Release with `releaseExclusive(owner)`
(`ViewStack.cpp`). A push or pop counts as the owner's when the owner is
the view pushed or popped; a modal counts as the owner's when it is shown from
the owner's own key or long-press handler (for example the "wrong PIN" toast of
the FIDO2 PIN entry). An owner token that is not a view, such as the plugin of
`host_ui_acquire_exclusive`, freezes the stack until it is released or
cancelled. `pop()` returns `false` when it popped nothing; `popToRoot`,
`popToDepth` and `popToAnchor` stop at a pop the owner refuses, so no loop
waits on the depth alone.

The owner may pass a cancel callback to `acquireExclusive(owner, onCancel)`.
`cancelExclusive()` runs it synchronously with the stack mutex held; the
callback ends the owner's interaction and releases the stack. The OS UI calls
`cancelExclusive()` before it clears the stack for the auto-lock, the N+Y
rescue chord, the bootloader mode and a language change, so an open FIDO2
prompt or its PIN entry is denied, a plugin's exclusive lock is released and
the lock screen is reached. The plugin manager releases the lock of the plugin
it stops, unloads or force-unloads before it pops that plugin's views.

### Long press of N: the system cancel command

`dispatchLongPress('N')` never reaches a view's `onLongPress()`, so no view,
module or plugin can swallow or redefine it. It cancels, in this order:

1. the topmost modal that is a cancel target, through its `onCancel()`. A
   modal that returns `IGNORED` is a state notice that its owner takes away,
   such as a feedback toast: it stays shown and the cancel goes on as if it
   were not there. A toast of the `showToast*` functions without time limit
   (`showToastAlertSticky`, duration 0) is dismissible, so it closes here;
2. else the exclusive owner, through its cancel callback (`cancelExclusive()`):
   the FIDO2 prompt and its PIN entry answer DENIED. If that releases the
   stack and leaves the top view in place (an owner token that is not a view,
   such as a plugin), the top view is cancelled as well;
3. else the top view, through its `onCancel()`.

`IView::onCancel()` returns `REQUEST_POP` by default, and the stack then hides
the modal or pops the view (never the root, so the lock screen ignores it).
Views with a cancel callback override it, run their existing cancel path and
return `CONSUMED`: the input views (T9, PIN entry, slider, date, time, color
picker) pop themselves and call their cancel callback, `InfoView` runs its N
callback (FIDO2 prompt, transfer consent), `ConfirmView` and the BLE pairing
prompt decline, `MessageBox` runs its close callback, `PinChangeView` ends the
wizard through its completion callback, the browser page leaves the browser
and the transfer progress view cancels the send. The `KEY_LONG_PRESS` event is
still published.

## The modal stack

Modals (toasts, context menus, confirm dialogs) are a **stack**, not a single
slot. `showModal(modal)` pushes onto the modal stack on top of any modal
already shown; `hideModal()` removes the top one, revealing the modal beneath it
(or the base view) (`ViewStack.h`, `ViewStack.cpp`). Maximum modal depth is 4 (`ViewStack.h`); when full,
the oldest modal that is not a confirmation is dropped to make room. A
confirmation (`IView::isConfirmation()`: `ConfirmView`, the BLE pairing
prompt, an `InfoView` with Y and N callbacks) is never dropped: when all four
are confirmations, the new modal is refused and not shown (`ViewStack.cpp`).
Its owner sees it as not shown (`showModalPrompt()` returns false) and
answers a host request as denied or timed out; a feedback report is shown
again later.

Key behaviours:

- Re-showing an already-stacked modal lifts it back to the top instead of
  duplicating it, so the shared toast/confirm singletons re-show in place
  (`ViewStack.cpp`). The re-show repaints the composite, so a box that
  shrinks with its new text leaves nothing of the old one behind.
- `ToastView` and `ConfirmView` wrap their message at word boundaries
  (`render::drawWrapped`) and grow the box up to the panel height; text past
  the last line that fits ends with "...".
- `removeModal(modal)` removes a specific modal from any position, used when the
  backing view object is about to be destroyed (e.g. plugin teardown) so the
  stack keeps no dangling pointer (`ViewStack.h`, `ViewStack.cpp`).
- `hasModal()` / `getModal()` report and return the top input-receiving modal
  (`ViewStack.h`).

Stacking or dismissing a modal triggers a composite repaint (base view plus the
remaining modals, bottom-to-top) so a dismissed modal is fully erased from the
framebuffer. The flush itself stays partial - the whole-screen partial covers
the erasure - and ghost hygiene comes from the HAL escalation chain.

## Input dispatch

The UI tick reads the keypad and feeds characters into the stack. The keypad
`Key` enum maps directly to characters: `'0'`-`'9'`, `'Y'` (yes/select), `'N'`
(no/back) (`components/cdc_hal/include/cdc_hal/IKeypad.h`). The keypad
task only scans the expander: it buffers short and long presses as `KeyEvent`s
in the order it detects them and runs no view code. `ui_process` takes the next
event with `getNextEvent()` and calls `dispatchKey` or `dispatchLongPress` on
the UI task; both reset the sleep timer (`components/cdc_os_ui/src/AppUi.cpp`).

Dispatch rules (`ViewStack.cpp`):

- If a modal is shown, the key goes to the **top modal only** and never falls
  through to the view (or lower modals) behind it
  (`ViewStack.cpp`).
- Otherwise the key goes to the current view; a returned `REQUEST_POP` triggers
  a `pop()` (`ViewStack.cpp`).

Long-press dispatch (`ViewStack::dispatchLongPress`) follows the same
modal-first rule, except for `'N'`, the system cancel command described above.

`dispatchTick` ticks the top modal and the current view each iteration
(`ViewStack.cpp`); the main UI tick calls it once per loop
(`AppUi.cpp`).

## Reusable views (cdc_views)

`components/cdc_views/` holds views reusable by any module or by core. Each is a
`ViewBase` subclass with documented keys. Examples:

| View | Purpose | Source |
| --- | --- | --- |
| `ListView` | Scrollable selection menu; keys 2=up, 8=down, Y=select, N=back, 3=context | `components/cdc_views/include/cdc_views/ListView.h`, `ListView.h` |
| `T9InputView` | Phone-style multi-tap text entry; UTF-8 in and out, CP437 only on screen | `components/cdc_views/include/cdc_views/T9InputView.h`, `T9InputView.h` |
| `PinEntryView` | PIN entry | `components/cdc_views/include/cdc_views/PinEntryView.h` |
| `SliderView` | Numeric slider | `components/cdc_views/include/cdc_views/SliderView.h` |
| `ConfirmView` / `MessageBox` / `ToastView` | Confirm dialog, message box, toast | `components/cdc_views/include/cdc_views/ConfirmView.h`, `MessageBox.h`, `ToastView.h` |
| `InfoView` / `QRCodeView` / `CanvasView` | Scrollable info text, QR code, freeform canvas (text, rectangles, lines, pixels, circles, triangles, rounded rectangles, 1-bpp bitmaps, dithered grey fills, plus slider/text/button widgets) | `components/cdc_views/include/cdc_views/InfoView.h`, `QRCodeView.h`, `CanvasView.h` |
| `ContextMenuView` / `ColorPickerView` / `DateInputView` / `TimeInputView` | Context menu and pickers | `components/cdc_views/include/cdc_views/ContextMenuView.h`, `ColorPickerView.h`, `DateInputView.h`, `TimeInputView.h` |
| `IconPickerView` | Grid of the built-in icons, 14 x 5 per page; 2/4/6/8 move, Y selects, N cancels; the footer names the icon | `components/cdc_views/include/cdc_views/IconPickerView.h` |

`ListView` stores its item array by pointer (not copied) and supports an
optional recursive mutex so a cross-task writer can re-point the backing array
safely (`ListView.h`). The on-screen row count is fixed at 4 for the
296x128 panel (`ListView.h`).

A `ListItem` has three optional fields beside the label and the glyph:
`id`, the stable menu action id of the entry (see
[Menu actions](#menu-actions-and-favorites)); `bitmap`, a 16x16 icon drawn left
of the label in place of the bullet; and `count`, a count bubble at the right
end of the row (`CountBubble.h`: the number, `99+` above 99, nothing for 0).

### Icons

`Icons.h` (`components/cdc_views/include/cdc_views/Icons.h`) names every
built-in icon by one `IconId`: `0x001` to `0x0FF` are the CP437 glyphs of the
built-in font (`glyph:XX`, drawn at text size 2 and centered in the 16x16
cell; `0x00`, `0x20` and `0xFF` are no icon), `ICON_BITMAP_BASE` (`0x100`) and
up are the 16x16 bitmaps of `IconArt.inc` in their order there, and
`IconId::NONE` (0) is no icon. Ids and names are a stable contract used by
manifests, the host API and stored favorites; new icons are appended.
`iconByName`, `iconName`, `iconToBitmap`, `drawIcon` and `parseIconBitmap`
convert between names, ids and the bitmap layout of `drawBitmap`
(`ICON_BYTES` = 32 bytes, MSB first, a set bit is black). `IconPickerView`
lists the bitmap icons first, then the glyphs (`iconPickerAt`).

### Menu actions and favorites

Every entry of the system menus has a stable string id such as `bt.power`,
`settings.wifi` or `tool.2fa`; a plugin is `plugin:<id>`. The registry in
`components/cdc_os_ui/include/cdc_os_ui/MenuActions.h` resolves an id to its
name, icon and action:

- built-in actions come from `MenuActionTable` instances, static tables of
  `MenuAction` records (`id`, label key, run function, icon, optional state
  label) that register themselves at construction in the menu files
  (`AppUi.cpp`, `BluetoothMenuUi.cpp`, `WifiMenuUi.cpp`, `MsgTransferUi.cpp`,
  `ExpertMenuUi.cpp`); `ModuleMenu` registers its fixed entries the same way;
- module entries resolve by `core::ModuleMenuItem::id` of a started module
  (see [Developing a module](/dev/module-development/#menu-items-and-views));
- `plugin:<id>` resolves to an installed plugin and starts it as the plugin
  list does.

`resolveMenuAction(id, out)` fills the name, icon, plugin bitmap and count;
`runMenuAction(id)` runs the action. Both return false for an id that names
nothing on this badge. The unlocked screen uses them for its context menus
(a `ContextMenuView` in the `PANEL` style: a 170 px box at y 26 with title,
rule and compact rows; the default `POPUP` style is the centered box) and its
four favorites (`FavoritesStore`, NVS namespace `ui_favorites`: an id
and an icon id per slot). See
[ADR-0031](/dev/adr/0031-stable-menu-ids-and-favorites/).

`ListView` has a pick mode for all lists at once:
`ListView::setPickMode(&mode)` sets a `PickMode` (`onPick`, `onCancel`, the
`root` list, the footer `hint`). While it is set, every list shows `hint` as
its footer, a long Y on an item with an `id` calls `onPick` with a copy of the
item, and N or a long N in `root` calls `onCancel`; in the other lists both
leave one level as usual. Lists a plugin
shows are not affected. Settings → Favorites uses it to let the user browse
the normal menus and pick an entry (`FavoritesUi.cpp`).

Module-specific views (a view only one module uses) belong inside that module,
not in `cdc_views`. See [Developing a module](/dev/module-development/).

### Frame animations (FrameSequencer)

`FrameSequencer` (`components/cdc_views/include/cdc_views/FrameSequencer.h`)
plays a short frame animation in any view. A `FrameSet` holds the frames: 1-bit
bitmaps of one size (Adafruit-GFX `drawBitmap` layout) or a draw callback. A
sequence is a run of frames, forward or backward from a first frame, one
frame every frame time (800 ms by default). It keeps its total time: the next
frame goes out once it is due and the panel completed every requested refresh,
a frame on the panel stays until the next one is due, and on a panel that falls
behind the overdue intermediate frames are skipped. The final frame is always
shown. The view contract:

- start from `onEnter()` or `onResume()` when `FrameSequencer::allowed()`
  (display healthy, no modal);
- return `PARTIAL_LIGHT` from `preferredEnterRefresh()` and true from
  `prefersLightRefresh()` while `running()`, so intermediate frames neither
  escalate nor count toward the settle refresh;
- call `advance(now, !dirty, finalMode)` from `onTick()` and redraw when it
  returns true; the final frame is requested with `finalMode` (for example
  `IDisplay::settleRefresh()`);
- draw `draw(gfx, x, y)` in place of the content while `running()`;
- `finish(finalMode)` skips to the final frame (a key, `onPause()` under a
  modal or another view, sleep); `stop()` aborts without one (a key that
  leaves the view, `onExit()`).

The feedback presenter holds toasts back while `FrameSequencer::anyRunning()`.
The padlock animation (`PadlockAnimation`), the custom lock frames
(`LockImage`) and the plugin canvas (`CanvasView`, frames from a `FrameStore`
through the `host_frames_*` host API) are users of it. The canvas starts a
sequence from the plugin's host call only while it is shown and uncovered,
and any key or cover skips it, so it never enters while running.

## CP437 text: never gfx->print

:::danger[Do not call gfx->print for user/i18n text]
The whole text pipeline (T9 input, i18n, plugin display strings) is canonical
**CP437**. The CalEPD `Epd::print(const std::string&)` overload assumes UTF-8:
it adds 64 to bytes `0x84..0xBE`, which corrupts CP437 text (for example `ae`
`0x84` becomes `0xC4`, a box-line glyph). Use the render helpers instead, which
write each byte straight through `gfx->write()`, bypassing that transform
(`components/cdc_views/src/RenderHelpers.cpp`).
:::

The correct entry points are in `cdc::ui::render`
(`components/cdc_views/include/cdc_views/RenderHelpers.h`):

| Helper | Use | Source |
| --- | --- | --- |
| `printText(gfx, text)` | Built-in 6x8 glcdfont; writes raw CP437 bytes | `RenderHelpers.h`, `RenderHelpers.cpp` |
| `drawText(gfx, text, font)` | Font-aware: raw bytes for the built-in font, CP437-to-Latin1 mapping for TTF-derived GFX fonts | `RenderHelpers.h`, `RenderHelpers.cpp` |
| `drawCp437Text(gfx, text)` | Maps each CP437 byte to Latin-1 for Latin-1-indexed GFX fonts | `RenderHelpers.h`, `RenderHelpers.cpp` |
| `printTruncated`, `drawHeaderLeft/Centered`, `drawFooterBar` | Shared chrome; already byte-safe internally | `RenderHelpers.h`, `RenderHelpers.cpp` |

Internally all three text helpers funnel through `writeRaw`, which loops over
the bytes and calls `gfx->write(byte)` so nothing is transformed
(`RenderHelpers.cpp`).
`drawText`/`drawCp437Text` additionally map CP437 to Latin-1 per byte for
TTF-derived fonts whose glyph index space is Latin-1
(`RenderHelpers.cpp`).

`gfx->print(...)` is acceptable only for pure-ASCII literals (e.g. `"[Y]"` or a
digit buffer), since ASCII is below the corrupting range.

The helpers draw every byte they get, line breaks included. Text that comes
from outside the badge (BLE peer names and offered types, WiFi SSIDs, FIDO2
relying-party IDs and user names) goes through
`cdc::core::cp437::displaySafe(utf8, out, outSize)` before it reaches a view
(`components/cdc_core/include/cdc_core/Cp437.h`). It converts UTF-8 to CP437
like `fromUtf8` and drops every control byte, so the text stays one line and
cannot move or forge the lines around it.

## E-paper refresh modes

The display HAL defines four refresh modes
(`components/cdc_hal/include/cdc_hal/IDisplay.h`):

| Mode | Meaning |
| --- | --- |
| `FULL` | Full refresh, multi-flash OTP waveform, slow, no ghosting |
| `FAST` | Full-screen refresh with the short waveform (single flash); clears most ghosting |
| `PARTIAL` | Fast partial refresh; may ghost; escalated via FAST to FULL by the HAL |
| `PARTIAL_LIGHT` | Partial refresh that is never promoted; for tiny low-churn updates |

`flush(mode)` (async) and `flushSync(mode)` (blocking) both default to `PARTIAL`
(`IDisplay.h`).

Every refresh mode ends with the SSD1680 in deep sleep mode 1 (RAM kept, about
1 uA instead of 20 uA standby); the next refresh wakes it with the hardware
reset and init in `Gdey029T94::_wakeUp()` (`patches/calepd_partial_sleep.patch`).
A partial refresh writes both RAM banks for the whole window, so it does not
depend on the RAM kept in sleep: RAM1 gets the new image, RAM2 the image the
previous partial refresh sent, which the driver keeps
(`Gdey029T94::updateWindow()` in CalEPD). The partial waveform drives
only the pixels that differ; a pixel that keeps its colour, such as the black
footer bar, gets no further drive. The first partial refresh after boot, after
a `FULL` or `FAST` refresh and after a refresh with a BUSY timeout gets the
inverse of the new image in RAM2 and drives every pixel once
(`Gdey029T94::forgetPanelImage()`, called by `driveRefresh()` in
`EpaperDisplay.cpp`). BUSY waits block on the falling-edge
interrupt of the BUSY line with the 5 s timeout
(`patches/calepd_busy_timeout.patch`).

The HAL escalates centrally in `resolveRefresh()`
(`components/cdc_hal/src/EpaperDisplay.cpp`): after
`FEATURE_EPD_MAX_PARTIALS_BEFORE_FAST` (default 50) consecutive partials the
next refresh is promoted to `FAST`, and after
`FEATURE_EPD_MAX_FASTS_BEFORE_FULL` (default 10) fast refreshes the next one is
promoted to `FULL`. Both thresholds, the fast-waveform enable
(`FEATURE_EPD_FAST_REFRESH`) and the long-press-5 manual full refresh
(`FEATURE_EPD_LONGPRESS_FULL_REFRESH`) are build-time flags in
`components/cdc_core/include/cdc_core/feature_flags.h`. See
[ADR-0014](/dev/adr/0014-epaper-refresh-escalation/).

The `ViewStack::render()` path chooses the requested mode:

- Transitions (push/pop/replace, modal dismiss) escalate the pending mode with
  the entering or revealed view's `preferredEnterRefresh()` (default `PARTIAL`).
- For a plain repaint the mode is `PARTIAL_LIGHT` when the current view returns
  `prefersLightRefresh() == true`, else `PARTIAL`; a stronger pending mode wins.
- With modals shown, the composite repaint flushes with `PARTIAL` unless
  something escalated the pending mode.

`prefersLightRefresh()` defaults to false (`IView.h`). The lock-screen view
and the unlocked screen override it to true so their once-a-minute clock and
auto-lock countdown updates are never promoted to a flickering full refresh
while the badge sits idle
(`components/cdc_os_ui/include/cdc_os_ui/views/LockScreenView.h`,
`components/cdc_os_ui/include/cdc_os_ui/views/UnlockedView.h`, `IView.h`).

A long-press on key `5` (when the active view does not consume it) forces a
manual `FULL` refresh as the user-facing anti-ghosting gesture
(`AppUi.cpp`, `FEATURE_EPD_LONGPRESS_FULL_REFRESH`).

`render(synchronous)` flushes via `flushSync` when synchronous and `flush`
otherwise; the main UI tick calls the async path
(`ViewStack.cpp`, `AppUi.cpp`), while the sleep path flushes
synchronously so the panel is settled before sleeping
(`components/cdc_os_ui/src/SleepManager.cpp`).
