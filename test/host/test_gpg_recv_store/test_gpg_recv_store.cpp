/**
 * \file
 * \brief Host unit test for the received-key store and the store of
 *        certifications on the own key of mod_gpg.
 *
 * Compiles components/mod_gpg/src/GpgRecvStore.cpp and, in its own
 * translation unit, GpgSelfCertStore.cpp against a model of NVS.
 * Covers dropSignaturesNotBy(): cross-signatures stay while the own SIG key
 * stays, and are cleared once the own key is replaced or deleted. Covers
 * dropCertsNotOn(): certifications other badges made on the own key stay
 * while it stays, and are removed once it is replaced or deleted. Covers the
 * Signature Packet blob of an RSA cross-signature and the record length of a
 * certification.
 */

#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <map>
#include <string>
#include <vector>

#include "nvs.h"

#include "../../../components/mod_gpg/src/GpgRecvStore.cpp"
#include "../../../components/cdc_core/src/NvsSpace.cpp"
#include "mod_gpg/GpgSelfCertStore.h"

#include <unity.h>

using cdc::mod_gpg::GpgRecvStore;
using cdc::mod_gpg::gpg_recv_key_t;
using cdc::mod_gpg::GpgSelfCertStore;
using cdc::mod_gpg::gpg_self_cert_t;

// ---------------------------------------------------------------------------
// NVS model: one namespace of blobs
// ---------------------------------------------------------------------------

static std::map<std::string, std::vector<uint8_t>> s_blobs;

struct nvs_opaque_iterator_t {
    std::map<std::string, std::vector<uint8_t>>::iterator pos;
};

esp_err_t nvs_entry_find(const char*, const char*, nvs_type_t, nvs_iterator_t* out) {
    if (s_blobs.empty()) {
        *out = nullptr;
        return ESP_ERR_NVS_NOT_FOUND;
    }
    *out = new nvs_opaque_iterator_t{s_blobs.begin()};
    return ESP_OK;
}

esp_err_t nvs_entry_next(nvs_iterator_t* it) {
    if (++(*it)->pos == s_blobs.end()) {
        delete *it;
        *it = nullptr;
        return ESP_ERR_NVS_NOT_FOUND;
    }
    return ESP_OK;
}

esp_err_t nvs_entry_info(const nvs_iterator_t it, nvs_entry_info_t* info) {
    std::snprintf(info->key, sizeof(info->key), "%s", it->pos->first.c_str());
    info->type = NVS_TYPE_BLOB;
    return ESP_OK;
}

void nvs_release_iterator(nvs_iterator_t it) { delete it; }

esp_err_t nvs_open(const char*, nvs_open_mode_t, nvs_handle_t* handle) {
    *handle = 1;
    return ESP_OK;
}

void nvs_close(nvs_handle_t) {}

esp_err_t nvs_commit(nvs_handle_t) { return ESP_OK; }

esp_err_t nvs_get_blob(nvs_handle_t, const char* key, void* out, size_t* len) {
    auto it = s_blobs.find(key);
    if (it == s_blobs.end()) return ESP_ERR_NVS_NOT_FOUND;
    if (out) {
        if (*len < it->second.size()) return ESP_FAIL;
        std::memcpy(out, it->second.data(), it->second.size());
    }
    *len = it->second.size();
    return ESP_OK;
}

esp_err_t nvs_set_blob(nvs_handle_t, const char* key, const void* value, size_t len) {
    const auto* bytes = static_cast<const uint8_t*>(value);
    s_blobs[key] = std::vector<uint8_t>(bytes, bytes + len);
    return ESP_OK;
}

/** \brief Free entries nvs_get_stats() reports. */
static constexpr size_t kPlenty = 8000;
static size_t s_available = kPlenty;
esp_err_t nvs_get_stats(const char*, nvs_stats_t* stats) {
    *stats = {};
    stats->available_entries = s_available;
    return ESP_OK;
}
esp_err_t nvs_set_str(nvs_handle_t, const char*, const char*) { return ESP_FAIL; }
esp_err_t nvs_get_str(nvs_handle_t, const char*, char*, size_t*) { return ESP_FAIL; }

esp_err_t nvs_erase_key(nvs_handle_t, const char* key) {
    return s_blobs.erase(key) ? ESP_OK : ESP_ERR_NVS_NOT_FOUND;
}

void* heap_caps_malloc(size_t size, uint32_t) { return std::malloc(size); }
void heap_caps_free(void* ptr) { std::free(ptr); }

extern "C" void log_write(log_level_t, const char*, const char*, ...) {}
/** \brief Results of the reported deletions. */
static std::vector<feedback_result_t> s_deleteReports;
extern "C" void feedback_report(feedback_service_t, feedback_op_t op, feedback_result_t result) {
    if (op == FEEDBACK_OP_KEY_DELETE) s_deleteReports.push_back(result);
}

// ---------------------------------------------------------------------------
// Helpers
// ---------------------------------------------------------------------------

static constexpr uint8_t kOwnOld = 0xA1;
static constexpr uint8_t kOwnNew = 0xB2;
static constexpr uint32_t kSignedAt = 1765700000;

/** \brief Fingerprint of 20 equal bytes. */
static std::vector<uint8_t> fp(uint8_t b) { return std::vector<uint8_t>(20, b); }

/** \brief Stores a received key with fingerprint byte \p b, cross-signed if \p sign. */
static void addKey(uint8_t b, bool sign) {
    gpg_recv_key_t key = {};
    std::memset(key.fingerprint_v4, b, sizeof(key.fingerprint_v4));
    std::snprintf(key.user_id, sizeof(key.user_id), "Peer %02X", b);
    TEST_ASSERT_TRUE(GpgRecvStore::instance().addKey(key));
    if (!sign) return;
    const uint8_t sig[64] = {0x5A};
    TEST_ASSERT_TRUE(GpgRecvStore::instance().setSignature(key, sig, sizeof(sig), kSignedAt,
                                                           cdc::mod_gpg::kGpgRecvFlagVerified));
}

/** \brief Cross-signature state of the key with fingerprint byte \p b. */
static gpg_recv_key_t keyOf(uint8_t b) {
    gpg_recv_key_t key = {};
    TEST_ASSERT_TRUE(GpgRecvStore::instance().findKey(fp(b).data(), &key));
    return key;
}

void setUp() {
    s_blobs.clear();
    s_available = kPlenty;
}

void tearDown() {}

// ---------------------------------------------------------------------------
// Tests
// ---------------------------------------------------------------------------

/** \brief The signatures of the own key stay, also on the first check. */
static void test_signatures_of_own_key_stay() {
    addKey(0x01, true);
    TEST_ASSERT_TRUE(GpgRecvStore::instance().dropSignaturesNotBy(fp(kOwnOld).data()));
    TEST_ASSERT_TRUE(GpgRecvStore::instance().dropSignaturesNotBy(fp(kOwnOld).data()));
    const gpg_recv_key_t key = keyOf(0x01);
    TEST_ASSERT_EQUAL_UINT8(64, key.sig_len);
    TEST_ASSERT_EQUAL_UINT32(kSignedAt, key.sig_created_at);
}

/** \brief A replaced own key clears every signature; the new key's ones stay later. */
static void test_replaced_own_key_clears_signatures() {
    addKey(0x01, true);
    addKey(0x02, false);
    TEST_ASSERT_TRUE(GpgRecvStore::instance().dropSignaturesNotBy(fp(kOwnOld).data()));
    addKey(0x03, true);

    TEST_ASSERT_TRUE(GpgRecvStore::instance().dropSignaturesNotBy(fp(kOwnNew).data()));
    for (uint8_t b : {0x01, 0x02, 0x03}) {
        const gpg_recv_key_t key = keyOf(b);
        TEST_ASSERT_EQUAL_UINT8(0, key.sig_len);
        TEST_ASSERT_EQUAL_UINT32(0, key.sig_created_at);
        TEST_ASSERT_EQUAL_UINT8(0, key.flags);
        TEST_ASSERT_EACH_EQUAL_UINT8(0, key.my_signature, sizeof(key.my_signature));
    }

    addKey(0x02, true);
    TEST_ASSERT_TRUE(GpgRecvStore::instance().dropSignaturesNotBy(fp(kOwnNew).data()));
    TEST_ASSERT_EQUAL_UINT8(64, keyOf(0x02).sig_len);
}

/** \brief A deleted own key clears every signature. */
static void test_deleted_own_key_clears_signatures() {
    addKey(0x01, true);
    TEST_ASSERT_TRUE(GpgRecvStore::instance().dropSignaturesNotBy(fp(kOwnOld).data()));
    TEST_ASSERT_TRUE(GpgRecvStore::instance().dropSignaturesNotBy(nullptr));
    TEST_ASSERT_EQUAL_UINT8(0, keyOf(0x01).sig_len);
    TEST_ASSERT_EQUAL(1u, GpgRecvStore::instance().count());
}

/** \brief A cross-signed entry stays as it is for a new copy of its key, which
 *         counts as stored; a cleared entry takes the copy. */
static void test_cleared_entry_takes_new_copy() {
    addKey(0x01, true);
    TEST_ASSERT_TRUE(GpgRecvStore::instance().dropSignaturesNotBy(fp(kOwnOld).data()));
    gpg_recv_key_t copy = {};
    std::memset(copy.fingerprint_v4, 0x01, sizeof(copy.fingerprint_v4));
    TEST_ASSERT_TRUE(GpgRecvStore::instance().addKey(copy));
    TEST_ASSERT_EQUAL_UINT8(64, keyOf(0x01).sig_len);
    TEST_ASSERT_EQUAL_STRING("Peer 01", keyOf(0x01).user_id);
    TEST_ASSERT_TRUE(GpgRecvStore::instance().dropSignaturesNotBy(fp(kOwnNew).data()));
    copy.received_at = kSignedAt;
    TEST_ASSERT_TRUE(GpgRecvStore::instance().addKey(copy));
    TEST_ASSERT_EQUAL_STRING("", keyOf(0x01).user_id);
    // The list position a user checked stays: the first receive time counts.
    TEST_ASSERT_EQUAL_UINT32(0, keyOf(0x01).received_at);
}

/** \brief Stores a certification by the issuer with fingerprint byte \p b. */
static void addCert(uint8_t b) {
    gpg_self_cert_t cert = {};
    std::memset(cert.issuer_fp_v4, b, sizeof(cert.issuer_fp_v4));
    cert.sig_pkt_len = 1;
    TEST_ASSERT_TRUE(GpgSelfCertStore::instance().addCert(cert));
}

/** \brief Certifications on the own key stay; a replaced or deleted own key removes them. */
static void test_certs_on_replaced_own_key_go() {
    auto& store = GpgSelfCertStore::instance();
    TEST_ASSERT_TRUE(store.dropCertsNotOn(fp(kOwnOld).data()));
    addCert(0x11);
    addCert(0x12);
    TEST_ASSERT_TRUE(store.dropCertsNotOn(fp(kOwnOld).data()));
    TEST_ASSERT_EQUAL(2u, store.count());

    TEST_ASSERT_TRUE(store.dropCertsNotOn(fp(kOwnNew).data()));
    TEST_ASSERT_EQUAL(0u, store.count());
    addCert(0x13);
    TEST_ASSERT_TRUE(store.dropCertsNotOn(fp(kOwnNew).data()));
    TEST_ASSERT_EQUAL(1u, store.count());

    TEST_ASSERT_TRUE(store.dropCertsNotOn(nullptr));
    TEST_ASSERT_EQUAL(0u, store.count());
}

/** \brief The packet of an RSA cross-signature lives and goes with its entry. */
static void test_rsa_signature_packet() {
    auto& store = GpgRecvStore::instance();
    std::vector<uint8_t> packet(cdc::mod_gpg::kGpgSelfCertSigMax, 0x5A);
    std::vector<uint8_t> out(packet.size());
    TEST_ASSERT_TRUE(store.dropSignaturesNotBy(fp(kOwnOld).data()));
    addKey(0x01, true);
    addKey(0x02, false);
    addKey(0x03, false);
    TEST_ASSERT_EQUAL(0u, store.loadSignaturePacket(fp(0x01).data(), out.data(), out.size()));
    for (uint8_t b : {0x02, 0x03}) {
        TEST_ASSERT_TRUE(store.setSignature(keyOf(b), packet.data(), packet.size(), kSignedAt, 0));
        TEST_ASSERT_EQUAL_UINT8(cdc::mod_gpg::kGpgRecvSigPacket, keyOf(b).sig_len);
        TEST_ASSERT_EQUAL(packet.size(), store.loadSignaturePacket(fp(b).data(), out.data(), out.size()));
        TEST_ASSERT_EQUAL_MEMORY(packet.data(), out.data(), packet.size());
    }
    TEST_ASSERT_EQUAL(0u, store.loadSignaturePacket(fp(0x02).data(), out.data(), out.size() - 1));
    TEST_ASSERT_EQUAL(3u, store.count());
    TEST_ASSERT_EQUAL(6u, s_blobs.size());  // 3 entries, 2 packets, the signer

    TEST_ASSERT_TRUE(store.deleteKey(fp(0x02).data()));
    TEST_ASSERT_EQUAL(4u, s_blobs.size());
    TEST_ASSERT_TRUE(store.dropSignaturesNotBy(fp(kOwnNew).data()));
    TEST_ASSERT_EQUAL(3u, s_blobs.size());
    TEST_ASSERT_EQUAL_UINT8(0, keyOf(0x03).sig_len);
}

/** \brief Deleting an entry erases a packet it does not refer to and needs none to be there. */
static void test_delete_without_matching_packet() {
    auto& store = GpgRecvStore::instance();
    addKey(0x01, false);
    s_blobs["sg_0"] = std::vector<uint8_t>(338, 0x5A);
    TEST_ASSERT_TRUE(store.deleteKey(fp(0x01).data()));
    TEST_ASSERT_EQUAL(0u, s_blobs.size());

    addKey(0x02, false);
    const std::vector<uint8_t> packet(338, 0x5A);
    TEST_ASSERT_TRUE(store.setSignature(keyOf(0x02), packet.data(), packet.size(), kSignedAt, 0));
    s_blobs.erase("sg_0");
    s_deleteReports.clear();
    TEST_ASSERT_TRUE(store.deleteKey(fp(0x02).data()));
    TEST_ASSERT_EQUAL(1u, s_deleteReports.size());
    TEST_ASSERT_EQUAL(FEEDBACK_OK, s_deleteReports[0]);
    TEST_ASSERT_EQUAL(0u, s_blobs.size());
}

/** \brief A replaced own key erases every packet, with a signed, an unsigned and no entry in its slot. */
static void test_replaced_own_key_erases_stray_packets() {
    auto& store = GpgRecvStore::instance();
    const std::vector<uint8_t> packet(338, 0x5A);
    TEST_ASSERT_TRUE(store.dropSignaturesNotBy(fp(kOwnOld).data()));
    addKey(0x01, false);
    addKey(0x02, false);
    TEST_ASSERT_TRUE(store.setSignature(keyOf(0x02), packet.data(), packet.size(), kSignedAt, 0));
    s_blobs.erase("sg_1");
    s_blobs["sg_0"] = packet;
    s_blobs["sg_7"] = packet;
    TEST_ASSERT_TRUE(store.dropSignaturesNotBy(fp(kOwnNew).data()));
    TEST_ASSERT_EQUAL(3u, s_blobs.size());  // 2 entries, the signer
    TEST_ASSERT_EQUAL_UINT8(0, keyOf(0x02).sig_len);
}

/** \brief A certification takes only the space of its packet; a longer record is read too. */
static void test_cert_record_length() {
    auto& store = GpgSelfCertStore::instance();
    static constexpr size_t kHeader = offsetof(gpg_self_cert_t, sig_pkt);
    gpg_self_cert_t cert = {};
    cert.sig_pkt_len = cdc::mod_gpg::kGpgSelfCertSigMax;
    std::memset(cert.sig_pkt, 0x5A, sizeof(cert.sig_pkt));
    TEST_ASSERT_TRUE(store.addCert(cert));
    gpg_self_cert_t out = {};
    TEST_ASSERT_TRUE(store.getCert(0, &out));
    TEST_ASSERT_EQUAL_MEMORY(&cert, &out, sizeof(cert));

    cert.sig_pkt_len = 98;
    TEST_ASSERT_TRUE(store.addCert(cert));
    TEST_ASSERT_EQUAL(kHeader + 98, s_blobs["ct_0"].size());
    s_blobs["ct_0"].resize(kHeader + 160);
    TEST_ASSERT_TRUE(store.getCert(0, &out));
    TEST_ASSERT_EQUAL(98, out.sig_pkt_len);
    s_blobs["ct_0"].resize(kHeader + 97);
    TEST_ASSERT_FALSE(store.getCert(0, &out));
}

/** \brief A full NVS takes no key, signature packet or certification; changes
 *         that keep the size of an entry still work. */
static void test_full_storage() {
    addKey(0x01, true);
    addKey(0x02, false);
    TEST_ASSERT_TRUE(GpgRecvStore::instance().dropSignaturesNotBy(fp(kOwnOld).data()));
    const size_t blobs = s_blobs.size();
    s_available = cdc::core::NVS_FIRMWARE_RESERVE_ENTRIES;
    const std::vector<uint8_t> packet(300, 0x5A);
    TEST_ASSERT_FALSE(GpgRecvStore::instance().setSignature(keyOf(0x02), packet.data(), packet.size(), kSignedAt, 0));
    gpg_recv_key_t key = {};
    std::memset(key.fingerprint_v4, 0x03, sizeof(key.fingerprint_v4));
    TEST_ASSERT_FALSE(GpgRecvStore::instance().addKey(key));
    gpg_self_cert_t cert = {};
    cert.sig_pkt_len = 1;
    TEST_ASSERT_FALSE(GpgSelfCertStore::instance().addCert(cert));
    TEST_ASSERT_EQUAL_size_t(blobs, s_blobs.size());

    TEST_ASSERT_TRUE(GpgRecvStore::instance().dropSignaturesNotBy(fp(kOwnNew).data()));
    TEST_ASSERT_EQUAL_UINT8(0, keyOf(0x01).sig_len);
}

int main(int, char**) {
    UNITY_BEGIN();
    RUN_TEST(test_signatures_of_own_key_stay);
    RUN_TEST(test_replaced_own_key_clears_signatures);
    RUN_TEST(test_deleted_own_key_clears_signatures);
    RUN_TEST(test_cleared_entry_takes_new_copy);
    RUN_TEST(test_certs_on_replaced_own_key_go);
    RUN_TEST(test_rsa_signature_packet);
    RUN_TEST(test_delete_without_matching_packet);
    RUN_TEST(test_replaced_own_key_erases_stray_packets);
    RUN_TEST(test_cert_record_length);
    RUN_TEST(test_full_storage);
    return UNITY_END();
}
