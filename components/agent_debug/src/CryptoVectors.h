/**
 * \file CryptoVectors.h
 * \brief Published known-answer vectors for cdc_core/Crypto.h.
 */

#pragma once

#include <array>
#include <cstddef>
#include <cstdint>

namespace cdc::agent_debug::vectors {

constexpr uint8_t hexNibble(char c) {
    return static_cast<uint8_t>(c <= '9' ? c - '0' : c - 'a' + 10);
}

/** \brief Bytes of a lower case hex literal. */
template <size_t N>
constexpr std::array<uint8_t, (N - 1) / 2> hex(const char (&text)[N]) {
    static_assert(N % 2 == 1, "hex text has whole bytes");
    std::array<uint8_t, (N - 1) / 2> out{};
    for (size_t i = 0; i < out.size(); ++i) {
        out[i] = static_cast<uint8_t>(hexNibble(text[2 * i]) << 4 | hexNibble(text[2 * i + 1]));
    }
    return out;
}

// FIPS 180-4: SHA of "abc" and of the empty message.
inline constexpr char SHA_ABC[] = "abc";
inline constexpr auto SHA1_ABC = hex("a9993e364706816aba3e25717850c26c9cd0d89d");
inline constexpr auto SHA256_ABC = hex("ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad");
inline constexpr auto SHA512_ABC =
    hex("ddaf35a193617abacc417349ae20413112e6fa4e89a97ea20a9eeee64b55d39a"
        "2192992a274fc1a836ba3c23a3feebbd454d4423643ce80e2a9ac94fa54ca49f");
inline constexpr auto SHA256_EMPTY = hex("e3b0c44298fc1c149afbf4c8996fb92427ae41e4649b934ca495991b7852b855");

// RFC 4231 test cases 1 and 6 (key longer than a block), and an empty key and message.
inline constexpr auto HMAC_KEY = hex("0b0b0b0b0b0b0b0b0b0b0b0b0b0b0b0b0b0b0b0b");
inline constexpr char HMAC_DATA[] = "Hi There";
inline constexpr auto HMAC_SHA256 = hex("b0344c61d8db38535ca8afceaf0bf12b881dc200c9833da726e9376c2e32cff7");
inline constexpr size_t HMAC_LONG_KEY_LEN = 131;
inline constexpr uint8_t HMAC_LONG_KEY_BYTE = 0xaa;
inline constexpr char HMAC_LONG_KEY_DATA[] = "Test Using Larger Than Block-Size Key - Hash Key First";
inline constexpr auto HMAC_LONG_KEY_SHA256 =
    hex("60e431591ee0b67f0d8a26aacbf5b77f8e0bc6213728c5140546040f0ee37f54");
inline constexpr auto HMAC_EMPTY_SHA256 = hex("b613679a0814d9ec772f95d778c35fc5ff1697c493715653c6c712144292c5ad");

// RFC 5869 test cases 1 and 3 (no salt, no info).
inline constexpr auto HKDF_IKM = hex("0b0b0b0b0b0b0b0b0b0b0b0b0b0b0b0b0b0b0b0b0b0b");
inline constexpr auto HKDF_SALT = hex("000102030405060708090a0b0c");
inline constexpr auto HKDF_INFO = hex("f0f1f2f3f4f5f6f7f8f9");
inline constexpr auto HKDF_OKM =
    hex("3cb25f25faacd57a90434f64d0362f2a2d2d0a90cf1a5a4c5db02d56ecc4c5bf34007208d5b887185865");
inline constexpr auto HKDF_OKM_NO_SALT =
    hex("8da4e775a563c18f715f802a063c5a31b8a11f5c5ee1879ec3454e5f3c738d2d9d201395faa4b61a96c8");

// PBKDF2-HMAC-SHA-256 of "password" and "salt", 32 bytes.
inline constexpr char PBKDF2_PASSWORD[] = "password";
inline constexpr auto PBKDF2_SALT = hex("73616c74");
inline constexpr uint32_t PBKDF2_ITERATIONS = 4096;
inline constexpr auto PBKDF2_KEY = hex("c5e478d59288c841aa530db6845c4c8d962893a001ce4e11a4963873aa98134a");

// NIST SP 800-38A F.1.5 and F.2.5: AES-256, first block.
inline constexpr auto AES_KEY = hex("603deb1015ca71be2b73aef0857d77811f352c073b6108d72d9810a30914dff4");
inline constexpr auto AES_IV = hex("000102030405060708090a0b0c0d0e0f");
inline constexpr auto AES_PLAIN = hex("6bc1bee22e409f96e93d7e117393172a");
inline constexpr auto AES_ECB = hex("f3eed1bdb5d2a03c064b5a7e3db181f8");
inline constexpr auto AES_CBC = hex("f58c4c04d6e5f1ba779eabfb5f7bfbd6");

// GCM specification (McGrew, Viega), test cases 13 and 14: zero key, nonce and plain text.
inline constexpr std::array<uint8_t, 32> GCM_KEY{};
inline constexpr std::array<uint8_t, 12> GCM_IV{};
inline constexpr std::array<uint8_t, 16> GCM_PLAIN{};
inline constexpr auto GCM_CIPHER = hex("cea7403d4d606b6e074ec5d3baf39d18");
inline constexpr auto GCM_TAG = hex("d0d1c8a799996bf0265b98b5d48ab919");
inline constexpr auto GCM_EMPTY_TAG = hex("530f8afbc74536b9a963b4f1c4cb738b");

// NIST SP 800-67 example, first block.
inline constexpr auto TDES_KEY = hex("0123456789abcdef23456789abcdef01456789abcdef0123");
inline constexpr auto TDES_PLAIN = hex("5468652071756663");
inline constexpr auto TDES_CIPHER = hex("a826fd8ce53b855f");

// RFC 6979 A.2.5: P-256 with SHA-256 of "sample".
inline constexpr auto P256_SCALAR = hex("c9afa9d845ba75166b5c215767b1d6934e50c3db36e89b127b8a622b120f6721");
inline constexpr auto P256_POINT =
    hex("0460fed4ba255a9d31c961eb74c6356d68c049b8923b61fa6ce669622e60f29fb6"
        "7903fe1008b8bc99a41ae9e95628bc64f2f1b20c2d7e9f5177a3c294d4462299");
inline constexpr char P256_MESSAGE[] = "sample";
inline constexpr auto P256_SIGNATURE =
    hex("efd48b2aacb6a8fd1140dd9cd45e81d69d2c877b56aaf991c34d0ea84eaf3716"
        "f7cb1c942d657c41d436c7a1b6e29f65f3e900dbb9aff4064dc4ab2f843acda8");
inline constexpr auto P256_ORDER = hex("ffffffff00000000ffffffffffffffffbce6faada7179e84f3b9cac2fc632551");

// RFC 5903 section 8.1: ECDH on P-256.
inline constexpr auto ECDH_SCALAR = hex("c88f01f510d9ac3f70a292daa2316de544e9aab8afe84049c62a9c57862d1433");
inline constexpr auto ECDH_PEER =
    hex("04d12dfb5289c8d4f81208b70270398c342296970a0bccb74c736fc7554494bf63"
        "56fbf3ca366cc23e8157854c13c58d6aac23f046ada30f8353e74f33039872ab");
inline constexpr auto ECDH_SHARED_X = hex("d6840f6b42f6edafd13116e0e12565202fef8e9ece7dce03812464d04b9442de");

}  // namespace cdc::agent_debug::vectors
