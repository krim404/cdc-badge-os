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
#include "cdc_os_ui/FavoritesStore.h"
#include "cdc_views/ContextMenuView.h"
#include "cdc_views/IconPickerView.h"

#include <cstdio>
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

} // namespace cdc::ui
