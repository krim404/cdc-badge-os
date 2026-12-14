/**
 * \file
 * \brief Host unit test for the plugin file-name rule and the links a
 *        plugin's Markdown view may activate.
 *
 * Direct unit test: includes the real header-only policy from
 * components/plugin_manager that host_fs_* and the plugin Markdown viewer
 * apply.
 */

#include "../../../components/plugin_manager/include/plugin_manager/PluginLinkPolicy.h"

#include <string>
#include <unity.h>

using namespace cdc::plugin_manager;

void setUp(void) {}
void tearDown(void) {}

void test_sandbox_name_accepts_bare_names(void)
{
    TEST_ASSERT_TRUE(isSandboxName("logo.png"));
    TEST_ASSERT_TRUE(isSandboxName("a-b_c.1.jpg"));
    TEST_ASSERT_TRUE(isSandboxName(std::string(SANDBOX_NAME_MAX, 'a').c_str()));
}

void test_sandbox_name_rejects_paths_and_hidden(void)
{
    TEST_ASSERT_FALSE(isSandboxName(nullptr));
    TEST_ASSERT_FALSE(isSandboxName(""));
    TEST_ASSERT_FALSE(isSandboxName(".hidden"));
    TEST_ASSERT_FALSE(isSandboxName(".."));
    TEST_ASSERT_FALSE(isSandboxName("../other/x.png"));
    TEST_ASSERT_FALSE(isSandboxName("sub/x.png"));
    TEST_ASSERT_FALSE(isSandboxName("/vfat/data/other/x.png"));
    TEST_ASSERT_FALSE(isSandboxName("a\\b.png"));
    TEST_ASSERT_FALSE(isSandboxName("my file.png"));
    TEST_ASSERT_FALSE(isSandboxName(std::string(SANDBOX_NAME_MAX + 1, 'a').c_str()));
}

void test_url_link_needs_http(void)
{
    TEST_ASSERT_TRUE(pluginLinkActive(false, "https://example.org/?q=1", true, false));
    TEST_ASSERT_FALSE(pluginLinkActive(false, "https://example.org/", false, true));
    TEST_ASSERT_FALSE(pluginLinkActive(false, "https://example.org/", false, false));
}

void test_image_link_needs_vfat_and_own_file(void)
{
    TEST_ASSERT_TRUE(pluginLinkActive(true, "logo.png", false, true));
    TEST_ASSERT_FALSE(pluginLinkActive(true, "logo.png", true, false));
    TEST_ASSERT_FALSE(pluginLinkActive(true, "../other/logo.png", true, true));
    TEST_ASSERT_FALSE(pluginLinkActive(true, "/vfat/data/other/logo.png", true, true));
    TEST_ASSERT_FALSE(pluginLinkActive(true, "https://example.org/logo.png", true, true));
}

int main(int, char**)
{
    UNITY_BEGIN();
    RUN_TEST(test_sandbox_name_accepts_bare_names);
    RUN_TEST(test_sandbox_name_rejects_paths_and_hidden);
    RUN_TEST(test_url_link_needs_http);
    RUN_TEST(test_image_link_needs_vfat_and_own_file);
    return UNITY_END();
}
