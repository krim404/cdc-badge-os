/**
 * \file
 * \brief Host unit test for the software I2C master (cdc_hal/src/SoftI2c.h).
 *
 * The master drives a model of the two open-drain lines with one slave on it.
 * The slave follows the lines edge by edge, keeps what it was sent and answers
 * reads from its own data. Covers write, read, repeated start, both kinds of
 * NACK, clock stretching and its limit, the time limit of a call, the recovery
 * of a stuck SDA, a line that stays low, the scan and the bus timing.
 */

#include "../../../components/cdc_hal/src/SoftI2c.h"

#include <unity.h>

#include <algorithm>
#include <vector>

namespace {

constexpr uint8_t ADDR = 0x28;
constexpr int64_t FOREVER = INT64_MAX;

/// The wire with one slave. Every now() takes one microsecond.
class Wire {
public:
    // Behaviour of the slave
    std::vector<uint8_t> tx;       ///< bytes it sends
    int nack_after = -1;           ///< refuses the data byte with this index
    int64_t stretch_us = 0;        ///< holds SCL this long after each acknowledge bit
    int stuck_clocks = 0;          ///< holds SDA low until it saw this many clocks
    bool scl_shorted = false;

    // What it saw
    std::vector<uint8_t> rx;
    int starts = 0;
    int stops = 0;
    int clocks = 0;
    std::vector<bool> master_acks;
    int64_t min_low = FOREVER;
    int64_t min_high = FOREVER;
    int relaxed = 0;

    void setSda(bool level) { change(level, m_scl_); }
    void setScl(bool level) { change(m_sda_, level); }
    bool sda() const { return m_sda_ && s_sda_ && stuck_clocks == 0; }
    bool scl() const { return m_scl_ && !scl_shorted && time_ >= hold_until_; }
    int64_t now()
    {
        ++time_;
        settle();
        return time_;
    }
    void relax() { ++relaxed; }
    int64_t time() const { return time_; }
    bool idle() const { return m_sda_ && m_scl_; }

private:
    enum class State { Idle, Address, Receive, Send, Ignore };

    void change(bool sda_level, bool scl_level)
    {
        m_sda_ = sda_level;
        m_scl_ = scl_level;
        settle();
    }

    /// Feeds the slave the edges since the last call.
    void settle()
    {
        const bool c = scl();
        const bool d = sda();
        if (c != last_scl_) {
            last_scl_ = c;
            last_sda_ = d;
            int64_t& shortest = c ? min_low : min_high;
            if (edge_time_ > 0) shortest = std::min(shortest, time_ - edge_time_);
            edge_time_ = time_;
            c ? rise(d) : fall();
            last_sda_ = sda();
        } else if (d != last_sda_) {
            last_sda_ = d;
            if (c) d ? stop() : start();
        }
    }

    void start()
    {
        ++starts;
        state_ = State::Address;
        bit_ = -1;
    }

    void stop()
    {
        ++stops;
        state_ = State::Idle;
        s_sda_ = true;
    }

    void rise(bool level)
    {
        ++clocks;
        if (stuck_clocks > 0) --stuck_clocks;
        if (state_ == State::Idle || state_ == State::Ignore) return;
        if (bit_ < 8) {
            shift_ = static_cast<uint8_t>((shift_ << 1) | level);
        } else if (state_ == State::Send && !addressed_) {
            master_acks.push_back(!level);
            if (level) state_ = State::Ignore;
        }
    }

    void fall()
    {
        if (state_ == State::Idle) return;
        if (state_ == State::Ignore) { s_sda_ = true; return; }
        ++bit_;
        if (bit_ == 8) {
            acknowledge();
        } else if (bit_ == 9) {
            bit_ = 0;
            addressed_ = false;
            s_sda_ = true;
            if (stretch_us > 0) hold_until_ = time_ + stretch_us;
        }
        if (state_ == State::Send && bit_ < 8) {
            const uint8_t byte = sent_ < tx.size() ? tx[sent_] : 0xFF;
            s_sda_ = (byte >> (7 - bit_)) & 1;
            if (bit_ == 7) ++sent_;
        }
    }

    /// The ninth bit begins: the slave answers the byte in shift_.
    void acknowledge()
    {
        if (state_ == State::Address) {
            if ((shift_ >> 1) != ADDR) { state_ = State::Ignore; s_sda_ = true; return; }
            state_ = (shift_ & 1) ? State::Send : State::Receive;
            addressed_ = true;
            s_sda_ = false;
        } else if (state_ == State::Receive) {
            const bool refuse = static_cast<int>(rx.size()) == nack_after;
            if (!refuse) rx.push_back(shift_);
            s_sda_ = refuse;
        } else {
            s_sda_ = true;  // the master acknowledges
        }
    }

    bool m_sda_ = true;
    bool m_scl_ = true;
    bool s_sda_ = true;
    bool last_sda_ = true;
    bool last_scl_ = true;
    int64_t time_ = 0;
    int64_t edge_time_ = 0;
    int64_t hold_until_ = 0;
    State state_ = State::Idle;
    bool addressed_ = false;
    int bit_ = 0;
    uint8_t shift_ = 0;
    size_t sent_ = 0;
};

using Master = cdc::hal::SoftI2c<Wire>;
using Result = Master::Result;

Result transfer(Wire& wire, const std::vector<uint8_t>& wr, std::vector<uint8_t>& rd, uint8_t addr = ADDR)
{
    return Master(wire).transfer(addr, wr.data(), wr.size(), rd.data(), rd.size());
}

Result write(Wire& wire, const std::vector<uint8_t>& wr, uint8_t addr = ADDR)
{
    std::vector<uint8_t> none;
    return transfer(wire, wr, none, addr);
}

void test_write_reaches_the_slave()
{
    Wire wire;
    TEST_ASSERT_TRUE(write(wire, {0x00, 0xA5, 0xFF}) == Result::Ok);
    TEST_ASSERT_TRUE((wire.rx == std::vector<uint8_t>{0x00, 0xA5, 0xFF}));
    TEST_ASSERT_EQUAL(1, wire.starts);
    TEST_ASSERT_EQUAL(1, wire.stops);
    TEST_ASSERT_TRUE(wire.idle());
}

void test_read_acknowledges_all_but_the_last_byte()
{
    Wire wire;
    wire.tx = {0x92, 0x00, 0x7F};
    std::vector<uint8_t> rd(3);
    TEST_ASSERT_TRUE(transfer(wire, {}, rd) == Result::Ok);
    TEST_ASSERT_TRUE(rd == wire.tx);
    TEST_ASSERT_TRUE((wire.master_acks == std::vector<bool>{true, true, false}));
    TEST_ASSERT_EQUAL(1, wire.starts);
    TEST_ASSERT_EQUAL(1, wire.stops);
}

void test_write_read_uses_a_repeated_start()
{
    Wire wire;
    wire.tx = {0x92};
    std::vector<uint8_t> rd(1);
    TEST_ASSERT_TRUE(transfer(wire, {0x37}, rd) == Result::Ok);
    TEST_ASSERT_TRUE((wire.rx == std::vector<uint8_t>{0x37}));
    TEST_ASSERT_EQUAL_HEX8(0x92, rd[0]);
    TEST_ASSERT_EQUAL(2, wire.starts);
    TEST_ASSERT_EQUAL(1, wire.stops);
}

void test_absent_device_is_a_nack()
{
    Wire wire;
    std::vector<uint8_t> rd(1);
    TEST_ASSERT_TRUE(write(wire, {0x01}, 0x29) == Result::Nack);
    TEST_ASSERT_TRUE(transfer(wire, {}, rd, 0x29) == Result::Nack);
    TEST_ASSERT_TRUE(wire.rx.empty());
    TEST_ASSERT_EQUAL(2, wire.stops);
    TEST_ASSERT_TRUE(wire.idle());
}

void test_refused_byte_ends_the_write()
{
    Wire wire;
    wire.nack_after = 1;
    TEST_ASSERT_TRUE(write(wire, {0x01, 0x02, 0x03}) == Result::Nack);
    TEST_ASSERT_TRUE((wire.rx == std::vector<uint8_t>{0x01}));
    TEST_ASSERT_EQUAL(1, wire.stops);
}

void test_stretched_clock_is_waited_for()
{
    Wire wire;
    wire.stretch_us = 5000;
    wire.tx = {0x12, 0x34};
    std::vector<uint8_t> rd(2);
    TEST_ASSERT_TRUE(transfer(wire, {0x05}, rd) == Result::Ok);
    TEST_ASSERT_TRUE(rd == wire.tx);
    TEST_ASSERT_GREATER_THAN(1000, wire.relaxed);
}

void test_stretching_too_long_is_a_timeout()
{
    Wire wire;
    wire.stretch_us = FOREVER / 2;
    TEST_ASSERT_TRUE(write(wire, {0x01}) == Result::Timeout);
    TEST_ASSERT_LESS_THAN(Master::STRETCH_US + 1000, wire.time());
    TEST_ASSERT_TRUE(wire.idle());
}

void test_the_whole_call_is_bounded()
{
    Wire wire;
    wire.stretch_us = Master::STRETCH_US - 1000;
    TEST_ASSERT_TRUE(write(wire, std::vector<uint8_t>(100, 0x55)) == Result::Timeout);
    TEST_ASSERT_LESS_THAN(Master::TOTAL_US + 1000, wire.time());

    Wire plain;
    TEST_ASSERT_TRUE(write(plain, std::vector<uint8_t>(100000, 0x55)) == Result::Timeout);
    TEST_ASSERT_LESS_THAN(Master::TOTAL_US + 1000, plain.time());
    TEST_ASSERT_TRUE(plain.idle());
}

void test_stuck_sda_is_clocked_free()
{
    Wire wire;
    wire.stuck_clocks = Master::RECOVERY_CLOCKS;
    TEST_ASSERT_TRUE(write(wire, {0x42}) == Result::Ok);
    TEST_ASSERT_TRUE((wire.rx == std::vector<uint8_t>{0x42}));
}

void test_line_that_stays_low_is_a_timeout()
{
    Wire sda;
    sda.stuck_clocks = 1000;
    TEST_ASSERT_TRUE(write(sda, {0x42}) == Result::Timeout);
    TEST_ASSERT_EQUAL(Master::RECOVERY_CLOCKS, sda.clocks);
    TEST_ASSERT_TRUE(sda.idle());

    Wire scl;
    scl.scl_shorted = true;
    TEST_ASSERT_TRUE(write(scl, {0x42}) == Result::Timeout);
    TEST_ASSERT_LESS_THAN(Master::STRETCH_US + 1000, scl.time());
}

void test_scan_finds_the_slave()
{
    Wire wire;
    uint8_t found[cdc::hal::I2C_SCAN_COUNT] = {};
    size_t count = sizeof(found);
    TEST_ASSERT_TRUE(Master(wire).scan(found, &count) == Result::Ok);
    TEST_ASSERT_EQUAL(1, count);
    TEST_ASSERT_EQUAL_HEX8(ADDR, found[0]);
    TEST_ASSERT_EQUAL(cdc::hal::I2C_SCAN_COUNT, wire.starts);

    count = 0;
    TEST_ASSERT_TRUE(Master(wire).scan(found, &count) == Result::Ok);
    TEST_ASSERT_EQUAL(0, count);
}

void test_scan_ends_at_the_first_timeout()
{
    Wire wire;
    wire.scl_shorted = true;
    uint8_t found[4] = {};
    size_t count = sizeof(found);
    TEST_ASSERT_TRUE(Master(wire).scan(found, &count) == Result::Timeout);
    TEST_ASSERT_EQUAL(0, count);
    TEST_ASSERT_LESS_THAN(Master::STRETCH_US + 1000, wire.time());
}

void test_timing_is_standard_mode()
{
    Wire wire;
    TEST_ASSERT_TRUE(write(wire, std::vector<uint8_t>(100, 0x55)) == Result::Ok);
    TEST_ASSERT_GREATER_OR_EQUAL(5, wire.min_low);
    TEST_ASSERT_GREATER_OR_EQUAL(4, wire.min_high);
}

}  // namespace

void setUp() {}
void tearDown() {}

int main()
{
    UNITY_BEGIN();
    RUN_TEST(test_write_reaches_the_slave);
    RUN_TEST(test_read_acknowledges_all_but_the_last_byte);
    RUN_TEST(test_write_read_uses_a_repeated_start);
    RUN_TEST(test_absent_device_is_a_nack);
    RUN_TEST(test_refused_byte_ends_the_write);
    RUN_TEST(test_stretched_clock_is_waited_for);
    RUN_TEST(test_stretching_too_long_is_a_timeout);
    RUN_TEST(test_the_whole_call_is_bounded);
    RUN_TEST(test_stuck_sda_is_clocked_free);
    RUN_TEST(test_line_that_stays_low_is_a_timeout);
    RUN_TEST(test_scan_finds_the_slave);
    RUN_TEST(test_scan_ends_at_the_first_timeout);
    RUN_TEST(test_timing_is_standard_mode);
    return UNITY_END();
}
