/**
 * \file A11yAnnouncer.h
 * \brief Speech output: turns screen changes into text announcements.
 */

#pragma once

#include "cdc_ui/IView.h"

#include <atomic>
#include <cstddef>
#include <cstdint>

namespace cdc::ui {

/**
 * \brief Announces what the screen shows after each render.
 *
 * The top layer is the top modal, else the top view.
 *  - A layer that entered the stack as the top, or a top layer with another
 *    view or title, is announced in FULL. A change below the top layer, such
 *    as a view pushed under a modal, announces nothing.
 *  - A layer that became the top again (a view popped or a modal hidden over
 *    it) is announced in short: title, role with count, focused entry.
 *  - On the same layer a changed FOCUS description is announced alone, but
 *    only after user input (noteInput()) or when requested
 *    (requestFocusAnnouncement()); changes a tick makes stay silent.
 * A notice starts with "Notice:", a confirmation with "Question:". Every
 * announcement of a plugin-owned layer, and every announce() on its behalf,
 * starts with "Plugin <name>:" first; no description amendment changes it.
 *
 * Announcements collect in a PSRAM buffer, allocated while the announcer is
 * enabled, until the output takes them (take()); one that does not fit after
 * the waiting text replaces it. Every call is safe from any task: the state
 * is guarded by the ViewStack mutex.
 */
class A11yAnnouncer {
public:
    /// Bytes of the waiting announcements and of one FULL description.
    static constexpr size_t TEXT_CAP = 4096;

    static A11yAnnouncer& instance();

    /**
     * \brief Turns the announcements and the text capture on or off. Turning
     *        them on allocates their buffers and repaints the screen, whose
     *        next render is announced in FULL; turning them off wipes and
     *        frees the buffers. The switch happens under the stack mutex;
     *        while the stack stays busy, sync() does it later. Without memory
     *        for the buffers both stay off.
     */
    void setEnabled(bool on);

    /** \brief Does a switch of setEnabled() that the busy stack delayed. Called by the speech output's poll. */
    void sync();

    bool enabled() const { return enabled_.load(std::memory_order_acquire); }

    /** \brief A key or keyboard event was dispatched. */
    void noteInput() { inputSeen_.store(true); }

    /**
     * \brief Name of the plugin a plugin-owned layer belongs to, CP437, or
     *        nullptr when unknown. Called with the stack mutex held; returns
     *        a string that stays valid while the layer is on the stack.
     */
    using PluginNameOf = const char* (*)(const IView* layer);

    /** \brief Registers the plugin manager's PluginNameOf, nullptr for none. */
    void setPluginNameOf(PluginNameOf nameOf) { pluginNameOf_.store(nameOf); }

    /** \brief Number of repeat() calls since boot. */
    uint32_t repeatCount() const { return repeatCount_.load(); }

    /**
     * \brief Announces the next FOCUS change of the top layer without user
     *        input, e.g. a new TOTP code.
     */
    void requestFocusAnnouncement() { focusRequested_.store(true); }

    /**
     * \brief Announces the FOCUS description of the top layer at its next
     *        render even when it did not change, e.g. a digit that selects the
     *        entry already selected.
     */
    void repeatFocus();

    /**
     * \brief Compares the top layer with the last announced one and queues
     *        the announcement. Called by ViewStack::render() with the stack
     *        mutex held.
     * \param top Top modal, else top view.
     * \param entered \p top entered the stack since the last render.
     * \param resumed A lower layer became the top since the last render.
     */
    void update(const IView* top, bool entered, bool resumed);

    /**
     * \brief The top layer \p top was drawn outside render(). Its first such
     *        drawing since it became the top announces the FOCUS change
     *        without user input. Called with the stack mutex held.
     */
    void noteDrawn(const IView* top);

    /**
     * \brief Queues the FULL announcement of the current top layer.
     * \param withStatus Also queues the status line (a11y::statusLine()).
     */
    void repeat(bool withStatus = false);

    /** \brief The layer \p layer leaves the stack: drops what the announcer keeps of it. */
    void forget(const IView* layer);

    /**
     * \brief Queues text that is no part of a screen, at once and without a
     *        limit: the answer to a key that changed nothing, an event a
     *        plugin reports (host_ui_announce limits its rate). Nothing is
     *        queued while off.
     * \param line CP437 text, as tr() returns it; '\n' separates lines.
     * \param source Layer the text is announced for; a plugin-owned one
     *        starts it with the plugin prefix.
     */
    void announce(const char* line, const IView* source = nullptr);

    /**
     * \brief Moves the waiting announcements to \p out and wipes them.
     * \param out Buffer for UTF-8 lines, each ending in '\n'.
     * \param cap Size of \p out; TEXT_CAP takes everything.
     * \return Bytes written without the terminating NUL, 0 when none wait.
     */
    size_t take(char* out, size_t cap);

    /**
     * \brief Writes the FULL announcement of the current top layer, with or
     *        without speech output on. Without the text capture running, it
     *        repaints the screen once to capture it.
     * \param out Buffer for UTF-8 lines, each ending in '\n'.
     * \param cap Size of \p out.
     * \return Bytes written without the terminating NUL; 0 without a view or
     *         when the stack stayed busy.
     */
    size_t show(char* out, size_t cap);

    /// Bytes of the prefix of an announcement, terminator included.
    static constexpr size_t PREFIX_CAP = 96;

private:
    A11yAnnouncer() = default;

    /**
     * \brief Writes the prefix that starts every announcement of \p view,
     *        CP437: the plugin prefix of a plugin-owned layer, then with
     *        \p withKind the question or notice prefix.
     */
    void prefixOf(const IView& view, bool withKind, char (&out)[PREFIX_CAP]) const;
    /**
     * \brief Writes the announcement of \p view: its prefix and its FULL
     *        description, or with \p shortForm the short form (ShortSink).
     * \return Bytes written without the terminating NUL.
     */
    size_t describeLayer(const IView& view, bool shortForm, char* out, size_t cap) const;

    void queue(const IView& top, bool shortForm);
    /** \brief Appends \p line as text, after \p prefix when not nullptr. */
    void appendText(const char* line, const char* prefix);
    /** \brief Appends what \p compose writes; a text that does not fit after the waiting one replaces it. */
    template <typename Compose>
    void append(Compose compose);
    void wipePending();
    void freeBuffers();

    struct Buffers;

    Buffers* buffers_ = nullptr;  ///< Allocated while enabled.
    std::atomic<bool> enabled_{false};
    std::atomic<bool> wanted_{false};  ///< State setEnabled() asked for.
    std::atomic<bool> inputSeen_{false};
    std::atomic<bool> focusRequested_{false};
    std::atomic<bool> focusForced_{false};
    std::atomic<uint32_t> repeatCount_{0};
    std::atomic<PluginNameOf> pluginNameOf_{nullptr};
    size_t pendingLen_ = 0;
    const IView* lastTop_ = nullptr;
    const IView* drawnTop_ = nullptr;  ///< Top layer last drawn outside render().
    uint32_t lastHeader_ = 0;
    uint32_t focusHash_ = 0;
};

}  // namespace cdc::ui
