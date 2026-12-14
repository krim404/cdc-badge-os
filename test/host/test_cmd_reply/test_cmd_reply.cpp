/**
 * \file
 * \brief Host unit tests for the plugin command reply buffer and the
 *        `PLUGIN CMD` status line. Includes the real implementation.
 */

#include "../../../components/plugin_manager/src/CmdReply.cpp"

#include <string>
#include <vector>
#include <unity.h>

using namespace cdc::plugin_manager;

namespace {

constexpr size_t CAP = 16;
int kOwner;
int kOther;
const void* const OWNER = &kOwner;
const void* const OTHER = &kOther;

struct Fixture {
    char     buf[CAP] = {};
    CmdReply reply{buf, CAP};
    Fixture() { reply.bind(OWNER); }

    int add(const std::string& s) { return reply.append(OWNER, s.data(), s.size()); }
    std::string text() const { return std::string(reply.data(), reply.size()); }
};

std::vector<std::string> lines(const CmdReply& r)
{
    std::vector<std::string> out;
    r.forEachLine([&](const char* p, size_t n) { out.emplace_back(p, n); });
    return out;
}

std::string status(CmdOutcome outcome, int32_t rc, bool truncated)
{
    char out[48];
    formatCmdStatus(CmdResult{outcome, rc}, truncated, out, sizeof(out));
    return out;
}

}  // namespace

void setUp(void) {}
void tearDown(void) {}

static void test_append_accumulates(void)
{
    Fixture f;
    TEST_ASSERT_EQUAL_INT(HOST_OK, f.add("ab"));
    TEST_ASSERT_EQUAL_INT(HOST_OK, f.add("c\n"));
    TEST_ASSERT_EQUAL_INT(HOST_OK, f.add(""));
    TEST_ASSERT_EQUAL_STRING("abc\n", f.text().c_str());
    TEST_ASSERT_FALSE(f.reply.truncated());
}

static void test_null_data(void)
{
    Fixture f;
    TEST_ASSERT_EQUAL_INT(HOST_OK, f.reply.append(OWNER, nullptr, 0));
    TEST_ASSERT_EQUAL_INT(HOST_ERR_INVALID_ARG, f.reply.append(OWNER, nullptr, 3));
}

static void test_outside_dispatch_is_busy(void)
{
    char buf[CAP];
    CmdReply reply(buf, CAP);
    TEST_ASSERT_EQUAL_INT(HOST_ERR_BUSY, reply.append(OWNER, "x", 1));
    reply.bind(OWNER);
    TEST_ASSERT_EQUAL_INT(HOST_ERR_BUSY, reply.append(OTHER, "y", 1));
    TEST_ASSERT_EQUAL_INT(HOST_OK, reply.append(OWNER, "z", 1));
    reply.unbind();
    TEST_ASSERT_EQUAL_INT(HOST_ERR_BUSY, reply.append(OWNER, "w", 1));
    TEST_ASSERT_EQUAL_size_t(1, reply.size());
}

static void test_bound_caller(void)
{
    char buf[CAP];
    CmdReply reply(buf, CAP);
    TEST_ASSERT_FALSE(reply.isBoundTo(OWNER));
    TEST_ASSERT_FALSE(reply.isBoundTo(nullptr));
    reply.bind(OWNER);
    TEST_ASSERT_TRUE(reply.isBoundTo(OWNER));
    TEST_ASSERT_FALSE(reply.isBoundTo(OTHER));
    TEST_ASSERT_FALSE(reply.isBoundTo(nullptr));
    reply.unbind();
    TEST_ASSERT_FALSE(reply.isBoundTo(OWNER));
}

static void test_cap_keeps_what_fits(void)
{
    Fixture f;
    TEST_ASSERT_EQUAL_INT(HOST_OK, f.add("0123456789"));
    TEST_ASSERT_EQUAL_INT(HOST_ERR_NO_MEMORY, f.add("abcdefghij"));
    TEST_ASSERT_EQUAL_STRING("0123456789abcdef", f.text().c_str());
    TEST_ASSERT_TRUE(f.reply.truncated());
    TEST_ASSERT_EQUAL_INT(HOST_ERR_NO_MEMORY, f.add("x"));
    TEST_ASSERT_EQUAL_size_t(CAP, f.reply.size());
}

static void test_exact_fit_is_not_truncated(void)
{
    Fixture f;
    TEST_ASSERT_EQUAL_INT(HOST_OK, f.add(std::string(CAP, 'a')));
    TEST_ASSERT_FALSE(f.reply.truncated());
    TEST_ASSERT_EQUAL_INT(HOST_ERR_NO_MEMORY, f.add("b"));
    TEST_ASSERT_TRUE(f.reply.truncated());
}

static void test_cap_cuts_at_character_boundary(void)
{
    Fixture f;
    TEST_ASSERT_EQUAL_INT(HOST_OK, f.add(std::string(14, 'a')));
    // U+20AC EURO SIGN takes 3 bytes, only 2 are left.
    TEST_ASSERT_EQUAL_INT(HOST_ERR_NO_MEMORY, f.add("\xE2\x82\xAC"));
    TEST_ASSERT_EQUAL_size_t(14, f.reply.size());
    TEST_ASSERT_TRUE(f.reply.truncated());
}

static void test_controls_replaced(void)
{
    char buf[64];
    CmdReply reply(buf, sizeof(buf));
    reply.bind(OWNER);
    // ESC sequence, CR, BEL, NUL, DEL, C1 CSI (U+009B); TAB and LF stay.
    const char in[] = "a\x1b[31mb\rc\x07" "d\0e\x7f" "f\xC2\x9Bg\th\n";
    TEST_ASSERT_EQUAL_INT(HOST_OK, reply.append(OWNER, in, sizeof(in) - 1));
    const std::string out(reply.data(), reply.size());
    TEST_ASSERT_EQUAL_STRING("a?[31mb?c?d?e?f?g\th\n", out.c_str());
}

static void test_utf8_kept_invalid_replaced(void)
{
    char buf[64];
    CmdReply reply(buf, sizeof(buf));
    reply.bind(OWNER);
    // Valid: U+00E4, U+20AC, U+1F600. Invalid: lone continuation, overlong
    // "/", truncated 3-byte sequence, surrogate U+D800, 0xFF.
    const char in[] = "\xC3\xA4\xE2\x82\xAC\xF0\x9F\x98\x80|\x80|\xC0\xAF|\xE2\x82|\xED\xA0\x80|\xFF";
    TEST_ASSERT_EQUAL_INT(HOST_OK, reply.append(OWNER, in, sizeof(in) - 1));
    const std::string out(reply.data(), reply.size());
    TEST_ASSERT_EQUAL_STRING("\xC3\xA4\xE2\x82\xAC\xF0\x9F\x98\x80|?|??|??|???|?", out.c_str());
}

static void test_lines(void)
{
    Fixture f;
    TEST_ASSERT_EQUAL_INT(HOST_OK, f.add("one\n\ntwo\nend"));
    const auto l = lines(f.reply);
    TEST_ASSERT_EQUAL_size_t(4, l.size());
    TEST_ASSERT_EQUAL_STRING("one", l[0].c_str());
    TEST_ASSERT_EQUAL_STRING("", l[1].c_str());
    TEST_ASSERT_EQUAL_STRING("two", l[2].c_str());
    TEST_ASSERT_EQUAL_STRING("end", l[3].c_str());
}

static void test_final_lf_starts_no_line(void)
{
    Fixture f;
    TEST_ASSERT_EQUAL_INT(HOST_OK, f.add("a\nb\n"));
    TEST_ASSERT_EQUAL_size_t(2, lines(f.reply).size());

    Fixture empty;
    TEST_ASSERT_EQUAL_size_t(0, lines(empty.reply).size());
}

static void test_status_line(void)
{
    TEST_ASSERT_EQUAL_STRING("OK", status(CmdOutcome::Returned, HOST_OK, false).c_str());
    TEST_ASSERT_EQUAL_STRING("OK truncated", status(CmdOutcome::Returned, HOST_OK, true).c_str());
    TEST_ASSERT_EQUAL_STRING("ERR handler -4",
                             status(CmdOutcome::Returned, HOST_ERR_NOT_FOUND, false).c_str());
    TEST_ASSERT_EQUAL_STRING("ERR handler -6 truncated",
                             status(CmdOutcome::Returned, HOST_ERR_NO_MEMORY, true).c_str());
    TEST_ASSERT_EQUAL_STRING("ERR handler 3", status(CmdOutcome::Returned, 3, false).c_str());
    TEST_ASSERT_EQUAL_STRING("ERR trap", status(CmdOutcome::Trapped, HOST_OK, false).c_str());
    TEST_ASSERT_EQUAL_STRING("ERR no_handler", status(CmdOutcome::NoHandler, HOST_OK, false).c_str());
}

static void test_reply_line_prefix_not_a_status(void)
{
    const std::string prefix = CMD_REPLY_LINE_PREFIX;
    TEST_ASSERT_FALSE(prefix.rfind("OK", 0) == 0);
    TEST_ASSERT_FALSE(prefix.rfind("ERR", 0) == 0);
}

int main(int, char**)
{
    UNITY_BEGIN();
    RUN_TEST(test_append_accumulates);
    RUN_TEST(test_null_data);
    RUN_TEST(test_outside_dispatch_is_busy);
    RUN_TEST(test_bound_caller);
    RUN_TEST(test_cap_keeps_what_fits);
    RUN_TEST(test_exact_fit_is_not_truncated);
    RUN_TEST(test_cap_cuts_at_character_boundary);
    RUN_TEST(test_controls_replaced);
    RUN_TEST(test_utf8_kept_invalid_replaced);
    RUN_TEST(test_lines);
    RUN_TEST(test_final_lf_starts_no_line);
    RUN_TEST(test_status_line);
    RUN_TEST(test_reply_line_prefix_not_a_status);
    return UNITY_END();
}
