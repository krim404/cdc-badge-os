---
title: "ADR-0032: Keypad operating concept"
description: One meaning per key and press type across every screen, so the 12-key badge stays predictable for users and plugins.
sidebar:
  order: 32
---

**Status**: accepted
**Date**: 2026-12-14
**Source**: `components/cdc_views/include/cdc_views/KeyCodes.h`; `components/cdc_ui/src/ViewStack.cpp` (`dispatchLongPress`); `components/cdc_ui/include/cdc_ui/IView.h` (`onCancel`, `isConfirmation`); `components/cdc_os_ui/src/AppUi.cpp` (`ui_process`, rescue chord); `components/cdc_os_ui/include/cdc_os_ui/FeedbackPresenter.h` (`feedbackDropsKey`); `components/cdc_hal/include/cdc_hal/KeypadScanner.h`; the views in `components/cdc_views`, `components/cdc_os_ui/src/views`, `components/plugin_manager` and the `mod_*` components; user guide `start/keypad-navigation.md`

## Context

The badge has no touchscreen and no pointer: twelve keys in a phone grid (`1` to `9`, `N`, `0`, `Y`)
drive every screen, every input view and every plugin UI. Each key has a short and a long press.
Without one fixed meaning per key, every view invents its own, users cannot predict what a key does,
and a plugin could take over the way back. The e-paper panel refreshes slowly, so a key that lands
on a screen the user has not seen yet must not act on it.

## Decision

Every screen follows this table. A view may leave a key unused; it may not give a key listed here a
different meaning.

| Key | Short press | Long press |
| --- | --- | --- |
| <kbd>Y</kbd> | Confirm, OK, save, select, open the highlighted item | Select in a picking mode (for example assigning a favorite); otherwise the view's own use or nothing |
| <kbd>N</kbd> | Back, decline, delete the last character in text input; acts on release | System cancel: leaves the topmost dialog, popup, input or screen exactly one level, as that level's own cancel would (ADR-0021). No view or plugin can override it |
| <kbd>2</kbd> / <kbd>8</kbd> | Up / down | Jump to the first / last list item |
| <kbd>4</kbd> / <kbd>6</kbd> | Left / right (grids, rows, sliders, pages) | Same as short where a view repeats; previous / next field where the short press types a digit (date and time input) |
| <kbd>3</kbd> | Context menu of the highlighted item or screen, where one is offered | View's own use |
| <kbd>5</kbd> | Action or context menu of the focused element on navigable screens (unlocked screen) | Manual full refresh of the e-paper on screens that do not use the key |
| <kbd>0</kbd> to <kbd>9</kbd> | Characters in T9 text input (multi-tap), digits in PIN, date and time input | The literal digit in T9 text input |
| <kbd>N</kbd> + <kbd>Y</kbd> together | Rescue chord: back to a clean locked state from any state, without a reset | |
| <kbd>1</kbd> + <kbd>9</kbd> together | Lock screen only: turns the key lock on | Held for 2 s in a later press: turns the key lock off |

Further rules:

- Keys pressed while a feedback toast is shown or due are discarded, except the long <kbd>N</kbd>
  (`feedbackDropsKey`). A badge PIN entry always gets its keys, and after 3 toasts in a row keys pass
  for 3 s (ADR-0017). A key never acts on a screen that is not on the panel yet.
- Confirmations of security relevance (pairing, FIDO2 user presence, transfer consent, OpenPGP and
  PIV touch, certification) accept <kbd>Y</kbd> only from the badge keypad (`isConfirmation`), never
  from a connected Bluetooth keyboard or the serial console.
- Lock screen: any key opens the PIN entry, <kbd>3</kbd> opens the lock-screen menu, the long
  <kbd>N</kbd> does nothing, and holding <kbd>N</kbd> for 5 seconds enters deep sleep. Unlocked
  screen: <kbd>2</kbd>, <kbd>4</kbd>, <kbd>6</kbd>, <kbd>8</kbd> move the focus, <kbd>5</kbd> acts
  on it, <kbd>3</kbd> edits a focused favorite, <kbd>Y</kbd> opens the main menu,
  <kbd>N</kbd> locks.
- Key lock: while it is on, the lock screen takes no key, no long press, no rescue chord and no
  keyboard key; only <kbd>1</kbd> + <kbd>9</kbd> held alone for 2 s ends it. It acts only while no
  view or modal covers the lock screen, so alarms and prompts keep their keys. The key scanner runs
  it on the keypad task (`KeypadScanner.h`), so it can be turned off while the UI task hangs, after
  which the rescue chord works again. Its state is kept in RAM only.
- Every footer names the keys a screen uses (`[Y] OK [N] Back`, `[3] Menu`, `[5] Options`).
- A connected keyboard maps onto the same model: arrows are <kbd>2</kbd>, <kbd>4</kbd>,
  <kbd>6</kbd>, <kbd>8</kbd>, Enter is <kbd>Y</kbd>, Escape is <kbd>N</kbd>, a long Escape is the
  long <kbd>N</kbd>, and text keys feed the focused text input directly. In the full-screen
  text editor Backspace deletes and Escape cancels the input, as text editors on a computer do;
  the badge keys keep their meaning there (<kbd>N</kbd> deletes).
- Plugins receive the same keys through the host API and follow this table; the long <kbd>N</kbd>
  and the rescue chord never reach a plugin as ordinary keys. A plugin subscribed to
  `EVENT_KEY_LONG_PRESS` learns of the long <kbd>N</kbd> as an event after the cancel ran.

## View catalog

This catalog covers firmware 0.9.1, including the external keyboard editor, the icon picker, the
navigable unlocked screen and the favorites pick mode. It lists what each view type does with the
keys; the rows hold where a view does not say otherwise:

- A key a view does not list does nothing in it. A short press that a plugin-owned view or modal
  received is also published as `KEY_PRESSED`, a long press as `KEY_LONG_PRESS`; the foreground
  plugin gets them while one of its views has the input focus (`host_api_event.cpp`). Keys of
  badge views are not published.
- The long <kbd>N</kbd> runs the view's `onCancel()`. The default closes the view; a view with a
  cancel callback runs it, exactly like its short cancel.
- The long <kbd>5</kbd> refreshes the panel whenever the view ignores it (`dispatchLongPress` in
  `AppUi.cpp`).
- Short presses arrive on key-down, except <kbd>N</kbd> (always on release) and <kbd>Y</kbd> (one
  scan later, for the rescue chord). Views marked "on release" get every short press on release,
  so a held key yields only its long press (`KeysOnRelease.h`, `KeypadScanner.h`).
- "Confirmation" means `isConfirmation()` is true: the view takes <kbd>Y</kbd> only from the
  keypad, a full modal stack never drops it, and a language reload waits for it.

### Lists and menus

| View | Purpose | Keys | Footer | Closes by itself | Opened by plugins |
| --- | --- | --- | --- | --- | --- |
| `ListView` | Every menu and item list | <kbd>2</kbd>/<kbd>8</kbd> move with wrap-around, long: first/last item; <kbd>Y</kbd> runs the select callback (none bound: the key stays free for the plugin); <kbd>3</kbd> runs the menu callback where one is bound; <kbd>N</kbd> back. Pick mode: long <kbd>Y</kbd> picks the item, <kbd>N</kbd> in the root list and the long <kbd>N</kbd> in any list leave the pick mode | `[Y] OK [N] Back`, or the hint the owner sets; in pick mode `[long Y] as favorite` | no | `host_ui_push_list`, `host_ui_replace_list` (footer: `host_ui_set_view_footer`); plugin lists take no part in the pick mode |
| `ContextMenuView` | Popup of actions over a screen, opened with <kbd>3</kbd> | <kbd>2</kbd>/<kbd>8</kbd> move with wrap-around, long: first/last item; <kbd>Y</kbd> closes the popup, then runs the entry; <kbd>N</kbd> and long <kbd>N</kbd> close it | none | after 60 s without navigation | `host_ui_push_context_menu` |
| `PluginListView` | Installed plugins | As `ListView`; <kbd>Y</kbd> starts the plugin (a new or changed one first shows its permission page), <kbd>3</kbd> opens Start/Stop, Enable/Disable, Uninstall and more | `[Y] Start [3] Menu [N] Back` | no | no |
| `PluginInfoView` (permission page) | Manifest, size and permissions of a plugin before its first start | <kbd>2</kbd>/<kbd>8</kbd> scroll, long: first/last page; <kbd>Y</kbd> confirms the permissions and starts the plugin, only from the keypad (confirmation); <kbd>N</kbd> and long <kbd>N</kbd> back without starting | `[Y] Allow [N] Back` | no | no |
| `VfatExplorerView` | Files of the USB drive (Tools) | As `ListView`; <kbd>Y</kbd> opens a folder or a viewable file; <kbd>3</kbd> opens New, Open, Edit, Delete or Add; <kbd>N</kbd> goes up one folder, in the root folder back; long <kbd>N</kbd> leaves the explorer | `[Y] Open [3] Menu [N] Back`; free and total space in the title after the path | no | no |
| `BleScanView`, `MsgPeerView`, WiFi scan list | Scan results | As `ListView`; the scan runs while the list is visible | `[Y] OK [N] Back`; the WiFi list `[Y] Select` | no | no |

### Dialogs and notices

| View | Purpose | Keys | Footer | Confirmation | Closes by itself | Opened by plugins |
| --- | --- | --- | --- | --- | --- | --- |
| `ConfirmView` | Modal yes/no question, also the OpenPGP and PIV touch prompt (`TouchPrompt`), the OATH touch prompt and the HMAC challenge-response prompt | <kbd>Y</kbd> confirms, <kbd>N</kbd> and long <kbd>N</kbd> deny; both close the dialog first | `[Y] Approve  [N] Deny` inside the box | yes | OpenPGP and PIV touch prompts refuse after 15 s (`TouchConfirm::kTimeoutMs`) | `host_ui_push_confirm` |
| `InfoView` | Scrollable text page: details, help, firmware check | <kbd>2</kbd>/<kbd>8</kbd> scroll, long: first/last page; <kbd>Y</kbd>, <kbd>N</kbd>, <kbd>3</kbd> run the owner's callbacks where bound; <kbd>N</kbd> without a callback goes back | `[2/8] Scroll [N] Back`, or the owner's hint | only with both a Y and an N callback | no | `host_ui_push_info` |
| `InfoView` as FIDO2 presence prompt | Approve a FIDO2 operation | <kbd>Y</kbd> approves, <kbd>N</kbd> and long <kbd>N</kbd> deny; holds the stack exclusively | `[Y] Approve  [N] Deny` | yes | denied after 30 s | no |
| `InfoView` as transfer consent | Accept a message offered over BLE | <kbd>Y</kbd> accepts (on a locked badge after the PIN), <kbd>N</kbd> and long <kbd>N</kbd> decline | `[Y] Accept [N] Decline` | yes | the offer expires after 30 s (`kConsentTimeoutMs`) | no |
| `MarkdownView` | Markdown and HTML documents, plugin help, the browser page | <kbd>2</kbd>/<kbd>8</kbd> scroll one row, long: top/bottom; <kbd>4</kbd>/<kbd>6</kbd> select the previous/next link, checkbox or image; <kbd>Y</kbd> activates it; <kbd>N</kbd> back | `[2/8] Scroll [N] Back`; while a link or image is selected its target, then `[Y] Open [N] Back` | no | no | `host_ui_view_markdown` |
| `BrowserPageView` | Web page in the browser module | As `MarkdownView`; <kbd>Y</kbd> without a selection opens the link list; <kbd>3</kbd> opens the page menu; <kbd>N</kbd> goes back in the history, at its start out of the browser; long <kbd>N</kbd> closes the page (back to the bookmarks list) | URL, or the target of the selection, then `[Y] Links [3] Menu [N] Back` (`[Y] OK [3] Menu [N] Back` with a selection); a long URL is cut with `..` | no | no | no |
| `QRCodeView` | QR code, for example My vCard | <kbd>N</kbd> back; every other short key is swallowed | `[N] Back` | no | no | no (plugins draw QR codes on a canvas) |
| `ImageView` | Picture viewer | <kbd>Y</kbd> toggles fit and actual size; in actual size <kbd>2</kbd>/<kbd>4</kbd>/<kbd>6</kbd>/<kbd>8</kbd> pan; <kbd>N</kbd> back | `[Y] Zoom [2/4/6/8] Pan [N] Back` | no | no | `host_ui_view_image` |
| `ToastView` (timed) | Short message over the screen | <kbd>Y</kbd>, <kbd>N</kbd> and long <kbd>N</kbd> close it | none | no | after its time, at least 1 s (default 1.5 s) | `host_ui_push_toast`, `host_ui_push_message` |
| `ToastView` (waiting) | Message without time limit, for example "Slot map invalid" | <kbd>Y</kbd>, <kbd>N</kbd> and long <kbd>N</kbd> close it | none | no | no | `host_ui_push_toast` with duration 0 |
| `ToastView` (feedback report) | Result of a host operation (`FeedbackPresenter`) | takes no key; keys are dropped while it is due or shown; the long <kbd>N</kbd> passes to the dialog or screen below it | none | no | after its time, counted from the refresh that shows it | no |
| `ReceivedNoticeView` | Notice of a received transfer | <kbd>Y</kbd> opens what arrived (where its handler offers a view), <kbd>N</kbd> and long <kbd>N</kbd> close | `[Y] Open [N] Close` in the text | no | after 30 s | no |
| `LoadingToast` | Browser page load | <kbd>N</kbd> and long <kbd>N</kbd> cancel the load; <kbd>Y</kbd> does nothing | none | no | when the page is loaded | no |
| `MessageBox` | Modal message box | <kbd>Y</kbd>, <kbd>N</kbd> and long <kbd>N</kbd> close it and run its close callback | none | no | optional timeout | no |
| `MsgProgressView` | Send or receive progress of a transfer | <kbd>N</kbd> and long <kbd>N</kbd> cancel a send or hide a receive (the receive goes on); every other key is swallowed | `[N] Cancel` (send), `[N] Hide` (receive) | no | when the transfer ends | no |
| Module status views (`HidStatusView`, `UsbHidStatusView`, `UsbMscStatusView`, `OtpHidStatusView`, `BlePairingView`, `BleClientPairView`) | State of a service, pairing in progress | <kbd>N</kbd> and long <kbd>N</kbd> back (`BleClientPairView` also ends the pairing) | `[N] Back` or `[N] Exit` | no | `BleClientPairView` when the pairing ends | no |
| `OathCodeView` | Current OATH code | <kbd>Y</kbd> types the code over USB or BLE HID; <kbd>3</kbd> opens the context menu (Next code for HOTP, Edit); <kbd>N</kbd> back | `[Y] Type  [3] Menu  [N] Back` with a keyboard, else `[3] Menu  [N] Back` | no | no | no |

### Input views

| View | Purpose | Keys | Footer | Closes by itself | Opened by plugins |
| --- | --- | --- | --- | --- | --- |
| `T9InputView` (T9 line) | Text input | <kbd>0</kbd> to <kbd>9</kbd> multi-tap, committed after 2 s or another key; long digit inserts the digit; <kbd>Y</kbd> saves; <kbd>N</kbd> deletes the last character (nothing on empty text); long <kbd>N</kbd> cancels. Serial `PASTE` appends text | `[0-9] T9 [Y] OK`, or the owner's hint | no | `host_ui_push_t9_input` |
| `T9InputView` (keyboard editor) | The same input while a keyboard is connected: full screen, multi-line, free cursor | Keyboard: characters insert at the cursor, arrows, Home, End move it, Backspace and Delete delete, Enter saves, Shift+Enter adds a newline where allowed, Escape and long Escape cancel. Keypad: <kbd>Y</kbd> saves, <kbd>N</kbd> deletes before the cursor, digits type multi-tap at the end | `[Y] Save [N] Delete Enter/Esc` | no; it turns back into the T9 line when the keyboard disconnects | as the T9 line |
| `PasswordT9View` | Masked text input | As `T9InputView`; long <kbd>Y</kbd> shows or hides the text, also in the keyboard editor | `[hold Y] Show [Y] Save` / `[hold Y] Hide [Y] Save` | no | `host_ui_push_password` |
| `PinEntryView` | Badge PIN, plugin PIN | <kbd>0</kbd> to <kbd>9</kbd> add a digit; <kbd>Y</kbd> verifies; <kbd>N</kbd> deletes the last digit, on an empty entry cancels; long <kbd>N</kbd> cancels. Unlock entry with USB: on release, long <kbd>Y</kbd> verifies and keeps USB unlocked, long digit adds the digit. Locked out: <kbd>N</kbd> back, <kbd>Y</kbd> factory reset where the PIN record is lost | `[0-9] Input [Y] OK`, `[Y] OK [hold Y] Keep USB unlocked`, `[N] Back`, `[Y] Factory reset [N] Back` | no | `host_ui_push_pin_entry` (not bound to the badge PIN) |
| `PinChangeView` | Set or change the badge PIN | <kbd>0</kbd> to <kbd>9</kbd> add a digit; <kbd>Y</kbd> confirms the step; <kbd>N</kbd> deletes, on an empty step goes back one step, on the first step cancels; long <kbd>N</kbd> cancels the wizard | `[0-9] Input [Y] OK` | no | no |
| `SliderView` | Numeric setting such as brightness | <kbd>4</kbd>/<kbd>6</kbd> decrease/increase, repeating while held; <kbd>Y</kbd> saves; <kbd>N</kbd> and long <kbd>N</kbd> cancel | `<4 6> Adjust [Y] Save` | no | `host_ui_push_slider` |
| `DateInputView` | Date as day, month, year | On release. <kbd>0</kbd> to <kbd>9</kbd> type, advancing after two digits; long <kbd>4</kbd>/<kbd>6</kbd> previous/next field; <kbd>Y</kbd> confirms, an impossible date stays open with "Invalid date"; <kbd>N</kbd> clears the field, on an empty field cancels; long <kbd>N</kbd> cancels | `[0-9] [hold 4/6] Field [Y] OK [N] Clear` | no | `host_ui_push_date` |
| `TimeInputView` | Time as hour and minute | As `DateInputView` with two fields, hours clamped to 0 to 23, minutes to 0 to 59 | `[0-9] [hold 4/6] Field [Y] OK [N] Clear` | no | `host_ui_push_time` |
| `ColorPickerView` | RGB color | <kbd>2</kbd>/<kbd>4</kbd>/<kbd>6</kbd>/<kbd>8</kbd> move in the color field, <kbd>7</kbd>/<kbd>9</kbd> intensity, all repeating while held; <kbd>Y</kbd> saves; <kbd>N</kbd> and long <kbd>N</kbd> cancel | `[2/4/6/8] mix  [7/9] intensity  [Y] OK` | no | `host_ui_push_color_picker` |
| `IconPickerView` | Built-in icon, for a favorite or a plugin | <kbd>4</kbd>/<kbd>6</kbd> previous/next icon, <kbd>2</kbd>/<kbd>8</kbd> icon above/below; <kbd>Y</kbd> selects; <kbd>N</kbd> and long <kbd>N</kbd> cancel | `[Y] OK [N] Back`, the icon name on the left | no | `host_ui_push_icon_picker` |

### System screens

| View | Purpose | Keys | Footer | Confirmation | Closes by itself |
| --- | --- | --- | --- | --- | --- |
| `LockScreenView` | Root screen of the locked badge | On release. <kbd>3</kbd> opens the lock-screen menu (Light, module and plugin entries); any other key opens the PIN entry (or the PIN setup); long presses do nothing except the long <kbd>5</kbd> refresh; long <kbd>N</kbd> does nothing; <kbd>N</kbd> held 5 s enters deep sleep; <kbd>1</kbd> + <kbd>9</kbd> turn on the key lock, which drops every key until both are held for 2 s | `Any key: unlock  [3]: menu`, `Any key: set PIN  [3]: menu`, `Keys locked: hold 1+9 for 2 s to unlock`, or the sleep, ship mode and battery texts | no | never |
| `UnlockedView` | Screen of the unlocked badge: status bar, light and alarm tiles, four favorites | <kbd>4</kbd>/<kbd>6</kbd> move within the row, <kbd>2</kbd>/<kbd>8</kbd> to the status bar or the tiles; <kbd>5</kbd> opens the context menu of a status icon, the light or the alarm tile, runs a favorite, or edits an empty one; <kbd>3</kbd> edits a favorite; <kbd>Y</kbd> opens the main menu; <kbd>N</kbd> and long <kbd>N</kbd> lock. Other keys first end a running padlock animation. In its context menu (the standard context menu, drawn as a panel): <kbd>2</kbd>/<kbd>8</kbd> move with wrap-around, long: first/last entry; <kbd>Y</kbd> runs the entry; <kbd>N</kbd> and long <kbd>N</kbd> close the menu; it closes by itself after 60 seconds | focused item left; `[5]Options [Y]Menu [N]Lock`, `[5]Start [3]Edit ...` or `[5]Edit ...` right | no | auto-lock |
| `AlarmView` | Ringing alarm | On release. <kbd>Y</kbd> stops, <kbd>N</kbd> snoozes, long <kbd>N</kbd> stops; every other key and long press is swallowed | `[Y] Stop [N] Snooze` | no | stops after 5 min |
| `BlePairingPromptView` | Bluetooth pairing request (host or client device) | <kbd>Y</kbd> accepts (on a locked badge after the PIN), <kbd>N</kbd> and long <kbd>N</kbd> reject | `[Y] Accept   [N] Reject` inside the box | yes | rejects after 30 s, closes when the pairing no longer waits |
| Rescue chord | Any state | <kbd>N</kbd> + <kbd>Y</kbd> denies an open FIDO2 request, unloads plugins, closes every dialog and view and locks | | | |

### Canvas and plugin views

| View | Purpose | Keys | Footer | Opened by plugins |
| --- | --- | --- | --- | --- |
| `CanvasView` | Free drawing surface of a plugin, with widgets | A focused widget takes its keys first: slider widget <kbd>6</kbd>/<kbd>2</kbd> increase, <kbd>4</kbd>/<kbd>8</kbd> decrease, <kbd>Y</kbd> commits, <kbd>N</kbd> cancels; text widget <kbd>0</kbd> to <kbd>9</kbd> multi-tap, long digit inserts the digit, <kbd>Y</kbd> commits, <kbd>N</kbd> deletes the last character, on empty text cancels; button widget <kbd>Y</kbd> commits, <kbd>N</kbd> cancels. Every other key goes to the plugin's key action; without one (`key_action_id` 0) <kbd>N</kbd> closes the canvas. Other long presses go to the plugin's long-press action; while one is set, short presses arrive on release. Key repeat as the plugin sets it. Long <kbd>N</kbd> closes the canvas | the plugin's footer | `host_view_canvas_push`, `host_view_canvas_set_long_press_action`, `host_view_canvas_set_key_repeat` |
| `ImageView`, `MarkdownView`, `InfoView`, `ListView`, `ContextMenuView`, `ConfirmView`, the input views | Standard views on behalf of a plugin | As above; the view is plugin-owned and framed | as above, list and view footers settable | see the tables above |

## Consequences

- Users learn one model: <kbd>Y</kbd> forward, <kbd>N</kbd> back, long <kbd>N</kbd> out, <kbd>3</kbd>
  more options, and it holds in plugins too.
- A stuck or hostile screen can always be left (long <kbd>N</kbd>) and the badge can always be
  locked cleanly (rescue chord).
- Views that need more actions than the table offers put them into a context menu on
  <kbd>3</kbd> or <kbd>5</kbd> instead of reassigning a key.
- New input methods (keyboard, serial PASTE) map onto these meanings and do not add new ones;
  security confirmations stay bound to the physical keypad.
- New views are added to the view catalog and follow the table.
