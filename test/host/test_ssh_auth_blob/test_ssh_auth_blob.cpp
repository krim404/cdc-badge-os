/**
 * \file
 * \brief Host unit test for the SSH userauth signing-data parser and the
 *        public key blobs of the plugin key access API.
 */

#include "../../../components/plugin_manager/src/SshAuthBlob.cpp"

#include <cstring>
#include <string>
#include <unity.h>
#include <vector>

namespace ssh = cdc::plugin_manager::ssh;
using cdc::core::SshKey;
using cdc::core::SshKeyAlgo;

void setUp(void) {}
void tearDown(void) {}

namespace {

using Bytes = std::vector<uint8_t>;

void putU32(Bytes& b, uint32_t n)
{
    b.push_back(static_cast<uint8_t>(n >> 24));
    b.push_back(static_cast<uint8_t>(n >> 16));
    b.push_back(static_cast<uint8_t>(n >> 8));
    b.push_back(static_cast<uint8_t>(n));
}

void putString(Bytes& b, const Bytes& s)
{
    putU32(b, static_cast<uint32_t>(s.size()));
    b.insert(b.end(), s.begin(), s.end());
}

void putString(Bytes& b, const std::string& s)
{
    putString(b, Bytes(s.begin(), s.end()));
}

SshKey ed25519Key()
{
    SshKey k;
    k.algo = SshKeyAlgo::ED25519;
    k.pubLen = 32;
    for (uint8_t i = 0; i < 32; ++i) k.pub[i] = static_cast<uint8_t>(i + 1);
    return k;
}

SshKey skEd25519Key()
{
    SshKey k = ed25519Key();
    k.algo = SshKeyAlgo::SK_ED25519;
    std::strcpy(k.application, "ssh:");
    return k;
}

SshKey skP256Key()
{
    SshKey k;
    k.algo = SshKeyAlgo::SK_P256;
    k.pubLen = 65;
    k.pub[0] = 0x04;
    for (uint8_t i = 1; i < 65; ++i) k.pub[i] = i;
    std::strcpy(k.application, "ssh:work");
    return k;
}

Bytes pubkeyBlob(const SshKey& k)
{
    Bytes b;
    putString(b, std::string(ssh::algoName(k.algo)));
    if (k.algo == SshKeyAlgo::SK_P256) putString(b, std::string("nistp256"));
    putString(b, Bytes(k.pub, k.pub + k.pubLen));
    if (k.algo != SshKeyAlgo::ED25519) putString(b, std::string(k.application));
    return b;
}

struct Fields {
    Bytes session = Bytes(32, 0xAB);
    uint8_t type = 50;
    std::string user = "alice";
    std::string service = "ssh-connection";
    std::string method = "publickey";
    uint8_t flag = 1;
    std::string algo = "ssh-ed25519";
    Bytes pubkey = pubkeyBlob(ed25519Key());
};

Bytes build(const Fields& f)
{
    Bytes b;
    putString(b, f.session);
    b.push_back(f.type);
    putString(b, f.user);
    putString(b, f.service);
    putString(b, f.method);
    b.push_back(f.flag);
    putString(b, f.algo);
    putString(b, f.pubkey);
    return b;
}

bool parses(const Bytes& b)
{
    ssh::UserauthRequest req;
    return ssh::parseUserauthRequest(b.data(), b.size(), req);
}

}  // namespace

static void test_valid_request_parses(void)
{
    const Bytes b = build(Fields{});
    ssh::UserauthRequest req;
    TEST_ASSERT_TRUE(ssh::parseUserauthRequest(b.data(), b.size(), req));
    TEST_ASSERT_EQUAL(32, req.sessionId.len);
    TEST_ASSERT_EQUAL(5, req.user.len);
    TEST_ASSERT_EQUAL_MEMORY("alice", req.user.data, 5);
    TEST_ASSERT_TRUE(ssh::requestMatchesKey(req, ed25519Key()));
}

static void test_every_truncation_fails(void)
{
    const Bytes b = build(Fields{});
    for (size_t n = 0; n < b.size(); ++n) {
        TEST_ASSERT_FALSE(parses(Bytes(b.begin(), b.begin() + static_cast<long>(n))));
    }
}

static void test_trailing_bytes_fail(void)
{
    Bytes b = build(Fields{});
    b.push_back(0);
    TEST_ASSERT_FALSE(parses(b));
}

static void test_wrong_message_type_fails(void)
{
    Fields f;
    f.type = 51;
    TEST_ASSERT_FALSE(parses(build(f)));
}

static void test_wrong_service_or_method_fails(void)
{
    Fields f;
    f.service = "ssh-userauth";
    TEST_ASSERT_FALSE(parses(build(f)));
    f = Fields{};
    f.method = "password";
    TEST_ASSERT_FALSE(parses(build(f)));
    f = Fields{};
    f.method = "publickeyX";
    TEST_ASSERT_FALSE(parses(build(f)));
}

static void test_boolean_must_be_true(void)
{
    Fields f;
    f.flag = 0;
    TEST_ASSERT_FALSE(parses(build(f)));
    f.flag = 2;
    TEST_ASSERT_FALSE(parses(build(f)));
}

static void test_oversize_and_empty_fields_fail(void)
{
    Fields f;
    f.session = Bytes(65, 1);
    TEST_ASSERT_FALSE(parses(build(f)));
    f.session = Bytes();
    TEST_ASSERT_FALSE(parses(build(f)));
    f = Fields{};
    f.session = Bytes(64, 1);
    TEST_ASSERT_TRUE(parses(build(f)));

    f = Fields{};
    f.user = std::string(33, 'u');
    TEST_ASSERT_FALSE(parses(build(f)));
    f.user = std::string(32, 'u');
    TEST_ASSERT_TRUE(parses(build(f)));
    f.user = "";
    TEST_ASSERT_FALSE(parses(build(f)));

    f = Fields{};
    f.pubkey = Bytes(193, 7);
    TEST_ASSERT_FALSE(parses(build(f)));

    // A length field larger than the rest of the message.
    Bytes b = build(Fields{});
    b[0] = 0xFF;
    TEST_ASSERT_FALSE(parses(b));

    Bytes big(ssh::MSG_MAX + 1, 0);
    TEST_ASSERT_FALSE(parses(big));
}

static void test_user_must_be_printable(void)
{
    Fields f;
    f.user = "ali ce";
    TEST_ASSERT_FALSE(parses(build(f)));
    f.user = std::string("ali\nce");
    TEST_ASSERT_FALSE(parses(build(f)));
    f.user = std::string("ali\x7f", 4);
    TEST_ASSERT_FALSE(parses(build(f)));
}

static void test_algo_and_pubkey_must_match_key(void)
{
    ssh::UserauthRequest req;

    Fields f;
    f.algo = "sk-ssh-ed25519@openssh.com";
    Bytes b = build(f);
    TEST_ASSERT_TRUE(ssh::parseUserauthRequest(b.data(), b.size(), req));
    TEST_ASSERT_FALSE(ssh::requestMatchesKey(req, ed25519Key()));

    f = Fields{};
    SshKey other = ed25519Key();
    other.pub[0] ^= 1;
    f.pubkey = pubkeyBlob(other);
    b = build(f);
    TEST_ASSERT_TRUE(ssh::parseUserauthRequest(b.data(), b.size(), req));
    TEST_ASSERT_FALSE(ssh::requestMatchesKey(req, ed25519Key()));

    // rsa-sha2-256 naming an Ed25519 key blob.
    f = Fields{};
    f.algo = "rsa-sha2-256";
    b = build(f);
    TEST_ASSERT_TRUE(ssh::parseUserauthRequest(b.data(), b.size(), req));
    TEST_ASSERT_FALSE(ssh::requestMatchesKey(req, ed25519Key()));
}

static void test_sk_keys_match_with_application(void)
{
    ssh::UserauthRequest req;
    for (const SshKey& k : {skEd25519Key(), skP256Key()}) {
        Fields f;
        f.algo = ssh::algoName(k.algo);
        f.pubkey = pubkeyBlob(k);
        const Bytes b = build(f);
        TEST_ASSERT_TRUE(ssh::parseUserauthRequest(b.data(), b.size(), req));
        TEST_ASSERT_TRUE(ssh::requestMatchesKey(req, k));

        SshKey otherApp = k;
        std::strcpy(otherApp.application, "ssh:other");
        TEST_ASSERT_FALSE(ssh::requestMatchesKey(req, otherApp));
    }
}

static void test_pubkey_blob_layouts(void)
{
    uint8_t out[ssh::PUBKEY_BLOB_MAX];
    for (const SshKey& k : {ed25519Key(), skEd25519Key(), skP256Key()}) {
        const Bytes expected = pubkeyBlob(k);
        const size_t n = ssh::buildPubkeyBlob(k, out, sizeof(out));
        TEST_ASSERT_EQUAL(expected.size(), n);
        TEST_ASSERT_EQUAL_MEMORY(expected.data(), out, n);
        TEST_ASSERT_EQUAL(0, ssh::buildPubkeyBlob(k, out, n - 1));
    }
    SshKey noApp = skEd25519Key();
    noApp.application[0] = '\0';
    TEST_ASSERT_EQUAL(0, ssh::buildPubkeyBlob(noApp, out, sizeof(out)));
    SshKey badPoint = skP256Key();
    badPoint.pub[0] = 0x02;
    TEST_ASSERT_EQUAL(0, ssh::buildPubkeyBlob(badPoint, out, sizeof(out)));
}

namespace {

std::vector<std::string> promptLines(const ssh::PromptParts& parts)
{
    char out[512];
    ssh::buildPrompt(parts, out, sizeof(out));
    std::vector<std::string> lines;
    std::string text(out);
    size_t start = 0;
    for (size_t nl; (nl = text.find('\n', start)) != std::string::npos; start = nl + 1) {
        lines.push_back(text.substr(start, nl - start));
    }
    return lines;
}

}  // namespace

static void test_prompt_puts_key_first_and_names_plugin_and_id(void)
{
    const auto lines = promptLines({"FIDO2 key", "ssh:work", "SSH login as:", "root", "Plugin:",
                                    "SSH", "ssh"});
    TEST_ASSERT_EQUAL(5, lines.size());
    TEST_ASSERT_EQUAL_STRING("FIDO2 key ssh:work", lines[0].c_str());
    TEST_ASSERT_EQUAL_STRING("SSH login as:", lines[1].c_str());
    TEST_ASSERT_EQUAL_STRING("root", lines[2].c_str());
    TEST_ASSERT_EQUAL_STRING("Plugin: SSH", lines[3].c_str());
    TEST_ASSERT_EQUAL_STRING("(ssh)", lines[4].c_str());

    const auto gpg = promptLines({"OpenPGP auth key", "", "SSH login as:", "alice", "Plugin:",
                                  "Term", "term"});
    TEST_ASSERT_EQUAL_STRING("OpenPGP auth key", gpg[0].c_str());
}

static void test_prompt_falls_back_to_id_and_cuts_long_lines(void)
{
    const std::string longApp = "ssh:" + std::string(80, 'a');
    const std::string longName(80, 'n');
    const std::string id(32, 'i');
    auto lines = promptLines({"FIDO2 key", longApp.c_str(), "SSH login as:",
                              std::string(32, 'u').c_str(), "Plugin:", longName.c_str(), id.c_str()});
    TEST_ASSERT_EQUAL(5, lines.size());
    for (const auto& l : lines) TEST_ASSERT_TRUE(l.size() <= ssh::PROMPT_LINE_CHARS);
    TEST_ASSERT_EQUAL(0, lines[0].rfind("FIDO2 key ssh:", 0));
    TEST_ASSERT_EQUAL_STRING(("(" + id + ")").c_str(), lines[4].c_str());

    lines = promptLines({"OpenPGP auth key", "", "SSH login as:", "bob", "Plugin:", "", "evil"});
    TEST_ASSERT_EQUAL_STRING("Plugin: evil", lines[3].c_str());
}

int main(int, char**)
{
    UNITY_BEGIN();
    RUN_TEST(test_valid_request_parses);
    RUN_TEST(test_every_truncation_fails);
    RUN_TEST(test_trailing_bytes_fail);
    RUN_TEST(test_wrong_message_type_fails);
    RUN_TEST(test_wrong_service_or_method_fails);
    RUN_TEST(test_boolean_must_be_true);
    RUN_TEST(test_oversize_and_empty_fields_fail);
    RUN_TEST(test_user_must_be_printable);
    RUN_TEST(test_algo_and_pubkey_must_match_key);
    RUN_TEST(test_sk_keys_match_with_application);
    RUN_TEST(test_pubkey_blob_layouts);
    RUN_TEST(test_prompt_puts_key_first_and_names_plugin_and_id);
    RUN_TEST(test_prompt_falls_back_to_id_and_cuts_long_lines);
    return UNITY_END();
}
