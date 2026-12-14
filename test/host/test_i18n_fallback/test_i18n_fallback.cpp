/**
 * \file
 * \brief Host unit test for the per-key fallback of I18n.
 *
 * Compiles components/cdc_ui/src/I18n.cpp with ESP-IDF's cJSON and a small
 * stand-in for the compiled-in German file (lang_de_embed.c). There is no
 * overlay directory on the host, so only compiled-in tables take part.
 * Contract: a key is taken from the compiled-in table of the active language
 * only; every other language, with or without a table of its own, falls back
 * to the English text per key, never to the compiled-in German.
 */

#include <unity.h>

#if __has_include("cJSON.h")

#define APP_VERSION "0.0.0"

#include "../../../components/cdc_core/src/Cp437.cpp"
#include "../../../components/cdc_ui/src/I18n.cpp"

extern "C" void log_write(log_level_t, const char*, const char*, ...) {}

using cdc::ui::I18n;
using cdc::ui::I18nEntry;

static const I18nEntry kTestEnglish[] = {{"test.only_en", "Only EN"}};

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
