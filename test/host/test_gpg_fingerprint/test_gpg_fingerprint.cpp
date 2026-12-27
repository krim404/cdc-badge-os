/**
 * \file
 * \brief Host unit test for the OpenPGP public-key bodies and the fingerprint
 *        preimages of fingerprint.cpp.
 *
 * Compiles the real fingerprint.cpp against the host hashes of CryptoFake.h,
 * which also record the hashed bytes. The tests check the ECDH (algorithm 18)
 * public-key body layout, in particular the canonical 515-bit P-256 point MPI
 * that gpg expects when it recomputes a subkey fingerprint, and the exact bytes
 * a version 4 and a version 5 fingerprint hash (RFC 4880 section 12.2; the
 * version 5 key material lengths are those GnuPG 2.5 reports for its version 5
 * keys), and that the fingerprint is their digest. The ECDH computation is not
 * covered here.
 */

#include "../../../components/mod_gpg/src/openpgp/fingerprint.cpp"
#include "../fakes/CryptoFake.h"

#include <cstring>
#include <vector>
#include <unity.h>

using namespace cdc::mod_gpg;

void setUp() {}
void tearDown() {}

// A recognisable 64-byte X||Y point (0x01..0x40).
static void makePoint(uint8_t point[64]) {
    for (int i = 0; i < 64; ++i) point[i] = static_cast<uint8_t>(i + 1);
}

// The full body for a known point and creation time has the exact OpenPGP
// RFC 6637 layout: version, creation time, algo 18, P-256 OID, point MPI, KDF.
static void test_ecdh_body_layout() {
    uint8_t point[64];
    makePoint(point);

    uint8_t out[128];
    const size_t n = buildEcdhPubkeyBody(point, 0x12345678u, out, sizeof(out));

    // 1 (version) + 4 (time) + 1 (algo) + 9 (OID) + 67 (MPI) + 4 (KDF).
    TEST_ASSERT_EQUAL_size_t(86u, n);

    TEST_ASSERT_EQUAL_HEX8(0x04, out[0]);                 // version 4
    TEST_ASSERT_EQUAL_HEX8(0x12, out[1]);                 // created_at, big-endian
    TEST_ASSERT_EQUAL_HEX8(0x34, out[2]);
    TEST_ASSERT_EQUAL_HEX8(0x56, out[3]);
    TEST_ASSERT_EQUAL_HEX8(0x78, out[4]);
    TEST_ASSERT_EQUAL_HEX8(18, out[5]);                   // public-key algo ECDH

    const uint8_t oid[9] = {0x08, 0x2A, 0x86, 0x48, 0xCE, 0x3D, 0x03, 0x01, 0x07};
    TEST_ASSERT_EQUAL_HEX8_ARRAY(oid, &out[6], 9);

    TEST_ASSERT_EQUAL_HEX8(0x04, out[17]);                // uncompressed point prefix
    TEST_ASSERT_EQUAL_HEX8_ARRAY(point, &out[18], 64);    // X||Y verbatim

    const uint8_t kdf[4] = {0x03, 0x01, 0x08, 0x07};      // size, reserved, SHA-256, AES-128
    TEST_ASSERT_EQUAL_HEX8_ARRAY(kdf, &out[82], 4);
}

// The point MPI must declare 515 bits (0x0203), the canonical length gpg uses
// for an uncompressed nistp256 point. 520 (0x0208) breaks subkey verification.
static void test_ecdh_mpi_is_515_bits() {
    uint8_t point[64];
    makePoint(point);

    uint8_t out[128];
    buildEcdhPubkeyBody(point, 0u, out, sizeof(out));

    TEST_ASSERT_EQUAL_HEX8(0x02, out[15]);
    TEST_ASSERT_EQUAL_HEX8(0x03, out[16]);
}

// An undersized output buffer is rejected, not overrun.
static void test_ecdh_body_rejects_small_buffer() {
    uint8_t point[64];
    makePoint(point);

    uint8_t out[85];
    TEST_ASSERT_EQUAL_size_t(0u, buildEcdhPubkeyBody(point, 0u, out, sizeof(out)));
}

// The fingerprint fp is the digest of exactly these bytes.
static void checkDigest(cdc::crypto::Hash hash, const std::vector<uint8_t>& input, const uint8_t* fp) {
    uint8_t digest[32];
    TEST_ASSERT_TRUE(cdc::crypto::hash(hash, input.data(), input.size(), digest));
    TEST_ASSERT_EQUAL_HEX8_ARRAY(digest, fp, cdc::crypto::hashLen(hash));
}

static void appendBe(std::vector<uint8_t>& v, uint32_t value, int bytes) {
    for (int i = bytes - 1; i >= 0; --i) v.push_back(static_cast<uint8_t>(value >> (8 * i)));
}

// A v4 fingerprint hashes 0x99, the 2-byte body length and the body.
static void test_v4_fingerprint_hashes_prefixed_ecdh_body() {
    uint8_t point[64];
    makePoint(point);
    uint8_t body[128];
    const size_t n = buildEcdhPubkeyBody(point, 0xCAFEBABEu, body, sizeof(body));

    uint8_t fp[20];
    TEST_ASSERT_TRUE(calculateFingerprintV4Ecdh(point, 0xCAFEBABEu, fp));
    std::vector<uint8_t> expected = {0x99};
    appendBe(expected, static_cast<uint32_t>(n), 2);
    expected.insert(expected.end(), body, body + n);
    const std::vector<uint8_t> got = crypto_fake::g_hashed;
    TEST_ASSERT_EQUAL_size_t(expected.size(), got.size());
    TEST_ASSERT_EQUAL_HEX8_ARRAY(expected.data(), got.data(), expected.size());
    checkDigest(cdc::crypto::Hash::Sha1, expected, fp);
}

// The Ed25519 primary key body: version 4, time, EdDSA, OID, 263-bit MPI 0x40 || point.
static void test_v4_fingerprint_eddsa_body() {
    uint8_t point[64];
    makePoint(point);
    uint8_t fp[20];
    TEST_ASSERT_TRUE(calculateFingerprintV4(CDC_CURVE_ED25519, point, 32, 0x01020304u, fp));

    std::vector<uint8_t> body = {0x04, 0x01, 0x02, 0x03, 0x04, 22,
                                 0x09, 0x2B, 0x06, 0x01, 0x04, 0x01, 0xDA, 0x47, 0x0F, 0x01,
                                 0x01, 0x07, 0x40};
    body.insert(body.end(), point, point + 32);
    std::vector<uint8_t> expected = {0x99};
    appendBe(expected, static_cast<uint32_t>(body.size()), 2);
    expected.insert(expected.end(), body.begin(), body.end());
    const std::vector<uint8_t> got = crypto_fake::g_hashed;
    TEST_ASSERT_EQUAL_size_t(expected.size(), got.size());
    TEST_ASSERT_EQUAL_HEX8_ARRAY(expected.data(), got.data(), expected.size());
    checkDigest(cdc::crypto::Hash::Sha1, expected, fp);
}

// A v5 fingerprint hashes 0x9A, the 4-byte body length and the version 5 body,
// which carries the 4-byte key material length (Ed25519 45, P-256 76).
static void checkV5Preimage(uint8_t curve, size_t pubLen, uint8_t algo, uint32_t materialLen) {
    uint8_t point[64];
    makePoint(point);
    uint8_t fp[32];
    TEST_ASSERT_TRUE(calculateFingerprintV5(curve, point, pubLen, 0x5F000000u, fp));

    const std::vector<uint8_t> got = crypto_fake::g_hashed;
    const size_t bodyLen = 1 + 4 + 1 + 4 + materialLen;
    TEST_ASSERT_EQUAL_size_t(5 + bodyLen, got.size());
    std::vector<uint8_t> head = {0x9A};
    appendBe(head, static_cast<uint32_t>(bodyLen), 4);
    head.insert(head.end(), {0x05, 0x5F, 0x00, 0x00, 0x00, algo});
    appendBe(head, materialLen, 4);
    TEST_ASSERT_EQUAL_HEX8_ARRAY(head.data(), got.data(), head.size());
    TEST_ASSERT_EQUAL_HEX8_ARRAY(point, got.data() + got.size() - pubLen, pubLen);
    checkDigest(cdc::crypto::Hash::Sha256, got, fp);
}

static void test_v5_fingerprint_preimage_ed25519() { checkV5Preimage(CDC_CURVE_ED25519, 32, 22, 45); }

static void test_v5_fingerprint_preimage_p256() { checkV5Preimage(CDC_CURVE_P256, 64, 19, 76); }

// No fingerprint without a digest.
static void test_fingerprint_fails_with_the_hash() {
    uint8_t point[64];
    makePoint(point);
    uint8_t fp[32];
    crypto_fake::g_fail = true;
    const bool v4 = calculateFingerprintV4(CDC_CURVE_P256, point, 64, 1u, fp);
    const bool v4Ecdh = calculateFingerprintV4Ecdh(point, 1u, fp);
    const bool v5 = calculateFingerprintV5(CDC_CURVE_P256, point, 64, 1u, fp);
    crypto_fake::g_fail = false;
    TEST_ASSERT_FALSE(v4);
    TEST_ASSERT_FALSE(v4Ecdh);
    TEST_ASSERT_FALSE(v5);
}

// The shell names a key by the start of its fingerprint: 16 or more leading hex
// digits, any case, grouped or not. Anything else names no key.
static void test_fingerprint_prefix() {
    uint8_t fp[20];
    for (int i = 0; i < 20; ++i) fp[i] = static_cast<uint8_t>(0xA0 + i);
    TEST_ASSERT_TRUE(fingerprintStartsWith(fp, "A0A1A2A3A4A5A6A7"));
    TEST_ASSERT_TRUE(fingerprintStartsWith(fp, "a0a1a2a3a4a5a6a7a"));
    TEST_ASSERT_TRUE(fingerprintStartsWith(fp, "A0A1 A2A3 A4A5 A6A7 A8A9 AAAB ACAD AEAF B0B1 B2B3"));
    TEST_ASSERT_FALSE(fingerprintStartsWith(fp, ""));
    TEST_ASSERT_FALSE(fingerprintStartsWith(fp, "A0A1A2A3A4A5A6A"));
    TEST_ASSERT_FALSE(fingerprintStartsWith(fp, "A0A1A2A3A4A5A6A8"));
    TEST_ASSERT_FALSE(fingerprintStartsWith(fp, "A0A1A2A3A4A5A6A7x"));
    TEST_ASSERT_FALSE(fingerprintStartsWith(fp, "A0A1A2A3A4A5A6A7A8A9AAABACADAEAFB0B1B2B3B4"));
}

int main() {
    UNITY_BEGIN();
    RUN_TEST(test_ecdh_body_layout);
    RUN_TEST(test_ecdh_mpi_is_515_bits);
    RUN_TEST(test_ecdh_body_rejects_small_buffer);
    RUN_TEST(test_v4_fingerprint_hashes_prefixed_ecdh_body);
    RUN_TEST(test_v4_fingerprint_eddsa_body);
    RUN_TEST(test_v5_fingerprint_preimage_ed25519);
    RUN_TEST(test_v5_fingerprint_preimage_p256);
    RUN_TEST(test_fingerprint_fails_with_the_hash);
    RUN_TEST(test_fingerprint_prefix);
    return UNITY_END();
}
