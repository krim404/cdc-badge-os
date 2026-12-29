/**
 * \file
 * \brief Host unit test for the vCard store.
 *
 * Compiles components/mod_vcard/src/vcard_store.cpp against a model of NVS.
 * Covers the acceptance of exactly one vCard 4.0 object read within its
 * length, the 768-byte limit across a reboot, duplicate detection on the
 * stored form, two tasks adding cards at the same time, and the RFC 6350
 * text rules of the parser and of the generator, which keeps the lines an
 * edit does not touch, and the rejection of control characters.
 */

#include <atomic>
#include <cstdint>
#include <cstring>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include "nvs.h"
#include "cdc_hal/IRtc.h"

#include "../../../components/mod_vcard/src/vcard_store.cpp"
#include "../../../components/cdc_core/src/NvsSpace.cpp"

extern "C" void feedback_report(feedback_service_t, feedback_op_t, feedback_result_t) {}

#include <unity.h>

// ---------------------------------------------------------------------------
// NVS model: one namespace, every call atomic as in ESP-IDF
// ---------------------------------------------------------------------------

struct NvsModel {
    std::mutex lock;
    std::map<std::string, std::string> strings;
    std::map<std::string, uint32_t> u32s;
};

static NvsModel s_nvs;

esp_err_t nvs_open(const char*, nvs_open_mode_t, nvs_handle_t* handle) {
    *handle = 1;
    return ESP_OK;
}

void nvs_close(nvs_handle_t) {}

esp_err_t nvs_commit(nvs_handle_t) { return ESP_OK; }

esp_err_t nvs_get_str(nvs_handle_t, const char* key, char* out, size_t* len) {
    std::lock_guard<std::mutex> guard(s_nvs.lock);
    auto it = s_nvs.strings.find(key);
    if (it == s_nvs.strings.end()) return ESP_ERR_NVS_NOT_FOUND;
    const size_t need = it->second.size() + 1;
    if (out) {
        if (*len < need) return ESP_FAIL;
        std::memcpy(out, it->second.c_str(), need);
    }
    *len = need;
    return ESP_OK;
}

esp_err_t nvs_set_str(nvs_handle_t, const char* key, const char* value) {
    std::lock_guard<std::mutex> guard(s_nvs.lock);
    s_nvs.strings[key] = value;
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
esp_err_t nvs_set_blob(nvs_handle_t, const char*, const void*, size_t) { return ESP_FAIL; }
esp_err_t nvs_get_blob(nvs_handle_t, const char*, void*, size_t*) { return ESP_FAIL; }

esp_err_t nvs_get_u32(nvs_handle_t, const char* key, uint32_t* value) {
    std::lock_guard<std::mutex> guard(s_nvs.lock);
    auto it = s_nvs.u32s.find(key);
    if (it == s_nvs.u32s.end()) return ESP_ERR_NVS_NOT_FOUND;
    *value = it->second;
    return ESP_OK;
}

esp_err_t nvs_set_u32(nvs_handle_t, const char* key, uint32_t value) {
    std::lock_guard<std::mutex> guard(s_nvs.lock);
    s_nvs.u32s[key] = value;
    return ESP_OK;
}

esp_err_t nvs_erase_key(nvs_handle_t, const char* key) {
    std::lock_guard<std::mutex> guard(s_nvs.lock);
    const size_t erased = s_nvs.strings.erase(key) + s_nvs.u32s.erase(key);
    return erased ? ESP_OK : ESP_ERR_NVS_NOT_FOUND;
}

extern "C" void log_write(log_level_t, const char*, const char*, ...) {}

/** \brief The clock is never set in this test. */
cdc::hal::IRtc* cdc::hal::getRtcInstance() { return nullptr; }

// ---------------------------------------------------------------------------
// Helpers
// ---------------------------------------------------------------------------

/** \brief Drops the RAM state of the store, NVS stays. */
static void reboot() {
    g_cards_loaded = false;
    g_own_loaded = false;
}

/** \brief Adds a card given as a C string. */
static bool add(const std::string& card) {
    char err[64] = {};
    return vcard_store_add(card.data(), card.size(), err, sizeof(err));
}

/** \brief A card with the given formatted name. */
static std::string card(const std::string& name) {
    return "BEGIN:VCARD\r\nVERSION:4.0\r\nFN:" + name + "\r\nEND:VCARD\r\n";
}

/** \brief A card of exactly \p size bytes, padded in its NOTE. */
static std::string cardOfSize(size_t size, bool finalLineEnd) {
    const std::string head = "BEGIN:VCARD\nVERSION:4.0\nFN:Max\nNOTE:";
    const std::string tail = finalLineEnd ? "\nEND:VCARD\n" : "\nEND:VCARD";
    return head + std::string(size - head.size() - tail.size(), 'n') + tail;
}

void setUp() {
    {
        std::lock_guard<std::mutex> guard(s_nvs.lock);
        s_nvs.strings.clear();
        s_nvs.u32s.clear();
    }
    s_available = kPlenty;
    reboot();
}

void tearDown() {}

// ---------------------------------------------------------------------------
// Tests
// ---------------------------------------------------------------------------

/** \brief Only exactly one vCard 4.0 object is accepted. */
static void test_accepts_exactly_one_object() {
    TEST_ASSERT_TRUE(add(card("Ada")));
    TEST_ASSERT_TRUE(add("begin:vcard\nversion:4.0\nFN:Lower\nend:vcard"));

    const char* rejected[] = {
        "https://evil.example/#BEGIN:VCARDVERSION:4.0END:VCARD",
        "x\nBEGIN:VCARD\nVERSION:4.0\nFN:A\nEND:VCARD\n",
        "BEGIN:VCARD\nFN:A\nVERSION:4.0\nEND:VCARD\n",
        "BEGIN:VCARD\nVERSION:3.0\nNOTE:VERSION:4.0\nEND:VCARD\n",
        "BEGIN:VCARD\nVERSION:4.0\nNOTE:END:VCARD\n",
        "BEGIN:VCARD\nVERSION:4.0\nFN:A\nEND:VCARD\nBEGIN:VCARD\nVERSION:4.0\nFN:B\nEND:VCARD\n",
        "BEGIN:VCARD\nVERSION:4.0\nBEGIN:VCARD\nEND:VCARD\n",
        "BEGIN:VCARD\nVERSION:4.0\nFN:A\nEND:VCARD\ntrailing\n",
    };
    for (const char* text : rejected) {
        TEST_ASSERT_FALSE_MESSAGE(add(text), text);
    }
    TEST_ASSERT_EQUAL_UINT16(2, vcard_store_count());
}

/** \brief Validation reads only the given length: no terminator needed, nothing behind it counts. */
static void test_reads_only_given_length() {
    const std::string text = card("Grace");
    std::unique_ptr<char[]> exact(new char[text.size()]);
    std::memcpy(exact.get(), text.data(), text.size());
    char err[64] = {};
    TEST_ASSERT_TRUE(vcard_store_set_own(exact.get(), text.size(), err, sizeof(err)));

    const std::string cut = text.substr(0, text.find("END:VCARD"));
    TEST_ASSERT_FALSE(vcard_store_add(text.data(), cut.size(), err, sizeof(err)));
    TEST_ASSERT_EQUAL_STRING("Missing END:VCARD", err);
}

/** \brief A card of the maximum size stays complete and readable after a reboot. */
static void test_max_size_card_survives_reboot() {
    const std::string withEnd = cardOfSize(VCARD_MAX_LEN, true);
    const std::string withoutEnd = cardOfSize(VCARD_MAX_LEN, false);
    TEST_ASSERT_EQUAL(VCARD_MAX_LEN, withEnd.size());
    TEST_ASSERT_TRUE(add(withEnd));
    TEST_ASSERT_TRUE(add(withoutEnd));
    TEST_ASSERT_FALSE(add(cardOfSize(VCARD_MAX_LEN + 1, true)));

    reboot();
    TEST_ASSERT_EQUAL_UINT16(2, vcard_store_count());
    uint16_t slots[VCARD_MAX_CARDS];
    TEST_ASSERT_EQUAL_UINT16(2, vcard_store_get_sorted(slots, VCARD_MAX_CARDS));
    for (uint16_t i = 0; i < 2; i++) {
        char stored[VCARD_MAX_LEN + 1];
        const size_t len = vcard_store_get(slots[i], stored, sizeof(stored));
        TEST_ASSERT_TRUE(len > 0);
        char err[64] = {};
        TEST_ASSERT_TRUE_MESSAGE(vcard_validate(stored, len, err, sizeof(err)), err);
    }
}

/** \brief The same card sent again is a duplicate, also with empty fields and no final line end. */
static void test_duplicate_of_stored_form() {
    const std::string text = "BEGIN:VCARD\nVERSION:4.0\nFN:Bob\nNOTE:\nEND:VCARD";
    TEST_ASSERT_TRUE(add(text));
    char err[64] = {};
    TEST_ASSERT_FALSE(vcard_store_add(text.data(), text.size(), err, sizeof(err)));
    TEST_ASSERT_EQUAL_STRING("Duplicate vCard", err);
    TEST_ASSERT_TRUE(vcard_store_contains(text.data(), text.size()));
    TEST_ASSERT_EQUAL_UINT16(1, vcard_store_count());
    TEST_ASSERT_EQUAL_UINT32(0, vcard_store_get_added_at(0));
}

/** \brief Two tasks adding at the same time lose no card and keep the count right. */
static void test_two_tasks_add_concurrently() {
    constexpr int kPerTask = VCARD_MAX_CARDS / 2;
    std::atomic<int> failed{0};
    auto worker = [&failed](char prefix) {
        for (int i = 0; i < kPerTask; i++) {
            if (!add(card(std::string(1, prefix) + std::to_string(i)))) failed++;
        }
    };
    std::thread a(worker, 'a');
    std::thread b(worker, 'b');
    a.join();
    b.join();

    TEST_ASSERT_EQUAL(0, failed.load());
    TEST_ASSERT_EQUAL_UINT16(VCARD_MAX_CARDS, vcard_store_count());
    reboot();
    TEST_ASSERT_EQUAL_UINT16(VCARD_MAX_CARDS, vcard_store_count());
    TEST_ASSERT_FALSE(add(card("one too many")));
}

/** \brief Parsing unfolds lines, unescapes TEXT, ignores groups and reads quoted TYPE lists. */
static void test_parse_rfc6350_text() {
    const char* raw =
        "BEGIN:VCARD\r\n"
        "VERSION:4.0\r\n"
        "FN:Grace\r\n  Brewster\r\n"
        "ORG:Navy\\, Dept\\; of\r\n"
        "NOTE:line one\\nline two\r\n"
        "item1.TEL;TYPE=\"voice,cell\":+49 1\r\n"
        "IMPP:signal:+49 2\r\n"
        "END:VCARD\r\n";
    vcard_data_t d = {};
    TEST_ASSERT_TRUE(vcard_parse_to_struct(raw, &d));
    TEST_ASSERT_EQUAL_STRING("Grace Brewster", d.formatted_name);
    TEST_ASSERT_EQUAL_STRING("Navy, Dept; of", d.organization);
    TEST_ASSERT_EQUAL_STRING("line one\nline two", d.note);
    TEST_ASSERT_EQUAL_STRING("+49 1", d.tel_cell);
    TEST_ASSERT_EQUAL_STRING("+49 2", d.impp_signal);
}

/** \brief List label and detail view come from one parser: FN wins over N. */
static void test_one_parser_for_label_and_detail() {
    TEST_ASSERT_TRUE(add("BEGIN:VCARD\nVERSION:4.0\nN:Chef;Dein;;;\nFN:Mallory\nEND:VCARD\n"));
    char label[64] = {};
    TEST_ASSERT_TRUE(vcard_store_get_display(0, label, sizeof(label)));
    TEST_ASSERT_EQUAL_STRING("Mallory", label);
}

/**
 * \brief Generated text escapes TEXT, ends lines in CRLF, folds at 75 octets and always has FN;
 *        the empty card has no empty field besides FN.
 */
static void test_generate_rfc6350_text() {
    vcard_data_t d = {};
    std::strcpy(d.family_name, "Doe;Smith");
    std::strcpy(d.note, "\xC3\xA4\xC3\xB6\xC3\xBC long note with, commas and a backslash \\ that needs folding twice over");
    char out[VCARD_MAX_LEN + 1];
    const size_t len = vcard_generate_from_struct(&d, nullptr, out, sizeof(out));
    TEST_ASSERT_TRUE(len > 0);
    TEST_ASSERT_NOT_NULL(std::strstr(out, "N:Doe\\;Smith;;;;\r\n"));
    TEST_ASSERT_NOT_NULL(std::strstr(out, "FN:Doe\\;Smith\r\n"));

    for (const char* line = out; *line;) {
        const char* crlf = std::strstr(line, "\r\n");
        TEST_ASSERT_NOT_NULL(crlf);
        TEST_ASSERT_TRUE(crlf - line <= 75);
        TEST_ASSERT_FALSE(cdc::core::isUtf8Continuation(crlf[2]) || cdc::core::isUtf8Continuation(crlf[3]));
        line = crlf + 2;
    }

    vcard_data_t back = {};
    TEST_ASSERT_TRUE(vcard_parse_to_struct(out, &back));
    TEST_ASSERT_EQUAL_STRING(d.note, back.note);
    TEST_ASSERT_EQUAL_STRING(d.family_name, back.family_name);

    vcard_data_t empty = {};
    TEST_ASSERT_TRUE(vcard_generate_from_struct(&empty, nullptr, out, sizeof(out)) > 0);
    TEST_ASSERT_EQUAL_STRING("BEGIN:VCARD\r\nVERSION:4.0\r\nFN:\r\nEND:VCARD\r\n", out);
    TEST_ASSERT_TRUE(add(out));
}

/** \brief Editing replaces only the edited values and keeps every other line. */
static void test_edit_keeps_unknown_lines() {
    const char* original =
        "BEGIN:VCARD\r\n"
        "VERSION:4.0\r\n"
        "N:Hopper;Grace;Brewster;Rear Adm.;\r\n"
        "FN:Grace Hopper\r\n"
        "ADR;TYPE=work:;;1 Navy Way;Arlington;;;USA\r\n"
        "TEL:+1 555\r\n"
        "item2.TEL;TYPE=cell:+1 556\r\n"
        "EMAIL;TYPE=work:grace@example.org\r\n"
        "EMAIL:second@example.org\r\n"
        "BDAY:19061209\r\n"
        "END:VCARD\r\n";
    vcard_data_t d = {};
    TEST_ASSERT_TRUE(vcard_parse_to_struct(original, &d));
    std::strcpy(d.given_name, "Amazing Grace");
    std::strcpy(d.email, "new@example.org");
    d.tel_cell[0] = '\0';
    char out[VCARD_MAX_LEN + 1];
    TEST_ASSERT_TRUE(vcard_generate_from_struct(&d, original, out, sizeof(out)) > 0);

    TEST_ASSERT_NOT_NULL(std::strstr(out, "N:Hopper;Amazing Grace;Brewster;Rear Adm.;\r\n"));
    TEST_ASSERT_NOT_NULL(std::strstr(out, "ADR;TYPE=work:;;1 Navy Way;Arlington;;;USA\r\n"));
    TEST_ASSERT_NOT_NULL(std::strstr(out, "TEL:+1 555\r\n"));
    TEST_ASSERT_NULL(std::strstr(out, "+1 556"));
    TEST_ASSERT_NOT_NULL(std::strstr(out, "EMAIL;TYPE=work:new@example.org\r\n"));
    TEST_ASSERT_NOT_NULL(std::strstr(out, "EMAIL:second@example.org\r\n"));
    TEST_ASSERT_NOT_NULL(std::strstr(out, "BDAY:19061209\r\n"));
    TEST_ASSERT_TRUE(add(out));
}

/** \brief Control characters and invalid UTF-8 are rejected; tab and non-ASCII text are kept. */
static void test_rejects_control_characters() {
    char err[64] = {};
    const std::string esc = card("Bob\x1b[2J\x1b[1;1H");
    TEST_ASSERT_FALSE(vcard_store_add(esc.data(), esc.size(), err, sizeof(err)));
    TEST_ASSERT_EQUAL_STRING("vCard has control characters or invalid UTF-8", err);
    TEST_ASSERT_FALSE(add(card("C1 \xC2\x9B")));
    TEST_ASSERT_FALSE(add(card("bad \xFF\xFE")));
    TEST_ASSERT_FALSE(add(card("cut \xC3")));
    TEST_ASSERT_TRUE(add(card("J\xC3\xBCrgen\tM\xC3\xBCller")));
    TEST_ASSERT_EQUAL_UINT16(1, vcard_store_count());
}

/** \brief An own card with only an empty FN clears the own card instead of being stored. */
static void test_empty_own_card_clears() {
    const std::string empty = "BEGIN:VCARD\r\nVERSION:4.0\r\nFN:\r\nEND:VCARD\r\n";
    char err[64] = {};
    TEST_ASSERT_TRUE(vcard_store_set_own(empty.data(), empty.size(), err, sizeof(err)));
    TEST_ASSERT_FALSE(vcard_store_has_own());

    const std::string full = card("Ada");
    TEST_ASSERT_TRUE(vcard_store_set_own(full.data(), full.size(), err, sizeof(err)));
    TEST_ASSERT_TRUE(vcard_store_has_own());
    TEST_ASSERT_TRUE(vcard_store_set_own(empty.data(), empty.size(), err, sizeof(err)));
    TEST_ASSERT_FALSE(vcard_store_has_own());
    reboot();
    TEST_ASSERT_FALSE(vcard_store_has_own());
}

/** \brief A full NVS refuses new and longer cards with its reason; an edit of the same size and a deletion work. */
static void test_full_storage() {
    TEST_ASSERT_TRUE(add(card("Ada")));
    s_available = cdc::core::NVS_FIRMWARE_RESERVE_ENTRIES;
    const std::string bob = card("Bob");
    char err[64] = {};
    TEST_ASSERT_FALSE(vcard_store_add(bob.data(), bob.size(), err, sizeof(err)));
    TEST_ASSERT_EQUAL_STRING("Storage full", err);
    const std::string longer = card(std::string(200, 'x'));
    TEST_ASSERT_FALSE(vcard_store_update(0, longer.data(), longer.size(), err, sizeof(err)));
    TEST_ASSERT_EQUAL_STRING("Storage full", err);
    TEST_ASSERT_TRUE(vcard_store_update(0, bob.data(), bob.size(), err, sizeof(err)));
    TEST_ASSERT_FALSE(vcard_store_set_own(bob.data(), bob.size(), err, sizeof(err)));
    TEST_ASSERT_EQUAL_STRING("Storage full", err);
    reboot();
    TEST_ASSERT_EQUAL_UINT16(1, vcard_store_count());
    TEST_ASSERT_FALSE(vcard_store_has_own());
    TEST_ASSERT_TRUE(vcard_store_delete(0));
}

int main(int, char**) {
    UNITY_BEGIN();
    RUN_TEST(test_accepts_exactly_one_object);
    RUN_TEST(test_reads_only_given_length);
    RUN_TEST(test_max_size_card_survives_reboot);
    RUN_TEST(test_duplicate_of_stored_form);
    RUN_TEST(test_two_tasks_add_concurrently);
    RUN_TEST(test_parse_rfc6350_text);
    RUN_TEST(test_one_parser_for_label_and_detail);
    RUN_TEST(test_generate_rfc6350_text);
    RUN_TEST(test_edit_keeps_unknown_lines);
    RUN_TEST(test_rejects_control_characters);
    RUN_TEST(test_empty_own_card_clears);
    RUN_TEST(test_full_storage);
    return UNITY_END();
}
