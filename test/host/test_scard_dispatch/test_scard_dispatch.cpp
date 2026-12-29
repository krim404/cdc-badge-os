// Host unit tests for the smartcard applet dispatcher (cdc_scard):
//   - SELECT-by-AID routing with prefix matching (longest prefix wins)
//   - pre-SELECT traffic going to the default applet
//   - deselect callbacks on applet switch and card reset
//   - unknown AIDs answered with 6A82, partial AIDs from the RID on,
//     chain blocks passed through
//   - lock rule: 6985 and a lock-refusal report for the commands an applet
//     declares refused while locked, everything else forwarded, card reset on
//     the transition to locked
//   - registration changes from another task while an APDU runs: they wait
//     for it, and an unregistered applet is never called again
//   - apdu_parse: the seven ISO/IEC 7816-3 12.1.3 cases, every other form
//     rejected
// Run with: pio test -e native

#include <unity.h>

#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstring>
#include <thread>
#include <vector>

#include "../../../components/cdc_scard/src/apdu.cpp"
#include "../../../components/cdc_scard/src/scard.cpp"
#include "../fakes/NoSecureChannel.h"

// Stub for the cdc_log declaration pulled in by scard.cpp.
extern "C" void log_write(log_level_t, const char*, const char*, ...) {}

// Main-task watchdog pauses the registry functions take while they wait.
static std::atomic<int> g_wdt_pauses{0};
namespace cdc::core {
void mainWatchdogPause() { g_wdt_pauses++; }
void mainWatchdogResume() { g_wdt_pauses--; }
}  // namespace cdc::core

// Lock state seen by the dispatcher.
static bool g_locked = false;
extern "C" bool usb_applets_locked(void) { return g_locked; }
static uint32_t g_locks = 0;
extern "C" uint32_t usb_applets_lock_count(void) { return g_locks; }
/// The applets become locked.
static void lock_applets() {
    g_locked = true;
    g_locks++;
}

// Feedback reports of the dispatcher.
static int g_reports = 0;
static feedback_service_t g_reportService;
static feedback_op_t g_reportOp;
extern "C" void feedback_report(feedback_service_t service, feedback_op_t op, feedback_result_t) {
    g_reports++;
    g_reportService = service;
    g_reportOp = op;
}

// --- stub applets -----------------------------------------------------------

struct StubState {
    int apdu_calls;
    int deselect_calls;
    uint8_t last_ins;
};

static StubState g_alpha;
static StubState g_beta;
static StubState g_gamma;

// Each stub answers with a distinctive SW1 so tests can tell who responded.
static int stub_process(StubState* s, uint8_t sw1, const uint8_t* cmd, size_t cmd_len,
                        uint8_t* resp, size_t resp_max) {
    (void)resp_max;
    s->apdu_calls++;
    s->last_ins = cmd_len >= 2 ? cmd[1] : 0;
    resp[0] = sw1;
    resp[1] = 0x00;
    return 2;
}

static int alpha_process(const uint8_t* cmd, size_t cmd_len, uint8_t* resp, size_t resp_max) {
    return stub_process(&g_alpha, 0xA1, cmd, cmd_len, resp, resp_max);
}
static int beta_process(const uint8_t* cmd, size_t cmd_len, uint8_t* resp, size_t resp_max) {
    return stub_process(&g_beta, 0xB1, cmd, cmd_len, resp, resp_max);
}
static int gamma_process(const uint8_t* cmd, size_t cmd_len, uint8_t* resp, size_t resp_max) {
    return stub_process(&g_gamma, 0xC1, cmd, cmd_len, resp, resp_max);
}

static void alpha_deselect() { g_alpha.deselect_calls++; }

// Alpha has no credential of its own: the lock refuses everything but GET
// DATA. Beta and gamma guard every command with their own PIN.
static bool alpha_refused_while_locked(const apdu_t* apdu) { return apdu->ins != INS_GET_DATA; }
static void beta_deselect() { g_beta.deselect_calls++; }
static void gamma_deselect() { g_gamma.deselect_calls++; }

// OpenPGP-like 6-byte RID and PIV-like 5-byte RID.
static const uint8_t kAidAlpha[] = {0xD2, 0x76, 0x00, 0x01, 0x24, 0x01};
static const uint8_t kAidBeta[]  = {0xA0, 0x00, 0x00, 0x03, 0x08};
// Proper prefix of kAidAlpha, for longest-prefix disambiguation.
static const uint8_t kAidGamma[] = {0xD2, 0x76, 0x00, 0x01};

static const scard_applet_t kAlpha = {"alpha", kAidAlpha, sizeof(kAidAlpha),
                                      alpha_process, alpha_deselect,
                                      alpha_refused_while_locked, FEEDBACK_SVC_OATH};
static const scard_applet_t kBeta = {"beta", kAidBeta, sizeof(kAidBeta),
                                     beta_process, beta_deselect};
static const scard_applet_t kGamma = {"gamma", kAidGamma, sizeof(kAidGamma),
                                      gamma_process, gamma_deselect};

// Slow applet: while g_slow_block is set, process_apdu waits for
// g_slow_release, standing in for a long command on the CCID worker.
static constexpr auto kWaitLimit = std::chrono::seconds(2);
static constexpr auto kSettleTime = std::chrono::milliseconds(50);
static std::atomic<bool> g_slow_block{false};
static std::atomic<bool> g_slow_entered{false};
static std::atomic<bool> g_slow_release{false};
static std::atomic<bool> g_slow_in_process{false};
static std::atomic<int> g_slow_calls{0};
static std::atomic<int> g_slow_deselects{0};
static std::atomic<int> g_slow_deselect_during_process{0};
// Event order: the step at which the slow call returned and the step at
// which the other task's registration call returned.
static std::atomic<int> g_step{0};
static std::atomic<int> g_slow_returned_at{0};

// Polls pred until it holds or kWaitLimit passes.
template <typename Pred>
static bool wait_for(Pred pred) {
    const auto deadline = std::chrono::steady_clock::now() + kWaitLimit;
    while (!pred()) {
        if (std::chrono::steady_clock::now() > deadline) return false;
        std::this_thread::yield();
    }
    return true;
}

static int slow_process(const uint8_t*, size_t, uint8_t* resp, size_t) {
    g_slow_in_process = true;
    g_slow_calls++;
    if (g_slow_block) {
        g_slow_entered = true;
        wait_for([] { return g_slow_release.load(); });
    }
    g_slow_returned_at = ++g_step;
    g_slow_in_process = false;
    resp[0] = 0xD1;
    resp[1] = 0x00;
    return 2;
}
static void slow_deselect() {
    g_slow_deselects++;
    if (g_slow_in_process) g_slow_deselect_during_process++;
}

static const uint8_t kAidSlow[] = {0xA0, 0x00, 0x00, 0x05, 0x27, 0x21, 0x01};
static const scard_applet_t kSlow = {"slow", kAidSlow, sizeof(kAidSlow),
                                     slow_process, slow_deselect};

// --- helpers ----------------------------------------------------------------

static uint8_t g_resp[64];

static int send_select(const uint8_t* aid, uint8_t aid_len, uint8_t cla = 0x00) {
    uint8_t apdu[32] = {cla, 0xA4, 0x04, 0x00, aid_len};
    memcpy(apdu + 5, aid, aid_len);
    return scard_dispatch_apdu(apdu, 5u + aid_len, g_resp, sizeof(g_resp));
}

static int send_get_data() {
    static const uint8_t apdu[] = {0x00, 0xCA, 0x00, 0x4F, 0x00};
    return scard_dispatch_apdu(apdu, sizeof(apdu), g_resp, sizeof(g_resp));
}

static int send_verify() {
    static const uint8_t apdu[] = {0x00, 0x20, 0x00, 0x81, 0x06,
                                   '1', '2', '3', '4', '5', '6'};
    return scard_dispatch_apdu(apdu, sizeof(apdu), g_resp, sizeof(g_resp));
}

static void assert_sw(uint16_t sw) {
    TEST_ASSERT_EQUAL_HEX8(sw >> 8, g_resp[0]);
    TEST_ASSERT_EQUAL_HEX8(sw & 0xFF, g_resp[1]);
}

void setUp() {
    // Reset dispatcher internals directly (same translation unit).
    s_count = 0;
    s_current = -1;
    s_default = -1;
    s_locks_seen = g_locks;
    g_locked = false;
    g_reports = 0;
    g_alpha = StubState{};
    g_beta = StubState{};
    g_gamma = StubState{};
    g_slow_block = false;
    g_slow_entered = false;
    g_slow_release = false;
    g_slow_in_process = false;
    g_slow_calls = 0;
    g_slow_deselects = 0;
    g_slow_deselect_during_process = 0;
    g_step = 0;
    g_slow_returned_at = 0;
}

void tearDown() {}

// --- registration -----------------------------------------------------------

void test_register_rejects_duplicates_and_invalid() {
    TEST_ASSERT_TRUE(scard_register_applet(&kAlpha, true));
    TEST_ASSERT_FALSE(scard_register_applet(&kAlpha, false));

    scard_applet_t broken = kBeta;
    broken.process_apdu = nullptr;
    TEST_ASSERT_FALSE(scard_register_applet(&broken, false));
}

void test_register_rejects_when_table_full() {
    scard_applet_t clones[SCARD_MAX_APPLETS + 1];
    static char names[SCARD_MAX_APPLETS + 1][4];
    for (int i = 0; i <= SCARD_MAX_APPLETS; i++) {
        clones[i] = kAlpha;
        snprintf(names[i], sizeof(names[i]), "c%d", i);
        clones[i].name = names[i];
        clones[i].aid = kAidBeta;  // distinct from alpha, irrelevant here
        clones[i].aid_len = sizeof(kAidBeta);
    }
    for (int i = 0; i < SCARD_MAX_APPLETS; i++) {
        TEST_ASSERT_TRUE(scard_register_applet(&clones[i], false));
    }
    TEST_ASSERT_FALSE(scard_register_applet(&clones[SCARD_MAX_APPLETS], false));
}

// --- routing ----------------------------------------------------------------

void test_non_select_before_select_goes_to_default() {
    scard_register_applet(&kAlpha, true);
    scard_register_applet(&kBeta, false);

    int len = send_get_data();

    TEST_ASSERT_EQUAL_INT(2, len);
    TEST_ASSERT_EQUAL_HEX8(0xA1, g_resp[0]);
    TEST_ASSERT_EQUAL_INT(1, g_alpha.apdu_calls);
    TEST_ASSERT_EQUAL_INT(0, g_beta.apdu_calls);
}

void test_non_select_without_default_returns_6a82() {
    scard_register_applet(&kBeta, false);

    int len = send_get_data();

    TEST_ASSERT_EQUAL_INT(2, len);
    TEST_ASSERT_EQUAL_HEX8(0x6A, g_resp[0]);
    TEST_ASSERT_EQUAL_HEX8(0x82, g_resp[1]);
    TEST_ASSERT_EQUAL_INT(0, g_beta.apdu_calls);
}

void test_select_switches_applet_and_forwards_select() {
    scard_register_applet(&kAlpha, true);
    scard_register_applet(&kBeta, false);

    int len = send_select(kAidBeta, sizeof(kAidBeta));

    TEST_ASSERT_EQUAL_INT(2, len);
    TEST_ASSERT_EQUAL_HEX8(0xB1, g_resp[0]);
    TEST_ASSERT_EQUAL_INT(1, g_beta.apdu_calls);
    TEST_ASSERT_EQUAL_HEX8(0xA4, g_beta.last_ins);

    send_get_data();
    TEST_ASSERT_EQUAL_INT(2, g_beta.apdu_calls);
    TEST_ASSERT_EQUAL_INT(0, g_alpha.apdu_calls);
}

void test_select_full_aid_matches_prefix() {
    scard_register_applet(&kAlpha, true);

    // Full 16-byte OpenPGP AID: RID + version + manufacturer + serial + RFU.
    uint8_t full_aid[16] = {0xD2, 0x76, 0x00, 0x01, 0x24, 0x01, 0x03, 0x04,
                            0x00, 0x2A, 0x12, 0x34, 0x56, 0x78, 0x00, 0x00};
    int len = send_select(full_aid, sizeof(full_aid));

    TEST_ASSERT_EQUAL_INT(2, len);
    TEST_ASSERT_EQUAL_HEX8(0xA1, g_resp[0]);
    TEST_ASSERT_EQUAL_HEX8(0xA4, g_alpha.last_ins);
}

void test_longest_prefix_wins() {
    scard_register_applet(&kGamma, false);  // D2 76 00 01 (4 bytes)
    scard_register_applet(&kAlpha, true);   // D2 76 00 01 24 01 (6 bytes)

    int len = send_select(kAidAlpha, sizeof(kAidAlpha));

    TEST_ASSERT_EQUAL_INT(2, len);
    TEST_ASSERT_EQUAL_HEX8(0xA1, g_resp[0]);
    TEST_ASSERT_EQUAL_INT(0, g_gamma.apdu_calls);

    // A 4-byte SELECT only reaches the shorter registration.
    int len2 = send_select(kAidGamma, sizeof(kAidGamma));
    TEST_ASSERT_EQUAL_INT(2, len2);
    TEST_ASSERT_EQUAL_HEX8(0xC1, g_resp[0]);
}

void test_unknown_aid_returns_6a82_and_keeps_selection() {
    scard_register_applet(&kAlpha, true);
    scard_register_applet(&kBeta, false);
    send_select(kAidBeta, sizeof(kAidBeta));

    // A Yubico management AID that no applet registered.
    static const uint8_t unknown[] = {0xA0, 0x00, 0x00, 0x05, 0x27, 0x47, 0x11, 0x17};
    int len = send_select(unknown, sizeof(unknown));

    TEST_ASSERT_EQUAL_INT(2, len);
    assert_sw(0x6A82);
    TEST_ASSERT_EQUAL_INT(1, g_beta.apdu_calls);
    TEST_ASSERT_EQUAL_INT(0, g_beta.deselect_calls);
    TEST_ASSERT_EQUAL_INT(0, g_alpha.apdu_calls);

    // The earlier selection still receives the traffic.
    send_get_data();
    TEST_ASSERT_EQUAL_INT(2, g_beta.apdu_calls);
}

void test_partial_aid_from_rid_selects() {
    // PIV-like full AID: RID + application + version.
    static const uint8_t kAidFull[] = {0xA0, 0x00, 0x00, 0x03, 0x08, 0x00,
                                       0x00, 0x10, 0x00, 0x01, 0x00};
    static const scard_applet_t kFull = {"full", kAidFull, sizeof(kAidFull),
                                         beta_process, beta_deselect, nullptr};
    scard_register_applet(&kAlpha, true);
    scard_register_applet(&kFull, false);

    // RID only, RID + application, full AID: all select the applet.
    const uint8_t lens[] = {5, 9, 11};
    for (uint8_t n : lens) {
        g_beta = StubState{};
        send_select(kAidFull, n);
        TEST_ASSERT_EQUAL_HEX8(0xB1, g_resp[0]);
        TEST_ASSERT_EQUAL_HEX8(0xA4, g_beta.last_ins);
    }

    // Shorter than the RID, or diverging inside the AID: 6A82.
    g_beta = StubState{};
    send_select(kAidFull, 4);
    assert_sw(0x6A82);
    static const uint8_t diverging[] = {0xA0, 0x00, 0x00, 0x03, 0x08, 0x00, 0x00, 0x20};
    send_select(diverging, sizeof(diverging));
    assert_sw(0x6A82);
    TEST_ASSERT_EQUAL_INT(0, g_beta.apdu_calls);
}

void test_unknown_aid_without_selection_returns_6a82() {
    scard_register_applet(&kAlpha, true);

    static const uint8_t unknown[] = {0xF0, 0x11, 0x22, 0x33, 0x44};
    int len = send_select(unknown, sizeof(unknown));

    TEST_ASSERT_EQUAL_INT(2, len);
    TEST_ASSERT_EQUAL_HEX8(0x6A, g_resp[0]);
    TEST_ASSERT_EQUAL_HEX8(0x82, g_resp[1]);
    TEST_ASSERT_EQUAL_INT(0, g_alpha.apdu_calls);
}

void test_chain_block_select_not_intercepted() {
    scard_register_applet(&kAlpha, true);
    scard_register_applet(&kBeta, false);
    send_select(kAidAlpha, sizeof(kAidAlpha));

    // CLA 0x10 (chaining) with SELECT-shaped body must pass through to the
    // current applet, not switch to beta.
    send_select(kAidBeta, sizeof(kAidBeta), 0x10);

    TEST_ASSERT_EQUAL_INT(2, g_alpha.apdu_calls);
    TEST_ASSERT_EQUAL_INT(0, g_beta.apdu_calls);
}

// --- deselect / reset -------------------------------------------------------

void test_deselect_fired_on_switch_not_on_reselect() {
    scard_register_applet(&kAlpha, true);
    scard_register_applet(&kBeta, false);

    send_select(kAidAlpha, sizeof(kAidAlpha));
    send_select(kAidAlpha, sizeof(kAidAlpha));  // re-SELECT, forwarded
    TEST_ASSERT_EQUAL_INT(0, g_alpha.deselect_calls);
    TEST_ASSERT_EQUAL_INT(2, g_alpha.apdu_calls);

    send_select(kAidBeta, sizeof(kAidBeta));
    TEST_ASSERT_EQUAL_INT(1, g_alpha.deselect_calls);
    TEST_ASSERT_EQUAL_INT(0, g_beta.deselect_calls);
}

void test_reset_deselects_and_restores_default_routing() {
    scard_register_applet(&kAlpha, true);
    scard_register_applet(&kBeta, false);
    send_select(kAidBeta, sizeof(kAidBeta));

    scard_reset();
    TEST_ASSERT_EQUAL_INT(1, g_beta.deselect_calls);
    TEST_ASSERT_EQUAL_INT(1, g_alpha.deselect_calls);  // every applet, not only the current

    send_get_data();
    TEST_ASSERT_EQUAL_INT(1, g_alpha.apdu_calls);  // back to default
}

void test_unregister_current_applet_deselects_it() {
    scard_register_applet(&kAlpha, true);
    scard_register_applet(&kBeta, false);
    send_select(kAidBeta, sizeof(kAidBeta));

    scard_unregister_applet("beta");
    TEST_ASSERT_EQUAL_INT(1, g_beta.deselect_calls);

    send_get_data();
    TEST_ASSERT_EQUAL_INT(1, g_alpha.apdu_calls);  // default still valid
}

void test_dispatch_with_empty_registry_returns_6a82() {
    int len = send_get_data();

    TEST_ASSERT_EQUAL_INT(2, len);
    TEST_ASSERT_EQUAL_HEX8(0x6A, g_resp[0]);
    TEST_ASSERT_EQUAL_HEX8(0x82, g_resp[1]);
}

// --- lock rule ---------------------------------------------------------------

void test_locked_refuses_declared_commands_with_6985() {
    scard_register_applet(&kAlpha, true);
    send_select(kAidAlpha, sizeof(kAidAlpha));
    lock_applets();

    int len = send_verify();

    TEST_ASSERT_EQUAL_INT(2, len);
    assert_sw(0x6985);
    TEST_ASSERT_EQUAL_INT(1, g_alpha.apdu_calls);  // only the SELECT
    TEST_ASSERT_EQUAL_INT(1, g_reports);
    TEST_ASSERT_EQUAL(FEEDBACK_SVC_OATH, g_reportService);
    TEST_ASSERT_EQUAL(FEEDBACK_OP_LOCK_REFUSED, g_reportOp);
}

void test_locked_forwards_undeclared_commands_and_select() {
    scard_register_applet(&kAlpha, true);
    lock_applets();

    send_select(kAidAlpha, sizeof(kAidAlpha));
    TEST_ASSERT_EQUAL_HEX8(0xA1, g_resp[0]);
    send_get_data();
    TEST_ASSERT_EQUAL_HEX8(0xA1, g_resp[0]);
    TEST_ASSERT_EQUAL_INT(2, g_alpha.apdu_calls);
    TEST_ASSERT_EQUAL_INT(0, g_reports);
}

void test_locked_applet_with_own_pin_gets_every_command() {
    scard_register_applet(&kAlpha, true);
    scard_register_applet(&kBeta, false);
    lock_applets();

    send_select(kAidBeta, sizeof(kAidBeta));
    send_verify();
    TEST_ASSERT_EQUAL_HEX8(0xB1, g_resp[0]);
    send_get_data();
    TEST_ASSERT_EQUAL_HEX8(0xB1, g_resp[0]);
    TEST_ASSERT_EQUAL_INT(3, g_beta.apdu_calls);
    TEST_ASSERT_EQUAL_INT(0, g_reports);
}

void test_locked_refuses_unparsable_apdu_only_with_hook() {
    scard_register_applet(&kAlpha, true);
    scard_register_applet(&kBeta, false);
    lock_applets();

    static const uint8_t garbage[] = {0x00, 0xCA, 0x00};
    int len = scard_dispatch_apdu(garbage, sizeof(garbage), g_resp, sizeof(g_resp));
    TEST_ASSERT_EQUAL_INT(2, len);
    assert_sw(0x6985);
    TEST_ASSERT_EQUAL_INT(0, g_alpha.apdu_calls);

    send_select(kAidBeta, sizeof(kAidBeta));
    scard_dispatch_apdu(garbage, sizeof(garbage), g_resp, sizeof(g_resp));
    TEST_ASSERT_EQUAL_HEX8(0xB1, g_resp[0]);
}

void test_lock_resets_every_applet_once_per_lock() {
    scard_register_applet(&kAlpha, true);
    scard_register_applet(&kBeta, false);
    send_select(kAidBeta, sizeof(kAidBeta));
    send_verify();  // beta holds a verified PIN

    lock_applets();
    send_get_data();
    TEST_ASSERT_EQUAL_INT(1, g_alpha.deselect_calls);
    TEST_ASSERT_EQUAL_INT(1, g_beta.deselect_calls);
    TEST_ASSERT_EQUAL_HEX8(0xA1, g_resp[0]);  // selection cleared: default applet answers

    send_get_data();
    TEST_ASSERT_EQUAL_INT(1, g_beta.deselect_calls);  // no reset while staying locked

    g_locked = false;
    send_select(kAidBeta, sizeof(kAidBeta));
    send_verify();
    TEST_ASSERT_EQUAL_HEX8(0xB1, g_resp[0]);
    lock_applets();
    send_verify();
    assert_sw(0x6985);  // selection cleared: the default applet refuses it
    TEST_ASSERT_EQUAL_INT(2, g_beta.deselect_calls);
    send_select(kAidBeta, sizeof(kAidBeta));
    send_verify();
    TEST_ASSERT_EQUAL_HEX8(0xB1, g_resp[0]);  // beta checks its own PIN while locked
}

void test_lock_without_command_resets_after_unlock() {
    scard_register_applet(&kAlpha, true);
    scard_register_applet(&kBeta, false);
    send_select(kAidBeta, sizeof(kAidBeta));
    send_verify();  // beta holds a verified PIN

    lock_applets();
    g_locked = false;  // unlocked again before any command arrives
    send_get_data();
    TEST_ASSERT_EQUAL_INT(1, g_beta.deselect_calls);
    TEST_ASSERT_EQUAL_HEX8(0xA1, g_resp[0]);  // selection cleared: default applet answers
}

// --- registration changes during a running APDU ---------------------------

// Runs SELECT slow on a second thread and returns once slow_process blocks.
struct RunningSelect {
    uint8_t resp[64] = {};
    int len = 0;
    std::thread worker;

    void start() {
        g_slow_block = true;
        worker = std::thread([this] {
            uint8_t apdu[32] = {0x00, 0xA4, 0x04, 0x00, sizeof(kAidSlow)};
            memcpy(apdu + 5, kAidSlow, sizeof(kAidSlow));
            len = scard_dispatch_apdu(apdu, 5u + sizeof(kAidSlow), resp, sizeof(resp));
        });
        const bool entered = wait_for([] { return g_slow_entered.load(); });
        if (!entered) finish();
        TEST_ASSERT_TRUE(entered);
    }
    void finish() {
        g_slow_release = true;
        worker.join();
        g_slow_block = false;
    }
};

// Runs fn on another thread; checks it is still blocked while the APDU runs
// and returns only after the applet call has returned.
template <typename Fn>
static void run_blocked_by_apdu(RunningSelect& apdu, Fn fn) {
    std::atomic<int> returned_at{0};
    std::thread other([&] {
        fn();
        returned_at = ++g_step;
    });
    std::this_thread::sleep_for(kSettleTime);
    const int returned_while_running = returned_at.load();
    apdu.finish();
    other.join();
    TEST_ASSERT_EQUAL_INT(0, returned_while_running);
    TEST_ASSERT_GREATER_THAN_INT(g_slow_returned_at.load(), returned_at.load());
    TEST_ASSERT_EQUAL_INT(2, apdu.len);
    TEST_ASSERT_EQUAL_HEX8(0xD1, apdu.resp[0]);
}

void test_unregister_waits_for_running_apdu_and_never_calls_again() {
    scard_register_applet(&kAlpha, true);
    scard_register_applet(&kSlow, false);

    RunningSelect apdu;
    apdu.start();
    run_blocked_by_apdu(apdu, [] { scard_unregister_applet("slow"); });

    TEST_ASSERT_EQUAL_INT(1, g_slow_deselects.load());
    TEST_ASSERT_EQUAL_INT(0, g_slow_deselect_during_process.load());

    // Neither SELECT nor default routing nor a card reset reaches it again.
    send_select(kAidSlow, sizeof(kAidSlow));
    assert_sw(0x6A82);
    send_get_data();
    TEST_ASSERT_EQUAL_HEX8(0xA1, g_resp[0]);
    scard_reset();
    TEST_ASSERT_EQUAL_INT(1, g_slow_calls.load());
    TEST_ASSERT_EQUAL_INT(1, g_slow_deselects.load());
}

// A callback that waits for the user sees a registry call waiting for the lock.
void test_lock_wanted_while_registry_call_waits() {
    scard_register_applet(&kAlpha, true);
    scard_register_applet(&kSlow, false);
    TEST_ASSERT_FALSE(scard_lock_wanted());

    RunningSelect apdu;
    apdu.start();
    std::thread other([] { scard_unregister_applet("alpha"); });
    const bool wanted = wait_for([] { return scard_lock_wanted(); });
    // The wait for the APDU pauses the main-task watchdog (RSA key
    // generation may run for minutes).
    const int pausesWhileWaiting = g_wdt_pauses.load();
    apdu.finish();
    other.join();
    TEST_ASSERT_TRUE(wanted);
    TEST_ASSERT_EQUAL_INT(1, pausesWhileWaiting);
    TEST_ASSERT_FALSE(scard_lock_wanted());
    TEST_ASSERT_EQUAL_INT(0, g_wdt_pauses.load());
}

void test_run_exclusive_waits_for_the_apdu() {
    scard_register_applet(&kSlow, true);
    RunningSelect apdu;
    apdu.start();
    std::atomic<bool> ran{false};
    run_blocked_by_apdu(apdu, [&] {
        scard_run_exclusive([](void* ctx) { *static_cast<std::atomic<bool>*>(ctx) = true; }, &ran);
    });
    TEST_ASSERT_TRUE(ran.load());
    TEST_ASSERT_EQUAL_INT(0, g_wdt_pauses.load());
}

void test_unregister_of_other_applet_during_apdu_keeps_selection() {
    // [alpha, beta, slow]: removing alpha moves slow from index 2 to 1.
    scard_register_applet(&kAlpha, true);
    scard_register_applet(&kBeta, false);
    scard_register_applet(&kSlow, false);
    send_select(kAidAlpha, sizeof(kAidAlpha));

    RunningSelect apdu;
    apdu.start();
    run_blocked_by_apdu(apdu, [] { scard_unregister_applet("alpha"); });

    send_get_data();
    TEST_ASSERT_EQUAL_HEX8(0xD1, g_resp[0]);
    TEST_ASSERT_EQUAL_INT(2, g_slow_calls.load());
    TEST_ASSERT_EQUAL_INT(0, g_beta.apdu_calls);
    TEST_ASSERT_EQUAL_INT(0, g_slow_deselects.load());
}

void test_register_during_apdu_waits_and_routes_afterwards() {
    scard_register_applet(&kAlpha, true);
    scard_register_applet(&kSlow, false);

    RunningSelect apdu;
    apdu.start();
    std::atomic<bool> registered{false};
    run_blocked_by_apdu(apdu, [&] { registered = scard_register_applet(&kBeta, false); });
    TEST_ASSERT_TRUE(registered.load());

    send_get_data();
    TEST_ASSERT_EQUAL_HEX8(0xD1, g_resp[0]);  // slow stays selected
    send_select(kAidBeta, sizeof(kAidBeta));
    TEST_ASSERT_EQUAL_HEX8(0xB1, g_resp[0]);
    TEST_ASSERT_EQUAL_INT(1, g_slow_deselects.load());
}

// --- SELECT framing -----------------------------------------------------------

void test_extended_select_switches_applet() {
    scard_register_applet(&kAlpha, true);
    scard_register_applet(&kBeta, false);

    // Case 3E: 00 Lc1 Lc2 followed by the AID.
    uint8_t apdu[32] = {0x00, 0xA4, 0x04, 0x00, 0x00, 0x00, sizeof(kAidBeta)};
    memcpy(apdu + 7, kAidBeta, sizeof(kAidBeta));
    scard_dispatch_apdu(apdu, 7u + sizeof(kAidBeta), g_resp, sizeof(g_resp));

    TEST_ASSERT_EQUAL_HEX8(0xB1, g_resp[0]);
    TEST_ASSERT_EQUAL_HEX8(0xA4, g_beta.last_ins);
}

void test_malformed_select_does_not_switch_applet() {
    scard_register_applet(&kAlpha, true);
    scard_register_applet(&kBeta, false);
    send_select(kAidAlpha, sizeof(kAidAlpha));

    // SELECT beta with two bytes behind the AID: no valid case.
    uint8_t apdu[32] = {0x00, 0xA4, 0x04, 0x00, sizeof(kAidBeta)};
    memcpy(apdu + 5, kAidBeta, sizeof(kAidBeta));
    apdu[5 + sizeof(kAidBeta)] = 0x00;
    apdu[6 + sizeof(kAidBeta)] = 0xDE;
    scard_dispatch_apdu(apdu, 7u + sizeof(kAidBeta), g_resp, sizeof(g_resp));

    TEST_ASSERT_EQUAL_INT(0, g_beta.apdu_calls);
    TEST_ASSERT_EQUAL_INT(2, g_alpha.apdu_calls);  // current applet answers it
    TEST_ASSERT_EQUAL_INT(0, g_alpha.deselect_calls);
}

// --- apdu_parse ---------------------------------------------------------------

struct ParseCase {
    const char* name;
    std::vector<uint8_t> raw;
    bool ok;
    uint16_t lc;
    uint32_t le;
    bool extended;
};

void test_apdu_parse_cases() {
    const std::vector<ParseCase> cases = {
        {"case 1", {0x00, 0xA4, 0x04, 0x00}, true, 0, 0, false},
        {"case 2S Le=00", {0x00, 0xCA, 0x00, 0x6E, 0x00}, true, 0, 256, false},
        {"case 2S Le=04", {0x00, 0xCA, 0x00, 0x6E, 0x04}, true, 0, 4, false},
        {"case 3S", {0x00, 0x20, 0x00, 0x81, 0x02, 0x31, 0x32}, true, 2, 0, false},
        {"case 4S Le=00", {0x00, 0x2A, 0x9E, 0x9A, 0x02, 0x31, 0x32, 0x00}, true, 2, 256, false},
        {"case 4S Lc=01 Le=01", {0x00, 0x20, 0x00, 0x81, 0x01, 0x31, 0x01}, true, 1, 1, false},
        {"case 2E Le=0000", {0x00, 0xCA, 0x00, 0x6E, 0x00, 0x00, 0x00}, true, 0, 65536, true},
        {"case 2E Le=0400", {0x00, 0xCA, 0x00, 0x6E, 0x00, 0x04, 0x00}, true, 0, 1024, true},
        {"case 3E", {0x00, 0xDA, 0x00, 0x5B, 0x00, 0x00, 0x02, 0x41, 0x42}, true, 2, 0, true},
        {"case 4E Le=0000", {0x00, 0x2A, 0x80, 0x86, 0x00, 0x00, 0x02, 0x41, 0x42, 0x00, 0x00}, true, 2, 65536, true},
        {"case 4E Le=0102", {0x00, 0x2A, 0x80, 0x86, 0x00, 0x00, 0x01, 0x41, 0x01, 0x02}, true, 1, 258, true},
        {"3-byte header", {0x00, 0xA4, 0x04}, false, 0, 0, false},
        {"3S Lc beyond data", {0x00, 0x20, 0x00, 0x81, 0x08, 0x31}, false, 0, 0, false},
        {"3S with two trailing bytes", {0x00, 0x20, 0x00, 0x81, 0x01, 0x31, 0x00, 0xDE}, false, 0, 0, false},
        {"3S with three trailing bytes", {0x00, 0x20, 0x00, 0x81, 0x01, 0x31, 0x00, 0xDE, 0xAD}, false, 0, 0, false},
        {"B1=00 with one more byte", {0x00, 0xA4, 0x04, 0x00, 0x00, 0x05}, false, 0, 0, false},
        {"3E with Lc=0000", {0x00, 0xDA, 0x00, 0x5B, 0x00, 0x00, 0x00, 0x41}, false, 0, 0, false},
        {"4E with one-byte Le", {0x00, 0x2A, 0x80, 0x86, 0x00, 0x00, 0x01, 0x41, 0x05}, false, 0, 0, false},
        {"3E Lc beyond data", {0x00, 0xDA, 0x00, 0x5B, 0x00, 0x00, 0x03, 0x41}, false, 0, 0, false},
    };
    for (const ParseCase& c : cases) {
        apdu_t a;
        const bool ok = apdu_parse(c.raw.data(), c.raw.size(), &a);
        TEST_ASSERT_EQUAL_MESSAGE(c.ok, ok, c.name);
        if (!ok) continue;
        TEST_ASSERT_EQUAL_UINT16_MESSAGE(c.lc, a.lc, c.name);
        TEST_ASSERT_EQUAL_UINT32_MESSAGE(c.le, a.le, c.name);
        TEST_ASSERT_EQUAL_MESSAGE(c.extended, a.extended, c.name);
        if (c.lc == 0) {
            TEST_ASSERT_NULL_MESSAGE(a.data, c.name);
        } else {
            const size_t offset = c.extended ? 7 : 5;
            TEST_ASSERT_EQUAL_PTR_MESSAGE(c.raw.data() + offset, a.data, c.name);
        }
    }
}

int main(int, char**) {
    UNITY_BEGIN();
    RUN_TEST(test_register_rejects_duplicates_and_invalid);
    RUN_TEST(test_register_rejects_when_table_full);
    RUN_TEST(test_non_select_before_select_goes_to_default);
    RUN_TEST(test_non_select_without_default_returns_6a82);
    RUN_TEST(test_select_switches_applet_and_forwards_select);
    RUN_TEST(test_select_full_aid_matches_prefix);
    RUN_TEST(test_longest_prefix_wins);
    RUN_TEST(test_unknown_aid_returns_6a82_and_keeps_selection);
    RUN_TEST(test_partial_aid_from_rid_selects);
    RUN_TEST(test_unknown_aid_without_selection_returns_6a82);
    RUN_TEST(test_chain_block_select_not_intercepted);
    RUN_TEST(test_deselect_fired_on_switch_not_on_reselect);
    RUN_TEST(test_reset_deselects_and_restores_default_routing);
    RUN_TEST(test_unregister_current_applet_deselects_it);
    RUN_TEST(test_dispatch_with_empty_registry_returns_6a82);
    RUN_TEST(test_locked_refuses_declared_commands_with_6985);
    RUN_TEST(test_locked_forwards_undeclared_commands_and_select);
    RUN_TEST(test_locked_applet_with_own_pin_gets_every_command);
    RUN_TEST(test_locked_refuses_unparsable_apdu_only_with_hook);
    RUN_TEST(test_lock_resets_every_applet_once_per_lock);
    RUN_TEST(test_lock_without_command_resets_after_unlock);
    RUN_TEST(test_unregister_waits_for_running_apdu_and_never_calls_again);
    RUN_TEST(test_unregister_of_other_applet_during_apdu_keeps_selection);
    RUN_TEST(test_lock_wanted_while_registry_call_waits);
    RUN_TEST(test_run_exclusive_waits_for_the_apdu);
    RUN_TEST(test_register_during_apdu_waits_and_routes_afterwards);
    RUN_TEST(test_extended_select_switches_applet);
    RUN_TEST(test_malformed_select_does_not_switch_applet);
    RUN_TEST(test_apdu_parse_cases);
    return UNITY_END();
}
