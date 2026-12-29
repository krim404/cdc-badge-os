/**
 * \file StripFrameGate.h
 * \brief Decides whether a pixel strip refresh has to go out.
 *
 * A strip latches its colours, so an unchanged frame needs no transmission. It
 * is repeated every REPEAT_MS all the same: a strip that was plugged in or
 * disturbed since the last frame shows the right colours again after that time.
 * Free of ESP-IDF; not thread-safe, the owner serialises access.
 */

#pragma once

#include <cstddef>
#include <cstdint>
#include <cstring>
#include <memory>
#include <new>

namespace cdc::plugin_manager {

class StripFrameGate {
public:
    static constexpr uint32_t REPEAT_MS       = 250;
    static constexpr size_t   BYTES_PER_PIXEL = 3;

    /// Starts a strip of `count` dark pixels whose first frame is due. Without
    /// memory for the pixel copy every frame is due.
    void begin(uint16_t count)
    {
        count_ = count;
        pixels_.reset(new (std::nothrow) uint8_t[count * BYTES_PER_PIXEL]());
        changed_ = true;
    }

    /// Notes the channel values of pixel `index`, which is below `count`.
    void set(uint16_t index, uint8_t r, uint8_t g, uint8_t b)
    {
        if (!pixels_) return;
        uint8_t* p = &pixels_[index * BYTES_PER_PIXEL];
        if (p[0] == r && p[1] == g && p[2] == b) return;
        p[0] = r;
        p[1] = g;
        p[2] = b;
        changed_ = true;
    }

    /// Notes that every pixel is dark. The next frame is due.
    void clear()
    {
        if (pixels_) std::memset(pixels_.get(), 0, count_ * BYTES_PER_PIXEL);
        changed_ = true;
    }

    /// True if the frame differs from the last one sent or its repeat is due.
    bool due(uint32_t now_ms) const
    {
        return !pixels_ || changed_ || now_ms - sent_ms_ >= REPEAT_MS;
    }

    /// Notes that the current pixels were sent.
    void sent(uint32_t now_ms)
    {
        changed_ = false;
        sent_ms_ = now_ms;
    }

    /// Red, green and blue of every pixel, null without memory for the copy.
    const uint8_t* pixels() const { return pixels_.get(); }

private:
    std::unique_ptr<uint8_t[]> pixels_;
    uint32_t                   sent_ms_ = 0;
    uint16_t                   count_   = 0;
    bool                       changed_ = true;
};

}  // namespace cdc::plugin_manager
