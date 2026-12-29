/**
 * \file
 * \brief Host unit test for the hmac-secret input parser, its parameter and
 *        salt length checks, the platform keyAgreement reader and the authData
 *        extension output encoding (CTAP 2.1 12.5, CTAP 2.2 12.8).
 *
 * Direct unit test: compiles the REAL firmware sources
 * components/mod_fido2/src/cbor_helpers.cpp and CtapExtensions.cpp on the host;
 * the neighbouring shims resolve their header includes. The request vector is
 * the map {1: keyAgreement, 2: saltEnc, 3: saltAuth, 4: 2} as python-fido2 2.3
 * encodes it for the "hmac-secret" extension.
 */

#include "../../../components/mod_fido2/src/cbor_helpers.cpp"
#include "../../../components/mod_fido2/src/CtapExtensions.cpp"

#include <cstdint>
#include <cstring>
#include <string>
#include <vector>
#include <unity.h>

using cdc::mod_fido2::encodeExtensionOutputs;
using cdc::mod_fido2::ExtensionOutputs;
using cdc::mod_fido2::hmacSecretCheck;
using cdc::mod_fido2::hmacSecretParse;
using cdc::mod_fido2::hmacSecretSaltsLen;
using cdc::mod_fido2::HmacSecretInput;
using cdc::mod_fido2::kExtensionOutputsMax;
using cdc::mod_fido2::kHmacSecretEncMax;

void setUp(void) {}
void tearDown(void) {}

static std::vector<uint8_t> fromHex(const char* hex) {
    std::vector<uint8_t> out;
    for (size_t i = 0; hex[i] && hex[i + 1]; i += 2) {
        out.push_back(static_cast<uint8_t>(std::stoul(std::string(hex + i, 2), nullptr, 16)));
    }
    return out;
}

/// keyAgreement: EC2, ECDH-ES+HKDF-256, P-256, x = 01..20, y = 21..40.
static const char* const kKeyAgreementHex =
    "a5010203381820012158200102030405060708090a0b0c0d0e0f101112131415161718191a1b1c1d1e1f20"
    "2258202122232425262728292a2b2c2d2e2f303132333435363738393a3b3c3d3e3f40";

/// python-fido2 2.3 hmac-secret input: saltEnc 48 x A5 (protocol 2, one salt), saltAuth 32 x 5A.
static const char* const kPythonFido2InputHex =
    "a401a5010203381820012158200102030405060708090a0b0c0d0e0f101112131415161718191a1b1c1d1e1f20"
    "2258202122232425262728292a2b2c2d2e2f303132333435363738393a3b3c3d3e3f40"
    "025830a5a5a5a5a5a5a5a5a5a5a5a5a5a5a5a5a5a5a5a5a5a5a5a5a5a5a5a5a5a5a5a5a5a5a5a5a5a5a5a5a5a5a5a5a5a5a5a5"
    "0358205a5a5a5a5a5a5a5a5a5a5a5a5a5a5a5a5a5a5a5a5a5a5a5a5a5a5a5a5a5a5a5a"
    "0402";

static bool parse(const std::vector<uint8_t>& bytes, HmacSecretInput* in) {
    cbor_reader_t r;
    cbor_reader_init(&r, bytes.data(), bytes.size());
    return hmacSecretParse(&r, in);
}

/// Appends a CBOR byte string.
static void appendBytes(std::vector<uint8_t>* out, const std::vector<uint8_t>& data) {
    std::vector<uint8_t> buf(data.size() + 9);  // CBOR head of at most 9 bytes
    cbor_writer_t w;
    cbor_writer_init(&w, buf.data(), buf.size());
    cbor_encode_bytes(&w, data.data(), data.size());
    TEST_ASSERT_FALSE(cbor_writer_error(&w));
    out->insert(out->end(), buf.begin(), buf.begin() + cbor_writer_length(&w));
}

/// Input map {1: keyAgreement, 2: saltEnc of `salt_enc_len` bytes, 3: 32-byte saltAuth}, protocol omitted.
static std::vector<uint8_t> inputWithSaltEnc(size_t salt_enc_len) {
    std::vector<uint8_t> out = {0xA3, 0x01};
    const std::vector<uint8_t> key = fromHex(kKeyAgreementHex);
    out.insert(out.end(), key.begin(), key.end());
    out.push_back(0x02);
    appendBytes(&out, std::vector<uint8_t>(salt_enc_len, 0x11));
    out.push_back(0x03);
    appendBytes(&out, std::vector<uint8_t>(32, 0x00));
    return out;
}

// --- python-fido2 request ---

static void test_parse_python_fido2_input(void) {
    HmacSecretInput in;
    TEST_ASSERT_TRUE(parse(fromHex(kPythonFido2InputHex), &in));
    TEST_ASSERT_TRUE(in.has_key);
    TEST_ASSERT_TRUE(in.key_valid);
    TEST_ASSERT_EQUAL_UINT8(0x01, in.key_x[0]);
    TEST_ASSERT_EQUAL_UINT8(0x20, in.key_x[31]);
    TEST_ASSERT_EQUAL_UINT8(0x21, in.key_y[0]);
    TEST_ASSERT_EQUAL_UINT8(0x40, in.key_y[31]);
    TEST_ASSERT_TRUE(in.has_salt_enc);
    TEST_ASSERT_EQUAL_size_t(48, in.salt_enc_len);
    TEST_ASSERT_EQUAL_UINT8(0xA5, in.salt_enc[47]);
    TEST_ASSERT_TRUE(in.has_salt_auth);
    TEST_ASSERT_EQUAL_size_t(32, in.salt_auth_len);
    TEST_ASSERT_EQUAL_UINT64(PIN_PROTOCOL_TWO, in.protocol);
    TEST_ASSERT_EQUAL_UINT8(CTAP2_OK, hmacSecretCheck(in));
    TEST_ASSERT_EQUAL_size_t(32, hmacSecretSaltsLen(in.protocol, in.salt_enc_len));
}

// --- pinUvAuthProtocol default and range (12.5 step 1) ---

static void test_protocol_default_and_range(void) {
    HmacSecretInput in;
    TEST_ASSERT_TRUE(parse(inputWithSaltEnc(32), &in));
    TEST_ASSERT_EQUAL_UINT64(PIN_PROTOCOL_ONE, in.protocol);
    TEST_ASSERT_EQUAL_UINT8(CTAP2_OK, hmacSecretCheck(in));

    in.protocol = PIN_PROTOCOL_TWO;
    TEST_ASSERT_EQUAL_UINT8(CTAP2_OK, hmacSecretCheck(in));
    in.protocol = 3;
    TEST_ASSERT_EQUAL_UINT8(CTAP1_ERR_INVALID_PARAMETER, hmacSecretCheck(in));
    in.protocol = 0;
    TEST_ASSERT_EQUAL_UINT8(CTAP1_ERR_INVALID_PARAMETER, hmacSecretCheck(in));
}

// --- Missing members ---

static void test_missing_members(void) {
    HmacSecretInput full;
    TEST_ASSERT_TRUE(parse(fromHex(kPythonFido2InputHex), &full));

    HmacSecretInput in = full;
    in.has_key = false;
    TEST_ASSERT_EQUAL_UINT8(CTAP2_ERR_MISSING_PARAMETER, hmacSecretCheck(in));
    in = full;
    in.has_salt_enc = false;
    TEST_ASSERT_EQUAL_UINT8(CTAP2_ERR_MISSING_PARAMETER, hmacSecretCheck(in));
    in = full;
    in.has_salt_auth = false;
    TEST_ASSERT_EQUAL_UINT8(CTAP2_ERR_MISSING_PARAMETER, hmacSecretCheck(in));

    // An empty map parses and lacks everything.
    TEST_ASSERT_TRUE(parse(fromHex("a0"), &in));
    TEST_ASSERT_EQUAL_UINT8(CTAP2_ERR_MISSING_PARAMETER, hmacSecretCheck(in));
}

// --- Malformed input ---

static void test_malformed_input(void) {
    HmacSecretInput in;
    TEST_ASSERT_FALSE(parse(fromHex("f5"), &in));                // true instead of a map
    TEST_ASSERT_FALSE(parse(fromHex("a1026161"), &in));          // saltEnc as text
    TEST_ASSERT_FALSE(parse(fromHex("a10442"), &in));            // pinUvAuthProtocol as bytes, truncated
    TEST_ASSERT_FALSE(parse(fromHex("a1616101"), &in));          // text key
    TEST_ASSERT_FALSE(parse(fromHex("a2"), &in));                // map without entries

    // Unknown integer keys are skipped.
    TEST_ASSERT_TRUE(parse(fromHex("a205430102030402"), &in));
    TEST_ASSERT_EQUAL_UINT64(PIN_PROTOCOL_TWO, in.protocol);
}

// --- saltEnc buffer bound ---

static void test_salt_enc_bound(void) {
    HmacSecretInput in;
    // One byte more than the longest valid saltEnc still parses; the length check refuses it.
    TEST_ASSERT_TRUE(parse(inputWithSaltEnc(kHmacSecretEncMax + 1), &in));
    TEST_ASSERT_EQUAL_size_t(0, hmacSecretSaltsLen(PIN_PROTOCOL_TWO, in.salt_enc_len));
    // Longer than the buffer: malformed.
    TEST_ASSERT_FALSE(parse(inputWithSaltEnc(kHmacSecretEncMax + 2), &in));
}

// --- Salt lengths (12.5: one or two 32-byte salts) ---

static void test_salts_len(void) {
    TEST_ASSERT_EQUAL_size_t(32, hmacSecretSaltsLen(PIN_PROTOCOL_ONE, 32));
    TEST_ASSERT_EQUAL_size_t(64, hmacSecretSaltsLen(PIN_PROTOCOL_ONE, 64));
    TEST_ASSERT_EQUAL_size_t(0, hmacSecretSaltsLen(PIN_PROTOCOL_ONE, 0));
    TEST_ASSERT_EQUAL_size_t(0, hmacSecretSaltsLen(PIN_PROTOCOL_ONE, 16));
    TEST_ASSERT_EQUAL_size_t(0, hmacSecretSaltsLen(PIN_PROTOCOL_ONE, 48));
    TEST_ASSERT_EQUAL_size_t(0, hmacSecretSaltsLen(PIN_PROTOCOL_ONE, 80));

    TEST_ASSERT_EQUAL_size_t(32, hmacSecretSaltsLen(PIN_PROTOCOL_TWO, 48));
    TEST_ASSERT_EQUAL_size_t(64, hmacSecretSaltsLen(PIN_PROTOCOL_TWO, 80));
    TEST_ASSERT_EQUAL_size_t(0, hmacSecretSaltsLen(PIN_PROTOCOL_TWO, 10));
    TEST_ASSERT_EQUAL_size_t(0, hmacSecretSaltsLen(PIN_PROTOCOL_TWO, 32));
    TEST_ASSERT_EQUAL_size_t(0, hmacSecretSaltsLen(PIN_PROTOCOL_TWO, 64));
    TEST_ASSERT_EQUAL_size_t(0, hmacSecretSaltsLen(PIN_PROTOCOL_TWO, 96));
}

// --- Platform keyAgreement form (6.5.6) ---

static bool keyValid(const char* hex) {
    const std::vector<uint8_t> bytes = fromHex(hex);
    cbor_reader_t r;
    cbor_reader_init(&r, bytes.data(), bytes.size());
    uint8_t x[32], y[32];
    bool valid = false;
    TEST_ASSERT_TRUE(cbor_read_cose_key_agreement(&r, x, y, &valid));
    return valid;
}

static void test_key_agreement_form(void) {
    TEST_ASSERT_TRUE(keyValid(kKeyAgreementHex));
    // Without alg: accepted (ECDH-ES+HKDF-256 assumed).
    TEST_ASSERT_TRUE(keyValid(
        "a4010220012158200000000000000000000000000000000000000000000000000000000000000000"
        "2258200000000000000000000000000000000000000000000000000000000000000000"));
    // crv P-384.
    TEST_ASSERT_FALSE(keyValid(
        "a4010220022158200000000000000000000000000000000000000000000000000000000000000000"
        "2258200000000000000000000000000000000000000000000000000000000000000000"));
    // alg ES256 instead of ECDH-ES+HKDF-256.
    TEST_ASSERT_FALSE(keyValid(
        "a50102032620012158200000000000000000000000000000000000000000000000000000000000000000"
        "2258200000000000000000000000000000000000000000000000000000000000000000"));
    // y missing.
    TEST_ASSERT_FALSE(keyValid(
        "a4010203381820012158200000000000000000000000000000000000000000000000000000000000000000"));
    // x of 31 bytes.
    TEST_ASSERT_FALSE(keyValid(
        "a50102033818200121581f00000000000000000000000000000000000000000000000000000000000000"
        "2258200000000000000000000000000000000000000000000000000000000000000000"));
}

// --- authData extension outputs (canonical key order) ---

static void assertEncoded(const ExtensionOutputs& ext, const std::vector<uint8_t>& expect) {
    uint8_t out[kExtensionOutputsMax];
    const size_t len = encodeExtensionOutputs(ext, out, sizeof(out));
    TEST_ASSERT_EQUAL_size_t(expect.size(), len);
    TEST_ASSERT_EQUAL_INT(0, std::memcmp(out, expect.data(), len));
}

static void test_extension_outputs(void) {
    uint8_t out[kExtensionOutputsMax];
    TEST_ASSERT_EQUAL_size_t(0, encodeExtensionOutputs(ExtensionOutputs{}, out, sizeof(out)));

    ExtensionOutputs ext = {};
    ext.cred_protect = 2;
    ext.hmac_secret_created = true;
    // {"credProtect": 2, "hmac-secret": true}
    assertEncoded(ext, fromHex("a26b6372656450726f74656374026b686d61632d736563726574f5"));

    const uint8_t enc[48] = {0xEE};
    ExtensionOutputs ga = {};
    ga.hmac_secret = enc;
    ga.hmac_secret_len = sizeof(enc);
    std::vector<uint8_t> expect = fromHex("a16b686d61632d7365637265745830");
    expect.insert(expect.end(), enc, enc + sizeof(enc));
    assertEncoded(ga, expect);

    // The largest output fills kExtensionOutputsMax exactly, in the order
    // credProtect, hmac-secret, minPinLength, hmac-secret-mc.
    const uint8_t mc_out[kHmacSecretEncMax] = {0x77};
    ExtensionOutputs mc = {};
    mc.cred_protect = 3;
    mc.hmac_secret_created = true;
    mc.min_pin_length = 63;
    mc.hmac_secret_mc = mc_out;
    mc.hmac_secret_mc_len = sizeof(mc_out);
    expect = fromHex("a46b6372656450726f74656374036b686d61632d736563726574f56c6d696e50696e4c656e677468183f6e686d61632d7365637265742d6d635850");
    expect.insert(expect.end(), mc_out, mc_out + sizeof(mc_out));
    TEST_ASSERT_EQUAL_size_t(kExtensionOutputsMax, expect.size());
    assertEncoded(mc, expect);

    // A buffer one byte short fails.
    TEST_ASSERT_EQUAL_size_t(0, encodeExtensionOutputs(mc, out, sizeof(out) - 1));
}

int main(int, char**) {
    UNITY_BEGIN();
    RUN_TEST(test_parse_python_fido2_input);
    RUN_TEST(test_protocol_default_and_range);
    RUN_TEST(test_missing_members);
    RUN_TEST(test_malformed_input);
    RUN_TEST(test_salt_enc_bound);
    RUN_TEST(test_salts_len);
    RUN_TEST(test_key_agreement_form);
    RUN_TEST(test_extension_outputs);
    return UNITY_END();
}
