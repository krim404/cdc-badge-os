#include "piv_keys.h"
#include "piv_defs.h"
#include "piv_objects.h"

#include "cdc_hal/ISecureElement.h"
#include "cdc_core/PinManager.h"
#include "cdc_scard/applet.h"
#include "cdc_views/TouchConfirm.h"
#include "cdc_log.h"
#include "tropic_slot_map.h"

#include <nvs.h>
#include <nvs_flash.h>
#include <esp_random.h>
#include <esp_timer.h>

#include <mbedtls/aes.h>
#include <mbedtls/des.h>
#include <mbedtls/ecp.h>
#include <mbedtls/ecdsa.h>
#include <mbedtls/bignum.h>
#include <mbedtls/platform_util.h>

#include <cinttypes>
#include <cstdio>
#include <cstring>

static const char* TAG = "PIV";

namespace cdc::mod_piv {
namespace {

constexpr char kNvsNamespace[] = "mod_piv";
// R-Memory layout from rmemStart: state, 9D software key, then one software
// key per retired slot (tropic_slot_map.h).
constexpr uint16_t PIV_STATE_OFFSET = 0;
constexpr uint16_t PIV_9D_OFFSET = 1;
constexpr uint16_t PIV_RETIRED_OFFSET = 2;
// Software key record: scalar d, then the uncompressed public point.
constexpr size_t SOFT_SCALAR_LEN = 32;
constexpr size_t SOFT_PUB_LEN = 65;
constexpr size_t SOFT_RECORD_LEN = SOFT_SCALAR_LEN + SOFT_PUB_LEN;

// Backend state shared by the C callbacks below.
struct Backend {
    core::IModule::SlotRange range = {};
    piv_state_t state = {};
    bool stateLoaded = false;
    bool stateLost = false;  ///< Keys exist without piv_state: only RESET runs.
};
Backend g_be;

cdc::hal::ISecureElement* se() { return cdc::hal::getSecureElementInstance(); }

int mbedtlsRng(void*, unsigned char* buf, size_t len) {
    esp_fill_random(buf, len);
    return 0;
}

// ECC slot for a hardware-backed key ref (9A/9C/9E). Returns false for 9D.
bool eccSlotFor(uint8_t keyRef, uint8_t* slotOut) {
    if (!g_be.range.hasEcc) return false;
    uint8_t base = g_be.range.eccStart;
    switch (keyRef) {
        case PIV_KEY_9A: *slotOut = base + 0; return true;
        case PIV_KEY_9C: *slotOut = base + 1; return true;
        case PIV_KEY_9E: *slotOut = base + 2; return true;
        default: return false;  // 9D is a software key
    }
}

bool rmemSlot(uint16_t offset, uint16_t* slotOut) {
    if (!g_be.range.hasRmem) return false;
    uint16_t s = g_be.range.rmemStart + offset;
    if (s > g_be.range.rmemEnd) return false;
    *slotOut = s;
    return true;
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

// Writes the factory default 3DES management key, 0102030405060708 three
// times, to key (pivMgmtKeyLen(PIV_ALG_TDES) bytes).
void defaultMgmtKey(uint8_t* key) {
    constexpr size_t kDefaultPattern = 8;
    for (size_t i = 0; i < pivMgmtKeyLen(PIV_ALG_TDES); i++) {
        key[i] = static_cast<uint8_t>((i % kDefaultPattern) + 1);
    }
}

// True for the factory default management key.
bool isDefaultMgmtKey(uint8_t alg, const uint8_t* key) {
    if (alg != PIV_ALG_TDES) return false;
    uint8_t def[PIV_MGMT_KEY_MAX];
    defaultMgmtKey(def);
    return memcmp(key, def, pivMgmtKeyLen(PIV_ALG_TDES)) == 0;
}

// Factory state in g_be.state: no keys, the default 3DES management key,
// fresh CHUID and CCC identifiers. The serial stays.
bool stateFactory() {
    uint8_t serial[PIV_SERIAL_LEN];
    memcpy(serial, g_be.state.serial, sizeof(serial));
    mbedtls_platform_zeroize(&g_be.state, sizeof(g_be.state));
    g_be.state.version = 1;
    memcpy(g_be.state.serial, serial, sizeof(serial));
    g_be.state.mgmt_alg = PIV_ALG_TDES;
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

bool cbKeyPresent(uint8_t keyRef);

bool anyKeyPresent() {
    for (int i = 0; i < PIV_STANDARD_KEYS + PIV_RETIRED_KEY_COUNT; i++) {
        if (cbKeyPresent(pivKeyRef(i))) return true;
    }
    return false;
}

// Loads piv_state, or creates it on a card without keys. An empty state slot
// next to a key leaves the policies and the management key unknown: every
// access is refused until RESET.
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
        g_be.stateLoaded = true;
        return true;
    }
    if (res != cdc::hal::SeResult::SLOT_EMPTY) {
        LOG_E(TAG, "PIV state unreadable or invalid (%d), nothing written", static_cast<int>(res));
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

// --- software P-256 keys (9D and the retired slots) ------------------------
// R-Memory slot of a software key. False for hardware keys and unknown refs.
bool softKeySlot(uint8_t keyRef, uint16_t* slotOut) {
    if (keyRef == PIV_KEY_9D) return rmemSlot(PIV_9D_OFFSET, slotOut);
    const int idx = pivKeyIndex(keyRef, PIV_RETIRED_KEY_COUNT);
    if (idx < PIV_STANDARD_KEYS) return false;
    return rmemSlot(static_cast<uint16_t>(PIV_RETIRED_OFFSET + idx - PIV_STANDARD_KEYS), slotOut);
}

bool loadScalar(uint16_t slot, uint8_t scalar[SOFT_SCALAR_LEN]) {
    cdc::hal::ISecureElement::RMemHeader hdr = {};
    uint8_t buf[SOFT_RECORD_LEN] = {};
    uint16_t plen = 0;
    auto res = se()->rmemReadWithHeader(slot, &hdr, buf, sizeof(buf), &plen);
    bool ok = res == cdc::hal::SeResult::OK && plen == SOFT_RECORD_LEN &&
              hdr.moduleId == MODULE_ID_MOD_PIV;
    if (ok) memcpy(scalar, buf, SOFT_SCALAR_LEN);
    mbedtls_platform_zeroize(buf, sizeof(buf));
    return ok;
}

// mbedTLS RNG callback on the strict secure-element TRNG.
int strictRng(void*, unsigned char* buf, size_t len) {
    return se()->getRandomStrict(buf, static_cast<uint16_t>(len)) ? 0 : MBEDTLS_ERR_ECP_RANDOM_FAILED;
}

bool derivePub(const uint8_t scalar[SOFT_SCALAR_LEN], uint8_t pub[SOFT_PUB_LEN]) {
    mbedtls_ecp_group grp;
    mbedtls_mpi d;
    mbedtls_ecp_point Q;
    mbedtls_ecp_group_init(&grp);
    mbedtls_mpi_init(&d);
    mbedtls_ecp_point_init(&Q);
    size_t olen = 0;
    bool ok = mbedtls_ecp_group_load(&grp, MBEDTLS_ECP_DP_SECP256R1) == 0 &&
              mbedtls_mpi_read_binary(&d, scalar, SOFT_SCALAR_LEN) == 0 &&
              mbedtls_ecp_mul(&grp, &Q, &d, &grp.G, mbedtlsRng, nullptr) == 0 &&
              mbedtls_ecp_point_write_binary(&grp, &Q, MBEDTLS_ECP_PF_UNCOMPRESSED, &olen,
                                             pub, SOFT_PUB_LEN) == 0 &&
              olen == SOFT_PUB_LEN;
    mbedtls_ecp_group_free(&grp);
    mbedtls_mpi_free(&d);
    mbedtls_ecp_point_free(&Q);
    return ok;
}

// True for a P-256 private scalar in [1, n-1].
bool validScalar(const uint8_t scalar[SOFT_SCALAR_LEN]) {
    mbedtls_ecp_group grp;
    mbedtls_mpi d;
    mbedtls_ecp_group_init(&grp);
    mbedtls_mpi_init(&d);
    const bool ok = mbedtls_ecp_group_load(&grp, MBEDTLS_ECP_DP_SECP256R1) == 0 &&
                    mbedtls_mpi_read_binary(&d, scalar, SOFT_SCALAR_LEN) == 0 &&
                    mbedtls_ecp_check_privkey(&grp, &d) == 0;
    mbedtls_ecp_group_free(&grp);
    mbedtls_mpi_free(&d);
    return ok;
}

// Stores the record (scalar, public point) of a software key.
bool softStore(uint16_t slot, const uint8_t scalar[SOFT_SCALAR_LEN], uint8_t pub[SOFT_PUB_LEN]) {
    uint8_t record[SOFT_RECORD_LEN];
    memcpy(record, scalar, SOFT_SCALAR_LEN);
    bool ok = derivePub(record, record + SOFT_SCALAR_LEN) &&
              se()->rmemWriteWithHeader(slot, MODULE_ID_MOD_PIV, "piv_key", 0, record,
                                        sizeof(record)) == cdc::hal::SeResult::OK;
    if (ok) memcpy(pub, record + SOFT_SCALAR_LEN, SOFT_PUB_LEN);
    mbedtls_platform_zeroize(record, sizeof(record));
    return ok;
}

// Draws a scalar in [1, n-1] from the strict TRNG and stores the record.
bool softGenerate(uint16_t slot, uint8_t pub[SOFT_PUB_LEN]) {
    mbedtls_ecp_group grp;
    mbedtls_mpi d;
    mbedtls_ecp_group_init(&grp);
    mbedtls_mpi_init(&d);
    uint8_t scalar[SOFT_SCALAR_LEN];
    bool ok = mbedtls_ecp_group_load(&grp, MBEDTLS_ECP_DP_SECP256R1) == 0 &&
              mbedtls_ecp_gen_privkey(&grp, &d, strictRng, nullptr) == 0 &&
              mbedtls_mpi_write_binary(&d, scalar, SOFT_SCALAR_LEN) == 0 &&
              softStore(slot, scalar, pub);
    mbedtls_platform_zeroize(scalar, sizeof(scalar));
    mbedtls_ecp_group_free(&grp);
    mbedtls_mpi_free(&d);
    return ok;
}

bool softSign(uint16_t slot, const uint8_t digest[32], uint8_t rs[64]) {
    uint8_t scalar[SOFT_SCALAR_LEN];
    if (!loadScalar(slot, scalar)) return false;
    mbedtls_ecp_group grp;
    mbedtls_mpi d, r, s;
    mbedtls_ecp_group_init(&grp);
    mbedtls_mpi_init(&d);
    mbedtls_mpi_init(&r);
    mbedtls_mpi_init(&s);
    bool ok = mbedtls_ecp_group_load(&grp, MBEDTLS_ECP_DP_SECP256R1) == 0 &&
              mbedtls_mpi_read_binary(&d, scalar, SOFT_SCALAR_LEN) == 0 &&
              mbedtls_ecdsa_sign(&grp, &r, &s, &d, digest, 32, mbedtlsRng, nullptr) == 0 &&
              mbedtls_mpi_write_binary(&r, rs, 32) == 0 &&
              mbedtls_mpi_write_binary(&s, rs + 32, 32) == 0;
    mbedtls_platform_zeroize(scalar, sizeof(scalar));
    mbedtls_ecp_group_free(&grp);
    mbedtls_mpi_free(&d);
    mbedtls_mpi_free(&r);
    mbedtls_mpi_free(&s);
    return ok;
}

bool softEcdh(uint16_t slot, const uint8_t peer[SOFT_PUB_LEN], uint8_t sharedX[32]) {
    uint8_t scalar[SOFT_SCALAR_LEN];
    if (!loadScalar(slot, scalar)) return false;
    mbedtls_ecp_group grp;
    mbedtls_mpi d;
    mbedtls_ecp_point Q, S;
    mbedtls_ecp_group_init(&grp);
    mbedtls_mpi_init(&d);
    mbedtls_ecp_point_init(&Q);
    mbedtls_ecp_point_init(&S);
    bool ok = peer[0] == 0x04 &&
              mbedtls_ecp_group_load(&grp, MBEDTLS_ECP_DP_SECP256R1) == 0 &&
              mbedtls_mpi_read_binary(&d, scalar, SOFT_SCALAR_LEN) == 0 &&
              mbedtls_ecp_point_read_binary(&grp, &Q, peer, SOFT_PUB_LEN) == 0 &&
              mbedtls_ecp_check_pubkey(&grp, &Q) == 0 &&
              mbedtls_ecp_mul(&grp, &S, &d, &Q, mbedtlsRng, nullptr) == 0 &&
              mbedtls_mpi_write_binary(&S.MBEDTLS_PRIVATE(X), sharedX, 32) == 0;
    mbedtls_platform_zeroize(scalar, sizeof(scalar));
    mbedtls_ecp_group_free(&grp);
    mbedtls_mpi_free(&d);
    mbedtls_ecp_point_free(&Q);
    mbedtls_ecp_point_free(&S);
    return ok;
}

// --- backend callbacks -----------------------------------------------------
bool cbKeyPresent(uint8_t keyRef) {
    uint8_t slot = 0;
    if (eccSlotFor(keyRef, &slot)) return se()->eccSlotUsed(slot);
    uint16_t rslot = 0;
    if (!softKeySlot(keyRef, &rslot)) return false;
    uint8_t scalar[SOFT_SCALAR_LEN];
    bool p = loadScalar(rslot, scalar);
    mbedtls_platform_zeroize(scalar, sizeof(scalar));
    return p;
}

bool cbKeySign(uint8_t keyRef, const uint8_t digest[32], uint8_t rs[64]) {
    uint8_t slot = 0;
    if (eccSlotFor(keyRef, &slot)) {
        size_t sigLen = 0;
        const auto res = se()->ecdsaSignDigest(slot, digest, rs, &sigLen);
        if (res != cdc::hal::SeResult::OK) {
            LOG_W(TAG, "Sign with ECC slot %u failed (%d)", slot, static_cast<int>(res));
        }
        return res == cdc::hal::SeResult::OK;
    }
    uint16_t rslot = 0;
    return softKeySlot(keyRef, &rslot) && softSign(rslot, digest, rs);
}

// Records policies and origin of the key at table index idx.
bool storeKeyRecord(int idx, uint8_t pinPolicy, uint8_t touchPolicy, uint8_t origin) {
    g_be.state.key_policy[idx][PIV_POLICY_PIN] = pinPolicy;
    g_be.state.key_policy[idx][PIV_POLICY_TOUCH] = touchPolicy;
    g_be.state.key_origin[idx] = origin;
    return stateSave(&g_be.state);
}

bool cbKeyGenerate(uint8_t keyRef, uint8_t pinPolicy, uint8_t touchPolicy, uint8_t pub[65]) {
    const int idx = pivKeyIndex(keyRef, PIV_RETIRED_KEY_COUNT);
    if (idx < 0 || !stateEnsure()) return false;
    uint8_t slot = 0;
    uint16_t rslot = 0;
    if (eccSlotFor(keyRef, &slot)) {
        se()->eccDelete(slot);
        if (se()->eccGenerate(slot, cdc::hal::EccCurve::P256) != cdc::hal::SeResult::OK)
            return false;
        // lt_ecc_key_read writes 64 raw bytes (X||Y); PIV needs the
        // uncompressed point 0x04||X||Y.
        uint8_t raw[64];
        if (se()->eccGetPublicKey(slot, raw, nullptr) != cdc::hal::SeResult::OK) return false;
        pub[0] = 0x04;
        memcpy(pub + 1, raw, 64);
    } else if (!softKeySlot(keyRef, &rslot) || !softGenerate(rslot, pub)) {
        return false;
    }
    return storeKeyRecord(idx, pinPolicy, touchPolicy, PIV_ORIGIN_GENERATED);
}

bool cbKeyImport(uint8_t keyRef, const uint8_t scalar[PIV_EC_SCALAR_LEN], uint8_t pinPolicy,
                 uint8_t touchPolicy) {
    const int idx = pivKeyIndex(keyRef, PIV_RETIRED_KEY_COUNT);
    if (idx < 0 || !stateEnsure() || !validScalar(scalar)) return false;
    uint8_t slot = 0;
    uint16_t rslot = 0;
    uint8_t pub[SOFT_PUB_LEN];
    if (eccSlotFor(keyRef, &slot)) {
        se()->eccDelete(slot);
        if (se()->eccImport(slot, scalar, cdc::hal::EccCurve::P256) != cdc::hal::SeResult::OK)
            return false;
    } else if (!softKeySlot(keyRef, &rslot) || !softStore(rslot, scalar, pub)) {
        return false;
    }
    return storeKeyRecord(idx, pinPolicy, touchPolicy, PIV_ORIGIN_IMPORTED);
}

bool cbKeyPubkey(uint8_t keyRef, uint8_t pub[65]) {
    uint8_t slot = 0;
    if (eccSlotFor(keyRef, &slot)) {
        uint8_t raw[64];
        if (se()->eccGetPublicKey(slot, raw, nullptr) != cdc::hal::SeResult::OK) return false;
        pub[0] = 0x04;
        memcpy(pub + 1, raw, 64);
        return true;
    }
    uint16_t rslot = 0;
    uint8_t scalar[SOFT_SCALAR_LEN];
    bool ok = softKeySlot(keyRef, &rslot) && loadScalar(rslot, scalar) && derivePub(scalar, pub);
    mbedtls_platform_zeroize(scalar, sizeof(scalar));
    return ok;
}

bool cbKeyEcdh(uint8_t keyRef, const uint8_t peer[65], uint8_t sharedX[32]) {
    uint16_t rslot = 0;
    return softKeySlot(keyRef, &rslot) && softEcdh(rslot, peer, sharedX);
}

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
uint8_t cbPinRetries() { return core::PinManager::instance().getRemoteRetries(); }
uint8_t cbPinRetriesMax() { return core::PinManager::MAX_RETRIES; }
static_assert(PIV_PIN_MIN_DIGITS == core::PinManager::BADGE_PIN_MIN &&
              PIV_PIN_FIELD_LEN == core::PinManager::BADGE_PIN_MAX,
              "PIV VERIFY accepts exactly the badge PIN lengths");
bool cbPinBlocked() { return core::PinManager::instance().isRemoteBlocked(); }
uint32_t cbPinEpoch() {
    const core::PinManager& pm = core::PinManager::instance();
    return pm.badgeMismatchCount() + pm.badgePinChangeCount();
}

bool cbMgmtEncrypt(const uint8_t* in, uint8_t* out) {
    if (!stateEnsure()) return false;
    const uint8_t alg = g_be.state.mgmt_alg;
    if (alg == PIV_ALG_TDES) {
        mbedtls_des3_context des;
        mbedtls_des3_init(&des);
        bool ok = mbedtls_des3_set3key_enc(&des, g_be.state.mgmt_key) == 0 &&
                  mbedtls_des3_crypt_ecb(&des, in, out) == 0;
        mbedtls_des3_free(&des);
        return ok;
    }
    const size_t keyLen = pivMgmtKeyLen(alg);
    if (keyLen == 0) return false;
    mbedtls_aes_context aes;
    mbedtls_aes_init(&aes);
    bool ok = mbedtls_aes_setkey_enc(&aes, g_be.state.mgmt_key, keyLen * 8) == 0 &&
              mbedtls_aes_crypt_ecb(&aes, MBEDTLS_AES_ENCRYPT, in, out) == 0;
    mbedtls_aes_free(&aes);
    return ok;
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

bool cbKeySetTouch(uint8_t keyRef, uint8_t touchPolicy) {
    const int idx = pivKeyIndex(keyRef, PIV_RETIRED_KEY_COUNT);
    if (idx < 0 || !stateEnsure()) return false;
    g_be.state.key_policy[idx][PIV_POLICY_TOUCH] = touchPolicy;
    return stateSave(&g_be.state);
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

// NVS key of a data object: "o" and the tag in hex, e.g. "o5fc105".
constexpr size_t NVS_OBJECT_KEY_LEN = 8;
void nvsKeyFor(uint32_t obj, char key[NVS_OBJECT_KEY_LEN]) {
    snprintf(key, NVS_OBJECT_KEY_LEN, "o%06" PRIx32, obj & 0xFFFFFFu);
}

int cbObjectLoad(uint32_t obj, uint8_t* out, size_t outMax) {
    char key[NVS_OBJECT_KEY_LEN];
    nvsKeyFor(obj, key);
    nvs_handle_t h;
    if (nvs_open(kNvsNamespace, NVS_READONLY, &h) != ESP_OK) return -1;
    size_t len = outMax;
    esp_err_t err = nvs_get_blob(h, key, out, &len);
    nvs_close(h);
    if (err != ESP_OK) return -1;
    return static_cast<int>(len);
}

bool cbObjectStore(uint32_t obj, const uint8_t* data, size_t len) {
    char key[NVS_OBJECT_KEY_LEN];
    nvsKeyFor(obj, key);
    nvs_handle_t h;
    if (nvs_open(kNvsNamespace, NVS_READWRITE, &h) != ESP_OK) return false;
    esp_err_t err = (len == 0) ? nvs_erase_key(h, key) : nvs_set_blob(h, key, data, len);
    if (err == ESP_ERR_NVS_NOT_FOUND && len == 0) err = ESP_OK;
    if (err == ESP_OK) err = nvs_commit(h);
    nvs_close(h);
    return err == ESP_OK;
}

// Erases every key and the object namespace, then stores the factory state.
// Keys are checked gone rather than trusting the erase results (an empty slot
// may answer an error); while one is left, the state stays as it is.
bool cbReset() {
    if (!stateEnsure() && !g_be.stateLost) return false;
    bool ok = true;
    for (int i = 0; i < PIV_STANDARD_KEYS + PIV_RETIRED_KEY_COUNT; i++) {
        const uint8_t ref = pivKeyRef(i);
        uint8_t slot = 0;
        uint16_t rslot = 0;
        if (eccSlotFor(ref, &slot)) {
            se()->eccDelete(slot);
        } else if (softKeySlot(ref, &rslot)) {
            se()->rmemErase(rslot);
        }
        if (cbKeyPresent(ref)) {
            LOG_E(TAG, "RESET: key %02X not erased", ref);
            ok = false;
        }
    }
    if (!ok || (g_be.stateLost && !drawSerial())) return false;
    nvs_handle_t h;
    esp_err_t err = nvs_open(kNvsNamespace, NVS_READWRITE, &h);
    if (err == ESP_OK) {
        err = nvs_erase_all(h);
        if (err == ESP_OK) err = nvs_commit(h);
        nvs_close(h);
    }
    if (err != ESP_OK) {
        LOG_E(TAG, "RESET: objects not erased (%d)", static_cast<int>(err));
        ok = false;
    }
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
    cbKeyPresent, cbKeySign, cbKeyGenerate, cbKeyImport, cbKeyPubkey, cbKeyEcdh,
    cbPinVerify, cbPinChange, cbPinRetries, cbPinRetriesMax, cbPinBlocked, cbPinEpoch,
    cbMgmtEncrypt, cbMgmtSetKey, cbTouchConfirm,
    cbKeySetTouch,
    cbStateLoad,
    cbObjectLoad, cbObjectStore,
    cbReset,
    cbRng,
    PIV_RETIRED_KEY_COUNT,
};

} // namespace

ui::TouchConfirm& piv_touch() { return g_touch; }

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
    piv_set_backend(&g_backend);
    return true;
}

} // namespace cdc::mod_piv
