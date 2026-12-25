---
title: "ADR-0033: Security texts come only from the firmware"
description: Texts the user decides on in a security prompt are compiled into the firmware; overlay files cannot replace them, so languages without a built-in translation show them in English.
sidebar:
  order: 33
---

**Status**: accepted
**Date**: 2026-12-25
**Source**: `components/cdc_ui/src/SecurityTexts.h` (`SECURITY_TEXT_KEYS`, `isSecurityText`); `components/cdc_ui/src/I18n.cpp`; `components/cdc_ui/src/BuiltinLanguages.h`

## Context

Languages other than English and German are overlay files on the plugins FAT.
A computer can write that volume over USB, and the files carry no signature.
Whoever changes `lang_<code>.json` chooses the words of every text the file
covers. In a prompt such as "Sign in to example.org?" or "Erase everything?"
the words are all the user has to decide on: a changed text lets an attacker
collect a real key press for an action the user never agreed to. The key press,
the PIN and the secure element do not help against that.

## Decision

The texts of security prompts come only from the firmware image: from the
compiled-in translation of the active language, else from the English table.
`SECURITY_TEXT_KEYS` lists them. An overlay value for such a key is ignored,
also when it is the file shipped with the release, because the badge cannot
tell a shipped file from a changed one.

Only German has a compiled-in translation. In every other language, including
Spanish, French, Italian and Polish, these prompts are in English while the rest
of the UI is translated.

## Consequences

- An overlay file can still make the rest of the UI wrong or misleading, but not
  the text of an approval, a PIN entry, a pairing or a wipe.
- Users of the other languages see mixed languages. A prompt in English that
  tells the truth is preferred over a translated one that may not.
- A language gets translated security prompts only by being built into the
  firmware (see [Languages](/power/languages/#checking-and-syncing-the-files)),
  which costs flash for the whole file and needs a review of its translations.
- A new security prompt needs its keys in `SECURITY_TEXT_KEYS`; otherwise an
  overlay can change its text.
