/**
 * \file
 * \brief Host tests of the VFAT shell file helpers (mod_vfat VfatFs): the
 *        partition root and directories are never deleted or overwritten as
 *        files, and a file is deleted. Includes the real implementation over
 *        a temporary directory as the partition root.
 */

#include <unity.h>

#include "../../../components/mod_vfat/src/VfatFs.cpp"

#include <string>
#include <sys/stat.h>
#include <unistd.h>

namespace {
std::string g_root;
}  // namespace

extern "C" void log_write(log_level_t, const char*, const char*, ...) {}

const char* cdc::plugin_manager::PluginStorage::basePath()
{
    return g_root.c_str();
}

bool cdc::plugin_manager::PluginStorage::stats(uint64_t& free_bytes, uint64_t& total_bytes)
{
    free_bytes = 0;
    total_bytes = 0;
    return false;
}

using namespace cdc::mod_vfat;

void setUp(void) {
    char tmpl[] = "/tmp/vfat_fs_XXXXXX";
    TEST_ASSERT_NOT_NULL(mkdtemp(tmpl));
    g_root = tmpl;
}

void tearDown(void) {
    std::remove((g_root + "/data/note.txt").c_str());
    rmdir((g_root + "/data").c_str());
    rmdir(g_root.c_str());
}

static void test_root_is_no_file(void) {
    TEST_ASSERT_FALSE(fs::removeFile(""));
    TEST_ASSERT_FALSE(fs::writeText("", "x", 1));
    TEST_ASSERT_TRUE(fs::isDir(""));
}

static void test_directory_is_no_file(void) {
    TEST_ASSERT_TRUE(fs::makeDir("data"));
    TEST_ASSERT_FALSE(fs::removeFile("data"));
    TEST_ASSERT_FALSE(fs::writeText("data", "x", 1));
    TEST_ASSERT_TRUE(fs::isDir("data"));
}

static void test_file_is_written_and_deleted(void) {
    TEST_ASSERT_TRUE(fs::makeDir("data"));
    TEST_ASSERT_TRUE(fs::writeText("data/note.txt", "hi", 2));
    std::string text;
    TEST_ASSERT_TRUE(fs::readText("data/note.txt", text, 16));
    TEST_ASSERT_EQUAL_STRING("hi", text.c_str());
    TEST_ASSERT_TRUE(fs::removeFile("data/note.txt"));
    TEST_ASSERT_FALSE(fs::exists("data/note.txt"));
}

int main(int, char**) {
    UNITY_BEGIN();
    RUN_TEST(test_root_is_no_file);
    RUN_TEST(test_directory_is_no_file);
    RUN_TEST(test_file_is_written_and_deleted);
    return UNITY_END();
}
