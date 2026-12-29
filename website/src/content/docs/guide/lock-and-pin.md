---
title: Lock screen & PIN
description: Locking and unlocking the badge, changing the PIN, lockout behaviour, automatic locking and keeping the USB applets unlocked.
---

The badge protects access with a numeric **PIN**. While locked it shows the
lock screen; unlocking requires the correct PIN. This page covers locking and
unlocking, changing the PIN, the lockout and auto-lock behaviour, and the mode
that keeps the USB applets unlocked while you work on a computer.

## Locking and unlocking

**Unlock:** from the lock screen, press and release any key (except
<kbd>3</kbd>, which opens the lock-screen menu) to open PIN entry, type your PIN with
<kbd>0</kbd> to <kbd>9</kbd>, and press <kbd>Y</kbd>. A correct PIN opens the
[unlocked screen](#the-unlocked-screen), which shows the time left until the
automatic lock, the status icons and a row of tiles; <kbd>Y</kbd> there opens
the main menu. There is no default PIN: on a badge without a PIN the unlock request
opens the first-PIN wizard instead (see
[First boot](/start/first-boot/#setting-the-first-pin)).

No Bluetooth pairing, transfer or WebAuthn prompt appears over an open PIN
entry: such a request is rejected, so the <kbd>Y</kbd> that ends your PIN can
never confirm it. The PIN entry itself ignores keys that were pressed before
it opened.

**Lock:** press <kbd>N</kbd> repeatedly to back out of the menus to the
unlocked screen, then <kbd>N</kbd> once more (or hold it) to return to the lock
screen. Every return to the lock screen locks the badge. The badge also locks
itself automatically (see
[Automatic locking](#automatic-locking)).

### Key lock

The key lock keeps the lock screen from reacting to keys pressed by accident,
for example in a bag. It works on the lock screen only.

- **Turn on:** press <kbd>1</kbd> and <kbd>9</kbd> together on the lock screen.
- **Turn off:** release them, then hold <kbd>1</kbd> and <kbd>9</kbd> together,
  without another key, for 2 seconds.

While it is on, a small padlock shows among the status icons and the footer
reads `Keys locked: hold 1+9 for 2 s to unlock`. No other key does anything on
the lock screen: neither the PIN entry nor the lock-screen menu opens, holding
<kbd>N</kbd> does not enter deep sleep, <kbd>N</kbd>+<kbd>Y</kbd> does nothing,
and the keys of a connected keyboard are dropped. In light sleep a key press
does not wake the badge fully either (see
[Waking from light sleep](/guide/power-sleep/#waking-from-light-sleep)).

A ringing alarm and every prompt or message over the lock screen take their
keys as usual. The key lock is not a second PIN: turning it off leads to the
normal lock screen, which still asks for the PIN. A restart turns it off.

### Padlock animation

Unlocking and locking show a short padlock animation of 7 frames, one
every 200 ms, 1.4 seconds in all:

- **Unlock:** the unlocked screen opens with a closed padlock at the top
  left, the shackle lifts until its short end stands clear of the body.
- **Lock:** the lock screen first shows the open padlock at the same place,
  the shackle lowers and closes, then the lock screen with
  your name and info lines (or your
  [picture](#lock-screen-picture)) appears. This plays for every lock: <kbd>N</kbd>
  or holding <kbd>N</kbd> on the unlocked screen, the automatic lock and the
  N+Y rescue chord.

#### What the padlock tells

The body of the padlock tells which kind of firmware runs:

| Padlock | Firmware |
| --- | --- |
| Plain keyhole | Release build, the normal case. |
| Keyhole in the shape of a **D** | Debug build with the agent debug interface. Do not use it for real keys. |
| Shield instead of a square body | Secure boot and flash encryption are active on the chip (see [Production hardening](/dev/production-hardening/)). |

The badge draws the padlock itself, so it is a hint and no proof: a manipulated
firmware can show any of them. With your own lock frames (`lock_1.png` and so
on) the animation shows those, and the padlock stands on the unlocked screen
once it has ended.

#### Timing and keys

The animation never delays anything:

- The badge is locked before the first lock frame is drawn. Keys, USB
  services and shell sessions follow the lock at once, as without the
  animation.
- During the unlock animation <kbd>Y</kbd> opens the main menu at once and
  <kbd>N</kbd> (or holding it) locks at once, without finishing the
  animation. Any other key shows the open padlock right away.
- During the lock animation any key shows the lock screen right away and
  then does what it does on the lock screen (open the PIN entry, or the
  lock-screen menu with <kbd>3</kbd>).
- A message of the [feedback on the badge](#feedback-on-the-badge) waits
  until the animation has ended. Keys pressed meanwhile act as described
  above.

Only the padlock changes from frame to frame, so the frames use the quick
partial refresh. The animation keeps its 1.4 seconds: where one refresh
takes longer than 200 ms, the badge leaves out the frames that are already
late, and the open or closed padlock still appears on time. The animation is
skipped when a message or prompt already covers the screen, when the badge
goes to sleep, and while the display does not respond.

## The unlocked screen

The unlocked screen sits between the lock screen and the main menu. From top
to bottom it shows:

- **Status bar**: clock, date and battery as on the lock screen. The status
  icons for USB, Bluetooth, the beacon, WiFi and the battery always show here
  and can be selected; an icon whose function is off is struck through. While
  the [background search](/guide/bluetooth/#beacon-search) runs, the beacon
  icon carries the number of badges found. The lock screen shows Bluetooth and
  WiFi the same way, struck through while off (WiFi counts as on while it is
  connected); USB and the beacon show there only while they are on.
- **Padlock and auto-lock line**: a small open padlock at the top left,
  **UNLOCKED**, and below it the time left until the
  [automatic lock](#automatic-locking) in whole minutes rounded up:
  `Locks in 4 min`, and `Locks in < 1 min` in the last minute. While a plugin
  keeps the badge awake it reads `Auto-lock off`. While
  [Keep USB unlocked](#keep-usb-unlocked) is active, the same line adds
  `USB applets unlocked`: the countdown still applies to the badge, and after
  the automatic lock the USB applets keep answering as unlocked.
- **Main Menu** button, right of the padlock line.
- **Tile row**: the **Light** tile (a sun and `On` or `Off`, the frontlight),
  the **Alarm** tile (the time of the next alarm, `--:--` when no alarm is on)
  and four [favorite](#favorites) slots.
- **Footer bar** (inverted): on the left the focused item and its state, for
  example `Bluetooth: on`, `Battery: 80%` or `Next alarm: 07:30`; on the right
  the keys, for example `[Y]Open [N]Lock`.

| Key | Action |
| --- | --- |
| <kbd>4</kbd> / <kbd>6</kbd> | Move the focus left or right within the row; it stops at the ends |
| <kbd>2</kbd> / <kbd>8</kbd> | Move the focus one row up or down: status bar, Main Menu button, tile row. The status bar and the tile row keep their own focus |
| <kbd>3</kbd> | On a favorite, filled or empty: open **Settings → Favorites** at that slot, to change, move or remove it |
| <kbd>Y</kbd> | Open what the focus is on. On the Main Menu button: the main menu. On a status icon, the Light tile or the Alarm tile: its [context menu](#context-menus). On a favorite: run it. On an empty or `?` favorite: open **Settings → Favorites** at that slot |
| <kbd>N</kbd> | Lock the badge |
| Hold <kbd>N</kbd> | Close an open context menu, else lock the badge |

After every unlock the focus is on the Main Menu button, so <kbd>Y</kbd> opens the
main menu. Leaving the main menu with <kbd>N</kbd> returns to the unlocked screen, not to
the lock screen.

### Context menus

<kbd>Y</kbd> on a status icon, the Light tile or the Alarm tile opens a small
menu box over the screen. <kbd>2</kbd>/<kbd>8</kbd> select an entry, holding
<kbd>2</kbd>/<kbd>8</kbd> jumps to the first or last one, <kbd>Y</kbd> runs it
and closes the menu, <kbd>N</kbd> or holding <kbd>N</kbd> closes the menu. The menu closes by itself after 60
seconds without a key. A switch acts at once, like the same entry in the
settings menus, and its entry shows the current state.

| Item | Entries |
| --- | --- |
| USB | **USB Services**; **Keep USB unlocked: on** / **off** (see [Keep USB unlocked](#keep-usb-unlocked)) |
| Bluetooth | **Bluetooth: on** / **off**, **Make visible**, **Connect device**, **Connected devices**, **Paired devices** (see [Bluetooth](/guide/bluetooth/) and [Client devices](/guide/bluetooth/#client-devices-connect-device)) |
| Beacon | **Send beacon: on** / **off**, **Background search: on** / **off**, **Beacon scan**, **Known badges** (see [the beacon](/guide/bluetooth/#the-beacon-badge-to-badge-transfer)) |
| WiFi | **WiFi: on** / **off** (connects with the saved network, or disconnects), **Choose network** and **Status**, the **WiFi Setup** and **Details** of the WiFi menu (see [Wi-Fi & time](/guide/wifi-time/)) |
| Battery | **Battery details**: level, voltage, charge state and whether USB is connected |
| Light | **Light: on** / **off**, **Brightness** |
| Alarm | **Alarms**, the [alarm list](/guide/alarms/) |

### Favorites

The four slots on the right of the tile row hold shortcuts to menu entries and
plugins. A favorite shows its icon and its name, shortened to fit the tile;
<kbd>Y</kbd> runs it exactly as its menu entry does (a plugin starts as from
the plugin list). A plugin favorite shows the plugin's
[count bubble](/power/plugins/manage/#count-bubble) over its top right corner.

An empty slot shows a dotted frame with a `+`. A favorite whose action is gone,
such as an uninstalled plugin or a module that does not run, shows `?` and
keeps its slot; it works again once the action is back. On both, the footer
reads `[Y]Edit` and <kbd>Y</kbd> opens the favorites editor at that slot.

To change, move or remove a favorite, focus it and press <kbd>3</kbd>; the
footer reads `[Y]Open [3]Edit`. The
[favorites editor](/guide/settings/#favorites) opens at that slot, where
<kbd>Y</kbd> opens the menu with **Assign**, **Change icon**, **Move left** /
**Move right** and **Remove**. The same editor is under **Settings →
Favorites**.

## Lock screen picture

A picture can replace your name and the two info lines on the lock screen.
There is no menu for it: copy the file to the root of the badge's
[USB drive](/power/storage-tools/#usb-mass-storage-mod_msc) (the vFAT volume,
`/vfat` on the badge) and eject the drive.

| File | Effect |
| --- | --- |
| `lock.png` | Shown in place of the name and info lines. |
| `lock_1.png` to `lock_4.png` | Your own lock and unlock animation instead of the padlock. Number the frames from 1 without gaps; one to four frames. |

Every file must have exactly this format, nothing else is accepted:

- PNG, grayscale (colour type 0), 1 bit per pixel (black and white only);
- exactly **280 x 84** pixels;
- not interlaced, no transparency;
- at most **8192 bytes**.

Convert any picture with [ImageMagick](https://imagemagick.org) 7:

```sh
magick in.png -background white -flatten -alpha off -resize 280x84 \
  -gravity center -extent 280x84 -colorspace Gray -threshold 50% \
  -strip -define png:color-type=0 -define png:bit-depth=1 lock.png
```

Add `-trim +repage` after `-alpha off` to drop empty margins around a logo
first. Raise the threshold (for example `-threshold 80%`) to keep light
colours black. For frames, convert each one the same way into `lock_1.png`,
`lock_2.png` and so on.

How the badge uses the files:

- **Frames win.** When all frames are valid, the lock animation plays them
  from the first to the second-to-last, and the lock screen then shows the
  last frame in place of your name. The unlock animation plays them from the
  last to the first, then the unlocked screen appears. `lock.png` is ignored
  while frames are present. One frame alone means no animation, only the
  picture.
- **`lock.png`** is shown when there are no frames. The padlock animation
  plays as usual and the picture appears with the lock screen after it.
- **A refused file** turns every picture off. The lock screen shows the
  reason in place of your name, for example `lock.png wrong: size 100x40,
  need 280x84`, `lock.png wrong: not 1-bit grayscale`, `lock.png wrong: too
  large`, `lock.png wrong: has transparency`, `lock.png wrong: not a PNG` or
  `lock_2.png wrong: corrupt`. The padlock animation plays again.
- Frames keep the keys of the padlock animation described above. A new frame
  is due every 800 ms, about one refresh of the display; a frame that is
  late is left out so the animation keeps its total time, and the last
  frame always shows.

The badge reads the files when the lock screen is drawn after a change on
the drive (a computer wrote to it, or a file was written on the badge). It
keeps the decoded picture in memory, so the clock updates read nothing.
Delete the files to get your name back.

## Changing the PIN

Open **Settings → Change PIN**. This runs a three-step wizard:

1. **Current PIN**: enter your existing PIN. It is verified before you can
   continue. The screen also shows the number of remaining retries.
2. **New PIN**: enter the new PIN.
3. **Confirm PIN**: re-enter the new PIN. It must match step 2.

In the wizard:

- <kbd>0</kbd> to <kbd>9</kbd> add a digit, <kbd>Y</kbd> confirms the step.
- <kbd>N</kbd> deletes the last digit. On an empty first step it cancels the
  whole wizard; on a later step with no digits entered it goes back one step.
- If the confirmation does not match, the wizard returns to the New PIN step.
- Once the new PIN is stored, the wizard closes at once and the toast
  **PIN changed** confirms it.

## PIN length

The badge PIN must be between **4 and 8 digits** long. <kbd>Y</kbd> will not
accept a PIN shorter than the minimum, and entry stops at the maximum length.

## Wrong PIN and lockout

The badge allows **3 attempts**. Each wrong PIN clears the entry and decrements
the remaining retries (shown on screen). When the retries reach zero the badge
enters a lockout: the badge PIN is refused and the screen shows a countdown
(digits can still be entered, only a [duress PIN](/security/duress/) has an
effect). The
first lockout lasts **60 seconds**; every further lockout without a correct PIN
in between doubles the wait (2 min, 4 min, 8 min, ... up to about 17 hours).
After the lockout expires the retry counter is restored and you can try again.
A correct PIN resets the schedule back to 60 seconds.

A computer or phone that sends the badge PIN (serial console `AUTH`, PIV without
an [own PIN](/dev/proto/piv/#own-pin-and-puk), the browser's FIDO2 PIN) has its own 3 attempts and cannot use up the keypad
attempts. When those remote attempts are used up, the badge refuses every PIN
from a computer until you enter the PIN correctly on the keypad, for example by
unlocking the badge. See
[Keypad and remote attempts](/security/pin-lockout/#keypad-and-remote-attempts).

:::note
Every attempt is stored before the badge checks it, together with the number of
consecutive lockouts, so a power-cycle does not give back an attempt. The time
already waited is not stored: a power-cycle during a lockout restarts it with
its full duration, so it never shortens the wait. The wait is
capped, so wrong PINs can never permanently brick the badge PIN.
:::

<kbd>N</kbd> closes the PIN entry during the lockout.

## PIN refused on a nearly empty battery

Every attempt is stored before the PIN is checked. Without USB power and below
3.4 V battery voltage the badge does not write its PIN record, so it refuses
the attempt without checking or counting it and shows
`Battery too low, connect USB`. Connect USB and enter the PIN again. See
[Power, battery & sleep](/guide/power-sleep/#nearly-empty-battery).

## PINs blocked by the storage

The PIN entry also refuses every PIN when the badge cannot read its PIN data.
It then shows the reason instead of the retries:

- **Secure element error**: the secure element does not answer or its device
  secret cannot be read. Restart the badge; the next PIN request tries the
  chip again. The badge offers no reset in this state.
- **PIN data lost**: the stored PIN record is missing or unreadable. No PIN can
  be checked any more, and only a factory reset makes the badge usable again.
  The footer reads `[Y] Factory reset [N] Back`. <kbd>Y</kbd> asks
  **Erases all keys and data. Back up the flash over USB first (see docs).
  Reset now?**; a second
  <kbd>Y</kbd> runs the same full wipe as a
  [duress PIN](/security/duress/) and restarts the badge, which then asks for a
  new first PIN. <kbd>N</kbd> leaves everything as it is.

:::caution
The factory reset erases every key, credential and setting on the badge. Back
up the flash over USB before the second <kbd>Y</kbd>, so a repair can still
recover the data: put the badge into ROM download mode (hold **FLASH**, tap
**RESET**, release **FLASH**) and run

```text
esptool --chip esp32s3 read-flash 0x0 0x1000000 badge-flash-backup.bin
```

Keep the file. Then reset the badge and run the factory reset. Details, and the
NVS-only backup, are in
[Repairing an unreadable NVS by hand](/security/caveats/#repairing-an-unreadable-nvs-by-hand).
The badge never starts the reset by itself, and no computer can start it: it
runs only after both keypad confirmations.
:::

## Automatic locking

After **5 minutes** without a key press (short or long), the badge
automatically returns to the lock screen, requiring the PIN again on the next
use. Open questions, menus and notices close with it, so nothing opened while
unlocked can be confirmed on the locked badge. Requests from a computer, such as a FIDO2 prompt, do not count as
activity. A request the badge is executing when the time runs out (a
smartcard command such as an on-card key generation, or a FIDO2 request with
its prompt) is finished first, and the badge locks right after it ends; a
request that starts later does not delay the lock. (A foreground
plugin that requests to keep the badge awake suppresses this auto-lock while it
is active.) The unlocked screen shows the time left in whole minutes, from the
same timer.

For the instant rescue lock, see the anti-block chord under
[Keypad & input methods](/start/keypad-navigation/#anti-block-instant-lock):
holding <kbd>N</kbd> and <kbd>Y</kbd> together forces the badge straight back to
a clean locked state.

## Smartcard, FIDO2 and challenge-response while locked

A USB service that has its own PIN or credential works while the badge is
locked, like a YubiKey: the badge lock does not gate it, its own PIN does.
Its PIN checks, retry counters and lockout work exactly as on an unlocked
badge. A public factory PIN or key is no credential: the locked badge refuses
it until you change it.

| Service | While the badge is locked |
| --- | --- |
| OpenPGP (`gpg`, `ssh`) | Works. VERIFY of PW1 and PW3 is checked and counted; signing, decryption, authentication and admin commands work after a successful VERIFY. The factory PINs `123456` and `12345678` are refused. Touch prompts of the user interaction flag appear on the lock screen. |
| PIV (`ykman --reader "CDC BadgeV1" piv`, `yubico-piv-tool`) | Works. PIN VERIFY and management key authentication are checked as usual; the operations they authorize work. Refused: the factory management key, the factory PIN and PUK of an own PIV PIN, keys with PIN policy and touch policy "never" (slot 9E by default), RESET, moving and deleting keys, SET PIN RETRIES and ATTEST. Touch prompts appear on the lock screen. |
| FIDO2 / WebAuthn | Works. Every registration and sign-in still needs the key press on the badge's presence prompt, which appears on the lock screen. A silent query for passkeys of a site finds none unless it names the credential or carries a verified PIN. A PIN the browser asks for (user verification) works as the standard requires. |
| OATH (`ykman --reader "CDC BadgeV1" oath`) with an access key (password) | Works after VALIDATE with the password; 5 wrong passwords block VALIDATE until the badge is unlocked or restarted. The questions before an account is deleted, replaced or renamed appear on the lock screen. RESET is refused. |
| `ykman config` (applications, lock code, reset) | `ykman info` works. Every change is refused, also while Keep USB unlocked is active. |
| OATH without an access key | Only SELECT, LIST (account names) and SEND REMAINING; everything else is refused. |
| Yubico OTP slots (`ykman --reader "CDC BadgeV1" otp`) | Only `otp info` and the serial number; everything else is refused. |
| YubiHSM Auth (`ykman --reader "CDC BadgeV1" hsmauth`) | Works with the password of the credential and an own management password; touch prompts appear on the lock screen. The factory management password and RESET are refused. |
| SCP keys (`ykman --reader "CDC BadgeV1" sd`) | `sd info` and channels with the stored keys work. Every change and the reset are refused, also while Keep USB unlocked is active. |
| OTP challenge-response (USB), Bluetooth challenge-response | Refused. |

A refused request is answered with `6985` (conditions of use not satisfied)
and the badge shows **Locked, request refused**. GnuPG's `scdaemon`, `ykman`
and `yubico-piv-tool` report `6985` as an error and do not ask for the PIN
again.

The first smartcard command after the badge locks resets the card: a PIN the
host verified before the lock is no longer valid, and the host verifies it
again (`gpg-agent` does that with its cached PIN, see
[USB services on a locked badge](/security/caveats/#usb-services-on-a-locked-badge)). The FIDO2 PIN token of the
browser ends with the lock in the same way.

The serial `CHALRESP` command needs `AUTH` and is not affected.

While [Keep USB unlocked](#keep-usb-unlocked) is active, the services without
a credential of their own (OATH without an access key, the
Yubico OTP slots, USB OTP challenge-response) answer as on an unlocked badge, and the smartcard keeps a
PIN the host verified across the automatic lock.

## Feedback on the badge

Every critical operation shows a short message on the badge, whatever started
it: a computer over USB, the serial console over USB or Bluetooth, a plugin,
or the menus. The message names the service and the result, for example
**GPG: signed**, **PIV: wrong PIN, 2 left**, **FIDO2 github.com:
authenticated** or **OATH: locked, request refused**. It never shows a PIN,
a key or a code.

Critical are:

- use of a private key or secret: signing, decryption, authentication, an
  OATH or HMAC code for a computer, a FIDO2 registration or sign-in;
- creating, importing and deleting keys and stored secrets (OpenPGP and PIV
  keys, FIDO2 credentials, OATH accounts, passwords, plugin keys);
- PIN, password and access key checks that fail, and every change of them;
- security policy changes: FIDO2 always UV and minimum PIN length, the
  OpenPGP touch policy (UIF) and the PIV touch policy, and changes of the user
  name stored with a FIDO2 credential;
- resets (applet resets, FIDO2 reset, factory reset);
- backup export and import, anything received from another badge: the message
  names the type on a line of its own, for example **Transfer:**,
  **Contact (vCard)**, **received**, or the
  plugin a message was for, for example **Messenger: received**;
- requests the badge lock refuses;
- shell `AUTH` (accepted or refused), and a computer that sets up a USB data
  connection with the badge.

A successful PIN check and security settings (USB services, modules, Keep USB
unlocked) are shown as information. Pure reads (public data, account lists,
retry counters) show nothing.

How the messages appear:

- One operation shows one message: `gpg` sends a PIN check and a signature,
  the badge shows **GPG: signed**. FIDO2 and OATH show nothing for an
  accepted PIN or access key, only for the operation. A successful PIN check appears on its own only when no operation
  of the same service follows within two seconds. A wrong PIN followed by a
  signature shows both.
- OATH codes for a computer show **OATH: code sent** once per connection: for
  the first code after the computer set up the badge over USB, and again after
  five minutes without a code. An authenticator app that fetches codes every
  30 seconds therefore shows one message, not one every 30 seconds. A code
  the badge refuses and a wrong access key are always shown.
- Messages never replace or shorten each other. Each stays for its full time
  (about 2.5 seconds after the display shows it), then the next follows. The
  warning that a new OpenPGP or PIV key is stored in software on the ESP32 stays
  5 seconds; it takes the place of the import or creation message.
  Critical messages come before information; if many critical operations
  wait, one message counts them and names the services.
- Neither a key press nor the serial console nor a plugin closes a message
  early. A key pressed while a message waits for display or is on screen is
  discarded and never reaches the screen below, except holding <kbd>N</kbd>,
  which still goes back. A message that arrives while a prompt is open, or
  while a frame animation plays (the [padlock animation](#padlock-animation)
  or a plugin animation), appears after it; the prompt or the animated screen
  keeps its keys. A notice that waits for <kbd>Y</kbd> or
  <kbd>N</kbd> holds no message back: the message shows on top of it.
- A message that could not be shown before a restart, a crash or a factory
  reset appears after the next start, marked **Before restart:**.
- While a computer has the badge set up as a USB device, the status bar shows
  two arrows next to the USB symbol. While a computer writes to the USB drive,
  **USB drive: host writing** stays on screen until the writes pause for
  three seconds and returns after a lock once the badge is unlocked while the
  writes go on; <kbd>Y</kbd> or <kbd>N</kbd> hides it until the next transfer.

## Keep USB unlocked

When you work with the badge on a computer, you can keep the applets the
computer uses over USB unlocked, so you do not have to enter the PIN after every
automatic lock.

**Start:** the PIN entry offers the mode only while a computer has set up the
badge over USB; a USB power supply or charger does not count. The footer then
reads `[Y] OK [hold Y] Keep USB unlocked`. Type your PIN and hold <kbd>Y</kbd>
(about a second): the badge unlocks as usual and confirms the mode with
**USB: changed**. A short <kbd>Y</kbd> unlocks without the mode. While
the offer is shown, every key of the PIN entry takes effect when you release
it. On the unlocked badge, **Keep USB unlocked** in the USB
[context menu](#context-menus) of the unlocked screen switches the mode on and
off. It too needs a computer that has set up the badge over USB; without one
it shows **No USB host**.

**While the mode is active** the badge itself locks as usual: the auto-lock
returns it to the lock screen and switches the backlight off. Over USB the
badge keeps answering as unlocked:

- OATH without an access key accepts every command.
- The Yubico OTP slots and the USB OTP challenge-response answer.
- A PIN the computer verified on the smartcard stays valid across the
  automatic lock.

OpenPGP, PIV, FIDO2 and OATH with an access key work on a locked badge
anyway (see [above](#smartcard-fido2-and-challenge-response-while-locked));
the mode matters only for the services without a credential of their own.

The mode does not cover the rest of the badge: Bluetooth challenge-response,
the USB drive (no medium while locked) and the serial console (every lock ends
the session, send `AUTH` again) follow the lock as before. While the mode is
active, the lock screen shows an open padlock next to the USB icon.

**End:** the mode ends when

- the USB cable is pulled or the computer suspends the USB bus (for example
  when it goes to sleep, or when it suspends idle USB devices);
- you lock the badge yourself: <kbd>N</kbd> on the unlocked screen, or the N+Y
  rescue chord;
- you switch it off in the USB context menu of the unlocked screen;
- the badge restarts (the mode is never stored);
- its time limit has passed. Set the limit in
  **Settings → USB → USB Unlock Limit** (see [Settings](/guide/settings/#usb-unlock-limit)).

The automatic lock after inactivity does not end it. When the mode ends while
the badge is locked, the next smartcard command resets the card as described
above, and the computer has to verify the PIN again after you unlock.

## Duress PIN

In addition to the normal PIN, the badge supports an optional **duress PIN**
that wipes the device when entered on the keypad or sent as `AUTH` on the serial
console. It is set up separately and is disabled by
default. See [Duress PIN](/security/duress/) for details.
