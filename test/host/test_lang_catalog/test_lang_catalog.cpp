/**
 * \file
 * \brief Host unit test for the language catalog (plugin_manager/LanguageCatalog.h):
 *        the default source per firmware version and catalog parsing, with
 *        the optional keyboard map of an entry.
 *        Includes the real implementation.
 */

#include <unity.h>

#if __has_include("cJSON.h")

#include "../../../components/plugin_manager/src/LanguageCatalog.cpp"

#include <string>
#include <vector>

using namespace cdc::plugin_manager::shop;

void setUp(void) {}
void tearDown(void) {}

static const std::string kSource = "https://krim404.github.io/cdc-badge-os/i18n/0.9.2/";
static const std::string kCatalog = kSource + "catalog.json";
static const std::string kHash(64, 'b');

static std::string entry(const char* code, const std::string& extra = "")
{
    return std::string("{\"code\":\"") + code + "\",\"name\":\"Fran\\u00e7ais\",\"file\":\"lang_" + code +
           ".json\",\"size\":41234,\"sha256\":\"" + kHash + "\"" + extra + "}";
}

static bool parse(const std::string& json, std::vector<LanguageEntry>& out)
{
    return parseLanguageCatalog(json.data(), json.size(), kCatalog, out);
}

static void test_default_source_is_the_version_folder(void)
{
    TEST_ASSERT_EQUAL_STRING(kSource.c_str(),
                             languageSource("https://krim404.github.io/cdc-badge-os/i18n/", "0.9.2").c_str());
    TEST_ASSERT_EQUAL_STRING(kSource.c_str(),
                             languageSource("https://krim404.github.io/cdc-badge-os/i18n", "0.9.2").c_str());
    TEST_ASSERT_TRUE(isValidSource(kSource.c_str()));
    TEST_ASSERT_EQUAL_STRING(kCatalog.c_str(), catalogUrl(kSource.c_str()).c_str());
}

static void test_catalog_parses_entries_with_resolved_files(void)
{
    std::vector<LanguageEntry> out;
    TEST_ASSERT_TRUE(parse("{\"languages\":[" + entry("fr") + "]}", out));
    TEST_ASSERT_EQUAL(1, out.size());
    TEST_ASSERT_EQUAL_STRING("fr", out[0].code.c_str());
    TEST_ASSERT_EQUAL_STRING("Fran\xC3\xA7" "ais", out[0].name.c_str());
    TEST_ASSERT_EQUAL_STRING((kSource + "lang_fr.json").c_str(), out[0].file.url.c_str());
    TEST_ASSERT_EQUAL_UINT32(41234, out[0].file.size);
    TEST_ASSERT_EQUAL_HEX8(0xBB, out[0].file.sha256[0]);
    TEST_ASSERT_FALSE(out[0].kbd.present());
}

static void test_keyboard_map_is_optional_per_entry(void)
{
    const std::string map = ",\"kbd\":\"kbd_fr.json\",\"kbd_size\":1780,\"kbd_sha256\":\"" + kHash + "\"";
    const std::string tooLarge = ",\"kbd\":\"kbd_it.json\",\"kbd_size\":" +
                                 std::to_string(cdc::keyboard::kMaxKeyMapBytes + 1) + ",\"kbd_sha256\":\"" + kHash + "\"";
    const std::string noHash = ",\"kbd\":\"kbd_es.json\",\"kbd_size\":1780";
    std::vector<LanguageEntry> out;
    TEST_ASSERT_TRUE(parse("{\"languages\":[" + entry("fr", map) + "," + entry("it", tooLarge) + "," +
                           entry("es", noHash) + "]}", out));
    TEST_ASSERT_EQUAL(3, out.size());
    TEST_ASSERT_EQUAL_STRING((kSource + "kbd_fr.json").c_str(), out[0].kbd.url.c_str());
    TEST_ASSERT_EQUAL_UINT32(1780, out[0].kbd.size);
    TEST_ASSERT_FALSE(out[1].kbd.present());  // dropped, the language stays
    TEST_ASSERT_FALSE(out[2].kbd.present());
}

static void test_missing_name_falls_back_to_the_code(void)
{
    std::vector<LanguageEntry> out;
    const std::string noName = "{\"code\":\"it\",\"file\":\"lang_it.json\",\"size\":5,\"sha256\":\"" + kHash + "\"}";
    TEST_ASSERT_TRUE(parse("{\"languages\":[" + noName + "]}", out));
    TEST_ASSERT_EQUAL(1, out.size());
    TEST_ASSERT_EQUAL_STRING("it", out[0].name.c_str());
}

static void test_catalog_skips_invalid_and_repeated_entries(void)
{
    const std::string tooLarge = "{\"code\":\"pl\",\"file\":\"lang_pl.json\",\"size\":" +
                                 std::to_string(cdc::ui::kMaxLanguageFileBytes + 1) + ",\"sha256\":\"" + kHash + "\"}";
    const std::string noFile = "{\"code\":\"nl\",\"name\":\"Nederlands\"}";
    const std::string plainHttp = "{\"code\":\"sv\",\"file\":\"http://x.org/lang_sv.json\",\"size\":5,\"sha256\":\"" +
                                  kHash + "\"}";
    const std::string parent = "{\"code\":\"da\",\"file\":\"../lang_da.json\",\"size\":5,\"sha256\":\"" + kHash + "\"}";
    std::vector<LanguageEntry> out;
    TEST_ASSERT_TRUE(parse("{\"languages\":[" + entry("en") + "," + entry("de-AT") + "," + entry("X") + "," +
                           tooLarge + "," + noFile + "," + plainHttp + "," + parent + "," + entry("es") + "," +
                           entry("es") + ",42]}",
                           out));
    TEST_ASSERT_EQUAL(1, out.size());
    TEST_ASSERT_EQUAL_STRING("es", out[0].code.c_str());
    TEST_ASSERT_NOT_NULL(findLanguage(out, "es"));
    TEST_ASSERT_NULL(findLanguage(out, "en"));
}

static void test_catalog_without_languages_array_is_invalid(void)
{
    std::vector<LanguageEntry> out;
    TEST_ASSERT_FALSE(parse("{\"plugins\":[]}", out));
    TEST_ASSERT_FALSE(parse("[]", out));
    TEST_ASSERT_FALSE(parse("not json", out));
    TEST_ASSERT_TRUE(parse("{\"languages\":[]}", out));
    TEST_ASSERT_EQUAL(0, out.size());
}

int main(int, char**)
{
    UNITY_BEGIN();
    RUN_TEST(test_default_source_is_the_version_folder);
    RUN_TEST(test_catalog_parses_entries_with_resolved_files);
    RUN_TEST(test_keyboard_map_is_optional_per_entry);
    RUN_TEST(test_missing_name_falls_back_to_the_code);
    RUN_TEST(test_catalog_skips_invalid_and_repeated_entries);
    RUN_TEST(test_catalog_without_languages_array_is_invalid);
    return UNITY_END();
}

#else

void setUp(void) {}
void tearDown(void) {}

static void test_needs_cjson_from_framework_espidf(void)
{
    TEST_IGNORE_MESSAGE("cJSON.h not found: install the framework-espidf package (pio run)");
}

int main(int, char**)
{
    UNITY_BEGIN();
    RUN_TEST(test_needs_cjson_from_framework_espidf);
    return UNITY_END();
}

#endif
