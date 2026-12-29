/**
 * \file
 * \brief Drawing, tiles and context menus of the unlocked screen; its
 *        navigation and auto-lock state are inline in UnlockedView.h.
 */

#include "cdc_os_ui/views/UnlockedView.h"
#include "cdc_ui/BuiltinFont.h"
#include "cdc_os_ui/views/LockScreenView.h"
#include "cdc_os_ui/AlarmService.h"
#include "cdc_os_ui/FavoritesStore.h"
#include "cdc_os_ui/MenuActions.h"
#include "cdc_views/ContextMenuView.h"
#include "cdc_views/CountBubble.h"
#include "plugin_manager/PluginCounts.h"
#include "cdc_ui/I18n.h"
#include "cdc_views/RenderHelpers.h"
#include "cdc_hal/IDisplay.h"

#include <goodisplay/gdey029T94.h>
#include <cstdio>
#include <cstring>
#include <iterator>

namespace cdc::ui {

namespace {

// Padlock, title and auto-lock line.
constexpr int16_t PADLOCK_X = PadlockAnimation::SCREEN_X;
constexpr int16_t PADLOCK_Y = PadlockAnimation::SCREEN_Y;
constexpr int TEXT_X = 34;
constexpr int TITLE_Y = 33;
constexpr uint8_t TITLE_TEXT_SIZE = 2;
constexpr int LINE_Y = 51;

// Main menu button: beside the title and above the auto-lock line, a raised key
// with a shadow, its right edge above that of the tile row.
constexpr int MENU_RIGHT = 293;
constexpr int MENU_Y = 25;
constexpr int MENU_H = 22;
constexpr int MENU_RADIUS = 6;
constexpr int MENU_SHADOW = 2;
constexpr int MENU_PAD_X = 9;
constexpr int MENU_BAR_W = 14;
constexpr int MENU_BAR_H = 3;
constexpr int MENU_BAR_STEP = 5;
constexpr int MENU_BARS = 3;
constexpr int MENU_BARS_GAP = 7;

// Tile row: six tiles, centered, the icon and the label inside each.
constexpr int TILE_W = 46;
constexpr int TILE_H = 42;
constexpr int TILE_GAP = 3;
constexpr int TILE_Y = 64;
constexpr int TILE_ICON_Y = 7;
constexpr int TILE_LABEL_Y = 29;
constexpr int DOT_STEP = 3;
constexpr int PLUS_HALF = 5;
constexpr int PLUS_THICK = 2;
/// Count bubble: top edge relative to the tile, over its top right corner.
constexpr int BUBBLE_TOP = -4;
/// A name longer than this is cut to TILE_CUT_CHARS and a dot.
constexpr size_t TILE_MAX_CHARS = 7;
constexpr size_t TILE_CUT_CHARS = 5;

// Footer bar: inverted, name and state left, keys right.
constexpr int FOOTER_H = 11;
constexpr int FOOTER_TEXT_X = 2;
constexpr int FOOTER_TEXT_UP = 9;


constexpr size_t FOOTER_LEN = 48;
/// "HH:MM" and room for any uint8_t pair the formatter can see.
constexpr size_t TIME_LEN = 8;
constexpr char NO_TIME[] = "--:--";
constexpr char UNRESOLVED_GLYPH = '?';

// Context menus: the action ids in their order.
using Entry = UnlockedView::ContextEntry;
constexpr Entry USB_MENU[] = {{"usb.services"}, {"usb.keep_unlocked"}};
constexpr Entry BLUETOOTH_MENU[] = {{"bt.power"}, {"bt.visible"}, {"bt.connect"}, {"bt.devices"}, {"bt.paired"}};
constexpr Entry BEACON_MENU[] = {{"beacon.send"}, {"beacon.search"}, {"beacon.scan"}, {"beacon.known"}};
constexpr Entry WIFI_MENU[] = {{"wifi.power"}, {"wifi.setup", "core.wifi_choose_network"},
                               {"wifi.details", "core.status"}};
constexpr Entry BATTERY_MENU[] = {{"battery.details"}};
constexpr Entry LIGHT_MENU[] = {{"light.power"}, {"settings.brightness"}};
constexpr Entry ALARM_MENU[] = {{"main.alarms"}};

enum FixedTile : uint8_t { TILE_LIGHT, TILE_ALARM };

void drawTextAt(Gdey029T94* gfx, int x, int y, const char* text, uint16_t color, uint8_t size = 1) {
    gfx->setTextSize(size);
    gfx->setTextColor(color);
    gfx->setCursor(x, y);
    render::printText(gfx, text);
    gfx->setTextSize(1);
}

int textWidth(const char* text) {
    return static_cast<int>(std::strlen(text)) * BUILTIN_GLYPH_W;
}

bool lightOn() {
    hal::IDisplay* display = hal::getDisplayInstance();
    return display && display->isBacklightOn();
}

/** \brief Local "HH:MM" of the next alarm, NO_TIME if none rings. */
void nextAlarmText(char (&out)[TIME_LEN]) {
    auto& alarms = AlarmService::instance();
    const int64_t next = alarms.nextRing();
    if (next == 0) {
        std::snprintf(out, sizeof(out), "%s", NO_TIME);
        return;
    }
    uint8_t hour = 0;
    uint8_t minute = 0;
    AlarmSchedule::localHourMinute(next, alarms.clock().tzOffsetS, hour, minute);
    std::snprintf(out, sizeof(out), "%02u:%02u", static_cast<unsigned>(hour), static_cast<unsigned>(minute));
}

/** \brief Draws one tile at \p x: frame or inverted box, icon, label. */
void drawTile(Gdey029T94* gfx, int x, bool focused, const uint8_t* icon, const char* label) {
    const uint16_t fg = focused ? EPD_WHITE : EPD_BLACK;
    if (focused) {
        gfx->fillRect(x, TILE_Y, TILE_W, TILE_H, EPD_BLACK);
    } else {
        gfx->drawRect(x, TILE_Y, TILE_W, TILE_H, EPD_BLACK);
    }
    if (icon) gfx->drawBitmap(x + (TILE_W - ICON_SIZE) / 2, TILE_Y + TILE_ICON_Y, icon, ICON_SIZE, ICON_SIZE, fg);
    if (label && label[0]) drawTextAt(gfx, x + (TILE_W - textWidth(label)) / 2, TILE_Y + TILE_LABEL_Y, label, fg);
}

/** \brief Draws the main menu button, as wide as its label: raised, inverted with the focus. */
void drawMenuButton(Gdey029T94* gfx, bool focused) {
    const char* label = tr("core.main_menu");
    const int labelX = MENU_PAD_X + MENU_BAR_W + MENU_BARS_GAP;
    const int w = labelX + textWidth(label) + MENU_PAD_X;
    const int x = MENU_RIGHT - MENU_SHADOW - w;
    const uint16_t fg = focused ? EPD_WHITE : EPD_BLACK;
    gfx->fillRoundRect(x + MENU_SHADOW, MENU_Y + MENU_SHADOW, w, MENU_H, MENU_RADIUS, EPD_BLACK);
    gfx->fillRoundRect(x, MENU_Y, w, MENU_H, MENU_RADIUS, EPD_WHITE);
    if (focused) {
        // A white edge keeps the shadow apart from the black key.
        gfx->fillRoundRect(x, MENU_Y, w - 1, MENU_H - 1, MENU_RADIUS, EPD_BLACK);
    } else {
        gfx->drawRoundRect(x, MENU_Y, w, MENU_H, MENU_RADIUS, EPD_BLACK);
    }
    const int barsH = (MENU_BARS - 1) * MENU_BAR_STEP + MENU_BAR_H;
    for (int i = 0; i < MENU_BARS; ++i) {
        gfx->fillRoundRect(x + MENU_PAD_X, MENU_Y + (MENU_H - barsH) / 2 + i * MENU_BAR_STEP, MENU_BAR_W, MENU_BAR_H, 1, fg);
    }
    // Drawn twice, one pixel apart, for a bold label.
    const int y = MENU_Y + (MENU_H - BUILTIN_GLYPH_H) / 2 + 1;
    drawTextAt(gfx, x + labelX, y, label, fg);
    drawTextAt(gfx, x + labelX + 1, y, label, fg);
}

/** \brief Draws the empty favorite tile at \p x: dotted frame and a plus. */
void drawEmptyTile(Gdey029T94* gfx, int x, bool focused) {
    const uint16_t fg = focused ? EPD_WHITE : EPD_BLACK;
    if (focused) {
        gfx->fillRect(x, TILE_Y, TILE_W, TILE_H, EPD_BLACK);
    } else {
        for (int xx = x; xx < x + TILE_W; xx += DOT_STEP) {
            gfx->drawPixel(xx, TILE_Y, EPD_BLACK);
            gfx->drawPixel(xx, TILE_Y + TILE_H - 1, EPD_BLACK);
        }
        for (int yy = TILE_Y; yy < TILE_Y + TILE_H; yy += DOT_STEP) {
            gfx->drawPixel(x, yy, EPD_BLACK);
            gfx->drawPixel(x + TILE_W - 1, yy, EPD_BLACK);
        }
    }
    const int cx = x + TILE_W / 2;
    const int cy = TILE_Y + TILE_ICON_Y + ICON_SIZE / 2;
    gfx->fillRect(cx - PLUS_HALF, cy - 1, 2 * PLUS_HALF + 1, PLUS_THICK, fg);
    gfx->fillRect(cx - 1, cy - PLUS_HALF, PLUS_THICK, 2 * PLUS_HALF + 1, fg);
}

/** \brief Draws the footer bar; \p left is cut to the room the keys of \p right leave. */
void drawFooter(Gdey029T94* gfx, uint16_t width, uint16_t height, const char* left, const char* right) {
    gfx->fillRect(0, height - FOOTER_H, width, FOOTER_H, EPD_BLACK);
    const int y = height - FOOTER_TEXT_UP;
    const int rightW = right ? textWidth(right) : 0;
    if (right) drawTextAt(gfx, width - FOOTER_TEXT_X - rightW, y, right, EPD_WHITE);
    if (left) {
        gfx->setTextSize(1);
        gfx->setTextColor(EPD_WHITE);
        gfx->setCursor(FOOTER_TEXT_X, y);
        render::printTruncated(gfx, left, width - 2 * FOOTER_TEXT_X - rightW - BUILTIN_GLYPH_W);
    }
}

} // namespace

void UnlockedView::autoLockLine(char* out, size_t outSize) const {
    formatAutoLockLine(out, outSize, autoLockOff_, minutes_,
                       {tr("core.locks_in"), tr("core.locks_in_unit"), tr("core.auto_lock_off")});
}

void UnlockedView::checkCounts() {
    if (plugin_manager::PluginCounts::instance().generation() != countsGeneration_ ||
        FavoritesStore::instance().generation() != favoritesGeneration_) {
        refreshFavorites();
    }
}

void UnlockedView::refreshFavorites() {
    countsGeneration_ = plugin_manager::PluginCounts::instance().generation();
    favoritesGeneration_ = FavoritesStore::instance().generation();
    if (!favorites_) favorites_ = core::psramAlloc<FavoriteTile>(FAVORITE_TILES);
    if (!favorites_) return;
    const FavoriteSlots& slots = FavoritesStore::instance().slots();
    for (uint8_t i = 0; i < FAVORITE_TILES; ++i) {
        FavoriteTile& tile = favorites_.get()[i];
        tile = FavoriteTile{};
        const Favorite* fav = slots.at(i);
        if (!fav || fav->id[0] == '\0') {
            tile.state = FavoriteTile::State::EMPTY;
            continue;
        }
        ResolvedAction action;
        if (!resolveMenuAction(fav->id, action)) {
            tile.state = FavoriteTile::State::UNRESOLVED;
            std::snprintf(tile.name, sizeof(tile.name), "%c %s", UNRESOLVED_GLYPH, fav->id);
            tile.hasIcon = iconToBitmap(glyphIcon(UNRESOLVED_GLYPH), tile.icon);
            continue;
        }
        tile.state = FavoriteTile::State::RESOLVED;
        std::snprintf(tile.name, sizeof(tile.name), "%s", action.label);
        const size_t len = std::strlen(tile.name);
        if (len > TILE_MAX_CHARS) {
            // The cut never ends in a space, so "Mini Messenger" reads "Mini." and not "Mini .".
            size_t cut = TILE_CUT_CHARS;
            while (cut > 1 && tile.name[cut - 1] == ' ') --cut;
            std::memcpy(tile.label, tile.name, cut);
            tile.label[cut] = '.';
            tile.label[cut + 1] = '\0';
        } else {
            std::memcpy(tile.label, tile.name, len + 1);
        }
        tile.hasIcon = favoriteIconBitmap(*fav, action, tile.icon);
        tile.count = action.count;
    }
    dirty_ = true;
}

void UnlockedView::activateFocus() {
    if (nav_.row() == UnlockedNav::Row::BAR) {
        switch (static_cast<StatusSlot>(nav_.index())) {
            case StatusSlot::USB:     openMenu("core.usb", USB_MENU, std::size(USB_MENU)); return;
            case StatusSlot::BLE:     openMenu("core.bluetooth", BLUETOOTH_MENU, std::size(BLUETOOTH_MENU)); return;
            case StatusSlot::BEACON:  openMenu("core.msg_beacon", BEACON_MENU, std::size(BEACON_MENU)); return;
            case StatusSlot::WIFI:    openMenu("core.wifi_menu", WIFI_MENU, std::size(WIFI_MENU)); return;
            case StatusSlot::BATTERY: openMenu("core.hw_battery", BATTERY_MENU, std::size(BATTERY_MENU)); return;
            case StatusSlot::NONE:    return;
        }
        return;
    }
    const int slot = nav_.favoriteSlot();
    if (slot < 0) {
        if (nav_.index() == TILE_LIGHT) {
            openMenu("core.light", LIGHT_MENU, std::size(LIGHT_MENU));
        } else {
            openMenu("core.alarms", ALARM_MENU, std::size(ALARM_MENU));
        }
        return;
    }
    const Favorite* fav = FavoritesStore::instance().slots().at(static_cast<uint8_t>(slot));
    if (fav && fav->id[0] != '\0' && runMenuAction(fav->id)) return;
    if (onEditFavorite_) onEditFavorite_(static_cast<uint8_t>(slot));
}

void UnlockedView::openMenu(const char* titleKey, const ContextEntry* entries, uint8_t count) {
    ContextMenuItem items[ContextMenuView::MAX_ITEMS];
    uint8_t shown = 0;
    for (uint8_t i = 0; i < count && shown < ContextMenuView::MAX_ITEMS; ++i) {
        if (const MenuAction* action = MenuActionTable::find(entries[i].id)) {
            const char* label = entries[i].labelKey ? tr(entries[i].labelKey) : menuActionLabel(*action);
            items[shown++] = {label, action->run};
        }
    }
    if (shown == 0) return;
    menuTitleKey_ = titleKey;
    menuEntries_ = entries;
    menuIdCount_ = count;
    dirty_ = true;
    showContextMenu(tr(titleKey), items, shown, ContextMenuView::Style::PANEL);
}

void UnlockedView::footerTexts(char* left, size_t leftSize, const char** right) const {
    if (menuTitleKey_) {
        std::snprintf(left, leftSize, "%s", tr(menuTitleKey_));
        *right = tr("core.hint_ok_back_short");
        return;
    }
    *right = tr("core.hint_unlocked_options");
    left[0] = '\0';
    if (nav_.row() == UnlockedNav::Row::BAR) {
        const StatusIcon icons = statusBar_ ? statusBar_->getStatusIcons() : StatusIcon::NONE;
        auto on = [icons](StatusIcon icon) { return (icons & icon) != StatusIcon::NONE; };
        const char* key = nullptr;
        switch (static_cast<StatusSlot>(nav_.index())) {
            case StatusSlot::USB:    key = on(StatusIcon::USB) ? "core.usb_state_on" : "core.usb_state_off"; break;
            case StatusSlot::BLE:    key = on(StatusIcon::BLE) ? "core.bluetooth_on" : "core.bluetooth_off"; break;
            case StatusSlot::BEACON: key = on(StatusIcon::BEACON) ? "core.beacon_state_on" : "core.beacon_state_off"; break;
            case StatusSlot::WIFI:   key = on(StatusIcon::WIFI) ? "core.wifi_state_on" : "core.wifi_state_off"; break;
            case StatusSlot::BATTERY:
                if (on(StatusIcon::NO_BATTERY)) {
                    std::snprintf(left, leftSize, "%s: -", tr("core.hw_battery"));
                } else {
                    std::snprintf(left, leftSize, "%s: %u%%%s", tr("core.hw_battery"),
                                  static_cast<unsigned>(statusBar_ ? statusBar_->getBatteryPercent() : 0),
                                  on(StatusIcon::CHARGING) ? tr("core.hw_charging_suffix") : "");
                }
                return;
            case StatusSlot::NONE: return;
        }
        std::snprintf(left, leftSize, "%s", tr(key));
        return;
    }
    if (nav_.row() == UnlockedNav::Row::MENU) {
        std::snprintf(left, leftSize, "%s", tr("core.main_menu"));
        return;
    }
    const int slot = nav_.favoriteSlot();
    if (slot < 0) {
        if (nav_.index() == TILE_LIGHT) {
            std::snprintf(left, leftSize, "%s: %s", tr("core.light"), tr(lightOn() ? "core.on" : "core.off"));
        } else {
            char time[TIME_LEN];
            nextAlarmText(time);
            std::snprintf(left, leftSize, "%s: %s", tr("core.next_alarm"), time);
        }
        return;
    }
    const FavoriteTile* tile = favorites_ ? &favorites_.get()[slot] : nullptr;
    if (!tile || tile->state == FavoriteTile::State::EMPTY) {
        std::snprintf(left, leftSize, "%s", tr("core.fav_empty"));
        *right = tr("core.hint_unlocked_edit");
        return;
    }
    std::snprintf(left, leftSize, "%s", tile->name);
    *right = tr(tile->state == FavoriteTile::State::RESOLVED ? "core.hint_unlocked_favorite" : "core.hint_unlocked_edit");
}

void UnlockedView::render(bool partial) {
    (void)partial;
    hal::IDisplay* display = hal::getDisplayInstance();
    if (!display) return;
    auto* gfx = static_cast<Gdey029T94*>(display->getNativeHandle());
    if (!gfx) return;
    const uint16_t width = display->getWidth();
    const uint16_t height = display->getHeight();

    gfx->fillScreen(EPD_WHITE);
    gfx->setFont(nullptr);
    gfx->setTextWrap(false);
    if (statusBar_) {
        // The focus stays visible under an open context menu: it names the menu's element.
        const StatusSlot focus = nav_.row() == UnlockedNav::Row::BAR
                                     ? static_cast<StatusSlot>(nav_.index())
                                     : StatusSlot::NONE;
        statusBar_->renderStatusBar(gfx, true, focus);
    }

    char left[FOOTER_LEN];
    const char* right = nullptr;
    footerTexts(left, sizeof(left), &right);

    if (animation_.running() && customFrames_) {
        animation_.draw(gfx, LockImage::SCREEN_X, LockImage::SCREEN_Y);
        drawFooter(gfx, width, height, left, right);
        return;
    }
    if (animation_.running()) {
        animation_.draw(gfx, PADLOCK_X, PADLOCK_Y);
    } else {
        PadlockAnimation::draw(gfx, PADLOCK_X, PADLOCK_Y, PadlockFrame::OPEN);
    }

    drawTextAt(gfx, TEXT_X, TITLE_Y, tr("core.unlocked"), EPD_BLACK, TITLE_TEXT_SIZE);
    char line[LINE_LEN];
    autoLockLine(line, sizeof(line));
    if (usbKeptUnlocked_) {
        char both[2 * LINE_LEN];
        std::snprintf(both, sizeof(both), "%s  %s", line, tr("core.usb_applets_unlocked"));
        drawTextAt(gfx, TEXT_X, LINE_Y, both, EPD_BLACK);
    } else {
        drawTextAt(gfx, TEXT_X, LINE_Y, line, EPD_BLACK);
    }

    drawMenuButton(gfx, nav_.row() == UnlockedNav::Row::MENU);

    // Tiles: light, next alarm, then the favorites.
    const int rowX = (width - (UnlockedNav::TILE_ITEMS * TILE_W + (UnlockedNav::TILE_ITEMS - 1) * TILE_GAP)) / 2;
    auto tileX = [rowX](uint8_t i) { return rowX + i * (TILE_W + TILE_GAP); };
    auto focused = [this](uint8_t i) {
        return nav_.row() == UnlockedNav::Row::TILES && nav_.index() == i;
    };
    drawTile(gfx, tileX(TILE_LIGHT), focused(TILE_LIGHT), iconBitmap(IconId::SUN),
             tr(lightOn() ? "core.on" : "core.off"));
    char time[TIME_LEN];
    nextAlarmText(time);
    drawTile(gfx, tileX(TILE_ALARM), focused(TILE_ALARM), iconBitmap(IconId::ALARM), time);
    for (uint8_t i = 0; i < FAVORITE_TILES; ++i) {
        const uint8_t t = UnlockedNav::FIXED_TILES + i;
        const FavoriteTile* tile = favorites_ ? &favorites_.get()[i] : nullptr;
        if (!tile || tile->state == FavoriteTile::State::EMPTY) {
            drawEmptyTile(gfx, tileX(t), focused(t));
        } else {
            drawTile(gfx, tileX(t), focused(t), tile->hasIcon ? tile->icon : nullptr, tile->label);
            drawCountBubble(gfx, tileX(t) + TILE_W, TILE_Y + BUBBLE_TOP, tile->count, focused(t));
        }
    }

    drawFooter(gfx, width, height, left, right);
}

const char* UnlockedView::getFooterHint() const {
    return tr("core.hint_unlocked_options");
}

#if FEATURE_AGENT_DEBUG
/**
 * \brief Appends an id and a comma separator to a list of ids.
 */
static void appendId(char* out, size_t outSize, const char* id, bool first) {
    const size_t used = strlen(out);
    std::snprintf(out + used, outSize - used, "%s%s", first ? "" : ",", id);
}
#endif

void UnlockedView::describe(IDescribeSink& sink, DescribeDetail detail) const {
    char left[FOOTER_LEN];
    const char* right = nullptr;
    footerTexts(left, sizeof(left), &right);
    const bool batteryFocused = nav_.row() == UnlockedNav::Row::BAR &&
                                static_cast<StatusSlot>(nav_.index()) == StatusSlot::BATTERY;
    // The focused favorite tile reads its count bubble after its name.
    const int slot = menuTitleKey_ || nav_.row() == UnlockedNav::Row::BAR ? -1 : nav_.favoriteSlot();
    const uint16_t count = slot >= 0 && favorites_ ? favorites_.get()[slot].count : 0;
    char countText[FOOTER_LEN] = "";
    if (count > 0) std::snprintf(countText, sizeof(countText), tr("core.a11y_count"), static_cast<unsigned>(count));
    char focus[FOOTER_LEN + LINE_LEN];
    std::snprintf(focus, sizeof(focus), "%s%s%s", left, count > 0 ? ", " : "", countText);
    if (detail == DescribeDetail::FOCUS) {
        // The battery level changes by itself; the focus names only the icon.
        sink.value(batteryFocused ? tr("core.hw_battery") : focus);
        return;
    }
    sink.title(tr("core.unlocked"));
    sink.role(DescribeRole::CUSTOM);
    char line[LINE_LEN];
    autoLockLine(line, sizeof(line));
    char lines[2 * LINE_LEN];
    std::snprintf(lines, sizeof(lines), "%s%s%s", line, usbKeptUnlocked_ ? "\n" : "",
                  usbKeptUnlocked_ ? tr("core.usb_applets_unlocked") : "");
    sink.text(lines);
    sink.value(focus);
#if FEATURE_AGENT_DEBUG
    sink.fieldStr("auto_lock", line);
    sink.flag("usb_unlocked", usbKeptUnlocked_);
    sink.flag("padlock_animating", animation_.running());
    static constexpr const char* ROWS[] = {"bar", "menu", "tiles"};
    sink.fieldStr("focus_row", ROWS[static_cast<uint8_t>(nav_.row())]);
    sink.field("focus_index", nav_.index());
    char ids[IDS_LEN] = {};
    for (uint8_t i = 0; i < FAVORITE_TILES; ++i) {
        const Favorite* fav = FavoritesStore::instance().slots().at(i);
        appendId(ids, sizeof(ids), fav ? fav->id : "", i == 0);
    }
    sink.fieldStr("favorites", ids);
    ids[0] = '\0';
    bool first = true;
    for (uint8_t i = 0; menuTitleKey_ && i < menuIdCount_; ++i) {
        if (!MenuActionTable::find(menuEntries_[i].id)) continue;
        appendId(ids, sizeof(ids), menuEntries_[i].id, first);
        first = false;
    }
    sink.fieldStr("menu", ids);
#endif
    sink.keys(right);
}

} // namespace cdc::ui
