/**
 * \file
 * \brief Host unit test for the plugin shop catalog (plugin_manager/ShopCatalog.h):
 *        shop source checks and the catalog URL, file URL resolution, catalog
 *        parsing with the host API level, install state by version, and the size and digest check of
 *        a downloaded file. Includes the real implementation.
 */

#include <unity.h>

#if __has_include("cJSON.h")

#include "../../../components/plugin_manager/src/ShopCatalog.cpp"
#include "../fakes/CryptoFake.h"

#include <string>
#include <vector>

using namespace cdc::plugin_manager::shop;

void setUp(void) {}
void tearDown(void) {}

static const std::string kBase = "https://krim404.github.io/cdc-badge-plugins/";
static const std::string kCatalog = kBase + "catalog.json";
static const std::string kHash(64, 'a');

/// SHA-256 of \p data.
static std::array<uint8_t, kSha256Bytes> digestOf(const std::string& data)
{
    std::array<uint8_t, kSha256Bytes> out{};
    TEST_ASSERT_TRUE(cdc::crypto::sha256(data.data(), data.size(), out.data()));
    return out;
}

/// JSON fields of file `kind` with the given URL.
static std::string fileFields(const char* kind, const std::string& url)
{
    return std::string(",\"") + kind + "_url\":\"" + url + "\",\"" + kind + "_sha256\":\"" + kHash +
           "\",\"" + kind + "_size\":12";
}

static std::string entry(const char* id, const std::string& extra = "", const char* apiLevel = "0.10")
{
    const std::string level = apiLevel ? std::string(",\"host_api_level_min\":\"") + apiLevel + "\"" : "";
    return std::string("{\"id\":\"") + id + "\",\"version\":\"1.2.0\",\"name\":\"Name\",\"description\":\"Desc\"" + level +
           fileFields("meta", std::string("./dist/") + id + ".meta.json") +
           fileFields("wasm", std::string("./dist/") + id + ".wasm") + extra + "}";
}

static bool parse(const std::string& json, std::vector<CatalogEntry>& out)
{
    return parseCatalog(json.data(), json.size(), kCatalog, out);
}

static void test_source_must_be_an_https_url(void)
{
    TEST_ASSERT_TRUE(isValidSource(kBase.c_str()));
    TEST_ASSERT_TRUE(isValidSource("https://shop.example.org"));
    TEST_ASSERT_FALSE(isValidSource("http://shop.example.org/"));
    TEST_ASSERT_FALSE(isValidSource("krim404/cdc-badge-plugins"));
    TEST_ASSERT_FALSE(isValidSource("https://"));
    TEST_ASSERT_FALSE(isValidSource("https:///path/"));
    TEST_ASSERT_FALSE(isValidSource("https://host/a b/"));
    TEST_ASSERT_FALSE(isValidSource("https://host/?x=1"));
    TEST_ASSERT_FALSE(isValidSource("https://host/../x/"));
    TEST_ASSERT_FALSE(isValidSource(("https://" + std::string(kSourceMaxLen, 'a')).c_str()));
}

static void test_catalog_url_is_catalog_json_in_the_source_folder(void)
{
    TEST_ASSERT_EQUAL_STRING(kCatalog.c_str(), catalogUrl(kBase.c_str()).c_str());
    TEST_ASSERT_EQUAL_STRING("https://shop.example.org/catalog.json",
                             catalogUrl("https://shop.example.org").c_str());
    TEST_ASSERT_TRUE(catalogUrl("http://shop.example.org/").empty());
}

static void test_file_urls_resolve_against_the_catalog(void)
{
    std::string out;
    TEST_ASSERT_TRUE(resolveUrl(kCatalog, "./dist/matrix.wasm", out));
    TEST_ASSERT_EQUAL_STRING((kBase + "dist/matrix.wasm").c_str(), out.c_str());
    TEST_ASSERT_TRUE(resolveUrl(kCatalog, "dist/matrix.wasm", out));
    TEST_ASSERT_EQUAL_STRING((kBase + "dist/matrix.wasm").c_str(), out.c_str());
    TEST_ASSERT_TRUE(resolveUrl(kCatalog, "/other/x.wasm", out));
    TEST_ASSERT_EQUAL_STRING("https://krim404.github.io/other/x.wasm", out.c_str());
    TEST_ASSERT_TRUE(resolveUrl(kCatalog, "https://github.com/o/r/releases/download/v1/x.wasm", out));
    TEST_ASSERT_EQUAL_STRING("https://github.com/o/r/releases/download/v1/x.wasm", out.c_str());
}

static void test_file_urls_refuse_other_schemes_and_parent_paths(void)
{
    std::string out;
    TEST_ASSERT_FALSE(resolveUrl(kCatalog, "http://krim404.github.io/x.wasm", out));
    TEST_ASSERT_FALSE(resolveUrl(kCatalog, "ftp:x.wasm", out));
    TEST_ASSERT_FALSE(resolveUrl(kCatalog, "//evil.example/x.wasm", out));
    TEST_ASSERT_FALSE(resolveUrl(kCatalog, "../x.wasm", out));
    TEST_ASSERT_FALSE(resolveUrl(kCatalog, "dist/a b.wasm", out));
    TEST_ASSERT_FALSE(resolveUrl("http://krim404.github.io/catalog.json", "x.wasm", out));
}

static void test_catalog_parses_entries_with_resolved_files(void)
{
    std::vector<CatalogEntry> out;
    const std::string json = "{\"catalog_version\":1,\"plugins\":[" +
                             entry("matrix", fileFields("lang", "./dist/matrix.lang.json")) + "," +
                             entry("snake") + "]}";
    TEST_ASSERT_TRUE(parse(json, out));
    TEST_ASSERT_EQUAL_UINT(2, out.size());
    const CatalogEntry* m = findEntry(out, "matrix");
    TEST_ASSERT_NOT_NULL(m);
    TEST_ASSERT_EQUAL_STRING("1.2.0", m->version.c_str());
    TEST_ASSERT_EQUAL_STRING("Desc", m->description.c_str());
    TEST_ASSERT_EQUAL_UINT16(0, m->apiLevel.major);
    TEST_ASSERT_EQUAL_UINT16(10, m->apiLevel.minor);
    TEST_ASSERT_EQUAL_UINT16(0, m->apiLevel.patch);
    TEST_ASSERT_EQUAL_STRING((kBase + "dist/matrix.wasm").c_str(), m->file(FileKind::Wasm).url.c_str());
    TEST_ASSERT_TRUE(m->file(FileKind::Lang).present());
    TEST_ASSERT_EQUAL_UINT32(12, m->file(FileKind::Meta).size);
    TEST_ASSERT_EQUAL_HEX8(0xAA, m->file(FileKind::Meta).sha256[0]);
    TEST_ASSERT_EQUAL_UINT64(36, m->totalSize());
    TEST_ASSERT_FALSE(findEntry(out, "snake")->file(FileKind::Lang).present());
}

static void test_catalog_skips_invalid_and_repeated_entries(void)
{
    std::vector<CatalogEntry> out;
    const std::string badId = entry("Bad-Id");
    const std::string noWasm = "{\"id\":\"nowasm\",\"version\":\"1.0.0\",\"host_api_level_min\":\"0.9\"" +
                               fileFields("meta", "./dist/nowasm.meta.json") + "}";
    const std::string noLevel = entry("nolevel", "", nullptr);
    const std::string badLevel = entry("badlevel", "", "0.9.x");
    std::string badHash = entry("badhash");
    badHash.replace(badHash.find(kHash), 1, "z");
    const std::string httpFile = entry("plain", fileFields("lang", "http://x/plain.lang.json"));
    const std::string json = "{\"plugins\":[" + badId + "," + noWasm + "," + badHash + "," + httpFile +
                             "," + noLevel + "," + badLevel + "," + entry("snake") + "," + entry("snake") + "]}";
    TEST_ASSERT_TRUE(parse(json, out));
    TEST_ASSERT_EQUAL_UINT(1, out.size());
    TEST_ASSERT_EQUAL_STRING("snake", out[0].id.c_str());
}

static void test_catalog_without_plugins_array_is_invalid(void)
{
    std::vector<CatalogEntry> out;
    TEST_ASSERT_FALSE(parse("{\"plugins\":{}}", out));
    TEST_ASSERT_FALSE(parse("[1,2]", out));
    TEST_ASSERT_FALSE(parse("{\"plugins\":[", out));
    TEST_ASSERT_TRUE(parse("{\"plugins\":[]}", out));
    TEST_ASSERT_EQUAL_UINT(0, out.size());
}

static void test_install_state_compares_versions(void)
{
    TEST_ASSERT_EQUAL_INT(static_cast<int>(InstallState::NotInstalled),
                          static_cast<int>(installState(nullptr, "1.0.0")));
    TEST_ASSERT_EQUAL_INT(static_cast<int>(InstallState::Installed),
                          static_cast<int>(installState("1.0.0", "1.0.0")));
    TEST_ASSERT_EQUAL_INT(static_cast<int>(InstallState::Installed),
                          static_cast<int>(installState("1.10.0", "1.9.0")));
    TEST_ASSERT_EQUAL_INT(static_cast<int>(InstallState::UpdateAvailable),
                          static_cast<int>(installState("1.9.0", "1.10.0")));
    TEST_ASSERT_EQUAL_INT(static_cast<int>(InstallState::UpdateAvailable),
                          static_cast<int>(installState("0.1", "0.1.1")));
}

/// Catalog file for \p data with its digest.
static CatalogFile fileFor(const std::string& data)
{
    CatalogFile f;
    f.url = kBase + "dist/x.wasm";
    f.size = static_cast<uint32_t>(data.size());
    f.sha256 = digestOf(data);
    return f;
}

static bool feed(FileVerifier& v, const std::string& data)
{
    return v.update(reinterpret_cast<const uint8_t*>(data.data()), data.size());
}

static void test_verifier_accepts_the_listed_file_in_chunks(void)
{
    const CatalogFile f = fileFor("hello plugin");
    FileVerifier v(f);
    TEST_ASSERT_TRUE(feed(v, "hello "));
    TEST_ASSERT_TRUE(feed(v, "plugin"));
    TEST_ASSERT_EQUAL_UINT32(12, v.received());
    TEST_ASSERT_EQUAL_INT(static_cast<int>(FileVerifier::Result::Ok), static_cast<int>(v.finish()));
}

static void test_verifier_refuses_a_longer_file_early(void)
{
    const CatalogFile f = fileFor("hello");
    FileVerifier v(f);
    TEST_ASSERT_TRUE(feed(v, "hel"));
    TEST_ASSERT_FALSE(feed(v, "lo!"));
}

static void test_verifier_refuses_a_shorter_file(void)
{
    const CatalogFile f = fileFor("hello");
    FileVerifier v(f);
    TEST_ASSERT_TRUE(feed(v, "hell"));
    TEST_ASSERT_EQUAL_INT(static_cast<int>(FileVerifier::Result::SizeMismatch), static_cast<int>(v.finish()));
}

// A hash error is no match, whatever digest the catalog lists.
static void test_verifier_refuses_on_a_hash_error(void)
{
    CatalogFile f = fileFor("hello");
    f.sha256 = {};
    crypto_fake::g_fail = true;
    FileVerifier v(f);
    feed(v, "hello");
    const FileVerifier::Result result = v.finish();
    crypto_fake::g_fail = false;
    TEST_ASSERT_EQUAL_INT(static_cast<int>(FileVerifier::Result::HashMismatch), static_cast<int>(result));
}

static void test_verifier_refuses_other_content(void)
{
    const CatalogFile f = fileFor("hello");
    FileVerifier v(f);
    TEST_ASSERT_TRUE(feed(v, "jello"));
    TEST_ASSERT_EQUAL_INT(static_cast<int>(FileVerifier::Result::HashMismatch), static_cast<int>(v.finish()));
}

int main(int, char**)
{
    UNITY_BEGIN();
    RUN_TEST(test_source_must_be_an_https_url);
    RUN_TEST(test_catalog_url_is_catalog_json_in_the_source_folder);
    RUN_TEST(test_file_urls_resolve_against_the_catalog);
    RUN_TEST(test_file_urls_refuse_other_schemes_and_parent_paths);
    RUN_TEST(test_catalog_parses_entries_with_resolved_files);
    RUN_TEST(test_catalog_skips_invalid_and_repeated_entries);
    RUN_TEST(test_catalog_without_plugins_array_is_invalid);
    RUN_TEST(test_install_state_compares_versions);
    RUN_TEST(test_verifier_accepts_the_listed_file_in_chunks);
    RUN_TEST(test_verifier_refuses_a_longer_file_early);
    RUN_TEST(test_verifier_refuses_a_shorter_file);
    RUN_TEST(test_verifier_refuses_other_content);
    RUN_TEST(test_verifier_refuses_on_a_hash_error);
    return UNITY_END();
}

#else

void setUp(void) {}
void tearDown(void) {}

static void test_needs_cjson_from_framework_espidf(void)
{
    TEST_IGNORE_MESSAGE("cJSON.h not found: run pio pkg install -e native");
}

int main(int, char**)
{
    UNITY_BEGIN();
    RUN_TEST(test_needs_cjson_from_framework_espidf);
    return UNITY_END();
}

#endif
