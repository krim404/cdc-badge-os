#include "scp_keys.h"

#include "cdc_core/X509.h"
#include "cdc_log.h"

#include <algorithm>
#include <cstdio>
#include <cstring>
#include <esp_attr.h>

namespace cdc::scard::keys {

namespace {

using core::KeyStore;
using x509::Span;

const char* const TAG = "SCP";

constexpr const char* STORE_NS = "sd";
constexpr const char* STORE_COMPLETE = "complete";
constexpr char KEY_PREFIX = 'k';
constexpr size_t NAME_LEN = sizeof("k1301");
// Key records with their attributes and the record STORE_COMPLETE.
constexpr size_t RECORDS_MAX = MAX * 4 + 1;

constexpr Ref FACTORY_SCP11B = {KID_SCP11B, 0x01};
constexpr char FACTORY_SUBJECT[] = "CDC Badge SCP11b";
constexpr size_t FACTORY_CERTIFICATE_MAX = 512;
constexpr size_t SERIAL_LEN = 16;
constexpr size_t SUBJECT_MAX = 40;
constexpr uint8_t OID_KEY_USAGE[] = {0x55, 0x1D, 0x0F};
constexpr uint8_t KEY_AGREEMENT[] = {0x03, 0x02, 0x03, 0x08};

EXT_RAM_BSS_ATTR char s_names[RECORDS_MAX][NVS_KEY_NAME_MAX_SIZE];

struct Name {
    char text[NAME_LEN];
    Name(char prefix, Ref ref) { snprintf(text, sizeof(text), "%c%02x%02x", prefix, ref.kid, ref.kvn); }
};

KeyStore& store() { return KeyStore::instance(); }

/** \brief Reads a sealed record without a public part whose secret has \p len bytes. */
Result loadFixed(Ref ref, uint8_t* secret, size_t len) {
    uint8_t type = 0;
    uint8_t pub = 0;
    size_t pubLen = 0;
    size_t secretLen = len;
    const Result result = store().get(STORE_NS, Name(KEY_PREFIX, ref).text, &type, &pub, &pubLen, secret, &secretLen);
    return result == Result::OK && (type != ref.kid || secretLen != len) ? Result::DAMAGED : result;
}

Result eraseAttributes(Ref ref) {
    for (const Attribute which : {Attribute::Chain, Attribute::Allowlist, Attribute::Issuer}) {
        const Result result = store().erase(STORE_NS, Name(static_cast<char>(which), ref).text);
        if (result != Result::OK && result != Result::NOT_FOUND) return result;
    }
    return Result::OK;
}

/** \brief Writes the key first: attributes left by a cut belong to a CA key at most as a stricter allow list. */
Result storeKey(Ref ref, const uint8_t* secret, size_t len) {
    if (!exists(ref)) {
        Ref all[MAX];
        if (list(all) >= MAX) return Result::FULL;
    }
    const Result result = store().put(STORE_NS, Name(KEY_PREFIX, ref).text, ref.kid, nullptr, 0, secret, len);
    return result == Result::OK ? eraseAttributes(ref) : result;
}

/** \brief x509::SignFn with a P-256 scalar. */
bool signWithKey(void* scalar, const uint8_t* tbs, size_t len, uint8_t* sig, size_t* sigLen) {
    uint8_t digest[crypto::SHA256_LEN];
    uint8_t rs[crypto::P256_SIG_LEN];
    *sigLen = x509::SIGNATURE_MAX;
    return crypto::sha256(tbs, len, digest) && crypto::p256Sign(static_cast<const uint8_t*>(scalar), digest, rs) &&
           x509::ecdsaSignature(rs, sizeof(rs), sig, sigLen);
}

bool issueCertificate(PrivateKey& key, uint8_t* out, size_t* len) {
    uint8_t serial[SERIAL_LEN];
    uint8_t subject[SUBJECT_MAX];
    size_t subjectLen = sizeof(subject);
    if (!scpRandom(serial, sizeof(serial)) || !x509::commonName(FACTORY_SUBJECT, subject, &subjectLen)) return false;
    serial[0] = (serial[0] & 0x7F) | 0x40;
    const Span name = {subject, subjectLen};
    const x509::Extension usage = {{OID_KEY_USAGE, sizeof(OID_KEY_USAGE)}, true, {KEY_AGREEMENT, sizeof(KEY_AGREEMENT)}};
    const x509::Certificate cert = {
        {serial, sizeof(serial)}, name, name, {x509::KeyType::P256, {key.point, sizeof(key.point)}}, &usage, 1};
    return x509::build(cert, x509::KeyType::P256, signWithKey, key.scalar, out, len);
}

bool makeFactoryKeys() {
    StaticKeys set;
    for (size_t i = 0; i < SCP_KEY_LEN; ++i) set.enc[i] = set.mac[i] = set.dek[i] = static_cast<uint8_t>(0x40 + i);
    PrivateKey key;
    uint8_t cert[FACTORY_CERTIFICATE_MAX];
    size_t certLen = sizeof(cert);
    const bool ok = storeStatic(KVN_FACTORY, set) == Result::OK && crypto::p256Generate(scpRandom, key.scalar, key.point) &&
                    storePrivate(FACTORY_SCP11B, key) == Result::OK && issueCertificate(key, cert, &certLen) &&
                    storeAttribute(FACTORY_SCP11B, Attribute::Chain, cert, certLen) == Result::OK;
    crypto::wipe(&key, sizeof(key));
    return ok;
}

}  // namespace

Kind kindOf(uint8_t kid) {
    if (kid == KID_SCP03) return Kind::Scp03;
    if (kid == KID_SCP11A || kid == KID_SCP11B || kid == KID_SCP11C) return Kind::Private;
    return kid == 0x10 || (kid >= 0x20 && kid <= 0x2F) ? Kind::Authority : Kind::None;
}

bool ready() {
    uint8_t complete = 0;
    size_t len = sizeof(complete);
    const Result result = store().getBlob(STORE_NS, STORE_COMPLETE, &complete, &len);
    return result == Result::OK || (result == Result::NOT_FOUND && reset());
}

bool reset() {
    Result result = store().erase(STORE_NS, STORE_COMPLETE);
    if (result == Result::OK || result == Result::NOT_FOUND) result = store().eraseNamespace(STORE_NS);
    const uint8_t complete = 1;
    const bool ok = (result == Result::OK || result == Result::NOT_FOUND) && makeFactoryKeys() &&
                    store().putBlob(STORE_NS, STORE_COMPLETE, &complete, sizeof(complete)) == Result::OK;
    if (!ok) LOG_E(TAG, "Factory keys not stored");
    return ok;
}

size_t list(Ref* out) {
    const size_t records = store().list(STORE_NS, s_names, RECORDS_MAX);
    size_t count = 0;
    for (size_t i = 0; i < records && count < MAX; ++i) {
        unsigned kid = 0;
        unsigned kvn = 0;
        if (s_names[i][0] != KEY_PREFIX || sscanf(s_names[i] + 1, "%2x%2x", &kid, &kvn) != 2) continue;
        out[count++] = {static_cast<uint8_t>(kid), static_cast<uint8_t>(kvn)};
    }
    std::sort(out, out + count, [](Ref a, Ref b) { return a.kid != b.kid ? a.kid < b.kid : a.kvn < b.kvn; });
    return count;
}

bool exists(Ref ref) {
    Ref all[MAX];
    const Ref* end = all + list(all);
    return std::find(static_cast<const Ref*>(all), end, ref) != end;
}

Result loadStatic(uint8_t kvn, StaticKeys* out) {
    return loadFixed({KID_SCP03, kvn}, reinterpret_cast<uint8_t*>(out), sizeof(*out));
}

Result loadPrivate(Ref ref, PrivateKey* out) {
    return loadFixed(ref, reinterpret_cast<uint8_t*>(out), sizeof(*out));
}

Result loadAuthority(Ref ref, uint8_t point[crypto::P256_POINT_LEN]) {
    return loadFixed(ref, point, crypto::P256_POINT_LEN);
}

Result storeStatic(uint8_t kvn, const StaticKeys& keys) {
    return storeKey({KID_SCP03, kvn}, reinterpret_cast<const uint8_t*>(&keys), sizeof(keys));
}

Result storePrivate(Ref ref, const PrivateKey& key) {
    return storeKey(ref, reinterpret_cast<const uint8_t*>(&key), sizeof(key));
}

Result storeAuthority(Ref ref, const uint8_t point[crypto::P256_POINT_LEN]) {
    return storeKey(ref, point, crypto::P256_POINT_LEN);
}

Result remove(Ref ref) {
    const Result result = store().erase(STORE_NS, Name(KEY_PREFIX, ref).text);
    return result == Result::OK ? eraseAttributes(ref) : result;
}

Result loadAttribute(Ref ref, Attribute which, uint8_t* out, size_t* len) {
    uint8_t type = 0;
    uint8_t pub = 0;
    size_t pubLen = 0;
    return store().get(STORE_NS, Name(static_cast<char>(which), ref).text, &type, &pub, &pubLen, out, len);
}

Result storeAttribute(Ref ref, Attribute which, const uint8_t* data, size_t len) {
    const Name name(static_cast<char>(which), ref);
    if (len > 0) return store().put(STORE_NS, name.text, 0, nullptr, 0, data, len);
    const Result result = store().erase(STORE_NS, name.text);
    return result == Result::NOT_FOUND ? Result::OK : result;
}

}  // namespace cdc::scard::keys
