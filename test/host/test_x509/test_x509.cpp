/**
 * \file
 * \brief Host unit test for the X.509 writer and reader (cdc_core/X509.h).
 *
 * The SubjectPublicKeyInfo values come from another implementation
 * (pyca/cryptography) for the keys of CryptoVectors.h.
 */

#include "../../../components/agent_debug/src/CryptoVectors.h"
#include "../../../components/cdc_core/src/X509.cpp"

#include <algorithm>
#include <vector>

#include <unity.h>

using namespace cdc::x509;
using cdc::agent_debug::vectors::hex;
namespace vectors = cdc::agent_debug::vectors;
using Bytes = std::vector<uint8_t>;

namespace {

constexpr auto INFO_RSA =
    hex("30819f300d06092a864886f70d010101050003818d0030818902818100c7786b91b84e07915978089aa7f7fb0a197c51"
        "25cf54533bf06164002b2eb3574ed607e479a40e430a662101cf5c12ebaae6ce678dca3263df8d20afa1db5dea2d0222"
        "462f1d2440efa3519485ccc92647d2a4b281f59688dbf9a57039fefc8bc26dc17595349d44c92242ca9a51a995329840"
        "52930405adfac4ac431540a07f0203010001");
constexpr auto INFO_P256 =
    hex("3059301306072a8648ce3d020106082a8648ce3d0301070342000460fed4ba255a9d31c961eb74c6356d68c049b8923b"
        "61fa6ce669622e60f29fb67903fe1008b8bc99a41ae9e95628bc64f2f1b20c2d7e9f5177a3c294d4462299");
constexpr auto INFO_P384 =
    hex("3076301006072a8648ce3d020106052b8104002203620004ec3a4e415b4e19a4568618029f427fa5da9a8bc4ae92e02e"
        "06aae5286b300c64def8f0ea9055866064a254515480bc138015d9b72d7d57244ea8ef9ac0c621896708a59367f9dfb9"
        "f54ca84b3f1c9db1288b231c3ae0d4fe7344fd2533264720");
constexpr auto INFO_ED25519 =
    hex("302a300506032b6570032100fc51cd8e6218a1a38da47ed00230f0580816ed13ba3303ac5deb911548908025");
constexpr auto INFO_X25519 =
    hex("302a300506032b656e0321008520f0098930a754748b7ddcb43ef75a0dbf3a0d26381af4eba4a98eaa9b4e6a");

constexpr uint8_t EXPONENT[] = {0x01, 0x00, 0x01};

template <size_t N>
Span view(const std::array<uint8_t, N>& a) { return {a.data(), a.size()}; }

Bytes bytes(Span s) { return Bytes(s.data, s.data + s.len); }

Bytes name(const char* cn) {
    Bytes out(100);
    size_t len = out.size();
    TEST_ASSERT_TRUE(commonName(cn, out.data(), &len));
    out.resize(len);
    return out;
}

Bytes s_tbs;           ///< What the signer got.
bool s_signs = true;

bool fakeSign(void* ctx, const uint8_t* tbs, size_t len, uint8_t* sig, size_t* sigLen) {
    s_tbs.assign(tbs, tbs + len);
    *sigLen = *static_cast<size_t*>(ctx);
    std::memset(sig, 0xA5, *sigLen);
    return s_signs;
}

/** \brief A P-256 certificate with two extensions; empty when it is not built. */
Bytes certificate(KeyType signer, size_t capacity = 2000, size_t sigLen = 70) {
    const Bytes issuer = name("Test CA");
    const Bytes subject = name("Test 9a");
    static constexpr uint8_t SERIAL[] = {0x00, 0x81, 0x02};
    static constexpr uint8_t OID_BASIC[] = {0x55, 0x1D, 0x13};
    static constexpr uint8_t OID_OTHER[] = {0x2A, 0x03};
    static constexpr uint8_t BASIC[] = {0x30, 0x00};
    static constexpr uint8_t OTHER[] = {0x05, 0x04, 0x03};
    const Extension extensions[] = {{{OID_BASIC, 3}, true, {BASIC, 2}}, {{OID_OTHER, 2}, false, {OTHER, 3}}};
    const Certificate cert = {{SERIAL, sizeof(SERIAL)},
                              {issuer.data(), issuer.size()},
                              {subject.data(), subject.size()},
                              {KeyType::P256, view(vectors::P256_POINT)},
                              extensions,
                              2};
    Bytes out(capacity);
    size_t len = capacity;
    if (!build(cert, signer, fakeSign, &sigLen, out.data(), &len)) return {};
    out.resize(len);
    return out;
}

}  // namespace

void setUp() { s_signs = true; }
void tearDown() {}

static void test_public_key_info() {
    const struct {
        PublicKey key;
        Span expected;
    } cases[] = {
        {{KeyType::Rsa, view(vectors::RSA_1024.n), {EXPONENT, 3}}, view(INFO_RSA)},
        {{KeyType::P256, view(vectors::P256_POINT)}, view(INFO_P256)},
        {{KeyType::P384, view(vectors::P384_POINT)}, view(INFO_P384)},
        {{KeyType::Ed25519, view(vectors::ED25519_PUBLIC)}, view(INFO_ED25519)},
        {{KeyType::X25519, view(vectors::X25519_ALICE_PUBLIC)}, view(INFO_X25519)},
    };
    for (const auto& c : cases) {
        uint8_t buf[200];
        DerWriter w(buf, sizeof(buf));
        writePublicKeyInfo(w, c.key);
        TEST_ASSERT_TRUE(w.ok());
        TEST_ASSERT_TRUE(Bytes(w.data(), w.data() + w.size()) == bytes(c.expected));
        DerWriter small(buf, c.expected.len - 1);
        writePublicKeyInfo(small, c.key);
        TEST_ASSERT_FALSE(small.ok());
    }
}

// Certificate of certificate(KeyType::P256), read back with pyca/cryptography.
constexpr auto CERTIFICATE =
    hex("308201303081d8a0030201020203008102300a06082a8648ce3d04030230123110300e06035504030c07546573742043"
        "413020170d3236303130313030303030305a180f39393939313233313233353935395a30123110300e06035504030c07"
        "546573742039613059301306072a8648ce3d020106082a8648ce3d0301070342000460fed4ba255a9d31c961eb74c635"
        "6d68c049b8923b61fa6ce669622e60f29fb67903fe1008b8bc99a41ae9e95628bc64f2f1b20c2d7e9f5177a3c294d446"
        "2299a31b3019300c0603551d130101ff04023000300906022a030403050403300a06082a8648ce3d040302034700a5a5"
        "a5a5a5a5a5a5a5a5a5a5a5a5a5a5a5a5a5a5a5a5a5a5a5a5a5a5a5a5a5a5a5a5a5a5a5a5a5a5a5a5a5a5a5a5a5a5a5a5"
        "a5a5a5a5a5a5a5a5a5a5a5a5a5a5a5a5a5a5a5a5");

static void test_certificate_bytes() {
    TEST_ASSERT_TRUE(certificate(KeyType::P256) == bytes(view(CERTIFICATE)));
}

static void test_certificate_parts() {
    for (KeyType signer : {KeyType::P256, KeyType::P384, KeyType::Ed25519, KeyType::Rsa}) {
        const Bytes cert = certificate(signer, 2000, SIGNATURE_MAX);
        View parts;
        TEST_ASSERT_TRUE(parse(cert.data(), cert.size(), &parts));
        TEST_ASSERT_TRUE(bytes(parts.subject) == name("Test 9a"));
        TEST_ASSERT_TRUE(bytes(parts.publicKeyInfo) == bytes(view(INFO_P256)));
        // The signer got exactly the first element of the certificate.
        TEST_ASSERT_TRUE(std::search(cert.begin(), cert.end(), s_tbs.begin(), s_tbs.end()) == cert.begin() + 4);
    }
}

static void test_build_failures() {
    TEST_ASSERT_TRUE(certificate(KeyType::X25519).empty());
    const size_t len = certificate(KeyType::P256).size();
    TEST_ASSERT_EQUAL_size_t(len, certificate(KeyType::P256, len).size());
    for (size_t cap = 0; cap < len; ++cap) TEST_ASSERT_TRUE(certificate(KeyType::P256, cap).empty());
    s_signs = false;
    TEST_ASSERT_TRUE(certificate(KeyType::P256).empty());
}

static void test_parse_refuses_malformed() {
    const Bytes cert = certificate(KeyType::P256);
    View parts;
    // Every truncation, copied so that a read past the end leaves the buffer.
    for (size_t len = 0; len < cert.size(); ++len) {
        const Bytes cut(cert.begin(), cert.begin() + len);
        TEST_ASSERT_FALSE(parse(cut.data(), cut.size(), &parts));
    }
    Bytes longer = cert;
    longer.push_back(0);
    TEST_ASSERT_FALSE(parse(longer.data(), longer.size(), &parts));
    // A changed byte never makes a part leave the certificate.
    for (size_t i = 0; i < cert.size(); ++i) {
        for (uint8_t value : {0x00, 0x7F, 0x80, 0x82, 0x84, 0xFF}) {
            Bytes changed = cert;
            changed[i] = value;
            if (!parse(changed.data(), changed.size(), &parts)) continue;
            for (Span s : {parts.subject, parts.publicKeyInfo}) {
                TEST_ASSERT_TRUE(s.data > changed.data() && s.data + s.len < changed.data() + changed.size());
            }
        }
    }
}

static void test_ecdsa_signature() {
    uint8_t rs[96] = {};
    rs[0] = 0x80;   // r: high bit set, needs a zero in front
    rs[47] = 0x01;
    rs[49] = 0x7F;  // s: leading zero dropped, no zero needed
    uint8_t out[110];
    size_t len = sizeof(out);
    TEST_ASSERT_TRUE(ecdsaSignature(rs, 96, out, &len));
    TEST_ASSERT_EQUAL_size_t(2 + 2 + 49 + 2 + 47, len);
    const uint8_t head[] = {0x30, 100, 0x02, 49, 0x00, 0x80};
    TEST_ASSERT_EQUAL_HEX8_ARRAY(head, out, sizeof(head));
    const uint8_t second[] = {0x02, 47, 0x7F};
    TEST_ASSERT_EQUAL_HEX8_ARRAY(second, out + 53, sizeof(second));
    const uint8_t zero[64] = {};
    len = sizeof(out);
    TEST_ASSERT_TRUE(ecdsaSignature(zero, 64, out, &len));
    const uint8_t expected[] = {0x30, 6, 0x02, 1, 0, 0x02, 1, 0};
    TEST_ASSERT_EQUAL_size_t(sizeof(expected), len);
    TEST_ASSERT_EQUAL_HEX8_ARRAY(expected, out, len);
    len = 101;
    TEST_ASSERT_FALSE(ecdsaSignature(rs, 96, out, &len));
}

static void test_chain_fields() {
    constexpr uint8_t OID_BASIC[] = {0x55, 0x1D, 0x13};
    constexpr uint8_t OID_ABSENT[] = {0x55, 0x1D, 0x0F};
    Bytes cert = certificate(KeyType::P256);
    View parts;
    TEST_ASSERT_TRUE(parse(cert.data(), cert.size(), &parts));
    TEST_ASSERT_TRUE(bytes(parts.tbs) == s_tbs);
    TEST_ASSERT_TRUE(bytes(parts.serial) == Bytes({0x00, 0x81, 0x02}));
    TEST_ASSERT_TRUE(Bytes(p256Point(parts.publicKeyInfo), p256Point(parts.publicKeyInfo) + 65) ==
                     bytes(view(vectors::P256_POINT)));
    TEST_ASSERT_NULL(p256Point(view(INFO_P384)));
    TEST_ASSERT_NULL(p256Point(view(INFO_ED25519)));
    Span value;
    TEST_ASSERT_TRUE(extension(parts, {OID_BASIC, 3}, &value) && bytes(value) == Bytes({0x30, 0x00}));
    TEST_ASSERT_TRUE(extension(parts, {OID_ABSENT, 3}, &value) && value.len == 0);
    uint8_t pathLen = 0;
    TEST_ASSERT_FALSE(isAuthority(parts, &pathLen));  // cA is FALSE by default
    uint8_t rs[64];
    TEST_ASSERT_FALSE(ecdsaSha256Signature(parts, rs, 32));  // no signature value

    // A CA extension in place of the last one, with and without a path length.
    const auto authority = [&](const Bytes& constraints) {
        const Extension ca = {{OID_BASIC, 3}, true, {constraints.data(), constraints.size()}};
        const Certificate source = {{OID_BASIC, 3}, parts.subject, parts.subject,
                                    {KeyType::P256, view(vectors::P256_POINT)}, &ca, 1};
        Bytes out(1000);
        size_t len = out.size();
        size_t sigLen = 8;
        TEST_ASSERT_TRUE(build(source, KeyType::P256, fakeSign, &sigLen, out.data(), &len));
        View v;
        return parse(out.data(), len, &v) && isAuthority(v, &pathLen);
    };
    TEST_ASSERT_TRUE(authority({0x30, 0x03, 0x01, 0x01, 0xFF}) && pathLen == UINT8_MAX);
    TEST_ASSERT_TRUE(authority({0x30, 0x06, 0x01, 0x01, 0xFF, 0x02, 0x01, 0x02}) && pathLen == 2);
    TEST_ASSERT_FALSE(authority({0x30, 0x03, 0x01, 0x01, 0x00}));
    TEST_ASSERT_FALSE(authority({0x30, 0x06, 0x01, 0x01, 0xFF, 0x02, 0x01, 0x80}));
    TEST_ASSERT_FALSE(authority({0x30, 0x03, 0x01, 0x01, 0xFF, 0x00}));

    // Changed bytes never move a field out of the certificate.
    for (size_t i = 0; i < cert.size(); ++i) {
        for (uint8_t changed : {0x00, 0x7F, 0x80, 0x82, 0xFF}) {
            Bytes copy = cert;
            copy[i] = changed;
            if (!parse(copy.data(), copy.size(), &parts) || !extension(parts, {OID_BASIC, 3}, &value) || value.len == 0) continue;
            TEST_ASSERT_TRUE(value.data > copy.data() && value.data + value.len <= copy.data() + copy.size());
        }
    }
}

static void test_ecdsa_signature_round_trip() {
    for (const uint8_t high : {0x00, 0x7F, 0x80, 0xFF}) {
        uint8_t rs[64] = {};
        rs[0] = high;
        rs[31] = 1;
        rs[32] = high;
        rs[63] = 2;
        uint8_t bits[80] = {0};
        size_t len = sizeof(bits) - 1;
        TEST_ASSERT_TRUE(ecdsaSignature(rs, sizeof(rs), bits + 1, &len));
        View cert;
        cert.algorithm = cert.tbsAlgorithm = signatureAlgorithm(KeyType::P256);
        cert.signature = {bits, len + 1};
        uint8_t out[64];
        TEST_ASSERT_TRUE(ecdsaSha256Signature(cert, out, 32));
        TEST_ASSERT_EQUAL_HEX8_ARRAY(rs, out, sizeof(rs));
        for (size_t cut = 0; cut <= len; ++cut) {
            cert.signature.len = cut;
            TEST_ASSERT_FALSE(ecdsaSha256Signature(cert, out, 32));
        }
        cert.signature.len = len + 1;
        cert.tbsAlgorithm = signatureAlgorithm(KeyType::Rsa);
        TEST_ASSERT_FALSE(ecdsaSha256Signature(cert, out, 32));
    }
}

int main() {
    UNITY_BEGIN();
    RUN_TEST(test_public_key_info);
    RUN_TEST(test_certificate_bytes);
    RUN_TEST(test_certificate_parts);
    RUN_TEST(test_build_failures);
    RUN_TEST(test_parse_refuses_malformed);
    RUN_TEST(test_ecdsa_signature);
    RUN_TEST(test_chain_fields);
    RUN_TEST(test_ecdsa_signature_round_trip);
    return UNITY_END();
}
