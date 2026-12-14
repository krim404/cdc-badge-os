---
title: Alarms
description: Time-based alarms that make the frontlight blink, with snooze, repeats on chosen weekdays, and alarms set by plugins.
sidebar:
  order: 11
---

The badge can ring alarms at a set time. An alarm has no sound: the frontlight
blinks at full brightness and the alarm screen shows the time and the label.
Alarms are managed from **Main Menu → Alarms**.

Alarms need a set clock. Set it in [Settings](/guide/settings/) or over
[Wi-Fi](/guide/wifi-time/). While the clock is not set, no alarm rings and no
alarm can be added, edited or enabled; the Alarms menu says so when it opens.

## The alarm list

The list shows every alarm, one per row, followed by **+ New alarm** and, if
there is at least one alarm, **Delete all**:

- `[x]` for an enabled alarm, `[ ]` for a disabled one
- the time (local time, see the timezone in [Settings](/guide/settings/))
- the repeat: **Once**, **Daily**, **Mon-Fri**, **Weekend** or the chosen days
  (for example `Mo,We,Fr`)
- the label, if there is one
- for an alarm set by a plugin, the plugin name in brackets

Your alarms and the alarms of all plugins share one pool of 64. When it is
full, adding an alarm shows "No free alarm slot".

## Adding an alarm

1. Select **+ New alarm**.
2. Enter the time (<kbd>4</kbd> and <kbd>6</kbd> switch between hour and minute)
   and confirm with <kbd>Y</kbd>.
3. Choose the repeat:
   - **Once** rings at the next occurrence of the time, today or tomorrow.
   - **Daily**, **Mon-Fri**, **Weekend** repeat on those days.
   - **Custom days** opens a checklist of the weekdays: <kbd>Y</kbd> checks or
     unchecks the selected day, **OK** continues. At least one day must be
     checked.
4. Enter a label (optional, up to 32 characters) and save with <kbd>Y</kbd>.

A new alarm is enabled. A time that has already passed today first rings on
its next day.

## Changing and deleting

Select an alarm to open its menu:

- **Enable** / **Disable** switches the alarm on or off. A disabled alarm keeps
  its settings. A one-shot alarm whose time has passed cannot be enabled again;
  use **Edit** to give it a new time.
- **Edit** runs the same steps as adding, with the current values filled in.
  Saving enables the alarm.
- **Delete** removes the alarm after a confirmation.

Alarms of plugins can only be enabled, disabled and deleted here.

**Delete all** at the end of the list asks "Delete all alarms (5)?" with the
number of alarms. <kbd>Y</kbd> deletes every alarm in the list, those of
plugins included; <kbd>N</kbd> keeps them.

## When an alarm rings

The frontlight blinks fast at full brightness and the alarm screen appears
over whatever is shown, also on the locked badge:

| Key | Action |
|-----|--------|
| <kbd>Y</kbd> | Stop the alarm |
| <kbd>N</kbd> | Snooze: the alarm rings again in 5 minutes |
| Hold <kbd>N</kbd> | Stop the alarm |

Other keys do nothing while the alarm rings. Stopping the alarm on the locked
badge returns to the lock screen and unlocks nothing.

- Without a reaction the alarm stops after 5 minutes.
- After the alarm the frontlight returns to the state it had before.
- A one-shot alarm is disabled after it rang (a one-shot alarm of a plugin is
  deleted). A repeating alarm stays enabled for its next day.
- Deleting or disabling the ringing alarm (with **Delete all**, from the serial
  console, or by its plugin) stops it at once.
- While a FIDO2 request is open, the frontlight blinks and the alarm screen
  follows once the request is answered.

## Alarms and sleep

- In light sleep the badge wakes at the alarm time at the latest, whatever the
  **Sleep Interval** in [Settings](/guide/settings/).
- In deep sleep the badge wakes at the next alarm, restarts and rings the alarm
  once it has booted.
- An alarm that is reached late still rings within 10 minutes of its time. An
  alarm missed by more than 10 minutes (for example because the battery was
  empty) does not ring afterwards; a missed one-shot alarm is disabled (a
  plugin's deleted) like one that rang.
- The badge does not go to light sleep while an alarm rings.

## Alarms of plugins

A plugin with the `alarm` permission can set its own alarms. They ring like
your alarms, also when the plugin is not running, and show the plugin's label.
Uninstalling the plugin deletes its alarms.

## Alarms from the serial console

After `AUTH`, the `ALARM` command of the [serial console](/power/serial-console/)
manages the same alarms as the menu:

```text
ALARM ADD 06:30 weekdays Wake up
OK 7
ALARM LIST
| 7 06:30 weekdays on system 2026-12-14T06:30 Wake up
OK
ALARM OFF 7
OK
```

- `ALARM ADD <HH:MM> [<repeat> [<label>]]` adds an alarm. The repeat is `once`
  (the default), `daily`, `weekdays` (Monday to Friday), `weekend` or a list of
  days such as `Mo,We,Fr` (`Mo`, `Tu`, `We`, `Th`, `Fr`, `Sa`, `Su`). A label
  needs the repeat before it.
- `ALARM LIST` shows every alarm with its id. `ALARM DEL <id>` deletes one,
  `ALARM ON <id>` and `ALARM OFF <id>` enable and disable it. Alarms of plugins
  can be listed, enabled, disabled and deleted, as in the menu.
- `ALARM CLEAR` deletes every alarm, like **Delete all**, and replies
  `OK <count>` with the number deleted.
- `ALARM STOP` and `ALARM SNOOZE` act like <kbd>Y</kbd> and <kbd>N</kbd> on a
  ringing alarm.

Changes from the console show no message on the badge. The full syntax and the
replies are in the [serial command reference](/dev/proto/serial-commands/#alarms-alarm-auth-gated).
