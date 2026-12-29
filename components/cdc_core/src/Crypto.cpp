extern "C" {  // The headers declare C functions without it.
// The PSA driver of the ESP32-S3 has no 24-byte AES keys, so that key length
// uses the private interface of the crypto library. Its headers declare it only
// when included with this macro before any other.
#define MBEDTLS_DECLARE_PRIVATE_IDENTIFIERS
#include <mbedtls/private/aes.h>
#include <mbedtls/constant_time.h>
#include <mbedtls/platform_util.h>
}

#include "cdc_core/Crypto.h"
#include <sodium/crypto_sign_ed25519.h>

#include <algorithm>
#include <cstring>

#if defined(ESP_PLATFORM) && !defined(MBEDTLS_THREADING_C)
#error "The PSA key store is shared by all tasks: CONFIG_MBEDTLS_THREADING_C is required"
#endif
#if defined(ESP_PLATFORM) && !defined(MBEDTLS_PSA_ASSUME_EXCLUSIVE_BUFFERS)
#error "psa_aead_finish() writes to NULL when a buffer copy fails: MBEDTLS_PSA_ASSUME_EXCLUSIVE_BUFFERS is required"
#endif

namespace cdc::crypto {
namespace {

psa_algorithm_t psaHash(Hash hash) {
    return hash == Hash::Sha1 ? PSA_ALG_SHA_1 : hash == Hash::Sha256 ? PSA_ALG_SHA_256 : PSA_ALG_SHA_512;
}

/** Initializes PSA once; the calls after the first are cheap. */
bool ready() { return psa_crypto_init() == PSA_SUCCESS; }

/** A volatile key that is destroyed with its scope. */
class Key {
public:
    Key(psa_key_type_t type, psa_key_usage_t usage, psa_algorithm_t alg, const uint8_t* data, size_t len) {
        psa_key_attributes_t attributes = PSA_KEY_ATTRIBUTES_INIT;
        psa_set_key_type(&attributes, type);
        psa_set_key_usage_flags(&attributes, usage);
        psa_set_key_algorithm(&attributes, alg);
        if (!ready() || psa_import_key(&attributes, data, len, &id_) != PSA_SUCCESS) id_ = PSA_KEY_ID_NULL;
    }
    ~Key() {
        if (id_ != PSA_KEY_ID_NULL) (void)psa_destroy_key(id_);
    }
    Key(const Key&) = delete;
    Key& operator=(const Key&) = delete;
    explicit operator bool() const { return id_ != PSA_KEY_ID_NULL; }
    psa_key_id_t id() const { return id_; }

private:
    psa_key_id_t id_ = PSA_KEY_ID_NULL;
};

constexpr psa_key_type_t NIST_PRIVATE = PSA_KEY_TYPE_ECC_KEY_PAIR(PSA_ECC_FAMILY_SECP_R1);
constexpr psa_key_type_t P256_PUBLIC = PSA_KEY_TYPE_ECC_PUBLIC_KEY(PSA_ECC_FAMILY_SECP_R1);
constexpr psa_key_type_t X25519_PRIVATE = PSA_KEY_TYPE_ECC_KEY_PAIR(PSA_ECC_FAMILY_MONTGOMERY);
/** Longer data goes to the library in parts of this size. */
constexpr size_t PART_LEN = 4096;
constexpr size_t AES192_KEY_LEN = 24;
constexpr int MAX_SCALAR_DRAWS = 8;  ///< A draw is out of range with a chance of about 2^-32.

bool aesCbc(bool encrypt, const uint8_t* key, size_t keyLen, const uint8_t* iv, const uint8_t* in, size_t len,
            uint8_t* out) {
    if (len % AES_BLOCK_LEN != 0) return false;
    if (len == 0) return true;
    const Key k(PSA_KEY_TYPE_AES, encrypt ? PSA_KEY_USAGE_ENCRYPT : PSA_KEY_USAGE_DECRYPT,
                PSA_ALG_CBC_NO_PADDING, key, keyLen);
    if (!k) return false;
    psa_cipher_operation_t op = PSA_CIPHER_OPERATION_INIT;
    size_t done = 0;
    size_t tail = 0;
    const bool ok = (encrypt ? psa_cipher_encrypt_setup(&op, k.id(), PSA_ALG_CBC_NO_PADDING)
                             : psa_cipher_decrypt_setup(&op, k.id(), PSA_ALG_CBC_NO_PADDING)) == PSA_SUCCESS &&
                    psa_cipher_set_iv(&op, iv, AES_BLOCK_LEN) == PSA_SUCCESS &&
                    psa_cipher_update(&op, in, len, out, len, &done) == PSA_SUCCESS &&
                    psa_cipher_finish(&op, out + done, len - done, &tail) == PSA_SUCCESS && done + tail == len;
    (void)psa_cipher_abort(&op);
    if (!ok) wipe(out, len);
    return ok;
}

/** Runs \p len bytes through an AEAD operation; \p done counts the output bytes. */
bool aeadUpdate(psa_aead_operation_t* op, const uint8_t* in, size_t len, uint8_t* out, size_t* done) {
    while (len > 0) {
        const size_t part = std::min(len, PART_LEN);
        size_t written = 0;
        if (psa_aead_update(op, in, part, out + *done, part, &written) != PSA_SUCCESS) return false;
        *done += written;
        in += part;
        len -= part;
    }
    return true;
}

}  // namespace

void wipe(void* data, size_t len) {
    if (data && len) mbedtls_platform_zeroize(data, len);
}

bool equalConstTime(const void* a, const void* b, size_t len) { return mbedtls_ct_memcmp(a, b, len) == 0; }

// Hash ------------------------------------------------------------------------

Hasher::Hasher(Hash hash)
    : len_(hashLen(hash)), ok_(ready() && psa_hash_setup(&op_, psaHash(hash)) == PSA_SUCCESS) {}

Hasher::~Hasher() { (void)psa_hash_abort(&op_); }

void Hasher::update(const void* data, size_t len) {
    const uint8_t* in = static_cast<const uint8_t*>(data);
    while (ok_ && len > 0) {
        const size_t part = std::min(len, PART_LEN);
        ok_ = psa_hash_update(&op_, in, part) == PSA_SUCCESS;
        in += part;
        len -= part;
    }
}

bool Hasher::finish(uint8_t* out) {
    size_t written = 0;
    const bool ok = ok_ && psa_hash_finish(&op_, out, len_, &written) == PSA_SUCCESS && written == len_;
    ok_ = false;
    if (!ok) std::memset(out, 0, len_);
    return ok;
}

bool hash(Hash hash, const void* data, size_t len, uint8_t* out) {
    Hasher h(hash);
    h.update(data, len);
    return h.finish(out);
}

bool hmac(Hash hash, const uint8_t* key, size_t keyLen, const uint8_t* data, size_t len, uint8_t* out) {
    // PSA has no empty key. HMAC pads a key with zeros, so one zero byte is the same key.
    static constexpr uint8_t EMPTY_KEY[1] = {0};
    // PSA limits the key size. HMAC replaces a key longer than a hash block by its hash.
    if (keyLen > PSA_HASH_BLOCK_LENGTH(psaHash(hash))) {
        uint8_t shortKey[PSA_HASH_MAX_SIZE];
        const bool ok = cdc::crypto::hash(hash, key, keyLen, shortKey) &&
                        hmac(hash, shortKey, hashLen(hash), data, len, out);
        if (!ok) wipe(out, hashLen(hash));
        wipe(shortKey, sizeof(shortKey));
        return ok;
    }
    const psa_algorithm_t alg = PSA_ALG_HMAC(psaHash(hash));
    const Key k(PSA_KEY_TYPE_HMAC, PSA_KEY_USAGE_SIGN_MESSAGE, alg, keyLen ? key : EMPTY_KEY,
                keyLen ? keyLen : sizeof(EMPTY_KEY));
    size_t written = 0;
    const bool ok = k && psa_mac_compute(k.id(), alg, data, len, out, hashLen(hash), &written) == PSA_SUCCESS &&
                    written == hashLen(hash);
    if (!ok) wipe(out, hashLen(hash));
    return ok;
}

// Key derivation --------------------------------------------------------------

bool hkdfSha256(const uint8_t* salt, size_t saltLen, const uint8_t* ikm, size_t ikmLen, const uint8_t* info,
                size_t infoLen, uint8_t* out, size_t outLen) {
    if (!ready()) return false;
    psa_key_derivation_operation_t op = PSA_KEY_DERIVATION_OPERATION_INIT;
    const bool ok =
        psa_key_derivation_setup(&op, PSA_ALG_HKDF(PSA_ALG_SHA_256)) == PSA_SUCCESS &&
        (saltLen == 0 ||
         psa_key_derivation_input_bytes(&op, PSA_KEY_DERIVATION_INPUT_SALT, salt, saltLen) == PSA_SUCCESS) &&
        psa_key_derivation_input_bytes(&op, PSA_KEY_DERIVATION_INPUT_SECRET, ikm, ikmLen) == PSA_SUCCESS &&
        psa_key_derivation_input_bytes(&op, PSA_KEY_DERIVATION_INPUT_INFO, info, infoLen) == PSA_SUCCESS &&
        psa_key_derivation_output_bytes(&op, out, outLen) == PSA_SUCCESS;
    (void)psa_key_derivation_abort(&op);
    if (!ok) wipe(out, outLen);
    return ok;
}

bool x963KdfSha256(const uint8_t* secret, size_t secretLen, const uint8_t* info, size_t infoLen, uint8_t* out,
                   size_t outLen) {
    uint8_t block[SHA256_LEN];
    uint8_t counter[4] = {0, 0, 0, 1};
    bool ok = outLen <= UINT8_MAX * SHA256_LEN;
    for (size_t done = 0; ok && done < outLen; done += SHA256_LEN, ++counter[3]) {
        Hasher h(Hash::Sha256);
        h.update(secret, secretLen);
        h.update(counter, sizeof(counter));
        h.update(info, infoLen);
        ok = h.finish(block);
        std::memcpy(out + done, block, std::min(outLen - done, sizeof(block)));
    }
    wipe(block, sizeof(block));
    if (!ok) wipe(out, outLen);
    return ok;
}

bool pbkdf2Sha256(const char* passphrase, const uint8_t* salt, size_t saltLen, uint32_t iterations, uint8_t* out,
                  size_t outLen) {
    if (!ready() || iterations == 0) return false;
    constexpr size_t BLOCK_LEN = 64;
    uint8_t pad[BLOCK_LEN] = {};
    const size_t passLen = std::strlen(passphrase);
    bool ok = true;
    if (passLen > BLOCK_LEN) {
        ok = sha256(passphrase, passLen, pad);
    } else {
        std::memcpy(pad, passphrase, passLen);
    }
    // The states after the padded key, cloned for every HMAC.
    psa_hash_operation_t inner = PSA_HASH_OPERATION_INIT;
    psa_hash_operation_t outer = PSA_HASH_OPERATION_INIT;
    for (uint8_t& c : pad) c ^= 0x36;
    ok = ok && psa_hash_setup(&inner, PSA_ALG_SHA_256) == PSA_SUCCESS &&
         psa_hash_update(&inner, pad, sizeof(pad)) == PSA_SUCCESS;
    for (uint8_t& c : pad) c ^= 0x36 ^ 0x5C;
    ok = ok && psa_hash_setup(&outer, PSA_ALG_SHA_256) == PSA_SUCCESS &&
         psa_hash_update(&outer, pad, sizeof(pad)) == PSA_SUCCESS;
    wipe(pad, sizeof(pad));

    uint8_t mac[SHA256_LEN];
    // mac = HMAC(passphrase, data || more)
    auto step = [&](const uint8_t* data, size_t len, const uint8_t* more, size_t moreLen) {
        psa_hash_operation_t op = PSA_HASH_OPERATION_INIT;
        size_t n = 0;
        bool good = psa_hash_clone(&inner, &op) == PSA_SUCCESS && psa_hash_update(&op, data, len) == PSA_SUCCESS &&
                    (moreLen == 0 || psa_hash_update(&op, more, moreLen) == PSA_SUCCESS) &&
                    psa_hash_finish(&op, mac, sizeof(mac), &n) == PSA_SUCCESS;
        (void)psa_hash_abort(&op);
        op = PSA_HASH_OPERATION_INIT;
        good = good && psa_hash_clone(&outer, &op) == PSA_SUCCESS &&
               psa_hash_update(&op, mac, sizeof(mac)) == PSA_SUCCESS &&
               psa_hash_finish(&op, mac, sizeof(mac), &n) == PSA_SUCCESS;
        (void)psa_hash_abort(&op);
        return good;
    };
    uint8_t block[SHA256_LEN];
    uint32_t index = 1;
    for (size_t done = 0; ok && done < outLen; done += SHA256_LEN, ++index) {
        const uint8_t number[4] = {static_cast<uint8_t>(index >> 24), static_cast<uint8_t>(index >> 16),
                                   static_cast<uint8_t>(index >> 8), static_cast<uint8_t>(index)};
        ok = step(salt, saltLen, number, sizeof(number));
        std::memcpy(block, mac, sizeof(block));
        for (uint32_t i = 1; ok && i < iterations; ++i) {
            ok = step(mac, sizeof(mac), nullptr, 0);
            for (size_t j = 0; j < sizeof(block); ++j) block[j] ^= mac[j];
        }
        std::memcpy(out + done, block, std::min(outLen - done, sizeof(block)));
    }
    (void)psa_hash_abort(&inner);
    (void)psa_hash_abort(&outer);
    wipe(mac, sizeof(mac));
    wipe(block, sizeof(block));
    if (!ok) wipe(out, outLen);
    return ok;
}

// AES -------------------------------------------------------------------------

bool aesCbcEncrypt(const uint8_t* key, size_t keyLen, const uint8_t iv[AES_BLOCK_LEN], const uint8_t* in, size_t len,
                   uint8_t* out) {
    return aesCbc(true, key, keyLen, iv, in, len, out);
}

bool aesCbcDecrypt(const uint8_t* key, size_t keyLen, const uint8_t iv[AES_BLOCK_LEN], const uint8_t* in, size_t len,
                   uint8_t* out) {
    return aesCbc(false, key, keyLen, iv, in, len, out);
}

bool aesEncryptBlock(const uint8_t* key, size_t keyLen, const uint8_t in[AES_BLOCK_LEN], uint8_t out[AES_BLOCK_LEN]) {
    if (keyLen == AES192_KEY_LEN) {
        mbedtls_aes_context aes;
        mbedtls_aes_init(&aes);
        const bool ok = mbedtls_aes_setkey_enc(&aes, key, 8 * AES192_KEY_LEN) == 0 &&
                        mbedtls_aes_crypt_ecb(&aes, MBEDTLS_AES_ENCRYPT, in, out) == 0;
        mbedtls_aes_free(&aes);
        if (!ok) wipe(out, AES_BLOCK_LEN);
        return ok;
    }
    // One CBC block with a zero IV is the plain block cipher.
    static constexpr uint8_t ZERO_IV[AES_BLOCK_LEN] = {};
    return aesCbc(true, key, keyLen, ZERO_IV, in, AES_BLOCK_LEN, out);
}

bool aesCmac(const uint8_t* key, size_t keyLen, const uint8_t* data, size_t len, uint8_t mac[AES_BLOCK_LEN]) {
    const Key k(PSA_KEY_TYPE_AES, PSA_KEY_USAGE_SIGN_MESSAGE, PSA_ALG_CMAC, key, keyLen);
    size_t written = 0;
    const bool ok = k && psa_mac_compute(k.id(), PSA_ALG_CMAC, data, len, mac, AES_BLOCK_LEN, &written) == PSA_SUCCESS &&
                    written == AES_BLOCK_LEN;
    if (!ok) wipe(mac, AES_BLOCK_LEN);
    return ok;
}

bool aesGcm256Seal(const uint8_t key[32], const uint8_t* iv, size_t ivLen, const uint8_t* aad, size_t aadLen,
                   const uint8_t* pt, size_t ptLen, uint8_t* ct, uint8_t tag[GCM_TAG_LEN]) {
    const Key k(PSA_KEY_TYPE_AES, PSA_KEY_USAGE_ENCRYPT, PSA_ALG_GCM, key, 32);
    psa_aead_operation_t op = PSA_AEAD_OPERATION_INIT;
    size_t done = 0;
    size_t tail = 0;
    size_t tagLen = 0;
    // Room beyond ptLen is never written: GCM output is as long as its input.
    const bool ok = k && psa_aead_encrypt_setup(&op, k.id(), PSA_ALG_GCM) == PSA_SUCCESS &&
                    psa_aead_set_nonce(&op, iv, ivLen) == PSA_SUCCESS &&
                    (aadLen == 0 || psa_aead_update_ad(&op, aad, aadLen) == PSA_SUCCESS) &&
                    aeadUpdate(&op, pt, ptLen, ct, &done) &&
                    psa_aead_finish(&op, ct + done, ptLen - done, &tail, tag, GCM_TAG_LEN, &tagLen) == PSA_SUCCESS &&
                    done + tail == ptLen && tagLen == GCM_TAG_LEN;
    (void)psa_aead_abort(&op);
    if (!ok) wipe(ct, ptLen);
    return ok;
}

bool aesGcm256Open(const uint8_t key[32], const uint8_t* iv, size_t ivLen, const uint8_t* aad, size_t aadLen,
                   const uint8_t* ct, size_t ctLen, const uint8_t tag[GCM_TAG_LEN], uint8_t* pt) {
    const Key k(PSA_KEY_TYPE_AES, PSA_KEY_USAGE_DECRYPT, PSA_ALG_GCM, key, 32);
    psa_aead_operation_t op = PSA_AEAD_OPERATION_INIT;
    size_t done = 0;
    size_t tail = 0;
    const bool ok = k && psa_aead_decrypt_setup(&op, k.id(), PSA_ALG_GCM) == PSA_SUCCESS &&
                    psa_aead_set_nonce(&op, iv, ivLen) == PSA_SUCCESS &&
                    (aadLen == 0 || psa_aead_update_ad(&op, aad, aadLen) == PSA_SUCCESS) &&
                    aeadUpdate(&op, ct, ctLen, pt, &done) &&
                    psa_aead_verify(&op, pt + done, ctLen - done, &tail, tag, GCM_TAG_LEN) == PSA_SUCCESS &&
                    done + tail == ctLen;
    (void)psa_aead_abort(&op);
    if (!ok) wipe(pt, ctLen);
    return ok;
}

// NIST curves -----------------------------------------------------------------
// The PSA family is one type; the length of the key names the curve.

namespace {

bool eccPublicKey(psa_key_type_t type, psa_algorithm_t alg, const uint8_t* key, size_t keyLen, uint8_t* pub,
                  size_t pubLen) {
    const Key k(type, 0, alg, key, keyLen);
    size_t len = 0;
    return k && psa_export_public_key(k.id(), pub, pubLen, &len) == PSA_SUCCESS && len == pubLen;
}

bool nistPublicKey(const uint8_t* scalar, size_t scalarLen, uint8_t* point) {
    return eccPublicKey(NIST_PRIVATE, PSA_ALG_ECDH, scalar, scalarLen, point, 1 + 2 * scalarLen);
}

bool nistGenerate(RandomFn random, uint8_t* scalar, size_t scalarLen, uint8_t* point) {
    for (int i = 0; i < MAX_SCALAR_DRAWS && random(scalar, scalarLen); ++i) {
        if (nistPublicKey(scalar, scalarLen, point)) return true;
    }
    wipe(scalar, scalarLen);
    return false;
}

bool nistSign(psa_algorithm_t hashAlg, const uint8_t* scalar, const uint8_t* digest, size_t scalarLen, uint8_t* sig) {
    const psa_algorithm_t alg = PSA_ALG_DETERMINISTIC_ECDSA(hashAlg);
    const Key k(NIST_PRIVATE, PSA_KEY_USAGE_SIGN_HASH, alg, scalar, scalarLen);
    size_t len = 0;
    return k && psa_sign_hash(k.id(), alg, digest, scalarLen, sig, 2 * scalarLen, &len) == PSA_SUCCESS &&
           len == 2 * scalarLen;
}

/** ECDH with a key and a secret of \p len bytes. */
bool agree(psa_key_type_t type, const uint8_t* key, size_t len, const uint8_t* peer, size_t peerLen, uint8_t* shared) {
    const Key k(type, PSA_KEY_USAGE_DERIVE, PSA_ALG_ECDH, key, len);
    size_t written = 0;
    const bool ok = k && psa_raw_key_agreement(PSA_ALG_ECDH, k.id(), peer, peerLen, shared, len, &written) ==
                             PSA_SUCCESS && written == len;
    if (!ok) wipe(shared, len);
    return ok;
}

bool nistEcdh(const uint8_t* scalar, size_t scalarLen, const uint8_t* peer, uint8_t* sharedX) {
    return peer[0] == 0x04 && agree(NIST_PRIVATE, scalar, scalarLen, peer, 1 + 2 * scalarLen, sharedX);
}

}  // namespace

bool p256ValidScalar(const uint8_t scalar[P256_SCALAR_LEN]) {
    return static_cast<bool>(Key(NIST_PRIVATE, PSA_KEY_USAGE_SIGN_HASH, PSA_ALG_ECDSA(PSA_ALG_SHA_256), scalar,
                                 P256_SCALAR_LEN));
}

bool p256ValidPoint(const uint8_t point[P256_POINT_LEN]) {
    return point[0] == 0x04 && static_cast<bool>(Key(P256_PUBLIC, PSA_KEY_USAGE_VERIFY_HASH,
                                                     PSA_ALG_ECDSA(PSA_ALG_SHA_256), point, P256_POINT_LEN));
}

bool p256PublicKey(const uint8_t scalar[P256_SCALAR_LEN], uint8_t point[P256_POINT_LEN]) {
    return nistPublicKey(scalar, P256_SCALAR_LEN, point);
}

bool p256Generate(RandomFn random, uint8_t scalar[P256_SCALAR_LEN], uint8_t point[P256_POINT_LEN]) {
    return nistGenerate(random, scalar, P256_SCALAR_LEN, point);
}

bool p256Sign(const uint8_t scalar[P256_SCALAR_LEN], const uint8_t digest[SHA256_LEN], uint8_t sig[P256_SIG_LEN]) {
    return nistSign(PSA_ALG_SHA_256, scalar, digest, P256_SCALAR_LEN, sig);
}

bool p256Verify(const uint8_t point[P256_POINT_LEN], const uint8_t* digest, size_t digestLen,
                const uint8_t sig[P256_SIG_LEN]) {
    const Key k(P256_PUBLIC, PSA_KEY_USAGE_VERIFY_HASH, PSA_ALG_ECDSA_ANY, point, P256_POINT_LEN);
    return point[0] == 0x04 && k &&
           psa_verify_hash(k.id(), PSA_ALG_ECDSA_ANY, digest, digestLen, sig, P256_SIG_LEN) == PSA_SUCCESS;
}

bool p256Ecdh(const uint8_t scalar[P256_SCALAR_LEN], const uint8_t peer[P256_POINT_LEN], uint8_t sharedX[32]) {
    return nistEcdh(scalar, P256_SCALAR_LEN, peer, sharedX);
}

bool p384PublicKey(const uint8_t scalar[P384_SCALAR_LEN], uint8_t point[P384_POINT_LEN]) {
    return nistPublicKey(scalar, P384_SCALAR_LEN, point);
}

bool p384Generate(RandomFn random, uint8_t scalar[P384_SCALAR_LEN], uint8_t point[P384_POINT_LEN]) {
    return nistGenerate(random, scalar, P384_SCALAR_LEN, point);
}

bool p384Sign(const uint8_t scalar[P384_SCALAR_LEN], const uint8_t digest[P384_SCALAR_LEN],
              uint8_t sig[P384_SIG_LEN]) {
    return nistSign(PSA_ALG_SHA_384, scalar, digest, P384_SCALAR_LEN, sig);
}

bool p384Ecdh(const uint8_t scalar[P384_SCALAR_LEN], const uint8_t peer[P384_POINT_LEN],
              uint8_t sharedX[P384_SCALAR_LEN]) {
    return nistEcdh(scalar, P384_SCALAR_LEN, peer, sharedX);
}

// Curve25519 ------------------------------------------------------------------

bool x25519PublicKey(const uint8_t key[X25519_LEN], uint8_t pub[X25519_LEN]) {
    return eccPublicKey(X25519_PRIVATE, PSA_ALG_ECDH, key, X25519_LEN, pub, X25519_LEN);
}

bool x25519(const uint8_t key[X25519_LEN], const uint8_t peer[X25519_LEN], uint8_t shared[X25519_LEN]) {
    if (!agree(X25519_PRIVATE, key, X25519_LEN, peer, X25519_LEN, shared)) return false;
    static constexpr uint8_t ZERO[X25519_LEN] = {};
    return !equalConstTime(shared, ZERO, X25519_LEN);
}

namespace {

/** The key pair of a seed in the form of libsodium (seed, public key), wiped with its scope. */
struct Ed25519Key {
    uint8_t secret[crypto_sign_ed25519_SECRETKEYBYTES];
    uint8_t pub[ED25519_PUB_LEN];
    const bool ok;

    explicit Ed25519Key(const uint8_t* seed) : ok(crypto_sign_ed25519_seed_keypair(pub, secret, seed) == 0) {}
    ~Ed25519Key() { wipe(secret, sizeof(secret)); }
};

}  // namespace

bool ed25519PublicKey(const uint8_t seed[ED25519_SEED_LEN], uint8_t pub[ED25519_PUB_LEN]) {
    const Ed25519Key key(seed);
    if (key.ok) std::memcpy(pub, key.pub, ED25519_PUB_LEN);
    return key.ok;
}

bool ed25519Sign(const uint8_t seed[ED25519_SEED_LEN], const uint8_t* msg, size_t len, uint8_t sig[ED25519_SIG_LEN]) {
    const Ed25519Key key(seed);
    return key.ok && crypto_sign_ed25519_detached(sig, nullptr, msg, len, key.secret) == 0;
}

// Triple DES (FIPS 46-3) ------------------------------------------------------
// The crypto library has no DES. PIV needs it for the factory management key.

namespace {

constexpr uint8_t IP[64] = {58, 50, 42, 34, 26, 18, 10, 2, 60, 52, 44, 36, 28, 20, 12, 4, 62, 54, 46, 38, 30, 22,
                            14, 6, 64, 56, 48, 40, 32, 24, 16, 8, 57, 49, 41, 33, 25, 17, 9, 1, 59, 51, 43, 35,
                            27, 19, 11, 3, 61, 53, 45, 37, 29, 21, 13, 5, 63, 55, 47, 39, 31, 23, 15, 7};
constexpr uint8_t FP[64] = {40, 8, 48, 16, 56, 24, 64, 32, 39, 7, 47, 15, 55, 23, 63, 31, 38, 6, 46, 14, 54, 22,
                            62, 30, 37, 5, 45, 13, 53, 21, 61, 29, 36, 4, 44, 12, 52, 20, 60, 28, 35, 3, 43, 11,
                            51, 19, 59, 27, 34, 2, 42, 10, 50, 18, 58, 26, 33, 1, 41, 9, 49, 17, 57, 25};
constexpr uint8_t EXPAND[48] = {32, 1, 2, 3, 4, 5, 4, 5, 6, 7, 8, 9, 8, 9, 10, 11, 12, 13, 12, 13, 14, 15, 16, 17,
                                16, 17, 18, 19, 20, 21, 20, 21, 22, 23, 24, 25, 24, 25, 26, 27, 28, 29, 28, 29,
                                30, 31, 32, 1};
constexpr uint8_t P_BOX[32] = {16, 7, 20, 21, 29, 12, 28, 17, 1, 15, 23, 26, 5, 18, 31, 10,
                               2, 8, 24, 14, 32, 27, 3, 9, 19, 13, 30, 6, 22, 11, 4, 25};
constexpr uint8_t PC1[56] = {57, 49, 41, 33, 25, 17, 9, 1, 58, 50, 42, 34, 26, 18, 10, 2, 59, 51, 43,
                             35, 27, 19, 11, 3, 60, 52, 44, 36, 63, 55, 47, 39, 31, 23, 15, 7, 62, 54,
                             46, 38, 30, 22, 14, 6, 61, 53, 45, 37, 29, 21, 13, 5, 28, 20, 12, 4};
constexpr uint8_t PC2[48] = {14, 17, 11, 24, 1, 5, 3, 28, 15, 6, 21, 10, 23, 19, 12, 4,
                             26, 8, 16, 7, 27, 20, 13, 2, 41, 52, 31, 37, 47, 55, 30, 40,
                             51, 45, 33, 48, 44, 49, 39, 56, 34, 53, 46, 42, 50, 36, 29, 32};
constexpr uint8_t SHIFTS[16] = {1, 1, 2, 2, 2, 2, 2, 2, 1, 2, 2, 2, 2, 2, 2, 1};
constexpr uint8_t S_BOX[8][64] = {
    {14, 4, 13, 1, 2, 15, 11, 8, 3, 10, 6, 12, 5, 9, 0, 7, 0, 15, 7, 4, 14, 2, 13, 1, 10, 6, 12, 11, 9, 5, 3, 8,
     4, 1, 14, 8, 13, 6, 2, 11, 15, 12, 9, 7, 3, 10, 5, 0, 15, 12, 8, 2, 4, 9, 1, 7, 5, 11, 3, 14, 10, 0, 6, 13},
    {15, 1, 8, 14, 6, 11, 3, 4, 9, 7, 2, 13, 12, 0, 5, 10, 3, 13, 4, 7, 15, 2, 8, 14, 12, 0, 1, 10, 6, 9, 11, 5,
     0, 14, 7, 11, 10, 4, 13, 1, 5, 8, 12, 6, 9, 3, 2, 15, 13, 8, 10, 1, 3, 15, 4, 2, 11, 6, 7, 12, 0, 5, 14, 9},
    {10, 0, 9, 14, 6, 3, 15, 5, 1, 13, 12, 7, 11, 4, 2, 8, 13, 7, 0, 9, 3, 4, 6, 10, 2, 8, 5, 14, 12, 11, 15, 1,
     13, 6, 4, 9, 8, 15, 3, 0, 11, 1, 2, 12, 5, 10, 14, 7, 1, 10, 13, 0, 6, 9, 8, 7, 4, 15, 14, 3, 11, 5, 2, 12},
    {7, 13, 14, 3, 0, 6, 9, 10, 1, 2, 8, 5, 11, 12, 4, 15, 13, 8, 11, 5, 6, 15, 0, 3, 4, 7, 2, 12, 1, 10, 14, 9,
     10, 6, 9, 0, 12, 11, 7, 13, 15, 1, 3, 14, 5, 2, 8, 4, 3, 15, 0, 6, 10, 1, 13, 8, 9, 4, 5, 11, 12, 7, 2, 14},
    {2, 12, 4, 1, 7, 10, 11, 6, 8, 5, 3, 15, 13, 0, 14, 9, 14, 11, 2, 12, 4, 7, 13, 1, 5, 0, 15, 10, 3, 9, 8, 6,
     4, 2, 1, 11, 10, 13, 7, 8, 15, 9, 12, 5, 6, 3, 0, 14, 11, 8, 12, 7, 1, 14, 2, 13, 6, 15, 0, 9, 10, 4, 5, 3},
    {12, 1, 10, 15, 9, 2, 6, 8, 0, 13, 3, 4, 14, 7, 5, 11, 10, 15, 4, 2, 7, 12, 9, 5, 6, 1, 13, 14, 0, 11, 3, 8,
     9, 14, 15, 5, 2, 8, 12, 3, 7, 0, 4, 10, 1, 13, 11, 6, 4, 3, 2, 12, 9, 5, 15, 10, 11, 14, 1, 7, 6, 0, 8, 13},
    {4, 11, 2, 14, 15, 0, 8, 13, 3, 12, 9, 7, 5, 10, 6, 1, 13, 0, 11, 7, 4, 9, 1, 10, 14, 3, 5, 12, 2, 15, 8, 6,
     1, 4, 11, 13, 12, 3, 7, 14, 10, 15, 6, 8, 0, 5, 9, 2, 6, 11, 13, 8, 1, 4, 10, 7, 9, 5, 0, 15, 14, 2, 3, 12},
    {13, 2, 8, 4, 6, 15, 11, 1, 10, 9, 3, 14, 5, 0, 12, 7, 1, 15, 13, 8, 10, 3, 7, 4, 12, 5, 6, 11, 0, 14, 9, 2,
     7, 11, 4, 1, 9, 12, 14, 2, 0, 6, 10, 13, 15, 3, 5, 8, 2, 1, 14, 7, 4, 10, 8, 13, 15, 12, 9, 0, 3, 5, 6, 11}};

/** Bit i of the result, from the left, is bit table[i] (1 = leftmost of \p inBits) of \p in. */
template <size_t N>
uint64_t permute(uint64_t in, int inBits, const uint8_t (&table)[N]) {
    uint64_t out = 0;
    for (uint8_t bit : table) out = (out << 1) | ((in >> (inBits - bit)) & 1);
    return out;
}

uint64_t load64(const uint8_t* p) {
    uint64_t v = 0;
    for (int i = 0; i < 8; ++i) v = (v << 8) | p[i];
    return v;
}

uint32_t desRound(uint32_t half, uint64_t roundKey) {
    const uint64_t x = permute(half, 32, EXPAND) ^ roundKey;
    uint32_t out = 0;
    for (int box = 0; box < 8; ++box) {
        const uint8_t six = static_cast<uint8_t>((x >> (42 - 6 * box)) & 0x3F);
        const uint8_t index = static_cast<uint8_t>((six & 0x20) | ((six & 1) << 4) | ((six >> 1) & 0x0F));
        // Reads the whole box, so that the access pattern does not depend on the key.
        uint8_t value = 0;
        for (uint8_t i = 0; i < 64; ++i) {
            value |= static_cast<uint8_t>(S_BOX[box][i] & (0u - ((static_cast<uint32_t>(i ^ index) - 1) >> 31)));
        }
        out = (out << 4) | value;
    }
    return static_cast<uint32_t>(permute(out, 32, P_BOX));
}

uint64_t des(uint64_t block, uint64_t key, bool decrypt) {
    uint64_t roundKeys[16];
    uint64_t selected = permute(key, 64, PC1);
    uint32_t c = static_cast<uint32_t>(selected >> 28);
    uint32_t d = static_cast<uint32_t>(selected & 0x0FFFFFFF);
    for (int i = 0; i < 16; ++i) {
        c = ((c << SHIFTS[i]) | (c >> (28 - SHIFTS[i]))) & 0x0FFFFFFF;
        d = ((d << SHIFTS[i]) | (d >> (28 - SHIFTS[i]))) & 0x0FFFFFFF;
        roundKeys[i] = permute((static_cast<uint64_t>(c) << 28) | d, 56, PC2);
    }
    const uint64_t start = permute(block, 64, IP);
    uint32_t left = static_cast<uint32_t>(start >> 32);
    uint32_t right = static_cast<uint32_t>(start);
    for (int i = 0; i < 16; ++i) {
        const uint32_t next = left ^ desRound(right, roundKeys[decrypt ? 15 - i : i]);
        left = right;
        right = next;
    }
    const uint64_t result = permute((static_cast<uint64_t>(right) << 32) | left, 64, FP);
    wipe(roundKeys, sizeof(roundKeys));
    wipe(&selected, sizeof(selected));
    wipe(&c, sizeof(c));
    wipe(&d, sizeof(d));
    wipe(&left, sizeof(left));
    wipe(&right, sizeof(right));
    return result;
}

}  // namespace

void tdesEncryptBlock(const uint8_t key[TDES_KEY_LEN], const uint8_t in[TDES_BLOCK_LEN],
                      uint8_t out[TDES_BLOCK_LEN]) {
    uint64_t v = des(load64(in), load64(key), false);
    v = des(v, load64(key + 8), true);
    v = des(v, load64(key + 16), false);
    for (int i = 7; i >= 0; --i, v >>= 8) out[i] = static_cast<uint8_t>(v);
}

}  // namespace cdc::crypto
