# Host unit tests (`test/host/`)

Unit tests that run on the host via the PlatformIO `native` environment, with **no firmware flash
and no hardware**. Each test compiles the real firmware source and checks a lasting contract
(parsers, encoders, framing, state machines, storage formats, security rules). Stand-ins for
headers that do not build on the host live in `fakes/shims/` when several tests share them, else in
the test's own folder, which is searched first; `fakes/` holds behaviour models shared by several
tests.

Run them with:

```bash
pio test -e native
```

Each test folder is named `test/host/<test_name>/` and is picked up only by `[env:native]`
(`test_filter = host/*`); the firmware env `cdc_badge_usb` ignores them (`test_ignore = host/*`).

Hardware/protocol behaviour that cannot run on the host (secure element, USB, BLE, e-paper) is
covered by the on-device tests of `tools/ondevice/` instead (see the testing page of the website).
