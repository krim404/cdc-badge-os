---
title: Wi-Fi & time
description: Connecting the badge to Wi-Fi and synchronising the clock over NTP.
sidebar:
  order: 5
---

The badge can join a Wi-Fi network and use it to set its clock automatically.
Both are handled from **Settings → WiFi**.

The Wi-Fi menu has four entries:

1. **Connect** / **Disconnect**. **Disconnect** appears whenever Wi-Fi is on,
   also while it is still connecting. **Connect** with no network saved runs
   **WiFi Setup** first.
2. **WiFi Setup**
3. **Details**
4. **Sync Time**

## Setting up a network

Choose **WiFi Setup** to run the setup flow:

1. The badge scans for nearby networks and lists them, strongest signal first.
   Each entry shows the network name, a signal-strength indicator, and a padlock
   for secured networks, or **WEP** for the obsolete WEP encryption, which does
   not protect the password. A name that access points broadcast with different
   security types appears once per type, so an open network cannot hide a
   secured one of the same name. The list holds the 128 strongest entries.
   Control characters in network names are not shown. The scan times out after about 10 seconds.
2. Pick a network from the list, or choose **+ Add Manual** to type a network
   name (SSID) by hand.
   - When adding manually, you also pick the encryption type: **WPA2**,
     **WPA/WPA2**, **WPA3**, **WPA**, **Open**, or **WEP**.
   - The encryption type of the network is the weakest security the badge
     accepts for this name: an access point with the same name and weaker
     security is ignored.
3. For a secured network, enter the password (up to 64 characters). Open
   networks and OWE (Enhanced Open) networks skip this step; an OWE network
   still encrypts the connection. The password shows as asterisks while you type,
   except for the character still cycling; a long press on <kbd>Y</kbd> shows
   or hides the whole password.
4. Choose the IP mode:
   - **DHCP (Auto)**: the network assigns an address automatically.
   - **Static IP**: you enter the IP address, gateway and netmask yourself
     (each must be a valid IPv4 address; the default netmask is
     `255.255.255.0`). The gateway also serves as the DNS server.
5. The badge returns to the screen the setup started from and starts
   connecting, as with **Connect** below. It saves the network once the
   connection works.

If the first connection fails, a network saved before stays as it was. With no
network saved yet, the new one is saved if it was only out of reach; after a
wrong password it is not saved, so run **WiFi Setup** again.

<kbd>N</kbd> on the network list leaves the setup without saving.

## When a feature needs Wi-Fi

Features that need the network for a moment (**Sync Time**, the firmware
update check, the [setup after the first PIN](/start/first-boot/#setup-after-the-first-pin))
connect on demand with the saved network and let Wi-Fi go off again when they
are done, unless Wi-Fi was switched on with **Connect**. With no network saved
they open **WiFi Setup** first and continue once the badge is connected; leaving
the setup cancels the feature. A plugin that asks for Wi-Fi while no network is
saved gets a failure at once, and the badge opens **WiFi Setup** (only while it
is unlocked); the plugin can ask again once a network is saved. If you leave
such a setup without saving, plugin requests do not open it again for five
minutes.

If Wi-Fi was off, it is on only for the scan and turns off again when the scan
list appears. An existing connection or access point stays up during the scan.

The saved network is remembered, so afterwards you can simply use **Connect**.
It is stored once, in the badge's own Wi-Fi settings; the Wi-Fi driver keeps no
copy of its own. The serial command `WIFI FORGET` turns Wi-Fi off and erases the
saved network, including any copy left in the storage of the Wi-Fi driver.

## Connecting and disconnecting

- **Connect** starts connecting with the saved configuration and shows the
  result as soon as it is known. The attempt times out after 15 seconds by
  default. The badge stays usable meanwhile. If the attempt fails, the message
  names the reason, **Wrong password** for a rejected password, and Wi-Fi
  turns off again.
- **Disconnect** turns Wi-Fi off.

When an established connection drops, the badge reconnects on its own. It waits
1 second before the first try and doubles the wait after each failed try, up to
5 minutes, until it is connected again or Wi-Fi is turned off.

Wi-Fi is off after every start. It connects when a feature or a plugin needs it
(time sync, firmware check, plugin download, a plugin's request) or when you
switch it on; a saved network is used without asking, without one the setup
flow opens. A Wi-Fi indicator appears on the lock screen while connected.

## Checking the connection

**Details** shows the current status:

- **When connected:** status, network name (SSID), MAC address, IP address and
  signal strength in dBm.
- **When not connected but configured:** the saved network name and whether it
  uses DHCP or a static IP.
- **When nothing is configured:** a "No WiFi configured" message.

## Setting the time over the network (NTP)

**Sync Time** sets the badge clock from an internet time server (NTP).

- This step **requires Wi-Fi.** If the badge is not connected, it connects
  first and turns Wi-Fi off again after the sync, unless Wi-Fi was switched on
  or is in use. With no network saved it opens **WiFi Setup** first.
- The badge queries `time.krim.dev` (a fully non-logging hardware NTP server),
  falling back to `pool.ntp.org` and then `time.google.com`, waiting up to about
  10 seconds. It accepts only an answer from the server it asked that echoes
  its request, and stops querying once the sync ends; there is no background
  re-sync.
- A received time before the build date of the firmware is refused. Once the clock
  is set, a time more than 24 hours away from it is refused too; correct a clock
  that is that far off with **Set Date** and **Set Time**.
- On success the badge confirms the time was synced and marks its clock as set;
  on failure (no answer in time, or a refused time) it reports that the sync
  failed.
- NTP is not authenticated. Someone on the same network who can answer in
  place of the time server can move a set clock by up to 24 hours per sync and
  set an unset one to any time after the firmware build date, which shifts TOTP
  codes. Sync on networks you trust.

:::tip
You can also set the clock by hand with **Settings → Set Date** and
**Settings → Set Time**. See [Settings](/guide/settings/).
:::

## Battery-backed clock (DS3231)

The badge clock stops on a power loss. A DS3231 real-time clock module with a
coin cell keeps the time across it. Connect it to the SAO port or the I2C
expansion bus (GPIO 47 SDA, GPIO 48 SCL): 3.3 V to VCC, GND, SDA and SCL. The
module `mod_rtc` (**Settings → Expert → Modules**, on by default) handles it;
while `mod_rtc` is off, the badge neither reads nor writes the module.

- At boot, when the badge clock is not set, the badge loads the time from the
  module once.
- While the badge is unlocked, it looks for the module at most once a minute.
  A toast reports when the module is found or disconnected; a module attached
  at boot shows no toast.
- Every time the clock is set (NTP sync, **Set Date**, **Set Time**, the
  `SET_TIME` and `SET_DATE` commands) the badge writes the time to the module.
  If the module was not attached then, the badge writes its time as soon as it
  finds the module. A module without a valid time gets the time of a set badge
  clock when it is found.
- At the first check after a start and then once a day, while unlocked, the
  badge sets its clock from the module, which corrects the drift of the badge
  clock. A difference of 5 seconds or more is corrected at the next check, within
  a minute. A difference of more than 15 minutes is not applied; use the menu
  described below for that.
- While the badge uses the module, plugins can read it but not write to it.
- While the module is attached, **Tools → RTC** shows whether it holds a valid
  time, its temperature, its deviation from the badge clock in seconds (positive
  when the module is ahead) and when one of the two clocks was last set from the
  other.

Key **3** in **Tools → RTC** opens a menu to sync by hand:

- **Take time from RTC** sets the badge clock from the module, however large the
  deviation is. A module time that is not valid, before the build date of the
  firmware or more than 50 years after it is refused.
- **Write time to RTC** sets the module from the badge clock, which must be set,
  and reads the time back.

A toast names the result, and the deviation is updated at once.

The module keeps UTC. A module set elsewhere to local time loads a wrong time
into an unset badge clock; set the clock to correct both. An NTP sync does so
only within its 24 hour limit.

## Why the clock matters

Time-based features depend on the badge having a correct clock. Keeping the time
accurate (by syncing over NTP or setting it manually) ensures these features
behave as expected.

HTTPS connections (firmware check, browser, plugin HTTP requests) check the
validity period of the server certificates as soon as the clock is set. An
expired or not yet valid certificate is then rejected. While the clock is unset
(after a cold start, before a sync or manual setting), only a certificate that
expired before the build date of the firmware is rejected for its date; every
other certificate check still applies. Setting only the time
on an unset clock puts the date at 2025-01-01, so set the date as well, or sync
over NTP, before using HTTPS.
