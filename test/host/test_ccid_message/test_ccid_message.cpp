// Host unit tests for the CCID message layer (cdc_scard/ccid.cpp) against CCID 1.1:
//   - slot state: inactive until IccPowerOn, after IccPowerOff and after a bus reset
//   - bSlot, dwLength and wLevelParameter errors name the field offset in bError
//   - every message is answered with the response type CCID 1.1 section 6.2 assigns
//   - GetParameters reports the ATR's T=1 values, the ATR carries the shared historical bytes
//   - an applet response length outside 2..resp_max never reaches the host
//   - a virtual card removal reports "no card", resets the card and ends by itself
//   - time extension requests and the abort procedure (CCID 1.1 sections 6.2.1, 5.3.1, 6.1.13)
// Run with: pio test -e native

#include <unity.h>

#include <cstdint>
#include <cstring>
#include <vector>

#include "../../../components/cdc_scard/src/ccid.cpp"

// Stubs for declarations pulled in by ccid.cpp and scard.cpp.
extern "C" void log_write(log_level_t, const char*, const char*, ...) {}
int64_t g_now_us = 0;
extern "C" bool ccid_driver_start(void) { return true; }
extern "C" bool usb_applets_locked(void) { return false; }
extern "C" uint32_t usb_applets_lock_count(void) { return 0; }
extern "C" void feedback_report(feedback_service_t, feedback_op_t, feedback_result_t) {}

static constexpr size_t RESP_MAX = CCID_MAX_RESPONSE_LENGTH;
static constexpr uint8_t STATUS_FAILED_ACTIVE = CCID_CMD_STATUS_FAILED | CCID_ICC_PRESENT_ACTIVE;
static constexpr uint8_t STATUS_FAILED_INACTIVE = CCID_CMD_STATUS_FAILED | CCID_ICC_PRESENT_INACTIVE;

// Stub applet: answers 9000 or the length set in g_applet_result.
static int g_applet_calls;
static int g_applet_result;
static size_t g_applet_cmd_len;
static int applet_process(const uint8_t*, size_t cmd_len, uint8_t* resp, size_t) {
    g_applet_calls++;
    g_applet_cmd_len = cmd_len;
    resp[0] = 0x90;
    resp[1] = 0x00;
    return g_applet_result;
}
static const uint8_t kAid[] = {0xD2, 0x76, 0x00, 0x01, 0x24, 0x01};
static const scard_applet_t kApplet = {"stub", kAid, sizeof(kAid), applet_process, nullptr, nullptr};

static const uint8_t kGetData[] = {0x00, 0xCA, 0x00, 0x6E, 0x00};

static uint8_t g_resp[RESP_MAX];

static constexpr uint8_t SEQ = 0x42;

// Builds one message (header plus data).
static std::vector<uint8_t> message(uint8_t type, uint8_t slot = 0, const uint8_t* data = nullptr,
                                    size_t len = 0, uint16_t level = 0,
                                    uint32_t dw_length = UINT32_MAX, uint8_t seq = SEQ) {
    std::vector<uint8_t> msg(CCID_HEADER_SIZE + len, 0);
    const uint32_t dw = (dw_length == UINT32_MAX) ? static_cast<uint32_t>(len) : dw_length;
    msg[0] = type;
    msg[1] = dw & 0xFF;
    msg[2] = (dw >> 8) & 0xFF;
    msg[3] = (dw >> 16) & 0xFF;
    msg[4] = (dw >> 24) & 0xFF;
    msg[5] = slot;
    msg[6] = seq;
    msg[8] = level & 0xFF;
    msg[9] = level >> 8;
    if (len) memcpy(msg.data() + CCID_HEADER_SIZE, data, len);
    memset(g_resp, 0xEE, sizeof(g_resp));
    return msg;
}

// Sends one message to the message layer and returns the response length.
static int send(uint8_t type, uint8_t slot = 0, const uint8_t* data = nullptr, size_t len = 0,
                uint16_t level = 0, uint32_t dw_length = UINT32_MAX) {
    const std::vector<uint8_t> msg = message(type, slot, data, len, level, dw_length);
    return ccid_process_message(msg.data(), msg.size(), g_resp, sizeof(g_resp));
}

// Passes one message through the abort procedure and returns its result.
static int abort_check(uint8_t type, uint8_t seq = SEQ, uint8_t slot = 0) {
    const std::vector<uint8_t> msg = message(type, slot, nullptr, 0, 0, UINT32_MAX, seq);
    return ccid_abort_check(msg.data(), g_resp, sizeof(g_resp));
}

static uint32_t resp_dw_length() {
    return g_resp[1] | (g_resp[2] << 8) | (g_resp[3] << 16) | (static_cast<uint32_t>(g_resp[4]) << 24);
}

static void assert_header(uint8_t type, uint8_t status, uint8_t error, uint8_t seq = SEQ) {
    TEST_ASSERT_EQUAL_HEX8(type, g_resp[0]);
    TEST_ASSERT_EQUAL_HEX8(seq, g_resp[6]);
    TEST_ASSERT_EQUAL_HEX8(status, g_resp[7]);
    TEST_ASSERT_EQUAL_HEX8(error, g_resp[8]);
}

void setUp() {
    ccid_bus_reset();
    g_applet_calls = 0;
    g_applet_result = 2;
}

void tearDown() {}

static void test_slot_inactive_until_power_on() {
    TEST_ASSERT_EQUAL_INT(CCID_HEADER_SIZE, send(CCID_PC_TO_RDR_GET_SLOT_STATUS));
    assert_header(CCID_RDR_TO_PC_SLOT_STATUS, CCID_ICC_PRESENT_INACTIVE, 0);

    TEST_ASSERT_EQUAL_INT(CCID_HEADER_SIZE, send(CCID_PC_TO_RDR_XFR_BLOCK, 0, kGetData, sizeof(kGetData)));
    assert_header(CCID_RDR_TO_PC_DATA_BLOCK, STATUS_FAILED_INACTIVE, CCID_ERROR_ICC_MUTE);
    TEST_ASSERT_EQUAL_INT(0, g_applet_calls);

    size_t atr_len = 0;
    const uint8_t* atr = ccid_get_atr(&atr_len);
    TEST_ASSERT_EQUAL_INT(CCID_HEADER_SIZE + atr_len, send(CCID_PC_TO_RDR_ICC_POWER_ON));
    assert_header(CCID_RDR_TO_PC_DATA_BLOCK, CCID_ICC_PRESENT_ACTIVE, 0);
    TEST_ASSERT_EQUAL_UINT32(atr_len, resp_dw_length());
    TEST_ASSERT_EQUAL_HEX8_ARRAY(atr, g_resp + CCID_HEADER_SIZE, atr_len);

    TEST_ASSERT_EQUAL_INT(CCID_HEADER_SIZE + 2, send(CCID_PC_TO_RDR_XFR_BLOCK, 0, kGetData, sizeof(kGetData)));
    assert_header(CCID_RDR_TO_PC_DATA_BLOCK, CCID_ICC_PRESENT_ACTIVE, 0);
    TEST_ASSERT_EQUAL_INT(1, g_applet_calls);

    send(CCID_PC_TO_RDR_ICC_POWER_OFF);
    assert_header(CCID_RDR_TO_PC_SLOT_STATUS, CCID_ICC_PRESENT_INACTIVE, 0);
    send(CCID_PC_TO_RDR_GET_SLOT_STATUS);
    assert_header(CCID_RDR_TO_PC_SLOT_STATUS, CCID_ICC_PRESENT_INACTIVE, 0);

    send(CCID_PC_TO_RDR_ICC_POWER_ON);
    ccid_bus_reset();
    send(CCID_PC_TO_RDR_GET_SLOT_STATUS);
    assert_header(CCID_RDR_TO_PC_SLOT_STATUS, CCID_ICC_PRESENT_INACTIVE, 0);
}

static void test_removed_card_is_absent_then_inactive() {
    send(CCID_PC_TO_RDR_ICC_POWER_ON);
    ccid_remove_card(5000);
    send(CCID_PC_TO_RDR_GET_SLOT_STATUS);
    assert_header(CCID_RDR_TO_PC_SLOT_STATUS, CCID_ICC_NOT_PRESENT, 0);
    send(CCID_PC_TO_RDR_XFR_BLOCK, 0, kGetData, sizeof(kGetData));
    assert_header(CCID_RDR_TO_PC_DATA_BLOCK, CCID_CMD_STATUS_FAILED | CCID_ICC_NOT_PRESENT, CCID_ERROR_ICC_MUTE);
    TEST_ASSERT_EQUAL_INT(0, g_applet_calls);
    send(CCID_PC_TO_RDR_ICC_POWER_ON);
    assert_header(CCID_RDR_TO_PC_DATA_BLOCK, CCID_CMD_STATUS_FAILED | CCID_ICC_NOT_PRESENT, CCID_ERROR_ICC_MUTE);

    g_now_us += 5000 * 1000;
    send(CCID_PC_TO_RDR_GET_SLOT_STATUS);
    assert_header(CCID_RDR_TO_PC_SLOT_STATUS, CCID_ICC_PRESENT_INACTIVE, 0);
    send(CCID_PC_TO_RDR_ICC_POWER_ON);
    assert_header(CCID_RDR_TO_PC_DATA_BLOCK, CCID_ICC_PRESENT_ACTIVE, 0);

    // A host that did not poll meanwhile finds the card reset as well.
    ccid_remove_card(5000);
    g_now_us += 5000 * 1000;
    send(CCID_PC_TO_RDR_XFR_BLOCK, 0, kGetData, sizeof(kGetData));
    assert_header(CCID_RDR_TO_PC_DATA_BLOCK, STATUS_FAILED_INACTIVE, CCID_ERROR_ICC_MUTE);
}

static void test_missing_slot_rejected_with_its_offset() {
    send(CCID_PC_TO_RDR_ICC_POWER_ON, CCID_MAX_SLOT_INDEX + 1);
    assert_header(CCID_RDR_TO_PC_DATA_BLOCK, CCID_CMD_STATUS_FAILED | CCID_ICC_NOT_PRESENT, 5);
    send(CCID_PC_TO_RDR_GET_SLOT_STATUS, CCID_MAX_SLOT_INDEX + 1);
    assert_header(CCID_RDR_TO_PC_SLOT_STATUS, CCID_CMD_STATUS_FAILED | CCID_ICC_NOT_PRESENT, 5);
    send(CCID_PC_TO_RDR_GET_SLOT_STATUS);
    assert_header(CCID_RDR_TO_PC_SLOT_STATUS, CCID_ICC_PRESENT_INACTIVE, 0);
}

static void test_xfr_block_field_errors() {
    send(CCID_PC_TO_RDR_ICC_POWER_ON);

    // APDU continues in the next message (CCID 1.1 section 6.1.4).
    send(CCID_PC_TO_RDR_XFR_BLOCK, 0, kGetData, sizeof(kGetData), 0x0001);
    assert_header(CCID_RDR_TO_PC_DATA_BLOCK, STATUS_FAILED_ACTIVE, 8);
    TEST_ASSERT_EQUAL_UINT32(0, resp_dw_length());

    // dwLength beyond the received data.
    send(CCID_PC_TO_RDR_XFR_BLOCK, 0, kGetData, sizeof(kGetData), 0, sizeof(kGetData) + 1);
    assert_header(CCID_RDR_TO_PC_DATA_BLOCK, STATUS_FAILED_ACTIVE, 1);
    TEST_ASSERT_EQUAL_INT(0, g_applet_calls);
}

// ykman sends APDUs of up to 3062 bytes to a version 4.3 to 5.x.
static void test_largest_ykman_apdu_reaches_the_applet() {
    TEST_ASSERT_EQUAL_size_t(3062, ccid_max_apdu_length());
    send(CCID_PC_TO_RDR_ICC_POWER_ON);
    static uint8_t apdu[3062] = {0x00, 0xDB, 0x3F, 0xFF, 0x00, 0x0B, 0xEF};  // Lc 3055, no Le
    TEST_ASSERT_EQUAL_INT(CCID_HEADER_SIZE + 2, send(CCID_PC_TO_RDR_XFR_BLOCK, 0, apdu, sizeof(apdu)));
    assert_header(CCID_RDR_TO_PC_DATA_BLOCK, CCID_ICC_PRESENT_ACTIVE, 0);
    TEST_ASSERT_EQUAL_size_t(sizeof(apdu), g_applet_cmd_len);
}

static void test_unsupported_messages_use_their_response_type() {
    const struct { uint8_t cmd; uint8_t resp; } cases[] = {
        {CCID_PC_TO_RDR_SET_PARAMETERS, CCID_RDR_TO_PC_PARAMETERS},
        {CCID_PC_TO_RDR_ESCAPE, CCID_RDR_TO_PC_ESCAPE},
        {CCID_PC_TO_RDR_SECURE, CCID_RDR_TO_PC_DATA_BLOCK},
        {CCID_PC_TO_RDR_SET_DATA_RATE_AND_CLOCK_FREQUENCY, CCID_RDR_TO_PC_DATA_RATE_AND_CLOCK_FREQUENCY},
        {0x99, CCID_RDR_TO_PC_SLOT_STATUS},  // undefined
    };
    for (const auto& c : cases) {
        TEST_ASSERT_EQUAL_INT(CCID_HEADER_SIZE, send(c.cmd));
        assert_header(c.resp, STATUS_FAILED_INACTIVE, CCID_ERROR_CMD_NOT_SUPPORTED);
    }
}

static void test_parameters_match_atr() {
    size_t atr_len = 0;
    const uint8_t* atr = ccid_get_atr(&atr_len);
    // TA1, bmTCCKST1 (LRC, direct convention), TC1, TB3, bClockStop, TA3, bNadValue.
    const uint8_t expected[] = {atr[2], 0x10, atr[3], atr[7], 0x00, atr[6], 0x00};
    for (uint8_t type : {CCID_PC_TO_RDR_GET_PARAMETERS, CCID_PC_TO_RDR_RESET_PARAMETERS}) {
        TEST_ASSERT_EQUAL_INT(CCID_HEADER_SIZE + sizeof(expected), send(type));
        assert_header(CCID_RDR_TO_PC_PARAMETERS, CCID_ICC_PRESENT_INACTIVE, 0);
        TEST_ASSERT_EQUAL_HEX8(0x01, g_resp[9]);  // bProtocolNum T=1
        TEST_ASSERT_EQUAL_HEX8_ARRAY(expected, g_resp + CCID_HEADER_SIZE, sizeof(expected));
    }
}

static void test_atr_carries_historical_bytes() {
    const uint8_t hist[] = {CCID_HISTORICAL_BYTES};
    size_t atr_len = 0;
    const uint8_t* atr = ccid_get_atr(&atr_len);
    TEST_ASSERT_EQUAL_size_t(sizeof(hist), atr[1] & 0x0F);
    TEST_ASSERT_EQUAL_HEX8_ARRAY(hist, atr + atr_len - 1 - sizeof(hist), sizeof(hist));
}

static void test_applet_length_outside_contract_is_an_error() {
    send(CCID_PC_TO_RDR_ICC_POWER_ON);
    for (int bad : {1, static_cast<int>(RESP_MAX - CCID_HEADER_SIZE + 1)}) {
        g_applet_result = bad;
        TEST_ASSERT_EQUAL_INT(CCID_HEADER_SIZE, send(CCID_PC_TO_RDR_XFR_BLOCK, 0, kGetData, sizeof(kGetData)));
        assert_header(CCID_RDR_TO_PC_DATA_BLOCK, STATUS_FAILED_ACTIVE, CCID_ERROR_HW_ERROR);
        TEST_ASSERT_EQUAL_UINT32(0, resp_dw_length());
    }
}

static void test_fixed_response_respects_resp_max() {
    const uint8_t msg[CCID_HEADER_SIZE] = {CCID_PC_TO_RDR_ICC_POWER_ON};
    uint8_t small[CCID_HEADER_SIZE + 2];
    TEST_ASSERT_EQUAL_INT(-1, ccid_process_message(msg, sizeof(msg), small, sizeof(small)));
}

static void test_time_extension_request() {
    const std::vector<uint8_t> xfr = message(CCID_PC_TO_RDR_XFR_BLOCK, 0, kGetData, sizeof(kGetData));
    TEST_ASSERT_EQUAL_INT(CCID_HEADER_SIZE, ccid_time_extension(xfr.data(), g_resp, sizeof(g_resp)));
    assert_header(CCID_RDR_TO_PC_DATA_BLOCK, CCID_CMD_STATUS_TIME_EXT | CCID_ICC_PRESENT_INACTIVE, 1);

    send(CCID_PC_TO_RDR_ICC_POWER_ON);
    memset(g_resp, 0xEE, sizeof(g_resp));
    TEST_ASSERT_EQUAL_INT(CCID_HEADER_SIZE, ccid_time_extension(xfr.data(), g_resp, sizeof(g_resp)));
    // bStatus 0x80: card active, time extension; bError: BWT multiplier.
    assert_header(CCID_RDR_TO_PC_DATA_BLOCK, 0x80, 1);
    TEST_ASSERT_EQUAL_UINT32(0, resp_dw_length());
    TEST_ASSERT_EQUAL_HEX8(0, g_resp[5]);

    uint8_t small[CCID_HEADER_SIZE - 1];
    TEST_ASSERT_EQUAL_INT(-1, ccid_time_extension(xfr.data(), small, sizeof(small)));
}

static void test_messages_pass_without_abort() {
    TEST_ASSERT_FALSE(ccid_abort_pending());
    TEST_ASSERT_EQUAL_INT(0, abort_check(CCID_PC_TO_RDR_XFR_BLOCK));
    TEST_ASSERT_EQUAL_INT(0, abort_check(CCID_PC_TO_RDR_GET_SLOT_STATUS));
}

static void test_abort_request_then_message() {
    send(CCID_PC_TO_RDR_ICC_POWER_ON);
    TEST_ASSERT_TRUE(ccid_abort_request(0, 7));
    TEST_ASSERT_TRUE(ccid_abort_pending());

    // Every other message waits for PC_to_RDR_Abort and fails with CMD_ABORTED.
    TEST_ASSERT_EQUAL_INT(CCID_HEADER_SIZE, abort_check(CCID_PC_TO_RDR_XFR_BLOCK, 6));
    assert_header(CCID_RDR_TO_PC_DATA_BLOCK, STATUS_FAILED_ACTIVE, CCID_ERROR_CMD_ABORTED, 6);
    TEST_ASSERT_EQUAL_INT(CCID_HEADER_SIZE, abort_check(CCID_PC_TO_RDR_GET_SLOT_STATUS, 6));
    assert_header(CCID_RDR_TO_PC_SLOT_STATUS, STATUS_FAILED_ACTIVE, CCID_ERROR_CMD_ABORTED, 6);
    TEST_ASSERT_TRUE(ccid_abort_pending());

    TEST_ASSERT_EQUAL_INT(CCID_HEADER_SIZE, abort_check(CCID_PC_TO_RDR_ABORT, 7));
    assert_header(CCID_RDR_TO_PC_SLOT_STATUS, CCID_ICC_PRESENT_ACTIVE, 0, 7);
    TEST_ASSERT_FALSE(ccid_abort_pending());
    TEST_ASSERT_EQUAL_INT(0, abort_check(CCID_PC_TO_RDR_XFR_BLOCK, 8));
}

static void test_abort_message_before_request() {
    TEST_ASSERT_EQUAL_INT(CCID_HEADER_SIZE, abort_check(CCID_PC_TO_RDR_ABORT, 9));
    assert_header(CCID_RDR_TO_PC_SLOT_STATUS, CCID_ICC_PRESENT_INACTIVE, 0, 9);

    // The ABORT request with the same bSeq completes the procedure.
    TEST_ASSERT_TRUE(ccid_abort_request(0, 9));
    TEST_ASSERT_FALSE(ccid_abort_pending());
    TEST_ASSERT_EQUAL_INT(0, abort_check(CCID_PC_TO_RDR_GET_SLOT_STATUS, 10));

    // A later request with another bSeq starts a new procedure.
    TEST_ASSERT_TRUE(ccid_abort_request(0, 9));
    TEST_ASSERT_TRUE(ccid_abort_pending());
}

static void test_abort_message_with_other_seq_ends_procedure() {
    TEST_ASSERT_TRUE(ccid_abort_request(0, 1));
    TEST_ASSERT_EQUAL_INT(CCID_HEADER_SIZE, abort_check(CCID_PC_TO_RDR_ABORT, 2));
    assert_header(CCID_RDR_TO_PC_SLOT_STATUS, CCID_ICC_PRESENT_INACTIVE, 0, 2);
    TEST_ASSERT_FALSE(ccid_abort_pending());
    TEST_ASSERT_TRUE(ccid_abort_request(0, 2));
    TEST_ASSERT_FALSE(ccid_abort_pending());
}

static void test_abort_request_for_missing_slot_is_rejected() {
    TEST_ASSERT_FALSE(ccid_abort_request(CCID_MAX_SLOT_INDEX + 1, 3));
    TEST_ASSERT_FALSE(ccid_abort_pending());
    // Messages for a missing slot go to the message layer, which rejects bSlot.
    TEST_ASSERT_TRUE(ccid_abort_request(0, 3));
    TEST_ASSERT_EQUAL_INT(0, abort_check(CCID_PC_TO_RDR_ABORT, 3, CCID_MAX_SLOT_INDEX + 1));
    TEST_ASSERT_TRUE(ccid_abort_pending());
}

static void test_bus_reset_ends_abort_procedure() {
    TEST_ASSERT_TRUE(ccid_abort_request(0, 4));
    ccid_bus_reset();
    TEST_ASSERT_FALSE(ccid_abort_pending());
    TEST_ASSERT_EQUAL_INT(0, abort_check(CCID_PC_TO_RDR_XFR_BLOCK, 5));
}

int main(int, char**) {
    UNITY_BEGIN();
    scard_register_applet(&kApplet, true);
    RUN_TEST(test_slot_inactive_until_power_on);
    RUN_TEST(test_removed_card_is_absent_then_inactive);
    RUN_TEST(test_missing_slot_rejected_with_its_offset);
    RUN_TEST(test_xfr_block_field_errors);
    RUN_TEST(test_largest_ykman_apdu_reaches_the_applet);
    RUN_TEST(test_unsupported_messages_use_their_response_type);
    RUN_TEST(test_parameters_match_atr);
    RUN_TEST(test_atr_carries_historical_bytes);
    RUN_TEST(test_applet_length_outside_contract_is_an_error);
    RUN_TEST(test_fixed_response_respects_resp_max);
    RUN_TEST(test_time_extension_request);
    RUN_TEST(test_messages_pass_without_abort);
    RUN_TEST(test_abort_request_then_message);
    RUN_TEST(test_abort_message_before_request);
    RUN_TEST(test_abort_message_with_other_seq_ends_procedure);
    RUN_TEST(test_abort_request_for_missing_slot_is_rejected);
    RUN_TEST(test_bus_reset_ends_abort_procedure);
    return UNITY_END();
}
