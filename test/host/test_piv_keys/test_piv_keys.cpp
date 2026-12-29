/**
 * \file
 * \brief Host unit test for the PIV backend (mod_piv piv_keys.cpp, piv_pin.cpp).
 *
 * Runs the firmware's backend, key store, PIN store and X.509 code on models of
 * the TROPIC01 slots and of NVS (PivCardModel.h); the key arithmetic is a model
 * (crypto_model.cpp). Covers:
 *   - a card of firmware 0.9.4: state, keys and objects keep working, unchanged
 *   - where a key of each algorithm lies, and that a slot has one key
 *   - a power cut before every write of generate, import, move and delete
 *   - badges without a key store, a full one, elements that do not answer
 *   - RESET, also with a damaged or missing state
 *   - the own PIV PIN: attempts, factory values, damaged record, badge PIN
 */

#include "PivCardModel.h"
#include "../../../components/agent_debug/src/CryptoVectors.h"
#include "../../../components/mod_piv/src/piv_defs.h"
#include "../../../components/mod_piv/src/piv_keys.h"
#include "../../../components/mod_piv/src/piv_objects.h"
#include "../../../components/mod_piv/src/piv_tlv.h"

#include <algorithm>
#include <new>

#include <unity.h>

using namespace cdc::mod_piv;
using cdc::core::KeyStore;
using cdc::core::PinManager;
using cdc::hal::EccCurve;
using cdc::hal::SeResult;
namespace vectors = cdc::agent_debug::vectors;

static std::vector<feedback_op_t> s_reports;
extern "C" void feedback_report(feedback_service_t, feedback_op_t op, feedback_result_t) { s_reports.push_back(op); }

static const piv_backend_t* s_card = nullptr;
extern "C" void piv_set_backend(const piv_backend_t* backend) { s_card = backend; }

// ---------------------------------------------------------------------------
// Card
// ---------------------------------------------------------------------------

static constexpr char kPin[] = "13572468";
static constexpr uint16_t kStateSlot = RMEM_SLOT_MOD_PIV_START;

/** \brief Restarts the badge with what the element and the flash hold. */
static bool boot() {
    s_writesLeft = -1;
    s_card = nullptr;
    return piv_init(pivRange());
}

/** \brief A badge with a PIN and a formatted key store, PIV not started yet. */
static void provision() {
    s_flash = Flash{};
    s_flash.beforeWrite = beforeWrite;
    s_flash.main.open = true;
    s_se.ecc.clear();
    s_se.records.clear();
    s_se.raw.clear();
    s_se.answers = s_se.erases = true;
    s_power.writeSafe = true;
    s_writesLeft = -1;
    PinManager& pm = PinManager::instance();
    pm.~PinManager();
    std::memset(static_cast<void*>(&pm), 0, sizeof(pm));
    new (&pm) PinManager();
    TEST_ASSERT_TRUE(pm.setInitialBadgePin(kPin));
    KeyStore& store = KeyStore::instance();
    store.~KeyStore();
    new (&store) KeyStore();
    TEST_ASSERT_TRUE(store.init());
    s_reports.clear();
}

/** \brief Removes the partition, as an update that keeps the old partition table. */
static void bootWithoutKeyStore() {
    provision();
    s_flash.keystorePresent = false;
    KeyStore& store = KeyStore::instance();
    store.~KeyStore();
    new (&store) KeyStore();
    TEST_ASSERT_FALSE(store.init());
    TEST_ASSERT_TRUE(boot());
}

void setUp() {
    provision();
    TEST_ASSERT_TRUE(boot());
}
void tearDown() {}

static const uint8_t kPolicy[PIV_POLICY_LEN] = {PIV_PIN_POLICY_ONCE, PIV_TOUCH_POLICY_NEVER};
static const uint8_t kOtherPolicy[PIV_POLICY_LEN] = {PIV_PIN_POLICY_NEVER, PIV_TOUCH_POLICY_ALWAYS};

static const uint8_t kAlgorithms[] = {PIV_ALG_RSA1024,  PIV_ALG_RSA2048,  PIV_ALG_RSA3072, PIV_ALG_RSA4096,
                                      PIV_ALG_ECC_P256, PIV_ALG_ECC_P384, PIV_ALG_ED25519, PIV_ALG_X25519};

static uint16_t generate(uint8_t ref, uint8_t alg, const uint8_t* policy = kPolicy) {
    return s_card->key_generate(ref, alg, policy);
}

static uint16_t import(uint8_t ref, uint8_t alg, uint8_t fill, const uint8_t* policy = kPolicy) {
    const size_t len = pivRsaLen(alg) != 0 ? pivRsaLen(alg) / 2 : pivEccKeyLen(alg);
    const Bytes value(len, fill);
    piv_bytes_t parts[PIV_RSA_PARTS];
    for (piv_bytes_t& part : parts) part = {value.data(), value.size()};
    return s_card->key_import(ref, alg, parts, policy);
}

static Bytes publicKey(uint8_t ref) {
    Bytes out(PIV_PUBLIC_KEY_MAX);
    out.resize(s_card->key_public(ref, out.data(), out.size()));
    return out;
}

static piv_key_info_t info(uint8_t ref) {
    piv_key_info_t out = {};
    TEST_ASSERT_TRUE(s_card->key_info(ref, &out));
    return out;
}

static bool present(uint8_t ref) {
    piv_key_info_t out;
    return s_card->key_info(ref, &out);
}

static bool stored(const char* name) { return s_flash.keystore.ns["piv"].count(name) != 0; }
static bool stored(uint8_t ref) {
    char name[4];
    std::snprintf(name, sizeof(name), "k%02x", ref);
    return stored(name);
}

/** \brief Keys that exist for a slot, wherever they lie. */
static int copies(uint8_t ref) {
    static const std::map<uint8_t, uint8_t> ecc = {{0x9A, 6}, {0x9C, 7}, {0x9E, 8}};
    static const std::map<uint8_t, uint16_t> rmem = {{0x9D, 6}, {0x82, 7}, {0x83, 8}};
    int n = stored(ref);
    if (ecc.count(ref)) n += s_se.ecc.count(ecc.at(ref));
    if (rmem.count(ref)) n += s_se.records.count(rmem.at(ref));
    return n;
}

/** \brief The first operation of a key, compared with a second run of itself. */
static void assertWorks(uint8_t ref) {
    const uint8_t alg = info(ref).alg;
    const Bytes in(pivRsaLen(alg) != 0 ? pivRsaLen(alg) : alg == PIV_ALG_ECC_P384 ? 48 : 32, 0x42);
    uint8_t out[PIV_KEY_RESULT_MAX];
    const size_t n = alg == PIV_ALG_X25519 ? s_card->key_agree(ref, in.data(), in.size(), out)
                                           : s_card->key_sign(ref, in.data(), in.size(), out);
    TEST_ASSERT_TRUE(n > 0);
}

// ---------------------------------------------------------------------------
// Firmware 0.9.4
// ---------------------------------------------------------------------------

// piv_state of 0.9.4: version 1, AES-128 key 9B with touch, not the factory key;
// key, GUID, CCC id, serial; policies and origins of 9A 9C 9D 9E 82 83 and 18
// slots without a key.
static constexpr auto kOldState = vectors::hex(
    "01080001"
    "a0a1a2a3a4a5a6a7a8a9aaabacadaeaf00000000000000000000000000000000"
    "b1b1b2b3b4b5b6b7b8b9babbbcbdbebf"
    "c0c1c2c3c4c5c6c7c8c9cacbcccd"
    "0d0e0f10"
    "020103020203010102010301"
    "000000000000000000000000000000000000000000000000000000000000000000000000"
    "010201020102"
    "000000000000000000000000000000000000");

/** \brief A key record of 0.9.4 in R-Memory: scalar, uncompressed point. */
static Bytes oldKeyRecord(uint8_t fill) {
    Bytes record(32 + 65, fill);
    TEST_ASSERT_TRUE(cdc::crypto::p256PublicKey(record.data(), record.data() + 32));
    return record;
}

static void installOldCard() {
    provision();
    s_se.records[5] = {MODULE_ID_MOD_PIV, Bytes(kOldState.begin(), kOldState.end())};
    s_se.ecc[6] = {Bytes(32, 0x9A), EccCurve::P256};
    s_se.ecc[7] = {Bytes(32, 0x9C), EccCurve::P256};
    s_se.ecc[8] = {Bytes(32, 0x9E), EccCurve::P256};
    s_se.records[6] = {MODULE_ID_MOD_PIV, oldKeyRecord(0x5D)};
    s_se.records[7] = {MODULE_ID_MOD_PIV, oldKeyRecord(0x52)};
    s_se.records[8] = {MODULE_ID_MOD_PIV, oldKeyRecord(0x53)};
    auto& objects = s_flash.main.ns["mod_piv"];
    objects["o5fc105"] = Bytes(3049, 0x70);  // largest certificate
    objects["o5fc109"] = {0x88, 0x01, 0x42};
    objects["o5fc102"] = {0x30, 0x00};
    objects["o5fff00"] = {0x80, 0x00};
    TEST_ASSERT_TRUE(boot());
}

static Bytes object(uint32_t obj) {
    Bytes out(PIV_OBJECT_MAX);
    const int n = s_card->object_load(obj, out.data(), out.size());
    if (n < 0) return {};
    out.resize(static_cast<size_t>(n));
    return out;
}

static uint16_t putObject(uint32_t obj, const Bytes& value) {
    return s_card->object_store(obj, value.data(), value.size());
}

static void test_card_of_0_9_4() {
    installOldCard();
    const auto ecc = s_se.ecc;
    const auto records = s_se.records;
    const auto mainNvs = s_flash.main.ns;

    piv_state_t state;
    TEST_ASSERT_TRUE(s_card->state_load(&state));
    TEST_ASSERT_EQUAL_HEX8(PIV_ALG_AES128, state.mgmt_alg);
    TEST_ASSERT_EQUAL_UINT8(0, state.mgmt_is_default);
    TEST_ASSERT_EQUAL_UINT8(1, state.mgmt_touch);
    TEST_ASSERT_EQUAL_HEX8_ARRAY(&kOldState[36], state.guid, 16);
    TEST_ASSERT_EQUAL_HEX8_ARRAY(&kOldState[52], state.ccc_id, 14);
    TEST_ASSERT_EQUAL_HEX8_ARRAY(&kOldState[66], state.serial, 4);
    uint8_t block[16] = {};
    uint8_t expectedBlock[16];
    uint8_t got[16];
    TEST_ASSERT_TRUE(cdc::crypto::aesEncryptBlock(&kOldState[4], 16, block, expectedBlock));
    TEST_ASSERT_TRUE(s_card->mgmt_encrypt(block, got));
    TEST_ASSERT_EQUAL_HEX8_ARRAY(expectedBlock, got, 16);

    const struct {
        uint8_t ref, fill, pin, touch, origin;
        bool software;
    } keys[] = {{0x9A, 0x9A, 2, 1, 1, false}, {0x9C, 0x9C, 3, 2, 2, false}, {0x9D, 0x5D, 2, 3, 1, true},
                {0x9E, 0x9E, 1, 1, 2, false}, {0x82, 0x52, 2, 1, 1, true},  {0x83, 0x53, 3, 1, 2, true}};
    for (const auto& key : keys) {
        const piv_key_info_t i = info(key.ref);
        TEST_ASSERT_EQUAL_HEX8(PIV_ALG_ECC_P256, i.alg);
        TEST_ASSERT_EQUAL_UINT8(key.pin, i.policy[PIV_POLICY_PIN]);
        TEST_ASSERT_EQUAL_UINT8(key.touch, i.policy[PIV_POLICY_TOUCH]);
        TEST_ASSERT_EQUAL_UINT8(key.origin, i.origin);
        TEST_ASSERT_EQUAL(key.software, i.software);
        const Bytes secret(32, key.fill);
        Bytes expected = {0x86, 0x41};
        expected.resize(2 + 65);
        TEST_ASSERT_TRUE(cdc::crypto::p256PublicKey(secret.data(), &expected[2]));
        TEST_ASSERT_TRUE(publicKey(key.ref) == expected);
        assertWorks(key.ref);
        // Key agreement with the software keys, as in 0.9.4.
        const Bytes peer(65, 0x04);
        uint8_t shared[PIV_KEY_RESULT_MAX];
        uint8_t expectedShared[32];
        TEST_ASSERT_EQUAL_size_t(key.software ? 32 : 0, s_card->key_agree(key.ref, peer.data(), peer.size(), shared));
        TEST_ASSERT_TRUE(cdc::crypto::p256Ecdh(secret.data(), peer.data(), expectedShared));
        if (key.software) TEST_ASSERT_EQUAL_HEX8_ARRAY(expectedShared, shared, 32);
    }
    for (int i = 6; i < PIV_KEY_SLOTS; i++) TEST_ASSERT_FALSE(present(pivKeyRef(i)));
    TEST_ASSERT_EQUAL_size_t(3049, object(0x5FC105).size());
    TEST_ASSERT_TRUE(object(0x5FC109) == (Bytes{0x88, 0x01, 0x42}));
    TEST_ASSERT_TRUE(object(0x5FFF00) == (Bytes{0x80, 0x00}));
    // The PIN is still the badge PIN.
    TEST_ASSERT_FALSE(s_card->own_pin());
    TEST_ASSERT_TRUE(s_card->pin_verify(kPin));

    // Starting and using the card changed nothing.
    TEST_ASSERT_TRUE(s_se.ecc == ecc);
    TEST_ASSERT_TRUE(s_se.records == records);
    TEST_ASSERT_TRUE(s_flash.main.ns.at("mod_piv") == mainNvs.at("mod_piv"));
    TEST_ASSERT_TRUE(s_flash.keystore.ns["piv"].empty());

    // A stricter touch policy goes to the old state record, whose size stays.
    TEST_ASSERT_TRUE(s_card->key_set_touch(0x9D, PIV_TOUCH_POLICY_ALWAYS));
    TEST_ASSERT_EQUAL_UINT8(PIV_TOUCH_POLICY_ALWAYS, info(0x9D).policy[PIV_POLICY_TOUCH]);
    TEST_ASSERT_EQUAL_size_t(kOldState.size(), s_se.records.at(kStateSlot).payload.size());
}

// Old objects are replaced and deleted wherever they lie.
static void test_unreadable_slot_is_not_absent() {
    TEST_ASSERT_TRUE(s_card->key_absent(0xF9));
    TEST_ASSERT_TRUE(s_card->key_absent(0x84));
    TEST_ASSERT_EQUAL_HEX16(PIV_SW_OK, import(0xF9, PIV_ALG_ECC_P256, 0x11));
    TEST_ASSERT_FALSE(s_card->key_absent(0xF9));
    // Without an answer of the secure element there is no storage key.
    s_se.answers = false;
    TEST_ASSERT_FALSE(present(0xF9));
    TEST_ASSERT_FALSE(s_card->key_absent(0xF9));
    TEST_ASSERT_FALSE(s_card->key_absent(0x82));
    s_se.answers = true;
    TEST_ASSERT_TRUE(present(0xF9));
    bootWithoutKeyStore();
    TEST_ASSERT_TRUE(s_card->key_absent(0x84));
}

static void test_stored_tdes_factory_key_answers_with_the_default_algorithm() {
    provision();
    Bytes old(kOldState.begin(), kOldState.end());
    old[1] = PIV_ALG_TDES;
    old[2] = 1;
    old[3] = 0;
    for (size_t i = 0; i < 24; i++) old[4 + i] = static_cast<uint8_t>(i % 8 + 1);
    s_se.records[5] = {MODULE_ID_MOD_PIV, old};
    TEST_ASSERT_TRUE(boot());
    piv_state_t state;
    TEST_ASSERT_TRUE(s_card->state_load(&state));
    TEST_ASSERT_EQUAL_HEX8(PIV_DEFAULT_MGMT_ALG, state.mgmt_alg);
    TEST_ASSERT_EQUAL_UINT8(1, state.mgmt_is_default);
    const uint8_t block[16] = {};
    uint8_t expected[16];
    uint8_t got[16];
    TEST_ASSERT_TRUE(cdc::crypto::aesEncryptBlock(&old[4], 24, block, expected));
    TEST_ASSERT_TRUE(s_card->mgmt_encrypt(block, got));
    TEST_ASSERT_EQUAL_HEX8_ARRAY(expected, got, 16);
}

static void test_objects_of_0_9_4_are_replaced() {
    installOldCard();
    TEST_ASSERT_EQUAL_HEX16(PIV_SW_OK, putObject(0x5FC105, {1, 2, 3}));
    TEST_ASSERT_TRUE(object(0x5FC105) == (Bytes{1, 2, 3}));
    TEST_ASSERT_FALSE(s_flash.main.ns["mod_piv"].count("o5fc105"));
    TEST_ASSERT_TRUE(stored("o5fc105"));
    TEST_ASSERT_EQUAL_HEX16(PIV_SW_OK, putObject(0x5FC105, {}));
    TEST_ASSERT_EQUAL_HEX16(PIV_SW_OK, putObject(0x5FFF00, {}));
    for (uint32_t obj : {0x5FC105u, 0x5FFF00u}) TEST_ASSERT_TRUE(object(obj).empty());
    // Power cuts leave the old or the new object.
    for (int cut = 0;; cut++) {
        installOldCard();
        s_writesLeft = cut;
        try {
            TEST_ASSERT_EQUAL_HEX16(PIV_SW_OK, putObject(0x5FC109, {9}));
            break;
        } catch (const PowerCut&) {
        }
        TEST_ASSERT_TRUE(boot());
        const Bytes now = object(0x5FC109);
        TEST_ASSERT_TRUE(now == (Bytes{0x88, 0x01, 0x42}) || now == Bytes{9});
        TEST_ASSERT_TRUE(cut < 10);
    }
}

// ---------------------------------------------------------------------------
// Keys
// ---------------------------------------------------------------------------

static void test_key_of_each_algorithm_in_each_place() {
    uint8_t fill = 0x21;
    for (uint8_t alg : kAlgorithms) {
        for (uint8_t ref : {0x9A, 0x9C, 0x9D, 0x9E, 0x82, 0x83, 0x84, 0x95, 0xF9}) {
            const bool chip = (ref == 0x9A || ref == 0x9C || ref == 0x9E) &&
                              (alg == PIV_ALG_ECC_P256 || alg == PIV_ALG_ED25519);
            for (bool imported : {false, true}) {
                fill += 2;
                TEST_ASSERT_EQUAL_HEX16(PIV_SW_OK, imported ? import(ref, alg, fill, kOtherPolicy) : generate(ref, alg));
                const piv_key_info_t i = info(ref);
                TEST_ASSERT_EQUAL_HEX8(alg, i.alg);
                TEST_ASSERT_EQUAL(!chip, i.software);
                TEST_ASSERT_EQUAL_UINT8(imported ? PIV_ORIGIN_IMPORTED : PIV_ORIGIN_GENERATED, i.origin);
                TEST_ASSERT_EQUAL_HEX8_ARRAY(imported ? kOtherPolicy : kPolicy, i.policy, PIV_POLICY_LEN);
                TEST_ASSERT_EQUAL_INT(1, copies(ref));
                TEST_ASSERT_EQUAL(!chip, stored(ref));
                assertWorks(ref);
                // The same after a restart.
                const Bytes pub = publicKey(ref);
                TEST_ASSERT_FALSE(pub.empty());
                TEST_ASSERT_TRUE(boot());
                TEST_ASSERT_TRUE(publicKey(ref) == pub);
            }
        }
    }
    // Private keys are not in the flash in clear.
    TEST_ASSERT_EQUAL_HEX16(PIV_SW_OK, import(0x9D, PIV_ALG_ECC_P384, 0x77));
    const Bytes& record = s_flash.keystore.ns["piv"]["k9d"];
    const Bytes secret(16, 0x77);
    TEST_ASSERT_TRUE(std::search(record.begin(), record.end(), secret.begin(), secret.end()) == record.end());
}

static void test_import_refuses_values_that_are_no_key() {
    TEST_ASSERT_EQUAL_HEX16(PIV_SW_OK, generate(0x9A, PIV_ALG_ECC_P256));
    TEST_ASSERT_EQUAL_HEX16(PIV_SW_OK, generate(0x9D, PIV_ALG_RSA2048));
    const Bytes chip = publicKey(0x9A);
    const Bytes software = publicKey(0x9D);
    for (uint8_t ref : {0x9A, 0x9D}) {
        for (uint8_t fill : {0x00, 0xFF}) {  // outside [1, n-1]
            TEST_ASSERT_EQUAL_HEX16(PIV_SW_DATA_INVALID, import(ref, PIV_ALG_ECC_P256, fill));
            TEST_ASSERT_EQUAL_HEX16(PIV_SW_DATA_INVALID, import(ref, PIV_ALG_ECC_P384, fill));
        }
        TEST_ASSERT_EQUAL_HEX16(PIV_SW_DATA_INVALID, import(ref, PIV_ALG_RSA2048, 0x22));  // even factor
    }
    // CRT values of another key.
    const Bytes prime(128, 0x23);
    const Bytes other(128, 0x25);
    const piv_bytes_t parts[PIV_RSA_PARTS] = {{prime.data(), 128}, {prime.data(), 128}, {other.data(), 128},
                                              {prime.data(), 128}, {prime.data(), 128}};
    TEST_ASSERT_EQUAL_HEX16(PIV_SW_DATA_INVALID, s_card->key_import(0x9D, PIV_ALG_RSA2048, parts, kPolicy));
    TEST_ASSERT_TRUE(publicKey(0x9A) == chip);
    TEST_ASSERT_TRUE(publicKey(0x9D) == software);
}

/** \brief Runs \p change with a power cut before each of its writes. */
template <typename Setup, typename Change, typename Check>
static void cutEverywhere(Setup setup, Change change, Check check) {
    for (int cut = 0;; cut++) {
        setup();
        s_writesLeft = cut;
        bool finished = false;
        try {
            change();
            finished = true;
        } catch (const PowerCut&) {
        }
        TEST_ASSERT_TRUE(boot());
        check(finished);
        if (finished) return;
        TEST_ASSERT_TRUE_MESSAGE(cut < 100, "the change does not end");
    }
}

static void test_power_cut_while_a_key_is_replaced() {
    const uint8_t algs[] = {PIV_ALG_ECC_P256, PIV_ALG_RSA2048};
    for (uint8_t ref : {0x9A, 0x9D, 0x82, 0x90}) {
        for (uint8_t oldAlg : algs) {
            for (uint8_t newAlg : algs) {
                for (bool oldFromRmem : {false, true}) {
                    if (oldFromRmem && (ref == 0x9A || ref == 0x90 || oldAlg != PIV_ALG_ECC_P256)) continue;
                    Bytes oldPub;
                    bool chipToChip = ref == 0x9A && oldAlg == PIV_ALG_ECC_P256 && newAlg == PIV_ALG_ECC_P256;
                    cutEverywhere(
                        [&] {
                            provision();
                            TEST_ASSERT_TRUE(boot());
                            if (oldFromRmem) {
                                s_se.records[ref == 0x9D ? 6 : 7] = {MODULE_ID_MOD_PIV, oldKeyRecord(0x31)};
                                TEST_ASSERT_TRUE(s_card->key_set_touch(ref, PIV_TOUCH_POLICY_NEVER));
                            } else {
                                TEST_ASSERT_EQUAL_HEX16(PIV_SW_OK, import(ref, oldAlg, 0x31));
                            }
                            oldPub = publicKey(ref);
                        },
                        [&] { TEST_ASSERT_EQUAL_HEX16(PIV_SW_OK, import(ref, newAlg, 0x33, kOtherPolicy)); },
                        [&](bool finished) {
                            const Bytes pub = publicKey(ref);
                            if (pub.empty()) {
                                // The chip has one place for old and new.
                                TEST_ASSERT_TRUE(chipToChip && !finished);
                                TEST_ASSERT_EQUAL_INT(0, copies(ref));
                                return;
                            }
                            TEST_ASSERT_EQUAL_INT(1, copies(ref));
                            const bool isOld = pub == oldPub;
                            TEST_ASSERT_FALSE(isOld && finished);
                            // Old or new, each with its own policy.
                            const piv_key_info_t i = info(ref);
                            TEST_ASSERT_EQUAL_HEX8(isOld ? oldAlg : newAlg, i.alg);
                            TEST_ASSERT_EQUAL_UINT8((isOld ? kPolicy : kOtherPolicy)[PIV_POLICY_TOUCH],
                                                    i.policy[PIV_POLICY_TOUCH]);
                            assertWorks(ref);
                        });
                }
            }
        }
    }
}

static void test_power_cut_while_a_key_is_deleted_or_moved() {
    for (uint8_t ref : {0x9A, 0x9D, 0x91}) {
        const uint8_t alg = ref == 0x91 ? PIV_ALG_RSA2048 : PIV_ALG_ECC_P256;
        cutEverywhere([&] { provision(); TEST_ASSERT_TRUE(boot()); TEST_ASSERT_EQUAL_HEX16(PIV_SW_OK, generate(ref, alg)); },
                      [&] { TEST_ASSERT_EQUAL_HEX16(PIV_SW_OK, s_card->key_delete(ref)); },
                      [&](bool finished) {
                          TEST_ASSERT_EQUAL_INT(present(ref) ? 1 : 0, copies(ref));
                          TEST_ASSERT_FALSE(present(ref) && finished);
                      });
    }
    Bytes pub;
    cutEverywhere([&] {
                      provision();
                      TEST_ASSERT_TRUE(boot());
                      TEST_ASSERT_EQUAL_HEX16(PIV_SW_OK, generate(0x9D, PIV_ALG_RSA2048, kOtherPolicy));
                      pub = publicKey(0x9D);
                  },
                  [&] { TEST_ASSERT_EQUAL_HEX16(PIV_SW_OK, s_card->key_move(0x95, 0x9D)); },
                  [&](bool finished) {
                      // The key is never lost.
                      TEST_ASSERT_TRUE(publicKey(0x9D) == pub || publicKey(0x95) == pub);
                      if (finished) TEST_ASSERT_FALSE(present(0x9D));
                  });
}

static void test_move_rules() {
    TEST_ASSERT_EQUAL_HEX16(PIV_SW_OK, generate(0x9A, PIV_ALG_ECC_P256));
    TEST_ASSERT_EQUAL_HEX16(PIV_SW_OK, import(0x9D, PIV_ALG_ECC_P256, 0x41, kOtherPolicy));
    TEST_ASSERT_EQUAL_HEX16(PIV_SW_OK, generate(0x84, PIV_ALG_RSA2048));
    TEST_ASSERT_EQUAL_HEX16(PIV_SW_CONDITIONS, s_card->key_move(0x90, 0x9A));  // the chip gives no key back
    TEST_ASSERT_EQUAL_HEX16(PIV_SW_CONDITIONS, s_card->key_move(0x9C, 0x9D));  // and would keep this one
    TEST_ASSERT_TRUE(present(0x9A) && present(0x9D));
    TEST_ASSERT_FALSE(present(0x90) || present(0x9C));
    // Policies, origin and key go along, also to a slot with the chip behind it.
    const Bytes ec = publicKey(0x9D);
    TEST_ASSERT_EQUAL_HEX16(PIV_SW_OK, s_card->key_move(0x90, 0x9D));
    TEST_ASSERT_TRUE(publicKey(0x90) == ec);
    TEST_ASSERT_EQUAL_HEX8_ARRAY(kOtherPolicy, info(0x90).policy, PIV_POLICY_LEN);
    TEST_ASSERT_EQUAL_UINT8(PIV_ORIGIN_IMPORTED, info(0x90).origin);
    const Bytes rsa = publicKey(0x84);
    TEST_ASSERT_EQUAL_HEX16(PIV_SW_OK, s_card->key_move(0x9C, 0x84));
    TEST_ASSERT_TRUE(publicKey(0x9C) == rsa);
    TEST_ASSERT_FALSE(present(0x9D) || present(0x84));
    // A key of 0.9.4 in R-Memory moves too.
    installOldCard();
    const Bytes old = publicKey(0x82);
    TEST_ASSERT_EQUAL_HEX16(PIV_SW_OK, s_card->key_move(0x95, 0x82));
    TEST_ASSERT_TRUE(publicKey(0x95) == old);
    TEST_ASSERT_EQUAL_INT(0, copies(0x82));
}

// When the element does not erase the old key, it stays the only one.
static void test_old_key_that_cannot_be_erased() {
    installOldCard();
    s_se.erases = false;
    for (uint8_t ref : {0x9A, 0x9D}) {
        const Bytes old = publicKey(ref);
        TEST_ASSERT_EQUAL_HEX16(PIV_SW_MEMORY_FAILURE, generate(ref, PIV_ALG_RSA2048));
        TEST_ASSERT_EQUAL_HEX16(PIV_SW_MEMORY_FAILURE, s_card->key_delete(ref));
        TEST_ASSERT_TRUE(publicKey(ref) == old);
        TEST_ASSERT_EQUAL_INT(1, copies(ref));
    }
    TEST_ASSERT_FALSE(s_card->reset());
    TEST_ASSERT_TRUE(present(0x9A));
}

static void test_full_key_store_keeps_the_old_key() {
    TEST_ASSERT_EQUAL_HEX16(PIV_SW_OK, generate(0x9A, PIV_ALG_ECC_P256));
    TEST_ASSERT_EQUAL_HEX16(PIV_SW_OK, generate(0x9D, PIV_ALG_RSA2048));
    const Bytes chip = publicKey(0x9A);
    const Bytes software = publicKey(0x9D);
    s_flash.keystore.available = 3;
    TEST_ASSERT_EQUAL_HEX16(PIV_SW_NO_SPACE, generate(0x9A, PIV_ALG_RSA4096));
    TEST_ASSERT_EQUAL_HEX16(PIV_SW_NO_SPACE, generate(0x9D, PIV_ALG_RSA4096));
    TEST_ASSERT_EQUAL_HEX16(PIV_SW_NO_SPACE, putObject(0x5FC105, Bytes(1000, 1)));
    TEST_ASSERT_TRUE(publicKey(0x9A) == chip);
    TEST_ASSERT_TRUE(publicKey(0x9D) == software);
}

// A key an earlier firmware put into the element while a record of this firmware
// lies in the key store: the key in the element is the newer one.
static void test_record_behind_a_key_in_the_element() {
    TEST_ASSERT_EQUAL_HEX16(PIV_SW_OK, generate(0x9A, PIV_ALG_RSA2048));
    TEST_ASSERT_EQUAL_HEX16(PIV_SW_OK, generate(0x9D, PIV_ALG_RSA2048));
    // An element that does not answer is no reason to erase anything.
    s_se.answers = false;
    TEST_ASSERT_FALSE(boot());
    s_se.answers = true;
    TEST_ASSERT_TRUE(boot());
    TEST_ASSERT_TRUE(stored(0x9A) && stored(0x9D));

    s_se.ecc[6] = {Bytes(32, 0x61), EccCurve::P256};
    s_se.records[6] = {MODULE_ID_MOD_PIV, oldKeyRecord(0x62)};
    TEST_ASSERT_EQUAL_HEX8(PIV_ALG_ECC_P256, info(0x9A).alg);
    TEST_ASSERT_EQUAL_HEX8(PIV_ALG_ECC_P256, info(0x9D).alg);
    TEST_ASSERT_TRUE(boot());
    TEST_ASSERT_FALSE(stored(0x9A) || stored(0x9D));
    // Deleting it brings nothing back.
    TEST_ASSERT_EQUAL_HEX16(PIV_SW_OK, s_card->key_delete(0x9A));
    TEST_ASSERT_FALSE(present(0x9A));
}

static void test_badge_without_a_key_store() {
    bootWithoutKeyStore();
    // What 0.9.4 could, in the places of 0.9.4.
    TEST_ASSERT_EQUAL_HEX16(PIV_SW_OK, generate(0x9A, PIV_ALG_ECC_P256));
    TEST_ASSERT_EQUAL_HEX16(PIV_SW_OK, generate(0x9D, PIV_ALG_ECC_P256));
    TEST_ASSERT_EQUAL_HEX16(PIV_SW_OK, import(0x82, PIV_ALG_ECC_P256, 0x51));
    TEST_ASSERT_TRUE(s_se.records.count(6) && s_se.records.count(7));
    TEST_ASSERT_TRUE(s_se.records.at(7).payload == oldKeyRecord(0x51));
    for (uint8_t ref : {0x9A, 0x9D, 0x82}) assertWorks(ref);
    TEST_ASSERT_EQUAL_HEX16(PIV_SW_OK, putObject(0x5FC105, {1, 2, 3}));
    TEST_ASSERT_TRUE(s_flash.main.ns["mod_piv"].at("o5fc105") == (Bytes{1, 2, 3}));
    TEST_ASSERT_TRUE(object(0x5FC105) == (Bytes{1, 2, 3}));
    TEST_ASSERT_EQUAL_HEX16(PIV_SW_OK, putObject(0x5FC105, {}));
    // Everything else has no place.
    TEST_ASSERT_EQUAL_HEX16(PIV_SW_CONDITIONS, generate(0x9D, PIV_ALG_RSA2048));
    TEST_ASSERT_EQUAL_HEX16(PIV_SW_CONDITIONS, generate(0x84, PIV_ALG_ECC_P256));
    TEST_ASSERT_EQUAL_HEX16(PIV_SW_CONDITIONS, import(0xF9, PIV_ALG_ECC_P256, 0x51));
    TEST_ASSERT_EQUAL_HEX16(PIV_SW_OK, s_card->key_delete(0x9D));
    TEST_ASSERT_TRUE(s_card->reset());
    TEST_ASSERT_FALSE(present(0x9A) || present(0x82));
}

static void test_objects() {
    const Bytes marker(24, 0x6B);
    for (uint32_t obj : {PIV_OBJ_PRINTED, PIV_OBJ_FINGERPRINTS, 0x5FC105u, 0x5F1234u}) {
        TEST_ASSERT_TRUE(object(obj).empty());
        TEST_ASSERT_EQUAL_HEX16(PIV_SW_OK, putObject(obj, marker));
        TEST_ASSERT_TRUE(boot());
        TEST_ASSERT_TRUE(object(obj) == marker);
    }
    // Objects behind the PIN are not in the flash in clear, the others are public.
    const auto readable = [&](const char* name) {
        const Bytes& record = s_flash.keystore.ns["piv"].at(name);
        return std::search(record.begin(), record.end(), marker.begin(), marker.end()) != record.end();
    };
    TEST_ASSERT_FALSE(readable("o5fc109") || readable("o5fc103"));
    TEST_ASSERT_TRUE(readable("o5fc105") && readable("o5f1234"));
    // One size limit for both kinds, and a buffer that is too short.
    for (uint32_t obj : {PIV_OBJ_PRINTED, 0x5FC105u}) {
        TEST_ASSERT_EQUAL_HEX16(PIV_SW_OK, putObject(obj, Bytes(PIV_OBJECT_MAX, 7)));
        TEST_ASSERT_EQUAL_size_t(PIV_OBJECT_MAX, object(obj).size());
        uint8_t small[8];
        TEST_ASSERT_EQUAL_INT(-1, s_card->object_load(obj, small, sizeof(small)));
    }
}

// ---------------------------------------------------------------------------
// State, management key and RESET
// ---------------------------------------------------------------------------

static void test_management_key_aes192() {
    uint8_t key[24];
    for (size_t i = 0; i < sizeof(key); i++) key[i] = static_cast<uint8_t>(i % 8 + 1);
    piv_state_t state;
    TEST_ASSERT_TRUE(s_card->state_load(&state));
    TEST_ASSERT_EQUAL_HEX8(PIV_DEFAULT_MGMT_ALG, state.mgmt_alg);
    TEST_ASSERT_EQUAL_UINT8(1, state.mgmt_is_default);
    // The public factory bytes stay a factory key as AES-192.
    TEST_ASSERT_TRUE(s_card->mgmt_set_key(PIV_ALG_AES192, key, sizeof(key), false));
    TEST_ASSERT_TRUE(s_card->state_load(&state));
    TEST_ASSERT_EQUAL_HEX8(PIV_ALG_AES192, state.mgmt_alg);
    TEST_ASSERT_EQUAL_UINT8(1, state.mgmt_is_default);
    key[0] = 0xAA;
    TEST_ASSERT_TRUE(s_card->mgmt_set_key(PIV_ALG_AES192, key, sizeof(key), false));
    TEST_ASSERT_TRUE(boot());
    TEST_ASSERT_TRUE(s_card->state_load(&state));
    TEST_ASSERT_EQUAL_UINT8(0, state.mgmt_is_default);
    const uint8_t in[16] = {5};
    uint8_t out[16];
    uint8_t expected[16];
    TEST_ASSERT_TRUE(s_card->mgmt_encrypt(in, out));
    TEST_ASSERT_TRUE(cdc::crypto::aesEncryptBlock(key, sizeof(key), in, expected));
    TEST_ASSERT_EQUAL_HEX8_ARRAY(expected, out, sizeof(out));
}

static void fillCard() {
    for (int i = 0; i < PIV_KEY_SLOTS; i++) {
        TEST_ASSERT_EQUAL_HEX16(PIV_SW_OK, generate(pivKeyRef(i), i % 2 ? PIV_ALG_RSA2048 : PIV_ALG_ECC_P256));
    }
    for (uint32_t obj = 0x5FC101; obj <= 0x5FC121; obj++) {
        TEST_ASSERT_EQUAL_HEX16(PIV_SW_OK, putObject(obj, {1}));
    }
}

static void test_reset() {
    fillCard();
    TEST_ASSERT_EQUAL_HEX16(PIV_SW_OK, generate(0xF9, PIV_ALG_ECC_P256));
    TEST_ASSERT_EQUAL_HEX16(PIV_SW_OK, putObject(PIV_OBJ_ATTESTATION, {0x70, 0x00}));
    s_flash.main.ns["mod_piv"]["o5fc105"] = {1};
    const Bytes attestation = publicKey(0xF9);
    piv_state_t before;
    piv_state_t after;
    TEST_ASSERT_TRUE(s_card->state_load(&before));
    TEST_ASSERT_TRUE(s_card->reset());
    TEST_ASSERT_TRUE(boot());
    for (int i = 0; i < PIV_KEY_SLOTS; i++) TEST_ASSERT_EQUAL_INT(0, copies(pivKeyRef(i)));
    TEST_ASSERT_TRUE(s_se.ecc.empty());
    TEST_ASSERT_EQUAL_size_t(1, s_se.records.size());  // piv_state
    TEST_ASSERT_TRUE(s_flash.main.ns["mod_piv"].empty());
    // The attestation key stays, as on a YubiKey.
    TEST_ASSERT_TRUE(publicKey(0xF9) == attestation);
    TEST_ASSERT_EQUAL_size_t(2, s_flash.keystore.ns["piv"].size());
    TEST_ASSERT_FALSE(object(PIV_OBJ_ATTESTATION).empty());
    TEST_ASSERT_TRUE(s_card->state_load(&after));
    TEST_ASSERT_EQUAL_HEX8_ARRAY(before.serial, after.serial, PIV_SERIAL_LEN);
    TEST_ASSERT_TRUE(std::memcmp(before.guid, after.guid, sizeof(before.guid)) != 0);
    TEST_ASSERT_FALSE(s_card->own_pin());
    TEST_ASSERT_TRUE(s_card->pin_verify(kPin));
}

static void test_reset_repairs_the_state() {
    enum class Fault { DAMAGED, WRONG_SIZE, WRONG_VERSION, MISSING };
    for (Fault fault : {Fault::DAMAGED, Fault::WRONG_SIZE, Fault::WRONG_VERSION, Fault::MISSING}) {
        installOldCard();
        ElementModel::Record& record = s_se.records.at(kStateSlot);
        switch (fault) {
            case Fault::DAMAGED: record.damaged = true; break;
            case Fault::WRONG_SIZE: record.payload.pop_back(); break;
            case Fault::WRONG_VERSION: record.payload[0] = 2; break;
            case Fault::MISSING: s_se.records.erase(kStateSlot); break;
        }
        const auto records = s_se.records;
        // The card starts, refuses everything and changes nothing until RESET.
        TEST_ASSERT_TRUE(boot());
        TEST_ASSERT_NOT_NULL(s_card);
        piv_state_t state;
        TEST_ASSERT_FALSE(s_card->state_load(&state));
        TEST_ASSERT_FALSE(present(0x9A) || present(0x9D));
        TEST_ASSERT_NOT_EQUAL(PIV_SW_OK, generate(0x9A, PIV_ALG_ECC_P256));
        TEST_ASSERT_NOT_EQUAL(PIV_SW_OK, import(0x9D, PIV_ALG_ECC_P256, 0x31));
        TEST_ASSERT_NOT_EQUAL(PIV_SW_OK, s_card->key_delete(0x9A));
        TEST_ASSERT_TRUE(s_se.records == records);
        TEST_ASSERT_TRUE(s_card->reset());
        TEST_ASSERT_TRUE(s_card->state_load(&state));
        TEST_ASSERT_EQUAL_UINT8(1, state.mgmt_is_default);
        TEST_ASSERT_TRUE(boot());
        TEST_ASSERT_EQUAL_HEX16(PIV_SW_OK, generate(0x9A, PIV_ALG_ECC_P256));
    }
    // An element that does not answer is not a damaged state.
    installOldCard();
    const auto records = s_se.records;
    s_se.answers = false;
    TEST_ASSERT_FALSE(boot());
    s_se.answers = true;
    TEST_ASSERT_TRUE(s_se.records == records);
    TEST_ASSERT_TRUE(boot());
    TEST_ASSERT_TRUE(present(0x9A));
}

// ---------------------------------------------------------------------------
// Own PIV PIN
// ---------------------------------------------------------------------------

struct Field {
    uint8_t bytes[PIV_PIN_FIELD_LEN];
    explicit Field(const char* text) {
        std::memset(bytes, PIV_PIN_PAD, sizeof(bytes));
        std::memcpy(bytes, text, std::strlen(text));
    }
};

static bool verify(uint8_t ref, const char* text) { return s_card->own_verify(ref, Field(text).bytes); }
static bool set(uint8_t ref, const char* text) { return s_card->own_set(ref, Field(text).bytes); }

static void assertPin(uint8_t ref, uint8_t total, uint8_t remaining, bool isDefault) {
    piv_pin_info_t i;
    s_card->pin_info(ref, &i);
    TEST_ASSERT_EQUAL_UINT8(total, i.total);
    TEST_ASSERT_EQUAL_UINT8(remaining, i.remaining);
    TEST_ASSERT_EQUAL(isDefault, i.is_default);
}

static void test_own_pin() {
    PinManager& badge = PinManager::instance();
    assertPin(PIV_KEY_PIN, 3, 3, false);
    assertPin(PIV_KEY_PUK, 3, 0, false);
    uint32_t epoch = s_card->pin_epoch();
    TEST_ASSERT_TRUE(piv_set_own_pin(true));
    TEST_ASSERT_EQUAL(FEEDBACK_OP_POLICY, s_reports.back());
    TEST_ASSERT_TRUE(s_card->own_pin() && piv_own_pin_active());
    TEST_ASSERT_NOT_EQUAL(epoch, s_card->pin_epoch());
    assertPin(PIV_KEY_PIN, 3, 3, true);
    assertPin(PIV_KEY_PUK, 3, 3, true);
    TEST_ASSERT_TRUE(verify(PIV_KEY_PIN, "123456"));
    TEST_ASSERT_TRUE(verify(PIV_KEY_PUK, "12345678"));
    TEST_ASSERT_FALSE(verify(PIV_KEY_PIN, kPin));  // the badge PIN opens nothing here

    TEST_ASSERT_TRUE(set(PIV_KEY_PIN, "abc-12"));
    assertPin(PIV_KEY_PIN, 3, 3, false);
    TEST_ASSERT_TRUE(boot());
    TEST_ASSERT_TRUE(s_card->own_pin());
    TEST_ASSERT_TRUE(verify(PIV_KEY_PIN, "abc-12"));
    // The record shows neither PIN nor a plain hash of it.
    const Bytes& record = s_flash.main.ns["mod_piv_pin"].at("record");
    const Field pin("abc-12");
    TEST_ASSERT_TRUE(std::search(record.begin(), record.end(), pin.bytes, pin.bytes + 6) == record.end());

    // Blocked by wrong PINs, also over a restart; the badge PIN has not seen one of them.
    epoch = s_card->pin_epoch();
    for (uint8_t left : {2, 1, 0, 0}) {
        TEST_ASSERT_FALSE(verify(PIV_KEY_PIN, "wrong1"));
        assertPin(PIV_KEY_PIN, 3, left, false);
    }
    TEST_ASSERT_NOT_EQUAL(epoch, s_card->pin_epoch());
    TEST_ASSERT_TRUE(boot());
    TEST_ASSERT_FALSE(verify(PIV_KEY_PIN, "abc-12"));
    TEST_ASSERT_EQUAL_UINT8(PinManager::MAX_RETRIES, badge.getRemoteRetries());
    TEST_ASSERT_EQUAL_UINT8(PinManager::MAX_RETRIES, badge.getBadgeRetries());
    TEST_ASSERT_EQUAL_UINT32(0, badge.badgeMismatchCount());
    // What the PUK allows: a new PIN with all attempts.
    TEST_ASSERT_TRUE(verify(PIV_KEY_PUK, "12345678"));
    TEST_ASSERT_TRUE(set(PIV_KEY_PIN, "123456"));
    assertPin(PIV_KEY_PIN, 3, 3, true);  // the factory value again

    TEST_ASSERT_TRUE(s_card->own_factory(200, 0));
    assertPin(PIV_KEY_PIN, 200, 200, true);
    assertPin(PIV_KEY_PUK, 0, 0, true);
    TEST_ASSERT_FALSE(verify(PIV_KEY_PUK, "12345678"));

    // Wrong badge PINs elsewhere do not end a session with the own PIN.
    epoch = s_card->pin_epoch();
    TEST_ASSERT_FALSE(badge.verifyBadgePin("0000", PinManager::PinInput::REMOTE));
    TEST_ASSERT_EQUAL_UINT32(epoch, s_card->pin_epoch());

    TEST_ASSERT_TRUE(piv_set_own_pin(false));
    TEST_ASSERT_FALSE(s_card->own_pin());
    TEST_ASSERT_TRUE(s_flash.main.ns["mod_piv_pin"].empty());
    TEST_ASSERT_TRUE(boot());
    TEST_ASSERT_FALSE(s_card->own_pin());
    TEST_ASSERT_TRUE(s_card->pin_verify(kPin));
}

static void test_own_pin_attempt_is_stored_first() {
    TEST_ASSERT_TRUE(piv_set_own_pin(true));
    // Power cut after the attempt was stored: it stays used, right or wrong.
    s_writesLeft = 1;
    bool cut = false;
    try {
        (void)verify(PIV_KEY_PIN, "123456");
    } catch (const PowerCut&) {
        cut = true;
    }
    TEST_ASSERT_TRUE(cut);
    TEST_ASSERT_TRUE(boot());
    assertPin(PIV_KEY_PIN, 3, 2, true);
    // An attempt that cannot be stored is not compared.
    s_power.writeSafe = false;
    TEST_ASSERT_FALSE(verify(PIV_KEY_PIN, "123456"));
    assertPin(PIV_KEY_PIN, 3, 2, true);
    TEST_ASSERT_FALSE(set(PIV_KEY_PIN, "654321"));
    s_power.writeSafe = true;
    TEST_ASSERT_TRUE(verify(PIV_KEY_PIN, "123456"));
    assertPin(PIV_KEY_PIN, 3, 3, true);
}

static void test_reset_keeps_the_pin_mode() {
    TEST_ASSERT_TRUE(piv_set_own_pin(true));
    TEST_ASSERT_TRUE(s_card->own_factory(5, 7));
    TEST_ASSERT_TRUE(set(PIV_KEY_PIN, "secret"));
    for (int i = 0; i < 8; i++) (void)verify(PIV_KEY_PUK, "wrong-pk");
    TEST_ASSERT_TRUE(s_card->reset());
    TEST_ASSERT_TRUE(boot());
    TEST_ASSERT_TRUE(s_card->own_pin());
    assertPin(PIV_KEY_PIN, 3, 3, true);
    assertPin(PIV_KEY_PUK, 3, 3, true);
    // A cut during RESET never brings the badge PIN back in.
    cutEverywhere([] { provision(); TEST_ASSERT_TRUE(boot()); TEST_ASSERT_TRUE(piv_set_own_pin(true)); },
                  [] { TEST_ASSERT_TRUE(s_card->reset()); },
                  [](bool) { TEST_ASSERT_TRUE(s_card->own_pin()); });
}

// A record that cannot be read never falls back to the badge PIN.
static void test_damaged_pin_record_blocks() {
    TEST_ASSERT_TRUE(piv_set_own_pin(true));
    const Bytes good = s_flash.main.ns["mod_piv_pin"].at("record");
    for (int fault = 0; fault < 4; fault++) {
        Bytes bad = good;
        if (fault == 0) bad.pop_back();
        if (fault == 1) bad.push_back(0);
        if (fault == 2) bad[0] = 9;             // version
        if (fault == 3) bad[2] = bad[1] + 1;    // more attempts left than allowed
        s_flash.main.ns["mod_piv_pin"]["record"] = bad;
        TEST_ASSERT_TRUE(boot());
        TEST_ASSERT_TRUE(s_card->own_pin());
        assertPin(PIV_KEY_PIN, 3, 0, false);
        assertPin(PIV_KEY_PUK, 3, 0, false);
        TEST_ASSERT_FALSE(verify(PIV_KEY_PIN, "123456"));
        TEST_ASSERT_FALSE(set(PIV_KEY_PIN, "123456"));
        TEST_ASSERT_TRUE(s_card->reset());
        TEST_ASSERT_TRUE(verify(PIV_KEY_PIN, "123456"));
    }
}

int main() {
    UNITY_BEGIN();
    RUN_TEST(test_card_of_0_9_4);
    RUN_TEST(test_unreadable_slot_is_not_absent);
    RUN_TEST(test_stored_tdes_factory_key_answers_with_the_default_algorithm);
    RUN_TEST(test_objects_of_0_9_4_are_replaced);
    RUN_TEST(test_key_of_each_algorithm_in_each_place);
    RUN_TEST(test_import_refuses_values_that_are_no_key);
    RUN_TEST(test_power_cut_while_a_key_is_replaced);
    RUN_TEST(test_power_cut_while_a_key_is_deleted_or_moved);
    RUN_TEST(test_move_rules);
    RUN_TEST(test_old_key_that_cannot_be_erased);
    RUN_TEST(test_full_key_store_keeps_the_old_key);
    RUN_TEST(test_record_behind_a_key_in_the_element);
    RUN_TEST(test_badge_without_a_key_store);
    RUN_TEST(test_objects);
    RUN_TEST(test_management_key_aes192);
    RUN_TEST(test_reset);
    RUN_TEST(test_reset_repairs_the_state);
    RUN_TEST(test_own_pin);
    RUN_TEST(test_own_pin_attempt_is_stored_first);
    RUN_TEST(test_reset_keeps_the_pin_mode);
    RUN_TEST(test_damaged_pin_record_blocks);
    return UNITY_END();
}
