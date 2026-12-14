/**
 * \file
 * \brief Host tests of the file replacement helpers in cdc_core/Raii.h: a
 *        file is replaced only by a completely written and closed temp file,
 *        and a failed write leaves the old file in place.
 */

#include <unity.h>

#include <string>
#include <sys/stat.h>
#include <unistd.h>

#include "cdc_core/Raii.h"

using cdc::core::closeFile;
using cdc::core::commitFile;
using cdc::core::openFile;
using cdc::core::replaceFile;

namespace {

std::string g_dir;
std::string g_path;
std::string g_tmp;

std::string readAll(const std::string& path) {
    auto f = openFile(path.c_str(), "rb");
    std::string out;
    if (!f) return "<missing>";
    char buf[64];
    size_t n;
    while ((n = std::fread(buf, 1, sizeof(buf), f.get())) > 0) out.append(buf, n);
    return out;
}

void writeAll(const std::string& path, const char* text) {
    auto f = openFile(path.c_str(), "wb");
    TEST_ASSERT_NOT_NULL(f.get());
    std::fputs(text, f.get());
    TEST_ASSERT_TRUE(closeFile(f));
}

bool exists(const std::string& path) {
    struct stat st;
    return stat(path.c_str(), &st) == 0;
}

}  // namespace

void setUp(void) {
    char tmpl[] = "/tmp/file_replace_XXXXXX";
    TEST_ASSERT_NOT_NULL(mkdtemp(tmpl));
    g_dir = tmpl;
    g_path = g_dir + "/backup.cdcbak";
    g_tmp = g_path + cdc::core::kReplaceTmpSuffix;
}

void tearDown(void) {
    std::remove(g_tmp.c_str());
    rmdir(g_tmp.c_str());
    std::remove(g_path.c_str());
    rmdir(g_dir.c_str());
}

static void test_replace_writes_new_contents(void) {
    writeAll(g_path, "old");
    TEST_ASSERT_TRUE(replaceFile(g_path.c_str(), "new data", 8));
    TEST_ASSERT_EQUAL_STRING("new data", readAll(g_path).c_str());
    TEST_ASSERT_FALSE(exists(g_tmp));
}

static void test_failed_write_keeps_old_file(void) {
    writeAll(g_path, "old");
    TEST_ASSERT_EQUAL_INT(0, mkdir(g_tmp.c_str(), 0700));
    TEST_ASSERT_FALSE(replaceFile(g_path.c_str(), "new data", 8));
    TEST_ASSERT_EQUAL_STRING("old", readAll(g_path).c_str());
}

static void test_commit_without_temp_keeps_old_file(void) {
    writeAll(g_path, "old");
    TEST_ASSERT_FALSE(commitFile(g_tmp.c_str(), g_path.c_str()));
    TEST_ASSERT_EQUAL_STRING("old", readAll(g_path).c_str());
}

static void test_close_reports_empty_file_handle(void) {
    cdc::core::FilePtr none;
    TEST_ASSERT_FALSE(closeFile(none));
}

int main(int, char**) {
    UNITY_BEGIN();
    RUN_TEST(test_replace_writes_new_contents);
    RUN_TEST(test_failed_write_keeps_old_file);
    RUN_TEST(test_commit_without_temp_keeps_old_file);
    RUN_TEST(test_close_reports_empty_file_handle);
    return UNITY_END();
}
