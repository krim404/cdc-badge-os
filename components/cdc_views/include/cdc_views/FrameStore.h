#pragma once

#include "cdc_core/Raii.h"
#include "cdc_views/FrameSequencer.h"

#include <cstdint>

namespace cdc::ui {

/**
 * \brief Owns a PSRAM copy of up to \ref MAX_FRAMES 1-bit frames of one size
 *        and exposes them as a FrameSet for a FrameSequencer.
 *
 * Frames use the FrameSet bitmap layout and lie back to back. The FrameSet
 * from frames() stays valid until the next load() or clear().
 */
class FrameStore {
public:
    /// Most frames one store holds.
    static constexpr uint8_t MAX_FRAMES = 16;

    /** \brief Outcome of load(). */
    enum class Result : uint8_t {
        OK,         ///< The frames are stored.
        INVALID,    ///< An argument is out of range; the store is unchanged.
        NO_MEMORY,  ///< PSRAM ran out; the store is empty.
    };

    FrameStore() = default;
    FrameStore(const FrameStore&) = delete;
    FrameStore& operator=(const FrameStore&) = delete;

    /** \brief Bytes of one frame: \p height rows of whole bytes. */
    static constexpr uint32_t frameBytes(uint32_t width, uint32_t height) {
        return (width + 7) / 8 * height;
    }

    /**
     * \brief Replaces the frames with a copy of \p count frames from \p data.
     * \param data Frames back to back.
     * \param len Bytes in \p data; exactly count * frameBytes(width, height).
     * \param width Frame width in pixels, 1 to \p maxWidth.
     * \param height Frame height in pixels, 1 to \p maxHeight.
     * \param count Number of frames, 1 to \ref MAX_FRAMES.
     * \param maxWidth Largest allowed width.
     * \param maxHeight Largest allowed height.
     */
    Result load(const uint8_t* data, uint32_t len, uint32_t width, uint32_t height,
                uint32_t count, uint16_t maxWidth, uint16_t maxHeight);

    /** \brief Frees the frames; frames() is then empty. */
    void clear();

    /** \brief The stored frames; count 0 while empty. */
    const FrameSet& frames() const { return set_; }

    /**
     * \brief Whether a frame box with its top left corner at (x, y) lies
     *        inside an area of \p areaWidth x \p areaHeight from (0, 0).
     * \return false while empty.
     */
    bool fits(int32_t x, int32_t y, uint16_t areaWidth, uint16_t areaHeight) const;

private:
    core::PsramUniquePtr<uint8_t> data_;
    const uint8_t* bitmaps_[MAX_FRAMES] = {};
    FrameSet set_;
};

} // namespace cdc::ui
