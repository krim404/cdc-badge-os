#include "piv_keys.h"
#include "piv_defs.h"
#include "piv_objects.h"
#include "piv_pin.h"
#include "piv_tlv.h"

#include "cdc_hal/ISecureElement.h"
#include "cdc_core/Crypto.h"
#include "cdc_core/KeyStore.h"
#include "cdc_core/NvsSpace.h"
#include "cdc_core/PinManager.h"
#include "cdc_core/Raii.h"
#include "cdc_core/Rsa.h"
#include "cdc_core/WipedPsram.h"
#include "cdc_core/X509.h"
#include "cdc_core/feedback_report.h"
#include "cdc_scard/applet.h"
#include "cdc_views/TouchConfirm.h"
#include "cdc_log.h"
#include "tropic_slot_map.h"

#include <nvs.h>
#include <esp_timer.h>

#include <mbedtls/platform_util.h>

#include <cinttypes>
#include <cstdio>
#include <cstring>

static const char* TAG = "PIV";

namespace cdc::mod_piv {
namespace {

// Namespace of the data objects in the main NVS and of keys and objects in the
// key store.
constexpr char kNvsNamespace[] = "mod_piv";
constexpr char kStoreNamespace[] = "piv";
// R-Memory layout from rmemStart: state, 9D software key, then one software
// key per retired slot of the slot map (tropic_slot_map.h).
constexpr uint16_t PIV_STATE_OFFSET = 0;
constexpr uint16_t PIV_9D_OFFSET = 1;
constexpr uint16_t PIV_RETIRED_OFFSET = 2;
// P-256 key record in R-Memory: scalar d, then the uncompressed public point.
constexpr size_t RMEM_RECORD_LEN = crypto::P256_SCALAR_LEN + crypto::P256_POINT_LEN;

using core::KeyStore;

// Backend state shared by the C callbacks below.
struct Backend {
    core::IModule::SlotRange range = {};
    piv_state_t state = {};
    bool stateLoaded = false;
    bool stateLost = false;  ///< piv_state is damaged, or missing next to a key: only RESET runs.
    OwnPin ownPin;
};
Backend g_be;

cdc::hal::ISecureElement* se() { return cdc::hal::getSecureElementInstance(); }

// ECC slot of 9A, 9C and 9E. False for the other references, which have none.
bool eccSlotFor(uint8_t keyRef, uint8_t* slotOut) {
    if (!g_be.range.hasEcc) return false;
    uint8_t base = g_be.range.eccStart;
    switch (keyRef) {
        case PIV_KEY_9A: *slotOut = base + 0; return true;
        case PIV_KEY_9C: *slotOut = base + 1; return true;
        case PIV_KEY_9E: *slotOut = base + 2; return true;
        default: return false;
    }
}

bool rmemSlot(uint16_t offset, uint16_t* slotOut) {
    if (!g_be.range.hasRmem) return false;
    uint16_t s = g_be.range.rmemStart + offset;
    if (s > g_be.range.rmemEnd) return false;
    *slotOut = s;
    return true;
}

enum class RmemUse : uint8_t { EMPTY, USED, UNKNOWN };

// Whether an R-Memory slot holds data, whatever it is. UNKNOWN when the element
// does not answer.
RmemUse rmemUse(uint16_t slot) {
    uint8_t probe = 0;  // too short on purpose: longer data answers INVALID_PARAM
    uint16_t len = 0;
    const cdc::hal::SeResult res = se()->rmemRead(slot, &probe, sizeof(probe), &len);
    mbedtls_platform_zeroize(&probe, sizeof(probe));
    switch (res) {
        case cdc::hal::SeResult::SLOT_EMPTY: return RmemUse::EMPTY;
        case cdc::hal::SeResult::OK:
        case cdc::hal::SeResult::INVALID_PARAM: return RmemUse::USED;
        default: return RmemUse::UNKNOWN;
    }
}

// --- persisted state -------------------------------------------------------
bool stateSave(const piv_state_t* st) {
    uint16_t slot = 0;
    if (!rmemSlot(PIV_STATE_OFFSET, &slot)) return false;
    auto res = se()->rmemWriteWithHeader(slot, MODULE_ID_MOD_PIV, "piv_state", 0,
                                         reinterpret_cast<const uint8_t*>(st),
                                         sizeof(*st));
    return res == cdc::hal::SeResult::OK;
}

// Writes the bytes of the factory management key, 0102030405060708 three times,
// to key (pivMgmtKeyLen(PIV_DEFAULT_MGMT_ALG) bytes).
void defaultMgmtKey(uint8_t* key) {
    constexpr size_t kDefaultPattern = 8;
    for (size_t i = 0; i < pivMgmtKeyLen(PIV_DEFAULT_MGMT_ALG); i++) {
        key[i] = static_cast<uint8_t>((i % kDefaultPattern) + 1);
    }
}

// True for the public factory key, as 3DES or AES-192.
bool isDefaultMgmtKey(uint8_t alg, const uint8_t* key) {
    if (alg != PIV_ALG_TDES && alg != PIV_ALG_AES192) return false;
    uint8_t def[PIV_MGMT_KEY_MAX];
    defaultMgmtKey(def);
    return memcmp(key, def, pivMgmtKeyLen(alg)) == 0;
}

// Factory state in g_be.state: no keys, the default management key,
// fresh CHUID and CCC identifiers. The serial stays.
bool stateFactory() {
    uint8_t serial[PIV_SERIAL_LEN];
    memcpy(serial, g_be.state.serial, sizeof(serial));
    mbedtls_platform_zeroize(&g_be.state, sizeof(g_be.state));
    g_be.state.version = 1;
    memcpy(g_be.state.serial, serial, sizeof(serial));
    g_be.state.mgmt_alg = PIV_DEFAULT_MGMT_ALG;
    g_be.state.mgmt_is_default = 1;
    defaultMgmtKey(g_be.state.mgmt_key);
    if (!se()->getRandomStrict(g_be.state.guid, sizeof(g_be.state.guid)) ||
        !se()->getRandomStrict(g_be.state.ccc_id, sizeof(g_be.state.ccc_id))) {
        LOG_E(TAG, "TRNG unavailable for PIV identifiers");
        return false;
    }
    g_be.state.guid[0] |= 0x01;  // guarantee a non-zero GUID
    return true;
}

// Draws the random serial of a new piv_state.
bool drawSerial() {
    if (!se()->getRandomStrict(g_be.state.serial, sizeof(g_be.state.serial))) {
        LOG_E(TAG, "TRNG unavailable for the PIV serial");
        return false;
    }
    g_be.state.serial[0] |= 0x01;  // guarantee a non-zero serial
    return true;
}

bool stateEnsure();

// --- key slots ---------------------------------------------------------------
// A key lies in one of three places:
// - CHIP: ECC slot of the TROPIC01, for P-256 and Ed25519 in 9A, 9C and 9E.
//   Policies and origin are in piv_state.
// - RMEM: P-256 record in R-Memory, for 9D and the retired slots of the slot
//   map. Read and erased here; written only on a badge without a key store.
//   Policies and origin are in piv_state.
// - STORE: record in the key store, for everything else. It carries policies,
//   origin and public key.
//
// A slot answers with its key in CHIP or RMEM, else with the one in STORE. A new
// key in STORE therefore takes effect when the old one is erased, and a new key
// in the chip when it is complete. An interrupted change leaves the old or the
// new key in effect; piv_init() removes a record in STORE that is not.

// UNREADABLE is a slot whose content is unknown after a read error.
enum class Place : uint8_t { NONE, UNREADABLE, CHIP, RMEM, STORE };

bool noKey(Place place) { return place == Place::NONE || place == Place::UNREADABLE; }

// Head of the public part of a key store record; the public key in the inner
// form of 7F49 follows.
struct StoreHead {
    uint8_t policy[PIV_POLICY_LEN];
    uint8_t origin;
};

// A software key in RAM: head, public key, private key (scalar, seed, X25519 key
// or crypto::rsaBuildKey() blob).
struct SoftKey {
    uint8_t alg;
    uint8_t pub[sizeof(StoreHead) + PIV_PUBLIC_KEY_MAX];
    size_t pubLen;
    uint8_t secret[crypto::RSA_KEY_MAX];
    size_t secretLen;

    void setHead(const uint8_t policy[PIV_POLICY_LEN], uint8_t origin) {
        pub[0] = policy[0];
        pub[1] = policy[1];
        pub[2] = origin;
    }
    uint8_t* publicTlv() { return pub + sizeof(StoreHead); }
    const uint8_t* policy() const { return pub; }
    uint8_t origin() const { return pub[2]; }
};
static_assert(sizeof(StoreHead) == 3 && PIV_POLICY_LEN == 2);
using SoftKeyPtr = core::WipedPsramPtr<SoftKey>;

// crypto::RandomFn on the strict secure-element TRNG.
bool strictRandom(uint8_t* buf, size_t len) {
    return se()->getRandomStrict(buf, static_cast<uint16_t>(len));
}

KeyStore& store() { return KeyStore::instance(); }

// True on a badge that has no key store to write to: the partition table of an
// earlier firmware, or no badge PIN yet.
bool storeAbsent() {
    const KeyStore::State state = store().state();
    return state == KeyStore::State::NO_PARTITION || state == KeyStore::State::NO_DEVICE_SECRET;
}

uint16_t storeStatus(KeyStore::Result r) {
    switch (r) {
        case KeyStore::Result::OK: return PIV_SW_OK;
        case KeyStore::Result::FULL: return PIV_SW_NO_SPACE;
        case KeyStore::Result::UNAVAILABLE: return PIV_SW_CONDITIONS;
        default: return PIV_SW_MEMORY_FAILURE;
    }
}

// Record name of a key, e.g. "k9a".
struct KeyName {
    char text[4];
    explicit KeyName(uint8_t keyRef) { snprintf(text, sizeof(text), "k%02x", keyRef); }
};

bool eraseStored(uint8_t keyRef) {
    const KeyStore::Result r = store().erase(kStoreNamespace, KeyName(keyRef).text);
    return r == KeyStore::Result::OK || r == KeyStore::Result::NOT_FOUND ||
           (r == KeyStore::Result::UNAVAILABLE && storeAbsent());
}

// R-Memory slot of 9D and the retired slots of the slot map.
bool rmemKeySlot(uint8_t keyRef, uint16_t* slotOut) {
    if (keyRef == PIV_KEY_9D) return rmemSlot(PIV_9D_OFFSET, slotOut);
    const int idx = pivKeyIndex(keyRef);
    if (idx < PIV_STANDARD_KEYS || idx >= PIV_STANDARD_KEYS + PIV_RETIRED_KEY_COUNT) return false;
    return rmemSlot(static_cast<uint16_t>(PIV_RETIRED_OFFSET + idx - PIV_STANDARD_KEYS), slotOut);
}

// Writes the public key of an EC, Ed25519 or X25519 key as 86 <key>.
bool setPoint(SoftKey* k, const uint8_t* point, size_t len) {
    size_t pos = 0;
    if (!tlvWrite(k->publicTlv(), PIV_PUBLIC_KEY_MAX, &pos, PIV_TAG_PUBKEY_POINT, point, len)) return false;
    k->pubLen = sizeof(StoreHead) + pos;
    return true;
}

// Fills the public key from alg and secret.
bool derivePublic(SoftKey* k) {
    uint8_t point[crypto::P384_POINT_LEN];
    switch (k->alg) {
        case PIV_ALG_ECC_P256:
            return crypto::p256PublicKey(k->secret, point) && setPoint(k, point, crypto::P256_POINT_LEN);
        case PIV_ALG_ECC_P384:
            return crypto::p384PublicKey(k->secret, point) && setPoint(k, point, crypto::P384_POINT_LEN);
        case PIV_ALG_ED25519:
            return crypto::ed25519PublicKey(k->secret, point) && setPoint(k, point, crypto::ED25519_PUB_LEN);
        case PIV_ALG_X25519:
            return crypto::x25519PublicKey(k->secret, point) && setPoint(k, point, crypto::X25519_LEN);
        default: break;
    }
    // 81 <modulus> 82 <exponent>; the modulus goes to its place in the record.
    constexpr size_t kModulusHeader = 4;
    uint8_t* tlv = k->publicTlv();
    uint8_t e[8];
    size_t nLen = 0;
    size_t eLen = 0;
    if (!crypto::rsaPublicKey(k->secret, k->secretLen, tlv + kModulusHeader, crypto::RSA_MODULUS_MAX, &nLen, e,
                              sizeof(e), &eLen))
        return false;
    uint8_t header[kModulusHeader];
    size_t pos = tlvWriteTag(header, sizeof(header), PIV_TAG_RSA_MODULUS);
    pos += tlvWriteLen(header + pos, sizeof(header) - pos, nLen);
    memmove(tlv + pos, tlv + kModulusHeader, nLen);
    memcpy(tlv, header, pos);
    pos += nLen;
    if (!tlvWrite(tlv, PIV_PUBLIC_KEY_MAX, &pos, PIV_TAG_RSA_EXPONENT, e, eLen)) return false;
    k->pubLen = sizeof(StoreHead) + pos;
    return true;
}

// Reads the P-256 record of a reference in R-Memory.
cdc::hal::SeResult rmemLoad(uint8_t keyRef, SoftKey* k) {
    uint16_t slot = 0;
    if (!rmemKeySlot(keyRef, &slot)) return cdc::hal::SeResult::SLOT_EMPTY;
    cdc::hal::ISecureElement::RMemHeader hdr = {};
    uint8_t record[RMEM_RECORD_LEN] = {};
    uint16_t len = 0;
    cdc::hal::SeResult res = se()->rmemReadWithHeader(slot, &hdr, record, sizeof(record), &len);
    if (res == cdc::hal::SeResult::OK && (len != sizeof(record) || hdr.moduleId != MODULE_ID_MOD_PIV)) {
        res = cdc::hal::SeResult::ERROR;
    }
    if (res == cdc::hal::SeResult::OK) {
        const int idx = pivKeyIndex(keyRef);
        k->alg = PIV_ALG_ECC_P256;
        k->setHead(g_be.state.key_policy[idx], g_be.state.key_origin[idx]);
        memcpy(k->secret, record, crypto::P256_SCALAR_LEN);
        k->secretLen = crypto::P256_SCALAR_LEN;
        if (!setPoint(k, record + crypto::P256_SCALAR_LEN, crypto::P256_POINT_LEN)) res = cdc::hal::SeResult::ERROR;
    }
    mbedtls_platform_zeroize(record, sizeof(record));
    return res;
}

// Finds the key that answers for a reference; loads one outside the chip into k.
Place findKey(uint8_t keyRef, SoftKey* k) {
    uint8_t eccSlot = 0;
    if (eccSlotFor(keyRef, &eccSlot) && se()->eccSlotUsed(eccSlot)) return Place::CHIP;
    const cdc::hal::SeResult res = rmemLoad(keyRef, k);
    if (res == cdc::hal::SeResult::OK) return Place::RMEM;
    if (res != cdc::hal::SeResult::SLOT_EMPTY) return Place::UNREADABLE;
    k->pubLen = sizeof(k->pub);
    k->secretLen = sizeof(k->secret);
    const KeyStore::Result r = store().get(kStoreNamespace, KeyName(keyRef).text, &k->alg, k->pub, &k->pubLen,
                                           k->secret, &k->secretLen);
    if (r == KeyStore::Result::OK) return k->pubLen > sizeof(StoreHead) ? Place::STORE : Place::NONE;
    // A damaged record holds no key any more, and a store without a partition
    // or a device secret never held one.
    const KeyStore::State state = store().state();
    const bool empty = r == KeyStore::Result::NOT_FOUND || r == KeyStore::Result::DAMAGED ||
                       state == KeyStore::State::NO_PARTITION || state == KeyStore::State::NO_DEVICE_SECRET;
    return empty ? Place::NONE : Place::UNREADABLE;
}

// Reads algorithm and public key (64 bytes) of the key in an ECC slot.
bool chipKey(uint8_t eccSlot, uint8_t* alg, uint8_t raw[64]) {
    cdc::hal::EccCurve curve = cdc::hal::EccCurve::P256;
    if (se()->eccGetPublicKey(eccSlot, raw, &curve) != cdc::hal::SeResult::OK) return false;
    *alg = curve == cdc::hal::EccCurve::ED25519 ? PIV_ALG_ED25519 : PIV_ALG_ECC_P256;
    return true;
}

// Erases the key of a reference in the chip and in R-Memory. True when neither
// holds one afterwards.
bool eraseElementKey(uint8_t keyRef) {
    uint8_t eccSlot = 0;
    if (eccSlotFor(keyRef, &eccSlot) && se()->eccSlotUsed(eccSlot)) {
        se()->eccDelete(eccSlot);
        if (se()->eccSlotUsed(eccSlot)) return false;
    }
    uint16_t slot = 0;
    if (!rmemKeySlot(keyRef, &slot)) return true;
    if (rmemUse(slot) == RmemUse::EMPTY) return true;
    se()->rmemErase(slot);
    return rmemUse(slot) == RmemUse::EMPTY;
}

// Records policies and origin of a key in the chip or in R-Memory.
bool storeKeyState(uint8_t keyRef, const uint8_t policy[PIV_POLICY_LEN], uint8_t origin) {
    const int idx = pivKeyIndex(keyRef);
    memcpy(g_be.state.key_policy[idx], policy, PIV_POLICY_LEN);
    g_be.state.key_origin[idx] = origin;
    return stateSave(&g_be.state);
}

// Whether a key of this algorithm lies in the chip in this slot.
bool livesInChip(uint8_t keyRef, uint8_t alg) {
    uint8_t slot = 0;
    return (alg == PIV_ALG_ECC_P256 || alg == PIV_ALG_ED25519) && eccSlotFor(keyRef, &slot);
}

// Generates (k null) or imports a key into the ECC slot of the reference. The
// new policies are stored while the ECC slot is empty, so the chip never holds a
// key under the policies of another one.
uint16_t placeInChip(uint8_t keyRef, uint8_t alg, const SoftKey* k, const uint8_t policy[PIV_POLICY_LEN],
                     uint8_t origin) {
    uint8_t slot = 0;
    if (!eccSlotFor(keyRef, &slot)) return PIV_SW_MEMORY_FAILURE;
    // With a key in the chip, a record in the key store is a leftover.
    if (se()->eccSlotUsed(slot) && !eraseStored(keyRef)) return PIV_SW_MEMORY_FAILURE;
    if (!eraseElementKey(keyRef) || !storeKeyState(keyRef, policy, origin)) return PIV_SW_MEMORY_FAILURE;
    const cdc::hal::EccCurve curve =
        alg == PIV_ALG_ED25519 ? cdc::hal::EccCurve::ED25519 : cdc::hal::EccCurve::P256;
    const cdc::hal::SeResult res = k ? se()->eccImport(slot, k->secret, curve) : se()->eccGenerate(slot, curve);
    uint8_t chipAlg = 0;
    uint8_t raw[64];
    bool ok = res == cdc::hal::SeResult::OK && chipKey(slot, &chipAlg, raw) && chipAlg == alg;
    if (ok && k) {
        // The chip holds the key the host sent: same public key, 86 41 04 <X Y> or 86 20 <key>.
        const size_t skip = alg == PIV_ALG_ED25519 ? 2 : 3;
        const size_t len = k->pubLen - sizeof(StoreHead) - skip;
        ok = memcmp(k->pub + sizeof(StoreHead) + skip, raw, len) == 0;
    }
    if (!ok) {
        LOG_E(TAG, "ECC slot %u did not take the key (%d)", slot, static_cast<int>(res));
        se()->eccDelete(slot);
        return PIV_SW_MEMORY_FAILURE;
    }
    if (!eraseStored(keyRef)) LOG_W(TAG, "Old key %02X left in the key store, not in use", keyRef);
    return PIV_SW_OK;
}

// Stores the complete key k (head included) outside the chip.
uint16_t placeInSoftware(uint8_t keyRef, const SoftKey& k) {
    uint16_t slot = 0;
    if (storeAbsent() && k.alg == PIV_ALG_ECC_P256 && rmemKeySlot(keyRef, &slot)) {
        uint8_t record[RMEM_RECORD_LEN];
        memcpy(record, k.secret, crypto::P256_SCALAR_LEN);
        memcpy(record + crypto::P256_SCALAR_LEN, k.pub + sizeof(StoreHead) + 2, crypto::P256_POINT_LEN);
        const bool ok = eraseElementKey(keyRef) && storeKeyState(keyRef, k.policy(), k.origin()) &&
                        se()->rmemWriteWithHeader(slot, MODULE_ID_MOD_PIV, "piv_key", 0, record, sizeof(record)) ==
                            cdc::hal::SeResult::OK;
        mbedtls_platform_zeroize(record, sizeof(record));
        return ok ? PIV_SW_OK : PIV_SW_MEMORY_FAILURE;
    }
    const KeyStore::Result r = store().put(kStoreNamespace, KeyName(keyRef).text, k.alg, k.pub, k.pubLen, k.secret,
                                           k.secretLen);
    if (r != KeyStore::Result::OK) return storeStatus(r);
    if (eraseElementKey(keyRef)) return PIV_SW_OK;
    // The old key still answers, so the new one must not stay behind it.
    LOG_E(TAG, "Old key %02X not erased, new key dropped", keyRef);
    (void)eraseStored(keyRef);
    return PIV_SW_MEMORY_FAILURE;
}

uint16_t placeKey(uint8_t keyRef, const SoftKey& k) {
    return livesInChip(keyRef, k.alg) ? placeInChip(keyRef, k.alg, &k, k.policy(), k.origin())
                                      : placeInSoftware(keyRef, k);
}

// --- key callbacks -----------------------------------------------------------
bool cbKeyInfo(uint8_t keyRef, piv_key_info_t* out) {
    SoftKeyPtr k = core::wipedPsramAlloc<SoftKey>();
    if (!k || !stateEnsure()) return false;
    const Place place = findKey(keyRef, k.get());
    if (noKey(place)) return false;
    if (place == Place::CHIP) {
        const int idx = pivKeyIndex(keyRef);
        uint8_t slot = 0;
        uint8_t raw[64];
        if (!eccSlotFor(keyRef, &slot) || !chipKey(slot, &out->alg, raw)) return false;
        memcpy(out->policy, g_be.state.key_policy[idx], PIV_POLICY_LEN);
        out->origin = g_be.state.key_origin[idx];
        out->software = false;
        return true;
    }
    out->alg = k->alg;
    memcpy(out->policy, k->policy(), PIV_POLICY_LEN);
    out->origin = k->origin();
    out->software = true;
    return true;
}

bool cbKeyAbsent(uint8_t keyRef) {
    SoftKeyPtr k = core::wipedPsramAlloc<SoftKey>();
    return k && stateEnsure() && findKey(keyRef, k.get()) == Place::NONE;
}

size_t cbKeyPublic(uint8_t keyRef, uint8_t* out, size_t outMax) {
    SoftKeyPtr k = core::wipedPsramAlloc<SoftKey>();
    if (!k) return 0;
    const Place place = findKey(keyRef, k.get());
    if (noKey(place)) return 0;
    if (place == Place::CHIP) {
        uint8_t slot = 0;
        uint8_t alg = 0;
        uint8_t point[crypto::P256_POINT_LEN] = {0x04};
        if (!eccSlotFor(keyRef, &slot) || !chipKey(slot, &alg, point + 1)) return 0;
        const bool ed25519 = alg == PIV_ALG_ED25519;
        if (!setPoint(k.get(), ed25519 ? point + 1 : point, ed25519 ? crypto::ED25519_PUB_LEN : sizeof(point)))
            return 0;
    }
    const size_t len = k->pubLen - sizeof(StoreHead);
    if (len > outMax) return 0;
    memcpy(out, k->publicTlv(), len);
    return len;
}

uint16_t cbKeyGenerate(uint8_t keyRef, uint8_t alg, const uint8_t policy[PIV_POLICY_LEN]) {
    if (!stateEnsure()) return PIV_SW_SECURITY_STATUS;
    if (livesInChip(keyRef, alg)) return placeInChip(keyRef, alg, nullptr, policy, PIV_ORIGIN_GENERATED);
    uint16_t slot = 0;
    const bool toRmem = storeAbsent() && alg == PIV_ALG_ECC_P256 && rmemKeySlot(keyRef, &slot);
    if (!toRmem && store().state() != KeyStore::State::READY) return PIV_SW_CONDITIONS;
    SoftKeyPtr k = core::wipedPsramAlloc<SoftKey>();
    if (!k) return PIV_SW_MEMORY_FAILURE;
    k->alg = alg;
    k->secretLen = pivEccKeyLen(alg);
    uint8_t point[crypto::P384_POINT_LEN];
    bool ok = false;
    if (alg == PIV_ALG_ECC_P256) {
        ok = crypto::p256Generate(strictRandom, k->secret, point) && setPoint(k.get(), point, crypto::P256_POINT_LEN);
    } else if (alg == PIV_ALG_ECC_P384) {
        ok = crypto::p384Generate(strictRandom, k->secret, point) && setPoint(k.get(), point, crypto::P384_POINT_LEN);
    } else if (pivRsaLen(alg) != 0) {
        const uint16_t bits = static_cast<uint16_t>(8 * pivRsaLen(alg));
        LOG_W(TAG, "Generating RSA-%u key (software, slow) for %02X", bits, keyRef);
        ok = crypto::rsaGenerateKey(bits, strictRandom, k->secret, sizeof(k->secret), &k->secretLen) &&
             derivePublic(k.get());
    } else {
        ok = strictRandom(k->secret, k->secretLen) && derivePublic(k.get());
    }
    if (!ok) return PIV_SW_MEMORY_FAILURE;
    k->setHead(policy, PIV_ORIGIN_GENERATED);
    return placeInSoftware(keyRef, *k);
}

uint16_t cbKeyImport(uint8_t keyRef, uint8_t alg, const piv_bytes_t* parts, const uint8_t policy[PIV_POLICY_LEN]) {
    static constexpr uint8_t kExponent[] = {0x01, 0x00, 0x01};
    if (!stateEnsure()) return PIV_SW_SECURITY_STATUS;
    SoftKeyPtr k = core::wipedPsramAlloc<SoftKey>();
    if (!k) return PIV_SW_MEMORY_FAILURE;
    k->alg = alg;
    k->setHead(policy, PIV_ORIGIN_IMPORTED);
    if (pivRsaLen(alg) != 0) {
        const uint16_t bits = static_cast<uint16_t>(8 * pivRsaLen(alg));
        if (!crypto::rsaBuildKey(bits, kExponent, sizeof(kExponent), parts[0].data, parts[0].len, parts[1].data,
                                 parts[1].len, k->secret, sizeof(k->secret), &k->secretLen) ||
            !crypto::rsaCrtMatches(k->secret, k->secretLen, parts[2].data, parts[2].len, parts[3].data, parts[3].len,
                                   parts[4].data, parts[4].len))
            return PIV_SW_DATA_INVALID;
    } else {
        memcpy(k->secret, parts[0].data, parts[0].len);
        k->secretLen = parts[0].len;
    }
    // Refuses a scalar outside [1, n-1].
    if (!derivePublic(k.get())) return PIV_SW_DATA_INVALID;
    return placeKey(keyRef, *k);
}

// Writes raw r || s as DER.
size_t ecdsaDer(const uint8_t* rs, size_t len, uint8_t* out) {
    size_t n = PIV_KEY_RESULT_MAX;
    return x509::ecdsaSignature(rs, len, out, &n) ? n : 0;
}

size_t chipSign(uint8_t keyRef, const uint8_t* in, size_t inLen, uint8_t* out) {
    uint8_t slot = 0;
    uint8_t alg = 0;
    uint8_t raw[64];
    if (!eccSlotFor(keyRef, &slot) || !chipKey(slot, &alg, raw)) return 0;
    if (alg == PIV_ALG_ED25519) {
        return se()->eddsaSign(slot, in, inLen, out) == cdc::hal::SeResult::OK ? crypto::ED25519_SIG_LEN : 0;
    }
    size_t sigLen = 0;
    return inLen == crypto::SHA256_LEN && se()->ecdsaSignDigest(slot, in, raw, &sigLen) == cdc::hal::SeResult::OK
               ? ecdsaDer(raw, crypto::P256_SIG_LEN, out)
               : 0;
}

size_t cbKeySign(uint8_t keyRef, const uint8_t* in, size_t inLen, uint8_t* out) {
    SoftKeyPtr k = core::wipedPsramAlloc<SoftKey>();
    if (!k) return 0;
    switch (findKey(keyRef, k.get())) {
        case Place::NONE:
        case Place::UNREADABLE: return 0;
        case Place::CHIP: return chipSign(keyRef, in, inLen, out);
        default: break;
    }
    uint8_t rs[crypto::P384_SIG_LEN];
    switch (k->alg) {
        case PIV_ALG_ECC_P256:
            return inLen == crypto::P256_SCALAR_LEN && crypto::p256Sign(k->secret, in, rs)
                       ? ecdsaDer(rs, crypto::P256_SIG_LEN, out)
                       : 0;
        case PIV_ALG_ECC_P384:
            return inLen == crypto::P384_SCALAR_LEN && crypto::p384Sign(k->secret, in, rs)
                       ? ecdsaDer(rs, crypto::P384_SIG_LEN, out)
                       : 0;
        case PIV_ALG_ED25519:
            return crypto::ed25519Sign(k->secret, in, inLen, out) ? crypto::ED25519_SIG_LEN : 0;
        default:
            return pivRsaLen(k->alg) == inLen && inLen != 0 &&
                           crypto::rsaPrivate(k->secret, k->secretLen, in, inLen, out)
                       ? inLen
                       : 0;
    }
}

size_t cbKeyAgree(uint8_t keyRef, const uint8_t* peer, size_t peerLen, uint8_t* out) {
    SoftKeyPtr k = core::wipedPsramAlloc<SoftKey>();
    if (!k) return 0;
    const Place place = findKey(keyRef, k.get());
    if (place != Place::RMEM && place != Place::STORE) return 0;
    switch (k->alg) {
        case PIV_ALG_ECC_P256:
            return peerLen == crypto::P256_POINT_LEN && crypto::p256Ecdh(k->secret, peer, out)
                       ? crypto::P256_SCALAR_LEN
                       : 0;
        case PIV_ALG_ECC_P384:
            return peerLen == crypto::P384_POINT_LEN && crypto::p384Ecdh(k->secret, peer, out)
                       ? crypto::P384_SCALAR_LEN
                       : 0;
        case PIV_ALG_X25519:
            return peerLen == crypto::X25519_LEN && crypto::x25519(k->secret, peer, out) ? crypto::X25519_LEN : 0;
        default: return 0;
    }
}

uint16_t cbKeyDelete(uint8_t keyRef) {
    // The key store first: a leftover there would answer once the other is gone.
    if (!stateEnsure() || !eraseStored(keyRef) || !eraseElementKey(keyRef)) return PIV_SW_MEMORY_FAILURE;
    const int idx = pivKeyIndex(keyRef);
    static constexpr uint8_t kNoPolicy[PIV_POLICY_LEN] = {};
    if (idx >= 0 && g_be.state.key_origin[idx] != PIV_ORIGIN_NONE &&
        !storeKeyState(keyRef, kNoPolicy, PIV_ORIGIN_NONE)) {
        LOG_W(TAG, "Policies of the deleted key %02X not cleared", keyRef);
    }
    return PIV_SW_OK;
}

uint16_t cbKeyMove(uint8_t dst, uint8_t src) {
    SoftKeyPtr k = core::wipedPsramAlloc<SoftKey>();
    if (!k || !stateEnsure()) return PIV_SW_MEMORY_FAILURE;
    const Place place = findKey(src, k.get());
    if (noKey(place)) return PIV_SW_REF_NOT_FOUND;
    // The chip gives no key back. A key that went into it could not leave again
    // and would lose key agreement.
    if (place == Place::CHIP || livesInChip(dst, k->alg)) return PIV_SW_CONDITIONS;
    const uint16_t placed = placeInSoftware(dst, *k);
    if (placed != PIV_SW_OK) return placed;
    const uint16_t deleted = cbKeyDelete(src);
    // The source keeps its key: no second copy.
    if (deleted != PIV_SW_OK) (void)cbKeyDelete(dst);
    return deleted;
}

bool cbKeySetTouch(uint8_t keyRef, uint8_t touchPolicy) {
    SoftKeyPtr k = core::wipedPsramAlloc<SoftKey>();
    if (!k || !stateEnsure()) return false;
    const Place place = findKey(keyRef, k.get());
    if (noKey(place)) return false;
    if (place == Place::STORE) {
        const uint8_t policy[PIV_POLICY_LEN] = {k->policy()[PIV_POLICY_PIN], touchPolicy};
        k->setHead(policy, k->origin());
        return store().put(kStoreNamespace, KeyName(keyRef).text, k->alg, k->pub, k->pubLen, k->secret,
                           k->secretLen) == KeyStore::Result::OK;
    }
    g_be.state.key_policy[pivKeyIndex(keyRef)][PIV_POLICY_TOUCH] = touchPolicy;
    return stateSave(&g_be.state);
}

bool anyKeyPresent() {
    SoftKeyPtr k = core::wipedPsramAlloc<SoftKey>();
    if (!k) return true;
    for (int i = 0; i < PIV_KEY_SLOTS; i++) {
        if (!noKey(findKey(pivKeyRef(i), k.get()))) return true;
    }
    return false;
}

// Removes key store records behind a key in the chip or in R-Memory, which an
// interrupted change or an earlier firmware left.
void dropLeftovers() {
    SoftKeyPtr k = core::wipedPsramAlloc<SoftKey>();
    if (!k) return;
    for (int i = 0; i < PIV_KEY_SLOTS; i++) {
        const uint8_t ref = pivKeyRef(i);
        uint8_t slot = 0;
        uint8_t alg = 0;
        uint8_t raw[64];
        // Only a key that was read counts; an element that does not answer is no reason to erase.
        const bool inElement = eccSlotFor(ref, &slot) ? chipKey(slot, &alg, raw)
                                                      : rmemLoad(ref, k.get()) == cdc::hal::SeResult::OK;
        if (inElement) (void)eraseStored(ref);
    }
}

// Loads piv_state, or creates it on a card without keys. A damaged record, and
// an empty slot next to a key, leave the policies and the management key
// unknown: every access is refused until RESET. An element that does not answer
// changes nothing.
bool stateEnsure() {
    if (g_be.stateLoaded) return true;
    if (g_be.stateLost) return false;
    uint16_t slot = 0;
    if (!rmemSlot(PIV_STATE_OFFSET, &slot)) return false;

    cdc::hal::ISecureElement::RMemHeader hdr = {};
    uint16_t plen = 0;
    auto res = se()->rmemReadWithHeader(slot, &hdr, reinterpret_cast<uint8_t*>(&g_be.state),
                                        sizeof(g_be.state), &plen);
    if (res == cdc::hal::SeResult::OK && plen == sizeof(g_be.state) &&
        hdr.moduleId == MODULE_ID_MOD_PIV && g_be.state.version == 1) {
        // Hosts expect the factory key with the algorithm of the reported version; its bytes are the same.
        if (g_be.state.mgmt_is_default) g_be.state.mgmt_alg = PIV_DEFAULT_MGMT_ALG;
        g_be.stateLoaded = true;
        return true;
    }
    if (res != cdc::hal::SeResult::SLOT_EMPTY) {
        g_be.stateLost = rmemUse(slot) == RmemUse::USED;
        LOG_E(TAG, "PIV state %s (%d), nothing written", g_be.stateLost ? "damaged" : "unreadable",
              static_cast<int>(res));
        return false;
    }

    if (anyKeyPresent()) {
        LOG_E(TAG, "PIV keys without a state, refused until a PIV reset");
        g_be.stateLost = true;
        return false;
    }

    // First boot: a random serial, then the factory state.
    memset(&g_be.state, 0, sizeof(g_be.state));
    if (!drawSerial() || !stateFactory() || !stateSave(&g_be.state)) return false;
    g_be.stateLoaded = true;
    LOG_I(TAG, "PIV state initialized (first boot)");
    return true;
}

// --- PIN -----------------------------------------------------------------------
bool cbPinVerify(const char* pin) {
    return core::PinManager::instance().verifyBadgePin(pin, core::PinManager::PinInput::REMOTE);
}
// The format of the new PIN is checked first so a malformed PIN consumes no
// retry; the duress PIN is compared only after the current PIN is verified.
// A grown mismatch count tells a wrong current PIN from any other failure.
piv_pin_change_t cbPinChange(const char* currentPin, const char* newPin) {
    core::PinManager& pm = core::PinManager::instance();
    if (!pm.isBadgePinFormat(newPin)) return PIV_PIN_NEW_REJECTED;
    const uint32_t mismatches = pm.badgeMismatchCount();
    if (pm.changeBadgePin(currentPin, newPin, core::PinManager::PinInput::REMOTE)) return PIV_PIN_CHANGED;
    return pm.badgeMismatchCount() != mismatches ? PIV_PIN_WRONG : PIV_PIN_CHANGE_FAILED;
}
static_assert(PIV_PIN_MIN_DIGITS == core::PinManager::BADGE_PIN_MIN &&
              PIV_PIN_FIELD_LEN == core::PinManager::BADGE_PIN_MAX,
              "PIV VERIFY accepts exactly the badge PIN lengths");

bool cbOwnPin() { return g_be.ownPin.active(); }

void cbPinInfo(uint8_t ref, piv_pin_info_t* out) {
    if (g_be.ownPin.active()) {
        g_be.ownPin.info(ref, out);
        return;
    }
    // The badge PIN is never a factory value, and it has no PUK.
    const core::PinManager& pm = core::PinManager::instance();
    const bool blocked = ref != PIV_KEY_PIN || pm.isRemoteBlocked();
    *out = {core::PinManager::MAX_RETRIES, blocked ? static_cast<uint8_t>(0) : pm.getRemoteRetries(), false};
}

uint32_t cbPinEpoch() {
    // An own PIN does not depend on what happens to the badge PIN.
    constexpr uint32_t kOwnPinFlag = 1u << 31;
    if (g_be.ownPin.active()) return g_be.ownPin.epoch() | kOwnPinFlag;
    const core::PinManager& pm = core::PinManager::instance();
    return (pm.badgeMismatchCount() + pm.badgePinChangeCount() + g_be.ownPin.epoch()) & ~kOwnPinFlag;
}

bool cbOwnVerify(uint8_t ref, const uint8_t field[PIV_PIN_FIELD_LEN]) { return g_be.ownPin.verify(ref, field); }
bool cbOwnSet(uint8_t ref, const uint8_t field[PIV_PIN_FIELD_LEN]) { return g_be.ownPin.set(ref, field); }
bool cbOwnFactory(uint8_t pinRetries, uint8_t pukRetries) { return g_be.ownPin.factory(pinRetries, pukRetries); }

// --- management key ------------------------------------------------------------
bool cbMgmtEncrypt(const uint8_t* in, uint8_t* out) {
    if (!stateEnsure()) return false;
    const uint8_t alg = g_be.state.mgmt_alg;
    if (alg == PIV_ALG_TDES) {
        crypto::tdesEncryptBlock(g_be.state.mgmt_key, in, out);
        return true;
    }
    const size_t keyLen = pivMgmtKeyLen(alg);
    return keyLen != 0 && crypto::aesEncryptBlock(g_be.state.mgmt_key, keyLen, in, out);
}

bool cbMgmtSetKey(uint8_t alg, const uint8_t* key, uint8_t keyLen, bool touch) {
    if (!stateEnsure()) return false;
    if (pivMgmtKeyLen(alg) == 0 || keyLen != pivMgmtKeyLen(alg)) return false;
    piv_state_t previous = g_be.state;
    mbedtls_platform_zeroize(g_be.state.mgmt_key, sizeof(g_be.state.mgmt_key));
    memcpy(g_be.state.mgmt_key, key, keyLen);
    g_be.state.mgmt_alg = alg;
    g_be.state.mgmt_is_default = isDefaultMgmtKey(alg, key) ? 1 : 0;
    g_be.state.mgmt_touch = touch ? 1 : 0;
    const bool saved = stateSave(&g_be.state);
    if (!saved) g_be.state = previous;
    mbedtls_platform_zeroize(&previous, sizeof(previous));
    return saved;
}

// --- touch confirmation ------------------------------------------------------
int64_t touchNowMs() { return esp_timer_get_time() / 1000; }

// The worker waits under the dispatcher lock: it gives up as soon as another
// task waits for that lock (module start or stop).
bool touchAbort() { return scard_lock_wanted(); }

ui::TouchConfirm g_touch(touchNowMs, touchAbort);

bool cbTouchConfirm(piv_touch_reason_t reason, uint8_t keyRef, bool cached) {
    return g_touch.confirm(reason, keyRef, cached);
}

bool cbStateLoad(piv_state_t* out) {
    if (!stateEnsure()) return false;
    memcpy(out, &g_be.state, sizeof(*out));
    mbedtls_platform_zeroize(out->mgmt_key, sizeof(out->mgmt_key));
    return true;
}

// --- data objects ----------------------------------------------------------------
// Objects lie in the key store; the ones only a PIN opens are sealed there. A
// badge without a key store keeps them in the main NVS, where 0.9.4 did. An
// object in the main NVS answers before one in the key store, as with keys.

// Record name of a data object: "o" and the tag in hex, e.g. "o5fc105".
struct ObjectName {
    char text[8];
    explicit ObjectName(uint32_t obj) { snprintf(text, sizeof(text), "o%06" PRIx32, obj & 0xFFFFFFu); }
};

// Erases an object from the main NVS. True when it holds none afterwards.
bool eraseNvsObject(const char* name) {
    core::NvsScope nvs(kNvsNamespace, NVS_READWRITE);
    esp_err_t err = nvs ? nvs_erase_key(nvs, name) : nvs.status();
    if (err == ESP_ERR_NVS_NOT_FOUND) return true;
    if (err == ESP_OK) err = nvs.commit();
    return err == ESP_OK;
}

int cbObjectLoad(uint32_t obj, uint8_t* out, size_t outMax) {
    const ObjectName name(obj);
    size_t len = outMax;
    {
        core::NvsScope nvs(kNvsNamespace, NVS_READONLY);
        const esp_err_t err = nvs ? nvs_get_blob(nvs, name.text, out, &len) : nvs.status();
        if (err == ESP_OK) return static_cast<int>(len);
        if (err != ESP_ERR_NVS_NOT_FOUND) return -1;
    }
    len = outMax;
    KeyStore::Result r;
    if (pivObjectKind(obj) == PIV_OBJECT_STORED_PIN_READ) {
        uint8_t type = 0;
        size_t noPublicPart = 0;
        r = store().get(kStoreNamespace, name.text, &type, nullptr, &noPublicPart, out, &len);
    } else {
        r = store().getBlob(kStoreNamespace, name.text, out, &len);
    }
    return r == KeyStore::Result::OK ? static_cast<int>(len) : -1;
}

uint16_t cbObjectStore(uint32_t obj, const uint8_t* data, size_t len) {
    const ObjectName name(obj);
    if (len == 0) {
        // The key store first, as for keys.
        const KeyStore::Result r = store().erase(kStoreNamespace, name.text);
        const bool gone = r == KeyStore::Result::OK || r == KeyStore::Result::NOT_FOUND || storeAbsent();
        return gone && eraseNvsObject(name.text) ? PIV_SW_OK : PIV_SW_MEMORY_FAILURE;
    }
    if (storeAbsent()) {
        core::NvsScope nvs(kNvsNamespace, NVS_READWRITE);
        esp_err_t err = nvs ? core::nvsSetBulkBlob(nvs, name.text, data, len) : nvs.status();
        if (err == ESP_OK) err = nvs.commit();
        if (err == ESP_ERR_NVS_NOT_ENOUGH_SPACE) return PIV_SW_NO_SPACE;
        return err == ESP_OK ? PIV_SW_OK : PIV_SW_MEMORY_FAILURE;
    }
    const KeyStore::Result r = pivObjectKind(obj) == PIV_OBJECT_STORED_PIN_READ
                                   ? store().put(kStoreNamespace, name.text, 0, nullptr, 0, data, len)
                                   : store().putBlob(kStoreNamespace, name.text, data, len);
    if (r != KeyStore::Result::OK) return storeStatus(r);
    if (eraseNvsObject(name.text)) return PIV_SW_OK;
    (void)store().erase(kStoreNamespace, name.text);
    return PIV_SW_MEMORY_FAILURE;
}

// Erases everything of PIV in the key store except the attestation key and its
// certificate.
bool eraseStoreObjects() {
    const KeyName attestationKey(PIV_KEY_F9);
    const ObjectName attestationCert(PIV_OBJ_ATTESTATION);
    constexpr size_t kBatch = 8;
    char names[kBatch][NVS_KEY_NAME_MAX_SIZE];
    size_t erased = 0;
    do {
        const size_t count = store().list(kStoreNamespace, names, kBatch);
        erased = 0;
        for (size_t i = 0; i < count; i++) {
            if (strcmp(names[i], attestationKey.text) == 0 || strcmp(names[i], attestationCert.text) == 0) continue;
            if (store().erase(kStoreNamespace, names[i]) != KeyStore::Result::OK) return false;
            erased++;
        }
    } while (erased > 0);
    return true;
}

// Erases every key but F9 and every object, then stores the factory state.
// Keys are checked gone rather than trusting the erase results; while one is
// left, the state stays as it is.
bool cbReset() {
    if (!stateEnsure() && !g_be.stateLost) return false;
    if (store().state() == KeyStore::State::FAULT) {
        LOG_E(TAG, "RESET: the key store cannot be read");
        return false;
    }
    bool ok = true;
    for (int i = 0; i < PIV_KEY_SLOTS; i++) {
        const uint8_t ref = pivKeyRef(i);
        if (!eraseStored(ref) || !eraseElementKey(ref)) {
            LOG_E(TAG, "RESET: key %02X not erased", ref);
            ok = false;
        }
    }
    if (!ok || (g_be.stateLost && !drawSerial())) return false;
    ok = eraseStoreObjects();
    core::NvsScope nvs(kNvsNamespace, NVS_READWRITE);
    esp_err_t err = nvs ? nvs_erase_all(nvs) : nvs.status();
    if (err == ESP_OK) err = nvs.commit();
    if (err != ESP_OK || !ok) {
        LOG_E(TAG, "RESET: objects not erased (%d)", static_cast<int>(err));
        ok = false;
    }
    if (g_be.ownPin.active() && !g_be.ownPin.factory(PIV_OWN_PIN_RETRIES, PIV_OWN_PIN_RETRIES)) ok = false;
    if (!stateFactory() || !stateSave(&g_be.state)) return false;
    g_be.stateLoaded = true;
    g_be.stateLost = false;
    return ok;
}

// The backend RNG only produces the ephemeral management-auth witness nonce,
// so the ESP TRNG fallback in getRandom() is acceptable (and avoids a hard
// failure when the SE TRNG is briefly unreachable). Long-term material
// (identifiers, software key scalars) comes from getRandomStrict.
bool cbRng(uint8_t* buf, size_t len) { return se()->getRandom(buf, static_cast<uint16_t>(len)); }

const piv_backend_t g_backend = {
    cbKeyInfo, cbKeyAbsent, cbKeyPublic, cbKeyGenerate, cbKeyImport, cbKeySign, cbKeyAgree, cbKeyMove, cbKeyDelete,
    cbOwnPin, cbPinInfo, cbPinEpoch, cbPinVerify, cbPinChange, cbOwnVerify, cbOwnSet, cbOwnFactory,
    cbMgmtEncrypt, cbMgmtSetKey, cbTouchConfirm,
    cbKeySetTouch,
    cbStateLoad,
    cbObjectLoad, cbObjectStore,
    cbReset,
    cbRng,
};

} // namespace

ui::TouchConfirm& piv_touch() { return g_touch; }

bool piv_reset() { return cbReset(); }

bool piv_own_pin_active() { return g_be.ownPin.active(); }

bool piv_set_own_pin(bool on) {
    const bool ok = on ? g_be.ownPin.factory(PIV_OWN_PIN_RETRIES, PIV_OWN_PIN_RETRIES) : g_be.ownPin.turnOff();
    feedback_report(FEEDBACK_SVC_PIV, FEEDBACK_OP_POLICY, ok ? FEEDBACK_OK : FEEDBACK_FAILED);
    return ok;
}

bool piv_init(const core::IModule::SlotRange& range) {
    g_be.range = range;
    g_be.stateLoaded = false;
    g_be.stateLost = false;

    if (!range.hasEcc || !range.hasRmem) {
        LOG_E(TAG, "PIV slot range incomplete");
        return false;
    }

    if (!stateEnsure() && !g_be.stateLost) {
        LOG_E(TAG, "PIV state init failed");
        return false;
    }
    g_be.ownPin.load();
    if (g_be.stateLoaded) dropLeftovers();
    piv_set_backend(&g_backend);
    return true;
}

} // namespace cdc::mod_piv
