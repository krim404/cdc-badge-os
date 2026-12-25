#pragma once

#include "IView.h"
#if FEATURE_AGENT_DEBUG
#include "cdc_core/DebugProbe.h"
#include "cdc_core/JsonWriter.h"
#endif
#include <atomic>
#include <cstdint>
#include <freertos/FreeRTOS.h>
#include <freertos/semphr.h>

namespace cdc::hal {
class IKeypad;
class IDisplay;
}

namespace cdc::ui {

/**
 * ViewStack - Navigation stack for views
 *
 * Manages a stack of views for hierarchical navigation.
 * Supports push/pop/replace operations and modal overlays.
 *
 * Reference: ~/GIT/cdc-badge-os-legacy/main/app_input.cpp (state machine)
 */
class ViewStack {
public:
    static constexpr uint8_t MAX_DEPTH = 20;

    /**
     * Get singleton instance
     */
    static ViewStack& instance();

    /**
     * Push a view onto the stack
     * A plugin-owned view is refused, like a plugin-owned modal in
     * showModal() and a plugin-owned replacement, while the badge is locked
     * (setLockQuery()) or when it would cover a system layer that asks for a
     * confirmation or takes a PIN; as a view also over a system text input.
     * contains() tells whether a layer was accepted.
     * @param view View to push
     * @param context Optional context to pass to onEnter
     */
    void push(IView* view, void* context = nullptr);

    /**
     * \brief Pops the top view from the stack.
     * \return true if a view was popped; false if only the root remains or the
     *         exclusive owner refused the pop.
     */
    bool pop();

    /**
     * Replace top view with another
     * @param view New view
     * @param context Optional context
     */
    void replace(IView* view, void* context = nullptr);

    /**
     * Pop all views except root
     *
     * Stops early at a pop the exclusive owner refuses.
     */
    void popToRoot();

    /**
     * \brief Pops views until the specified anchor view is the current view.
     * \param anchor Anchor view to return to.
     *
     * Stops popping if the anchor is reached, only the root view remains or
     * the exclusive owner refuses the pop.
     * Useful for returning to a list view after wizard completion.
     */
    void popToAnchor(IView* anchor);

    /**
     * \brief Pops views until the stack depth is at most targetDepth.
     * \param targetDepth Depth to collapse down to; never pops below the root.
     *
     * Stops early at a pop the exclusive owner refuses.
     */
    void popToDepth(uint8_t targetDepth);

    /**
     * \brief Pops plugin-owned views until the stack depth is at most
     *        targetDepth.
     * \param targetDepth Depth to collapse down to; never pops below the root.
     *
     * Stops at the first top view that is not plugin-owned: a system view
     * (prompt, PIN entry, confirmation) stays, and so does everything below
     * it. Also stops at a pop the exclusive owner refuses. Used by
     * host_ui_pop_to_plugin to return to a plugin's first view in one step,
     * since plugin root views have no stable pointer for popToAnchor.
     */
    void popPluginViewsToDepth(uint8_t targetDepth);

    /** \brief True while a plugin-owned view sits anywhere on the stack (modals not counted). */
    bool hasPluginOwnedView() const;

    /**
     * \brief Returns the layer a plugin's pop and repaint address: the topmost
     *        modal that is not a system notice, else the top view.
     *
     * A system notice is a modal that is not plugin-owned and asks nothing
     * (IView::isNotice()), such as a feedback toast or the USB drive write
     * indicator. The plugin looks through it and it stays shown.
     */
    IView* pluginTopLayer() const;

    /** \brief Returns the layer on top of the screen: the top modal, else the top view. */
    IView* topLayer() const;

    /**
     * \brief Takes the plugin top layer (pluginTopLayer()) off the screen if
     *        it is plugin-owned: removes the modal or pops the view.
     * \return true if a layer went; false for a system layer, the root view
     *         or a pop the exclusive owner refuses.
     */
    bool popPluginTopLayer();

    /**
     * \brief Removes a view from anywhere in the stack (no-op if absent).
     * The root view is never removed. Used by owners that retire a view
     * object so the stack never references freed memory.
     * \param view View to remove.
     */
    void remove(IView* view);

    /**
     * Get current (top) view
     */
    IView* current() const;

    /**
     * Get view at specific depth (0 = root)
     */
    IView* at(uint8_t depth) const;

    /**
     * Get current stack depth
     */
    uint8_t depth() const { return depth_; }

    /**
     * Check if stack is empty
     */
    bool isEmpty() const { return depth_ == 0; }

    // === Input dispatch ===

    /**
     * Dispatch key press to current view
     * @param key Key character
     *
     * Dropped while keys are ignored (ignoreKeysUntilRelease()). After a
     * plugin-owned layer handled it, the key goes to the event bus as
     * KEY_PRESSED, unless the handler started ignoring keys. A key a system
     * layer received, such as a PIN digit, never goes to the event bus.
     */
    void dispatchKey(char key);

    /**
     * \brief Dispatches a key of an external keyboard to the top modal, else
     *        the top view, through IView::onKeyboard(). A key the receiver
     *        ignores goes to its onKey() as its keypad equivalent
     *        (keypadKeyFor()) and to the event bus like in dispatchKey(), except
     *        that a confirmation (IView::isConfirmation()) takes Y only from
     *        the badge keypad. Dropped while keys are ignored. A long Escape
     *        (KeyboardEvent::Kind::CANCEL) is not dispatched here: the caller
     *        sends it as a long N through dispatchLongPress().
     * \param ev Keyboard event.
     */
    void dispatchKeyboard(const KeyboardEvent& ev);

    /**
     * Dispatch long press to current view
     * @param key Key character
     * @return Result reported by the receiving view (IGNORED if no view
     *         handled the press, or while keys are ignored), so callers can
     *         wire global fallbacks.
     *
     * A long press of N is the system cancel command and never reaches
     * onLongPress(): it cancels the top modal, else the exclusive owner
     * through its cancel callback, else the top view, through onCancel()
     * (REQUEST_POP hides the modal or pops the view, never the root). It
     * returns CONSUMED.
     *
     * After a plugin-owned layer had it, the press goes to the event bus as
     * KEY_LONG_PRESS, unless the handling started ignoring keys: such a press
     * stays with the system.
     */
    InputResult dispatchLongPress(char key);

    /**
     * \brief Ignores every key and long press until drainIgnoredKeys() finds
     *        all keys released.
     */
    void ignoreKeysUntilRelease();

    /**
     * \brief Returns whether keys are ignored (ignoreKeysUntilRelease()).
     *        Takes no lock, so any task may call it.
     */
    bool keysIgnored() const { return keysIgnored_.load(); }

    /**
     * \brief While keys are ignored, drops the buffered keys and ends the
     *        ignore state once no key is held and a prompt that a removed
     *        modal uncovered is rendered.
     * \param keypad Keypad whose buffer is drained.
     * \return true if keys were ignored on entry; the caller then dispatches
     *         no key in this pass.
     */
    bool drainIgnoredKeys(hal::IKeypad& keypad);

    // === Prompts ===

    /**
     * \brief Pushes a confirmation prompt that takes only keys pressed after
     *        it is on the panel.
     * \param prompt Prompt view.
     * \return false, with nothing shown, while a PIN entry is the current view
     *         or the push is refused.
     *
     * Under the stack mutex: pushes the prompt, renders synchronously and then
     * ignores keys until all are released (ignoreKeysUntilRelease()).
     */
    bool pushPrompt(IView* prompt);

    /**
     * \brief Modal counterpart of pushPrompt().
     * \param prompt Prompt view, shown as the top modal.
     * \return false, with nothing shown, while a PIN entry is the current view
     *         or the modal is refused.
     */
    bool showModalPrompt(IView* prompt);

    /**
     * Dispatch tick to current view and modal
     * @param nowMs Current time
     */
    void dispatchTick(uint32_t nowMs);

    // === Rendering ===

    /**
     * \brief Render current view (and modal if present) and flush to display.
     * \param synchronous When true, flush via the blocking display path
     *        (flushSync) so the panel update has fully completed on return.
     *        When false (default), flush asynchronously via the render task.
     */
    void render(bool synchronous = false);

    /**
     * \brief Draws the plugin frame: a 1 px black rectangle on the outermost
     *        pixels of the screen. render() draws it right after each
     *        plugin-owned layer, so it lies over that layer and under any
     *        system modal above it; the low-level plugin flush draws it before
     *        every flush.
     */
    static void drawPluginFrame(hal::IDisplay* display);

    /**
     * Check if any view needs rendering
     */
    bool needsRender() const;

    // === Modal support ===

    /**
     * Show a modal overlay (e.g., toast, context menu). Modals stack: the new
     * one is pushed on top of any already-shown modal and receives input
     * exclusively. If the same modal is already stacked it is lifted to the top.
     * While exclusive ownership is held, only the owner may show a modal: the
     * call must come from the owner's own key or long-press handler.
     * A full modal stack (MAX_MODAL_DEPTH) drops its oldest modal that is not
     * a confirmation (IView::isConfirmation()) to make room; when every
     * stacked modal is a confirmation the new modal is refused and not shown.
     * @param modal Modal view
     */
    void showModal(IView* modal);

    /**
     * Hide the top modal, revealing the next modal beneath it (or the base view).
     */
    void hideModal();

    /**
     * \brief Remove a specific modal from any position in the modal stack.
     *
     * Unlike hideModal() this does not require the modal to be on top; modals
     * stacked above it stay in place. Used to retract an overlay whose backing
     * view object is about to be destroyed (e.g. plugin teardown), so the stack
     * keeps no dangling pointer. No-op if the modal is not currently shown.
     * \param modal The modal view to remove.
     */
    void removeModal(IView* modal);

    /**
     * Check if any modal is active
     */
    bool hasModal() const { return modalDepth_ > 0; }

    /** \brief Whether \p modal is in the modal stack (at any position). */
    bool isModalShown(const IView* modal) const;

    /** \brief Whether \p layer is a view or a modal on the stack. */
    bool contains(const IView* layer) const;

    /** \brief Whether \p modal is the top modal, drawn above everything else. */
    bool isTopModal(const IView* modal) const;

    /** \brief Whether the top view is a badge PIN entry (IView::isPinEntry()). */
    bool isPinEntryOpen() const;

    /**
     * \brief Whether a confirmation (IView::isConfirmation()) is open as a
     *        view or a modal.
     */
    bool hasConfirmation() const;

    /**
     * Get the top (input-receiving) modal view, or nullptr if none.
     */
    IView* getModal() const { return modalDepth_ > 0 ? modals_[modalDepth_ - 1] : nullptr; }

    /**
     * Force the next render to use FULL refresh (manual anti-ghosting).
     */
    void forceFullRefresh() { forceRefresh(hal::RefreshMode::FULL); }

    /**
     * \brief Escalates the refresh mode of the next render.
     * \param mode Minimum refresh mode to use; a stronger already-pending mode
     *        wins. FULL/FAST reset the HAL ghost-escalation counters as defined
     *        in EpaperDisplay. Any view may call this at any time (e.g. games
     *        or other high-churn content that wants a clean panel).
     *
     * Also marks the current view dirty so the request takes effect on the
     * next render pass without requiring a separate markDirty().
     */
    void forceRefresh(hal::RefreshMode mode);

    /**
     * \brief Holds the stack mutex for its lifetime, so the holder's checks
     *        and framebuffer writes never interleave with a stack change or a
     *        render (plugin low-level drawing).
     */
    class Guard {
    public:
        static constexpr uint32_t WAIT_FOREVER = UINT32_MAX;
        /// Waits at most `timeoutMs` for the mutex; held() tells whether it got it.
        explicit Guard(uint32_t timeoutMs);
        ~Guard();
        Guard(const Guard&) = delete;
        Guard& operator=(const Guard&) = delete;
        bool held() const { return held_; }

    private:
        bool held_;
    };

    // === Exclusive lock (e.g. for FIDO2 prompts) ===

    /**
     * Callback that ends the exclusive owner's interaction and releases the
     * stack
     */
    using ExclusiveCancel = void(*)();

    /**
     * \brief Acquires exclusive ownership of the view stack.
     * \param owner Caller-supplied identity token (use the view pointer or a static address).
     * \param onCancel Run by cancelExclusive(); nullptr if the owner cannot be
     *        cancelled.
     * \return true if lock acquired, false if already held by someone else.
     *
     * While exclusive ownership is held, push/pop/replace/showModal from anyone
     * other than the owner are rejected with a warning log. A push or pop counts
     * as the owner's when the owner is the view pushed or popped, a modal when
     * it is shown from the owner's key or long-press handler. An owner token
     * that is not a view therefore freezes the stack until it is released or
     * cancelled.
     */
    bool acquireExclusive(const void* owner, ExclusiveCancel onCancel = nullptr);

    /**
     * \brief Releases exclusive ownership.
     * \param owner Must match the token used in acquireExclusive.
     * \return true if released, false if owner mismatch or not held.
     */
    bool releaseExclusive(const void* owner);

    /**
     * \brief Asks the exclusive owner to give up the stack.
     *
     * Runs the owner's cancel callback synchronously, with the stack mutex
     * held. No-op without an owner or without a callback. System paths that
     * clear the stack (lock, bootloader) call this first.
     */
    void cancelExclusive();

    /**
     * \brief Returns current exclusive owner, or nullptr if none.
     */
    const void* exclusiveOwner() const { return exclusiveOwner_; }

    // === Inactivity timeout ===

    /**
     * Callback type for inactivity timeout
     */
    using InactivityCallback = void(*)();

    /**
     * Set inactivity timeout callback
     * @param callback Function to call when timeout expires
     * @param timeoutMs Timeout in milliseconds (0 to disable)
     */
    void setInactivityTimeout(InactivityCallback callback, uint32_t timeoutMs);

    /**
     * Reset inactivity timer (called automatically on every short and long key press)
     */
    void resetInactivityTimer();

    /**
     * \brief Milliseconds since the last recorded input activity.
     * \param nowMs Current time in milliseconds (same clock as checkInactivity).
     * \return Idle time, or 0 if no activity has been recorded yet.
     */
    uint32_t idleMs(uint32_t nowMs) const;

    /**
     * Check and handle inactivity (call in tick/loop)
     * @param nowMs Current time in milliseconds
     */
    void checkInactivity(uint32_t nowMs);

    // === Root view ===

    /**
     * Callback type for a return to the root view
     */
    using RootCallback = void(*)();

    /**
     * \brief Sets the callback for every return to the root view.
     * \param callback Runs synchronously, with the stack mutex held, whenever a
     *        pop or remove leaves the root view as the only view; nullptr
     *        disables it.
     */
    void setOnRootReached(RootCallback callback);

    /** Callback that tells whether the badge is locked. */
    using LockQuery = bool(*)();

    /**
     * \brief Sets the lock query for plugin-owned layers (push()).
     * \param query Runs with the stack mutex held and takes no lock; nullptr
     *        counts as unlocked.
     */
    void setLockQuery(LockQuery query);

    /**
     * \brief Marks the top view dirty and the modal composite for repainting,
     *        so the next render draws (and captures) every shown layer.
     */
    void requestRepaint();

    /**
     * \brief Tells the top view and every shown modal that the list
     *        navigation changed (IView::onListNavChanged()) and repaints
     *        them (requestRepaint()).
     */
    void listNavChanged();

    /**
     * \brief Announces the top layer after it was drawn outside render(), such
     *        as by a plugin's low-level drawing: the first such drawing of a
     *        layer that became the top is announced without user input.
     */
    void announceDrawn();

    /// Longest hold of holdAnnouncements(), counted in dispatchTick() time.
    static constexpr uint32_t ANNOUNCE_HOLD_MAX_MS = 500;

    /**
     * \brief Holds the speech output announcements of a plugin-owned top
     *        layer until the matching releaseAnnouncements(), at most
     *        ANNOUNCE_HOLD_MAX_MS: a plugin call shows a layer and then
     *        amends its description. A top layer that is not plugin-owned is
     *        announced at once. Holds nest.
     */
    void holdAnnouncements();

    /**
     * \brief Ends a holdAnnouncements(). The last release announces what
     *        changed meanwhile, or leaves it to the next render when a layer
     *        still waits for one.
     */
    void releaseAnnouncements();

    /**
     * \brief Describes one layer of the stack, a view or a modal, under the
     *        stack mutex: the getter of its default description (its
     *        describe(), without bound amendments), e.g. into a
     *        DescriptionRecorder that is read and then amended.
     * \param timeoutMs Maximum wait for the stack mutex.
     * \return false if \p layer is not on the stack or the mutex stayed busy.
     */
    bool describeLayer(const IView* layer, IDescribeSink& sink, DescribeDetail detail,
                       uint32_t timeoutMs) const;

#if FEATURE_AGENT_DEBUG
    /**
     * \brief Writes depth, view names, modal names and exclusive state.
     * \param w Writer positioned inside an open JSON object.
     * \param timeoutMs Maximum wait for the stack mutex.
     * \param withTop Also write the full description of the top modal or view.
     * \return false if the mutex was not acquired in time (nothing written).
     */
    bool describe(core::JsonWriter& w, uint32_t timeoutMs, bool withTop) const;

    /**
     * \brief needsRender() with a bounded wait for the stack mutex.
     * \param timeoutMs Maximum wait for the stack mutex.
     * \param dirty Output: whether any view needs rendering.
     * \return false if the mutex was not acquired in time.
     */
    bool debugNeedsRender(uint32_t timeoutMs, bool& dirty) const;

    /** \brief Name of the task holding the stack mutex, or nullptr while it is free. */
    const char* debugMutexHolder() const { return core::debugMutexHolderName(mutex_); }
#endif

    static constexpr uint8_t MAX_MODAL_DEPTH = 4;

private:
    ViewStack() = default;

    IView* stack_[MAX_DEPTH] = {};
    uint8_t depth_ = 0;
    IView* modals_[MAX_MODAL_DEPTH] = {};
    uint8_t modalDepth_ = 0;
    IView* pendingPush_ = nullptr;
    void* pendingContext_ = nullptr;
    // Strongest refresh mode requested for the next flush. Starts at FULL so
    // the very first render after boot fully cleans the panel; afterwards it
    // resets to PARTIAL_LIGHT ("no extra requirement") and transitions or
    // views escalate it as needed.
    hal::RefreshMode pendingRefresh_ = hal::RefreshMode::FULL;
    // The framebuffer composite (base view + modal stack) must be repainted
    // from the bottom up, e.g. after a modal was dismissed so nothing of it
    // lingers. Independent of the refresh waveform above.
    bool needsCompositeRepaint_ = false;
    const void* exclusiveOwner_ = nullptr;
    ExclusiveCancel exclusiveCancel_ = nullptr;
    // View whose onKey/onLongPress is running, nullptr outside a key dispatch.
    const IView* keyTarget_ = nullptr;
    std::atomic<bool> keysIgnored_{false};
    // A removed modal uncovered a prompt; the next render flushes synchronously.
    bool promptRevealed_ = false;
    LockQuery lockQuery_ = nullptr;
    SemaphoreHandle_t mutex_ = nullptr;

    void ensureMutex();
    bool showPrompt(IView* prompt, bool modal);

    // Unlocked helpers used when the caller already holds mutex_.
    void push_unlocked(IView* view, void* context);
    bool pop_unlocked();
    void remove_unlocked(IView* view);
    void hideModal_unlocked();
    void removeModal_unlocked(IView* modal);
    void revealAfterModal_unlocked();
    InputResult longPress_unlocked(char key);
    void cancelTop_unlocked();
    void escalatePending_unlocked(hal::RefreshMode mode);
    IView* topLayer_unlocked() const;
    bool topIsPluginOwned_unlocked() const;
    bool refusesPluginLayer_unlocked(const IView* layer, bool modal) const;
    /// Whether a hold (holdAnnouncements()) defers the announcement of the top layer.
    bool announcementsHeld_unlocked() const;
    /// Hands the top layer to the speech output after a render pass.
    void announce_unlocked();
    /// Starts the life of a layer on the stack: a fresh capture, announced in FULL once it is the top.
    void enter_unlocked(IView* layer);
    /// Renders one layer with its text captured, clears its dirty flag and
    /// draws the plugin frame over a plugin-owned layer.
    void renderLayer_unlocked(IView* layer, bool partial, hal::IDisplay* display);

    // Inactivity timeout
    InactivityCallback inactivityCallback_ = nullptr;
    uint32_t inactivityTimeoutMs_ = 0;
    uint32_t lastActivityMs_ = 0;

    RootCallback rootCallback_ = nullptr;

    // Since the last render: a layer entered as the top (push, replace, modal
    // shown) or a layer below the old top became the top again (pop, modal
    // hidden).
    bool topEntered_ = false;
    bool topResumed_ = false;
    /// A view entered under a modal and becomes the entered top once the last modal leaves.
    bool baseEntered_ = false;
    uint8_t announceHold_ = 0;     ///< Open holdAnnouncements() calls.
    uint32_t holdSinceMs_ = 0;     ///< dispatchTick() time the outermost hold started.
    uint32_t nowMs_ = 0;           ///< Time of the last dispatchTick().
    bool announceDeferred_ = false;  ///< A hold deferred the last announcement.
};

} // namespace cdc::ui
