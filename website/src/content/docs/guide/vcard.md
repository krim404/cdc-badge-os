---
title: vCard exchange
description: Edit your own contact card and exchange vCards badge-to-badge over Bluetooth.
sidebar:
  order: 9
---

The badge can store your own contact card as a **vCard 4.0** and exchange cards
with another badge over Bluetooth. It can also show your card as a QR code from
the lock screen, and import/export cards in encrypted backups.

You reach the feature from **Tools -> vCards**.

## The vCards menu

**Tools -> vCards** has four items:

- **My vCard**: view your stored card as rendered fields (or a hint that none is set).
- **Edit my vCard**: open the field-by-field editor.
- **Send vCard**: send your card to a nearby badge.
- **Received vCards**: browse the cards other badges have sent you.

## Editing your own card

Select **Edit my vCard** to step through the editor, one field per screen. The
fields, in order, are:

1. First name
2. Last name
3. Display name
4. Organization
5. Position
6. Email
7. Phone (Mobile)
8. Phone (Home)
9. Phone (Work)
10. Website
11. Telegram
12. Signal
13. Matrix
14. Threema
15. Social Profile
16. Note

Leave any field blank to omit it. When you finish, the badge stores the card and
shows **Saved**. The whole card is limited to 768 bytes: each field accepts only
the bytes still free in the card, and the counter at the bottom of the input
shows how many that are. If the finished card is still too large, the badge
shows **vCard too large** and starts the editor again with your entries kept.

### Setting a card over the serial console

You can also paste a full card over the serial console instead of typing it
field by field:

- `VCARD GET` prints the stored own card, or an empty card (`BEGIN`,
  `VERSION`, an empty `FN`, `END`) if none is set. `VCARD GET <id>` prints a received card by its id.
- `VCARD LIST` lists received cards as `<id>  <name>`.
- `VCARD SET` enters paste mode for the own card; `VCARD SET <id>` overwrites a
  received card; `VCARD ADD` stores a new received card. Paste a vCard 4.0 and end with a line containing `---` (or
  `ABORT` to cancel). Text that follows in the same paste is dropped. The session times out after 30 seconds of inactivity.
  The text must be exactly one card: `BEGIN:VCARD` on the first line,
  `VERSION:4.0` on the second, `END:VCARD` closing it, nothing after it.
  Umlauts and other characters of the badge font are stored as UTF-8; the
  console drops characters the font lacks (see
  [line editing](/power/serial-console/#line-editing)).
- `VCARD DELETE` removes the stored own card; `VCARD DELETE <id>` removes a
  received card by its id.

## Showing your card as a QR code

The badge registers a lock-screen quick action labelled **My vCard**. Trigger it
from the lock screen to display your card as a QR code (titled with your display
name or first/last name, subtitled with organization, position or email). If no
card is set yet, it shows a brief error toast instead.

Every card also has its QR code in the detail view: open **My vCard** or a
contact under **Received vCards** and press <kbd>Y</kbd>.

## Sending your card to another badge

**Send vCard** hands your card to the message-transfer framework, which owns the
peer picker, consent, encryption and progress UI:

1. The other badge must have **Send beacon** on (see
   [Bluetooth](/guide/bluetooth/#the-beacon-badge-to-badge-transfer)).
2. On your badge: **Tools -> vCards -> Send vCard**.
3. The badge scans and shows a list of nearby badges, followed by the
   [known badges](/guide/bluetooth/#sending-to-a-sleeping-known-badge) seen in
   the last 60 minutes that are asleep. A badge stays in the list until 12
   seconds after its last beacon packet, so a badge that advertises slowly does
   not drop out between scans. With more than 12 badges in range the list shows
   the nearest ones, so hold the badges close together. Pick the target. For an
   asleep badge
   your badge shows **Waiting for badge...** for up to 35 seconds, until the
   other badge wakes for its beacon search; that badge needs **Send beacon**
   and **Background search** on.
4. The badges connect and confirm a six-digit **numeric-comparison** code
   (the same code shows on both badges). Each side confirms. Between two
   [known badges](/guide/bluetooth/#known-badges) no code appears: the stored
   key of their first transfer encrypts the link.
5. The card transfers; a progress bar shows the percentage. Press <kbd>N</kbd>
   to cancel a send in progress.

On success your badge shows **Transfer complete**; the other badge reports
what it received (see [Receiving a card](#receiving-a-card)). If the other
badge declines, or refuses the offer because its owner declined an offer from
your badge shortly before, your badge shows **Declined**; a send you cancel
yourself shows **Cancelled**. A send that fails shows why:

- **Bluetooth: off**: switch Bluetooth on under **Settings → Bluetooth**.
- **Badge not reachable**: the other badge is out of range, asleep, or has two
  other connections. Wake it and hold the badges close together.
- **No answer**: nobody answered the prompt on the other badge within 30
  seconds.
- **Pairing failed**: the code was not confirmed on both badges. Between
  [known badges](/guide/bluetooth/#known-badges) send again, the next transfer
  asks for the code.
- **Connection lost**: hold the badges close together and send again.
- **Other badge is busy** or **Refused by other badge**: another transfer runs
  there, or its contact store is full.

If you have no card stored yet, **Send vCard**
shows a "No vCard set" hint instead of scanning.

## Receiving a card

When another badge offers you a card, your badge shows an **Incoming transfer**
prompt. Its first line shows what is being sent (**Contact (vCard)**), the
second the size in bytes, and the last line the sender's name after
**From (unverified):**. The name is whatever the other badge set as its beacon
name, so it does not prove who is sending. Control characters such as line
breaks are removed from it. From a
[known badge](/guide/bluetooth/#known-badges) the last line reads
**From (paired):** with the name your badge stored at your first transfer
with it, followed by **Current name:** and its beacon name when that changed
since. The footer shows **[Y] Accept [N] Decline**. Choose:

- <kbd>Y</kbd> to accept: the badges confirm the numeric-comparison code (no
  code between known badges), the card transfers, and it is stored in your
  contacts.
- <kbd>N</kbd> to decline. After you decline or ignore an offer, further
  offers from the same badge are refused for a while (20 s, doubling with each
  further decline).

A badge your badge trusts for the current session, because your badge sent to
it in a back-and-forth plugin such as a messenger, sends cards without the
prompt while your badge is unlocked, until it reboots (see
[session trust](/guide/bluetooth/#known-badges)).

On a locked badge the prompt wakes the screen. Accepting with <kbd>Y</kbd> asks
for your badge PIN, and the card transfers once the badge is unlocked. <kbd>N</kbd>
declines. Without an answer, or if the PIN is not entered, the offer is declined
after 30 seconds.

After a received card is stored, the badge shows **Transfer:**,
**Contact (vCard)** and **received** on three lines, then a notice with the type and the sender name and
**[Y] Open [N] Close**: <kbd>Y</kbd> opens **Received vCards**, <kbd>N</kbd>
closes it, and it closes by itself after 30 seconds. Like every message on the
badge, the notice takes the keys while it is shown.

Received cards are deduplicated by their text once empty fields are removed,
so accepting the same card twice does not create a duplicate: a card you
already have counts as received and the transfer completes, so a first
transfer with a badge still makes it a known badge. The offer carries only the
type and size, so the prompt cannot tell a card you already have. The store holds
up to 100 cards; when it is full, further cards are refused before the
transfer starts, without a prompt. Browse them under **Tools -> vCards -> Received vCards**.

## Managing received cards

**Received vCards** lists every card other badges have sent you, sorted by name.
Select a contact to view its parsed fields (name, organization, position, phone
numbers, email, website, messaging handles, note) and, if the clock was set
when the card arrived, the time it was added.

Press <kbd>3</kbd> in the list for:

- **Add**: create a new contact field by field (same editor as your own card).
- **Edit**: edit the selected contact. Fields the editor does not show (for
  example an address, a birthday or a second email) stay in the card.
- **Forward**: send the selected contact to a nearby badge (same flow as
  **Send vCard**).
- **Show QR**: display the selected contact as a QR code.
- **Delete**: remove the selected contact after a confirmation.

Press <kbd>3</kbd> while viewing a contact for:

- **Edit**: edit this contact.
- **Forward**: send this contact to a nearby badge.
- **Show QR**: display this contact as a QR code to scan with a phone.
- **Delete**: remove this contact after a confirmation.

Over the serial console, `VCARD LIST` prints the stored cards with their ids,
`VCARD GET <id>` prints one card's raw vCard text, and `VCARD DELETE <id>`
removes one.

## Backups

Your own card and all received cards are included in the badge's encrypted
backup export, and restored on import. See the
[backup](/guide/backup-restore/) workflow for how exports and imports work.
