/**
 * \file
 * \brief Host unit test of the CTAPHID transport (CTAP 2.1 11.2).
 *
 * Compiles the REAL firmware source components/mod_fido2/src/ctaphid.cpp. The
 * layers around it are stubs in this file: CTAP2 command processing and the
 * host it is told about, U2F, the USB write for keepalives and the backlight wink.
 * Packets go in through ctaphid_process_packet(), responses come out through
 * ctaphid_get_response_packet() and ctaphid_response_packet_sent() as the
 * processing task drives them.
 */

#include "../../../components/mod_fido2/src/ctaphid.cpp"

#include <cstdint>
#include <cstring>
#include <vector>
#include <unity.h>

TickType_t g_ticks = 0;

// --- Stubs of the surrounding layers ---

namespace cdc::hal {
void winkBacklight(uint8_t, uint16_t) {}
}

namespace cdc::mod_fido2 {
bool fido2_usb_write(const uint8_t*) { return true; }
}

bool fido2_transport_valid(void) { return true; }

/** \brief Host named by the last ctap2_begin_request(). */
static const ctap_transport_t* s_transport = nullptr;
static uint32_t s_session = 0;
static uint32_t s_channel = 0;
void ctap2_begin_request(const ctap_transport_t* transport, uint32_t session, uint32_t channel) {
    s_transport = transport;
    s_session = session;
    s_channel = channel;
}
bool ctap2_is_cancelled(void) { return s_transport->cancelled(); }

/** \brief Behaviour of the stubbed ctap2_process_command(). */
static struct {
    unsigned calls;
    uint16_t reported_len;          // 0: one status byte
    const uint8_t* cancel_packet;   // delivered by the USB device task while processing
    bool cancelled_seen;
} s_cbor = {};

uint8_t ctap2_process_command(const uint8_t*, uint16_t, uint8_t* response, uint16_t* response_len) {
    s_cbor.calls++;
    if (s_cbor.cancel_packet) {
        TEST_ASSERT_TRUE(ctaphid_take_cancel(s_cbor.cancel_packet));
    }
    s_cbor.cancelled_seen = ctap2_is_cancelled();
    response[0] = s_cbor.cancelled_seen ? CTAP2_ERR_KEEPALIVE_CANCEL : CTAP2_OK;
    *response_len = s_cbor.reported_len ? s_cbor.reported_len : 1;
    return response[0];
}

static uint16_t s_u2f_len = 2;
uint16_t u2f_process_apdu(const uint8_t*, uint16_t, uint8_t* response, uint16_t) {
    response[0] = 0x90;
    response[1] = 0x00;
    return s_u2f_len;
}

// --- Packet helpers ---

static constexpr uint8_t NONCE[CTAPHID_INIT_NONCE_SIZE] = {1, 2, 3, 4, 5, 6, 7, 8};

static void put_cid(uint8_t* p, uint32_t cid) {
    p[0] = cid >> 24;
    p[1] = cid >> 16;
    p[2] = cid >> 8;
    p[3] = cid;
}

static uint32_t get_cid(const uint8_t* p) {
    return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) | ((uint32_t)p[2] << 8) | p[3];
}

/** \brief Sends an initialization packet carrying up to 57 payload bytes. */
static void send_init(uint32_t cid, uint8_t cmd, uint16_t bcnt, const uint8_t* data = nullptr,
                      uint16_t len = 0) {
    uint8_t p[CTAPHID_PACKET_SIZE] = {};
    put_cid(p, cid);
    p[4] = cmd | 0x80;
    p[5] = bcnt >> 8;
    p[6] = bcnt & 0xFF;
    if (data) memcpy(p + 7, data, len);
    TEST_ASSERT_TRUE(ctaphid_process_packet(p));
}

static void send_cont(uint32_t cid, uint8_t seq) {
    uint8_t p[CTAPHID_PACKET_SIZE] = {};
    put_cid(p, cid);
    p[4] = seq;
    TEST_ASSERT_TRUE(ctaphid_process_packet(p));
}

/** \brief One response as the host reassembles it. */
struct Response {
    uint32_t cid = 0;
    uint8_t cmd = 0;
    std::vector<uint8_t> data;
};

/** \brief Collects every pending response packet into messages. */
static std::vector<Response> drain() {
    std::vector<Response> out;
    uint8_t p[CTAPHID_PACKET_SIZE];
    uint16_t expected = 0;
    while (ctaphid_get_response_packet(p)) {
        if (p[4] & 0x80) {
            Response r;
            r.cid = get_cid(p);
            r.cmd = p[4] & 0x7F;
            expected = (uint16_t)((p[5] << 8) | p[6]);
            const uint16_t n = expected < CTAPHID_INIT_DATA ? expected : CTAPHID_INIT_DATA;
            r.data.assign(p + 7, p + 7 + n);
            out.push_back(r);
        } else {
            TEST_ASSERT_FALSE(out.empty());
            const uint16_t left = expected - out.back().data.size();
            const uint16_t n = left < CTAPHID_CONT_DATA ? left : CTAPHID_CONT_DATA;
            out.back().data.insert(out.back().data.end(), p + 5, p + 5 + n);
        }
        ctaphid_response_packet_sent();
    }
    return out;
}

static void expect_error(const std::vector<Response>& r, uint32_t cid, uint8_t code) {
    TEST_ASSERT_EQUAL_size_t(1, r.size());
    TEST_ASSERT_EQUAL_HEX32(cid, r[0].cid);
    TEST_ASSERT_EQUAL_HEX8(CTAPHID_ERROR, r[0].cmd);
    TEST_ASSERT_EQUAL_size_t(1, r[0].data.size());
    TEST_ASSERT_EQUAL_HEX8(code, r[0].data[0]);
}

/** \brief Allocates a channel through INIT on the broadcast CID and returns it. */
static uint32_t open_channel() {
    send_init(CTAPHID_BROADCAST_CID, CTAPHID_INIT, sizeof(NONCE), NONCE, sizeof(NONCE));
    auto r = drain();
    TEST_ASSERT_EQUAL_size_t(1, r.size());
    TEST_ASSERT_EQUAL_HEX32(CTAPHID_BROADCAST_CID, r[0].cid);
    TEST_ASSERT_EQUAL_HEX8(CTAPHID_INIT, r[0].cmd);
    TEST_ASSERT_EQUAL_size_t(CTAPHID_INIT_RESPONSE_SIZE, r[0].data.size());
    TEST_ASSERT_EQUAL_MEMORY(NONCE, r[0].data.data(), sizeof(NONCE));
    return get_cid(r[0].data.data() + sizeof(NONCE));
}

static void cancel_packet(uint32_t cid, uint8_t* p) {
    memset(p, 0, CTAPHID_PACKET_SIZE);
    put_cid(p, cid);
    p[4] = CTAPHID_CANCEL | 0x80;
}

void setUp(void) {
    g_ticks = 0;
    s_cancelled = false;
    s_cbor = {};
    s_u2f_len = 2;
    TEST_ASSERT_TRUE(ctaphid_init());
}

void tearDown(void) {}

// --- CTAPHID_CANCEL (11.2.9.1.5) ---

static void test_cancel_on_processing_cid_cancels_request(void) {
    const uint32_t cid = open_channel();
    uint8_t cancel[CTAPHID_PACKET_SIZE];
    cancel_packet(cid, cancel);
    s_cbor.cancel_packet = cancel;
    const uint8_t cmd = 0x01;
    send_init(cid, CTAPHID_CBOR, 1, &cmd, 1);
    TEST_ASSERT_TRUE(s_cbor.cancelled_seen);
    TEST_ASSERT_EQUAL_UINT32(CTAP_SESSION_HID, s_session);
    TEST_ASSERT_EQUAL_HEX32(cid, s_channel);
    auto r = drain();
    TEST_ASSERT_EQUAL_size_t(1, r.size());
    TEST_ASSERT_EQUAL_HEX8(CTAPHID_CBOR, r[0].cmd);
    TEST_ASSERT_EQUAL_HEX8(CTAP2_ERR_KEEPALIVE_CANCEL, r[0].data[0]);
}

static void test_cancel_on_other_cid_is_ignored(void) {
    const uint32_t a = open_channel();
    const uint32_t b = open_channel();
    uint8_t cancel[CTAPHID_PACKET_SIZE];
    cancel_packet(b, cancel);
    s_cbor.cancel_packet = cancel;
    const uint8_t cmd = 0x01;
    send_init(a, CTAPHID_CBOR, 1, &cmd, 1);
    TEST_ASSERT_FALSE(s_cbor.cancelled_seen);
}

static void test_cancel_while_idle_is_taken_and_never_answered(void) {
    const uint32_t cid = open_channel();
    uint8_t cancel[CTAPHID_PACKET_SIZE];
    cancel_packet(cid, cancel);
    TEST_ASSERT_TRUE(ctaphid_take_cancel(cancel));
    TEST_ASSERT_FALSE(s_cancelled);
    TEST_ASSERT_TRUE(drain().empty());

    // The next request on the channel is answered normally.
    const uint8_t cmd = 0x04;
    send_init(cid, CTAPHID_CBOR, 1, &cmd, 1);
    auto r = drain();
    TEST_ASSERT_EQUAL_size_t(1, r.size());
    TEST_ASSERT_EQUAL_HEX8(CTAP2_OK, r[0].data[0]);
}

static void test_other_packets_are_not_taken(void) {
    uint8_t p[CTAPHID_PACKET_SIZE] = {};
    put_cid(p, 1);
    p[4] = CTAPHID_PING | 0x80;
    TEST_ASSERT_FALSE(ctaphid_take_cancel(p));
    p[4] = CTAPHID_CANCEL;  // continuation packet with SEQ 0x11
    TEST_ASSERT_FALSE(ctaphid_take_cancel(p));
}

// --- Reset on stop and re-enumeration ---

static void test_reset_drops_channels_and_responses(void) {
    const uint32_t cid = open_channel();
    const uint8_t ping[4] = {'p', 'i', 'n', 'g'};
    send_init(cid, CTAPHID_PING, sizeof(ping), ping, sizeof(ping));
    ctaphid_reset();
    TEST_ASSERT_TRUE(drain().empty());
    send_init(cid, CTAPHID_PING, sizeof(ping), ping, sizeof(ping));
    expect_error(drain(), cid, CTAPHID_ERR_INVALID_CHANNEL);
}

// --- Channels (11.2.3, 11.2.5, 11.2.9.1.3) ---

static void test_spurious_continuation_is_ignored(void) {
    send_cont(0x12345678, 0);
    TEST_ASSERT_TRUE(drain().empty());
    const uint8_t cmd = 0x04;
    send_init(0x12345678, CTAPHID_CBOR, 1, &cmd, 1);
    expect_error(drain(), 0x12345678, CTAPHID_ERR_INVALID_CHANNEL);
    TEST_ASSERT_EQUAL_UINT(0, s_cbor.calls);
}

static void test_init_only_on_broadcast_allocates(void) {
    send_init(0xCAFE0001, CTAPHID_INIT, sizeof(NONCE), NONCE, sizeof(NONCE));
    expect_error(drain(), 0xCAFE0001, CTAPHID_ERR_INVALID_CHANNEL);
    send_init(0, CTAPHID_INIT, sizeof(NONCE), NONCE, sizeof(NONCE));
    expect_error(drain(), 0, CTAPHID_ERR_INVALID_CHANNEL);
    send_init(CTAPHID_BROADCAST_CID, CTAPHID_INIT, 7, NONCE, 7);
    expect_error(drain(), CTAPHID_BROADCAST_CID, CTAPHID_ERR_INVALID_LEN);
}

static void test_allocated_cids_are_unique(void) {
    uint32_t seen[2 * CTAPHID_MAX_CHANNELS];
    for (int i = 0; i < 2 * CTAPHID_MAX_CHANNELS; i++) {
        seen[i] = open_channel();
        TEST_ASSERT_NOT_EQUAL(0u, seen[i]);
        TEST_ASSERT_NOT_EQUAL(CTAPHID_BROADCAST_CID, seen[i]);
        for (int j = 0; j < i; j++) TEST_ASSERT_NOT_EQUAL(seen[j], seen[i]);
    }
}

static void test_fresh_channel_is_not_evicted_first(void) {
    const uint8_t ping[1] = {0x55};
    uint32_t cids[CTAPHID_MAX_CHANNELS];
    g_ticks = 10;
    cids[0] = open_channel();
    g_ticks = 20;
    send_init(cids[0], CTAPHID_PING, 1, ping, 1);
    drain();
    for (int i = 1; i < CTAPHID_MAX_CHANNELS; i++) {
        g_ticks = 30 + 10 * i;
        cids[i] = open_channel();  // allocated, not used yet
    }
    g_ticks = 200;
    open_channel();  // the table is full: evicts the least recently active channel
    send_init(cids[0], CTAPHID_PING, 1, ping, 1);
    expect_error(drain(), cids[0], CTAPHID_ERR_INVALID_CHANNEL);
    for (int i = 1; i < CTAPHID_MAX_CHANNELS; i++) {
        send_init(cids[i], CTAPHID_PING, 1, ping, 1);
        auto r = drain();
        TEST_ASSERT_EQUAL_size_t(1, r.size());
        TEST_ASSERT_EQUAL_HEX8(CTAPHID_PING, r[0].cmd);
    }
}

static void test_resync_aborts_transaction(void) {
    const uint32_t cid = open_channel();
    send_init(cid, CTAPHID_PING, 100);  // first of two packets
    send_init(cid, CTAPHID_INIT, sizeof(NONCE), NONCE, sizeof(NONCE));
    auto r = drain();
    TEST_ASSERT_EQUAL_size_t(1, r.size());
    TEST_ASSERT_EQUAL_HEX32(cid, r[0].cid);
    TEST_ASSERT_EQUAL_HEX32(cid, get_cid(r[0].data.data() + sizeof(NONCE)));
    const uint8_t ping[4] = {'a', 'b', 'c', 'd'};
    send_init(cid, CTAPHID_PING, sizeof(ping), ping, sizeof(ping));
    r = drain();
    TEST_ASSERT_EQUAL_size_t(1, r.size());
    TEST_ASSERT_EQUAL_HEX8(CTAPHID_PING, r[0].cmd);
}

static void test_second_channel_is_busy_while_one_assembles(void) {
    const uint32_t a = open_channel();
    const uint32_t b = open_channel();
    send_init(a, CTAPHID_PING, 100);
    send_init(b, CTAPHID_PING, 1);
    expect_error(drain(), b, CTAPHID_ERR_CHANNEL_BUSY);
    send_cont(a, 0);
    auto r = drain();
    TEST_ASSERT_EQUAL_size_t(1, r.size());
    TEST_ASSERT_EQUAL_HEX32(a, r[0].cid);
    TEST_ASSERT_EQUAL_size_t(100, r[0].data.size());
}

// --- Response lengths and the send path ---

static void test_cbor_length_beyond_buffer_is_refused(void) {
    const uint32_t cid = open_channel();
    s_cbor.reported_len = CTAPHID_MAX_MSG_SIZE + 1;
    const uint8_t cmd = 0x04;
    send_init(cid, CTAPHID_CBOR, 1, &cmd, 1);
    auto r = drain();
    TEST_ASSERT_EQUAL_size_t(1, r.size());
    TEST_ASSERT_EQUAL_size_t(1, r[0].data.size());
    TEST_ASSERT_EQUAL_HEX8(CTAP2_ERR_OTHER, r[0].data[0]);
}

static void test_u2f_length_beyond_buffer_is_refused(void) {
    const uint32_t cid = open_channel();
    s_u2f_len = U2F_MAX_RESPONSE_SIZE + 1;
    const uint8_t apdu[4] = {0x00, 0x03, 0x00, 0x00};
    send_init(cid, CTAPHID_MSG, sizeof(apdu), apdu, sizeof(apdu));
    auto r = drain();
    TEST_ASSERT_EQUAL_size_t(1, r.size());
    TEST_ASSERT_EQUAL_size_t(2, r[0].data.size());
    TEST_ASSERT_EQUAL_HEX8(U2F_SW_WTF >> 8, r[0].data[0]);
    TEST_ASSERT_EQUAL_HEX8(U2F_SW_WTF & 0xFF, r[0].data[1]);
}

static void test_unsent_fragment_is_offered_again(void) {
    const uint32_t cid = open_channel();
    uint8_t ping[100];
    for (unsigned i = 0; i < sizeof(ping); i++) ping[i] = (uint8_t)i;
    send_init(cid, CTAPHID_PING, sizeof(ping), ping, CTAPHID_INIT_DATA);
    send_cont(cid, 0);  // payload of the continuation is irrelevant for the check below
    uint8_t first[CTAPHID_PACKET_SIZE], again[CTAPHID_PACKET_SIZE];
    TEST_ASSERT_TRUE(ctaphid_get_response_packet(first));
    TEST_ASSERT_TRUE(ctaphid_get_response_packet(again));  // write failed, nothing confirmed
    TEST_ASSERT_EQUAL_MEMORY(first, again, CTAPHID_PACKET_SIZE);
    ctaphid_response_packet_sent();
    TEST_ASSERT_TRUE(ctaphid_get_response_packet(again));
    TEST_ASSERT_EQUAL_HEX8(0, again[4]);  // SEQ 0 follows the initialization packet
}

static void test_dropped_response_is_gone(void) {
    const uint32_t cid = open_channel();
    uint8_t ping[100] = {};
    send_init(cid, CTAPHID_PING, sizeof(ping), ping, CTAPHID_INIT_DATA);
    send_cont(cid, 0);
    uint8_t p[CTAPHID_PACKET_SIZE];
    TEST_ASSERT_TRUE(ctaphid_get_response_packet(p));
    ctaphid_response_packet_sent();
    ctaphid_drop_response();
    TEST_ASSERT_FALSE(ctaphid_get_response_packet(p));
}

int main(int, char**) {
    UNITY_BEGIN();
    RUN_TEST(test_cancel_on_processing_cid_cancels_request);
    RUN_TEST(test_cancel_on_other_cid_is_ignored);
    RUN_TEST(test_cancel_while_idle_is_taken_and_never_answered);
    RUN_TEST(test_other_packets_are_not_taken);
    RUN_TEST(test_reset_drops_channels_and_responses);
    RUN_TEST(test_spurious_continuation_is_ignored);
    RUN_TEST(test_init_only_on_broadcast_allocates);
    RUN_TEST(test_allocated_cids_are_unique);
    RUN_TEST(test_fresh_channel_is_not_evicted_first);
    RUN_TEST(test_resync_aborts_transaction);
    RUN_TEST(test_second_channel_is_busy_while_one_assembles);
    RUN_TEST(test_cbor_length_beyond_buffer_is_refused);
    RUN_TEST(test_u2f_length_beyond_buffer_is_refused);
    RUN_TEST(test_unsent_fragment_is_offered_again);
    RUN_TEST(test_dropped_response_is_gone);
    return UNITY_END();
}
