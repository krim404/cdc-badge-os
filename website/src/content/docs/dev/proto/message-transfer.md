---
title: cdc_msg message-transfer protocol
description: The generic MIME-typed badge-to-badge BLE transfer framework with its GATT profile, framing, badge pairing and known badges, chunking and handler registration.
sidebar:
  order: 12
---

`cdc_msg` (`components/cdc_msg/`) is the generic badge-to-badge transfer
framework. It sends a typed payload (a MIME type plus raw bytes) to a nearby
badge over a lightweight GATT profile, asks the receiving user for consent,
encrypts the link with the stored key of a known badge or a badge pairing, and
delivers the bytes to whatever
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
no proprietary manufacturer data. The service UUID is the badge service of the
controller (`setBadgeService()`): it always sits in the advertising PDU, ahead
of other 128-bit UUIDs such as BLE serial (`planAdvPayload()`). The name follows
it there if it fits (8 bytes without other UUIDs), else it is in the scan
response, shortened to 29 bytes. Discovery filters scan results to badges
(`BleScanResult::badge`): devices whose latest advertising PDU or latest scan
response carries the service UUID. A badge that switches its beacon on or off
under the same address is therefore filtered by its current advertising. The
scan table (`BleScanTable`) holds 64 devices. When more are in range, a badge
replaces the weakest other device whatever its signal, so a crowd of foreign
devices never hides a badge; only a stronger badge replaces a badge.

An open peer list (beacon scan, send picker) clears its list on opening
(`resetPeerList()`) and reads `getNearbyPeers()`: every peer `getPeers()`
reported since, held until `kPeerHoldMs` (12 s) after its latest packet
(`PeerHoldTable`). A peer therefore stays listed between the bursts of the
send picker and leaves the continuous beacon scan 12 s after its last packet.
The list holds 12 peers (`kPeerHoldCapacity`); when it is full, a peer at least
6 dB stronger than the weakest one replaces it. The badge keeps advertising
during every one of these scans, so two badges that both pick a target find
each other.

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
`PairFailed(9)`, `Refused(10)`, `Unconfirmed(11)`. `Cancelled(12)` is the
sender's own result of a send its user cancelled and `PeerSending(13)` of a
send that yields to its peer's offer (see below); neither goes on the wire.

The first failure names the result of a send: a `Decline` or `Error` the
receiver notifies just before it drops the link keeps its reason, the drop does
not turn it into `Disconnected`. The sender shows **Declined** for
`UserDeclined`, **Cancelled** for `Cancelled`, **The other sends first** for
`PeerSending`, and for `Unconfirmed` that the plugin must be opened once on the
other badge.
Any other failure names its cause by reason and by the state the send ended in
(`TransferResult::stage`): a `Timeout` while connecting is **Badge not
reachable**, one while offering **No answer**. An interactive send while
Bluetooth is off ends with the stage `Idle` and shows **Bluetooth: off**.
`BEACON STATUS` prints reason and state of the last send.

The beacon starts advertising again when it has been off for a second without
a scan, a connect or full connection slots pausing it
(`BeaconManager::reconcile()`).

## Transfer sequence

1. **Connect & discover.** The sender connects to the peer and discovers the
   service, locating the Control, Status and Data value handles. (The Status
   CCCD is taken as `statusHandle + 1`.) The send uses only the central link it
   opened to the chosen address (`isCentralLinkTo()`); a peer that connects in,
   or another central link that comes up meanwhile, is ignored. Every write is
   sized to the MTU of that link. The sender marks the link for a badge pairing
   (`setBadgePairing()`). To a known badge the connect waits
   `kKnownConnectTimeoutMs` (35 s) instead of `kConnectTimeoutMs` (10 s),
   which covers one 30 s period of the background search of a sleeping
   badge; see [Sleeping known badges](#sleeping-known-badges).
   Advertising pauses while the connect is initiated, except on the badge
   whose address is the lower of the two (`connect(..., keepAdvertising)`).
   When two badges send to each other at once, the higher one therefore
   connects to the lower one; an `OFFER` that arrives from the peer a send is
   still connecting to ends that send with `PeerSending` before the offer is
   prompted, so one transfer runs and the other badge sends again after it.
2. **Secure a known badge.** If the peer is a [known badge](#known-badges), the
   sender calls `initiateSecurity()` before the offer: the link is encrypted
   with the stored key, without a code (*Securing*, 5 s). If that fails, the
   send fails with `PairFailed`, the stored key stays and the next send pairs
   anew. A receiver that reports a missing key is paired within the same send
   when the user confirms the code in time.
3. **Subscribe & offer.** The sender enables Status notifications, then writes an
   OFFER carrying the MIME type, the sender's beacon name and `totalLen`. The
   OFFER is bounded to both the negotiated MTU and the frame buffer; if it does
   not fit, the sender name is truncated, and if even the MIME does not fit the
   send fails with `BadFrame`.
4. **Handler check & rate limit.** The receiver declines with `NoHandler` if no
   local module/plugin (live or deferred) handles the MIME type, with
   `Unconfirmed` if only an installed plugin handles it whose permissions the
   user never confirmed, with `Refused` if the handler's accept check turns the
   offer down, replies `Busy` on a per-connection rate-limit hit, otherwise
   enqueues the offer. An `Unconfirmed` decline raises a hint on the receiver
   (`takeUnconfirmedOffer()`: message refused, open the plugin once) at most
   once per `kUnconfirmedHintIntervalMs` (30 s).
5. **Consent.** When the offer reaches the head of the queue, the sender's
   address is not in its quiet period and the prompt budget allows, the receiver moves to *AwaitingConsent* and publishes
   `BLE_CONSENT_REQUEST`; the UI renders the prompt. If the event cannot be
   queued, the offer is answered `Busy`. The answer names the offer it was
   given for (`pendingConsentId()`), so it never counts for another one. The prompt names a plugin
   message by the plugin (**Message for** and its display name), a firmware
   type by its handler's description, and its footer reads
   **[Y] Accept [N] Decline**. An offer from an address in its quiet period
   is declined with `UserDeclined`, a spent prompt budget answers `Busy`. Over a link encrypted with the key
   of a known badge the prompt shows the stored name (`getPendingConsent()`
   returns it as `knownName`, `?` if none is stored), otherwise only the unverified name of the
   offer. On accept the receiver marks the link for a badge pairing and
   notifies `Accept`; on decline it notifies `Decline(UserDeclined)` and starts
   or extends the quiet period of the sender's address. An offer from a
   [session peer](#session-peers) over a link encrypted with its known-badge
   key skips this step (and the prompt budget) on the unlocked badge: the receiver notifies
   `Accept` straight away. On the locked badge the prompt wakes the screen, and
   accepting asks for the badge PIN; the receiver notifies `Accept` only after
   the unlock. See [Pairing](#pairing).
6. **Encrypt (badge pairing).** On `Accept` over a link that is not
   encrypted yet, the sender calls `initiateSecurity()`, triggering a
   numeric-comparison badge pairing (see [Pairing](#pairing)). When the link
   is encrypted, the receiver allocates the reassembly buffer (PSRAM) and
   moves to *Receiving*; the sender moves to *Streaming*. Over a link already
   encrypted with the key of a known badge both move on at once.
7. **Stream.** The sender writes `Chunk` frames sized to the negotiated MTU
   (clamped to the stack frame buffer), then a `Complete` frame with the CRC32.
   The receiver notifies `Progress` as bytes arrive.
8. **Deliver.** The payload goes only to the handler the consent named: if
   another plugin registered the type meanwhile, the transfer ends with
   `Error`. On `Complete`, `tick()` verifies the CRC and the exact length,
   moves to *Delivering* and runs the registered handler without the state
   mutex (or hands the payload to the deferred plugin resolver, see
   [Deferred (plugin) handlers](#deferred-plugin-handlers)). While the handler
   runs, `deliveringSender()` names the sender: the stored name of a known
   badge or the name of the offer, its identity address and whether the link
   was encrypted with a known badge key. Once the handler
   accepted the payload the receiver notifies `Done`, reports
   `FEEDBACK_OP_RECEIVE` and publishes `BLE_EXCHANGE_COMPLETE`; a short grace
   period lets the `Done` notification flush before the link is dropped. A
   rejected payload ends with `Error`. The report names the payload: a plugin
   message as `FEEDBACK_SVC_PLUGIN` with the plugin name, any other type as
   `FEEDBACK_SVC_TRANSFER` with the i18n key of its handler description as
   detail, which the presenter translates. After the report the UI shows a
   notice with the type, the sender and, if the handler registered an
   `OpenFn`, **[Y] Open [N] Close**; <kbd>Y</kbd> runs it (received vCards,
   received keys, own certifications, the plugin).
9. **Remember.** A receiver that delivered the payload, and a sender that got
   `Done`, commit the peer as a known badge (`commitKnownBadge()`, run by
   `tick()` without the state mutex). Without a badge pairing bond or a known
   badge for the peer this does nothing.

State machines:

- Sender: `Idle -> PickingPeer -> Connecting -> Discovering -> [Securing ->]
  Offering -> [AwaitingEncrypt ->] Streaming -> Done | Failed`. *Securing*
  runs for a known badge only and skips *AwaitingEncrypt*. When the user cancels the
  send or a sender time limit runs out after discovery, the sender writes
  `Abort` to the receiver's Control characteristic before it drops the link;
  the receiver ends the session with `Disconnected`.
- Receiver: `Idle -> AwaitingConsent -> [AwaitingEncrypt ->] Receiving ->
  Delivering -> Done | Failed`. A link already encrypted with the key of a
  known badge skips *AwaitingEncrypt*.

## Pairing

The link is encrypted with an LE Secure Connections **numeric-comparison**
pairing, the same mechanism host pairing uses, but as a **badge pairing**:
the sender marks its link when it adopts it, the receiver marks the link of a
session when the offer is accepted (`setBadgePairing()`). The bond of a badge
pairing goes to the known-badge store of `BluetoothController`, never to the
host bond store, and stays pending until a transfer over it succeeds. A
pending bond ends with its link, also when the transfer aborts or the badge
restarts mid-transfer. A pairing a peer starts on the receiver before its
offer is accepted is an ordinary host pairing, refused outside host pairing
mode; its prompt shows
"Device: keyboard and console access", the prompt of a badge pairing
"Badge: transfer only".

While a badge pairing link is connected, the badge distributes and requests
no identity keys (`sm_our_key_dist` and `sm_their_key_dist` are
`BLE_SM_PAIR_KEY_DIST_ENC` only). Badges advertise with their fixed public
address, so a badge bond needs no IRK, and it takes no entry in the
controller's resolving list, which stays for the hosts. A pairing on any other
connection in that time is refused at the code prompt: a host bond without
identity key would not resolve the host's private address later.

NimBLE stores the keys of every bonding pairing, also an unauthenticated one,
under the identity address the peer sends, and ignores the result of the store
callback. `storeSecurity()` therefore admits a security record only while a
pairing the user accepted completes (`cdc_hal/BondGate.h`), when it is
authenticated and its address has no host bond. For a badge pairing it must
also be the marked address without an identity key, for a host pairing no known
badge and no client device. After a refusal `onEncChange()` drops the link; its
peer address and bonded state count for nothing until then. A pairing that
started before the offer exchanges identity keys and is refused this way.

`routeBond()` (`cdc_hal/BondStorePolicy.h`) takes the decision. A link that was
marked as a badge pairing once never creates or changes a host bond and never
counts as a host until it drops, whatever address or key the peer sends. After
a transfer with a device that is no badge, such as a computer that speaks the
protocol, only a known-badge entry for its address at that time stays, which
gives no keyboard and no console access.

NimBLE initializes its bond store itself at host startup and installs its own
store callbacks. The linker therefore sends `ble_store_config_init()` to a
wrapper in `BluetoothController.cpp`, which puts the callbacks of the
controller back. If they are not in place when the host is ready, Bluetooth
stays off the air.

### Known badges

`BluetoothController` routes the NimBLE store callbacks (`store_read_cb`,
`store_write_cb`, `store_delete_cb`) through a known-badge table in front of
the NimBLE NVS store:

- The security records (`OUR_SEC`, `PEER_SEC`) of a peer that has a
  known-badge entry or a badge pairing mark go to the table; its CCCD, CSFC
  and RPA records are not kept (the sender subscribes again on every
  transfer).
- Everything else, including every iteration over all peers
  (`ble_store_util_bonded_peers()`, `ble_store_clear()`, the IRK restore at
  sync), goes to the NimBLE store. Known badges therefore never count against
  the 5 host bonds, never appear under **Paired devices**, are not cleared by
  **Forget all bonds** and never trigger the host-bond eviction.
- A link to a known badge does not count as bonded for notifications to a
  bonded peer (`isSecureSubscriber()`, `getSecureSubscriber()`): the BLE
  keyboard, the BLE console and challenge-response answers stay with the
  hosts.

The table holds 32 committed known badges plus one pending entry per
connection. `commitKnownBadge()` commits a pending entry with the name the
peer had at that transfer (the offer name on the receiver, the beacon name of
the last scan on the sender), or updates the last-seen time of a known badge;
a commit beyond 32 evicts the known badge with the oldest commit. Committed
entries are persisted as one NVS blob per table slot in namespace
`cdc_kbadge` (keys `kb00` to `kb33`) and survive a restart; a blob of another
size is erased at load. A factory reset and the duress wipe erase the NVS
partition and with it the known badges.

A known badge whose key is gone on the other side recovers in one transfer:

- The sender still knows the receiver, the receiver does not (or holds
  another key): the stored key fails in *Securing*, the sender notes that in
  RAM (`noteKnownBadgeKeyFailed()`) and the send fails. The next send pairs
  anew with the code. When the receiver reports the key as missing, the code
  appears already in the first send; confirmed in time, that send goes on.
- The sender forgot the receiver and sends: it pairs, the receiver gets a
  pairing request from a peer it holds a bond for
  (`BLE_GAP_EVENT_REPEAT_PAIRING`). Over a badge pairing link to a known badge
  the receiver lets the pairing proceed with the code; a host bond is kept
  and the request ignored.

In both cases the new keys go to a pending entry and the stored key is hidden
on that link only. `commitKnownBadge()` replaces the key and the name after a
successful transfer; a pairing that ends before leaves both as they were.

### Sleeping known badges

`getSendTargets()` feeds the send picker: the nearby peers of `getNearbyPeers()`,
known badges among them under their stored name, then every known badge with `KnownBadgeInfo::seenRecently` that is not
nearby, with `PeerInfo::asleep` set and its stored name.
`seenRecently` means a sighting within
`IBluetoothController::KNOWN_BADGE_RECENT_S` (60 min): `getPeers()` reports
every badge of a scan (picker, beacon scan, background search) through
`noteKnownBadgeSeen()`, and `commitKnownBadge()` counts the transfer. The
sighting time lives only in the known-badge table, in RAM, on a monotonic
clock; after a restart a known badge is offered again once it was seen.

A sleeping badge is reachable when it has the beacon and the background
search on: its light-sleep loop runs a search window every 30 s and
advertises at the fast rate during it. `runSleepSearchWindow()` returns true
when a peer is connected at the end of the window, so the sleep loop ends and
the main loop runs the transfer; the lock-screen sleep stays off while
`transferRuns()`, and resumes after the transfer.

A peer that copies the address of a known badge gets no further than any
unknown badge: without the key its offer shows **From (unverified):**, and a
pairing it starts shows the code. The stored key of that known badge stays. An
impostor that takes the address as a receiver can make a send fail and the next
one ask for the code.

The table (`cdc_hal/KnownBadgeTable.h`) is free of NimBLE types and covered by
a host test. Its lock (`knownBadgeMutex_`) is a leaf: the store callbacks
take it with the NimBLE host lock held, so nothing that takes the host lock,
another lock or writes a log line runs under it.

### Session peers

A send may opt in to remember the peer as a **session peer**
(`HOST_MSG_FLAG_PERSIST` for plugins). Once the link is encrypted, the sender
adds the peer's address to an in-RAM trusted set. While the badge is unlocked,
an offer from a session peer is auto-accepted without the consent prompt if
its link is encrypted with the peer's known-badge key; the address alone proves
nothing, and such an offer is prompted. The trust
covers every MIME type the peer offers, not only the type of the send that
added it: plugin messages, vCards, OpenPGP keys and key certifications alike.

Only the badge's own sends add peers to its trusted set. The sender marks a
persistent send with bit 7 of the OFFER `nameLen` byte (`kOfferFlagPersist`),
but the receiver does not act on it: it does not trust the sender on that
request. The trust is runtime-only: it is never written to flash, ends at a
reboot and is dropped at clean service teardown. The trusted set is capped at
the controller's host bond capacity.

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
| Connect to a known badge (waits for its search window) | 35 s |
| Discovery | 5 s |
| Consent | 30 s |
| Encryption with the key of a known badge (*Securing*) | 5 s |
| Encryption (numeric comparison) | 30 s |
| Transfer idle | 8 s |
| Receive session, from promotion to the end of delivery | 120 s |

The receiving badge drops a link that is not encrypted and authenticated 40 s
after it connected, whatever its ATT activity, unless the link carries an active
or queued offer or transfer, or a pairing on it waits for the user. A sender
that connects and does not write an offer within that time is disconnected.

## Abuse resistance

- **Global prompt budget** (address-independent, the authoritative control,
  because BLE addresses rotate): at most 5 consent prompts per 30 s window.
  Every 5 prompts in a row that the user did not accept, withdrawn offers
  included, double the window, up to 2 min; an accept or 2 min without a
  prompt reset it.
- **Known badges apart**: offers over a link encrypted with a known-badge key
  have a prompt budget and quiet periods of their own, which strangers cannot
  use up.
- **Locked badge**: no offer is auto-accepted, and accepting a prompt needs the
  badge PIN.
- **Quiet period per address** (8 entries; a full table replaces the entry whose
  quiet period ends first): after the
  user declines an offer or lets the prompt time out, offers from that address
  are declined with `UserDeclined` for 20 s. Each further decline doubles the
  period, up to 640 s.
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
    acceptVcard,             // optional AcceptFn: bool(uint32_t totalLen)
    openReceived);           // optional OpenFn: bool(), shows the received payload
```

The optional `OpenFn` runs on the main task when the user presses <kbd>Y</kbd>
on the notice of a received payload; it returns `false` if it could not show
it. A plugin handler also carries its `HandlerOwner`: the plugin's display name,
which names the type in the prompt, the report and the notice, and the plugin
id, which decides who receives the payload.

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
  then the framework connects). The open picker calls `keepPicking()`; a
  pending pick that no picker keeps alive ends after 120 s. A finished send,
  also a cancelled one, closes its picker.
- `sendTo(addr, addrType, mime, data, len, persistent = false)` sends directly
  to a known peer with no picker.

Both copy the payload into PSRAM and refuse if a send is already in progress or
arguments are invalid. `persistent = true` remembers the peer as a
[session peer](#session-peers).

## Deferred (plugin) handlers

Plugins may register handlers for MIME types even when the plugin is not loaded.
`setDeferredHandler(canHandle, deliver)` installs a resolver: when an OFFER
arrives for a MIME type no live handler covers, the framework asks `canHandle`
whether some installed plugin handles it (host-task safe). It answers
`DeferredMatch::Ready` with the plugin's id and display name, `Unconfirmed` for a
plugin whose permissions the user never confirmed (the offer is declined with
`Unconfirmed` before consent) or `None`. The plugin manager answers from its
message index, which records per plugin whether its permissions are confirmed:
at the index build, and again at every load check of the plugin. On completion
hands the payload to `deferredDeliver`, which defers the actual plugin load and
dispatch to the plugin task. The plugin task reports the outcome with
`completeDeferredDelivery(delivered)`: the receiver notifies `Done` only after
the payload reached the handler action of the plugin the offer named, and `Error`
if that plugin cannot be loaded, registered no handler or the report does not arrive within the transfer idle
timeout (8 s). This resolver is installed once by the plugin manager at init.

Plugins access the framework through the host API
(`host_msg_register_handler` / `host_msg_send_interactive` / `host_msg_send` /
`host_msg_consume` / `host_msg_sender`), with `HOST_MSG_PAYLOAD_MAX` (4096) and `HOST_MSG_MIME_MAX`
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
