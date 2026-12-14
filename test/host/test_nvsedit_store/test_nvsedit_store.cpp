/**
 * \file
 * \brief Host unit test for the NVS access of the NVS browser (mod_nvsedit).
 *
 * Compiles components/mod_nvsedit/src/NvsStore.cpp against an in-memory NVS
 * model. Covers: every namespace is listed once, whatever the entry order;
 * listing stops at the capacity and at an NVS error; the wipe markers
 * (core::kBootProfileNs) are never deleted; deletes commit; the value
 * preview shows integers and only the length of strings and blobs.
 */

#include "../../../components/mod_nvsedit/src/NvsStore.cpp"

extern "C" void feedback_report(feedback_service_t, feedback_op_t, feedback_result_t) {}

#include <unity.h>

#include <algorithm>
#include <cstring>
#include <map>
#include <string>
#include <vector>

void log_write(log_level_t, const char*, const char*, ...) {}
const char* esp_err_to_name(esp_err_t) { return "err"; }

namespace {

struct Entry {
    std::string ns;
    std::string key;
    nvs_type_t type;
    int64_t number;
    std::string bytes;
};

std::vector<Entry> g_entries;
std::map<nvs_handle_t, std::string> g_handles;
nvs_handle_t g_nextHandle = 1;
int g_commits = 0;
int g_openReadWrite = 0;
/** Number of nvs_entry_info calls that succeed before it fails; -1: never fails. */
int g_infoOkCalls = -1;

void add(const char* ns, const char* key, nvs_type_t type, int64_t number,
         const std::string& bytes = "") {
    g_entries.push_back({ns, key, type, number, bytes});
}

Entry* find(nvs_handle_t h, const char* key, nvs_type_t type) {
    for (auto& e : g_entries) {
        if (e.ns == g_handles[h] && e.key == key && e.type == type) return &e;
    }
    return nullptr;
}

template <typename T>
esp_err_t getNumber(nvs_handle_t h, const char* key, nvs_type_t type, T* out) {
    Entry* e = find(h, key, type);
    if (!e) return ESP_ERR_NVS_NOT_FOUND;
    *out = static_cast<T>(e->number);
    return ESP_OK;
}

esp_err_t getBytes(nvs_handle_t h, const char* key, nvs_type_t type, void* out, size_t* len) {
    Entry* e = find(h, key, type);
    if (!e) return ESP_ERR_NVS_NOT_FOUND;
    size_t size = e->bytes.size() + (type == NVS_TYPE_STR ? 1 : 0);
    if (out) {
        if (*len < size) return ESP_FAIL;
        memcpy(out, e->bytes.c_str(), size);
    }
    *len = size;
    return ESP_OK;
}

}  // namespace

struct nvs_opaque_iterator_t {
    std::string ns;
    size_t pos;
};

static bool matches(const nvs_opaque_iterator_t& it, size_t pos) {
    return it.ns.empty() || g_entries[pos].ns == it.ns;
}

static esp_err_t advance(nvs_iterator_t* it, size_t from) {
    for (size_t pos = from; pos < g_entries.size(); pos++) {
        if (matches(**it, pos)) {
            (*it)->pos = pos;
            return ESP_OK;
        }
    }
    delete *it;
    *it = nullptr;
    return ESP_ERR_NVS_NOT_FOUND;
}

esp_err_t nvs_entry_find(const char*, const char* ns, nvs_type_t, nvs_iterator_t* out) {
    *out = new nvs_opaque_iterator_t{ns ? ns : "", 0};
    return advance(out, 0);
}

esp_err_t nvs_entry_next(nvs_iterator_t* it) { return advance(it, (*it)->pos + 1); }

esp_err_t nvs_entry_info(const nvs_iterator_t it, nvs_entry_info_t* info) {
    if (g_infoOkCalls == 0) return ESP_FAIL;
    if (g_infoOkCalls > 0) g_infoOkCalls--;
    const Entry& e = g_entries[it->pos];
    strncpy(info->namespace_name, e.ns.c_str(), sizeof(info->namespace_name) - 1);
    info->namespace_name[sizeof(info->namespace_name) - 1] = '\0';
    strncpy(info->key, e.key.c_str(), sizeof(info->key) - 1);
    info->key[sizeof(info->key) - 1] = '\0';
    info->type = e.type;
    return ESP_OK;
}

void nvs_release_iterator(nvs_iterator_t it) { delete it; }

esp_err_t nvs_open(const char* ns, nvs_open_mode_t mode, nvs_handle_t* handle) {
    if (mode == NVS_READWRITE) g_openReadWrite++;
    *handle = g_nextHandle++;
    g_handles[*handle] = ns;
    return ESP_OK;
}

void nvs_close(nvs_handle_t handle) { g_handles.erase(handle); }

esp_err_t nvs_get_u8(nvs_handle_t h, const char* k, uint8_t* v) { return getNumber(h, k, NVS_TYPE_U8, v); }
esp_err_t nvs_get_i8(nvs_handle_t h, const char* k, int8_t* v) { return getNumber(h, k, NVS_TYPE_I8, v); }
esp_err_t nvs_get_u16(nvs_handle_t h, const char* k, uint16_t* v) { return getNumber(h, k, NVS_TYPE_U16, v); }
esp_err_t nvs_get_i16(nvs_handle_t h, const char* k, int16_t* v) { return getNumber(h, k, NVS_TYPE_I16, v); }
esp_err_t nvs_get_u32(nvs_handle_t h, const char* k, uint32_t* v) { return getNumber(h, k, NVS_TYPE_U32, v); }
esp_err_t nvs_get_i32(nvs_handle_t h, const char* k, int32_t* v) { return getNumber(h, k, NVS_TYPE_I32, v); }
esp_err_t nvs_get_u64(nvs_handle_t h, const char* k, uint64_t* v) { return getNumber(h, k, NVS_TYPE_U64, v); }
esp_err_t nvs_get_i64(nvs_handle_t h, const char* k, int64_t* v) { return getNumber(h, k, NVS_TYPE_I64, v); }

esp_err_t nvs_get_str(nvs_handle_t h, const char* k, char* out, size_t* len) {
    return getBytes(h, k, NVS_TYPE_STR, out, len);
}

esp_err_t nvs_get_blob(nvs_handle_t h, const char* k, void* out, size_t* len) {
    return getBytes(h, k, NVS_TYPE_BLOB, out, len);
}

esp_err_t nvs_erase_key(nvs_handle_t h, const char* key) {
    for (auto it = g_entries.begin(); it != g_entries.end(); ++it) {
        if (it->ns == g_handles[h] && it->key == key) {
            g_entries.erase(it);
            return ESP_OK;
        }
    }
    return ESP_ERR_NVS_NOT_FOUND;
}

esp_err_t nvs_erase_all(nvs_handle_t h) {
    const std::string ns = g_handles[h];
    g_entries.erase(std::remove_if(g_entries.begin(), g_entries.end(),
                                   [&](const Entry& e) { return e.ns == ns; }),
                    g_entries.end());
    return ESP_OK;
}

esp_err_t nvs_commit(nvs_handle_t) {
    g_commits++;
    return ESP_OK;
}

using namespace cdc::mod_nvsedit;

void setUp() {
    g_entries.clear();
    g_handles.clear();
    g_commits = 0;
    g_openReadWrite = 0;
    g_infoOkCalls = -1;
}

void tearDown() {}

static void test_namespaces_listed_once_in_any_entry_order() {
    add("wifi", "ssid", NVS_TYPE_STR, 0, "net");
    add("display", "rot", NVS_TYPE_U8, 1);
    add("wifi", "pass", NVS_TYPE_STR, 0, "secret");
    add("mod_2fa", "devid", NVS_TYPE_BLOB, 0, "abc");
    add("display", "inv", NVS_TYPE_U8, 0);

    NvsName out[8];
    TEST_ASSERT_EQUAL_UINT8(3, listNamespaces(out, 8));
    TEST_ASSERT_EQUAL_STRING("wifi", out[0]);
    TEST_ASSERT_EQUAL_STRING("display", out[1]);
    TEST_ASSERT_EQUAL_STRING("mod_2fa", out[2]);
}

static void test_namespace_list_stops_at_capacity() {
    add("a", "k", NVS_TYPE_U8, 0);
    add("b", "k", NVS_TYPE_U8, 0);
    add("a", "j", NVS_TYPE_U8, 0);
    add("c", "k", NVS_TYPE_U8, 0);

    NvsName out[2];
    TEST_ASSERT_EQUAL_UINT8(2, listNamespaces(out, 2));
    TEST_ASSERT_EQUAL_STRING("a", out[0]);
    TEST_ASSERT_EQUAL_STRING("b", out[1]);
}

static void test_keys_of_one_namespace_with_types() {
    add("wifi", "ssid", NVS_TYPE_STR, 0, "net");
    add("display", "rot", NVS_TYPE_U8, 1);
    add("wifi", "mode", NVS_TYPE_U32, 2);

    NvsName keys[4];
    nvs_type_t types[4];
    TEST_ASSERT_EQUAL_UINT8(2, listKeys("wifi", keys, types, 4));
    TEST_ASSERT_EQUAL_STRING("ssid", keys[0]);
    TEST_ASSERT_EQUAL(NVS_TYPE_STR, types[0]);
    TEST_ASSERT_EQUAL_STRING("mode", keys[1]);
    TEST_ASSERT_EQUAL(NVS_TYPE_U32, types[1]);
    TEST_ASSERT_EQUAL_UINT8(1, listKeys("wifi", keys, types, 1));
}

static void test_listing_stops_at_entry_info_error() {
    add("a", "k", NVS_TYPE_U8, 0);
    add("b", "k", NVS_TYPE_U8, 0);
    add("c", "k", NVS_TYPE_U8, 0);
    g_infoOkCalls = 1;

    NvsName out[4];
    TEST_ASSERT_EQUAL_UINT8(1, listNamespaces(out, 4));
    TEST_ASSERT_EQUAL_STRING("a", out[0]);
}

static void test_wipe_markers_are_never_deleted() {
    add(cdc::core::kBootProfileNs, cdc::core::kBootProfileKey, NVS_TYPE_U8, 3);
    add(cdc::core::kBootProfileNs, cdc::core::kDataLevelKey, NVS_TYPE_U32, 1);

    TEST_ASSERT_FALSE(isDeletableNamespace(cdc::core::kBootProfileNs));
    TEST_ASSERT_FALSE(deleteKey(cdc::core::kBootProfileNs, cdc::core::kBootProfileKey));
    TEST_ASSERT_FALSE(deleteNamespace(cdc::core::kBootProfileNs));
    TEST_ASSERT_EQUAL(2, static_cast<int>(g_entries.size()));
    TEST_ASSERT_EQUAL(0, g_openReadWrite);
}

static void test_delete_key_and_namespace_commit() {
    add("display", "rot", NVS_TYPE_U8, 1);
    add("display", "inv", NVS_TYPE_U8, 0);
    add("wifi", "ssid", NVS_TYPE_STR, 0, "net");

    TEST_ASSERT_TRUE(isDeletableNamespace("display"));
    TEST_ASSERT_TRUE(deleteKey("display", "rot"));
    TEST_ASSERT_EQUAL(1, g_commits);
    TEST_ASSERT_FALSE(deleteKey("display", "rot"));
    TEST_ASSERT_EQUAL(1, g_commits);

    TEST_ASSERT_TRUE(deleteNamespace("display"));
    TEST_ASSERT_EQUAL(2, g_commits);
    TEST_ASSERT_EQUAL(1, static_cast<int>(g_entries.size()));
    TEST_ASSERT_EQUAL_STRING("wifi", g_entries[0].ns.c_str());
}

static void test_value_preview_hides_string_and_blob_contents() {
    add("wifi", "pass", NVS_TYPE_STR, 0, "hunter22");
    add("mod_2fa", "acckey", NVS_TYPE_BLOB, 0, std::string("\x41\x42\x43\x44", 4));
    add("x", "empty", NVS_TYPE_BLOB, 0, "");

    char buf[64];
    formatValue("wifi", "pass", NVS_TYPE_STR, buf, sizeof(buf));
    TEST_ASSERT_EQUAL_STRING("(str, 9 bytes)", buf);

    formatValue("mod_2fa", "acckey", NVS_TYPE_BLOB, buf, sizeof(buf));
    TEST_ASSERT_EQUAL_STRING("(blob, 4 bytes)", buf);

    strcpy(buf, "stale value");
    formatValue("x", "empty", NVS_TYPE_BLOB, buf, sizeof(buf));
    TEST_ASSERT_EQUAL_STRING("(blob, 0 bytes)", buf);
}

static void test_value_preview_formats_integers() {
    add("n", "u8", NVS_TYPE_U8, 200);
    add("n", "i8", NVS_TYPE_I8, -5);
    add("n", "u32", NVS_TYPE_U32, 0xDEADBEEF);
    add("n", "i64", NVS_TYPE_I64, -1234567890123LL);
    add("n", "u64", NVS_TYPE_U64, 1);

    char buf[64];
    formatValue("n", "u8", NVS_TYPE_U8, buf, sizeof(buf));
    TEST_ASSERT_EQUAL_STRING("200 (0xC8)", buf);
    formatValue("n", "i8", NVS_TYPE_I8, buf, sizeof(buf));
    TEST_ASSERT_EQUAL_STRING("-5", buf);
    formatValue("n", "u32", NVS_TYPE_U32, buf, sizeof(buf));
    TEST_ASSERT_EQUAL_STRING("3735928559 (0xDEADBEEF)", buf);
    formatValue("n", "i64", NVS_TYPE_I64, buf, sizeof(buf));
    TEST_ASSERT_EQUAL_STRING("-1234567890123", buf);
    formatValue("n", "u64", NVS_TYPE_U64, buf, sizeof(buf));
    TEST_ASSERT_EQUAL_STRING("1 (0x0000000000000001)", buf);

    formatValue("n", "missing", NVS_TYPE_U8, buf, sizeof(buf));
    TEST_ASSERT_EQUAL_STRING("(read error)", buf);
}

int main(int, char**) {
    UNITY_BEGIN();
    RUN_TEST(test_namespaces_listed_once_in_any_entry_order);
    RUN_TEST(test_namespace_list_stops_at_capacity);
    RUN_TEST(test_keys_of_one_namespace_with_types);
    RUN_TEST(test_listing_stops_at_entry_info_error);
    RUN_TEST(test_wipe_markers_are_never_deleted);
    RUN_TEST(test_delete_key_and_namespace_commit);
    RUN_TEST(test_value_preview_hides_string_and_blob_contents);
    RUN_TEST(test_value_preview_formats_integers);
    return UNITY_END();
}
