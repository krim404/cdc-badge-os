#pragma once

#include "cdc_views/FrameSequencer.h"

#include <cstdint>

namespace cdc::ui {

/** \brief Pictures of the padlock, from closed to swung open; indices into PadlockAnimation::frames(). */
enum class PadlockFrame : uint8_t {
    CLOSED,  ///< Shackle down in the body.
    LIFTED,  ///< Shackle lifted, its short leg out of the body.
    OPEN,    ///< Shackle swung open around its long leg.
};

/**
 * \brief The padlock animation: the unlocked screen plays it after a correct
 *        PIN, the lock screen after a lock. A FrameSequencer plays it; this
 *        class holds the frames, their geometry and the two sequences.
 */
class PadlockAnimation {
public:
    enum class Direction : uint8_t {
        UNLOCK,  ///< CLOSED, LIFTED, then the open padlock of the unlocked screen.
        LOCK,    ///< OPEN, LIFTED, CLOSED, then the lock screen.
    };

    /// Size of a frame bitmap, in pixels.
    static constexpr int16_t WIDTH = 58;
    static constexpr int16_t HEIGHT = 73;
    /// Centre column of the padlock body inside a frame.
    static constexpr int16_t BODY_CENTER_X = 22;
    /// Top row of the padlock box on the lock and the unlocked screen, below
    /// the date of the status bar.
    static constexpr int16_t SCREEN_Y = 31;

    /** \brief The three padlock frames, indexed by PadlockFrame. */
    static const FrameSet& frames();

    /**
     * \brief Starts the sequence of \p direction on \p sequencer.
     * \return true when it plays.
     */
    static bool start(FrameSequencer& sequencer, Direction direction) {
        return direction == Direction::UNLOCK
                   ? sequencer.start(frames(), static_cast<uint8_t>(PadlockFrame::CLOSED), UNLOCK_LENGTH)
                   : sequencer.start(frames(), static_cast<uint8_t>(PadlockFrame::OPEN), LOCK_LENGTH, true);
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
    static constexpr uint8_t UNLOCK_LENGTH = 2;  ///< CLOSED, LIFTED.
    static constexpr uint8_t LOCK_LENGTH = 3;    ///< OPEN, LIFTED, CLOSED.
};

} // namespace cdc::ui
