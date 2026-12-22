/**
 * \file
 * \brief Host unit test for the per-key fallback of I18n and the keyboard
 *        layout settings built on its languages.
 *
 * Compiles components/cdc_ui/src/I18n.cpp and LayoutSetting.cpp with
 * ESP-IDF's cJSON and small stand-ins for the compiled-in German language
 * file and keyboard map (lang_de_embed.c). There is no overlay directory on
 * the host and NVS never opens, so only compiled-in tables and maps take part
 * and no changed choice is stored.
 * Contract: a key is taken from the compiled-in table of the active language
 * only; every other language, with or without a table of its own, falls back
 * to the English text per key, never to the compiled-in German. A
 * translation whose printf conversions differ from the English text is
 * dropped, also when its English table registers after the load.
 * Layouts: on Automatic both settings use the map of the UI language, one
 * parsed copy shared, and the host map is the map the keyboards type with;
 * without a map of the UI language they use US. A choice of a map the badge
 * lacks is refused.
 */

#include <unity.h>

#if __has_include("cJSON.h")

#define APP_VERSION "0.0.0"

#include "../../../components/cdc_core/src/Cp437.cpp"
#include "../../../components/cdc_ui/src/I18n.cpp"
#include "../../../components/cdc_keyboard/src/KeyMap.cpp"
#include "../../../components/cdc_keyboard/src/KeyboardLayout.cpp"
// I18n.cpp and LayoutSetting.cpp both define a TAG in cdc::ui.
#define TAG kLayoutSettingTag
#include "../../../components/cdc_ui/src/LayoutSetting.cpp"
#undef TAG

extern "C" void log_write(log_level_t, const char*, const char*, ...) {}

using cdc::ui::I18n;
using cdc::ui::I18nEntry;
using cdc::ui::LayoutSetting;

static const I18nEntry kTestEnglish[] = {{"test.only_en", "Only EN"}};
static const I18nEntry kLateEnglish[] = {{"test.late", "%u late"}};

void setUp(void) {}
void tearDown(void) {}

static void test_german_uses_its_compiled_in_table(void) {
    I18n& i = I18n::instance();
    TEST_ASSERT_TRUE(i.setLanguageCode("de"));
    TEST_ASSERT_EQUAL_STRING("Einstellungen", i.tr("core.settings"));
    TEST_ASSERT_EQUAL_STRING("Hauptmen\x81", i.tr("core.main_menu"));
    TEST_ASSERT_EQUAL_STRING("Only EN", i.tr("test.only_en"));
}

static void test_compiled_in_language_listed_without_overlay_directory(void) {
    const auto& langs = I18n::instance().availableOverlayLanguages();
    TEST_ASSERT_EQUAL(1, langs.size());
    TEST_ASSERT_EQUAL_STRING("de", langs[0].code.c_str());
    TEST_ASSERT_EQUAL_STRING("Deutsch", langs[0].name.c_str());
}

static void test_other_language_falls_back_to_english(void) {
    I18n& i = I18n::instance();
    TEST_ASSERT_TRUE(i.setLanguageCode("fr"));
    TEST_ASSERT_FALSE(i.loadOverlay());
    TEST_ASSERT_EQUAL_STRING("Settings", i.tr("core.settings"));
    TEST_ASSERT_EQUAL_STRING("Main Menu", i.tr("core.main_menu"));
    TEST_ASSERT_EQUAL_STRING("Only EN", i.tr("test.only_en"));
}

static void test_english_ignores_compiled_in_tables(void) {
    I18n& i = I18n::instance();
    TEST_ASSERT_TRUE(i.setLanguageCode("en"));
    TEST_ASSERT_TRUE(i.loadOverlay());
    TEST_ASSERT_EQUAL_STRING("Settings", i.tr("core.settings"));
    TEST_ASSERT_EQUAL_STRING("?test.absent", i.tr("test.absent"));
}

static void test_translation_with_other_conversions_falls_back(void) {
    I18n& i = I18n::instance();
    TEST_ASSERT_TRUE(i.setLanguageCode("de"));
    TEST_ASSERT_EQUAL_STRING("Day %u", i.tr("core.a11y_day"));
    TEST_ASSERT_EQUAL_STRING("Monat %u", i.tr("core.a11y_month"));
    TEST_ASSERT_EQUAL_STRING("%s sp\x84t", i.tr("test.late"));
    i.registerEnglishTable(kLateEnglish, 1);
    TEST_ASSERT_EQUAL_STRING("%u late", i.tr("test.late"));
}

static void test_automatic_layouts_share_the_map_of_the_ui_language(void) {
    I18n& i = I18n::instance();
    TEST_ASSERT_TRUE(i.setLanguageCode("de"));
    LayoutSetting::applyAll();
    LayoutSetting& host = LayoutSetting::host();
    LayoutSetting& external = LayoutSetting::external();
    TEST_ASSERT_EQUAL_STRING(LayoutSetting::AUTO, host.state().choice.c_str());
    TEST_ASSERT_EQUAL_STRING("de", host.state().effective.c_str());
    TEST_ASSERT_NOT_NULL(host.map().get());
    TEST_ASSERT_TRUE(host.map() == external.map());
    TEST_ASSERT_TRUE(host.map() == cdc::keyboard::hostKeyMap().get());
    TEST_ASSERT_EQUAL_STRING("Automatic (DE)", host.label().c_str());
    TEST_ASSERT_EQUAL_STRING("Typed (layout DE)", cdc::ui::typedMessage().c_str());

    const auto maps = LayoutSetting::available();
    TEST_ASSERT_EQUAL(1, maps.size());
    TEST_ASSERT_EQUAL_STRING("de", maps[0].code.c_str());
    TEST_ASSERT_EQUAL_STRING("German", maps[0].name.c_str());
    TEST_ASSERT_TRUE(LayoutSetting::isBuiltin("de"));
    TEST_ASSERT_FALSE(LayoutSetting::isBuiltin("fr"));

    TEST_ASSERT_TRUE(i.setLanguageCode("fr"));
    LayoutSetting::applyAll();
    TEST_ASSERT_EQUAL_STRING(LayoutSetting::US, host.state().effective.c_str());
    TEST_ASSERT_NULL(host.map().get());
    TEST_ASSERT_NULL(cdc::keyboard::hostKeyMap().get().get());
    TEST_ASSERT_EQUAL_STRING("Typed (layout US)", cdc::ui::typedMessage().c_str());
}

static void test_layout_choice_needs_a_map(void) {
    LayoutSetting& host = LayoutSetting::host();
    TEST_ASSERT_FALSE(host.select("fr"));
    TEST_ASSERT_FALSE(host.select("x"));
    TEST_ASSERT_TRUE(host.select("AUTO"));
    TEST_ASSERT_EQUAL_STRING(LayoutSetting::AUTO, host.choice().c_str());
}

int main(int, char**) {
    I18n& i = I18n::instance();
    i.init();
    i.registerEnglishTable(kTestEnglish, 1);
    i.loadOverlay();  // lists the compiled-in languages
    UNITY_BEGIN();
    RUN_TEST(test_compiled_in_language_listed_without_overlay_directory);
    RUN_TEST(test_german_uses_its_compiled_in_table);
    RUN_TEST(test_other_language_falls_back_to_english);
    RUN_TEST(test_english_ignores_compiled_in_tables);
    RUN_TEST(test_translation_with_other_conversions_falls_back);
    RUN_TEST(test_automatic_layouts_share_the_map_of_the_ui_language);
    RUN_TEST(test_layout_choice_needs_a_map);
    return UNITY_END();
}

#else

void setUp(void) {}
void tearDown(void) {}

static void test_needs_cjson_from_framework_espidf(void) {
    TEST_IGNORE_MESSAGE("cJSON.h not found: install the framework-espidf package (pio run)");
}

int main(int, char**) {
    UNITY_BEGIN();
    RUN_TEST(test_needs_cjson_from_framework_espidf);
    return UNITY_END();
}

#endif
