#include "soft_key.h"
#include "trng.h"

#include <cstdio>
#include <cstring>

namespace cdc::mod_gpg {
namespace {

using core::KeyStore;

constexpr const char* NAMESPACE = "pgp";
constexpr const char* CERT_NAME = "att_cert";
constexpr const char* ROLE_NAMES[] = {"sig", "dec", "aut", "att"};
constexpr int ROLES = 4;

/** Record name of a role and bank, for example "sig0". */
struct RecordName {
    char text[8];
    RecordName(int role, bool bank) { std::snprintf(text, sizeof(text), "%s%d", ROLE_NAMES[role], bank ? 1 : 0); }
};

/** Fills in the public part from the secret. */
bool derivePublic(SoftKey* key) {
    switch (key->alg) {
        case SoftAlg::P256:
            key->pubLen = crypto::P256_POINT_LEN;
            return crypto::p256PublicKey(key->secret, key->pub);
        case SoftAlg::P384:
            key->pubLen = crypto::P384_POINT_LEN;
            return crypto::p384PublicKey(key->secret, key->pub);
        case SoftAlg::X25519:
            key->pubLen = crypto::X25519_LEN;
            return crypto::x25519PublicKey(key->secret, key->pub);
        case SoftAlg::Rsa:
            break;
    }
    return false;
}

}  // namespace

size_t softSecretLen(SoftAlg alg) {
    switch (alg) {
        case SoftAlg::P256: return crypto::P256_SCALAR_LEN;
        case SoftAlg::P384: return crypto::P384_SCALAR_LEN;
        case SoftAlg::X25519: return crypto::X25519_LEN;
        case SoftAlg::Rsa: break;
    }
    return 0;
}

bool softKeyGenerate(SoftAlg alg, uint16_t rsaBits, SoftKey* out) {
    out->alg = alg;
    out->pubLen = 0;
    out->secretLen = softSecretLen(alg);
    switch (alg) {
        case SoftAlg::P256:
            out->pubLen = crypto::P256_POINT_LEN;
            return crypto::p256Generate(gpg_trng_random, out->secret, out->pub);
        case SoftAlg::P384:
            out->pubLen = crypto::P384_POINT_LEN;
            return crypto::p384Generate(gpg_trng_random, out->secret, out->pub);
        case SoftAlg::X25519:
            return gpg_trng_random(out->secret, crypto::X25519_LEN) && derivePublic(out);
        case SoftAlg::Rsa:
            return crypto::rsaGenerateKey(rsaBits, gpg_trng_random, out->secret, sizeof(out->secret),
                                          &out->secretLen);
    }
    return false;
}

bool softKeyFromSecret(SoftAlg alg, const uint8_t* secret, SoftKey* out) {
    out->alg = alg;
    out->secretLen = softSecretLen(alg);
    std::memcpy(out->secret, secret, out->secretLen);
    return derivePublic(out);
}

KeyStore::Result softKeySave(int role, bool bank, const SoftKey& key) {
    return KeyStore::instance().put(NAMESPACE, RecordName(role, bank).text, static_cast<uint8_t>(key.alg), key.pub,
                                    key.pubLen, key.secret, key.secretLen);
}

SoftKeyPtr softKeyLoad(int role, bool bank) {
    auto key = core::wipedPsramAlloc<SoftKey>();
    if (!key) return {};
    uint8_t type = 0;
    key->pubLen = sizeof(key->pub);
    key->secretLen = sizeof(key->secret);
    if (KeyStore::instance().get(NAMESPACE, RecordName(role, bank).text, &type, key->pub, &key->pubLen, key->secret,
                                 &key->secretLen) != KeyStore::Result::OK) {
        return {};
    }
    key->alg = static_cast<SoftAlg>(type);
    return key;
}

KeyStore::Result softKeyErase(int role, bool bank) {
    return KeyStore::instance().erase(NAMESPACE, RecordName(role, bank).text);
}

KeyStore::Result softCertSave(const uint8_t* cert, size_t len) {
    return KeyStore::instance().putBlob(NAMESPACE, CERT_NAME, cert, len);
}

bool softCertLoad(uint8_t* cert, size_t* len) {
    return KeyStore::instance().getBlob(NAMESPACE, CERT_NAME, cert, len) == KeyStore::Result::OK;
}

KeyStore::Result softCertErase() { return KeyStore::instance().erase(NAMESPACE, CERT_NAME); }

bool softKeyAny() {
    char names[2 * ROLES + 1][NVS_KEY_NAME_MAX_SIZE];
    const size_t count = KeyStore::instance().list(NAMESPACE, names, 2 * ROLES + 1);
    for (size_t i = 0; i < count; ++i) {
        for (int role = 0; role < ROLES; ++role) {
            for (const bool bank : {false, true}) {
                if (std::strcmp(names[i], RecordName(role, bank).text) == 0) return true;
            }
        }
    }
    return false;
}

bool softPublicKey(const SoftKey& key, SoftRsaPublic* rsa, x509::PublicKey* out) {
    out->key = {key.pub, key.pubLen};
    out->exponent = {};
    switch (key.alg) {
        case SoftAlg::P256: out->type = x509::KeyType::P256; return true;
        case SoftAlg::P384: out->type = x509::KeyType::P384; return true;
        case SoftAlg::X25519: out->type = x509::KeyType::X25519; return true;
        case SoftAlg::Rsa: {
            out->type = x509::KeyType::Rsa;
            size_t nLen = 0;
            size_t eLen = 0;
            if (!crypto::rsaPublicKey(key.secret, key.secretLen, rsa->n, sizeof(rsa->n), &nLen, rsa->e,
                                      sizeof(rsa->e), &eLen)) {
                return false;
            }
            out->key = {rsa->n, nLen};
            out->exponent = {rsa->e, eLen};
            return true;
        }
    }
    return false;
}

size_t softEcdsaSign(const SoftKey& key, const uint8_t* hash, size_t len, uint8_t* sig) {
    if (key.alg != SoftAlg::P256 && key.alg != SoftAlg::P384) return 0;
    const size_t size = key.secretLen;
    uint8_t digest[crypto::P384_SCALAR_LEN] = {};
    if (len >= size) {
        std::memcpy(digest, hash, size);
    } else {
        std::memcpy(digest + size - len, hash, len);
    }
    if (key.alg == SoftAlg::P256) return crypto::p256Sign(key.secret, digest, sig) ? crypto::P256_SIG_LEN : 0;
    return crypto::p384Sign(key.secret, digest, sig) ? crypto::P384_SIG_LEN : 0;
}

size_t softEcdh(const SoftKey& key, const uint8_t* peer, size_t peerLen, uint8_t* shared) {
    if (peerLen != key.pubLen) return 0;
    if (key.alg == SoftAlg::X25519) return crypto::x25519(key.secret, peer, shared) ? crypto::X25519_LEN : 0;
    if (key.alg == SoftAlg::P384) return crypto::p384Ecdh(key.secret, peer, shared) ? crypto::P384_SCALAR_LEN : 0;
    return 0;
}

}  // namespace cdc::mod_gpg
