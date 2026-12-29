/**
 * \file
 * \brief Host unit test for the key store and the NVS space check.
 *
 * Compiles components/cdc_core/src/KeyStore.cpp and NvsSpace.cpp against a
 * model of two NVS partitions. The AEAD of AeadFake.h is a model; the real AES-GCM is checked on the badge
 * (DBG CRYPTO). Covers the format marker, the unavailable states, changed and
 * moved records, another device secret, a full store and the reserve bulk
 * writers leave in the main partition.
 */

#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <algorithm>
#include <map>
#include <mutex>
#include <new>
#include <string>
#include <vector>

#include "cdc_hal/ISecureElement.h"
#include "cdc_core/PinManager.h"

// A reboot rebuilds the singleton, whose constructor is private.
#define private public
#include "cdc_core/KeyStore.h"
#undef private

#include "../../../components/cdc_core/src/KeyStore.cpp"
#include "../../../components/cdc_core/src/NvsSpace.cpp"
#include "../fakes/AeadFake.h"
#include "../fakes/SecureElementStub.h"
#include "../fakes/CryptoFake.h"
#include "../fakes/NvsPartitionsModel.h"

#include <unity.h>

using cdc::core::KeyStore;
using Result = KeyStore::Result;
using State = KeyStore::State;
using Bytes = std::vector<uint8_t>;

// ---------------------------------------------------------------------------
// Device secret, random source and AEAD
// ---------------------------------------------------------------------------

extern "C" void log_write(log_level_t, const char*, const char*, ...) {}

/** \brief Device secret of the simulated badge; empty before the first PIN. */
static Bytes s_secret;
static bool s_secretReadable = true;

cdc::core::PinManager& cdc::core::PinManager::instance() {
    static PinManager pm;
    return pm;
}
bool cdc::core::PinManager::isPinSet() const { return !s_secret.empty(); }
bool cdc::core::PinManager::deriveStorageKey(const char* info, uint8_t* key) const {
    return s_secretReadable &&
           cdc::crypto::hkdfSha256(nullptr, 0, s_secret.data(), s_secret.size(),
                                   reinterpret_cast<const uint8_t*>(info), std::strlen(info), key, 32);
}

using cdc::hal::ISecureElement;
using cdc::hal::SeResult;

/** \brief Only the random source answers. */
class RandomSe : public SecureElementStub {
public:
    bool working = true;
    uint8_t next = 0;

    bool getRandomStrict(uint8_t* out, uint16_t len) override {
        if (!working) return false;
        std::memset(out, ++next, len);
        return true;
    }
};
static RandomSe s_se;
ISecureElement* cdc::hal::getSecureElementInstance() { return &s_se; }

// ---------------------------------------------------------------------------
// Helpers
// ---------------------------------------------------------------------------

static constexpr uint8_t kType = 0x11;
static const Bytes kPub = {1, 2, 3, 4, 5};
static const Bytes kSecret = {'t', 'o', 'p', ' ', 's', 'e', 'c', 'r', 'e', 't'};

/** \brief Loses the RAM state and opens the store as the boot path does. */
static KeyStore& reboot() {
    s_flash.keystore.open = false;
    KeyStore& store = KeyStore::instance();
    store.~KeyStore();
    new (&store) KeyStore();
    store.init();
    return store;
}

static Result put(const char* ns, const char* name, const Bytes& secret = kSecret) {
    return KeyStore::instance().put(ns, name, kType, kPub.data(), kPub.size(), secret.data(), secret.size());
}

struct Read {
    Result result;
    uint8_t type = 0;
    Bytes pub = Bytes(64);
    Bytes secret = Bytes(64);
};

static Read get(const char* ns, const char* name) {
    Read r;
    size_t pubLen = r.pub.size();
    size_t secretLen = r.secret.size();
    r.result = KeyStore::instance().get(ns, name, &r.type, r.pub.data(), &pubLen, r.secret.data(), &secretLen);
    if (r.result == Result::OK) {
        r.pub.resize(pubLen);
        r.secret.resize(secretLen);
    }
    return r;
}

static void assertReadable(const char* ns, const char* name) {
    const Read r = get(ns, name);
    TEST_ASSERT_TRUE(r.result == Result::OK);
    TEST_ASSERT_EQUAL_HEX8(kType, r.type);
    TEST_ASSERT_TRUE(r.pub == kPub);
    TEST_ASSERT_TRUE(r.secret == kSecret);
}

static Bytes& stored(const char* ns, const char* name) { return s_flash.keystore.ns.at(ns).at(name); }

void setUp(void) {
    s_flash = Flash{};
    s_flash.main.open = true;
    s_flash.keystore.ns["old"]["garbage"] = {0xAB};
    s_secret.assign(32, 0x5C);
    s_secretReadable = true;
    s_se.working = true;
    reboot();
}

void tearDown(void) {}

// ---------------------------------------------------------------------------
// Format marker and states
// ---------------------------------------------------------------------------

static void test_formats_exactly_once(void) {
    TEST_ASSERT_TRUE(KeyStore::instance().state() == State::READY);
    TEST_ASSERT_EQUAL_INT(1, s_flash.keystore.erased);
    TEST_ASSERT_TRUE(s_flash.keystore.ns.empty());
    TEST_ASSERT_TRUE(put("piv", "9d") == Result::OK);
    reboot();
    TEST_ASSERT_EQUAL_INT(1, s_flash.keystore.erased);
    assertReadable("piv", "9d");
}

static void test_init_error_does_not_format(void) {
    TEST_ASSERT_TRUE(put("piv", "9d") == Result::OK);
    s_flash.initError = ESP_FAIL;
    TEST_ASSERT_TRUE(reboot().state() == State::FAULT);
    TEST_ASSERT_TRUE(put("piv", "9d") == Result::UNAVAILABLE);
    TEST_ASSERT_TRUE(get("piv", "9d").result == Result::UNAVAILABLE);
    TEST_ASSERT_TRUE(KeyStore::instance().eraseNamespace("piv") == Result::UNAVAILABLE);
    TEST_ASSERT_EQUAL_INT(1, s_flash.keystore.erased);

    s_flash.initError = ESP_OK;
    reboot();
    assertReadable("piv", "9d");
}

static void test_unreadable_marker_does_not_format(void) {
    TEST_ASSERT_TRUE(put("piv", "9d") == Result::OK);
    s_flash.markerReadError = ESP_FAIL;
    TEST_ASSERT_TRUE(reboot().state() == State::FAULT);
    TEST_ASSERT_EQUAL_INT(1, s_flash.keystore.erased);
}

/** \brief Without a stored marker nothing may be written: the next boot formats. */
static void test_store_stays_off_until_the_marker_is_stored(void) {
    s_flash.main.ns.clear();
    s_flash.markerWriteError = ESP_ERR_NVS_NOT_ENOUGH_SPACE;
    TEST_ASSERT_TRUE(reboot().state() == State::FAULT);
    TEST_ASSERT_FALSE(s_flash.keystore.open);
    TEST_ASSERT_TRUE(put("piv", "9d") == Result::UNAVAILABLE);

    s_flash.markerWriteError = ESP_OK;
    TEST_ASSERT_TRUE(reboot().state() == State::READY);
    TEST_ASSERT_EQUAL_INT(3, s_flash.keystore.erased);
}

static void test_missing_partition(void) {
    s_flash = Flash{};
    s_flash.main.open = true;
    s_flash.keystorePresent = false;
    TEST_ASSERT_TRUE(reboot().state() == State::NO_PARTITION);
    TEST_ASSERT_TRUE(put("piv", "9d") == Result::UNAVAILABLE);
    TEST_ASSERT_EQUAL_size_t(0, s_flash.main.ns.size());
}

/** \brief A full wipe erases both partitions and the secret; the next PIN makes the store usable. */
static void test_usable_after_wipe_and_new_pin(void) {
    TEST_ASSERT_TRUE(put("piv", "9d") == Result::OK);
    s_flash.main.ns.clear();
    nvs_flash_erase_partition("keystore");
    s_secret.clear();
    TEST_ASSERT_TRUE(reboot().state() == State::NO_DEVICE_SECRET);
    TEST_ASSERT_TRUE(put("piv", "9d") == Result::UNAVAILABLE);
    const uint8_t cert[] = {0x30};
    TEST_ASSERT_TRUE(KeyStore::instance().putBlob("piv", "c9d", cert, sizeof(cert)) == Result::UNAVAILABLE);

    s_secret.assign(32, 0x77);
    TEST_ASSERT_TRUE(get("piv", "9d").result == Result::NOT_FOUND);
    TEST_ASSERT_TRUE(put("piv", "9d") == Result::OK);
    assertReadable("piv", "9d");
}

/** \brief A wipe cut off after the main NVS leaves no marker, so the remains are formatted. */
static void test_interrupted_wipe_is_formatted(void) {
    TEST_ASSERT_TRUE(put("piv", "9d") == Result::OK);
    s_flash.main.ns.clear();
    reboot();
    TEST_ASSERT_TRUE(get("piv", "9d").result == Result::NOT_FOUND);
}

// ---------------------------------------------------------------------------
// Sealed records
// ---------------------------------------------------------------------------

static void test_secret_is_sealed_with_a_fresh_nonce(void) {
    TEST_ASSERT_TRUE(put("piv", "9d") == Result::OK);
    const Bytes first = stored("piv", "9d");
    TEST_ASSERT_TRUE(std::search(first.begin(), first.end(), kSecret.begin(), kSecret.end()) == first.end());
    TEST_ASSERT_TRUE(put("piv", "9d") == Result::OK);
    TEST_ASSERT_FALSE(stored("piv", "9d") == first);
    assertReadable("piv", "9d");
}

static void test_every_changed_byte_is_detected(void) {
    TEST_ASSERT_TRUE(put("piv", "9d") == Result::OK);
    const Bytes good = stored("piv", "9d");
    for (size_t i = 0; i < good.size(); ++i) {
        stored("piv", "9d") = good;
        stored("piv", "9d")[i] ^= 0x01;
        TEST_ASSERT_TRUE_MESSAGE(get("piv", "9d").result == Result::DAMAGED, "changed byte accepted");
    }
    for (size_t len = 0; len < good.size(); ++len) {
        stored("piv", "9d").assign(good.begin(), good.begin() + static_cast<long>(len));
        TEST_ASSERT_TRUE_MESSAGE(get("piv", "9d").result == Result::DAMAGED, "cut record accepted");
    }
    stored("piv", "9d") = good;
    assertReadable("piv", "9d");
}

static void test_moved_record_is_detected(void) {
    TEST_ASSERT_TRUE(put("piv", "9d") == Result::OK);
    const Bytes record = stored("piv", "9d");
    s_flash.keystore.ns["piv"]["82"] = record;
    s_flash.keystore.ns["pgp"]["9d"] = record;
    s_flash.keystore.ns["pi"]["v9d"] = record;
    TEST_ASSERT_TRUE(get("piv", "82").result == Result::DAMAGED);
    TEST_ASSERT_TRUE(get("pgp", "9d").result == Result::DAMAGED);
    TEST_ASSERT_TRUE(get("pi", "v9d").result == Result::DAMAGED);
}

static void test_other_device_secret_does_not_open(void) {
    TEST_ASSERT_TRUE(put("piv", "9d") == Result::OK);
    s_secret[0] ^= 1;
    TEST_ASSERT_TRUE(get("piv", "9d").result == Result::DAMAGED);
}

static void test_unreadable_secret_or_random_stores_nothing(void) {
    s_secretReadable = false;
    TEST_ASSERT_TRUE(put("piv", "9d") == Result::UNAVAILABLE);
    s_secretReadable = true;
    s_se.working = false;
    TEST_ASSERT_TRUE(put("piv", "9d") == Result::FAILED);
    TEST_ASSERT_TRUE(get("piv", "9d").result == Result::NOT_FOUND);
}

static void test_small_buffer_is_refused(void) {
    TEST_ASSERT_TRUE(put("piv", "9d") == Result::OK);
    uint8_t type = 0;
    uint8_t pub[64];
    uint8_t secret[64];
    size_t pubLen = kPub.size() - 1;
    size_t secretLen = sizeof(secret);
    KeyStore& store = KeyStore::instance();
    TEST_ASSERT_TRUE(store.get("piv", "9d", &type, pub, &pubLen, secret, &secretLen) == Result::BUFFER_TOO_SMALL);
    pubLen = sizeof(pub);
    secretLen = kSecret.size() - 1;
    TEST_ASSERT_TRUE(store.get("piv", "9d", &type, pub, &pubLen, secret, &secretLen) == Result::BUFFER_TOO_SMALL);
}

static void test_full_store_keeps_the_old_record(void) {
    TEST_ASSERT_TRUE(put("piv", "9d") == Result::OK);
    s_flash.keystore.available = 3;
    TEST_ASSERT_TRUE(put("piv", "9d", Bytes(64, 1)) == Result::FULL);
    const uint8_t cert[100] = {};
    TEST_ASSERT_TRUE(KeyStore::instance().putBlob("piv", "c9d", cert, sizeof(cert)) == Result::FULL);
    assertReadable("piv", "9d");
}

// ---------------------------------------------------------------------------
// Plain records, erase and list
// ---------------------------------------------------------------------------

static void test_blob_round_trip(void) {
    KeyStore& store = KeyStore::instance();
    const Bytes cert(300, 0x30);
    TEST_ASSERT_TRUE(store.putBlob("piv", "c9d", cert.data(), cert.size()) == Result::OK);
    Bytes out(300);
    size_t len = 299;
    TEST_ASSERT_TRUE(store.getBlob("piv", "c9d", out.data(), &len) == Result::BUFFER_TOO_SMALL);
    len = out.size();
    TEST_ASSERT_TRUE(store.getBlob("piv", "c9d", out.data(), &len) == Result::OK);
    TEST_ASSERT_TRUE(out == cert);
    TEST_ASSERT_TRUE(store.getBlob("piv", "none", out.data(), &len) == Result::NOT_FOUND);
}

static void test_erase_and_list(void) {
    KeyStore& store = KeyStore::instance();
    for (const char* name : {"82", "83", "9d"}) TEST_ASSERT_TRUE(put("piv", name) == Result::OK);
    TEST_ASSERT_TRUE(put("pgp", "att") == Result::OK);
    char names[4][NVS_KEY_NAME_MAX_SIZE];
    TEST_ASSERT_EQUAL_size_t(2, store.list("piv", names, 2));
    TEST_ASSERT_TRUE(store.erase("piv", "83") == Result::OK);
    TEST_ASSERT_TRUE(store.erase("piv", "83") == Result::NOT_FOUND);
    TEST_ASSERT_EQUAL_size_t(2, store.list("piv", names, 4));
    TEST_ASSERT_EQUAL_STRING("82", names[0]);
    TEST_ASSERT_EQUAL_STRING("9d", names[1]);
    TEST_ASSERT_TRUE(store.eraseNamespace("piv") == Result::OK);
    TEST_ASSERT_EQUAL_size_t(0, store.list("piv", names, 4));
    assertReadable("pgp", "att");
}

// ---------------------------------------------------------------------------
// Reserve of the main partition
// ---------------------------------------------------------------------------

static void test_entry_bounds_cover_the_layout(void) {
    using namespace cdc::core;
    // Index entry, one chunk header and at least one data entry.
    TEST_ASSERT_TRUE(nvsBlobEntries(0) >= 2);
    TEST_ASSERT_TRUE(nvsBlobEntries(1) >= 3);
    // A blob that starts in a page tail spans one chunk more than full pages need.
    TEST_ASSERT_TRUE(nvsBlobEntries(NVS_CHUNK_DATA_MAX) >= 1 + 2 * 2 + NVS_CHUNK_DATA_MAX / NVS_ENTRY_SIZE);
    TEST_ASSERT_EQUAL_UINT32(2, nvsStrEntries(0));
    TEST_ASSERT_EQUAL_UINT32(2, nvsStrEntries(NVS_ENTRY_SIZE - 1));
    TEST_ASSERT_EQUAL_UINT32(3, nvsStrEntries(NVS_ENTRY_SIZE));
}

static void test_bulk_writers_leave_the_reserve(void) {
    using namespace cdc::core;
    NvsScope nvs("cards", NVS_READWRITE);
    const uint8_t data[100] = {};
    const size_t blob = nvsBlobEntries(sizeof(data));
    s_flash.main.available = NVS_FIRMWARE_RESERVE_ENTRIES + blob;
    TEST_ASSERT_EQUAL_INT(ESP_OK, nvsSetBulkBlob(nvs, "a", data, sizeof(data)));
    s_flash.main.available--;
    TEST_ASSERT_EQUAL_INT(ESP_ERR_NVS_NOT_ENOUGH_SPACE, nvsSetBulkBlob(nvs, "b", data, sizeof(data)));

    s_flash.main.available = NVS_FIRMWARE_RESERVE_ENTRIES + nvsStrEntries(3);
    TEST_ASSERT_EQUAL_INT(ESP_OK, nvsSetBulkStr(nvs, "c", "abc"));
    s_flash.main.available--;
    TEST_ASSERT_EQUAL_INT(ESP_ERR_NVS_NOT_ENOUGH_SPACE, nvsSetBulkStr(nvs, "d", "abc"));

    // Less than the reserve free, and a size no partition holds.
    s_flash.main.available = 1;
    TEST_ASSERT_EQUAL_INT(ESP_ERR_NVS_NOT_ENOUGH_SPACE, nvsCheckRoom(0));
    s_flash.main.available = kPlenty;
    TEST_ASSERT_EQUAL_INT(ESP_ERR_NVS_NOT_ENOUGH_SPACE, nvsCheckRoom(SIZE_MAX));
    TEST_ASSERT_EQUAL_size_t(2, s_flash.main.ns["cards"].size());
}

/** \brief A replacement that needs no more entries may pass through the reserve. */
static void test_shrinking_works_in_the_reserve(void) {
    using namespace cdc::core;
    NvsScope nvs("cards", NVS_READWRITE);
    const uint8_t data[200] = {};
    TEST_ASSERT_EQUAL_INT(ESP_OK, nvsSetBulkBlob(nvs, "list", data, 100));
    TEST_ASSERT_EQUAL_INT(ESP_OK, nvsSetBulkStr(nvs, "card", "a string of more than one NVS entry"));
    s_flash.main.available = 20;
    TEST_ASSERT_EQUAL_INT(ESP_ERR_NVS_NOT_ENOUGH_SPACE, nvsSetBulkBlob(nvs, "list", data, 200));
    TEST_ASSERT_EQUAL_INT(ESP_OK, nvsSetBulkBlob(nvs, "list", data, 100));
    TEST_ASSERT_EQUAL_INT(ESP_OK, nvsSetBulkBlob(nvs, "list", data, 10));
    TEST_ASSERT_EQUAL_INT(ESP_ERR_NVS_NOT_ENOUGH_SPACE, nvsSetBulkBlob(nvs, "list", data, 100));
    TEST_ASSERT_EQUAL_INT(ESP_OK, nvsSetBulkStr(nvs, "card", "short"));
    TEST_ASSERT_EQUAL_INT(ESP_OK, nvsSetBulkStr(nvs, "card", ""));
    TEST_ASSERT_EQUAL_INT(ESP_ERR_NVS_NOT_ENOUGH_SPACE,
                          nvsSetBulkStr(nvs, "card", "a string of more than one NVS entry"));
}

int main(int, char**) {
    UNITY_BEGIN();
    RUN_TEST(test_formats_exactly_once);
    RUN_TEST(test_init_error_does_not_format);
    RUN_TEST(test_unreadable_marker_does_not_format);
    RUN_TEST(test_store_stays_off_until_the_marker_is_stored);
    RUN_TEST(test_missing_partition);
    RUN_TEST(test_usable_after_wipe_and_new_pin);
    RUN_TEST(test_interrupted_wipe_is_formatted);
    RUN_TEST(test_secret_is_sealed_with_a_fresh_nonce);
    RUN_TEST(test_every_changed_byte_is_detected);
    RUN_TEST(test_moved_record_is_detected);
    RUN_TEST(test_other_device_secret_does_not_open);
    RUN_TEST(test_unreadable_secret_or_random_stores_nothing);
    RUN_TEST(test_small_buffer_is_refused);
    RUN_TEST(test_full_store_keeps_the_old_record);
    RUN_TEST(test_blob_round_trip);
    RUN_TEST(test_erase_and_list);
    RUN_TEST(test_entry_bounds_cover_the_layout);
    RUN_TEST(test_bulk_writers_leave_the_reserve);
    RUN_TEST(test_shrinking_works_in_the_reserve);
    return UNITY_END();
}
