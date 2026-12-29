// Host unit tests for the favorites of the unlocked screen and their parts:
//   - the favorite slots: assign, replace, change icon, move, remove, an id
//     that no longer resolves stays, a stored record loads back and a broken
//     one is refused
//   - the slots in the settings backup: written and read back, and a broken
//     section leaves the slots unchanged
//   - the registry of built-in menu actions finds an id in any table and
//     nothing for an unknown id, and visits every entry of every table once
//   - the built-in icons: names and ids, the picker order and its inverse,
//     empty glyphs, icon_bitmap parsing
//   - the focus of the unlocked screen: 4/6 stop at the row ends, 2/8 switch
//     rows that keep their own focus, the favorite slot of a tile
//   - the plugin counts: set, change, remove, full table, persistence record,
//     and the bubble text ("99+" above 99)
// Run with: pio test -e native

#include <unity.h>

#include "../../../components/cdc_views/src/Icons.cpp"
#include "../../../components/cdc_os_ui/src/MenuActionTable.cpp"
#include "cdc_os_ui/FavoriteSlots.h"
#include "cdc_os_ui/views/UnlockedNav.h"
#include "cdc_views/CountBubble.h"
#include "plugin_manager/PluginCountTable.h"
#if __has_include("cJSON.h")
#include "../../../components/cdc_os_ui/src/FavoritesJson.cpp"
#include "cJSON.h"
#endif

#include <cstring>
#include <string>

using namespace cdc::ui;
using cdc::plugin_manager::PluginCountTable;

namespace {

int g_runs = 0;
void runAction() { ++g_runs; }

const MenuAction kTableA[] = {
    {"bt.power", "core.bluetooth", runAction, IconId::BLUETOOTH},
    {"bt.visible", "core.ble_pairing_menu", runAction},
};
const MenuAction kTableB[] = {
    {"wifi.power", "core.wifi_menu", runAction, IconId::WIFI},
};
MenuActionTable s_tableA(kTableA, 2);
MenuActionTable s_tableB(kTableB, 1);

constexpr char kPluginFav[] = "plugin:snake";
constexpr char kGoneFav[] = "plugin:uninstalled";

} // namespace

void setUp(void) { g_runs = 0; }
void tearDown(void) {}

// --- Favorite slots ----------------------------------------------------------

static void test_slots_start_empty(void) {
    FavoriteSlots slots;
    for (uint8_t i = 0; i < FavoriteSlots::COUNT; ++i) TEST_ASSERT_TRUE(slots.isEmpty(i));
    TEST_ASSERT_TRUE(slots.isEmpty(FavoriteSlots::COUNT));
    TEST_ASSERT_NULL(slots.at(FavoriteSlots::COUNT));
}

static void test_assign_and_replace(void) {
    FavoriteSlots slots;
    TEST_ASSERT_TRUE(slots.assign(1, "bt.power", IconId::NONE));
    TEST_ASSERT_EQUAL_STRING("bt.power", slots.at(1)->id);
    TEST_ASSERT_TRUE(slots.assign(1, kPluginFav, IconId::STAR));
    TEST_ASSERT_EQUAL_STRING(kPluginFav, slots.at(1)->id);
    TEST_ASSERT_EQUAL_UINT16(static_cast<uint16_t>(IconId::STAR), static_cast<uint16_t>(slots.at(1)->icon));
    TEST_ASSERT_TRUE(slots.assign(2, "x", glyphIcon(0x03)));
}

static void test_assign_refuses_bad_input(void) {
    FavoriteSlots slots;
    TEST_ASSERT_FALSE(slots.assign(FavoriteSlots::COUNT, "bt.power", IconId::NONE));
    TEST_ASSERT_FALSE(slots.assign(0, "", IconId::NONE));
    TEST_ASSERT_FALSE(slots.assign(0, nullptr, IconId::NONE));
    TEST_ASSERT_FALSE(slots.assign(0, std::string(MENU_ID_MAX + 1, 'a').c_str(), IconId::NONE));
    TEST_ASSERT_TRUE(slots.assign(0, std::string(MENU_ID_MAX, 'a').c_str(), IconId::NONE));
    TEST_ASSERT_FALSE(slots.assign(1, "bt.power", glyphIcon(' ')));
    TEST_ASSERT_FALSE(slots.assign(1, "bt.power", static_cast<IconId>(0x1FF)));
    TEST_ASSERT_TRUE(slots.isEmpty(1));
}

static void test_set_icon_needs_a_filled_slot(void) {
    FavoriteSlots slots;
    TEST_ASSERT_FALSE(slots.setIcon(0, IconId::SUN));
    TEST_ASSERT_TRUE(slots.assign(0, "bt.power", IconId::NONE));
    TEST_ASSERT_TRUE(slots.setIcon(0, IconId::SUN));
    TEST_ASSERT_EQUAL_UINT16(static_cast<uint16_t>(IconId::SUN), static_cast<uint16_t>(slots.at(0)->icon));
}

static void test_move_swaps_with_neighbor(void) {
    FavoriteSlots slots;
    TEST_ASSERT_TRUE(slots.assign(0, "a", IconId::NONE));
    TEST_ASSERT_TRUE(slots.assign(1, "b", IconId::NONE));
    TEST_ASSERT_TRUE(slots.move(0, 1));
    TEST_ASSERT_EQUAL_STRING("b", slots.at(0)->id);
    TEST_ASSERT_EQUAL_STRING("a", slots.at(1)->id);
    // Into an empty slot: the favorite moves, its old slot empties.
    TEST_ASSERT_TRUE(slots.move(1, 1));
    TEST_ASSERT_TRUE(slots.isEmpty(1));
    TEST_ASSERT_EQUAL_STRING("a", slots.at(2)->id);
    // Edges, empty slots and other steps do nothing.
    TEST_ASSERT_FALSE(slots.move(0, -1));
    TEST_ASSERT_TRUE(slots.assign(3, "d", IconId::NONE));
    TEST_ASSERT_FALSE(slots.move(3, 1));
    TEST_ASSERT_FALSE(slots.move(1, 1));
    TEST_ASSERT_FALSE(slots.move(2, 2));
}

static void test_remove_empties_a_slot(void) {
    FavoriteSlots slots;
    TEST_ASSERT_TRUE(slots.assign(2, "bt.power", IconId::SUN));
    TEST_ASSERT_TRUE(slots.remove(2));
    TEST_ASSERT_TRUE(slots.isEmpty(2));
    TEST_ASSERT_FALSE(slots.remove(FavoriteSlots::COUNT));
}

static void test_unresolved_id_stays_in_its_slot(void) {
    FavoriteSlots slots;
    TEST_ASSERT_TRUE(slots.assign(0, kGoneFav, IconId::NONE));
    TEST_ASSERT_NULL(MenuActionTable::find(kGoneFav));
    TEST_ASSERT_EQUAL_STRING(kGoneFav, slots.at(0)->id);
    FavoriteSlots loaded;
    TEST_ASSERT_TRUE(loaded.load(slots.record(), FavoriteSlots::RECORD_BYTES));
    TEST_ASSERT_EQUAL_STRING(kGoneFav, loaded.at(0)->id);
}

static void test_record_round_trip_and_refusal(void) {
    FavoriteSlots slots;
    TEST_ASSERT_TRUE(slots.assign(0, "bt.power", IconId::NONE));
    TEST_ASSERT_TRUE(slots.assign(3, kPluginFav, glyphIcon(0x0E)));
    FavoriteSlots loaded;
    TEST_ASSERT_TRUE(loaded.load(slots.record(), FavoriteSlots::RECORD_BYTES));
    TEST_ASSERT_EQUAL_STRING("bt.power", loaded.at(0)->id);
    TEST_ASSERT_EQUAL_UINT16(0x0E, static_cast<uint16_t>(loaded.at(3)->icon));
    TEST_ASSERT_TRUE(loaded.isEmpty(1));

    Favorite broken[FavoriteSlots::COUNT] = {};
    std::memcpy(broken, slots.record(), FavoriteSlots::RECORD_BYTES);
    std::memset(broken[1].id, 'x', sizeof(broken[1].id));  // no NUL
    FavoriteSlots refused;
    TEST_ASSERT_FALSE(refused.load(broken, sizeof(broken)));
    TEST_ASSERT_TRUE(refused.isEmpty(0));
    std::memcpy(broken, slots.record(), FavoriteSlots::RECORD_BYTES);
    broken[0].icon = glyphIcon(0xFF);
    TEST_ASSERT_FALSE(refused.load(broken, sizeof(broken)));
    TEST_ASSERT_FALSE(refused.load(slots.record(), FavoriteSlots::RECORD_BYTES - 1));
}

#if __has_include("cJSON.h")
static void test_slots_round_trip_through_the_backup(void) {
    FavoriteSlots slots;
    TEST_ASSERT_TRUE(slots.assign(0, "bt.power", IconId::NONE));
    TEST_ASSERT_TRUE(slots.assign(2, kPluginFav, glyphIcon(0x03)));
    cJSON* array = cJSON_CreateArray();
    TEST_ASSERT_TRUE(favoritesToJson(slots, array));
    char* text = cJSON_PrintUnformatted(array);
    TEST_ASSERT_EQUAL_STRING("[{\"id\":\"bt.power\"},{},{\"id\":\"plugin:snake\",\"icon\":\"glyph:03\"},{}]", text);
    cJSON_free(text);

    FavoriteSlots back;
    TEST_ASSERT_TRUE(back.assign(1, "wifi.power", IconId::WIFI));
    TEST_ASSERT_TRUE(favoritesFromJson(array, back));
    TEST_ASSERT_EQUAL_STRING("bt.power", back.at(0)->id);
    TEST_ASSERT_TRUE(back.at(0)->icon == IconId::NONE);
    TEST_ASSERT_TRUE(back.isEmpty(1));
    TEST_ASSERT_EQUAL_STRING(kPluginFav, back.at(2)->id);
    TEST_ASSERT_TRUE(back.at(2)->icon == glyphIcon(0x03));
    TEST_ASSERT_TRUE(back.isEmpty(3));
    cJSON_Delete(array);
}

static void test_broken_backup_section_leaves_the_slots(void) {
    const char* broken[] = {
        "[{},{},{}]",                                   // three slots
        "[{},{},{},{},{}]",                             // five slots
        "[{\"icon\":\"sun\"},{},{},{}]",                // icon without id
        "[{\"id\":\"\"},{},{},{}]",                     // empty id
        "[{\"id\":\"bt.power\",\"icon\":\"nope\"},{},{},{}]",  // unknown icon
        "[{\"id\":7},{},{},{}]",                        // id not a string
        "[1,{},{},{}]",                                 // slot not an object
        "{}",                                           // not a list
    };
    for (const char* json : broken) {
        FavoriteSlots slots;
        TEST_ASSERT_TRUE(slots.assign(3, "bt.power", IconId::SUN));
        cJSON* array = cJSON_Parse(json);
        TEST_ASSERT_NOT_NULL(array);
        TEST_ASSERT_FALSE_MESSAGE(favoritesFromJson(array, slots), json);
        TEST_ASSERT_EQUAL_STRING("bt.power", slots.at(3)->id);
        TEST_ASSERT_TRUE(slots.at(3)->icon == IconId::SUN);
        cJSON_Delete(array);
    }
}
#endif

// --- Menu action registry ----------------------------------------------------

static void test_registry_finds_ids_in_every_table(void) {
    const MenuAction* a = MenuActionTable::find("bt.visible");
    TEST_ASSERT_NOT_NULL(a);
    TEST_ASSERT_EQUAL_STRING("core.ble_pairing_menu", a->labelKey);
    const MenuAction* w = MenuActionTable::find("wifi.power");
    TEST_ASSERT_NOT_NULL(w);
    w->run();
    TEST_ASSERT_EQUAL_INT(1, g_runs);
    TEST_ASSERT_NULL(MenuActionTable::find("bt.connect"));
    TEST_ASSERT_NULL(MenuActionTable::find(nullptr));
}

static void test_registry_visits_every_entry_once(void) {
    std::string seen;
    MenuActionTable::forEach(
        [](const MenuAction& action, void* context) {
            *static_cast<std::string*>(context) += std::string(action.id) + ";";
        },
        &seen);
    // Tables register at the head of the list: the last one is visited first.
    TEST_ASSERT_EQUAL_STRING("wifi.power;bt.power;bt.visible;", seen.c_str());
}

// --- Icons -------------------------------------------------------------------

static void test_icon_names_and_ids(void) {
    TEST_ASSERT_EQUAL_UINT16(ICON_BITMAP_BASE, static_cast<uint16_t>(IconId::SUN));
    TEST_ASSERT_EQUAL_UINT16(static_cast<uint16_t>(IconId::SUN), static_cast<uint16_t>(iconByName("sun")));
    TEST_ASSERT_EQUAL_UINT16(static_cast<uint16_t>(IconId::PLUGIN), static_cast<uint16_t>(iconByName("plugin")));
    TEST_ASSERT_EQUAL_UINT16(0x03, static_cast<uint16_t>(iconByName("glyph:03")));
    TEST_ASSERT_EQUAL_UINT16(0xAB, static_cast<uint16_t>(iconByName("glyph:ab")));
    TEST_ASSERT_EQUAL_UINT16(0, static_cast<uint16_t>(iconByName("glyph:20")));
    TEST_ASSERT_EQUAL_UINT16(0, static_cast<uint16_t>(iconByName("glyph:FF")));
    TEST_ASSERT_EQUAL_UINT16(0, static_cast<uint16_t>(iconByName("glyph:00")));
    TEST_ASSERT_EQUAL_UINT16(0, static_cast<uint16_t>(iconByName("glyph:3")));
    TEST_ASSERT_EQUAL_UINT16(0, static_cast<uint16_t>(iconByName("ha")));
    char name[ICON_NAME_LEN];
    TEST_ASSERT_TRUE(iconName(glyphIcon(0x0E), name, sizeof(name)));
    TEST_ASSERT_EQUAL_STRING("glyph:0E", name);
    TEST_ASSERT_TRUE(iconName(IconId::BLUETOOTH, name, sizeof(name)));
    TEST_ASSERT_EQUAL_STRING("bluetooth", name);
    TEST_ASSERT_FALSE(iconName(IconId::NONE, name, sizeof(name)));
    TEST_ASSERT_EQUAL_STRING("", name);
    TEST_ASSERT_NOT_NULL(iconBitmap(IconId::STAR));
    TEST_ASSERT_NULL(iconBitmap(glyphIcon(0x03)));
}

static void test_picker_order_bitmaps_then_glyphs(void) {
    const uint16_t n = iconPickerCount();
    TEST_ASSERT_EQUAL_UINT16(ICON_BITMAP_COUNT + 253, n);
    TEST_ASSERT_EQUAL_UINT16(static_cast<uint16_t>(IconId::SUN), static_cast<uint16_t>(iconPickerAt(0)));
    TEST_ASSERT_EQUAL_UINT16(0x01, static_cast<uint16_t>(iconPickerAt(ICON_BITMAP_COUNT)));
    TEST_ASSERT_EQUAL_UINT16(0xFE, static_cast<uint16_t>(iconPickerAt(n - 1)));
    TEST_ASSERT_EQUAL_UINT16(0, static_cast<uint16_t>(iconPickerAt(n)));
    for (uint16_t i = 0; i < n; ++i) {
        const IconId id = iconPickerAt(i);
        TEST_ASSERT_TRUE(iconValid(id));
        TEST_ASSERT_NOT_EQUAL(0x20, static_cast<uint16_t>(id));
        TEST_ASSERT_EQUAL_UINT16(i, iconPickerIndex(id));
    }
}

static void test_icon_bitmap_parsing(void) {
    uint8_t out[ICON_BYTES] = {};
    std::string hex(ICON_HEX_LEN, '0');
    hex[0] = 'a';
    hex[1] = 'B';
    TEST_ASSERT_TRUE(parseIconBitmap(hex.data(), hex.size(), out));
    TEST_ASSERT_EQUAL_HEX8(0xAB, out[0]);
    hex[5] = 'x';
    out[0] = 0;
    TEST_ASSERT_FALSE(parseIconBitmap(hex.data(), hex.size(), out));
    TEST_ASSERT_EQUAL_HEX8(0, out[0]);
    TEST_ASSERT_FALSE(parseIconBitmap(hex.data(), hex.size() - 1, out));
}

// --- Unlocked screen focus ---------------------------------------------------

static void test_focus_moves_within_rows_and_between(void) {
    UnlockedNav nav;
    TEST_ASSERT_TRUE(nav.row() == UnlockedNav::Row::MENU);
    TEST_ASSERT_TRUE(nav.key(KEY_RIGHT));
    TEST_ASSERT_TRUE(nav.row() == UnlockedNav::Row::MENU);
    TEST_ASSERT_EQUAL_UINT8(0, nav.index());
    TEST_ASSERT_EQUAL_INT(-1, nav.favoriteSlot());
    TEST_ASSERT_TRUE(nav.key(KEY_DOWN));
    TEST_ASSERT_TRUE(nav.row() == UnlockedNav::Row::TILES);
    TEST_ASSERT_TRUE(nav.key(KEY_LEFT));
    TEST_ASSERT_EQUAL_UINT8(0, nav.index());
    for (int i = 0; i < 10; ++i) nav.key(KEY_RIGHT);
    TEST_ASSERT_EQUAL_UINT8(UnlockedNav::TILE_ITEMS - 1, nav.index());
    TEST_ASSERT_EQUAL_INT(UnlockedNav::TILE_ITEMS - 1 - UnlockedNav::FIXED_TILES, nav.favoriteSlot());
    TEST_ASSERT_TRUE(nav.key(KEY_UP));
    TEST_ASSERT_TRUE(nav.row() == UnlockedNav::Row::MENU);
    TEST_ASSERT_TRUE(nav.key(KEY_UP));
    TEST_ASSERT_TRUE(nav.key(KEY_UP));
    TEST_ASSERT_TRUE(nav.row() == UnlockedNav::Row::BAR);
    TEST_ASSERT_EQUAL_UINT8(0, nav.index());
    TEST_ASSERT_EQUAL_INT(-1, nav.favoriteSlot());
    for (int i = 0; i < 10; ++i) nav.key(KEY_RIGHT);
    TEST_ASSERT_EQUAL_UINT8(UnlockedNav::BAR_ITEMS - 1, nav.index());
    nav.key(KEY_DOWN);
    TEST_ASSERT_TRUE(nav.key(KEY_DOWN));
    TEST_ASSERT_EQUAL_UINT8(UnlockedNav::TILE_ITEMS - 1, nav.index());
    TEST_ASSERT_FALSE(nav.key(KEY_SELECT));
    TEST_ASSERT_FALSE(nav.key(KEY_YES));
    nav.home();
    TEST_ASSERT_TRUE(nav.row() == UnlockedNav::Row::MENU);
    nav.key(KEY_DOWN);
    TEST_ASSERT_EQUAL_UINT8(UnlockedNav::TILE_ITEMS - 1, nav.index());
}

static void test_fixed_tiles_have_no_favorite_slot(void) {
    UnlockedNav nav;
    nav.key(KEY_DOWN);
    TEST_ASSERT_EQUAL_INT(-1, nav.favoriteSlot());
    nav.key(KEY_RIGHT);
    TEST_ASSERT_EQUAL_INT(-1, nav.favoriteSlot());
    nav.key(KEY_RIGHT);
    TEST_ASSERT_EQUAL_INT(0, nav.favoriteSlot());
}

// --- Plugin counts -----------------------------------------------------------

static void test_counts_set_change_remove(void) {
    PluginCountTable t;
    TEST_ASSERT_EQUAL_UINT16(0, t.get("snake"));
    TEST_ASSERT_TRUE(t.set("snake", 3));
    TEST_ASSERT_FALSE(t.set("snake", 3));  // no change, no write
    TEST_ASSERT_TRUE(t.set("snake", 4));
    TEST_ASSERT_EQUAL_UINT16(4, t.get("snake"));
    TEST_ASSERT_TRUE(t.set("snake", 0));
    TEST_ASSERT_EQUAL_UINT16(0, t.get("snake"));
    TEST_ASSERT_FALSE(t.set("snake", 0));
    TEST_ASSERT_FALSE(t.set("Bad-Id", 1));
}

static void test_counts_table_full(void) {
    PluginCountTable t;
    for (uint8_t i = 0; i < PluginCountTable::CAPACITY; ++i) {
        const std::string id = "p" + std::to_string(i);
        TEST_ASSERT_TRUE(t.set(id.c_str(), 1));
    }
    TEST_ASSERT_FALSE(t.set("extra", 1));
    TEST_ASSERT_TRUE(t.set("p3", 0));
    TEST_ASSERT_TRUE(t.set("extra", 2));
    TEST_ASSERT_EQUAL_UINT16(2, t.get("extra"));
}

static void test_counts_persist_and_refuse_broken_records(void) {
    PluginCountTable t;
    TEST_ASSERT_TRUE(t.set("mini_messenger", 7));
    PluginCountTable loaded;
    TEST_ASSERT_TRUE(loaded.load(t.record(), PluginCountTable::RECORD_BYTES));
    TEST_ASSERT_EQUAL_UINT16(7, loaded.get("mini_messenger"));
    cdc::plugin_manager::PluginCountEntry broken[PluginCountTable::CAPACITY];
    std::memcpy(broken, t.record(), PluginCountTable::RECORD_BYTES);
    broken[0].count = 0;  // a stored entry has a count
    PluginCountTable refused;
    TEST_ASSERT_FALSE(refused.load(broken, sizeof(broken)));
    TEST_ASSERT_FALSE(refused.load(t.record(), PluginCountTable::RECORD_BYTES - 1));
}

static void test_count_bubble_text(void) {
    char text[COUNT_TEXT_LEN];
    formatCount(0, text);
    TEST_ASSERT_EQUAL_STRING("", text);
    formatCount(7, text);
    TEST_ASSERT_EQUAL_STRING("7", text);
    formatCount(99, text);
    TEST_ASSERT_EQUAL_STRING("99", text);
    formatCount(100, text);
    TEST_ASSERT_EQUAL_STRING("99+", text);
    formatCount(UINT16_MAX, text);
    TEST_ASSERT_EQUAL_STRING("99+", text);
}

int main(int, char**) {
    UNITY_BEGIN();
    RUN_TEST(test_slots_start_empty);
#if __has_include("cJSON.h")
    RUN_TEST(test_slots_round_trip_through_the_backup);
    RUN_TEST(test_broken_backup_section_leaves_the_slots);
#endif
    RUN_TEST(test_assign_and_replace);
    RUN_TEST(test_assign_refuses_bad_input);
    RUN_TEST(test_set_icon_needs_a_filled_slot);
    RUN_TEST(test_move_swaps_with_neighbor);
    RUN_TEST(test_remove_empties_a_slot);
    RUN_TEST(test_unresolved_id_stays_in_its_slot);
    RUN_TEST(test_record_round_trip_and_refusal);
    RUN_TEST(test_registry_finds_ids_in_every_table);
    RUN_TEST(test_registry_visits_every_entry_once);
    RUN_TEST(test_icon_names_and_ids);
    RUN_TEST(test_picker_order_bitmaps_then_glyphs);
    RUN_TEST(test_icon_bitmap_parsing);
    RUN_TEST(test_focus_moves_within_rows_and_between);
    RUN_TEST(test_fixed_tiles_have_no_favorite_slot);
    RUN_TEST(test_counts_set_change_remove);
    RUN_TEST(test_counts_table_full);
    RUN_TEST(test_counts_persist_and_refuse_broken_records);
    RUN_TEST(test_count_bubble_text);
    return UNITY_END();
}
