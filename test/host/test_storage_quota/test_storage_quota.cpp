/**
 * \file
 * \brief Host unit test for the per-plugin NVS and file quota.
 *
 * Direct unit test: includes the real header-only quota arithmetic from
 * components/plugin_manager (no ESP-IDF dependencies).
 */

#include "../../../components/plugin_manager/include/plugin_manager/StorageQuota.h"

#include <cstdint>
#include <unity.h>

using namespace cdc::plugin_manager;

void setUp(void) {}
void tearDown(void) {}

static void test_nvs_write_over_quota_fails(void) {
    TEST_ASSERT_TRUE(nvsWriteFits(0, PLUGIN_NVS_QUOTA_ENTRIES));
    TEST_ASSERT_TRUE(nvsWriteFits(PLUGIN_NVS_QUOTA_ENTRIES - 1, NVS_INT_ENTRIES));
    TEST_ASSERT_FALSE(nvsWriteFits(PLUGIN_NVS_QUOTA_ENTRIES, NVS_INT_ENTRIES));
    TEST_ASSERT_FALSE(nvsWriteFits(0, PLUGIN_NVS_QUOTA_ENTRIES + 1));
    TEST_ASSERT_FALSE(nvsWriteFits(SIZE_MAX, NVS_INT_ENTRIES));
    TEST_ASSERT_FALSE(nvsWriteFits(1, SIZE_MAX));
}

static void test_nvs_entry_bounds_cover_the_layout(void) {
    // Index entry, one chunk header and at least one data entry.
    TEST_ASSERT_TRUE(nvsBlobEntries(0) >= 2);
    TEST_ASSERT_TRUE(nvsBlobEntries(1) >= 3);
    // A blob that starts in a page tail spans one chunk more than full pages need.
    TEST_ASSERT_TRUE(nvsBlobEntries(NVS_CHUNK_DATA_MAX) >= 1 + 2 * 2 + NVS_CHUNK_DATA_MAX / NVS_ENTRY_SIZE);
    TEST_ASSERT_EQUAL_UINT32(2, nvsStrEntries(0));
    TEST_ASSERT_EQUAL_UINT32(2, nvsStrEntries(NVS_ENTRY_SIZE - 1));
    TEST_ASSERT_EQUAL_UINT32(3, nvsStrEntries(NVS_ENTRY_SIZE));
}

static void test_nvs_largest_blob_can_be_overwritten(void) {
    const size_t blob = nvsBlobEntries(PLUGIN_NVS_VALUE_MAX);
    TEST_ASSERT_TRUE(nvsWriteFits(blob, blob));
}

static void test_file_write_over_quota_fails(void) {
    TEST_ASSERT_TRUE(fileWriteFits(0, PLUGIN_FILE_MAX));
    TEST_ASSERT_FALSE(fileWriteFits(0, PLUGIN_FILE_MAX + 1));
    TEST_ASSERT_TRUE(fileWriteFits(PLUGIN_FILES_QUOTA - FAT_CLUSTER_SIZE, FAT_CLUSTER_SIZE));
    TEST_ASSERT_FALSE(fileWriteFits(PLUGIN_FILES_QUOTA - FAT_CLUSTER_SIZE, FAT_CLUSTER_SIZE + 1));
    TEST_ASSERT_FALSE(fileWriteFits(PLUGIN_FILES_QUOTA, 0));
    TEST_ASSERT_FALSE(fileWriteFits(UINT64_MAX, 0));
}

static void test_every_file_holds_a_cluster(void) {
    TEST_ASSERT_EQUAL_UINT64(FAT_CLUSTER_SIZE, fileQuotaBytes(0));
    TEST_ASSERT_EQUAL_UINT64(FAT_CLUSTER_SIZE, fileQuotaBytes(FAT_CLUSTER_SIZE));
    TEST_ASSERT_EQUAL_UINT64(2 * FAT_CLUSTER_SIZE, fileQuotaBytes(FAT_CLUSTER_SIZE + 1));

    uint64_t used = 0;
    size_t files = 0;
    while (fileWriteFits(used, 0)) {
        used += fileQuotaBytes(0);
        ++files;
    }
    TEST_ASSERT_EQUAL_UINT32(PLUGIN_FILES_QUOTA / FAT_CLUSTER_SIZE, files);
}

int main(int, char**) {
    UNITY_BEGIN();
    RUN_TEST(test_nvs_write_over_quota_fails);
    RUN_TEST(test_nvs_entry_bounds_cover_the_layout);
    RUN_TEST(test_nvs_largest_blob_can_be_overwritten);
    RUN_TEST(test_file_write_over_quota_fails);
    RUN_TEST(test_every_file_holds_a_cluster);
    return UNITY_END();
}
