#pragma once

#include "cdc_views/FrameSequencer.h"

#include <cstdint>

namespace cdc::ui {

/**
 * \brief The first and the last picture of the padlock; indices into
 *        PadlockAnimation::frames(). The frames between them lift the shackle.
 */
enum class PadlockFrame : uint8_t {
    CLOSED = 0,   ///< Shackle down in the body.
    OPEN = 6,     ///< Shackle lifted, its short end out of the body, as on the unlocked screen.
};

/** \brief Body of the padlock; it tells the kind of firmware. */
enum class PadlockBody : uint8_t {
    RELEASE,  ///< Plain keyhole: normal build.
    DEBUG,    ///< Keyhole in the shape of a D: build with the agent debug interface.
    SECURE,   ///< Shield: secure boot and flash encryption are active on the chip.
};

/**
 * \brief The padlock animation: the unlocked screen plays it after a correct
 *        PIN, the lock screen after a lock. A FrameSequencer plays it; this
 *        class holds the frames, their geometry and the two sequences.
 *
 * A frame is due every FRAME_MS. The sequencer holds the total time: on a
 * panel slower than FRAME_MS per light partial refresh it skips the frames
 * that are overdue, and the open or closed padlock still shows on time.
 */
class PadlockAnimation {
public:
    enum class Direction : uint8_t {
        UNLOCK,  ///< CLOSED up to the frame before OPEN, then the unlocked screen with OPEN.
        LOCK,    ///< OPEN down to CLOSED, then the lock screen.
    };

    /// Number of frames, CLOSED to OPEN.
    static constexpr uint8_t FRAME_COUNT = static_cast<uint8_t>(PadlockFrame::OPEN) + 1;
    /// Time from one frame to the next, in ms.
    static constexpr uint32_t FRAME_MS = 200;
    /// Size of a frame bitmap, in pixels.
    static constexpr int16_t WIDTH = 21;
    static constexpr int16_t HEIGHT = 24;
    /// Top left corner of the padlock box on the lock and the unlocked screen,
    /// below the date of the status bar.
    static constexpr int16_t SCREEN_X = 8;
    static constexpr int16_t SCREEN_Y = 32;

    /** \brief The padlock frames of the running firmware, CLOSED to OPEN. */
    static const FrameSet& frames();

    /** \brief The padlock frames with \p body, CLOSED to OPEN. */
    static const FrameSet& frames(PadlockBody body);

    /** \brief The body to show; the debug interface outranks a locked down chip. */
    static constexpr PadlockBody bodyFor(bool agentDebug, bool chipLockedDown) {
        if (agentDebug) return PadlockBody::DEBUG;
        return chipLockedDown ? PadlockBody::SECURE : PadlockBody::RELEASE;
    }

    /**
     * \brief Starts the sequence of \p direction on \p sequencer.
     * \return true when it plays.
     */
    static bool start(FrameSequencer& sequencer, Direction direction) {
        return direction == Direction::UNLOCK
                   ? sequencer.start(frames(), static_cast<uint8_t>(PadlockFrame::CLOSED), UNLOCK_LENGTH,
                                     false, FRAME_MS)
                   : sequencer.start(frames(), static_cast<uint8_t>(PadlockFrame::OPEN), LOCK_LENGTH, true,
                                     FRAME_MS);
    }

    /**
     * \brief Draws the black pixels of \p frame with the top left corner of
     *        its box at (x, y), onto a white background.
     * \param gfx Native graphics pointer (Gdey029T94).
     */
    static void draw(void* gfx, int16_t x, int16_t y, PadlockFrame frame) {
        frames().drawFrame(gfx, x, y, static_cast<uint8_t>(frame));
    }

private:
    /// Every frame but OPEN; the unlocked screen draws OPEN itself.
    static constexpr uint8_t UNLOCK_LENGTH = FRAME_COUNT - 1;
    static constexpr uint8_t LOCK_LENGTH = FRAME_COUNT;  ///< OPEN down to CLOSED.
};

} // namespace cdc::ui
