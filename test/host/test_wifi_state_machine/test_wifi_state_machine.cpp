// Host unit tests for the WiFi station state machine (cdc_hal/WifiStateMachine.h)
// driven with a driver fake:
//   - connect, associate, address: one driver connect, state GOT_IP
//   - a failed first attempt retries MAX_RETRY times, then ends in
//     CONNECTION_FAILED and leaves the driver idle
//   - an address after the attempt deadline is ignored; the late link is dropped
//   - end() drops the link and no driver event reconnects
//   - a lost connection reconnects with doubling delays up to the cap
//   - begin() while connected changes nothing; while waiting to reconnect it
//     starts at once and ends in GOT_IP or CONNECTION_FAILED
//   - a scan hold drops a running association, defers every attempt and
//     restarts it after the release; a connected link stays up
//   - a rejected password is reported as AUTH through unspecific drops and the
//     deadline, but not on a network without a password; an impossible WPA
//     password fails without a connect
//   - wizard settings (security, static IPv4) reach the driver and the netif
// Run with: pio test -e native

#include <unity.h>

#include "cdc_hal/WifiStateMachine.h"
#include "cdc_os_ui/WifiHandlers.h"

#include <cstring>
#include <string>

using cdc::hal::WifiFailure;
using cdc::hal::WifiSecurity;
using cdc::hal::WifiState;
using cdc::hal::WifiStateMachine;

namespace {

constexpr uint32_t kAttemptMs = 15000;
constexpr uint32_t kFarFutureMs = 10u * 60u * 1000u;

// 192.168.2.10 / 192.168.2.1 / 255.255.255.0 in host order
constexpr uint32_t kStaticIp = 0xC0A8020Au;
constexpr uint32_t kGateway = 0xC0A80201u;
constexpr uint32_t kNetmask = 0xFFFFFF00u;

struct FakeLink : cdc::hal::WifiLink {
    int stationCalls = 0;
    int dhcpCalls = 0;
    int staticCalls = 0;
    int connectCalls = 0;
    int disconnectCalls = 0;
    bool acceptStation = true;
    std::string ssid;
    std::string password;
    WifiSecurity threshold = WifiSecurity::WPA2_PSK;
    uint32_t ip = 0;
    uint32_t gateway = 0;
    uint32_t netmask = 0;
    uint32_t dns = 0;

    bool setStation(const char* s, const char* p, WifiSecurity t) override {
        ++stationCalls;
        ssid = s;
        password = p;
        threshold = t;
        return acceptStation;
    }
    bool useDhcp() override {
        ++dhcpCalls;
        return true;
    }
    bool useStaticIp(uint32_t a, uint32_t g, uint32_t m, uint32_t d) override {
        ++staticCalls;
        ip = a;
        gateway = g;
        netmask = m;
        dns = d;
        return true;
    }
    bool connect() override {
        ++connectCalls;
        return true;
    }
    void disconnect() override { ++disconnectCalls; }
};

struct Fixture {
    FakeLink link;
    WifiStateMachine sm{link};
};

Fixture* g_f = nullptr;

cdc::ui::WifiConfig wpa2Dhcp() {
    cdc::ui::WifiConfig cfg;
    std::strcpy(cfg.ssid, "home");
    std::strcpy(cfg.password, "secret-passphrase");
    cfg.security = static_cast<uint8_t>(WifiSecurity::WPA2_PSK);
    cfg.useDhcp = true;
    cfg.valid = true;
    return cfg;
}

void connectUp(uint32_t nowMs) {
    const cdc::ui::WifiConfig cfg = wpa2Dhcp();
    TEST_ASSERT_TRUE(g_f->sm.begin(cfg.station(), nowMs, kAttemptMs));
    g_f->sm.onConnected();
    TEST_ASSERT_TRUE(g_f->sm.onGotIp());
    TEST_ASSERT_EQUAL(WifiState::GOT_IP, g_f->sm.state());
}

}  // namespace

void setUp() {
    g_f = new Fixture();
}

void tearDown() {
    delete g_f;
    g_f = nullptr;
}

static void test_connect_reaches_got_ip() {
    const cdc::ui::WifiConfig cfg = wpa2Dhcp();
    TEST_ASSERT_TRUE(g_f->sm.begin(cfg.station(), 0, kAttemptMs));
    TEST_ASSERT_EQUAL(WifiState::CONNECTING, g_f->sm.state());
    TEST_ASSERT_EQUAL(1, g_f->link.connectCalls);

    TEST_ASSERT_FALSE(g_f->sm.onGotIp());  // an address before association is not a link
    g_f->sm.onConnected();
    TEST_ASSERT_EQUAL(WifiState::CONNECTED, g_f->sm.state());
    TEST_ASSERT_TRUE(g_f->sm.onGotIp());
    TEST_ASSERT_EQUAL(WifiState::GOT_IP, g_f->sm.state());
    TEST_ASSERT_EQUAL(WifiFailure::NONE, g_f->sm.failure());
    TEST_ASSERT_EQUAL(1, g_f->link.connectCalls);
    TEST_ASSERT_EQUAL(0, g_f->link.disconnectCalls);
}

static void test_failed_first_attempt_leaves_driver_idle() {
    const cdc::ui::WifiConfig cfg = wpa2Dhcp();
    TEST_ASSERT_TRUE(g_f->sm.begin(cfg.station(), 0, kAttemptMs));
    for (uint8_t i = 0; i < WifiStateMachine::MAX_RETRY; ++i) {
        g_f->sm.onDisconnected(WifiFailure::NO_AP, 100u * i);
        TEST_ASSERT_EQUAL(WifiState::CONNECTING, g_f->sm.state());
    }
    TEST_ASSERT_EQUAL(1 + WifiStateMachine::MAX_RETRY, g_f->link.connectCalls);

    g_f->sm.onDisconnected(WifiFailure::NO_AP, 1000);
    TEST_ASSERT_EQUAL(WifiState::CONNECTION_FAILED, g_f->sm.state());
    TEST_ASSERT_EQUAL(WifiFailure::NO_AP, g_f->sm.failure());
    TEST_ASSERT_FALSE(g_f->sm.dropPending());

    g_f->sm.tick(kAttemptMs);
    g_f->sm.tick(kFarFutureMs);
    g_f->sm.onDisconnected(WifiFailure::OTHER, kFarFutureMs);
    TEST_ASSERT_EQUAL(1 + WifiStateMachine::MAX_RETRY, g_f->link.connectCalls);
    TEST_ASSERT_EQUAL(0, g_f->link.disconnectCalls);
    TEST_ASSERT_EQUAL(WifiState::CONNECTION_FAILED, g_f->sm.state());
}

static void test_address_after_deadline_is_ignored() {
    const cdc::ui::WifiConfig cfg = wpa2Dhcp();
    TEST_ASSERT_TRUE(g_f->sm.begin(cfg.station(), 0, kAttemptMs));
    g_f->sm.onConnected();
    g_f->sm.tick(kAttemptMs - 1);
    TEST_ASSERT_EQUAL(WifiState::CONNECTED, g_f->sm.state());

    g_f->sm.tick(kAttemptMs);
    TEST_ASSERT_EQUAL(WifiState::CONNECTION_FAILED, g_f->sm.state());
    TEST_ASSERT_EQUAL(WifiFailure::TIMEOUT, g_f->sm.failure());
    TEST_ASSERT_EQUAL(1, g_f->link.disconnectCalls);
    TEST_ASSERT_TRUE(g_f->sm.dropPending());

    TEST_ASSERT_FALSE(g_f->sm.onGotIp());
    g_f->sm.onConnected();
    TEST_ASSERT_EQUAL(WifiState::CONNECTION_FAILED, g_f->sm.state());

    g_f->sm.onDisconnected(WifiFailure::OTHER, kAttemptMs + 10);
    TEST_ASSERT_FALSE(g_f->sm.dropPending());
    TEST_ASSERT_EQUAL(WifiState::CONNECTION_FAILED, g_f->sm.state());
    TEST_ASSERT_EQUAL(1, g_f->link.connectCalls);
}

static void test_end_does_not_reconnect() {
    connectUp(0);
    g_f->sm.end();
    TEST_ASSERT_EQUAL(WifiState::DISCONNECTED, g_f->sm.state());
    TEST_ASSERT_EQUAL(1, g_f->link.disconnectCalls);
    TEST_ASSERT_TRUE(g_f->sm.dropPending());

    g_f->sm.onDisconnected(WifiFailure::OTHER, 100);
    TEST_ASSERT_FALSE(g_f->sm.dropPending());
    g_f->sm.tick(kFarFutureMs);
    TEST_ASSERT_EQUAL(1, g_f->link.connectCalls);
    TEST_ASSERT_EQUAL(WifiState::DISCONNECTED, g_f->sm.state());
}

static void test_lost_link_reconnects_with_doubling_delay() {
    connectUp(0);
    uint32_t now = 1000;
    uint32_t expectedDelay = WifiStateMachine::RECONNECT_FIRST_MS;
    int connects = g_f->link.connectCalls;

    for (int drop = 0; drop < 12; ++drop) {
        g_f->sm.onDisconnected(WifiFailure::AUTH, now);
        TEST_ASSERT_EQUAL(WifiState::CONNECTING, g_f->sm.state());
        TEST_ASSERT_EQUAL(connects, g_f->link.connectCalls);

        g_f->sm.tick(now + expectedDelay - 1);
        TEST_ASSERT_EQUAL(connects, g_f->link.connectCalls);
        now += expectedDelay;
        g_f->sm.tick(now);
        TEST_ASSERT_EQUAL(++connects, g_f->link.connectCalls);

        expectedDelay = (expectedDelay * 2 > WifiStateMachine::RECONNECT_MAX_MS)
                            ? WifiStateMachine::RECONNECT_MAX_MS
                            : expectedDelay * 2;
    }
    TEST_ASSERT_EQUAL(WifiStateMachine::RECONNECT_MAX_MS, expectedDelay);

    g_f->sm.onConnected();
    TEST_ASSERT_TRUE(g_f->sm.onGotIp());
    g_f->sm.onDisconnected(WifiFailure::OTHER, now);
    g_f->sm.tick(now + WifiStateMachine::RECONNECT_FIRST_MS);
    TEST_ASSERT_EQUAL(++connects, g_f->link.connectCalls);
}

static void test_reconnect_without_address_is_dropped_and_retried() {
    connectUp(0);
    g_f->sm.onDisconnected(WifiFailure::OTHER, 100);
    g_f->sm.tick(100 + WifiStateMachine::RECONNECT_FIRST_MS);
    const uint32_t started = 100 + WifiStateMachine::RECONNECT_FIRST_MS;
    g_f->sm.onConnected();

    g_f->sm.tick(started + kAttemptMs);
    TEST_ASSERT_EQUAL(1, g_f->link.disconnectCalls);
    TEST_ASSERT_EQUAL(WifiState::CONNECTING, g_f->sm.state());
    TEST_ASSERT_EQUAL(WifiFailure::TIMEOUT, g_f->sm.failure());

    const int connects = g_f->link.connectCalls;
    g_f->sm.onDisconnected(WifiFailure::OTHER, started + kAttemptMs + 5);  // late event of the drop
    TEST_ASSERT_EQUAL(connects, g_f->link.connectCalls);
    g_f->sm.tick(started + kAttemptMs + 2 * WifiStateMachine::RECONNECT_FIRST_MS);
    TEST_ASSERT_EQUAL(connects + 1, g_f->link.connectCalls);
}

static void test_lost_address_is_retried_after_deadline() {
    connectUp(0);
    g_f->sm.onLostIp(500);
    TEST_ASSERT_EQUAL(WifiState::CONNECTED, g_f->sm.state());
    g_f->sm.tick(500 + kAttemptMs - 1);
    TEST_ASSERT_EQUAL(0, g_f->link.disconnectCalls);
    g_f->sm.tick(500 + kAttemptMs);
    TEST_ASSERT_EQUAL(1, g_f->link.disconnectCalls);
    TEST_ASSERT_EQUAL(WifiState::CONNECTING, g_f->sm.state());
}

static void test_begin_while_connected_changes_nothing() {
    connectUp(0);
    const cdc::ui::WifiConfig cfg = wpa2Dhcp();
    TEST_ASSERT_TRUE(g_f->sm.begin(cfg.station(), 50, kAttemptMs));
    TEST_ASSERT_EQUAL(1, g_f->link.stationCalls);
    TEST_ASSERT_EQUAL(1, g_f->link.connectCalls);
    TEST_ASSERT_EQUAL(WifiState::GOT_IP, g_f->sm.state());
}

static void test_begin_while_waiting_to_reconnect_starts_now_and_can_fail() {
    connectUp(0);
    g_f->sm.onDisconnected(WifiFailure::OTHER, 100);
    const cdc::ui::WifiConfig cfg = wpa2Dhcp();
    TEST_ASSERT_TRUE(g_f->sm.begin(cfg.station(), 200, kAttemptMs));
    TEST_ASSERT_EQUAL(2, g_f->link.connectCalls);
    TEST_ASSERT_EQUAL(1, g_f->link.stationCalls);

    g_f->sm.tick(200 + kAttemptMs);
    TEST_ASSERT_EQUAL(WifiState::CONNECTION_FAILED, g_f->sm.state());
    g_f->sm.tick(kFarFutureMs);
    TEST_ASSERT_EQUAL(2, g_f->link.connectCalls);
}

static void test_deadline_survives_clock_wrap() {
    const uint32_t start = 0xFFFFF000u;
    const cdc::ui::WifiConfig cfg = wpa2Dhcp();
    TEST_ASSERT_TRUE(g_f->sm.begin(cfg.station(), start, kAttemptMs));
    g_f->sm.tick(start + kAttemptMs - 1);
    TEST_ASSERT_EQUAL(WifiState::CONNECTING, g_f->sm.state());
    g_f->sm.tick(start + kAttemptMs);
    TEST_ASSERT_EQUAL(WifiState::CONNECTION_FAILED, g_f->sm.state());
}

static void test_scan_hold_pauses_association_and_resumes_after_release() {
    const cdc::ui::WifiConfig cfg = wpa2Dhcp();
    TEST_ASSERT_TRUE(g_f->sm.begin(cfg.station(), 0, kAttemptMs));
    g_f->sm.holdForScan(500);
    TEST_ASSERT_EQUAL(1, g_f->link.disconnectCalls);
    TEST_ASSERT_TRUE(g_f->sm.dropPending());
    TEST_ASSERT_EQUAL(WifiState::CONNECTING, g_f->sm.state());

    g_f->sm.onDisconnected(WifiFailure::OTHER, 600);  // event of the drop
    TEST_ASSERT_FALSE(g_f->sm.dropPending());
    g_f->sm.tick(kAttemptMs + 1000);  // past the old deadline, still held
    TEST_ASSERT_EQUAL(1, g_f->link.connectCalls);
    TEST_ASSERT_EQUAL(WifiState::CONNECTING, g_f->sm.state());

    g_f->sm.releaseScan();
    const uint32_t resumed = kAttemptMs + 1250;
    g_f->sm.tick(resumed);
    TEST_ASSERT_EQUAL(2, g_f->link.connectCalls);
    g_f->sm.tick(resumed + kAttemptMs - 1);  // fresh deadline
    TEST_ASSERT_EQUAL(WifiState::CONNECTING, g_f->sm.state());
    g_f->sm.onConnected();
    TEST_ASSERT_TRUE(g_f->sm.onGotIp());
}

static void test_scan_hold_defers_retries_and_keeps_a_connected_link() {
    connectUp(0);
    g_f->sm.holdForScan(100);
    TEST_ASSERT_EQUAL(0, g_f->link.disconnectCalls);
    TEST_ASSERT_EQUAL(WifiState::GOT_IP, g_f->sm.state());

    g_f->sm.onDisconnected(WifiFailure::OTHER, 200);  // link lost during the scan
    g_f->sm.tick(200 + kFarFutureMs);
    TEST_ASSERT_EQUAL(1, g_f->link.connectCalls);
    g_f->sm.releaseScan();
    g_f->sm.tick(200 + kFarFutureMs);
    TEST_ASSERT_EQUAL(2, g_f->link.connectCalls);

    g_f->sm.end();
    g_f->sm.holdForScan(300);
    TEST_ASSERT_TRUE(g_f->sm.begin(wpa2Dhcp().station(), 400, kAttemptMs));
    TEST_ASSERT_EQUAL(2, g_f->link.connectCalls);  // a new session waits for the release too
    g_f->sm.releaseScan();
    g_f->sm.tick(500);
    TEST_ASSERT_EQUAL(3, g_f->link.connectCalls);
}

static void test_rejected_settings_fail_without_connect() {
    g_f->link.acceptStation = false;
    const cdc::ui::WifiConfig cfg = wpa2Dhcp();
    TEST_ASSERT_FALSE(g_f->sm.begin(cfg.station(), 0, kAttemptMs));
    TEST_ASSERT_EQUAL(WifiState::CONNECTION_FAILED, g_f->sm.state());
    TEST_ASSERT_EQUAL(0, g_f->link.connectCalls);
}

static void test_auth_failure_outlasts_drops_and_deadline() {
    const cdc::ui::WifiConfig cfg = wpa2Dhcp();
    TEST_ASSERT_TRUE(g_f->sm.begin(cfg.station(), 0, kAttemptMs));
    g_f->sm.onDisconnected(WifiFailure::AUTH, 4000);
    g_f->sm.onDisconnected(WifiFailure::OTHER, 8000);
    g_f->sm.tick(kAttemptMs);
    TEST_ASSERT_EQUAL(WifiState::CONNECTION_FAILED, g_f->sm.state());
    TEST_ASSERT_EQUAL(WifiFailure::AUTH, g_f->sm.failure());
}

static void test_auth_failure_outlasts_last_retry() {
    const cdc::ui::WifiConfig cfg = wpa2Dhcp();
    TEST_ASSERT_TRUE(g_f->sm.begin(cfg.station(), 0, kAttemptMs));
    g_f->sm.onDisconnected(WifiFailure::AUTH, 100);
    for (uint8_t i = 0; i < WifiStateMachine::MAX_RETRY; ++i) g_f->sm.onDisconnected(WifiFailure::OTHER, 200);
    TEST_ASSERT_EQUAL(WifiState::CONNECTION_FAILED, g_f->sm.state());
    TEST_ASSERT_EQUAL(WifiFailure::AUTH, g_f->sm.failure());
}

static void test_missing_address_after_auth_retry_is_a_timeout() {
    const cdc::ui::WifiConfig cfg = wpa2Dhcp();
    TEST_ASSERT_TRUE(g_f->sm.begin(cfg.station(), 0, kAttemptMs));
    g_f->sm.onDisconnected(WifiFailure::AUTH, 4000);
    g_f->sm.onConnected();
    g_f->sm.tick(kAttemptMs);
    TEST_ASSERT_EQUAL(WifiFailure::TIMEOUT, g_f->sm.failure());
}

static void test_open_network_never_reports_a_rejected_password() {
    cdc::ui::WifiConfig cfg = wpa2Dhcp();
    cfg.password[0] = '\0';
    cfg.security = static_cast<uint8_t>(WifiSecurity::OPEN);
    TEST_ASSERT_TRUE(g_f->sm.begin(cfg.station(), 0, kAttemptMs));
    for (uint8_t i = 0; i <= WifiStateMachine::MAX_RETRY; ++i) g_f->sm.onDisconnected(WifiFailure::AUTH, 100);
    TEST_ASSERT_EQUAL(WifiState::CONNECTION_FAILED, g_f->sm.state());
    TEST_ASSERT_EQUAL(WifiFailure::OTHER, g_f->sm.failure());
}

static void test_too_short_wpa_password_fails_without_connect() {
    cdc::ui::WifiConfig cfg = wpa2Dhcp();
    std::strcpy(cfg.password, "1234567");
    TEST_ASSERT_FALSE(g_f->sm.begin(cfg.station(), 0, kAttemptMs));
    TEST_ASSERT_EQUAL(WifiState::CONNECTION_FAILED, g_f->sm.state());
    TEST_ASSERT_EQUAL(WifiFailure::AUTH, g_f->sm.failure());
    TEST_ASSERT_EQUAL(0, g_f->link.connectCalls);
}

static void test_wizard_open_network_sets_open_threshold() {
    cdc::ui::WifiConfig cfg;
    std::strcpy(cfg.ssid, "congress");
    cfg.security = static_cast<uint8_t>(WifiSecurity::OPEN);
    cfg.useDhcp = true;
    cfg.valid = true;

    TEST_ASSERT_TRUE(g_f->sm.begin(cfg.station(), 0, kAttemptMs));
    TEST_ASSERT_EQUAL_STRING("congress", g_f->link.ssid.c_str());
    TEST_ASSERT_EQUAL_STRING("", g_f->link.password.c_str());
    TEST_ASSERT_EQUAL(WifiSecurity::OPEN, g_f->link.threshold);
    TEST_ASSERT_EQUAL(1, g_f->link.dhcpCalls);
    TEST_ASSERT_EQUAL(0, g_f->link.staticCalls);
}

static void test_wizard_security_and_static_ip_reach_driver_and_netif() {
    cdc::ui::WifiConfig cfg = wpa2Dhcp();
    cfg.security = static_cast<uint8_t>(WifiSecurity::WPA3_PSK);
    cfg.useDhcp = false;
    cfg.staticIp = kStaticIp;
    cfg.gateway = kGateway;
    cfg.netmask = kNetmask;

    TEST_ASSERT_TRUE(g_f->sm.begin(cfg.station(), 0, kAttemptMs));
    TEST_ASSERT_EQUAL(WifiSecurity::WPA3_PSK, g_f->link.threshold);
    TEST_ASSERT_EQUAL_STRING("secret-passphrase", g_f->link.password.c_str());
    TEST_ASSERT_EQUAL(0, g_f->link.dhcpCalls);
    TEST_ASSERT_EQUAL(1, g_f->link.staticCalls);
    TEST_ASSERT_EQUAL_HEX32(kStaticIp, g_f->link.ip);
    TEST_ASSERT_EQUAL_HEX32(kGateway, g_f->link.gateway);
    TEST_ASSERT_EQUAL_HEX32(kNetmask, g_f->link.netmask);
    TEST_ASSERT_EQUAL_HEX32(kGateway, g_f->link.dns);
    TEST_ASSERT_EQUAL(1, g_f->link.connectCalls);
}

int main(int, char**) {
    UNITY_BEGIN();
    RUN_TEST(test_connect_reaches_got_ip);
    RUN_TEST(test_failed_first_attempt_leaves_driver_idle);
    RUN_TEST(test_address_after_deadline_is_ignored);
    RUN_TEST(test_end_does_not_reconnect);
    RUN_TEST(test_lost_link_reconnects_with_doubling_delay);
    RUN_TEST(test_reconnect_without_address_is_dropped_and_retried);
    RUN_TEST(test_lost_address_is_retried_after_deadline);
    RUN_TEST(test_begin_while_connected_changes_nothing);
    RUN_TEST(test_begin_while_waiting_to_reconnect_starts_now_and_can_fail);
    RUN_TEST(test_deadline_survives_clock_wrap);
    RUN_TEST(test_scan_hold_pauses_association_and_resumes_after_release);
    RUN_TEST(test_scan_hold_defers_retries_and_keeps_a_connected_link);
    RUN_TEST(test_rejected_settings_fail_without_connect);
    RUN_TEST(test_auth_failure_outlasts_drops_and_deadline);
    RUN_TEST(test_auth_failure_outlasts_last_retry);
    RUN_TEST(test_missing_address_after_auth_retry_is_a_timeout);
    RUN_TEST(test_open_network_never_reports_a_rejected_password);
    RUN_TEST(test_too_short_wpa_password_fails_without_connect);
    RUN_TEST(test_wizard_open_network_sets_open_threshold);
    RUN_TEST(test_wizard_security_and_static_ip_reach_driver_and_netif);
    return UNITY_END();
}
