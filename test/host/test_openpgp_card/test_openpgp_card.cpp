/**
 * \file
 * \brief Host unit test for the OpenPGP card (mod_gpg openpgp.cpp).
 *
 * Runs APDUs against the firmware's applet with the real PIN store
 * (PinManager), KDF, UIF and algorithm-attribute code, on models of NVS and
 * the TROPIC01 R-Memory. Covers the status words and counters of PW1, PW3 and
 * the Resetting Code with and without KDF, the card reset with blocked PINs,
 * own retry limits, DO C4, DO FA, DO 7F66, SELECT DATA, one certificate per
 * key role, keys in the secure element, in R-Memory and in the key store,
 * attestation, and a card state and keys stored by 0.9.4. The key store is a
 * map, the key operations are models (crypto_model.cpp).
 */

#include <algorithm>
#include <atomic>
#include <cstdint>
#include <cstring>
#include <map>
#include <new>
#include <string>
#include <thread>
#include <vector>

#include "cdc_hal/ISecureElement.h"

// The test reconstructs the singleton to model a reboot.
#define private public
#include "cdc_core/NvsSpace.h"
#include "cdc_core/PinManager.h"
#undef private

#include "cdc_core/Crypto.h"
#include "cdc_core/KeyStore.h"
#include "cdc_core/MainWatchdog.h"
#include "cdc_core/Rsa.h"
#include "cdc_core/X509.h"
#include "cdc_core/usb_applet_lock.h"
#include "cdc_scard/ccid.h"
#include "cdc_views/TouchConfirm.h"
#include "cdc_log.h"
#include "esp_mac.h"
#include "esp_random.h"
#include "esp_timer.h"
#include "mod_gpg/GpgStorage.h"
#include "mod_gpg/gpg.h"
#include "mod_gpg/openpgp/openpgp.h"
#include "nvs.h"
#include "tropic_slot_map.h"
#include "usb_badge/ccid_descriptor.h"
#include "../../../components/mod_gpg/src/openpgp/ecdh.h"
#include "../../../components/mod_gpg/src/openpgp/fingerprint.h"

#include "../fakes/PowerManagerModel.h"

#include <unity.h>

using cdc::core::PinManager;
using cdc::hal::ISecureElement;
using cdc::hal::SeResult;
using Bytes = std::vector<uint8_t>;

// ---------------------------------------------------------------------------
// Models
// ---------------------------------------------------------------------------

static std::map<std::string, Bytes> s_nvs;
static std::string s_openNs;
static bool s_nvsWritable = true;
static size_t s_nvsFree = 8820;

esp_err_t nvs_open(const char* ns, nvs_open_mode_t, nvs_handle_t* handle) {
    s_openNs = ns;
    *handle = 1;
    return ESP_OK;
}
void nvs_close(nvs_handle_t) {}
esp_err_t nvs_get_blob(nvs_handle_t, const char* key, void* out, size_t* length) {
    const auto it = s_nvs.find(s_openNs + "/" + key);
    if (it == s_nvs.end()) return ESP_ERR_NVS_NOT_FOUND;
    if (out && it->second.size() > *length) return ESP_ERR_NVS_INVALID_LENGTH;
    if (out) std::memcpy(out, it->second.data(), it->second.size());
    *length = it->second.size();
    return ESP_OK;
}
esp_err_t nvs_set_blob(nvs_handle_t, const char* key, const void* value, size_t length) {
    TEST_ASSERT_TRUE_MESSAGE(std::strlen(key) <= 15, "NVS key too long");
    if (!s_nvsWritable) return ESP_FAIL;
    const uint8_t* v = static_cast<const uint8_t*>(value);
    s_nvs[s_openNs + "/" + key].assign(v, v + length);
    return ESP_OK;
}
esp_err_t nvs_erase_key(nvs_handle_t, const char* key) {
    return s_nvs.erase(s_openNs + "/" + key) ? ESP_OK : ESP_ERR_NVS_NOT_FOUND;
}
esp_err_t nvs_commit(nvs_handle_t) { return ESP_OK; }
esp_err_t nvs_set_str(nvs_handle_t, const char*, const char*) { return ESP_FAIL; }
esp_err_t nvs_get_str(nvs_handle_t, const char*, char*, size_t*) { return ESP_FAIL; }
esp_err_t nvs_get_stats(const char*, nvs_stats_t* stats) {
    stats->available_entries = s_nvsFree;
    return ESP_OK;
}
const char* esp_err_to_name(esp_err_t) { return ""; }

/** \brief The key store as a map; the sealing is tested in test_keystore. */
struct KeyStoreModel {
    struct Record {
        uint8_t type;
        Bytes pub;
        Bytes secret;
    };
    std::map<std::string, Record> records;
    cdc::core::KeyStore::Result writeResult = cdc::core::KeyStore::Result::OK;
    cdc::core::KeyStore::State state = cdc::core::KeyStore::State::READY;
};
static KeyStoreModel s_store;

namespace cdc::core {
static std::string recordKey(const char* ns, const char* name) { return std::string(ns) + "/" + name; }
static bool storeReady() { return s_store.state == KeyStore::State::READY; }

KeyStore& KeyStore::instance() {
    static KeyStore store;
    return store;
}
KeyStore::State KeyStore::state() const { return s_store.state; }
KeyStore::Result KeyStore::put(const char* ns, const char* name, uint8_t type, const uint8_t* pub, size_t pubLen,
                               const uint8_t* secret, size_t secretLen) {
    if (!storeReady()) return Result::UNAVAILABLE;
    if (s_store.writeResult != Result::OK) return s_store.writeResult;
    s_store.records[recordKey(ns, name)] = {type, Bytes(pub, pub + pubLen), Bytes(secret, secret + secretLen)};
    return Result::OK;
}
KeyStore::Result KeyStore::get(const char* ns, const char* name, uint8_t* type, uint8_t* pub, size_t* pubLen,
                               uint8_t* secret, size_t* secretLen) {
    if (!storeReady()) return Result::UNAVAILABLE;
    const auto it = s_store.records.find(recordKey(ns, name));
    if (it == s_store.records.end()) return Result::NOT_FOUND;
    const KeyStoreModel::Record& r = it->second;
    if (r.pub.size() > *pubLen || r.secret.size() > *secretLen) return Result::BUFFER_TOO_SMALL;
    *type = r.type;
    std::copy(r.pub.begin(), r.pub.end(), pub);
    std::copy(r.secret.begin(), r.secret.end(), secret);
    *pubLen = r.pub.size();
    *secretLen = r.secret.size();
    return Result::OK;
}
KeyStore::Result KeyStore::putBlob(const char* ns, const char* name, const uint8_t* data, size_t len) {
    return put(ns, name, 0, data, len, nullptr, 0);
}
KeyStore::Result KeyStore::getBlob(const char* ns, const char* name, uint8_t* out, size_t* len) {
    uint8_t type = 0;
    size_t secretLen = 0;
    return get(ns, name, &type, out, len, nullptr, &secretLen);
}
KeyStore::Result KeyStore::erase(const char* ns, const char* name) {
    if (!storeReady()) return Result::UNAVAILABLE;
    return s_store.records.erase(recordKey(ns, name)) ? Result::OK : Result::NOT_FOUND;
}
size_t KeyStore::list(const char* ns, char (*names)[NVS_KEY_NAME_MAX_SIZE], size_t max) {
    const std::string prefix = std::string(ns) + "/";
    size_t count = 0;
    for (const auto& [key, record] : s_store.records) {
        if (count == max || key.compare(0, prefix.size(), prefix) != 0) continue;
        std::snprintf(names[count++], NVS_KEY_NAME_MAX_SIZE, "%s", key.c_str() + prefix.size());
    }
    return count;
}
}  // namespace cdc::core

/** \brief R-Memory with record headers, ECC slots and random numbers; slot 0 holds the badge key. */
class ModelSe : public ISecureElement {
public:
    struct EccKey {
        cdc::hal::EccCurve curve;
        Bytes secret;
    };
    std::map<uint16_t, Bytes> rmem;
    std::map<uint8_t, EccKey> ecc;
    uint32_t nextRandom = 1;

    bool init() override { return true; }
    bool start() override { return true; }
    void stop() override {}
    cdc::core::ServiceState getState() const override { return cdc::core::ServiceState{}; }
    const char* getName() const override { return "model"; }
    bool sessionStart() override { return true; }
    void sessionEnd() override {}
    bool isSessionActive() const override { return true; }
    void sleep() override {}
    SeResult pairingKeyWrite(uint8_t, const uint8_t[32]) override { return SeResult::NOT_SUPPORTED; }
    SeResult pairingKeyInvalidate(uint8_t) override { return SeResult::NOT_SUPPORTED; }
    uint8_t activePairingSlot() const override { return 0; }
    SeResult eccGenerate(uint8_t slot, cdc::hal::EccCurve curve) override {
        uint8_t secret[32];
        getRandomStrict(secret, sizeof(secret));
        return eccImport(slot, secret, curve);
    }
    SeResult eccImport(uint8_t slot, const uint8_t* secret, cdc::hal::EccCurve curve) override {
        if (ecc.count(slot)) return SeResult::SLOT_OCCUPIED;
        ecc[slot] = {curve, Bytes(secret, secret + 32)};
        return SeResult::OK;
    }
    SeResult eccGetPublicKey(uint8_t slot, uint8_t* pub, cdc::hal::EccCurve* curve) override {
        const auto it = ecc.find(slot);
        if (it == ecc.end()) return SeResult::SLOT_EMPTY;
        *curve = it->second.curve;
        if (*curve == cdc::hal::EccCurve::ED25519) {
            return cdc::crypto::ed25519PublicKey(it->second.secret.data(), pub) ? SeResult::OK : SeResult::ERROR;
        }
        uint8_t point[cdc::crypto::P256_POINT_LEN];
        if (!cdc::crypto::p256PublicKey(it->second.secret.data(), point)) return SeResult::ERROR;
        std::memcpy(pub, point + 1, 64);
        return SeResult::OK;
    }
    SeResult eccDelete(uint8_t slot) override { return ecc.erase(slot) ? SeResult::OK : SeResult::SLOT_EMPTY; }
    bool eccSlotUsed(uint8_t slot) const override { return ecc.count(slot) != 0; }
    SeResult ecdsaSign(uint8_t slot, const uint8_t* msg, size_t len, uint8_t* sig, size_t* sigLen) override {
        uint8_t digest[cdc::crypto::SHA256_LEN];
        return cdc::crypto::sha256(msg, len, digest) ? ecdsaSignDigest(slot, digest, sig, sigLen) : SeResult::ERROR;
    }
    SeResult ecdsaSignDigest(uint8_t slot, const uint8_t digest[32], uint8_t* sig, size_t* sigLen) override {
        const auto it = ecc.find(slot);
        if (it == ecc.end()) return SeResult::SLOT_EMPTY;
        *sigLen = 64;
        return cdc::crypto::p256Sign(it->second.secret.data(), digest, sig) ? SeResult::OK : SeResult::ERROR;
    }
    SeResult eddsaSign(uint8_t slot, const uint8_t* msg, size_t len, uint8_t* sig) override {
        const auto it = ecc.find(slot);
        if (it == ecc.end()) return SeResult::SLOT_EMPTY;
        return cdc::crypto::ed25519Sign(it->second.secret.data(), msg, len, sig) ? SeResult::OK : SeResult::ERROR;
    }
    SeResult rmemRead(uint16_t slot, uint8_t* data, uint16_t maxLen, uint16_t* actual) override {
        const auto it = rmem.find(slot);
        if (it == rmem.end()) { if (actual) *actual = 0; return SeResult::SLOT_EMPTY; }
        if (it->second.size() > maxLen) return SeResult::INVALID_PARAM;
        std::memcpy(data, it->second.data(), it->second.size());
        if (actual) *actual = static_cast<uint16_t>(it->second.size());
        return SeResult::OK;
    }
    SeResult rmemWrite(uint16_t slot, const uint8_t* d, uint16_t n) override {
        if (rmem.count(slot)) return SeResult::SLOT_OCCUPIED;
        rmem[slot].assign(d, d + n);
        return SeResult::OK;
    }
    SeResult rmemErase(uint16_t slot) override { rmem.erase(slot); return SeResult::OK; }
    SeResult rmemWriteWithHeader(uint16_t slot, uint8_t module, const char*, uint8_t, const uint8_t* d, uint16_t n) override {
        RMemHeader header = {};
        header.moduleId = module;
        header.payloadLen = n;
        header.slot = slot;
        const auto* h = reinterpret_cast<const uint8_t*>(&header);
        rmem[slot].assign(h, h + sizeof(header));
        rmem[slot].insert(rmem[slot].end(), d, d + n);
        return SeResult::OK;
    }
    SeResult rmemReadWithHeader(uint16_t slot, RMemHeader* header, uint8_t* out, uint16_t cap, uint16_t* n) override {
        const auto it = rmem.find(slot);
        if (it == rmem.end()) return SeResult::SLOT_EMPTY;
        std::memcpy(header, it->second.data(), sizeof(*header));
        if (header->payloadLen > cap) return SeResult::INVALID_PARAM;
        std::memcpy(out, it->second.data() + sizeof(*header), header->payloadLen);
        *n = header->payloadLen;
        return SeResult::OK;
    }
    bool getRandom(uint8_t* b, uint16_t n) override { return getRandomStrict(b, n); }
    bool getRandomStrict(uint8_t* b, uint16_t n) override {
        for (uint16_t i = 0; i < n; i++) {
            nextRandom = nextRandom * 1103515245u + 12345u;
            b[i] = static_cast<uint8_t>(nextRandom >> 16);
        }
        return true;
    }
    bool getChipId(uint8_t* id, uint8_t len) override {
        std::memset(id, 0x1D, len);
        return true;
    }
    bool getFwVersion(uint8_t[4], uint8_t[4]) override { return false; }
    bool fwUpdateRecommended() const override { return false; }
    uint16_t getRmemSlotSize() const override { return RMEM_SLOT_SIZE; }
};

static ModelSe s_se;
static PowerManagerModel s_power;

namespace cdc::hal {
ISecureElement* getSecureElementInstance() { return &s_se; }
IPowerManager* getPowerManagerInstance() { return &s_power; }
}  // namespace cdc::hal

namespace cdc::core {
void mainWatchdogPause() {}
void mainWatchdogResume() {}
}  // namespace cdc::core

void esp_fill_random(void* buf, size_t len) { std::memset(buf, 0x5A, len); }
int64_t esp_timer_get_time(void) { return 0; }
esp_err_t esp_efuse_mac_get_default(uint8_t* mac) {
    for (int i = 0; i < 6; i++) mac[i] = static_cast<uint8_t>(i);
    return ESP_OK;
}

extern "C" {
void log_write(log_level_t, const char*, const char*, ...) {}
bool usb_applets_locked(void) { return false; }
uint32_t usb_applets_lock_count(void) { return 0; }

bool gpg_init(void) { return gpg_storage_ready(); }
bool scard_lock_wanted(void) { return false; }
}

size_t ccid_max_apdu_length(void) { return CCID_MAX_MESSAGE_LENGTH - CCID_HEADER_SIZE; }
size_t ccid_max_response_apdu_length(void) { return CCID_MAX_RESPONSE_LENGTH - CCID_HEADER_SIZE; }

/** \brief Password checks reported to the badge user. */
struct VerifyReport {
    bool accepted;
    int remaining;
};
static std::vector<VerifyReport> s_verifyReports;
static feedback_op_t s_lastOp;
extern "C" void feedback_report(feedback_service_t, feedback_op_t op, feedback_result_t) { s_lastOp = op; }
extern "C" void feedback_report_verify(feedback_service_t, bool accepted, int remaining) {
    s_verifyReports.push_back({accepted, remaining});
}

// ---------------------------------------------------------------------------
// Helpers
// ---------------------------------------------------------------------------

struct Response {
    Bytes data;
    uint16_t sw;
};

static Response transceive(const Bytes& apdu) {
    static uint8_t resp[CCID_MAX_RESPONSE_LENGTH - CCID_HEADER_SIZE];
    const int n = openpgp_process_apdu(apdu.data(), apdu.size(), resp, sizeof(resp));
    return {Bytes(resp, resp + n - 2), static_cast<uint16_t>((resp[n - 2] << 8) | resp[n - 1])};
}

/** \brief Sends one extended APDU without Le, as ykman does. */
static Response send(uint8_t ins, uint8_t p1, uint8_t p2, const Bytes& data = {}) {
    Bytes apdu = {0x00, ins, p1, p2};
    if (!data.empty()) {
        apdu.push_back(0);
        apdu.push_back(static_cast<uint8_t>(data.size() >> 8));
        apdu.push_back(static_cast<uint8_t>(data.size()));
        apdu.insert(apdu.end(), data.begin(), data.end());
    }
    return transceive(apdu);
}

/** \brief GET DATA; fetches a response sent in parts. */
static Response getData(uint16_t tag) {
    Response r = send(0xCA, tag >> 8, tag & 0xFF);
    while ((r.sw & 0xFF00) == 0x6100) {
        const Response part = send(0xC0, 0x00, 0x00);
        r.data.insert(r.data.end(), part.data.begin(), part.data.end());
        r.sw = part.sw;
    }
    return r;
}
static uint16_t putData(uint16_t tag, const Bytes& data) { return send(0xDA, tag >> 8, tag & 0xFF, data).sw; }
static Bytes text(const char* s) { return Bytes(s, s + std::strlen(s)); }
static uint16_t verify(uint8_t ref, const Bytes& pin) { return send(0x20, 0x00, ref, pin).sw; }
static Bytes concat(Bytes a, const Bytes& b) { a.insert(a.end(), b.begin(), b.end()); return a; }
static Bytes pwStatus() { return getData(DO_PW_STATUS).data; }
static void selectCard() {
    TEST_ASSERT_EQUAL_HEX16(0x9000, send(0xA4, 0x04, 0x00, {0xD2, 0x76, 0x00, 0x01, 0x24, 0x01}).sw);
}

static const Bytes PW1 = text("123456");
static const Bytes PW3 = text("12345678");
static const Bytes USER_HASH(32, 0xA1);
static const Bytes ADMIN_HASH(32, 0xA3);
static const Bytes INVALID_PIN(8, 0x00);  ///< The PIN `ykman openpgp reset` blocks the card with.

/** \brief Turns KDF on (SHA-256); PW1 and PW3 are USER_HASH and ADMIN_HASH then. */
static void enableKdf() {
    TEST_ASSERT_EQUAL_HEX16(0x9000, verify(0x83, PW3));
    Bytes kdf = {0x81, 0x01, 0x03, 0x82, 0x01, 0x08, 0x83, 0x04, 0x00, 0x01, 0x00, 0x00,
                 0x84, 0x08, 1, 2, 3, 4, 5, 6, 7, 8, 0x87, 0x20};
    kdf = concat(kdf, USER_HASH);
    kdf = concat(concat(kdf, {0x88, 0x20}), ADMIN_HASH);
    TEST_ASSERT_EQUAL_HEX16(0x9000, putData(DO_KDF, kdf));
}

/** \brief Runs `op` while a badge user confirms every touch prompt. */
template <typename Op>
static void withTouch(Op op) {
    std::atomic<bool> done{false};
    std::thread user([&] {
        while (!done) {
            cdc::ui::TouchConfirm::Request request;
            if (openpgp_touch().takeRequest(&request)) openpgp_touch().answer(request.id, true);
            std::this_thread::yield();
        }
    });
    op();
    done = true;
    user.join();
}

/** \brief Starts the card again: NVS and R-Memory stay. */
static void reboot() {
    PinManager& pm = PinManager::instance();
    pm.~PinManager();
    new (&pm) PinManager();
    TEST_ASSERT_TRUE(openpgp_init());
    openpgp_applet()->deselect();
    selectCard();
}

void setUp(void) {
    s_nvs.clear();
    s_nvsWritable = true;
    s_nvsFree = 8820;
    s_store = KeyStoreModel{};
    s_se.rmem.clear();
    s_se.ecc.clear();
    s_se.nextRandom = 1;
    TEST_ASSERT_TRUE(s_se.eccGenerate(0, cdc::hal::EccCurve::P256) == SeResult::OK);
    gpg_storage_set_slot_range(ECC_SLOT_MOD_GPG_START, ECC_SLOT_MOD_GPG_END);
    gpg_storage_set_rmem_range(RMEM_SLOT_MOD_GPG_START, RMEM_SLOT_MOD_GPG_END);
    gpg_storage_set_rsa_slot_range(RMEM_SLOT_MOD_GPG_RSA_START, RMEM_SLOT_MOD_GPG_RSA_END);
    PinManager& pm = PinManager::instance();
    pm.~PinManager();
    new (&pm) PinManager();
    TEST_ASSERT_TRUE(pm.setInitialBadgePin("4711"));
    // The reset of a card with an unusable state clears what the last test left in RAM.
    s_nvs["openpgp/state"] = Bytes(1, 0);
    TEST_ASSERT_TRUE(openpgp_init());
    TEST_ASSERT_TRUE(openpgp_factory_reset());
    openpgp_applet()->deselect();
    selectCard();
    s_verifyReports.clear();
}

void tearDown(void) {}

// ---------------------------------------------------------------------------
// PW1, PW3 and the Resetting Code
// ---------------------------------------------------------------------------

static void test_wrong_pin_status_words(void) {
    TEST_ASSERT_EQUAL_HEX16(0x6982, verify(0x81, text("654321")));
    TEST_ASSERT_EQUAL_UINT8(2, pwStatus()[4]);
    TEST_ASSERT_EQUAL_size_t(1, s_verifyReports.size());
    TEST_ASSERT_FALSE(s_verifyReports[0].accepted);
    TEST_ASSERT_EQUAL_INT(2, s_verifyReports[0].remaining);
    // The status query keeps the tries in SW2.
    TEST_ASSERT_EQUAL_HEX16(0x63C2, verify(0x81, {}));
    TEST_ASSERT_EQUAL_HEX16(0x6982, send(0x24, 0x00, 0x81, concat(text("654321"), text("222222"))).sw);
    TEST_ASSERT_EQUAL_HEX16(0x9000, verify(0x81, PW1));
    TEST_ASSERT_EQUAL_UINT8(3, pwStatus()[4]);

    TEST_ASSERT_EQUAL_HEX16(0x6982, verify(0x81, text("654321")));
    TEST_ASSERT_EQUAL_HEX16(0x6982, verify(0x82, text("654321")));
    TEST_ASSERT_EQUAL_HEX16(0x6983, verify(0x81, text("654321")));
    TEST_ASSERT_EQUAL_HEX16(0x6983, verify(0x81, PW1));
    TEST_ASSERT_EQUAL_HEX16(0x6983, verify(0x81, {}));
    TEST_ASSERT_EQUAL_INT(0, s_verifyReports.back().remaining);
    // PW3 has its own counter and unblocks PW1.
    TEST_ASSERT_EQUAL_HEX16(0x6982, verify(0x83, text("87654321")));
    TEST_ASSERT_EQUAL_HEX16(0x9000, verify(0x83, PW3));
    TEST_ASSERT_EQUAL_HEX16(0x9000, send(0x2C, 0x02, 0x81, text("222222")).sw);
    TEST_ASSERT_EQUAL_HEX16(0x9000, verify(0x81, text("222222")));
}

// A command refused for a missing verification is no failed password.
static void test_missing_verification_is_not_reported_as_wrong_pin(void) {
    TEST_ASSERT_EQUAL_HEX16(0x6982, send(0x2C, 0x02, 0x81, text("222222")).sw);
    TEST_ASSERT_EQUAL_HEX16(0x6982, putData(DO_RC, text("resetcode")));
    TEST_ASSERT_EQUAL_size_t(0, s_verifyReports.size());
}

static void test_pin_of_any_length_uses_a_try(void) {
    for (const size_t len : {size_t{1}, size_t{5}, size_t{17}, size_t{65}, size_t{3000}}) {
        TEST_ASSERT_EQUAL_HEX16(0x6982, verify(0x81, Bytes(len, '1')));
        TEST_ASSERT_EQUAL_UINT8(2, pwStatus()[4]);
        // The try is stored: a restart does not bring it back.
        reboot();
        TEST_ASSERT_EQUAL_UINT8(2, pwStatus()[4]);
        TEST_ASSERT_EQUAL_HEX16(0x9000, verify(0x81, PW1));
    }
}

static void test_kdf_pin_lengths(void) {
    TEST_ASSERT_EQUAL_UINT8(16, pwStatus()[1]);
    enableKdf();
    const Bytes status = pwStatus();
    for (int i = 1; i <= 3; i++) TEST_ASSERT_EQUAL_UINT8(32, status[i]);
    TEST_ASSERT_EQUAL_HEX16(0x9000, verify(0x81, USER_HASH));
    TEST_ASSERT_EQUAL_HEX16(0x9000, verify(0x83, ADMIN_HASH));
    // A new value has the length of the hash.
    TEST_ASSERT_EQUAL_HEX16(0x6700, send(0x24, 0x00, 0x81, concat(USER_HASH, text("222222"))).sw);
    TEST_ASSERT_EQUAL_HEX16(0x9000, send(0x24, 0x00, 0x81, concat(USER_HASH, Bytes(32, 0xB1))).sw);
    TEST_ASSERT_EQUAL_HEX16(0x9000, verify(0x81, Bytes(32, 0xB1)));
}

// The sequence of `ykman openpgp reset`.
static void resetCard() {
    const Bytes status = pwStatus();
    for (const uint8_t ref : {0x81, 0x83}) {
        for (int i = 0; i < status[ref == 0x81 ? 4 : 6]; i++) verify(ref, INVALID_PIN);
        TEST_ASSERT_EQUAL_HEX16(0x6983, verify(ref, {}));
    }
    withTouch([] { TEST_ASSERT_EQUAL_HEX16(0x9000, send(0xE6, 0x00, 0x00).sw); });
    TEST_ASSERT_EQUAL_HEX16(0x9000, send(0x44, 0x00, 0x00).sw);
}

static void test_card_reset_with_and_without_kdf(void) {
    resetCard();
    enableKdf();
    resetCard();
    TEST_ASSERT_EQUAL_UINT8(16, pwStatus()[1]);
    TEST_ASSERT_EQUAL_HEX16(0x9000, verify(0x81, PW1));
    TEST_ASSERT_EQUAL_HEX16(0x9000, verify(0x83, PW3));
}

static void test_resetting_code(void) {
    const Bytes newPin = text("222222");
    // No code set.
    TEST_ASSERT_EQUAL_HEX16(0x6983, send(0x2C, 0x00, 0x81, concat(text("resetcode"), newPin)).sw);
    TEST_ASSERT_EQUAL_HEX16(0x9000, verify(0x83, PW3));
    TEST_ASSERT_EQUAL_HEX16(0x6700, putData(DO_RC, text("short")));
    TEST_ASSERT_EQUAL_HEX16(0x9000, putData(DO_RC, text("resetcode")));
    s_verifyReports.clear();
    TEST_ASSERT_EQUAL_HEX16(0x6982, send(0x2C, 0x00, 0x81, concat(text("wrongcode"), newPin)).sw);
    TEST_ASSERT_EQUAL_UINT8(2, pwStatus()[5]);
    TEST_ASSERT_EQUAL_INT(2, s_verifyReports.at(0).remaining);
    reboot();
    TEST_ASSERT_EQUAL_UINT8(2, pwStatus()[5]);
    TEST_ASSERT_EQUAL_HEX16(0x9000, send(0x2C, 0x00, 0x81, concat(text("resetcode"), newPin)).sw);
    TEST_ASSERT_EQUAL_HEX16(0x9000, verify(0x81, newPin));
    for (const uint16_t sw : {0x6982, 0x6982, 0x6983, 0x6983}) {
        TEST_ASSERT_EQUAL_HEX16(sw, send(0x2C, 0x00, 0x81, concat(text("wrongcode"), newPin)).sw);
    }
}

static void test_resetting_code_with_kdf(void) {
    enableKdf();
    TEST_ASSERT_EQUAL_HEX16(0x9000, verify(0x83, ADMIN_HASH));
    const Bytes code(32, 0xC7);
    TEST_ASSERT_EQUAL_HEX16(0x6700, putData(DO_RC, text("resetcode")));
    TEST_ASSERT_EQUAL_HEX16(0x9000, putData(DO_RC, code));
    reboot();
    TEST_ASSERT_EQUAL_UINT8(3, pwStatus()[5]);
    TEST_ASSERT_EQUAL_HEX16(0x6982, send(0x2C, 0x00, 0x81, concat(Bytes(32, 0xC8), Bytes(32, 0xB1))).sw);
    TEST_ASSERT_EQUAL_HEX16(0x9000, send(0x2C, 0x00, 0x81, concat(code, Bytes(32, 0xB1))).sw);
    TEST_ASSERT_EQUAL_HEX16(0x9000, verify(0x81, Bytes(32, 0xB1)));
}

// ---------------------------------------------------------------------------
// Data objects
// ---------------------------------------------------------------------------

// ykman builds RSA attributes with a 17-bit exponent and looks them up in DO FA.
static void test_rsa_attributes_have_a_17_bit_exponent(void) {
    const Bytes info = getData(DO_ALGO_INFO).data;
    TEST_ASSERT_EQUAL_HEX16(0x9000, verify(0x83, PW3));
    for (const uint8_t tag : {0xC1, 0xC2, 0xC3}) {
        for (const uint8_t bitsHi : {0x08, 0x0C, 0x10}) {
            const Bytes attr = {0x01, bitsHi, 0x00, 0x00, 0x11, 0x00};
            const Bytes entry = concat({tag, 0x06}, attr);
            TEST_ASSERT_TRUE(std::search(info.begin(), info.end(), entry.begin(), entry.end()) != info.end());
            TEST_ASSERT_EQUAL_HEX16(0x9000, putData(tag, attr));
            TEST_ASSERT_TRUE(getData(tag).data == attr);
        }
    }
}

static void test_extended_length_information(void) {
    const Bytes expected = {0x7F, 0x66, 0x08, 0x02, 0x02, 0x0B, 0xF6, 0x02, 0x02, 0x08, 0x00};
    TEST_ASSERT_TRUE(getData(DO_EXT_LENGTH).data == expected);
}

// ---------------------------------------------------------------------------
// Cardholder certificates
// ---------------------------------------------------------------------------

static const Bytes SELECT_CERT = {0x60, 0x04, 0x5C, 0x02, 0x7F, 0x21};
static constexpr uint8_t CERT_AUT = 0;
static constexpr uint8_t CERT_DEC = 1;
static constexpr uint8_t CERT_SIG = 2;

/** \brief SELECT DATA; `prefixed` adds the byte ykman sends up to version 5.4.3. */
static uint16_t selectCert(uint8_t occurrence, bool prefixed) {
    return send(0xA5, occurrence, 0x04, prefixed ? concat({0x06}, SELECT_CERT) : SELECT_CERT).sw;
}

static void assertCert(const Bytes& expected) {
    const Response r = getData(DO_CARDHOLDER_CERT);
    TEST_ASSERT_EQUAL_HEX16(0x9000, r.sw);
    TEST_ASSERT_TRUE(r.data == expected);
}

static void test_one_certificate_per_role(void) {
    const Bytes certs[] = {Bytes(700, 0xA0), Bytes(600, 0xA1), Bytes(500, 0xA2)};
    assertCert({});
    TEST_ASSERT_EQUAL_HEX16(0x9000, verify(0x83, PW3));
    for (const uint8_t role : {CERT_SIG, CERT_DEC, CERT_AUT}) {
        TEST_ASSERT_EQUAL_HEX16(0x9000, selectCert(role, role == CERT_DEC));
        assertCert({});
        TEST_ASSERT_EQUAL_HEX16(0x9000, putData(DO_CARDHOLDER_CERT, certs[role]));
        // Reads and writes keep the selection.
        assertCert(certs[role]);
        assertCert(certs[role]);
    }
    reboot();
    assertCert(certs[CERT_AUT]);  // without SELECT DATA
    TEST_ASSERT_EQUAL_HEX16(0x9000, selectCert(CERT_SIG, true));
    assertCert(certs[CERT_SIG]);
    selectCard();
    assertCert(certs[CERT_AUT]);

    // Deleting one leaves the others.
    TEST_ASSERT_EQUAL_HEX16(0x9000, verify(0x83, PW3));
    TEST_ASSERT_EQUAL_HEX16(0x9000, selectCert(CERT_DEC, true));
    TEST_ASSERT_EQUAL_HEX16(0x9000, putData(DO_CARDHOLDER_CERT, {}));
    assertCert({});
    TEST_ASSERT_EQUAL_HEX16(0x9000, selectCert(CERT_SIG, true));
    assertCert(certs[CERT_SIG]);

    TEST_ASSERT_TRUE(openpgp_factory_reset());
    for (const uint8_t role : {CERT_SIG, CERT_DEC, CERT_AUT}) {
        TEST_ASSERT_EQUAL_HEX16(0x9000, selectCert(role, false));
        assertCert({});
    }
}

static void test_stored_certificate_is_the_authentication_certificate(void) {
    const Bytes cert(2048, 0x30);
    s_nvs["openpgp/cardcert"] = cert;
    reboot();
    assertCert(cert);
    TEST_ASSERT_EQUAL_HEX16(0x9000, selectCert(CERT_AUT, true));
    assertCert(cert);
    TEST_ASSERT_EQUAL_HEX16(0x9000, selectCert(CERT_SIG, true));
    assertCert({});
}

static void test_certificate_errors(void) {
    TEST_ASSERT_EQUAL_HEX16(0x6A88, selectCert(3, false));
    TEST_ASSERT_EQUAL_HEX16(0x6A86, send(0xA5, 0x00, 0x00, SELECT_CERT).sw);
    TEST_ASSERT_EQUAL_HEX16(0x6A80, send(0xA5, 0x00, 0x04, {}).sw);
    TEST_ASSERT_EQUAL_HEX16(0x6A80, send(0xA5, 0x00, 0x04, {0x60, 0x04, 0x5C, 0x02, 0x7F}).sw);
    TEST_ASSERT_EQUAL_HEX16(0x6A88, send(0xA5, 0x00, 0x04, {0x60, 0x04, 0x5C, 0x02, 0x7F, 0x66}).sw);
    // A refused SELECT DATA keeps the selection; writing needs PW3.
    TEST_ASSERT_EQUAL_HEX16(0x9000, selectCert(CERT_SIG, false));
    TEST_ASSERT_EQUAL_HEX16(0x6A88, selectCert(3, false));
    TEST_ASSERT_EQUAL_HEX16(0x6982, putData(DO_CARDHOLDER_CERT, Bytes(100, 0x30)));
    TEST_ASSERT_EQUAL_HEX16(0x9000, verify(0x83, PW3));
    TEST_ASSERT_EQUAL_HEX16(0x6700, putData(DO_CARDHOLDER_CERT, Bytes(2049, 0x30)));
    TEST_ASSERT_EQUAL_HEX16(0x9000, putData(DO_CARDHOLDER_CERT, Bytes(100, 0x30)));
    TEST_ASSERT_EQUAL_size_t(1, s_nvs.count("openpgp/cardcert_sig"));

    // An unreadable certificate is no empty one.
    s_nvs["openpgp/cardcert_sig"] = Bytes(2049, 0x30);
    TEST_ASSERT_EQUAL_HEX16(0x6F00, getData(DO_CARDHOLDER_CERT).sw);
    s_nvsWritable = false;
    TEST_ASSERT_EQUAL_HEX16(0x6F00, putData(DO_CARDHOLDER_CERT, Bytes(100, 0x30)));
}

static void test_full_storage_keeps_the_stored_certificate(void) {
    const Bytes cert(100, 0x30);
    TEST_ASSERT_EQUAL_HEX16(0x9000, verify(0x83, PW3));
    TEST_ASSERT_EQUAL_HEX16(0x9000, putData(DO_CARDHOLDER_CERT, cert));
    s_nvsFree = cdc::core::NVS_FIRMWARE_RESERVE_ENTRIES;
    TEST_ASSERT_EQUAL_HEX16(0x6A84, putData(DO_CARDHOLDER_CERT, Bytes(2048, 0x31)));
    assertCert(cert);
    TEST_ASSERT_EQUAL_HEX16(0x9000, putData(DO_CARDHOLDER_CERT, {}));
    assertCert({});
}

// ---------------------------------------------------------------------------
// Retry limits (INS F2)
// ---------------------------------------------------------------------------

static void test_set_pin_retries(void) {
    TEST_ASSERT_EQUAL_HEX16(0x6982, send(0xF2, 0, 0, {5, 6, 25}).sw);
    TEST_ASSERT_EQUAL_HEX16(0x9000, verify(0x83, PW3));
    TEST_ASSERT_EQUAL_HEX16(0x6700, send(0xF2, 0, 0, {5, 6}).sw);
    TEST_ASSERT_EQUAL_HEX16(0x6A86, send(0xF2, 0, 1, {5, 6, 25}).sw);
    for (const Bytes& refused : {Bytes{0, 6, 25}, Bytes{5, 6, 0}, Bytes{100, 6, 25}, Bytes{5, 100, 25}, Bytes{5, 6, 100}}) {
        TEST_ASSERT_EQUAL_HEX16(0x6A80, send(0xF2, 0, 0, refused).sw);
    }
    TEST_ASSERT_EQUAL_UINT8(3, pwStatus()[4]);

    // The counters follow at once; without a Resetting Code its counter reads 0.
    TEST_ASSERT_EQUAL_HEX16(0x9000, send(0xF2, 0, 0, {5, 6, 25}).sw);
    Bytes status = pwStatus();
    TEST_ASSERT_EQUAL_UINT8(5, status[4]);
    TEST_ASSERT_EQUAL_UINT8(0, status[5]);
    TEST_ASSERT_EQUAL_UINT8(25, status[6]);
    TEST_ASSERT_EQUAL_HEX16(0x9000, putData(DO_RC, text("resetcode")));
    TEST_ASSERT_EQUAL_UINT8(6, pwStatus()[5]);

    // Every counter goes down, stays down over a restart and returns to its limit.
    TEST_ASSERT_EQUAL_HEX16(0x6982, verify(0x81, text("654321")));
    TEST_ASSERT_EQUAL_HEX16(0x6982, verify(0x83, text("87654321")));
    TEST_ASSERT_EQUAL_HEX16(0x6982, send(0x2C, 0, 0x81, concat(text("wrongcode"), text("222222"))).sw);
    reboot();
    status = pwStatus();
    TEST_ASSERT_EQUAL_UINT8(4, status[4]);
    TEST_ASSERT_EQUAL_UINT8(5, status[5]);
    TEST_ASSERT_EQUAL_UINT8(24, status[6]);
    TEST_ASSERT_EQUAL_HEX16(0x9000, send(0x2C, 0, 0x81, concat(text("resetcode"), text("222222"))).sw);
    TEST_ASSERT_EQUAL_HEX16(0x9000, verify(0x83, PW3));
    status = pwStatus();
    TEST_ASSERT_EQUAL_UINT8(5, status[4]);
    TEST_ASSERT_EQUAL_UINT8(6, status[5]);
    TEST_ASSERT_EQUAL_UINT8(25, status[6]);

    // 0 keeps the limit of the Resetting Code; a lower limit cuts its counter.
    TEST_ASSERT_EQUAL_HEX16(0x9000, send(0xF2, 0, 0, {5, 0, 5}).sw);
    TEST_ASSERT_EQUAL_UINT8(6, pwStatus()[5]);
    TEST_ASSERT_EQUAL_HEX16(0x9000, send(0xF2, 0, 0, {5, 2, 5}).sw);
    TEST_ASSERT_EQUAL_UINT8(2, pwStatus()[5]);

    // Blocking takes the full limit; the card reset brings the default back.
    for (int left = 4; left > 0; left--) TEST_ASSERT_EQUAL_HEX16(0x6982, verify(0x81, INVALID_PIN));
    TEST_ASSERT_EQUAL_HEX16(0x6983, verify(0x81, INVALID_PIN));
    resetCard();
    status = pwStatus();
    TEST_ASSERT_EQUAL_UINT8(3, status[4]);
    TEST_ASSERT_EQUAL_UINT8(3, status[6]);
}

// ---------------------------------------------------------------------------
// Keys
// ---------------------------------------------------------------------------

static const Bytes OID_P256 = {0x2A, 0x86, 0x48, 0xCE, 0x3D, 0x03, 0x01, 0x07};
static const Bytes OID_P384 = {0x2B, 0x81, 0x04, 0x00, 0x22};
static const Bytes OID_P521 = {0x2B, 0x81, 0x04, 0x00, 0x23};
static const Bytes OID_ED25519 = {0x2B, 0x06, 0x01, 0x04, 0x01, 0xDA, 0x47, 0x0F, 0x01};
static const Bytes OID_X25519 = {0x2B, 0x06, 0x01, 0x04, 0x01, 0x97, 0x55, 0x01, 0x05, 0x01};
static const Bytes CRT_SIG = {0xB6, 0x03, 0x84, 0x01, 0x01};
static const Bytes CRT_DEC = {0xB8, 0x03, 0x84, 0x01, 0x02};
static const Bytes CRT_AUT = {0xA4, 0x03, 0x84, 0x01, 0x03};
static const Bytes CRT_ATT = {0xB6, 0x03, 0x84, 0x01, 0x81};

static Bytes ecAttr(uint8_t algo, const Bytes& oid) { return concat({algo}, oid); }
static Bytes rsaAttr(uint16_t bits) {
    return {0x01, static_cast<uint8_t>(bits >> 8), static_cast<uint8_t>(bits), 0x00, 0x11, 0x00};
}

/** \brief TLV with a one-byte tag, or a two-byte tag above FF. */
static Bytes tlv(uint16_t tag, const Bytes& value) {
    Bytes out;
    if (tag > 0xFF) out.push_back(static_cast<uint8_t>(tag >> 8));
    out.push_back(static_cast<uint8_t>(tag));
    if (value.size() > 0xFF) {
        out.insert(out.end(), {0x82, static_cast<uint8_t>(value.size() >> 8)});
    } else if (value.size() > 0x7F) {
        out.push_back(0x81);
    }
    out.push_back(static_cast<uint8_t>(value.size()));
    return concat(out, value);
}

/** \brief The value of `tag` in a list of TLVs, empty without it. */
static Bytes findTag(const Bytes& list, uint16_t tag) {
    for (size_t p = 0; p < list.size();) {
        uint16_t found = list.at(p++);
        if ((found & 0x1F) == 0x1F) found = static_cast<uint16_t>(found << 8 | list.at(p++));
        size_t len = list.at(p++);
        if (len == 0x81) {
            len = list.at(p++);
        } else if (len == 0x82) {
            len = static_cast<size_t>(list.at(p) << 8 | list.at(p + 1));
            p += 2;
        }
        if (found == tag) return Bytes(list.begin() + p, list.begin() + p + len);
        p += len;
    }
    return {};
}

/** \brief A discretionary data object of DO 6E. */
static Bytes appData(uint8_t tag) { return findTag(findTag(findTag(getData(DO_APP_RELATED).data, 0x6E), 0x73), tag); }

static Bytes generate(const Bytes& crt) {
    const Response r = send(0x47, 0x80, 0x00, crt);
    TEST_ASSERT_EQUAL_HEX16(0x9000, r.sw);
    return r.data;
}
static Response readPublic(const Bytes& crt) { return send(0x47, 0x81, 0x00, crt); }
static Bytes eccPublic(const Bytes& point) { return tlv(0x7F49, tlv(0x86, point)); }
static uint16_t importEcc(const Bytes& crt, const Bytes& secret) {
    return send(0xDB, 0x3F, 0xFF, tlv(0x4D, concat(crt, concat(tlv(0x7F48, {0x92, static_cast<uint8_t>(secret.size())}),
                                                               tlv(0x5F48, secret))))).sw;
}
static uint16_t importRsa(const Bytes& crt, uint16_t bits) {
    const uint8_t half = static_cast<uint8_t>(bits / 16);
    const Bytes values = concat({0x01, 0x00, 0x01}, Bytes(bits / 8, 0x77));
    const Bytes tmpl = half < 0x80 ? Bytes{0x91, 3, 0x92, half, 0x93, half}
                                   : Bytes{0x91, 3, 0x92, 0x81, half, 0x93, 0x81, half};
    return send(0xDB, 0x3F, 0xFF, tlv(0x4D, concat(crt, concat(tlv(0x7F48, tmpl), tlv(0x5F48, values))))).sw;
}
static Bytes cipherDo(const Bytes& point) { return tlv(0xA6, tlv(0x7F49, tlv(0x86, point))); }

static Bytes p384Public(const Bytes& secret) {
    Bytes point(cdc::crypto::P384_POINT_LEN);
    TEST_ASSERT_TRUE(cdc::crypto::p384PublicKey(secret.data(), point.data()));
    return point;
}

// DO FA names, for every key, exactly what PUT DATA of its attributes takes.
static void test_algorithm_information_is_what_the_card_takes(void) {
    TEST_ASSERT_EQUAL_HEX16(0x9000, verify(0x83, PW3));
    std::vector<Bytes> attrs;
    for (const uint8_t algo : {0x12, 0x13, 0x16}) {
        for (const Bytes& oid : {OID_P256, OID_P384, OID_P521, OID_ED25519, OID_X25519}) attrs.push_back(ecAttr(algo, oid));
    }
    for (const uint16_t bits : {1024, 2048, 3072, 4096}) attrs.push_back(rsaAttr(bits));
    const Bytes info = getData(DO_ALGO_INFO).data;
    size_t entries = 0;
    for (const uint8_t tag : {0xC1, 0xC2, 0xC3, 0xDA}) {
        for (const Bytes& attr : attrs) {
            const Bytes entry = tlv(tag, attr);
            const bool listed = std::search(info.begin(), info.end(), entry.begin(), entry.end()) != info.end();
            TEST_ASSERT_EQUAL_HEX16(listed ? 0x9000 : 0x6A80, putData(tag, attr));
            if (listed) {
                entries += entry.size();
                TEST_ASSERT_TRUE(getData(tag).data == attr);
                TEST_ASSERT_TRUE(appData(tag) == attr);
            }
        }
    }
    TEST_ASSERT_TRUE(info == tlv(0xFA, Bytes(info.end() - entries, info.end())));
}

static void test_p384_signature_keys(void) {
    TEST_ASSERT_EQUAL_HEX16(0x9000, verify(0x83, PW3));
    const Bytes attr = ecAttr(0x13, OID_P384);
    TEST_ASSERT_EQUAL_HEX16(0x9000, putData(0xC1, attr));
    TEST_ASSERT_EQUAL_HEX16(0x6A88, readPublic(CRT_SIG).sw);
    const Bytes pub = generate(CRT_SIG);
    TEST_ASSERT_EQUAL(FEEDBACK_OP_KEY_SOFTWARE, s_lastOp);
    TEST_ASSERT_TRUE(s_se.ecc.size() == 1);  // the badge key only
    const Bytes secret = s_store.records.at("pgp/sig1").secret;
    TEST_ASSERT_TRUE(pub == eccPublic(p384Public(secret)));
    reboot();
    TEST_ASSERT_TRUE(readPublic(CRT_SIG).data == pub);
    TEST_ASSERT_EQUAL_UINT8(1, appData(0xDE)[1]);

    // Shorter hashes are padded to 48 bytes, longer ones cut.
    TEST_ASSERT_EQUAL_HEX16(0x9000, verify(0x81, PW1));
    for (const size_t len : {size_t{20}, size_t{32}, size_t{48}, size_t{64}}) {
        const Bytes hash(len, 0x3C);
        Bytes digest = hash;
        if (len < 48) digest.insert(digest.begin(), 48 - len, 0);
        Bytes expected(cdc::crypto::P384_SIG_LEN);
        TEST_ASSERT_TRUE(cdc::crypto::p384Sign(secret.data(), digest.data(), expected.data()));
        const Response r = send(0x2A, 0x9E, 0x9A, hash);
        TEST_ASSERT_EQUAL_HEX16(0x9000, r.sw);
        TEST_ASSERT_TRUE(r.data == expected);
    }
    TEST_ASSERT_EQUAL_HEX16(0x6A80, send(0x2A, 0x9E, 0x9A, Bytes(19, 1)).sw);
    TEST_ASSERT_EQUAL_UINT32(4, openpgp_get_sig_count());

    // An import replaces the key only once it is stored.
    TEST_ASSERT_EQUAL_HEX16(0x9000, verify(0x83, PW3));
    TEST_ASSERT_EQUAL_HEX16(0x6A80, importEcc(CRT_SIG, Bytes(49, 7)));
    TEST_ASSERT_EQUAL_HEX16(0x6A80, importEcc(CRT_SIG, Bytes(48, 0)));
    s_store.writeResult = cdc::core::KeyStore::Result::FULL;
    TEST_ASSERT_EQUAL_HEX16(0x6A84, importEcc(CRT_SIG, Bytes(48, 7)));
    TEST_ASSERT_TRUE(readPublic(CRT_SIG).data == pub);
    s_store.writeResult = cdc::core::KeyStore::Result::OK;
    s_nvsWritable = false;
    TEST_ASSERT_EQUAL_HEX16(0x6F00, importEcc(CRT_SIG, Bytes(48, 7)));
    TEST_ASSERT_TRUE(readPublic(CRT_SIG).data == pub);
    TEST_ASSERT_EQUAL_size_t(1, s_store.records.size());
    s_nvsWritable = true;
    TEST_ASSERT_EQUAL_HEX16(0x9000, importEcc(CRT_SIG, Bytes(48, 7)));
    TEST_ASSERT_TRUE(readPublic(CRT_SIG).data == eccPublic(p384Public(Bytes(48, 7))));
    TEST_ASSERT_EQUAL_UINT8(2, appData(0xDE)[1]);
    TEST_ASSERT_EQUAL_size_t(1, s_store.records.size());

    // AUT signs in mode 82; both keys live side by side.
    TEST_ASSERT_EQUAL_HEX16(0x9000, putData(0xC3, attr));
    generate(CRT_AUT);
    TEST_ASSERT_EQUAL_HEX16(0x9000, verify(0x82, PW1));
    TEST_ASSERT_EQUAL_size_t(96, send(0x88, 0x00, 0x00, Bytes(48, 1)).data.size());

    // Another algorithm erases the key.
    TEST_ASSERT_EQUAL_HEX16(0x9000, putData(0xC1, ecAttr(0x16, OID_ED25519)));
    TEST_ASSERT_EQUAL_size_t(1, s_store.records.size());
    TEST_ASSERT_EQUAL_HEX16(0x6A88, readPublic(CRT_SIG).sw);
    generate(CRT_SIG);
    TEST_ASSERT_TRUE(s_se.ecc.size() == 2);
    // Without a key store the other keys stay usable and the reset completes.
    TEST_ASSERT_EQUAL_HEX16(0x9000, putData(0xC3, ecAttr(0x16, OID_ED25519)));
    s_store.state = cdc::core::KeyStore::State::NO_PARTITION;
    TEST_ASSERT_EQUAL_HEX16(0x9000, readPublic(CRT_SIG).sw);
    TEST_ASSERT_EQUAL_HEX16(0x9000, putData(0xC1, attr));
    TEST_ASSERT_EQUAL_HEX16(0x6F00, send(0x47, 0x80, 0x00, CRT_SIG).sw);
    TEST_ASSERT_TRUE(openpgp_factory_reset());
}

static void test_decryption_keys_in_the_key_store(void) {
    TEST_ASSERT_EQUAL_HEX16(0x9000, verify(0x83, PW3));
    TEST_ASSERT_EQUAL_HEX16(0x9000, putData(0xC2, ecAttr(0x12, OID_X25519)));
    generate(CRT_DEC);
    Bytes secret = s_store.records.at("pgp/dec1").secret;
    const Bytes peer(32, 0x42);
    Bytes shared(32);
    TEST_ASSERT_TRUE(cdc::crypto::x25519(secret.data(), peer.data(), shared.data()));
    TEST_ASSERT_EQUAL_HEX16(0x6982, send(0x2A, 0x80, 0x86, cipherDo(peer)).sw);
    TEST_ASSERT_EQUAL_HEX16(0x9000, verify(0x82, PW1));
    TEST_ASSERT_TRUE(send(0x2A, 0x80, 0x86, cipherDo(peer)).data == shared);
    TEST_ASSERT_TRUE(send(0x2A, 0x80, 0x86, cipherDo(concat({0x40}, peer))).data == shared);
    for (const Bytes& bad : {Bytes(31, 1), concat({0x04}, peer), Bytes(65, 4)}) {
        TEST_ASSERT_EQUAL_HEX16(0x6A80, send(0x2A, 0x80, 0x86, cipherDo(bad)).sw);
    }
    TEST_ASSERT_EQUAL_HEX16(0x6F00, send(0x2A, 0x80, 0x86, cipherDo(Bytes(32, 0))).sw);
    uint8_t point[65];
    TEST_ASSERT_FALSE(openpgp_get_dec_pubkey(point));  // the badge exports P-256 only

    // Hosts send an X25519 key as a big-endian number, without leading zeros.
    TEST_ASSERT_EQUAL_HEX16(0x9000, verify(0x83, PW3));
    TEST_ASSERT_EQUAL_HEX16(0x9000, importEcc(CRT_DEC, {0x01, 0x02, 0x03}));
    Bytes native(32, 0);
    native[0] = 0x03;
    native[1] = 0x02;
    native[2] = 0x01;
    TEST_ASSERT_TRUE(s_store.records.at("pgp/dec0").secret == native);

    TEST_ASSERT_EQUAL_HEX16(0x9000, putData(0xC2, ecAttr(0x12, OID_P384)));
    TEST_ASSERT_TRUE(s_store.records.empty());
    TEST_ASSERT_EQUAL_HEX16(0x9000, importEcc(CRT_DEC, Bytes(48, 9)));
    const Bytes peer384 = p384Public(Bytes(48, 5));
    Bytes shared384(48);
    TEST_ASSERT_TRUE(cdc::crypto::p384Ecdh(Bytes(48, 9).data(), peer384.data(), shared384.data()));
    TEST_ASSERT_TRUE(send(0x2A, 0x80, 0x86, cipherDo(peer384)).data == shared384);
    TEST_ASSERT_EQUAL_HEX16(0x6A80, send(0x2A, 0x80, 0x86, cipherDo(peer)).sw);

    // Keys made on the badge replace those of the key store.
    TEST_ASSERT_TRUE(openpgp_generate_keys(CDC_CURVE_ED25519, "Ada <ada@example.org>"));
    TEST_ASSERT_TRUE(s_store.records.empty());
    TEST_ASSERT_TRUE(openpgp_get_dec_pubkey(point));
    TEST_ASSERT_TRUE(getData(0xC2).data == ecAttr(0x12, OID_P256));
}

// ---------------------------------------------------------------------------
// A card of 0.9.4
// ---------------------------------------------------------------------------

/** \brief The stored state of 0.9.4, schema 7. */
struct __attribute__((packed)) State094 {
    uint8_t  schema_version;
    uint8_t  card_terminated;
    uint8_t  selected_curve_sig;
    uint8_t  selected_curve_aut;
    uint8_t  rc_len;
    uint8_t  rc_retries;
    uint8_t  rc_salt[16];
    uint8_t  rc_hash[32];
    uint32_t sig_count;
    uint8_t  fingerprint_sig[20];
    uint8_t  fingerprint_dec[20];
    uint8_t  fingerprint_aut[20];
    uint8_t  ca_fp_1[20];
    uint8_t  ca_fp_2[20];
    uint8_t  ca_fp_3[20];
    uint8_t  gen_time_sig[4];
    uint8_t  gen_time_dec[4];
    uint8_t  gen_time_aut[4];
    uint8_t  cardholder_sex;
    char     cardholder_name[40];
    char     cardholder_lang[9];
    char     cardholder_url[256];
    char     cardholder_login[256];
    uint8_t  role_is_rsa[3];
    uint16_t role_rsa_n_bits[3];
    uint16_t role_rsa_e_bits[3];
    uint8_t  role_rsa_fmt[3];
    uint8_t  kdf_active;
    uint8_t  kdf_pin_len;
    uint8_t  kdf_do_len;
    uint8_t  kdf_do_bytes[255];
    uint8_t  pw1_status;
    char     user_id[64];
    uint8_t  key_origin[3];
    uint8_t  key_bank_alt[3];
    uint8_t  uif[3];
};

/** \brief Stores a state as 0.9.4 does: the bytes and their P-256 signature by ECC slot 0. */
static Bytes store094(const State094& state) {
    const auto* p = reinterpret_cast<const uint8_t*>(&state);
    Bytes blob(p, p + sizeof(state));
    uint8_t sig[64];
    size_t len = sizeof(sig);
    TEST_ASSERT_TRUE(s_se.ecdsaSign(0, p, sizeof(state), sig, &len) == SeResult::OK);
    blob.insert(blob.end(), sig, sig + len);
    s_nvs["openpgp/state"] = blob;
    return blob;
}

static void test_card_of_0_9_4_is_kept(void) {
    // SIG: RSA-2048 in bank 1. DEC: P-256 record in bank 0. AUT: Ed25519 in the TROPIC01, bank 1.
    Bytes blob(560);
    size_t blobLen = 0;
    const Bytes prime(128, 0x55);
    const uint8_t e[] = {1, 0, 1};
    TEST_ASSERT_TRUE(cdc::crypto::rsaBuildKey(2048, e, 3, prime.data(), 128, prime.data(), 128, blob.data(), blob.size(), &blobLen));
    gpg_storage_select_banks(false, true, false);
    TEST_ASSERT_TRUE(gpg_storage_save_rsa_key(0, blob.data(), blobLen));
    const Bytes decSecret(32, 0x0D);
    uint8_t decPublic[65];
    TEST_ASSERT_TRUE(cdc::crypto::p256PublicKey(decSecret.data(), decPublic));
    TEST_ASSERT_TRUE(gpg_storage_save_dec_key(true, decSecret.data(), decPublic));
    const Bytes aesKey(16, 0xAE);
    TEST_ASSERT_TRUE(gpg_storage_save_aes_key(aesKey.data(), aesKey.size()));
    TEST_ASSERT_TRUE(s_se.eccImport(gpg_storage_aut_spare_slot(), Bytes(32, 0x0A).data(), cdc::hal::EccCurve::ED25519) == SeResult::OK);

    State094 old = {};
    old.schema_version = 7;
    old.selected_curve_sig = 0;
    old.selected_curve_aut = 0;
    old.rc_retries = 3;
    old.sig_count = 0x1234;
    std::memset(old.fingerprint_sig, 0x51, 20);
    std::memset(old.fingerprint_dec, 0x52, 20);
    std::memset(old.fingerprint_aut, 0x53, 20);
    std::memset(old.gen_time_dec, 0x66, 4);
    old.cardholder_sex = 0x39;
    std::strcpy(old.cardholder_name, "Lovelace<<Ada");
    std::strcpy(old.cardholder_lang, "en");
    old.role_is_rsa[0] = 1;
    old.role_rsa_n_bits[0] = 2048;
    old.role_rsa_e_bits[0] = 32;
    old.pw1_status = 1;
    old.key_origin[0] = 2;
    old.key_origin[1] = old.key_origin[2] = 1;
    old.key_bank_alt[0] = old.key_bank_alt[2] = 1;
    old.uif[1] = 1;
    const Bytes stored = store094(old);
    const auto rmem = s_se.rmem;
    reboot();

    const auto check = [&] {
        TEST_ASSERT_TRUE(getData(0xC1).data == (Bytes{0x01, 0x08, 0x00, 0x00, 0x20, 0x00}));
        TEST_ASSERT_TRUE(getData(DO_FP_AUT).data == Bytes(20, 0x53));
        TEST_ASSERT_TRUE(getData(DO_NAME).data == text("Lovelace<<Ada"));
        TEST_ASSERT_TRUE(getData(DO_UIF_DEC).data == (Bytes{0x01, 0x20}));
        TEST_ASSERT_EQUAL_size_t(0x7F, readPublic(CRT_SIG).data[0]);
        TEST_ASSERT_TRUE(readPublic(CRT_DEC).data == eccPublic(Bytes(decPublic, decPublic + 65)));
        TEST_ASSERT_EQUAL_size_t(5 + 32, readPublic(CRT_AUT).data.size());
        TEST_ASSERT_EQUAL_HEX16(0x9000, verify(0x81, PW1));
        TEST_ASSERT_EQUAL_HEX16(0x9000, verify(0x82, PW1));
        TEST_ASSERT_EQUAL_size_t(256, send(0x2A, 0x9E, 0x9A, Bytes(51, 0x30)).data.size());
        Bytes shared(32);
        TEST_ASSERT_TRUE(cdc::crypto::p256Ecdh(decSecret.data(), decPublic, shared.data()));
        withTouch([&] { TEST_ASSERT_TRUE(send(0x2A, 0x80, 0x86, cipherDo(Bytes(decPublic, decPublic + 65))).data == shared); });
        Bytes sig(64);
        TEST_ASSERT_TRUE(cdc::crypto::ed25519Sign(Bytes(32, 0x0A).data(), Bytes(10, 1).data(), 10, sig.data()));
        TEST_ASSERT_TRUE(send(0x88, 0x00, 0x00, Bytes(10, 1)).data == sig);
        uint8_t key[32];
        size_t keyLen = 0;
        TEST_ASSERT_TRUE(gpg_storage_load_aes_key(key, &keyLen) && keyLen == 16 && key[0] == 0xAE);
    };
    check();
    TEST_ASSERT_TRUE(rmem == s_se.rmem);
    TEST_ASSERT_TRUE(s_store.records.empty());

    // A save keeps the format, so 0.9.4 reads it again: only the counter differs.
    Bytes now = s_nvs["openpgp/state"];
    TEST_ASSERT_EQUAL_size_t(stored.size(), now.size());
    old.sig_count++;
    TEST_ASSERT_TRUE(now == store094(old));

    // The new fields extend the state and leave everything else as it is.
    TEST_ASSERT_EQUAL_HEX16(0x9000, verify(0x83, PW3));
    TEST_ASSERT_EQUAL_HEX16(0x9000, putData(DO_FP_ATT, Bytes(20, 0x54)));
    TEST_ASSERT_TRUE(s_nvs["openpgp/state"].size() > stored.size());
    reboot();
    TEST_ASSERT_TRUE(getData(DO_FP_ATT).data == Bytes(20, 0x54));
    check();
    TEST_ASSERT_EQUAL_HEX16(0x9000, verify(0x83, PW3));
    TEST_ASSERT_EQUAL_HEX16(0x9000, putData(DO_FP_ATT, Bytes(20, 0)));
    TEST_ASSERT_EQUAL_size_t(stored.size(), s_nvs["openpgp/state"].size());
    TEST_ASSERT_TRUE(rmem == s_se.rmem);

    // A changed state is refused in both formats.
    s_nvs["openpgp/state"][20] ^= 1;
    reboot();
    TEST_ASSERT_EQUAL_HEX16(0x9000, verify(0x83, PW3));
    TEST_ASSERT_EQUAL_HEX16(0x6F00, putData(DO_FP_ATT, Bytes(20, 0x54)));
}

// ---------------------------------------------------------------------------
// Attestation
// ---------------------------------------------------------------------------

static uint16_t attest(uint8_t ref) { return transceive({0x80, 0xFB, ref, 0x00}).sw; }

static bool contains(const Bytes& data, const Bytes& part) {
    return std::search(data.begin(), data.end(), part.begin(), part.end()) != data.end();
}

/** \brief Extension 1.3.6.1.4.1.41482.5.`id` with a DER value. */
static Bytes statement(uint8_t id, const Bytes& value) {
    return tlv(0x30, concat(tlv(0x06, {0x2B, 0x06, 0x01, 0x04, 0x01, 0x82, 0xC4, 0x0A, 0x05, id}), tlv(0x04, value)));
}

static Bytes subjectOf(const Bytes& cert) {
    cdc::x509::View view;
    TEST_ASSERT_TRUE(cdc::x509::parse(cert.data(), cert.size(), &view));
    return Bytes(view.subject.data, view.subject.data + view.subject.len);
}

static void test_attestation_of_every_algorithm(void) {
    TEST_ASSERT_EQUAL_HEX16(0x9000, verify(0x83, PW3));
    TEST_ASSERT_EQUAL_HEX16(0x9000, putData(DO_NAME, text("Lovelace<<Ada")));
    TEST_ASSERT_TRUE(appData(0xDE) == (Bytes{1, 0, 2, 0, 3, 0, 0x81, 0}));
    const struct { uint8_t ref; const char* role; Bytes crt; uint8_t tag; Bytes attr; } cases[] = {
        {1, "SIG", CRT_SIG, 0xC1, ecAttr(0x16, OID_ED25519)}, {1, "SIG", CRT_SIG, 0xC1, ecAttr(0x13, OID_P256)},
        {1, "SIG", CRT_SIG, 0xC1, ecAttr(0x13, OID_P384)},    {1, "SIG", CRT_SIG, 0xC1, rsaAttr(4096)},
        {2, "DEC", CRT_DEC, 0xC2, ecAttr(0x12, OID_P256)},    {2, "DEC", CRT_DEC, 0xC2, ecAttr(0x12, OID_X25519)},
        {2, "DEC", CRT_DEC, 0xC2, ecAttr(0x12, OID_P384)},    {3, "AUT", CRT_AUT, 0xC3, rsaAttr(2048)},
    };
    for (const auto& c : cases) {
        TEST_ASSERT_EQUAL_HEX16(0x9000, putData(c.tag, c.attr));
        const Bytes pub = generate(c.crt);
        TEST_ASSERT_EQUAL_HEX16(0x9000, putData(DO_FP_SIG + c.ref - 1, Bytes(20, 0xF0)));
        TEST_ASSERT_EQUAL_HEX16(0x9000, verify(0x81, PW1));
        TEST_ASSERT_EQUAL_HEX16(0x9000, attest(c.ref));
        TEST_ASSERT_EQUAL_HEX16(0x9000, selectCert(3 - c.ref, true));
        const Bytes cert = getData(DO_CARDHOLDER_CERT).data;
        // The point or modulus of the answer is in the certificate.
        const Bytes tail(pub.end() - (c.attr[0] == 0x01 ? 100 : 32), pub.end() - (c.attr[0] == 0x01 ? 5 : 0));
        TEST_ASSERT_TRUE(contains(cert, tail));
        Bytes name(64);
        size_t len = name.size();
        TEST_ASSERT_TRUE(cdc::x509::commonName((std::string("CDC Badge OpenPGP Attestation ") + c.role).c_str(), name.data(), &len));
        name.resize(len);
        TEST_ASSERT_TRUE(subjectOf(cert) == name);
        TEST_ASSERT_TRUE(contains(cert, subjectOf(getData(DO_ATT_CERT).data)));  // issuer
        TEST_ASSERT_FALSE(contains(cert, text("Yubi")));
        TEST_ASSERT_TRUE(contains(cert, statement(1, tlv(0x0C, text("Lovelace<<Ada")))));
        TEST_ASSERT_TRUE(contains(cert, statement(2, {0x02, 0x01, 0x01})));
        TEST_ASSERT_TRUE(contains(cert, statement(4, tlv(0x04, Bytes(20, 0xF0)))));
        TEST_ASSERT_TRUE(contains(cert, statement(5, tlv(0x04, getData(DO_GEN_TIME_SIG + c.ref - 1).data))));
        TEST_ASSERT_EQUAL(c.ref == 1, contains(cert, statement(6, {0x02, 0x01, 0x00})));
        TEST_ASSERT_TRUE(contains(cert, statement(7, {0x02, 0x03 + 1, 0x02, 0x03, 0x04, 0x05})));
        TEST_ASSERT_TRUE(contains(cert, statement(8, tlv(0x04, {0x00}))));
        TEST_ASSERT_TRUE(contains(cert, statement(9, tlv(0x04, {0x00}))));
    }
    TEST_ASSERT_EQUAL_UINT8(1, appData(0xDE)[7]);
    TEST_ASSERT_EQUAL_size_t(80, appData(0xC5).size());
    TEST_ASSERT_EQUAL_size_t(80, appData(0xC6).size());
    TEST_ASSERT_EQUAL_size_t(16, appData(0xCD).size());

    // The key and its certificate survive the card reset, the statements do not.
    const Bytes ca = getData(DO_ATT_CERT).data;
    const Bytes caKey = readPublic(CRT_ATT).data;
    resetCard();
    reboot();
    TEST_ASSERT_TRUE(getData(DO_ATT_CERT).data == ca);
    TEST_ASSERT_TRUE(readPublic(CRT_ATT).data == caKey);
    TEST_ASSERT_TRUE(appData(0xDE) == (Bytes{1, 0, 2, 0, 3, 0, 0x81, 1}));
    assertCert({});
}

static void test_attestation_refusals(void) {
    TEST_ASSERT_EQUAL_HEX16(0x6982, attest(1));
    TEST_ASSERT_EQUAL_HEX16(0x9000, verify(0x81, PW1));
    TEST_ASSERT_EQUAL_HEX16(0x6A88, attest(1));
    TEST_ASSERT_EQUAL_HEX16(0x6A86, attest(0));
    TEST_ASSERT_EQUAL_HEX16(0x6A86, attest(4));
    TEST_ASSERT_EQUAL_HEX16(0x6A86, attest(0x81));
    TEST_ASSERT_EQUAL_HEX16(0x6D00, transceive({0x00, 0xFB, 0x01, 0x00}).sw);
    TEST_ASSERT_EQUAL_HEX16(0x6E00, transceive({0x80, 0xCA, 0x00, 0x6E}).sw);
    TEST_ASSERT_EQUAL_HEX16(0x9000, verify(0x83, PW3));
    TEST_ASSERT_EQUAL_HEX16(0x9000, importEcc(CRT_SIG, Bytes(32, 5)));
    TEST_ASSERT_EQUAL_HEX16(0x6985, attest(1));
    TEST_ASSERT_TRUE(s_store.records.empty());

    // A refused touch writes nothing.
    generate(CRT_SIG);
    TEST_ASSERT_EQUAL_HEX16(0x9000, putData(DO_UIF_ATT, {0x01, 0x20}));
    TEST_ASSERT_TRUE(appData(0xD9) == (Bytes{0x01, 0x20}));
    std::thread([&] {
        cdc::ui::TouchConfirm::Request request;
        while (!openpgp_touch().takeRequest(&request)) std::this_thread::yield();
        TEST_ASSERT_EQUAL_HEX8(KEY_ATT, request.keyRef);
        openpgp_touch().answer(request.id, false);
    }).detach();
    TEST_ASSERT_EQUAL_HEX16(0x6600, attest(1));
    TEST_ASSERT_TRUE(s_store.records.empty());
    withTouch([] { TEST_ASSERT_EQUAL_HEX16(0x9000, attest(1)); });

    // Full storage keeps the certificate of the slot.
    const Bytes before = s_nvs.at("openpgp/cardcert_sig");
    s_nvsWritable = false;
    withTouch([] { TEST_ASSERT_EQUAL_HEX16(0x6F00, attest(1)); });
    s_nvsWritable = true;
    TEST_ASSERT_TRUE(before == s_nvs.at("openpgp/cardcert_sig"));
}

static void test_attestation_key_of_the_host(void) {
    TEST_ASSERT_EQUAL_HEX16(0x9000, verify(0x83, PW3));
    generate(CRT_SIG);
    // Attributes other than the default leave the key to the host.
    TEST_ASSERT_EQUAL_HEX16(0x9000, putData(DO_ALGO_ATT, rsaAttr(2048)));
    TEST_ASSERT_EQUAL_HEX16(0x9000, verify(0x81, PW1));
    TEST_ASSERT_EQUAL_HEX16(0x6985, attest(1));
    TEST_ASSERT_EQUAL_size_t(0, getData(DO_ATT_CERT).data.size());
    TEST_ASSERT_EQUAL_HEX16(0x9000, importRsa(CRT_ATT, 2048));
    TEST_ASSERT_EQUAL(FEEDBACK_OP_KEY_SOFTWARE, s_lastOp);
    TEST_ASSERT_EQUAL_HEX16(0x9000, readPublic(CRT_ATT).sw);
    TEST_ASSERT_EQUAL_HEX16(0x6985, attest(1));  // imported, no certificate
    TEST_ASSERT_EQUAL_HEX16(0x9000, putData(DO_ATT_CERT, Bytes(300, 0x30)));
    TEST_ASSERT_EQUAL_HEX16(0x6985, attest(1));  // not a certificate of the key
    TEST_ASSERT_EQUAL_size_t(300, getData(DO_ATT_CERT).data.size());
    TEST_ASSERT_EQUAL_HEX16(0x6700, putData(DO_ATT_CERT, Bytes(2049, 0x30)));

    for (const Bytes& attr : {ecAttr(0x13, OID_P384), rsaAttr(4096), ecAttr(0x13, OID_P256)}) {
        TEST_ASSERT_EQUAL_HEX16(0x9000, putData(DO_ALGO_ATT, attr));
        generate(CRT_ATT);
        TEST_ASSERT_EQUAL_HEX16(0x9000, putData(DO_GEN_TIME_ATT, {1, 2, 3, 4}));
        TEST_ASSERT_EQUAL_HEX16(0x9000, putData(DO_CA_FP_4, Bytes(20, 0xCA)));
        TEST_ASSERT_EQUAL_HEX16(0x9000, attest(1));  // replaces the certificate of the old key
    }
    TEST_ASSERT_TRUE(getData(DO_GEN_TIME_ATT).data == (Bytes{1, 2, 3, 4}));
    TEST_ASSERT_TRUE(getData(DO_CA_FP_4).data == Bytes(20, 0xCA));
    TEST_ASSERT_EQUAL_HEX16(0x9000, putData(DO_ATT_CERT, {}));
    TEST_ASSERT_EQUAL_HEX16(0x9000, putData(DO_ATT_CERT, {}));
    TEST_ASSERT_TRUE(getData(DO_ATT_CERT).data.size() > 0);  // made again for the generated key
}

static void test_touch_policy_of_every_key(void) {
    static constexpr uint16_t DO_UIF[] = {0xD6, 0xD7, 0xD8, 0xD9};
    TEST_ASSERT_EQUAL_HEX16(0x9000, verify(0x83, PW3));
    for (const uint16_t tag : DO_UIF) {
        TEST_ASSERT_TRUE(appData(tag) == (Bytes{0x00, 0x20}));
        TEST_ASSERT_EQUAL_HEX16(0x9000, putData(tag, {0x01, 0x20}));
        TEST_ASSERT_TRUE(appData(tag) == (Bytes{0x01, 0x20}));
    }
    TEST_ASSERT_TRUE(s_store.records.empty());
}

static void test_damaged_state_is_not_changed(void) {
    TEST_ASSERT_EQUAL_HEX16(0x9000, verify(0x83, PW3));
    generate(CRT_SIG);
    generate(CRT_DEC);
    s_nvs.at("openpgp/state").back() ^= 1;
    reboot();
    TEST_ASSERT_EQUAL_HEX16(0x9000, verify(0x83, PW3));
    const auto nvs = s_nvs;
    const auto rmem = s_se.rmem;
    TEST_ASSERT_EQUAL_HEX16(0x6F00, putData(0xC1, {0x01, 0x08, 0x00, 0x00, 0x11, 0x00}));
    TEST_ASSERT_EQUAL_HEX16(0x6F00, putData(DO_KDF, {0x81, 0x01, 0x00}));
    TEST_ASSERT_EQUAL_HEX16(0x6F00, send(0xF2, 0x00, 0x00, {5, 5, 5}).sw);
    TEST_ASSERT_TRUE(nvs == s_nvs);
    TEST_ASSERT_TRUE(rmem == s_se.rmem);
}

int main(int, char**) {
    UNITY_BEGIN();
    RUN_TEST(test_wrong_pin_status_words);
    RUN_TEST(test_missing_verification_is_not_reported_as_wrong_pin);
    RUN_TEST(test_pin_of_any_length_uses_a_try);
    RUN_TEST(test_kdf_pin_lengths);
    RUN_TEST(test_card_reset_with_and_without_kdf);
    RUN_TEST(test_resetting_code);
    RUN_TEST(test_resetting_code_with_kdf);
    RUN_TEST(test_rsa_attributes_have_a_17_bit_exponent);
    RUN_TEST(test_extended_length_information);
    RUN_TEST(test_one_certificate_per_role);
    RUN_TEST(test_stored_certificate_is_the_authentication_certificate);
    RUN_TEST(test_certificate_errors);
    RUN_TEST(test_full_storage_keeps_the_stored_certificate);
    RUN_TEST(test_set_pin_retries);
    RUN_TEST(test_algorithm_information_is_what_the_card_takes);
    RUN_TEST(test_p384_signature_keys);
    RUN_TEST(test_decryption_keys_in_the_key_store);
    RUN_TEST(test_card_of_0_9_4_is_kept);
    RUN_TEST(test_attestation_of_every_algorithm);
    RUN_TEST(test_attestation_refusals);
    RUN_TEST(test_touch_policy_of_every_key);
    RUN_TEST(test_damaged_state_is_not_changed);
    RUN_TEST(test_attestation_key_of_the_host);
    return UNITY_END();
}
