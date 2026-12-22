/**
 * \file TextCapture.h
 * \brief Text a view drew, captured per layer from the Adafruit-GFX hooks;
 *        the default view description.
 */

#pragma once

#include "cdc_ui/DescribeSink.h"
#include "cdc_ui/BuiltinFont.h"

#include <atomic>
#include <cstddef>
#include <cstdint>

namespace cdc::ui {

class IView;

/**
 * \brief Records every character a layer draws with its cell and joins the
 *        characters into lines in reading order.
 *
 * ViewStack::render() brackets the render of each layer (base view and each
 * modal) with begin() and end(); a plugin's low-level drawing brackets each
 * drawing call into its top layer, one pass up to its flush. Only text drawn on the display's drawing
 * instance (setTarget()) by the task that called begin() counts. A
 * character drawn on a cell replaces the character on that cell; a filled
 * rectangle erases the characters inside it; everything else drawn earlier
 * stays, so a render that repaints part of a layer keeps the rest of its
 * text. Text drawn inside a Scope is marked: decoration is skipped, footer
 * key hints are reported as keys in FULL only. A view whose capturesText() is
 * false is not captured.
 *
 * Capturing runs only while it is enabled (setEnabled()): enabling it
 * allocates the captures in PSRAM, disabling it wipes and frees them. Every
 * call except the hooks runs with the ViewStack mutex held.
 */
class TextCapture {
public:
    /// Layers kept: the base view and every modal.
    static constexpr uint8_t SLOTS = 5;
    /// Characters kept per layer; a 296x128 panel shows at most 784 in the built-in font.
    static constexpr uint16_t MAX_CHARS = 800;
    /// Lines per layer whose change FOCUS reports.
    static constexpr uint8_t MAX_LINES = 32;
    /// Bytes of the joined lines of one layer, CP437, terminator included.
    static constexpr size_t TEXT_CAP = 2048;
    /// Calls of describeLines() that may run nested: a sink's text() can
    /// report its text through describeLines() again (DescriptionAmends).
    static constexpr uint8_t RUN_LEVELS = 2;
    /// Cell grid that finds the character on a cell: built-in font cells
    /// (BuiltinFont.h) over the panel; text outside it is kept without the lookup.
    static constexpr uint8_t GRID_COLS = 50;
    static constexpr uint8_t GRID_ROWS = 17;

    /** \brief How the text drawn inside a Scope is captured. */
    enum class Mark : uint8_t {
        DECORATION,  ///< Not captured: chrome such as the status bar.
        FOOTER,      ///< The footer key hints: reported as keys, in FULL only.
    };

    /** \brief Marks the text drawn during its lifetime; scopes nest. */
    class Scope {
    public:
        explicit Scope(Mark mark) : mark_(mark) { ++depth(mark_); }
        ~Scope() { --depth(mark_); }
        Scope(const Scope&) = delete;
        Scope& operator=(const Scope&) = delete;

    private:
        static uint8_t& depth(Mark mark) {
            return mark == Mark::DECORATION ? decorationDepth_ : footerDepth_;
        }
        Mark mark_;
    };

    static TextCapture& instance();

    /** \brief The display's drawing instance (an Adafruit_GFX); other instances are not captured. */
    void setTarget(const void* gfx) { target_.store(gfx); }

    /**
     * \brief Turns capturing on or off; off wipes every capture. The agent
     *        debug build captures always.
     * \return false if the captures could not be allocated; capturing then
     *         stays off.
     */
    bool setEnabled(bool on);

    bool enabled() const { return enabled_.load(); }

    /**
     * \brief Starts capturing the render of \p view on the calling task.
     * \param continuePass Continue the pass an earlier begin() of \p view
     *        started: FOCUS keeps reporting the lines changed since that
     *        begin(). For drawing outside render() that spans several calls,
     *        such as a plugin's low-level drawing up to its flush.
     */
    void begin(const IView* view, bool continuePass = false);

    /** \brief Ends the capture started by begin(). */
    void end();

    /** \brief Wipes the capture of \p view; ViewStack calls it when a view enters or leaves. */
    void forget(const IView* view);

    /**
     * \brief Reports the captured text of \p view: the body lines (FULL all
     *        lines, FOCUS the lines the last render added or changed), kept
     *        and replaced lines as one text() per run, spelled lines as
     *        spelled(); in FULL the footer as keys().
     * \param amend Decides on each line, nullptr keeps every line.
     * \param ctx Passed to \p amend.
     */
    void describe(const IView& view, IDescribeSink& sink, DescribeDetail detail, LineAmend amend,
                  const void* ctx);

    /**
     * \brief The buffer describeLines() joins kept lines in at nesting
     *        \p level, TEXT_CAP bytes; nullptr while capturing is off and for a
     *        level from RUN_LEVELS on.
     */
    char* runBuffer(uint8_t level);

    /** \brief Adafruit-GFX text hook: one character drawn or stepped over. */
    static void onText(const void* gfx, int16_t x, int16_t top, int16_t baseline, int16_t advance,
                       uint8_t c, bool builtinFont);

    /** \brief Adafruit-GFX fill hook: one filled rectangle. */
    static void onFill(const void* gfx, int16_t x, int16_t y, int16_t w, int16_t h);

private:
    /// Largest advance a glyph stores, in pixels.
    static constexpr uint8_t MAX_ADVANCE = 127;

    struct Glyph {
        int16_t x;
        int16_t top;
        int16_t baseline;
        uint8_t advance : 7;
        uint8_t footer : 1;  ///< Drawn inside a FOOTER scope.
        uint8_t c;           ///< CP437; 0 marks an erased glyph until end() drops it.
    };

    struct Slot {
        const IView* view;
        uint32_t lastUse;
        uint16_t count;
        uint8_t prevLines;
        uint32_t prevHashes[MAX_LINES];
        uint16_t grid[GRID_ROWS][GRID_COLS];  ///< Glyph index + 1 on each cell, 0 for none.
        Glyph glyphs[MAX_CHARS];
    };

    /// Which glyphs joinLines() takes.
    enum class Part : uint8_t { BODY, FOOTER };

    struct Buffers;

    TextCapture();

    Slot* find(const IView* view);
    bool accepts(const void* gfx) const;
    void add(const Glyph& g);
    void erase(int16_t x, int16_t y, int16_t w, int16_t h);
    static void rebuildGrid(Slot& slot);
    static void wipe(Slot& slot);
    /// Joins the glyphs of \p part into lines; with \p changedOnly only lines
    /// whose hash is not among the previous ones. Returns the length.
    size_t joinLines(const Slot& slot, Part part, char* out, size_t cap, bool changedOnly,
                     uint32_t* hashes, uint8_t* hashCount);

    static inline uint8_t decorationDepth_ = 0;
    static inline uint8_t footerDepth_ = 0;

    std::atomic<bool> enabled_{false};
    std::atomic<const void*> target_{nullptr};
    std::atomic<void*> task_{nullptr};
    Buffers* buffers_ = nullptr;  ///< Allocated while enabled.
    Slot* active_ = nullptr;
    uint32_t useCounter_ = 0;
};

}  // namespace cdc::ui
