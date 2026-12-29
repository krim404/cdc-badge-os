/**
 * \file
 * \brief Checks the host implementation of the hash functions of
 *        cdc_core/Crypto.h (fakes/CryptoFake.h), which other host tests rely
 *        on, against the vectors the badge self test runs (DBG CRYPTO).
 */

#include "../fakes/CryptoFake.h"
#include "../../../components/agent_debug/src/CryptoVectors.h"

#include <cstring>
#include <unity.h>

using namespace cdc::agent_debug::vectors;
namespace crypto = cdc::crypto;
using crypto::Hash;

void setUp(void) { crypto_fake::g_fail = false; }
void tearDown(void) {}

static const uint8_t* bytes(const char* text) { return reinterpret_cast<const uint8_t*>(text); }

static void test_sha_vectors(void) {
    uint8_t out[32];
    TEST_ASSERT_TRUE(crypto::hash(Hash::Sha1, SHA_ABC, 3, out));
    TEST_ASSERT_EQUAL_HEX8_ARRAY(SHA1_ABC.data(), out, 20);
    TEST_ASSERT_TRUE(crypto::sha256(SHA_ABC, 3, out));
    TEST_ASSERT_EQUAL_HEX8_ARRAY(SHA256_ABC.data(), out, 32);
    TEST_ASSERT_TRUE(crypto::sha256(nullptr, 0, out));
    TEST_ASSERT_EQUAL_HEX8_ARRAY(SHA256_EMPTY.data(), out, 32);
}

// FIPS 180-4 two-block message (56 bytes, the length field needs a block of its
// own), in one part and in parts across the block border.
static void test_sha_padding_and_parts(void) {
    static const char msg[] = "abcdbcdecdefdefgefghfghighijhijkijkljklmklmnlmnomnopnopq";
    static constexpr auto SHA1 = hex("84983e441c3bd26ebaae4aa1f95129e5e54670f1");
    static constexpr auto SHA256 = hex("248d6a61d20638b8e5c026930c3e6039a33ce45964ff2167f6ecedd419db06c1");
    uint8_t out[32];
    TEST_ASSERT_TRUE(crypto::hash(Hash::Sha1, msg, 56, out));
    TEST_ASSERT_EQUAL_HEX8_ARRAY(SHA1.data(), out, 20);
    TEST_ASSERT_TRUE(crypto::sha256(msg, 56, out));
    TEST_ASSERT_EQUAL_HEX8_ARRAY(SHA256.data(), out, 32);

    const std::vector<uint8_t> data(150, 0x5A);
    uint8_t whole[32];
    TEST_ASSERT_TRUE(crypto::sha256(data.data(), data.size(), whole));
    crypto::Hasher h(Hash::Sha256);
    h.update(data.data(), 63);
    h.update(data.data() + 63, 2);
    h.update(data.data() + 65, 85);
    TEST_ASSERT_TRUE(h.finish(out));
    TEST_ASSERT_EQUAL_HEX8_ARRAY(whole, out, 32);
}

static void test_hmac_vectors(void) {
    uint8_t out[32];
    TEST_ASSERT_TRUE(crypto::hmac(Hash::Sha256, HMAC_KEY.data(), HMAC_KEY.size(), bytes(HMAC_DATA), 8, out));
    TEST_ASSERT_EQUAL_HEX8_ARRAY(HMAC_SHA256.data(), out, 32);
    const std::vector<uint8_t> longKey(HMAC_LONG_KEY_LEN, HMAC_LONG_KEY_BYTE);
    TEST_ASSERT_TRUE(crypto::hmac(Hash::Sha256, longKey.data(), longKey.size(), bytes(HMAC_LONG_KEY_DATA),
                                  std::strlen(HMAC_LONG_KEY_DATA), out));
    TEST_ASSERT_EQUAL_HEX8_ARRAY(HMAC_LONG_KEY_SHA256.data(), out, 32);
    TEST_ASSERT_TRUE(crypto::hmac(Hash::Sha256, nullptr, 0, bytes(""), 0, out));
    TEST_ASSERT_EQUAL_HEX8_ARRAY(HMAC_EMPTY_SHA256.data(), out, 32);
}

static void test_failure_leaves_no_digest(void) {
    crypto_fake::g_fail = true;
    static const uint8_t zero[32] = {};
    uint8_t out[32];
    std::memset(out, 0xFF, sizeof(out));
    TEST_ASSERT_FALSE(crypto::sha256(SHA_ABC, 3, out));
    TEST_ASSERT_EQUAL_HEX8_ARRAY(zero, out, 32);
    TEST_ASSERT_FALSE(crypto::hmac(Hash::Sha256, HMAC_KEY.data(), HMAC_KEY.size(), bytes(HMAC_DATA), 8, out));
}

static void test_hkdf_vectors(void) {
    uint8_t out[42];
    TEST_ASSERT_TRUE(crypto::hkdfSha256(HKDF_SALT.data(), HKDF_SALT.size(), HKDF_IKM.data(), HKDF_IKM.size(),
                                        HKDF_INFO.data(), HKDF_INFO.size(), out, sizeof(out)));
    TEST_ASSERT_EQUAL_HEX8_ARRAY(HKDF_OKM.data(), out, sizeof(out));
    TEST_ASSERT_TRUE(crypto::hkdfSha256(nullptr, 0, HKDF_IKM.data(), HKDF_IKM.size(), nullptr, 0, out, sizeof(out)));
    TEST_ASSERT_EQUAL_HEX8_ARRAY(HKDF_OKM_NO_SALT.data(), out, sizeof(out));
}

int main(void) {
    UNITY_BEGIN();
    RUN_TEST(test_sha_vectors);
    RUN_TEST(test_sha_padding_and_parts);
    RUN_TEST(test_hmac_vectors);
    RUN_TEST(test_failure_leaves_no_digest);
    RUN_TEST(test_hkdf_vectors);
    return UNITY_END();
}
