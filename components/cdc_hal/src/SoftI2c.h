/**
 * \file SoftI2c.h
 * \brief I2C master protocol in software over two open-drain lines.
 *
 * Standard-mode timing (NXP UM10204): the bus is static, so a phase may last
 * longer than its minimum and the master may be preempted at any point.
 *
 * `Pins` gives access to the lines and the clock:
 *   void setSda(bool), setScl(bool)   true releases the line, false pulls it low
 *   bool sda(), scl()                 level on the wire
 *   int64_t now()                     microseconds, independent of the CPU clock
 *   void relax()                      called often; may let other tasks run
 */

#pragma once

#include "cdc_hal/II2cBus.h"

#include <cstddef>
#include <cstdint>

namespace cdc::hal {

/// One object serves one call: all its transfers share the time limit TOTAL_US.
template <class Pins>
class SoftI2c {
public:
    enum class Result : uint8_t {
        Ok,
        Nack,     ///< no device at the address, or it refused a byte
        Timeout,  ///< a line stays low, or the time limit is reached
    };

    /// SCL low and high time. now() counts whole microseconds, so a phase is
    /// up to 1 us shorter; the minimum is 4.7 us low and 4.0 us high.
    static constexpr int64_t LOW_US = 6;
    static constexpr int64_t HIGH_US = 5;
    /// Longest time a device may hold SCL low.
    static constexpr int64_t STRETCH_US = 25000;
    static constexpr int64_t TOTAL_US = 250000;
    /// Clocks after which a device that was stopped inside a byte releases SDA.
    static constexpr int RECOVERY_CLOCKS = 9;

    explicit SoftI2c(Pins& pins) : pins_(pins), edge_(pins.now()), deadline_(edge_ + TOTAL_US) {}

    /// Writes `wr`, then reads `rd` after a repeated start. A part of length 0
    /// is left out; with both 0 the device is only addressed.
    Result transfer(uint8_t addr, const uint8_t* wr, size_t wr_len, uint8_t* rd, size_t rd_len)
    {
        Result result = claimBus() ? Result::Ok : Result::Timeout;
        if (result == Result::Ok && (wr_len > 0 || rd_len == 0)) result = write(addr, wr, wr_len);
        if (result == Result::Ok && rd_len > 0) result = read(addr, rd, rd_len);
        if (result != Result::Timeout && !stop()) result = Result::Timeout;
        if (result == Result::Timeout) releaseLines();
        return result;
    }

    /// Stores the addresses that ACK; ends at the first timeout.
    /// \param count In: capacity of `found`; out: addresses stored.
    Result scan(uint8_t* found, size_t* count)
    {
        const size_t capacity = *count;
        *count = 0;
        for (uint8_t addr = I2C_SCAN_FIRST; addr <= I2C_SCAN_LAST && *count < capacity; ++addr) {
            const Result result = transfer(addr, nullptr, 0, nullptr, 0);
            if (result == Result::Timeout) return result;
            if (result == Result::Ok) found[(*count)++] = addr;
        }
        return Result::Ok;
    }

private:
    static constexpr int FRAME_BITS = 9;  // eight data bits and the acknowledge bit

    void waitSinceEdge(int64_t us)
    {
        while (pins_.now() - edge_ < us) {}
    }

    void releaseLines()
    {
        pins_.setSda(true);
        pins_.setScl(true);
        edge_ = pins_.now();
    }

    /// Ends the low phase and waits while a device stretches it.
    bool sclRise()
    {
        waitSinceEdge(LOW_US);
        pins_.setScl(true);
        const int64_t released = pins_.now();
        for (;;) {
            const int64_t now = pins_.now();
            if (pins_.scl()) break;
            if (now - released >= STRETCH_US || now >= deadline_) return false;
            pins_.relax();
        }
        edge_ = pins_.now();
        return true;
    }

    /// Ends the high phase.
    void sclFall()
    {
        waitSinceEdge(HIGH_US);
        pins_.setScl(false);
        edge_ = pins_.now();
    }

    /// Releases both lines and clocks a device out of an unfinished byte.
    bool claimBus()
    {
        releaseLines();
        if (!sclRise()) return false;
        if (pins_.sda()) return true;
        for (int i = 0; i < RECOVERY_CLOCKS && !pins_.sda(); ++i) {
            sclFall();
            if (!sclRise()) return false;
            waitSinceEdge(HIGH_US);
        }
        if (!pins_.sda()) return false;
        sclFall();
        return stop();
    }

    /// Start from the idle bus, or repeated start while SCL is low.
    bool start()
    {
        pins_.setSda(true);
        if (!sclRise()) return false;
        waitSinceEdge(LOW_US);
        pins_.setSda(false);
        edge_ = pins_.now();
        sclFall();
        return true;
    }

    bool stop()
    {
        pins_.setSda(false);
        if (!sclRise()) return false;
        waitSinceEdge(HIGH_US);
        pins_.setSda(true);
        edge_ = pins_.now();
        return true;
    }

    /// Clocks one byte and its acknowledge bit, most significant bit first. A 1
    /// in `out` leaves SDA to the device; `in` receives the levels on the wire.
    bool frame(uint16_t out, uint16_t& in)
    {
        in = 0;
        for (int bit = FRAME_BITS - 1; bit >= 0; --bit) {
            pins_.setSda((out >> bit) & 1);
            if (!sclRise()) return false;
            waitSinceEdge(HIGH_US);
            in = static_cast<uint16_t>((in << 1) | (pins_.sda() ? 1 : 0));
            sclFall();
        }
        pins_.relax();
        return pins_.now() < deadline_;
    }

    Result sendByte(uint8_t byte)
    {
        uint16_t in = 0;
        if (!frame(static_cast<uint16_t>((byte << 1) | 1), in)) return Result::Timeout;
        return (in & 1) ? Result::Nack : Result::Ok;
    }

    Result address(uint8_t addr, bool reading)
    {
        return start() ? sendByte(static_cast<uint8_t>((addr << 1) | (reading ? 1 : 0))) : Result::Timeout;
    }

    Result write(uint8_t addr, const uint8_t* data, size_t len)
    {
        Result result = address(addr, false);
        for (size_t i = 0; i < len && result == Result::Ok; ++i) result = sendByte(data[i]);
        return result;
    }

    Result read(uint8_t addr, uint8_t* data, size_t len)
    {
        const Result result = address(addr, true);
        if (result != Result::Ok) return result;
        for (size_t i = 0; i < len; ++i) {
            const bool last = i + 1 == len;  // the master does not acknowledge the last byte
            uint16_t in = 0;
            if (!frame(static_cast<uint16_t>(0x1FE | (last ? 1 : 0)), in)) return Result::Timeout;
            data[i] = static_cast<uint8_t>(in >> 1);
        }
        return Result::Ok;
    }

    Pins& pins_;
    int64_t edge_;  ///< time of the last SCL edge, start or stop
    const int64_t deadline_;
};

}  // namespace cdc::hal
