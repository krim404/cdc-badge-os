/**
 * \file
 * \brief Host unit test of the browser's cookie jar: which cookies a request
 *        carries by host, scheme and SameSite, and which Set-Cookie values
 *        are refused.
 */

#include "../../../components/mod_browser/src/CookieJar.cpp"

#include <unity.h>

using cdc::browser::CookieJar;

namespace {

constexpr const char* HOST = "example.org";

const char* sent(const CookieJar& jar, bool https, bool crossSite, bool isPost, const char* host = HOST) {
    static char out[CookieJar::kMax * CookieJar::kItemCap];
    jar.header(host, https, crossSite, isPost, out, sizeof(out));
    return out;
}

}  // namespace

void setUp() {}
void tearDown() {}

static void test_same_site_limits_requests_of_other_sites() {
    CookieJar jar;
    jar.put(HOST, true, "d=1");
    jar.put(HOST, true, "l=2; SameSite=Lax");
    jar.put(HOST, true, "s=3; Path=/; samesite = STRICT ; Secure");
    jar.put(HOST, true, "n=4; SameSite=None; Secure");
    TEST_ASSERT_EQUAL_STRING("d=1; l=2; s=3; n=4", sent(jar, true, false, false));
    TEST_ASSERT_EQUAL_STRING("d=1; l=2; s=3; n=4", sent(jar, true, false, true));
    TEST_ASSERT_EQUAL_STRING("d=1; l=2; n=4", sent(jar, true, true, false));
    TEST_ASSERT_EQUAL_STRING("n=4", sent(jar, true, true, true));
}

static void test_unknown_same_site_counts_as_lax() {
    CookieJar jar;
    jar.put(HOST, true, "a=1; SameSite=Whatever");
    jar.put(HOST, true, "b=2; SameSite");
    TEST_ASSERT_EQUAL_STRING("a=1; b=2", sent(jar, true, true, false));
    TEST_ASSERT_EQUAL_STRING("", sent(jar, true, true, true));
}

static void test_none_and_prefixes_need_secure() {
    CookieJar jar;
    jar.put(HOST, true, "n=1; SameSite=None");
    jar.put(HOST, true, "__Host-a=1");
    jar.put(HOST, false, "s=1; Secure");
    TEST_ASSERT_EQUAL_STRING("", sent(jar, true, false, false));
}

static void test_secure_and_host_are_kept() {
    CookieJar jar;
    jar.put(HOST, true, "s=1; Secure");
    jar.put(HOST, false, "s=2");
    TEST_ASSERT_EQUAL_STRING("s=1", sent(jar, true, false, false));
    TEST_ASSERT_EQUAL_STRING("", sent(jar, false, false, false));
    TEST_ASSERT_EQUAL_STRING("", sent(jar, true, false, false, "other.org"));
    jar.put(HOST, true, "s=3; SameSite=Strict");
    TEST_ASSERT_EQUAL_STRING("", sent(jar, true, true, false));
}

int main(int, char**) {
    UNITY_BEGIN();
    RUN_TEST(test_same_site_limits_requests_of_other_sites);
    RUN_TEST(test_unknown_same_site_counts_as_lax);
    RUN_TEST(test_none_and_prefixes_need_secure);
    RUN_TEST(test_secure_and_host_are_kept);
    return UNITY_END();
}
