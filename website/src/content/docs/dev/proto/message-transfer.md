---
title: cdc_msg message-transfer protocol
description: The generic MIME-typed badge-to-badge BLE transfer framework with its GATT profile, framing, ephemeral numeric-comparison pairing, chunking and handler registration.
sidebar:
  order: 12
---

`cdc_msg` (`components/cdc_msg/`) is the generic badge-to-badge transfer
framework. It sends a typed payload (a MIME type plus raw bytes) to a nearby
badge over a lightweight GATT profile, asks the receiving user for consent,
encrypts the link with an ephemeral pairing, and delivers the bytes to whatever
module or plugin registered a handler for that MIME type. The core
(`MessageTransfer`) is headless; the OS UI layer renders the prompts.

## Roles

- **Sender (central)** connects out to a peer, discovers the service, offers a
  typed payload, and after consent streams the bytes.
- **Receiver (peripheral)** advertises the service via the *beacon*, accepts an
  offer after user consent, and reassembles the payload.

Both roles run from one `MessageTransfer` singleton, driven by `tick()` on the
main task. NimBLE host-task callbacks take the state mutex and update the
session; no event is dropped. `tick()` advances both state machines under the
mutex and releases it for the slow work (BLE bring-up, the delivery handler),
so a callback only waits for one short state step. Once a session has
seen its link go down it never notifies or disconnects that handle again, so a
handle the controller reuses for a new peer is not touched.

## GATT profile

A 128-bit random base UUID is used, with the discriminator at byte index 12. The
layout mirrors the Nordic UART Service pattern.

| Role | UUID | Properties | Direction |
| --- | --- | --- | --- |
| Service | `CDC50001-B0A7-4E3D-9C82-5A6F1B3E9D2C` | - | advertised so scanners find a badge |
| Control | `CDC50002-...` | WRITE (plaintext) | sender -> receiver |
| Status | `CDC50003-...` | NOTIFY (plaintext) | receiver -> sender |
| Data | `CDC50004-...` | WRITE / WRITE_NO_RSP (**encrypted**) | sender -> receiver |

The Data characteristic permission is `WRITE_ENC`, so chunks can only be written
after the link is encrypted. Control and Status are plaintext: the offer and the
accept/decline/progress/error signalling happen before encryption.

The receiver advertises the service UUID plus its Complete Local Name; there is
no proprietary manufacturer data. Discovery filters scan results to advertisers
carrying the service UUID.

## Framing

All multi-byte fields are little-endian. Every field is bounds-checked against
fixed limits before use; wire data is never trusted. The wire protocol version
is `1`; a mismatch is rejected.

### Control (sender -> receiver), byte 0 = opcode

| Opcode | Value | Layout |
| --- | --- | --- |
| `Offer` | `0x01` | `[op][ver][u32 totalLen][mimeLen][nameLen][mime...][name...]` (8-byte fixed header) |
| `Abort` | `0x02` | `[op]` sender aborts the in-flight transfer |

The `nameLen` byte carries the name length in its low 5 bits (`0..31`); bit 7 is
set when the sender remembers the peer as a [session peer](#session-peers);
the receiver does not act on it. Bits 5 and 6 are reserved and must be zero.
The receiver validates the OFFER bounds-first: header length, version, a
non-zero `mimeLen <= 63`, clear reserved bits, that `8 + mimeLen + nameLen` fits
the frame, and that `0 < totalLen <= 4096`. A bad frame is declined with
`BadFrame`; an over-size payload with `TooLarge`.

### Data (sender -> receiver), byte 0 = opcode

| Opcode | Value | Layout |
| --- | --- | --- |
| `Chunk` | `0x10` | `[op][reserved][bytes...]` (2-byte header) |
| `Complete` | `0x11` | `[op][reserved][u32 crc32]` (6 bytes) |

The reserved byte is `0`; a frame with any other value fails the transfer with
`BadFrame`. Chunk bounds use a subtraction form that cannot wrap: a chunk is
rejected if it carries no byte or would push `received` past `totalLen`. `Complete` is rejected unless exactly
`totalLen` bytes were received; the CRC is verified in `tick()` before delivery.

### Status (receiver -> sender), byte 0 = opcode

| Opcode | Value | Meaning |
| --- | --- | --- |
| `Accept` | `0x01` | receiver accepted; sender may start encryption |
| `Decline` | `0x02` | `[op][Reason]` receiver declined |
| `Progress` | `0x03` | `[op][u32 received]` receive progress |
| `Done` | `0x04` | payload received and delivered |
| `Error` | `0x05` | `[op][Reason]` transfer aborted |
| `Busy` | `0x06` | receiver saturated; try again later |
| `Queued` | `0x07` | offer queued behind an active transfer |

Progress notifications are throttled to at most every 512 received bytes (and
always on the final byte).

### Reason codes

`None(0)`, `NoHandler(1)`, `UserDeclined(2)`, `TooLarge(3)`, `Busy(4)`,
`Timeout(5)`, `BadFrame(6)`, `CrcMismatch(7)`, `Disconnected(8)`,
`PairFailed(9)`, `Refused(10)`.

## Transfer sequence

1. **Connect & discover.** The sender connects to the peer and discovers the
   service, locating the Control, Status and Data value handles. (The Status
   CCCD is taken as `statusHandle + 1`.) The send uses only the central link it
   opened to the chosen address (`isCentralLinkTo()`); a peer that connects in,
   or another central link that comes up meanwhile, is ignored. Every write is
   sized to the MTU of that link.
2. **Subscribe & offer.** The sender enables Status notifications, then writes an
   OFFER carrying the MIME type, the sender's beacon name and `totalLen`. The
   OFFER is bounded to both the negotiated MTU and the frame buffer; if it does
   not fit, the sender name is truncated, and if even the MIME does not fit the
   send fails with `BadFrame`.
3. **Handler check & rate limit.** The receiver declines with `NoHandler` if no
   local module/plugin (live or deferred) handles the MIME type, with `Refused`
   if the handler's accept check turns the offer down, replies `Busy` on a
   per-connection rate-limit hit, otherwise enqueues the offer.
4. **Consent.** When the offer reaches the head of the queue, the sender's
   address is not in its quiet period and the prompt budget allows, the receiver moves to *AwaitingConsent* and publishes
   `BLE_CONSENT_REQUEST`; the UI renders the prompt. On accept the receiver
   notifies `Accept`; on decline it notifies `Decline(UserDeclined)` and starts
   or extends the quiet period of the sender's address. An offer from a
   [session peer](#session-peers) skips this
   step (and the prompt budget) on the unlocked badge: the receiver notifies
   `Accept` straight away. On the locked badge the prompt wakes the screen, and
   accepting asks for the badge PIN; the receiver notifies `Accept` only after
   the unlock. See [Pairing](#pairing).
5. **Encrypt (ephemeral pairing).** On `Accept` the sender calls
   `initiateSecurity()`, triggering numeric-comparison pairing that does not
   bond (see [Pairing](#pairing)). When the link is
   encrypted, the receiver allocates the reassembly buffer (PSRAM) and moves to
   *Receiving*; the sender moves to *Streaming*.
6. **Stream.** The sender writes `Chunk` frames sized to the negotiated MTU
   (clamped to the stack frame buffer), then a `Complete` frame with the CRC32.
   The receiver notifies `Progress` as bytes arrive.
7. **Deliver.** On `Complete`, `tick()` verifies the CRC and the exact length,
   moves to *Delivering* and runs the registered handler without the state
   mutex (or hands the payload to the deferred plugin resolver, see
   [Deferred (plugin) handlers](#deferred-plugin-handlers)). Once the handler
   accepted the payload the receiver notifies `Done` and publishes
   `BLE_EXCHANGE_COMPLETE`; a short grace period lets the `Done` notification
   flush before the link is dropped. A rejected payload ends with `Error`.

State machines:

- Sender: `Idle -> PickingPeer -> Connecting -> Discovering -> Offering ->
  AwaitingEncrypt -> Streaming -> Done | Failed`. When the user cancels the
  send or a sender time limit runs out after discovery, the sender writes
  `Abort` to the receiver's Control characteristic before it drops the link;
  the receiver ends the session with `Disconnected`.
- Receiver: `Idle -> AwaitingConsent -> AwaitingEncrypt -> Receiving ->
  Delivering -> Done | Failed`.

## Pairing

The link is encrypted with an LE Secure Connections **numeric-comparison**
pairing, the same mechanism host pairing uses, but the pairing is
**ephemeral**: it does not bond. The sender marks its link when it adopts it,
the receiver marks the link of a session when the offer is promoted
(`setEphemeralPairing()`), so both badges pair without the bonding flag. The
keys stay in RAM and end with the link; nothing reaches the bond store, also
not when the transfer aborts or the badge restarts mid-transfer, and a peer
that asks for a bond does not get one. The link is not a bonded link, so it
does not count for characteristics that need a bonded peer (for example the
BLE console). Every transfer pairs afresh with the numeric comparison.

The bonding flag is stack-wide: while a transfer link is connected, no pairing
on the badge bonds. A host that pairs in that time is not remembered and pairs
again later. A pairing a peer starts on the receiver before its offer is
promoted is an ordinary host pairing with its own prompt.

### Session peers

A send may opt in to remember the peer as a **session peer**
(`HOST_MSG_FLAG_PERSIST` for plugins). Once the link is encrypted, the sender
adds the peer's address to an in-RAM trusted set. While the badge is unlocked,
an offer from a session peer is auto-accepted without the consent prompt; the
numeric comparison still runs.

Only the badge's own sends add peers to its trusted set. The sender marks a
persistent send with bit 7 of the OFFER `nameLen` byte (`kOfferFlagPersist`),
but the receiver does not act on it: it does not trust the sender on that
request. The trust is runtime-only: it is never written to flash, ends at a
reboot and is dropped at clean service teardown. The trusted set is capped at
the controller's bond capacity.

## Limits

| Limit | Value |
| --- | --- |
| Max payload per transfer | 4096 bytes |
| MIME type length (excl. NUL) | 63 bytes |
| Peer name length (excl. NUL) | 31 bytes |
| Registered MIME handlers | 8 |
| Pending offer queue depth | 4 |

### Timeouts

| Phase | Timeout |
| --- | --- |
| Connect | 10 s |
| Discovery | 5 s |
| Consent | 30 s |
| Encryption (numeric comparison) | 30 s |
| Transfer idle | 8 s |
| Receive session, from promotion to the end of delivery | 120 s |

The receiving badge drops an unencrypted link after 40 s without ATT activity
(read, write, subscription, notification), unless the link carries an active
or queued offer or transfer, or a pairing on it waits for the user. A sender
that connects and does not write an offer within that time is disconnected.

## Abuse resistance

- **Global prompt budget** (address-independent, the authoritative control,
  because BLE addresses rotate): at most 5 consent prompts per 30 s window.
- **Locked badge**: no offer is auto-accepted, and accepting a prompt needs the
  badge PIN.
- **Quiet period per address** (8 entries; a full table replaces the entry whose
  quiet period ends first): after the
  user declines an offer or lets the prompt time out, offers from that address
  are answered `Busy` for 20 s. Each further decline doubles the period, up to
  640 s.
- **Per-connection rate table** (best-effort, 8 entries): at most 3 offers per
  10 s window per connection.
- A full offer queue replies `Busy` (graceful saturation) rather than dropping
  silently.

## Registering a handler (firmware)

A module registers a delivery handler for a MIME type:

```cpp
cdc::msg::MessageTransfer::instance().registerHandler(
    "text/vcard",            // MIME type, 1..63 bytes
    "mod_vcard.received",    // i18n key (or literal) shown in the consent prompt
    deliverVcard,            // DeliverFn callback
    acceptVcard);            // optional AcceptFn: bool(uint32_t totalLen)
```

The optional `AcceptFn` decides on an offer from its announced size before the
user is asked and before any byte is sent; `false` declines it with `Refused`.
It runs on the BLE host task under the transfer state mutex, so it must be quick
and must not call `MessageTransfer`.

The `DeliverFn` signature is:

```cpp
bool deliver(const uint8_t* data, uint32_t len,
             const char* mime, const char* peerName);
```

`data` is **untrusted, attacker-controlled and not NUL-terminated**; the handler
must validate it and copy into a bounded buffer before parsing. Return `true`
only if the payload was accepted/stored. The registry holds up to 8 handlers.
`unregisterHandler(mime)` removes one. See the
[vCard handler](/dev/proto/vcard/) for a concrete example.

### Sending

- `beginInteractiveSend(mime, data, len, persistent = false)` buffers the
  payload and requests the interactive peer picker (the UI confirms a target,
  then the framework connects).
- `sendTo(addr, addrType, mime, data, len, persistent = false)` sends directly
  to a known peer with no picker.

Both copy the payload into PSRAM and refuse if a send is already in progress or
arguments are invalid. `persistent = true` remembers the peer as a
[session peer](#session-peers).

## Deferred (plugin) handlers

Plugins may register handlers for MIME types even when the plugin is not loaded.
`setDeferredHandler(canHandle, deliver)` installs a resolver: when an OFFER
arrives for a MIME type no live handler covers, the framework asks `canHandle`
whether some installed plugin handles it (host-task safe), and on completion
hands the payload to `deferredDeliver`, which defers the actual plugin load and
dispatch to the plugin task. The plugin task reports the outcome with
`completeDeferredDelivery(delivered)`: the receiver notifies `Done` only after
the payload reached the plugin's handler action, and `Error` if the plugin
registered no handler or the report does not arrive within the transfer idle
timeout (8 s). This resolver is installed once by the plugin manager at init.

Plugins access the framework through the host API
(`host_msg_register_handler` / `host_msg_send_interactive` / `host_msg_send` /
`host_msg_consume`), with `HOST_MSG_PAYLOAD_MAX` (4096) and `HOST_MSG_MIME_MAX`
(64) matching the framework limits. A plugin registers and sends only the MIME
types its manifest lists in `message_types`. Registration is refused with
`HOST_ERR_BUSY` only when a live handler (another loaded plugin or a firmware
module) already serves the type; `hasLiveHandler()` answers that without the
deferred resolver. The firmware-owned types `text/vcard`,
`application/pgp-keys` and `application/pgp-signature` are reserved: a plugin
can neither register nor send them, and the deferred resolver never offers them
to a plugin.

## Events

The framework publishes two `EventBus` events the UI subscribes to:

- `BLE_CONSENT_REQUEST`: an inbound offer reached *AwaitingConsent*; show the
  prompt.
- `BLE_EXCHANGE_COMPLETE`: a transfer finished (success or failure); read the
  result via `consumeResult()` and show a toast.
