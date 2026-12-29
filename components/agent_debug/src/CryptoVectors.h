/**
 * \file CryptoVectors.h
 * \brief Known-answer vectors for cdc_core/Crypto.h and cdc_core/Rsa.h.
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

// RFC 4493 section 4: AES-CMAC of the first 0, 16, 40 and 64 bytes of the message.
inline constexpr auto CMAC_KEY = hex("2b7e151628aed2a6abf7158809cf4f3c");
inline constexpr auto CMAC_MESSAGE =
    hex("6bc1bee22e409f96e93d7e117393172aae2d8a571e03ac9c9eb76fac45af8e51"
        "30c81c46a35ce411e5fbc1191a0a52eff69f2445df4f9b17ad2b417be66c3710");
inline constexpr auto CMAC_0 = hex("bb1d6929e95937287fa37d129b756746");
inline constexpr auto CMAC_16 = hex("070a16b46b4d4144f79bdd9dd04a287c");
inline constexpr auto CMAC_40 = hex("dfa66747de9ae63030ca32611497c827");
inline constexpr auto CMAC_64 = hex("51f0bebf7e3b9d92fc49741779363cfe");

// NIST CAVP, ANSI X9.63 KDF with SHA-256, 192-bit secret, 1024-bit key data, first 80 bytes.
inline constexpr auto X963_SECRET = hex("22518b10e70f2a3f243810ae3254139efbee04aa57c7af7d");
inline constexpr auto X963_INFO = hex("75eef81aa3041e33b80971203d2c0c52");
inline constexpr auto X963_KEY =
    hex("c498af77161cc59f2962b9a713e2b215152d139766ce34a776df11866a69bf2e"
        "52a13d9c7c6fc878c50c5ea0bc7b00e0da2447cfd874f6cf92f30d0097111485"
        "500c90c3af8b487872d04685d14c8d1d");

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

// NIST SP 800-38A F.1.3: AES-192, first block of AES_PLAIN.
inline constexpr auto AES192_KEY = hex("8e73b0f7da0e6452c810f32b809079e562f8ead2522c6b7b");
inline constexpr auto AES192_ECB = hex("bd334f1d6e45f25ff712a214571fa5cc");

// RFC 6979 A.2.6: P-384 with SHA-384 of "sample".
inline constexpr auto P384_SCALAR =
    hex("6b9d3dad2e1b8c1c05b19875b6659f4de23c3b667bf297ba9aa47740787137d896d5724e4c70a825f872c9ea60d2edf5");
inline constexpr auto P384_POINT =
    hex("04ec3a4e415b4e19a4568618029f427fa5da9a8bc4ae92e02e06aae5286b300c64def8f0ea9055866064a254515480bc"
        "138015d9b72d7d57244ea8ef9ac0c621896708a59367f9dfb9f54ca84b3f1c9db1288b231c3ae0d4fe7344fd25332647"
        "20");
inline constexpr auto P384_DIGEST =
    hex("9a9083505bc92276aec4be312696ef7bf3bf603f4bbd381196a029f340585312313bca4a9b5b890efee42c77b1ee25fe");
inline constexpr auto P384_SIGNATURE =
    hex("94edbb92a5ecb8aad4736e56c691916b3f88140666ce9fa73d64c4ea95ad133c81a648152e44acf96e36dd1e80fabe46"
        "99ef4aeb15f178cea1fe40db2603138f130e740a19624526203b6351d0a3a94fa329c145786e679e7b82c71a38628ac8");
inline constexpr auto P384_ORDER =
    hex("ffffffffffffffffffffffffffffffffffffffffffffffffc7634d81f4372ddf581a0db248b0a77aecec196accc52973");

// RFC 5903 section 8.2: ECDH on P-384.
inline constexpr auto ECDH384_SCALAR =
    hex("099f3c7034d4a2c699884d73a375a67f7624ef7c6b3c0f160647b67414dce655e35b538041e649ee3faef896783ab194");
inline constexpr auto ECDH384_PEER =
    hex("04e558dbef53eecde3d3fccfc1aea08a89a987475d12fd950d83cfa41732bc509d0d1ac43a0336def96fda41d0774a35"
        "71dcfbec7aacf3196472169e838430367f66eebe3c6e70c416dd5f0c68759dd1fff83fa40142209dff5eaad96db9e638"
        "6c");
inline constexpr auto ECDH384_SHARED_X =
    hex("11187331c279962d93d604243fd592cb9d0a926f422e47187521287e7156c5c4d603135569b9e9d09cf5d4a270f59746");

// RFC 7748 section 5.2 (first vector) and the key pair of Alice in section 6.1.
inline constexpr auto X25519_SCALAR = hex("a546e36bf0527c9d3b16154b82465edd62144c0ac1fc5a18506a2244ba449ac4");
inline constexpr auto X25519_PEER = hex("e6db6867583030db3594c1a424b15f7c726624ec26b3353b10a903a6d0ab1c4c");
inline constexpr auto X25519_SHARED = hex("c3da55379de9c6908e94ea4df28d084f32eccf03491c71f754b4075577a28552");
inline constexpr auto X25519_ALICE = hex("77076d0a7318a57d3c16c17251b26645df4c2f87ebc0992ab177fba51db92c2a");
inline constexpr auto X25519_ALICE_PUBLIC = hex("8520f0098930a754748b7ddcb43ef75a0dbf3a0d26381af4eba4a98eaa9b4e6a");
// Points of small order: 0, 1 and a point of order 8.
inline constexpr std::array<uint8_t, 32> X25519_ZERO{};
inline constexpr std::array<uint8_t, 32> X25519_ONE{1};
inline constexpr auto X25519_ORDER_8 = hex("e0eb7a7c3b41b8ae1656e3faf19fc46ada098deb9c32b1fd866205165f49b800");

// RFC 8032 section 7.1, tests 1 (empty message) and 3.
inline constexpr auto ED25519_EMPTY_SEED = hex("9d61b19deffd5a60ba844af492ec2cc44449c5697b326919703bac031cae7f60");
inline constexpr auto ED25519_EMPTY_PUBLIC = hex("d75a980182b10ab7d54bfed3c964073a0ee172f3daa62325af021a68f707511a");
inline constexpr auto ED25519_EMPTY_SIGNATURE =
    hex("e5564300c360ac729086e2cc806e828a84877f1eb8e5d974d873e065224901555fb8821590a33bacc61e39701cf9b46b"
        "d25bf5f0595bbe24655141438e7a100b");
inline constexpr auto ED25519_SEED = hex("c5aa8df43f9f837bedb7442f31dcb7b166d38535076f094b85ce3a2e0b4458f7");
inline constexpr auto ED25519_PUBLIC = hex("fc51cd8e6218a1a38da47ed00230f0580816ed13ba3303ac5deb911548908025");
inline constexpr auto ED25519_MESSAGE = hex("af82");
inline constexpr auto ED25519_SIGNATURE =
    hex("6291d657deec24024827e69c3abe01a30ce548a284743a445e3680d7db5ac3ac18ff9b538d16f290ae67f760984dc659"
        "4a7c15e9716ed28dc027beceea1ec40a");

/** \brief An RSA key with exponent 65537 and one raw private operation. */
template <size_t N>
struct RsaVector {
    std::array<uint8_t, N / 2> p, q, dp, dq, qinv;
    std::array<uint8_t, N> n, in, out;
};

// Keys made for this test only; `out` = in^d mod n was computed independently.
inline constexpr RsaVector<128> RSA_1024 = {
    hex("e5af0324c2b552dddb5c98de1db1c46a21d10316b25eefe0afc4628aca0ef0dc76eea10e0fdd52b172b3746850ae3ea0"
        "27ab38a02ff466437b140a538e0abb39"),
    hex("de53347f5db5bca478cab13352da30bbbb143fb97a3e07d5804c677ccc5cec76f24d944ad1a7d7e745646b61c940810f"
        "66198a0274b047107619212120eb6177"),
    hex("0f1ae1640b820d3f15ec1309987e56627c72d87727a7e2b2ae1c8636866f511bce9e86ecfbd21c5c1b24fe24d6197f78"
        "dce2ffc8591f0392b08772de67db00d1"),
    hex("839454f6a87c7dc80da1509ca28575e0358977698b9a98c2582b5ff8316f3197f831c7f93bfa0d42d803e5b5bb094d18"
        "d3017c77959e1a80f89448d2358c7963"),
    hex("3075e92ae08897bfd5d334541f149fea547e0f29a518a5d71dfdef79b6b32e429119f3ae2ebc710fdb74cb2d1826ad7e"
        "a70ff2b91dff9e229c663af32fb3741e"),
    hex("c7786b91b84e07915978089aa7f7fb0a197c5125cf54533bf06164002b2eb3574ed607e479a40e430a662101cf5c12eb"
        "aae6ce678dca3263df8d20afa1db5dea2d0222462f1d2440efa3519485ccc92647d2a4b281f59688dbf9a57039fefc8b"
        "c26dc17595349d44c92242ca9a51a99532984052930405adfac4ac431540a07f"),
    hex("00010102030405060708090a0b0c0d0e0f101112131415161718191a1b1c1d1e1f202122232425262728292a2b2c2d2e"
        "2f303132333435363738393a3b3c3d3e3f404142434445464748494a4b4c4d4e4f505152535455565758595a5b5c5d5e"
        "5f606162636465666768696a6b6c6d6e6f707172737475767778797a7b7c7d7e"),
    hex("2282305343ccb2c0167dccfb491fcf0e74e0625a35c43a91c89e9f3e5c6a7b4eb8f0999a87d206ce0e2f88ae429cb83b"
        "bdc74c8db0fedfa89bc1807567e3309698f846cd5f5ae2b5097bd7cbc06f4e9a098394f7db2ea93288bf5294a025561e"
        "69cea6d15ce067934153f519ef83a35522d7586d56f22b33237bfa6def465ce5"),
};
inline constexpr RsaVector<256> RSA_2048 = {
    hex("dc4142f6f4ee2373df0ed1e963c5e4ef61efd03a5d0c14ef914ec589cbcdbc089cd53f18cd9a820dabffccd36374ef9f"
        "9006b933088503766b64edc21c8ca833e009e517890045c73307da5ff99d9922b5917c93af151bd7fa67a7aa8dd1595a"
        "bd37ea58d57da5ac8f8245e338127b60c721f7cbd2be54ad2bea95de57ae46af"),
    hex("c19eab95fff37f209c657b290d023d814893a48e488b94e6f973ea012af355866fd0879e79c1175c56cec9629f52a55c"
        "8fddde08fe8b26d89b3758d6e0b39fb08da0d11de6707f187079fbdb22279f89cbbf6fb787dd661bf28ac8eda776cee1"
        "0b84b4d9b143250520d3e369e4b1e6edc1c36dbd23183a10f5456197c2e4bc51"),
    hex("175aa02419626ac5ed7fdfc8147936461fa752f7ed47cbac7f46cff14577e21933aff4c9c77b3b91018cd5061104a427"
        "d218b46871ddd0b92cb7fdf1d81f1df2aa2dc269d56ffef619361af4943e1eafac7ae9afab1fdcdcf0c32ee709b489f9"
        "f2184cb3f0a72afafa18811a8fa67e088bf4d1167e9909d776d19fe47c7d9127"),
    hex("37642a587e61ede3a97a8ad282ab3a674b191a01ae956822f0088e5089361628a0c27a9a06e10bcad9f6ccbc4f3238a6"
        "936df8c07ff9d542309d93e7dd5ee5f77f7d1b763f5fbdac833912a96d4b02a44c4ad72e1d4b6493e83e761f2f42990a"
        "deddb7537417ee765a1ee4377e3abb0317e4cdf7471bfe38adc28c99fb22af11"),
    hex("23d09dc3a932ad492cc47462fe6c0e9074c489edf9a299079d5b3d3d6e88dcfc03bc4b92a0cee1948ea9618038f8fa19"
        "30dbcd042d4312fe0fc79da6e961f13bd44c39e1d6908044f4bff18af0eef02346111dc46b9ed5df21b4afbabc6b0d33"
        "6f790d94a8a211b98b5f49340b74cf75396303bbdf340421362587252e982502"),
    hex("a695b76429002412da4a8a17a5239f23140e9a2473ed071f12fe8b8308494efeccad869c9d2cfca13fbc724c75bcbcec"
        "ca3002d7c9b4dc4a14097373af36729c540817ce8bd2db4f497e22ddf0d99c29e878ec7c58fc9f6a9ea95ba177afbdce"
        "04ae416d5eb340c4407f2f4259b5a1f29cb0df4475a050481f5aa3e9f34ffe480f84f8b971030c8638b413f10f4428ee"
        "4eced0728cc6e23027faf6b00894ba0c17eaa12ffc332ddae16a0b07305372e945c9366453d6a27272b9c2cd0e1d7c2c"
        "83771f3af61c1e100e2acf115d87e8744060888069dd03fd183e358ae7c988bd872e71de72171cd712860ed731bb6b19"
        "228567579739fb786c7fdcbe4be8e15f"),
    hex("0002030a11181f262d343b424950575e656c737a81888f969da4abb2b9c0c7ced5dce3eaf1f8ff060d141b222930373e"
        "454c535a61686f767d848b9299a0a7aeb5bcc3cad1d8dfe6edf4fb020910171e252c333a41484f565d646b727980878e"
        "959ca3aab1b8bfc6cdd4dbe2e9f0f7fe050c131a21282f363d444b525960676e757c838a91989fa6adb4bbc2c9d0d7de"
        "e5ecf3fa01080f161d242b323940474e555c636a71787f868d949ba2a9b0b7bec5ccd3dae1e8eff6fd040b121920272e"
        "353c434a51585f666d747b828990979ea5acb3bac1c8cfd6dde4ebf2f900070e151c232a31383f464d545b626970777e"
        "858c939aa1a8afb6bdc4cbd2d9e0e7ee"),
    hex("7cb3ba7d196e2433be48070eac715485a6f8457796c003714a6a795066a9bdccc306e9bae56d3470a310300bc7ac7e45"
        "b5fb29a4ebcfd8cbf405428510bcb36f066a7f9e08e212fe90f6269e7e0422a91327f150f658c6ac4d538549935081c6"
        "3256a559b551812bae96d2d7a5083401131fa202602d6e1bc29f29704061f025628d54960ba84997344d9415fbccffb8"
        "31b58c56086d0725eeb1e58954f5bb6cebb4c1c4552d373c49c4812d73270f047c77a48bc74dca2575aeb08e035b241e"
        "8764718a0c324257b1736b6f3c260016ee94c3da19a6167a1facfbe064313d077a6cbadc4c277e765cd472c98b97af26"
        "e42792259fbd526eccf6b7ad9ca45a8f"),
};

}  // namespace cdc::agent_debug::vectors
