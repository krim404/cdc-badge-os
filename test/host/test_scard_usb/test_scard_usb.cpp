// Host unit tests for the refcounted shared CCID USB ownership (scard_usb):
//   - first acquire registers the interface once, later acquires only count
//   - last release unregisters exactly once, extra releases are ignored
//   - a refused registration still counts the reference; the next acquire or
//     an enable registers the interface later
//   - the management applet and the Security Domain are registered with the
//     first reference and unregistered with the last
// Run with: pio test -e native
//
// Uses the UsbManager shim in cdc_core/UsbManager.h (call counters).

#include <unity.h>

#include <cstring>

#include "../../../components/cdc_scard/src/scard_usb.cpp"

// Stubs for declarations pulled in by scard_usb.cpp.
extern "C" void log_write(log_level_t, const char*, const char*, ...) {}
static bool g_ccidInitResult = true;
extern "C" bool ccid_init(void) { return g_ccidInitResult; }

// Applet registry calls of scard_usb.cpp.
static int g_mgmtRegisters = 0;
static int g_mgmtUnregisters = 0;
static int g_sdRegisters = 0;
static int g_sdUnregisters = 0;
static const scard_applet_t kSd = {"sd", nullptr, 0, nullptr, nullptr, nullptr};
extern "C" const scard_applet_t* scard_sd_applet(void) { return &kSd; }
static const scard_applet_t kMgmt = {"mgmt", nullptr, 0, nullptr, nullptr, nullptr};
extern "C" const scard_applet_t* scard_mgmt_applet(void) { return &kMgmt; }
extern "C" bool scard_register_applet(const scard_applet_t* applet, bool) {
    if (applet == &kMgmt) g_mgmtRegisters++;
    if (applet == &kSd) g_sdRegisters++;
    return true;
}
extern "C" void scard_unregister_applet(const char* name) {
    if (strcmp(name, kMgmt.name) == 0) g_mgmtUnregisters++;
    if (strcmp(name, kSd.name) == 0) g_sdUnregisters++;
}

static cdc::core::UsbManager& mgr() { return cdc::core::UsbManager::instance(); }

void setUp() {
    // Drain any refcount left over from a previous test and reopen the gate.
    for (int i = 0; i < 8; i++) scard_usb_release();
    scard_usb_set_enabled(true);
    mgr().reset();
    g_ccidInitResult = true;
    g_mgmtRegisters = 0;
    g_mgmtUnregisters = 0;
    g_sdRegisters = 0;
    g_sdUnregisters = 0;
}

void tearDown() {}

static void test_nested_acquires_share_one_registration() {
    TEST_ASSERT_TRUE(scard_usb_acquire());
    TEST_ASSERT_TRUE(scard_usb_acquire());
    TEST_ASSERT_TRUE(scard_usb_acquire());
    TEST_ASSERT_EQUAL_INT(1, mgr().registerCalls);

    scard_usb_release();
    scard_usb_release();
    TEST_ASSERT_EQUAL_INT(0, mgr().unregisterCalls);

    scard_usb_release();
    TEST_ASSERT_EQUAL_INT(1, mgr().unregisterCalls);
}

static void test_fixed_applets_follow_first_and_last_reference() {
    g_ccidInitResult = false;
    TEST_ASSERT_FALSE(scard_usb_acquire());
    TEST_ASSERT_EQUAL_INT(0, g_mgmtRegisters);

    g_ccidInitResult = true;
    TEST_ASSERT_TRUE(scard_usb_acquire());
    TEST_ASSERT_TRUE(scard_usb_acquire());
    TEST_ASSERT_EQUAL_INT(1, g_mgmtRegisters);
    TEST_ASSERT_EQUAL_INT(1, g_sdRegisters);

    scard_usb_release();
    TEST_ASSERT_EQUAL_INT(0, g_mgmtUnregisters);
    scard_usb_release();
    TEST_ASSERT_EQUAL_INT(1, g_mgmtUnregisters);
    TEST_ASSERT_EQUAL_INT(1, g_sdUnregisters);
}

static void test_extra_releases_are_ignored() {
    scard_usb_release();
    scard_usb_release();
    TEST_ASSERT_EQUAL_INT(0, mgr().unregisterCalls);

    TEST_ASSERT_TRUE(scard_usb_acquire());
    TEST_ASSERT_EQUAL_INT(1, mgr().registerCalls);
    scard_usb_release();
    scard_usb_release();
    TEST_ASSERT_EQUAL_INT(1, mgr().unregisterCalls);
}

static void test_refused_registration_still_counts_reference() {
    mgr().registerResult = false;
    TEST_ASSERT_TRUE(scard_usb_acquire());
    TEST_ASSERT_EQUAL_INT(1, mgr().registerCalls);
    TEST_ASSERT_FALSE(scard_usb_in_use());

    // The interface never entered the descriptor, so the release has nothing
    // to unregister.
    scard_usb_release();
    TEST_ASSERT_EQUAL_INT(0, mgr().unregisterCalls);
}

static void test_next_acquire_retries_refused_registration() {
    mgr().registerResult = false;
    TEST_ASSERT_TRUE(scard_usb_acquire());

    mgr().registerResult = true;
    TEST_ASSERT_TRUE(scard_usb_acquire());
    TEST_ASSERT_EQUAL_INT(2, mgr().registerCalls);
    TEST_ASSERT_TRUE(scard_usb_in_use());

    // A third acquire finds the interface registered.
    TEST_ASSERT_TRUE(scard_usb_acquire());
    TEST_ASSERT_EQUAL_INT(2, mgr().registerCalls);

    scard_usb_release();
    scard_usb_release();
    TEST_ASSERT_EQUAL_INT(0, mgr().unregisterCalls);
    scard_usb_release();
    TEST_ASSERT_EQUAL_INT(1, mgr().unregisterCalls);
}

static void test_enable_retries_refused_registration_with_gate_open() {
    mgr().registerResult = false;
    TEST_ASSERT_TRUE(scard_usb_acquire());

    // Budget still full: the enable reports it and the gate stays open.
    TEST_ASSERT_FALSE(scard_usb_set_enabled(true));
    TEST_ASSERT_TRUE(scard_usb_enabled());
    TEST_ASSERT_FALSE(scard_usb_in_use());

    mgr().registerResult = true;
    TEST_ASSERT_TRUE(scard_usb_set_enabled(true));
    TEST_ASSERT_EQUAL_INT(3, mgr().registerCalls);
    TEST_ASSERT_TRUE(scard_usb_in_use());

    scard_usb_release();
    TEST_ASSERT_EQUAL_INT(1, mgr().unregisterCalls);
}

static void test_failed_ccid_init_holds_no_reference() {
    g_ccidInitResult = false;
    TEST_ASSERT_FALSE(scard_usb_acquire());
    TEST_ASSERT_EQUAL_INT(0, mgr().registerCalls);

    g_ccidInitResult = true;
    TEST_ASSERT_TRUE(scard_usb_acquire());
    TEST_ASSERT_EQUAL_INT(1, mgr().registerCalls);
    scard_usb_release();
    TEST_ASSERT_EQUAL_INT(1, mgr().unregisterCalls);
}

static void test_reacquire_after_full_release_reregisters() {
    TEST_ASSERT_TRUE(scard_usb_acquire());
    scard_usb_release();
    TEST_ASSERT_TRUE(scard_usb_acquire());
    TEST_ASSERT_EQUAL_INT(2, mgr().registerCalls);
    TEST_ASSERT_EQUAL_INT(1, mgr().unregisterCalls);
    scard_usb_release();
    TEST_ASSERT_EQUAL_INT(2, mgr().unregisterCalls);
}

// --- service gate (scard_usb_set_enabled) ---

static void test_acquire_under_closed_gate_counts_without_registering() {
    TEST_ASSERT_TRUE(scard_usb_set_enabled(false));
    TEST_ASSERT_TRUE(scard_usb_acquire());
    TEST_ASSERT_FALSE(scard_usb_in_use());
    TEST_ASSERT_EQUAL_INT(0, mgr().registerCalls);

    // Release under a closed gate must not unregister anything either.
    scard_usb_release();
    TEST_ASSERT_EQUAL_INT(0, mgr().unregisterCalls);
}

static void test_gate_open_with_refs_registers_exactly_once() {
    TEST_ASSERT_TRUE(scard_usb_set_enabled(false));
    TEST_ASSERT_TRUE(scard_usb_acquire());
    TEST_ASSERT_TRUE(scard_usb_acquire());

    TEST_ASSERT_TRUE(scard_usb_set_enabled(true));
    TEST_ASSERT_EQUAL_INT(1, mgr().registerCalls);

    // Idempotent: enabling again does not re-register.
    TEST_ASSERT_TRUE(scard_usb_set_enabled(true));
    TEST_ASSERT_EQUAL_INT(1, mgr().registerCalls);

    scard_usb_release();
    scard_usb_release();
    TEST_ASSERT_EQUAL_INT(1, mgr().unregisterCalls);
}

static void test_gate_close_unregisters_but_keeps_refs() {
    TEST_ASSERT_TRUE(scard_usb_acquire());
    TEST_ASSERT_EQUAL_INT(1, mgr().registerCalls);

    TEST_ASSERT_TRUE(scard_usb_set_enabled(false));
    TEST_ASSERT_EQUAL_INT(1, mgr().unregisterCalls);
    TEST_ASSERT_FALSE(scard_usb_in_use());

    // Reopening restores the interface for the still-held reference.
    TEST_ASSERT_TRUE(scard_usb_set_enabled(true));
    TEST_ASSERT_EQUAL_INT(2, mgr().registerCalls);
    TEST_ASSERT_TRUE(scard_usb_in_use());

    scard_usb_release();
    TEST_ASSERT_EQUAL_INT(2, mgr().unregisterCalls);
}

static void test_gate_open_fails_when_budget_refuses() {
    TEST_ASSERT_TRUE(scard_usb_set_enabled(false));
    TEST_ASSERT_TRUE(scard_usb_acquire());

    mgr().registerResult = false;
    TEST_ASSERT_FALSE(scard_usb_set_enabled(true));
    TEST_ASSERT_FALSE(scard_usb_enabled());

    // Recovery once the budget frees up again.
    mgr().registerResult = true;
    TEST_ASSERT_TRUE(scard_usb_set_enabled(true));
    TEST_ASSERT_TRUE(scard_usb_enabled());
    scard_usb_release();
}

int main(int, char**) {
    UNITY_BEGIN();
    RUN_TEST(test_nested_acquires_share_one_registration);
    RUN_TEST(test_fixed_applets_follow_first_and_last_reference);
    RUN_TEST(test_extra_releases_are_ignored);
    RUN_TEST(test_refused_registration_still_counts_reference);
    RUN_TEST(test_next_acquire_retries_refused_registration);
    RUN_TEST(test_enable_retries_refused_registration_with_gate_open);
    RUN_TEST(test_failed_ccid_init_holds_no_reference);
    RUN_TEST(test_reacquire_after_full_release_reregisters);
    RUN_TEST(test_acquire_under_closed_gate_counts_without_registering);
    RUN_TEST(test_gate_open_with_refs_registers_exactly_once);
    RUN_TEST(test_gate_close_unregisters_but_keeps_refs);
    RUN_TEST(test_gate_open_fails_when_budget_refuses);
    return UNITY_END();
}
