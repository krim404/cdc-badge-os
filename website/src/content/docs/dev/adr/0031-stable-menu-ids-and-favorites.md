---
title: "ADR-0031: Stable menu ids and favorites"
description: Menu actions are named by stable string ids that a central registry resolves; favorites store only an id and an icon id, and built-in icons share one append-only id space.
sidebar:
  order: 31
---

**Status**: accepted
**Date**: 2026-12-14
**Source**: `components/cdc_os_ui/include/cdc_os_ui/MenuActions.h` (`MenuActionTable`, `resolveMenuAction`, `runMenuAction`); `components/cdc_os_ui/include/cdc_os_ui/FavoritesStore.h`, `FavoriteSlots.h`; `components/cdc_views/include/cdc_views/Icons.h`

## Context

The unlocked screen runs menu actions outside their menus: four favorite
slots the user fills, and context menus on the status icons and tiles. A
favorite is stored in NVS and outlives firmware updates, module changes and
plugin uninstalls. Menus change order, gain rows and hide rows that depend on
running modules, so the position of an entry in a menu does not name an
action. Plugins and favorites also need icons that a manifest, the host API
and NVS can name in the same way.

## Decision

Every entry of the system menus has a stable string id that names its action,
independent of its menu and its position there (`bt.power`, `settings.wifi`,
`tool.2fa`). One registry resolves an id to its name, icon and action:

- built-in actions, from the `MenuActionTable` instances of the menu files;
- module entries, by `core::ModuleMenuItem::id` of a started module, unique
  over all items;
- plugins, as `plugin:<id>` of an installed plugin.

A favorite stores only the action id and an icon id. An id that does not
resolve (an uninstalled plugin, a stopped module) stays in its slot and shows
`?`; the badge never removes or rewrites it on its own.

Built-in icons share one stable id space: `0x001` to `0x0FF` are the CP437
glyphs of the built-in font, `0x100` and up are the 16x16 bitmap icons in
their order in `IconArt.inc`, `0` is no icon. Ids and names are append-only:
a new icon gets the next id, no icon changes its id or name.

## Consequences

- Menus may be reordered and extended without breaking a stored favorite.
- An id, once given, is a contract with stored data: renaming or reusing it
  breaks the favorites that hold it. A new menu entry needs a new id.
- A favorite of an action that comes back (a reinstalled plugin, a restarted
  module) works again without user action.
- The manifest field `icon`, the host calls `host_ui_icon_id`,
  `host_ui_push_icon_picker` and `host_view_canvas_draw_icon`, and the stored
  favorites name icons by the same ids, so removing or reordering an icon
  breaks plugins and stored data.
