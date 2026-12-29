/**
 * \file
 * \brief Host unit test for the password vault store.
 *
 * Compiles components/mod_password/src/PasswordStore.cpp together with the
 * R-Memory slot cache (TropicStorage.cpp) and the firmware slot map against
 * models of NVS and the TROPIC01 R-Memory. Covers the full field lengths of a
 * record, full titles in the list although the slot cache keeps only the
 * first bytes of each title, the full title as identity of an entry, and a
 * record header name that fills its field.
 */

#include <cstdint>
#include <cstring>
#include <map>
#include <string>
#include <vector>

#include "cdc_core/Raii.h"
#include "cdc_hal/ISecureElement.h"
#include "tropic_slot_map.h"

/** \brief ESP_ERR_NVS_NOT_FOUND of ESP-IDF. */
static constexpr esp_err_t kNvsNotFound = 0x1102;

#include "../../../components/cdc_core/src/TropicStorage.cpp"
#undef TAG
#define TAG TAG_PASSWORD_STORE
#include "../../../components/mod_password/src/PasswordStore.cpp"

extern "C" void feedback_report(feedback_service_t, feedback_op_t, feedback_result_t) {}

#include <unity.h>

using cdc::core::TropicStorage;
using cdc::hal::ISecureElement;
using cdc::hal::SeResult;
using cdc::mod_password::PasswordEntry;
using cdc::mod_password::PasswordStore;

static constexpr uint8_t kRecordMagic = 0xCD;

// ---------------------------------------------------------------------------
// NVS model
// ---------------------------------------------------------------------------

static std::map<std::string, std::vector<uint8_t>> s_nvs;

esp_err_t nvs_open(const char*, nvs_open_mode_t, nvs_handle_t* handle) {
    *handle = 1;
    return ESP_OK;
}

void nvs_close(nvs_handle_t) {}

esp_err_t nvs_commit(nvs_handle_t) { return ESP_OK; }

esp_err_t nvs_get_blob(nvs_handle_t, const char* key, void* out, size_t* len) {
    auto it = s_nvs.find(key);
    if (it == s_nvs.end()) return kNvsNotFound;
    if (*len < it->second.size()) return ESP_FAIL;
    std::memcpy(out, it->second.data(), it->second.size());
    *len = it->second.size();
    return ESP_OK;
}

esp_err_t nvs_set_blob(nvs_handle_t, const char* key, const void* in, size_t len) {
    const auto* bytes = static_cast<const uint8_t*>(in);
    s_nvs[key].assign(bytes, bytes + len);
    return ESP_OK;
}

/** \brief NVS always has room here; test_tropic_storage covers a full one. */
esp_err_t cdc::core::nvsCheckRoom(size_t, size_t, const char*) { return ESP_OK; }
esp_err_t nvs_get_used_entry_count(nvs_handle_t, size_t* used) {
    *used = 0;
    return ESP_OK;
}
esp_err_t nvs_erase_all(nvs_handle_t) { return ESP_FAIL; }

esp_err_t nvs_erase_key(nvs_handle_t, const char* key) {
    return s_nvs.erase(key) ? ESP_OK : kNvsNotFound;
}

extern "C" void log_write(log_level_t, const char*, const char*, ...) {}

// ---------------------------------------------------------------------------
// Secure element model: headered R-Memory records
// ---------------------------------------------------------------------------

class ModelSe : public ISecureElement {
public:
    std::map<uint16_t, std::vector<uint8_t>> rmem;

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
    SeResult eccGenerate(uint8_t, cdc::hal::EccCurve) override { return SeResult::NOT_SUPPORTED; }
    SeResult eccImport(uint8_t, const uint8_t*, cdc::hal::EccCurve) override { return SeResult::NOT_SUPPORTED; }
    SeResult eccGetPublicKey(uint8_t, uint8_t*, cdc::hal::EccCurve*) override { return SeResult::NOT_SUPPORTED; }
    SeResult eccDelete(uint8_t) override { return SeResult::NOT_SUPPORTED; }
    bool eccSlotUsed(uint8_t) const override { return false; }
    SeResult ecdsaSign(uint8_t, const uint8_t*, size_t, uint8_t*, size_t*) override { return SeResult::NOT_SUPPORTED; }
    SeResult ecdsaSignDigest(uint8_t, const uint8_t[32], uint8_t*, size_t*) override { return SeResult::NOT_SUPPORTED; }
    SeResult eddsaSign(uint8_t, const uint8_t*, size_t, uint8_t*) override { return SeResult::NOT_SUPPORTED; }
    bool getRandom(uint8_t*, uint16_t) override { return false; }
    bool getRandomStrict(uint8_t*, uint16_t) override { return false; }
    bool getChipId(uint8_t*, uint8_t) override { return false; }
    bool getFwVersion(uint8_t[4], uint8_t[4]) override { return false; }
    bool fwUpdateRecommended() const override { return false; }
    uint16_t getRmemSlotSize() const override { return RMEM_SLOT_SIZE; }

    SeResult rmemRead(uint16_t slot, uint8_t* data, uint16_t maxLen, uint16_t* actual) override {
        auto it = rmem.find(slot);
        if (it == rmem.end()) {
            if (actual) *actual = 0;
            return SeResult::SLOT_EMPTY;
        }
        if (it->second.size() > maxLen) return SeResult::INVALID_PARAM;
        std::memcpy(data, it->second.data(), it->second.size());
        if (actual) *actual = static_cast<uint16_t>(it->second.size());
        return SeResult::OK;
    }

    SeResult rmemWrite(uint16_t slot, const uint8_t* data, uint16_t len) override {
        rmem[slot].assign(data, data + len);
        return SeResult::OK;
    }

    SeResult rmemErase(uint16_t slot) override {
        rmem.erase(slot);
        return SeResult::OK;
    }

    /** \brief Stores the header (name cut to RMEM_NAME_LEN - 1 bytes, as the driver does) and the payload. */
    SeResult rmemWriteWithHeader(uint16_t slot, uint8_t moduleId, const char* name, uint8_t flags,
                                 const uint8_t* payload, uint16_t payloadLen) override {
        RMemHeader header = {};
        if (name) std::strncpy(header.name, name, sizeof(header.name) - 1);
        plant(slot, moduleId, header.name, flags, payload, payloadLen);
        return SeResult::OK;
    }

    SeResult rmemReadWithHeader(uint16_t slot, RMemHeader* headerOut, uint8_t* payloadOut,
                                uint16_t payloadMax, uint16_t* payloadLenOut) override {
        auto it = rmem.find(slot);
        if (it == rmem.end()) return SeResult::SLOT_EMPTY;
        RMemHeader header = {};
        if (it->second.size() < sizeof(header)) return SeResult::ERROR;
        std::memcpy(&header, it->second.data(), sizeof(header));
        if (header.magic != kRecordMagic) return SeResult::ERROR;
        if (payloadOut && header.payloadLen > payloadMax) return SeResult::INVALID_PARAM;
        if (headerOut) *headerOut = header;
        if (payloadLenOut) *payloadLenOut = header.payloadLen;
        if (payloadOut) std::memcpy(payloadOut, it->second.data() + sizeof(header), header.payloadLen);
        return SeResult::OK;
    }

    /** \brief Writes a record with a header name of up to RMEM_NAME_LEN bytes, terminator optional. */
    void plant(uint16_t slot, uint8_t moduleId, const char (&name)[RMEM_NAME_LEN], uint8_t flags,
               const uint8_t* payload, uint16_t payloadLen) {
        RMemHeader header = {};
        header.magic = kRecordMagic;
        header.moduleId = moduleId;
        header.flags = flags;
        header.payloadLen = payloadLen;
        header.slot = slot;
        std::memcpy(header.name, name, sizeof(header.name));
        std::vector<uint8_t> record(sizeof(header) + payloadLen);
        std::memcpy(record.data(), &header, sizeof(header));
        if (payloadLen) std::memcpy(record.data() + sizeof(header), payload, payloadLen);
        rmem[slot] = record;
    }
};

static ModelSe s_se;

namespace cdc::hal {
ISecureElement* getSecureElementInstance() { return &s_se; }
}

// ---------------------------------------------------------------------------
// Helpers
// ---------------------------------------------------------------------------

/** \brief Entry with the given title and password, other fields empty. */
static PasswordEntry makeEntry(const char* title, const char* password) {
    PasswordEntry entry = {};
    std::strncpy(entry.title, title, sizeof(entry.title) - 1);
    std::strncpy(entry.password, password, sizeof(entry.password) - 1);
    entry.totpSlot = PasswordStore::TOTP_SLOT_NONE;
    return entry;
}

/** \brief Fills a field with \p n copies of \p c. */
template <size_t N>
static void fill(char (&field)[N], char c, size_t n) {
    std::memset(field, c, n);
    field[n] = '\0';
}

/** \brief Titles of the list in list order. */
static std::vector<std::string> listedTitles() {
    auto& store = PasswordStore::instance();
    std::vector<PasswordStore::EntryIndex> index(store.capacity());
    uint16_t count = 0;
    TEST_ASSERT_TRUE(store.listEntriesSorted(index.data(), store.capacity(), &count));
    std::vector<std::string> titles;
    for (uint16_t i = 0; i < count; i++) titles.emplace_back(index[i].title);
    return titles;
}

/** \brief Upserts an entry by its title as the backup restore does. */
static bool upsert(const PasswordEntry& entry) {
    auto& store = PasswordStore::instance();
    uint16_t slot = 0;
    if (store.findByTitle(entry.title, &slot)) return store.updateEntry(slot, entry);
    return store.addEntry(entry);
}

void setUp() {
    s_se.rmem.clear();
    TropicStorage& storage = TropicStorage::instance();
    storage.setSecureElement(&s_se);
    TEST_ASSERT_TRUE(storage.init());
    TEST_ASSERT_TRUE(storage.rebuild());

    cdc::core::IModule::SlotRange range = {};
    range.hasRmem = true;
    range.rmemStart = RMEM_SLOT_MOD_PASSWORD_START;
    range.rmemEnd = RMEM_SLOT_MOD_PASSWORD_END;
    range.moduleId = MODULE_ID_MOD_PASSWORD;
    PasswordStore::instance().setSlotRange(range);
}

void tearDown() {}

// ---------------------------------------------------------------------------
// Tests
// ---------------------------------------------------------------------------

/** \brief Every field keeps its full documented length. */
static void test_fields_keep_full_length() {
    auto& store = PasswordStore::instance();
    PasswordEntry entry = {};
    fill(entry.title, 'T', PasswordStore::TITLE_LEN);
    fill(entry.username, 'U', PasswordStore::USERNAME_LEN);
    fill(entry.password, 'P', PasswordStore::PASSWORD_LEN);
    fill(entry.url, 'L', PasswordStore::URL_LEN);
    fill(entry.notes, 'N', PasswordStore::NOTES_LEN);
    entry.totpSlot = 7;
    TEST_ASSERT_TRUE(store.addEntry(entry));

    PasswordEntry back = {};
    TEST_ASSERT_TRUE(store.readEntry(0, &back));
    TEST_ASSERT_EQUAL_STRING(entry.title, back.title);
    TEST_ASSERT_EQUAL_STRING(entry.username, back.username);
    TEST_ASSERT_EQUAL_STRING(entry.password, back.password);
    TEST_ASSERT_EQUAL_STRING(entry.url, back.url);
    TEST_ASSERT_EQUAL_STRING(entry.notes, back.notes);
    TEST_ASSERT_EQUAL_UINT8(7, back.totpSlot);
}

/** \brief The list shows full titles, also where they share the first cached bytes. */
static void test_list_shows_full_titles() {
    auto& store = PasswordStore::instance();
    TEST_ASSERT_TRUE(store.addEntry(makeEntry("my.long.host.name-B", "b")));
    TEST_ASSERT_TRUE(store.addEntry(makeEntry("my.long.host.name-A", "a")));
    TEST_ASSERT_TRUE(store.addEntry(makeEntry("short", "s")));

    const auto titles = listedTitles();
    TEST_ASSERT_EQUAL(3, titles.size());
    TEST_ASSERT_EQUAL_STRING("my.long.host.name-A", titles[0].c_str());
    TEST_ASSERT_EQUAL_STRING("my.long.host.name-B", titles[1].c_str());
    TEST_ASSERT_EQUAL_STRING("short", titles[2].c_str());
}

/** \brief A long title identifies its entry: repeated restores replace it. */
static void test_long_title_is_identity() {
    TEST_ASSERT_TRUE(upsert(makeEntry("Example Corp Intranet", "pw-1")));
    TEST_ASSERT_TRUE(upsert(makeEntry("Example Corp Intranet", "pw-2")));
    TEST_ASSERT_TRUE(upsert(makeEntry("Example Corp Intranet", "pw-3")));

    TEST_ASSERT_EQUAL(1, listedTitles().size());
    PasswordEntry back = {};
    uint16_t slot = 0;
    TEST_ASSERT_TRUE(PasswordStore::instance().findByTitle("Example Corp Intranet", &slot));
    TEST_ASSERT_TRUE(PasswordStore::instance().readEntry(slot, &back));
    TEST_ASSERT_EQUAL_STRING("pw-3", back.password);
}

/** \brief Titles that differ only after the cached bytes, or only in case, are different entries. */
static void test_similar_titles_are_distinct() {
    auto& store = PasswordStore::instance();
    TEST_ASSERT_TRUE(store.addEntry(makeEntry("Example Corp Intranet", "a")));
    TEST_ASSERT_TRUE(store.addEntry(makeEntry("GitHub", "b")));

    uint16_t slot = 0;
    TEST_ASSERT_FALSE(store.findByTitle("Example Corp Intranet 2", &slot));
    TEST_ASSERT_FALSE(store.findByTitle("Example Corp Intra", &slot));
    TEST_ASSERT_FALSE(store.findByTitle("github", &slot));
    TEST_ASSERT_TRUE(store.findByTitle("GitHub", &slot));
}

/** \brief An empty payload title falls back to a header name that fills its field. */
static void test_header_name_without_terminator() {
    const char name[ISecureElement::RMEM_NAME_LEN] = {'0', '1', '2', '3', '4', '5', '6', '7',
                                                      '8', '9', 'A', 'B', 'C', 'D', 'E', 'F'};
    const std::vector<uint8_t> payload(PasswordStore::PAYLOAD_MAX, 0);
    s_se.plant(RMEM_SLOT_MOD_PASSWORD_START, MODULE_ID_MOD_PASSWORD, name, 0, payload.data(),
               static_cast<uint16_t>(payload.size()));

    PasswordEntry back = {};
    TEST_ASSERT_TRUE(PasswordStore::instance().readEntry(0, &back));
    TEST_ASSERT_EQUAL_STRING("0123456789ABCDEF", back.title);
}

int main(int, char**) {
    UNITY_BEGIN();
    RUN_TEST(test_fields_keep_full_length);
    RUN_TEST(test_list_shows_full_titles);
    RUN_TEST(test_long_title_is_identity);
    RUN_TEST(test_similar_titles_are_distinct);
    RUN_TEST(test_header_name_without_terminator);
    return UNITY_END();
}
