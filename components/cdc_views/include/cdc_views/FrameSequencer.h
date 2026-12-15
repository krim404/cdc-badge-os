#pragma once

#include "cdc_hal/IDisplay.h"
#include "cdc_ui/ViewStack.h"

#include <atomic>
#include <cstdint>

namespace cdc::ui {

/**
 * \brief Frames a FrameSequencer plays: \ref count 1-bit bitmaps of one size,
 *        or a callback that draws frame i.
 *
 * Bitmaps use the Adafruit-GFX drawBitmap layout: rows MSB first, padded to
 * whole bytes, a set bit is black. The set only points at the frames; their
 * owner keeps them alive while a sequencer plays them.
 */
struct FrameSet {
    /**
     * \brief Draws frame \p frame with the top left corner of its box at (x, y).
     * \param gfx Native graphics pointer (Gdey029T94).
     * \param ctx FrameSet::ctx.
     */
    using DrawFn = void (*)(void* gfx, int16_t x, int16_t y, uint8_t frame, void* ctx);

    const uint8_t* const* bitmaps = nullptr;  ///< \ref count bitmaps, or nullptr to use \ref draw.
    DrawFn draw = nullptr;                    ///< Drawing callback when \ref bitmaps is nullptr.
    void* ctx = nullptr;                      ///< Passed to \ref draw.
    uint8_t count = 0;                        ///< Number of frames.
    int16_t width = 0;                        ///< Frame width in pixels.
    int16_t height = 0;                       ///< Frame height in pixels.

    /**
     * \brief Draws the black pixels of frame \p frame with the top left corner
     *        of its box at (x, y); nothing for an index outside the set.
     * \param gfx Native graphics pointer (Gdey029T94).
     */
    void drawFrame(void* gfx, int16_t x, int16_t y, uint8_t frame) const;
};

/**
 * \brief Plays a short frame animation in a view on the e-paper panel.
 *
 * A sequence is a run of frames of a FrameSet, from a first frame one step
 * forward or backward per frame. While it runs the view draws draw() in place
 * of its content; once it has ended the view draws its normal content, which
 * is the final frame.
 *
 * A sequence holds its total time: frame i is due frameMs * i after the
 * first, and the final frame frameMs * length after it. The next frame goes
 * out once it is due and the panel completed every requested refresh, so a
 * frame on the panel stays at least until the next one is due. On a panel
 * that falls behind, the intermediate frames that are already overdue are
 * skipped and the sequence ends on time, or with the first refresh that
 * completes after it; the final frame is always shown.
 *
 * The intermediate frames go out with the view's light refresh (PARTIAL_LIGHT, never escalated, not
 * counted toward IDisplay::settleRefresh()); the final frame requests the mode
 * the view passes to advance() or finish(), for example settleRefresh().
 *
 * A view that plays a sequence:
 * - starts it from onEnter() or onResume() when allowed();
 * - returns PARTIAL_LIGHT from preferredEnterRefresh() and true from
 *   prefersLightRefresh() while running();
 * - calls advance() from onTick() and marks itself dirty when it returns true;
 * - skips to the final frame with finish() (a key, onPause() under a modal or
 *   another view, sleep) or aborts without one with stop() (a key that leaves
 *   the view, onExit()).
 * The feedback presenter shows no toast while anyRunning().
 *
 * Every member runs with the view stack lock held (view callbacks); only
 * anyRunning() may be read from any task.
 */
class FrameSequencer {
public:
    /** \brief Outcome of tick(). */
    enum class Step : uint8_t {
        NONE,   ///< Nothing changed.
        FRAME,  ///< The next intermediate frame is due.
        DONE,   ///< The sequence ended; the final frame is due.
    };

    /// Default time from one frame to the next, in ms (one partial refresh of the panel).
    static constexpr uint32_t DEFAULT_FRAME_MS = 800;

    FrameSequencer() = default;
    FrameSequencer(const FrameSequencer&) = delete;
    FrameSequencer& operator=(const FrameSequencer&) = delete;
    ~FrameSequencer() { stop(); }

    /**
     * \brief Whether a sequence may start.
     * \param display Display, nullptr if none.
     * \param modalShown A modal covers the view.
     * \return false without a display, while the display is failed (BUSY
     *         timeout probing, every refresh is a FULL) or under a modal.
     */
    static bool allowed(const hal::IDisplay* display, bool modalShown) {
        return display && display->getState() != core::ServiceState::ERROR && !modalShown;
    }

    /** \brief Whether any sequencer shows an intermediate frame. Any task. */
    static bool anyRunning() { return s_running.load(std::memory_order_relaxed) != 0; }

    /**
     * \brief Starts a sequence at its first frame; a running one is replaced.
     * \param frames Frames to play; must stay valid while running().
     * \param first Index of the first frame.
     * \param length Number of frames to play.
     * \param backward Step from \p first toward frame 0 instead of up.
     * \param frameMs Time from one frame to the next, in ms; more than 0.
     * \return false, and nothing plays, for a length of 0 or a run that leaves
     *         the set.
     */
    bool start(const FrameSet& frames, uint8_t first, uint8_t length, bool backward = false,
               uint32_t frameMs = DEFAULT_FRAME_MS) {
        stop();
        const uint8_t last = static_cast<uint8_t>(length - 1);
        if (length == 0 || first >= frames.count ||
            (backward ? last > first : last >= frames.count - first)) {
            return false;
        }
        frames_ = frames;
        first_ = first;
        length_ = length;
        backward_ = backward;
        frameMs_ = frameMs;
        index_ = 0;
        timed_ = false;
        setRunning(true);
        return true;
    }

    /** \brief Whether an intermediate frame is shown or due. */
    bool running() const { return running_; }

    /** \brief Index of the current frame in the set; valid while running(). */
    uint8_t frame() const {
        return static_cast<uint8_t>(backward_ ? first_ - index_ : first_ + index_);
    }

    /** \brief Frames of the current or last sequence. */
    const FrameSet& frames() const { return frames_; }

    /**
     * \brief Draws the current frame with the top left corner of its box at
     *        (x, y); nothing when not running().
     * \param gfx Native graphics pointer (Gdey029T94).
     */
    void draw(void* gfx, int16_t x, int16_t y) const {
        if (running_) frames_.drawFrame(gfx, x, y, frame());
    }

    /**
     * \brief Advances the sequence.
     * \param nowMs Current time in ms; the first call after start() starts the
     *        time of the first frame.
     * \param frameOnPanel The current frame was drawn and the panel completed
     *        every requested refresh.
     * \return FRAME with frame() at the latest frame due, skipping the overdue
     *         ones, or DONE once the final frame is due.
     */
    Step tick(uint32_t nowMs, bool frameOnPanel) {
        if (!running_) return Step::NONE;
        if (!timed_) {
            timed_ = true;
            startMs_ = nowMs;
            return Step::NONE;
        }
        if (!frameOnPanel) return Step::NONE;
        const uint32_t due = (nowMs - startMs_) / frameMs_;
        if (due <= index_) return Step::NONE;
        if (due < length_) {
            index_ = static_cast<uint8_t>(due);
            return Step::FRAME;
        }
        setRunning(false);
        return Step::DONE;
    }

    /**
     * \brief tick() for a view, from its onTick().
     * \param nowMs Current time in ms.
     * \param drawn The view rendered its current frame (it is not dirty).
     * \param finalMode Refresh mode requested for the final frame.
     * \return true when the view must redraw.
     */
    bool advance(uint32_t nowMs, bool drawn, hal::RefreshMode finalMode) {
        const hal::IDisplay* display = hal::getDisplayInstance();
        const bool panelIdle = !display || display->refreshesCompleted() == display->refreshesRequested();
        const Step step = tick(nowMs, drawn && panelIdle);
        if (step == Step::DONE) ViewStack::instance().forceRefresh(finalMode);
        return step != Step::NONE;
    }

    /**
     * \brief Ends a running sequence at its final frame.
     * \param finalMode Refresh mode requested for the final frame.
     * \return true if it was running; the view must then redraw.
     */
    bool finish(hal::RefreshMode finalMode) {
        if (!running_) return false;
        stop();
        ViewStack::instance().forceRefresh(finalMode);
        return true;
    }

    /** \brief Ends the sequence; draws and requests nothing. */
    void stop() { setRunning(false); }

private:
    void setRunning(bool running) {
        if (running == running_) return;
        running_ = running;
        if (running) s_running.fetch_add(1, std::memory_order_relaxed);
        else s_running.fetch_sub(1, std::memory_order_relaxed);
    }

    static inline std::atomic<uint16_t> s_running{0};

    FrameSet frames_;
    uint32_t frameMs_ = DEFAULT_FRAME_MS;
    uint32_t startMs_ = 0;
    uint8_t first_ = 0;
    uint8_t length_ = 0;
    uint8_t index_ = 0;
    bool backward_ = false;
    bool timed_ = false;
    bool running_ = false;
};

} // namespace cdc::ui
