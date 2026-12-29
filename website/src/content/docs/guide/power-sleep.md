---
title: Power, battery & sleep
description: "How the badge saves power: light sleep, deep sleep, wakeup, battery display and keeping it awake."
sidebar:
  order: 4
---

The badge has two sleep modes plus a normal active mode. Both sleep modes are
driven from the lock screen, so they only take effect once the badge is locked.

## Light sleep

When the lock screen has been idle for a while, the badge enters **light
sleep**. In light sleep the CPU is paused but the badge wakes again quickly.

- **Idle delay:** light sleep starts after **2 minutes** of inactivity on the
  lock screen.
- A small light-sleep indicator is shown on the lock screen while it is active.
- Light sleep is only entered from the lock screen; it never starts while you are
  inside a menu.
- Entering light sleep closes any dialog shown over the lock screen. A pending
  BLE pairing or message offer is rejected.

### What stops light sleep

The badge will not enter (or stay in) light sleep when:

- **USB is connected.** USB power is present, or a computer has enumerated the
  badge. The idle timer is reset so the badge stays responsive.
- **Sleep is inhibited** (see [Keeping the badge awake](#keeping-the-badge-awake)
  below).
- **An [alarm](/guide/alarms/) rings.**
- **A scan or pin signal waits for the unlock**, for at most 2 minutes.

### Waking from light sleep

Light sleep can wake from these sources:

| Wakeup | What happens |
|--------|--------------|
| Key press | The light-sleep indicator is removed, the display refreshes, and the badge returns to the normal lock screen. |
| USB connected | Plugging in USB wakes the badge immediately and the USB connection is re-enumerated, so the badge appears on the host without unplugging again. |
| Timer | The badge briefly wakes to refresh the clock, then goes back to sleep. A charger event without USB (for example a change of the charge status) does the same. At the time of an [alarm](/guide/alarms/) the badge wakes fully and rings it. With the [beacon search](#beacon-search) on, the badge also scans for other badges and wakes fully when it finds a new one. |
| Scanner, button or sensor | Only with a plugin that [starts by a device](/power/plugins/manage/#start-by-a-device): its signal wakes the badge and an alert asks to unlock. After data from a scanner the badge first waits up to 3 seconds for the complete scan and goes back to sleep without one. |

The timer wakeup interval is the **Sleep Interval** value in
[Settings](/guide/settings/); with an alarm set, the timer fires at the alarm
time if that comes first, and with the beacon search on, it fires at least
every 30 seconds.

A Sleep Interval of one minute or more is aligned to the clock: each timer
wakeup falls about 0.1 seconds after a minute starts, so the lock-screen clock
changes with the minute and every timer wakeup redraws it once. With a longer
interval the wakeup falls on the last minute boundary within the interval.
This also works while the clock is not set.

Wakeup rules:

- The key and charger wake signals and the timer are armed again before every
  light sleep, so each sleep wakes the same way as the first one.
- Every wakeup checks the keypad. A key event during sleep, or a key held when
  the badge wakes, counts as a key press even if the badge woke on the timer.
  If the wake signal of a key press is lost, the badge therefore wakes fully at
  the next timer wakeup, at most one Sleep Interval later.
- Any wakeup while USB is present ends light sleep.
- The pin of a scanner, button or sensor is armed only while a plugin uses it
  and the line is at rest.
  After three wakeups without an unlock it is not armed again until the badge is
  unlocked. A scanner that keeps reading draws far more power than the sleeping
  badge.
- With the [key lock](/guide/lock-and-pin/#key-lock) on, a key press does not end
  light sleep: the badge checks for about half a second whether <kbd>1</kbd> and
  <kbd>9</kbd> are held, then sleeps on without redrawing the screen. Holding
  both for 2 seconds turns the key lock off and wakes the badge.
- The key that wakes the badge only wakes it: it does not open PIN entry, and
  a key held at wakeup does nothing until it is released. Holding <kbd>N</kbd>
  still counts for the deep-sleep trigger, so it works straight from light
  sleep.

### Beacon search

With **Background search** on (see
[Beacon search](/guide/bluetooth/#beacon-search)), light sleep works in short
steps:

- The timer wakes the badge about 0.1 seconds after every full and half minute
  of the badge clock, so the minute-aligned clock wakeup falls on one of them.
- At each of these wakeups the badge refreshes the clock as usual, then scans
  for about 5 seconds with the radio on, and advertises at the fast rate
  meanwhile when **Send beacon** is on. Then it goes back to sleep. The
  Bluetooth radio is off while the badge sleeps.
- If a badge connects during the scan, for example a known badge that sends,
  the badge wakes fully and stays awake until the transfer ends.
- If the scan finds a badge that is new, the badge wakes fully and shows the
  alert over the lock screen. It returns to light sleep after the usual
  2 minutes without a key press.
- The sleep watchdog follows the shorter timer; the scan takes well under its
  40-second margin.
- Without Bluetooth, for example after switching Bluetooth off, the badge does
  not wake for the search.

Power impact: the badge is awake for about 5 seconds of every 30 instead of a
moment per minute, with the radio scanning all that time. This costs noticeably
more battery in light sleep than the sleep without the search. Switch the
search off when you do not need it; it is off by default.

### External keyboard

A keyboard connected under **Connect device** (see
[Client devices](/guide/bluetooth/#client-devices-connect-device)) does not
keep the badge awake by being connected; its key presses do, like keypad
keys. Light sleep switches the radio off, so the link drops, and a key on the
keyboard cannot wake the badge.

After a key wakes the badge, it tries to
reconnect the keyboard by itself: in windows of about 2.5 seconds every
6 seconds while it is awake and Bluetooth is on, never during light sleep.
Most keyboards advertise only for a while after a key press, so press a key
on the keyboard after waking the badge. The first keys typed before the link
is back are lost; reconnecting takes up to about 6 seconds.

### Power saving in sleep

- The secure element is put into its sleep mode before every light sleep and
  before deep sleep. This ends its secure session. The first action that needs
  it afterwards (PIN check, FIDO2, smartcard, 2FA, passwords) wakes it and sets
  up a new session, which makes that first action a few hundred milliseconds
  slower. A wake that fails is
  retried twice; if it still fails, only that action reports an error and the
  next action tries again.
- The secure element sleeps only with its application firmware 2.2.0 or newer.
  Older firmware can raise a false alarm around sleep, and an alarm locks the
  badge until the secure element loses power (see
  [System lockdown](/security/caveats/#system-lockdown)). With older firmware
  the secure element stays awake, which costs about 1 mA in sleep. After
  every power-on the badge then shows `TROPIC01 FW <version>` and
  `update recommended`; press **Y** or **N** to close the notice. The Expert
  menu hardware info and `VERSION` over the serial console mark the version
  the same way. Update the secure-element firmware with the updater from the
  repository `krim404/cdc-badge-updater` and follow its instructions.
- The e-paper controller sleeps between refreshes. Every refresh wakes it with
  a short reset, which adds a little over 20 ms.
- While the display refreshes, the processor waits for the panel's ready
  signal instead of checking it every millisecond.
- The front light stays lit in light sleep only while it is on, for example
  after **Light** in the lock-screen menu. Otherwise the 40 MHz crystal that
  drives the light is switched off in light sleep.

### Sleep watchdog

A watchdog guards every light sleep, so a sleep that never wakes or a wakeup
that hangs restarts the badge instead of leaving it frozen until the RESET
button is pressed.

- It is armed before every light sleep, so it starts again each time the badge
  goes back to sleep after a timer wakeup. When the badge leaves light sleep
  it is switched off; it never runs while the badge is in use.
- With a timer wakeup it runs out **40 seconds** after the timer should have
  woken the badge.
- With the Sleep Interval set to **Never** (no timer wakeup, only a key or USB
  wakes the badge) the time asleep does not count: it runs out only if going
  to sleep or waking up takes longer than 40 seconds. The same applies to a
  timer longer than the watchdog can count (about 17 hours).
- Its restart is an ordinary system restart: the badge boots as after any
  restart and nothing stored is lost. The boot log records it as
  `Reset by the sleep backstop`.
- It is never armed in deep sleep, where the next wakeup may be hours away.

## Deep sleep

Deep sleep is a much deeper power-down. Waking from deep sleep restarts the
badge (it boots fresh).

- **Trigger:** on the lock screen, hold the <kbd>N</kbd> key for **5 seconds**.
- The badge shows a deep-sleep screen, turns the backlight off, waits about two
  seconds (so you can release the key), then powers down.
- **Wakeup:** deep sleep wakes on a key press, and at the time of the next
  [alarm](/guide/alarms/). Waking causes a reset (the badge boots up again
  rather than resuming); an alarm then rings once the badge has booted.

The deep-sleep gesture only works on the lock screen, and not while the
[key lock](/guide/lock-and-pin/#key-lock) is on.

## Ship mode

Ship mode is the deepest power-off: it disconnects the battery from the system
(the charger's BATFET opens), so the badge draws no battery current at all. It is
meant for shipping and long-term storage.

- **What happens:** the battery is electrically disconnected. With no USB
  attached the badge powers off completely; while USB is connected the badge
  keeps running from USB and the battery stays disconnected.
- **On-screen notice:** before the battery is disconnected the badge draws a
  notice on the e-paper (`Shipping mode - press PW ON 2s to re-enable`). Because
  e-paper is bistable the message stays on screen after the badge powers off.
- **Wake / exit:** connect USB, or press the power-on button, to bring the
  badge back. Keys do not wake it, so it cannot switch on by accident in a bag. Unlike deep sleep this is a full power-down, not a timed sleep.

There are three ways to enter ship mode:

| Way in | How |
|--------|-----|
| Flash button | Hold the **Flash button** (the same button used to enter flash mode) for **3 seconds** during normal operation. This is not the power-on button, which wakes the badge back up. |
| Expert menu | **Main menu → Settings → Expert → Shipping Mode**, then confirm the prompt. |
| Serial console | Send `SHIPMODE` after authenticating with `AUTH <pin>`. |

:::caution
Ship mode disconnects the battery. If no USB is attached the badge switches off
immediately, so only enter it when you are ready to put the badge away.
:::

## Battery and charging

The lock screen shows the current battery level and power status.

- **Battery level** is shown as a fill level from 0 to 100 %.
- The level is re-sampled at most **every 30 seconds**, so the reading stays
  steady rather than flickering with small voltage changes.
- If **no battery** is connected, the badge shows an empty battery outline with
  a diagonal strike-through.
- A **charging** indicator appears while the battery is charging.
- A **USB** indicator appears while USB is connected.

These indicators are refreshed each time the lock screen redraws.

### Charging

The battery charges with up to **1024 mA** (0.85 C for the 1200 mAh cell). How
much the badge draws from the USB port depends on what is attached:

| Source | Input current limit |
|--------|---------------------|
| Computer or other USB host that has enumerated the badge, also while the host suspends it | 500 mA (USB 2.0) |
| Charger or power bank (no enumeration within 10 seconds) | up to 1.5 A |

- The badge cannot read the USB-C CC lines and does not run the charger's
  USB source detection, because the charger shares D+/D- with the USB port of
  the ESP32-S3. A source counts as a charger once it has supplied power for 10
  seconds without a USB host enumerating the badge; the limit rises within the
  next 10 seconds after that. Until then the limit is 500 mA.
- A host enumeration lowers the limit to 500 mA at once. The limit stays there
  until USB power goes away, because the badge cannot tell a suspended host
  from an unplugged cable.
- A resistor on the board caps the input at about 1.6 A in any case. The
  charger lowers its input current by itself when the voltage of a weak source
  drops, so a charger rated below 1.5 A still works, only more slowly.
- Before deep sleep, including the shutdown after a system lockdown, the limit
  returns to 500 mA, and after a wake or reset the badge starts at 500 mA.
  While the badge is held in reset the charger keeps the limit it had.

### Temperature

The cell itself has no temperature sensor. The charger measures a thermistor on
the board next to the cell, so it follows the cell temperature only
indirectly.

- The charger suspends charging below about 2 °C and above about 45 °C, and
  starts a new charge only below about 40 °C.
- While USB power is present the badge reads the thermistor every 10 seconds.
  Outside 10 to 40 °C it halves the charge current to **512 mA**; back inside
  12 to 38 °C the full 1024 mA return. A failed reading counts as outside.

### Low battery

Without USB power the badge checks the battery voltage every 30 seconds while
it is awake and at every timer wakeup from light sleep. A level counts only
after three readings in a row below its threshold, so a short dip under load
does nothing, and it ends only once the voltage is 40 mV above the threshold.

| Level | Battery below | What happens |
|-------|---------------|--------------|
| Low | 3.55 V | `Battery low, connect USB` is shown. |
| Critical | 3.45 V | The badge locks, closes every plugin, shows `Battery critical - sleeping, connect USB` and enters [deep sleep](#deep-sleep). A key press or the next alarm wakes it. |
| Empty | 3.34 V | Like critical, but the badge then disconnects the battery as in [ship mode](#ship-mode), so the cell is not drained further. Connecting USB brings it back. |

- Nothing happens while USB power is present. After USB is removed the checks
  start again, and a low battery shows its notice again.
- A battery reading the charger cannot give counts as empty: the charger
  gives none below about 3.3 V.
- Critical and empty wait while an alarm rings.
- Settings and records are saved when they are changed, so locking first is
  enough; nothing is lost.
- Every start without USB power first reads the battery three times, before
  the display, the radios or the secure element are started. Critical goes
  straight back to deep sleep with key wakeup only, empty disconnects the
  battery. The screen keeps what it showed.
- A key press or an alarm that wakes the badge from the critical deep sleep
  therefore starts it only once the battery reads above critical again; it
  then goes back to deep sleep within about a minute if the battery drops to
  critical again.
- With the Sleep Interval set to **Never** the badge does not check the battery
  in light sleep.
- Plugins receive `EVENT_POWER_BATT_LOW` and `EVENT_POWER_BATT_CRIT`.

### Nearly empty battery

Without USB power the badge refuses some writes once the battery is below
**3.4 V** (about 20 % on the display). It takes a fresh battery reading before
each of them.

- PIN record: a PIN attempt is refused without being checked or counted, and
  the PIN entry shows `Battery too low, connect USB`. PIN changes and the duress
  PIN are refused the same way.
- Records in the secure element (passwords, 2FA accounts, PIV state, module
  and plugin data) are not saved; the action reports an error and the old
  record stays.
- Nothing is erased. Connect USB and repeat the action.

## Keeping the badge awake

Some activities hold the badge awake so it does not drop into light sleep. While
at least one such "keep awake" reason is active, a caffeinated (coffee-cup) icon
is shown on the lock screen and light sleep is suppressed. Up to eight such
reasons can be active at once.

## Power saving while awake

### Processor speed

On battery the processor slows down whenever it has nothing to do and speeds up
again as soon as work arrives.

- While it works (drawing a screen, running a plugin, checking the PIN) it runs
  at its full **160 MHz**, as without power saving.
- While it waits it runs at **40 MHz**. While a transfer to the display, the
  secure element, the charger or the keypad is under way, or the Bluetooth or
  Wi-Fi radio is active, it waits at **80 MHz**.
- While **USB is connected** (USB power present, or a computer has enumerated
  the badge) it stays at its full **160 MHz**, so FIDO2, smartcard, USB drive,
  keyboard and serial console behave exactly as without power saving.
- In light sleep the processor is switched off completely and its state is
  restored on wakeup; the wakeup sources and the sleep watchdog are the same.

### Bluetooth advertising

With Bluetooth on, the badge advertises itself so other badges, phones and
computers can find it. It advertises at one of two rates:

| Rate | Interval | When |
|------|----------|------|
| Slow | 300 to 360 ms | Every other time Bluetooth is on, for example with only the [beacon](/guide/bluetooth/#the-beacon-badge-to-badge-transfer) and no scan or transfer running |
| Fast | 30 to 60 ms | While the badge scans for Bluetooth devices or other badges, while a message transfer runs, while BLE serial is on, and while the BLE keyboard advertises. A scan of the [beacon search](/guide/bluetooth/#beacon-search) counts only while **Send beacon** is on |

- At the slow rate a badge or phone that scans continuously finds the badge
  within about one interval (at most about 0.4 seconds). The 6-second scan of
  the send picker sees it several times.
- Two badges that both scan, for example both in the beacon scan, advertise at
  the fast rate and see each other at once.
- Scanners that listen only part of the time, such as phones with the screen
  off, need longer at the slow rate. Turn on BLE serial, open **Make visible**
  or start the BLE keyboard's advertising first when a phone or computer should
  find the badge quickly.
- Between radio events the Bluetooth radio sleeps. Connections, pairing and
  transfers work as before.

## Auto-lock

Separately from sleep, the badge locks itself after a period of inactivity while
you are inside the menus:

- After **5 minutes** without a key press (short or long), the badge returns to
  the lock screen. The time counts from leaving the lock screen; host requests
  such as a FIDO2 prompt and the Bluetooth pairing screen do not extend it.
- When the time runs out while the badge executes a request from the computer
  (a smartcard command such as an on-card key generation, or a FIDO2 request),
  the badge locks right after that request ends. A request that starts later
  does not delay the lock.
- Auto-lock is held off while a plugin that requests to prevent sleep is in the
  foreground.

## At a glance

| Mode | Trigger | Wake |
|------|---------|------|
| Active | Normal use | - |
| Light sleep | Lock screen idle for 2 minutes | Any key, USB connect or an alarm (timer wakeups refresh the clock and return to sleep) |
| Deep sleep | Hold <kbd>N</kbd> for 5 seconds on the lock screen, or a critical battery | Any key or an alarm (badge resets) |
| Ship mode | Hold the Flash button 3 s, Expert menu or `SHIPMODE` | Connect USB or press the power-on button; keys do not wake it |
