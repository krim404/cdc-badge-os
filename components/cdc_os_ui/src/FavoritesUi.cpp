/**
 * \file
 * \brief Settings > Favorites: the four favorite slots of the unlocked screen.
 *
 * The slot list shows each slot with its icon and name. Y on a slot opens its
 * menu: assign, change icon, move left or right, remove. Assign leaves the
 * editor for the main menu in the pick mode of the lists (ListView::PickMode):
 * a long Y on an entry with a menu action id assigns it, an entry without an
 * icon of its own continues to the icon picker; N and long N leave one menu
 * level, and in the main menu they leave the pick mode without a change. The
 * editor then shows the slot list again, over the main menu and Settings.
 */

#include "AppUiInternal.h"
#include "cdc_core/Cp437.h"
#include "cdc_os_ui/FavoritesStore.h"
#include "cdc_views/ContextMenuView.h"
#include "cdc_views/IconPickerView.h"
#include "serial_cmd/ICommandRegistry.h"
#include "serial_cmd/SubCommand.h"
#include "serial_cmd/Console.h"

#include <cstdio>
#include <strings.h>
#include "esp_attr.h"

namespace cdc::ui {

namespace {

constexpr uint8_t SLOTS = FavoriteSlots::COUNT;
/// Slot menu: assign, change icon, move left, move right, remove.
constexpr uint8_t SLOT_MENU_MAX = 5;
/// Label of an unresolved slot: "? " and its id.
constexpr size_t ROW_LABEL_LEN = MENU_ID_MAX + 3;
constexpr int MOVE_LEFT = -1;
constexpr int MOVE_RIGHT = 1;

ListView s_slotList;
EXT_RAM_BSS_ATTR ListItem s_slotItems[SLOTS];
EXT_RAM_BSS_ATTR char s_slotLabels[SLOTS][ROW_LABEL_LEN];
EXT_RAM_BSS_ATTR uint8_t s_slotIcons[SLOTS][ICON_BYTES];
ContextMenuItem s_slotMenu[SLOT_MENU_MAX];
IconPickerView s_iconPicker;

/// Slot the slot menu, the icon picker or the pick mode works on.
uint8_t s_slot = 0;
/// Action picked in the pick mode, waiting for its icon.
char s_pickedId[MENU_ID_MAX + 1];

void onPick(const ListItem& item);
void onPickCancel();
/// Root and hint are set when the pick mode starts.
ListView::PickMode s_pickMode = {onPick, onPickCancel, nullptr, nullptr};

/** \brief Fills row \p slot of the slot list. */
void buildRow(uint8_t slot) {
    const Favorite* fav = FavoritesStore::instance().slots().at(slot);
    ListItem& item = s_slotItems[slot];
    item = {s_slotLabels[slot], 0, false, nullptr, nullptr, nullptr};
    if (!fav || fav->id[0] == '\0') {
        std::snprintf(s_slotLabels[slot], ROW_LABEL_LEN, "%s", tr("core.fav_empty"));
        return;
    }
    ResolvedAction action;
    if (!resolveMenuAction(fav->id, action)) {
        std::snprintf(s_slotLabels[slot], ROW_LABEL_LEN, "? %s", fav->id);
        return;
    }
    std::snprintf(s_slotLabels[slot], ROW_LABEL_LEN, "%s", action.label);
    if (favoriteIconBitmap(*fav, action, s_slotIcons[slot])) item.bitmap = s_slotIcons[slot];
}

void rebuildSlotList() {
    for (uint8_t i = 0; i < SLOTS; ++i) buildRow(i);
    s_slotList.init(tr("core.favorites"), s_slotItems, SLOTS);
}

/** \brief Stores the slots and shows them again at \p slot; a failed write is reported. */
void saveAndShow(uint8_t slot) {
    if (!FavoritesStore::instance().save()) showToastError(tr("core.failed"));
    rebuildSlotList();
    s_slotList.setSelection(slot);
}

/** \brief Ends the pick mode and shows the slot list at s_slot over the main menu and Settings. */
void returnToEditor() {
    ListView::setPickMode(nullptr);
    ListView* mainMenu = mainMenuView();
    ViewStack::instance().popToAnchor(mainMenu);
    showSettingsMenu();
    rebuildSlotList();
    s_slotList.setSelection(s_slot);
    ViewStack::instance().push(&s_slotList);
}

void assignPicked(IconId icon) {
    if (!FavoritesStore::instance().edit().assign(s_slot, s_pickedId, icon)) {
        showToastError(tr("core.failed"));
        return;
    }
    if (FavoritesStore::instance().save()) {
        showToastSuccess(tr("core.saved"));
    } else {
        showToastError(tr("core.failed"));
    }
}

void onPickedIcon(IconId icon, void*) {
    assignPicked(icon);
    returnToEditor();
}

void onPickedIconCancel(void*) {
    returnToEditor();
}

void onPick(const ListItem& item) {
    std::snprintf(s_pickedId, sizeof(s_pickedId), "%s", item.id);
    ListView::setPickMode(nullptr);
    ResolvedAction action;
    if (resolveMenuAction(s_pickedId, action) && action.hasIcon()) {
        assignPicked(IconId::NONE);
        returnToEditor();
        return;
    }
    s_iconPicker.init(tr("core.fav_icon_title"), IconId::NONE);
    s_iconPicker.setOnSelect(onPickedIcon);
    s_iconPicker.setOnCancel(onPickedIconCancel);
    ViewStack::instance().push(&s_iconPicker);
}

void onPickCancel() {
    returnToEditor();
}

void onAssign() {
    hideContextMenu();
    ListView* mainMenu = mainMenuView();
    s_pickMode.root = mainMenu;
    s_pickMode.hint = tr("core.fav_pick_hint");
    ListView::setPickMode(&s_pickMode);
    ViewStack::instance().popToAnchor(mainMenu);
    mainMenu->markDirty();
}

void onIconChosen(IconId icon, void*) {
    if (!FavoritesStore::instance().edit().setIcon(s_slot, icon)) return;
    saveAndShow(s_slot);
}

void onChangeIcon() {
    hideContextMenu();
    const Favorite* fav = FavoritesStore::instance().slots().at(s_slot);
    s_iconPicker.init(tr("core.fav_icon_title"), fav ? fav->icon : IconId::NONE);
    s_iconPicker.setOnSelect(onIconChosen);
    ViewStack::instance().push(&s_iconPicker);
}

void moveSlot(int step) {
    hideContextMenu();
    if (!FavoritesStore::instance().edit().move(s_slot, step)) return;
    saveAndShow(static_cast<uint8_t>(s_slot + step));
}

void onMoveLeft() { moveSlot(MOVE_LEFT); }
void onMoveRight() { moveSlot(MOVE_RIGHT); }

void onRemoveConfirmed(void*) {
    if (!FavoritesStore::instance().edit().remove(s_slot)) return;
    saveAndShow(s_slot);
}

void onRemove() {
    hideContextMenu();
    showConfirm(tr("core.fav_remove_confirm"), onRemoveConfirmed, nullptr, ConfirmView::Icon::WARNING);
}

/** \brief Opens the menu of slot \p index; an empty slot can only be assigned. */
void onSlotSelect(uint16_t index, void*) {
    if (index >= SLOTS) return;
    s_slot = static_cast<uint8_t>(index);
    uint8_t n = 0;
    s_slotMenu[n++] = {tr("core.fav_assign"), onAssign};
    if (!FavoritesStore::instance().slots().isEmpty(s_slot)) {
        s_slotMenu[n++] = {tr("core.fav_change_icon"), onChangeIcon};
        if (s_slot > 0) s_slotMenu[n++] = {tr("core.fav_move_left"), onMoveLeft};
        if (s_slot + 1 < SLOTS) s_slotMenu[n++] = {tr("core.fav_move_right"), onMoveRight};
        s_slotMenu[n++] = {tr("core.fav_remove"), onRemove};
    }
    showContextMenu(s_slotList.getSelectedItem()->label, s_slotMenu, n);
}

// ---- FAV shell command: the slot operations of the editor, slots counted from 1 ----

/**
 * \brief Reads the slot number at the start of \p args.
 * \param rest Output: the text after the number, nullptr when nothing may follow.
 * \return false, after printing the error, for a missing or out-of-range number.
 */
bool takeSlotArg(const char* args, uint8_t& slot, const char** rest) {
    unsigned long n = 0;
    if (!serial::parseNumberArg(args, SLOTS + 1UL, n, rest) || n == 0) {
        serial::Console::printf("ERROR: Slot must be 1-%u\r\n", static_cast<unsigned>(SLOTS));
        return false;
    }
    slot = static_cast<uint8_t>(n - 1);
    return true;
}

/** \brief Stores the slots and prints the result of a slot change. */
void saveFromShell() {
    if (FavoritesStore::instance().save()) {
        serial::Console::printf("OK\r\n");
    } else {
        serial::Console::printf("ERROR: Failed to store the favorites\r\n");
    }
}

/** \brief FAV LIST - prints each slot: number, action id and chosen icon, or `-` for an empty slot. */
void cmdFavList(const char*) {
    const FavoriteSlots& slots = FavoritesStore::instance().slots();
    for (uint8_t i = 0; i < SLOTS; ++i) {
        if (slots.isEmpty(i)) {
            serial::Console::printf("%u -\r\n", static_cast<unsigned>(i + 1));
            continue;
        }
        char icon[ICON_NAME_LEN];
        if (!iconName(slots.at(i)->icon, icon, sizeof(icon))) std::snprintf(icon, sizeof(icon), "-");
        serial::Console::printf("%u %s %s\r\n", static_cast<unsigned>(i + 1), slots.at(i)->id, icon);
    }
    serial::Console::printf("OK\r\n");
}

/**
 * \brief Reads an icon name.
 * \return NONE, after printing the error, for an unknown name.
 */
IconId takeIconArg(const char* name) {
    const IconId icon = iconByName(name);
    if (icon == IconId::NONE) serial::Console::printf("ERROR: Unknown icon '%s'\r\n", name);
    return icon;
}

/**
 * \brief FAV SET <slot> <id> [icon] - assigns a menu action like the pick
 *        mode; an action without an icon of its own needs one.
 */
void cmdFavSet(const char* args) {
    uint8_t slot = 0;
    const char* rest = nullptr;
    if (!takeSlotArg(args, slot, &rest)) return;
    const char* id = nullptr;
    size_t idLen = 0;
    const char* iconArg = nullptr;
    serial::parseSubCommand(rest, id, idLen, iconArg);
    if (idLen == 0 || idLen > MENU_ID_MAX) {
        serial::Console::printf("Usage: FAV SET <slot> <id> [icon]\r\n");
        return;
    }
    char actionId[MENU_ID_MAX + 1];
    std::snprintf(actionId, sizeof(actionId), "%.*s", static_cast<int>(idLen), id);
    ResolvedAction action;
    if (!resolveMenuAction(actionId, action)) {
        serial::Console::printf("ERROR: No menu action '%s'\r\n", actionId);
        return;
    }
    IconId icon = IconId::NONE;
    if (*iconArg) {
        icon = takeIconArg(iconArg);
        if (icon == IconId::NONE) return;
    } else if (!action.hasIcon()) {
        serial::Console::printf("ERROR: '%s' has no icon of its own, give one\r\n", actionId);
        return;
    }
    if (!FavoritesStore::instance().edit().assign(slot, actionId, icon)) {
        serial::Console::printf("ERROR: Failed\r\n");
        return;
    }
    saveFromShell();
}

/** \brief FAV ICON <slot> <icon> - changes the icon of a filled slot. */
void cmdFavIcon(const char* args) {
    uint8_t slot = 0;
    const char* rest = nullptr;
    if (!takeSlotArg(args, slot, &rest)) return;
    if (!*rest) {
        serial::Console::printf("Usage: FAV ICON <slot> <icon>\r\n");
        return;
    }
    const IconId icon = takeIconArg(rest);
    if (icon == IconId::NONE) return;
    if (!FavoritesStore::instance().edit().setIcon(slot, icon)) {
        serial::Console::printf("ERROR: Slot %u is empty\r\n", static_cast<unsigned>(slot + 1));
        return;
    }
    saveFromShell();
}

/** \brief FAV MOVE <slot> LEFT|RIGHT - swaps a filled slot with its neighbor. */
void cmdFavMove(const char* args) {
    uint8_t slot = 0;
    const char* rest = nullptr;
    if (!takeSlotArg(args, slot, &rest)) return;
    int step = 0;
    if (strcasecmp(rest, "LEFT") == 0) {
        step = MOVE_LEFT;
    } else if (strcasecmp(rest, "RIGHT") == 0) {
        step = MOVE_RIGHT;
    } else {
        serial::Console::printf("Usage: FAV MOVE <slot> LEFT|RIGHT\r\n");
        return;
    }
    if (!FavoritesStore::instance().edit().move(slot, step)) {
        serial::Console::printf("ERROR: Slot %u is empty or at the edge\r\n", static_cast<unsigned>(slot + 1));
        return;
    }
    saveFromShell();
}

/** \brief Prints one FAV IDS line: id, icon name (`own` for a plugin bitmap, `-` for none) and label. */
void printActionId(const char* id, const ResolvedAction& action) {
    char icon[ICON_NAME_LEN];
    if (action.hasBitmap) {
        std::snprintf(icon, sizeof(icon), "own");
    } else if (!iconName(action.icon, icon, sizeof(icon))) {
        std::snprintf(icon, sizeof(icon), "-");
    }
    serial::Console::printf("%s %s %s\r\n", id, icon, core::cp437::toUtf8(action.label).c_str());
}

/** \brief FAV IDS - lists every action FAV SET takes; `-` as icon means SET needs one. */
void cmdFavIds(const char*) {
    forEachMenuAction(printActionId);
    serial::Console::printf("OK\r\n");
}

/** \brief FAV DEL <slot> - empties a slot. */
void cmdFavDel(const char* args) {
    uint8_t slot = 0;
    if (!takeSlotArg(args, slot, nullptr)) return;
    if (!FavoritesStore::instance().edit().remove(slot)) {
        serial::Console::printf("ERROR: Failed\r\n");
        return;
    }
    saveFromShell();
}

const serial::SubCommand kFavSubs[] = {
    {"LIST", "",                     "List the slots: number, action id, icon",   cmdFavList},
    {"IDS",  "",                     "List the action ids: id, icon, name",        cmdFavIds},
    {"SET",  "<slot> <id> [icon]",   "Put a menu action into a slot",              cmdFavSet},
    {"ICON", "<slot> <icon>",        "Change the icon of a slot",                  cmdFavIcon},
    {"MOVE", "<slot> LEFT|RIGHT",    "Swap a slot with its neighbor",              cmdFavMove},
    {"DEL",  "<slot>",               "Empty a slot",                               cmdFavDel},
    {nullptr, nullptr, nullptr, nullptr},
};

void cmdFav(const char* args) { serial::dispatchSubCommand("FAV", args, kFavSubs); }

} // namespace

void showFavoritesEditor() {
    showFavoritesEditorSlot(0);
}

void showFavoritesEditorSlot(uint8_t slot) {
    s_slotList.setOnSelect(onSlotSelect);
    rebuildSlotList();
    s_slotList.setSelection(slot < SLOTS ? slot : 0);
    ViewStack::instance().push(&s_slotList);
}

void showFavoritesEditorFromUnlocked(uint8_t slot) {
    ViewStack::instance().push(mainMenuView());
    showSettingsMenu();
    showFavoritesEditorSlot(slot);
}

bool registerFavoritesSerialCommand() {
    return serial::getCommandRegistry().registerCommand(
        {"FAV", "Favorites of the unlocked screen: LIST/IDS/SET/ICON/MOVE/DEL", cmdFav, "favorites", true, kFavSubs});
}

} // namespace cdc::ui
