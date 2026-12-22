#pragma once

#include "cdc_hal/IDisplay.h"
#include "cdc_ui/DescribeSink.h"
#include "cdc_ui/KeyboardInput.h"
#include <cstdint>

namespace cdc::ui {

class T9InputView;

/**
 * Result of input handling
 */
enum class InputResult : uint8_t {
    CONSUMED,       // Input was handled, may need re-render
    IGNORED,        // Input was not handled
    REQUEST_POP,    // View wants to be popped (back/cancel)
    REQUEST_PUSH    // Not evaluated by ViewStack (handled like CONSUMED); a view pushes a child itself
};

/**
 * View interface - base for all UI screens
 *
 * Views are stateful screen components that handle rendering and input.
 * They are managed by ViewStack for navigation.
 *
 * Reference: ~/GIT/cdc-badge-os-legacy/components/cdc_badge/views.h
 */
class IView {
public:
    virtual ~IView() = default;

    // === Lifecycle ===

    /**
     * Called when view becomes active (pushed or becomes top)
     * @param context Optional context data from parent
     */
    virtual void onEnter(void* context = nullptr) = 0;

    /**
     * Called when view is being removed from stack
     */
    virtual void onExit() = 0;

    /**
     * Called when view becomes visible again (child popped)
     */
    virtual void onResume() = 0;

    /**
     * Called when the view is covered by another view or modal (still on the
     * stack but no longer active). Counterpart to onResume(). Default no-op.
     */
    virtual void onPause() {}

    /**
     * \brief The list navigation changed (setListNav()). Called on the top
     *        view and on every shown modal, with the stack mutex held.
     *        Default no-op.
     */
    virtual void onListNavChanged() {}

    // === Rendering ===

    /**
     * Render view content to display buffer
     * @param partial True for partial update, false for full refresh
     */
    virtual void render(bool partial) = 0;

    /**
     * Check if view needs re-rendering
     */
    virtual bool needsRender() const = 0;

    /**
     * Mark view as needing re-render
     */
    virtual void markDirty() = 0;

    /**
     * Clear the dirty flag. Called automatically by ViewStack after a
     * successful `render()` pass. Subclasses that animate or update every
     * tick must call `markDirty()` themselves in `onTick()`.
     */
    virtual void clearDirty() = 0;

    /**
     * Whether this view's partial updates should use RefreshMode::PARTIAL_LIGHT,
     * i.e. never be periodically promoted to a full refresh. Views whose updates
     * are tiny and low-churn (e.g. the lock-screen clock) return true so the
     * panel does not flicker through a forced full refresh while idle. A full
     * refresh still happens on the next view change.
     */
    virtual bool prefersLightRefresh() const { return false; }

    /**
     * Refresh mode requested when this view is revealed by a stack transition
     * (push/pop/replace or a modal being dismissed over it). The default
     * PARTIAL keeps transitions flash-free; ghosting is bounded by the HAL
     * escalation chain (see feature_flags.h). Views that render dithered
     * grayscale or large dark regions can return FAST or FULL to get a clean
     * base for their first paint.
     */
    virtual hal::RefreshMode preferredEnterRefresh() const { return hal::RefreshMode::PARTIAL; }

    // === Input ===

    /**
     * Handle key press
     * @param key Key character ('0'-'9', 'Y', 'N', etc.)
     * @return Input result
     */
    virtual InputResult onKey(char key) = 0;

    /**
     * \brief Handles a key of an external keyboard (optional).
     * \param ev The key after the keyboard layout.
     * \return IGNORED (the default) to get the key as its keypad equivalent
     *         through onKey() (keypadKeyFor()), any other result as onKey().
     */
    virtual InputResult onKeyboard(const KeyboardEvent& ev) { (void)ev; return InputResult::IGNORED; }

    /**
     * Handle long key press (optional)
     * @param key Key character; never 'N': a long press of N is a system
     *        command that ViewStack turns into onCancel()
     * @return Input result
     */
    virtual InputResult onLongPress(char key) { (void)key; return InputResult::IGNORED; }

    /**
     * \brief Cancels the view's interaction (long press of N on the top view
     *        or top modal).
     * \return REQUEST_POP to have the stack close the view (pop it, or hide it
     *         as a modal); CONSUMED when the view closed itself through its
     *         cancel path and notified its owner; IGNORED from a modal that
     *         is a state notice and no cancel target (the stack passes the
     *         cancel on as if the modal were not there). A base view that
     *         returns IGNORED is closed like REQUEST_POP.
     *
     * The default closes the view. Views with a cancel callback override it
     * and run that callback.
     */
    virtual InputResult onCancel() { return InputResult::REQUEST_POP; }

    /**
     * \brief Returns whether this view takes a PIN; ViewStack shows no prompt
     *        over such a view.
     */
    virtual bool isPinEntry() const { return false; }

    /**
     * \brief Returns whether this view asks the user to confirm or deny a
     *        request (Y/N dialog, presence prompt, pairing or consent
     *        prompt). A full modal stack never drops a confirmation, and a
     *        language reload waits until none is open.
     */
    virtual bool isConfirmation() const { return false; }

    /**
     * \brief Returns whether this view only shows a message and asks the user
     *        nothing (a toast). A plugin's pop and repaint look through such a
     *        modal unless it is plugin-owned (ViewStack::pluginTopLayer()).
     */
    virtual bool isNotice() const { return false; }

    /**
     * \brief Returns this view as a T9 text input (T9InputView or a subclass
     *        such as PasswordT9View), else nullptr.
     */
    virtual T9InputView* asT9Input() { return nullptr; }

    // === Periodic ===

    /**
     * Called periodically for animations/timers
     * @param nowMs Current time in milliseconds
     */
    virtual void onTick(uint32_t nowMs) { (void)nowMs; }

    // === Footer ===

    /**
     * Get footer hint text (e.g., "[Y] OK [N] Back")
     * Return nullptr for no footer
     */
    virtual const char* getFooterHint() const { return nullptr; }

    /**
     * Override the footer hint at runtime. Default is a no-op; views that
     * support custom footers (ListView, T9InputView, ...) override this to
     * persist the hint. The string is NOT copied by the view - caller
     * (typically PluginUiState) must keep it alive while the view is shown.
     * \param hint Footer text, or nullptr to clear the override.
     */
    virtual void setFooterHint(const char* hint) { (void)hint; }

    /**
     * Register opaque hooks fired when this view is hidden (covered: onPause,
     * or taken off the stack: onExit) and shown again (onResume). Default is a
     * no-op; ViewBase persists them and fires them from its onExit, onPause
     * and onResume, which an override must call for the hooks to run. Lets callers
     * (e.g. PluginUiState) react to a view being covered, left or revealed
     * without enumerating concrete view types. Pass nullptr to clear a hook.
     * \param onHide Called from onPause() and onExit(), or nullptr.
     * \param onShow Called from onResume(), or nullptr.
     * \param userData Opaque pointer passed back to both hooks.
     */
    virtual void setLifecycleHooks(void (*onHide)(void*), void (*onShow)(void*), void* userData) {
        (void)onHide; (void)onShow; (void)userData;
    }

    /**
     * \brief Marks this view as shown on behalf of a plugin.
     * ViewStack draws the plugin frame over every plugin-owned layer.
     * Default is a no-op; ViewBase stores the mark.
     */
    virtual void setPluginOwned(bool owned) { (void)owned; }

    /** \brief True if this view is shown on behalf of a plugin. */
    virtual bool isPluginOwned() const { return false; }

    // === Identity ===

    /**
     * Get view name for debugging
     */
    virtual const char* getName() const = 0;

    /**
     * \brief Reports what this view shows, for speech output and the agent
     *        debug interface.
     * \param sink Receiver of the description.
     * \param detail FULL for everything on screen, FOCUS for what input changes.
     *
     * The default reports the text the view drew (describeCaptured()). An
     * override starts from a default, the captured text or the describe() of
     * its base class, and amends it: it drops, spells or replaces lines
     * (LineAmend) and adds what the pixels do not tell.
     */
    virtual void describe(IDescribeSink& sink, DescribeDetail detail) const;

    /**
     * \brief Whether the text this view draws is captured (TextCapture): false
     *        for a view whose describe() never reads the capture and for a
     *        view that draws a secret, such as PIN digits.
     */
    virtual bool capturesText() const { return true; }

protected:
    /**
     * \brief Reports the captured text of this view: FULL all lines, FOCUS
     *        the lines the last render added or changed. Kept lines go out as
     *        one text(), a spelled line as spelled().
     * \param amend Decides on each line, nullptr keeps every line.
     * \param ctx Passed to \p amend.
     */
    void describeCaptured(IDescribeSink& sink, DescribeDetail detail, LineAmend amend = nullptr,
                          const void* ctx = nullptr) const;

    /** \brief Reports the footer hint as the keys of the view, in FULL only. */
    void describeKeys(IDescribeSink& sink, DescribeDetail detail) const {
        if (detail == DescribeDetail::FULL) sink.keys(getFooterHint());
    }
};

/**
 * ViewBase - Default implementation of IView
 *
 * Provides common functionality for views:
 * - Dirty flag management
 * - Title storage
 * - Default lifecycle handlers
 */
class ViewBase : public IView {
public:
    virtual ~ViewBase() = default;

    // Lifecycle with default implementations
    void onEnter(void* context) override {
        (void)context;
        dirty_ = true;
    }

    void onExit() override {
        if (onHide_) onHide_(lifecycleUserData_);
    }

    void onResume() override {
        dirty_ = true;
        if (onShow_) onShow_(lifecycleUserData_);
    }

    void onPause() override {
        if (onHide_) onHide_(lifecycleUserData_);
    }

    void setLifecycleHooks(void (*onHide)(void*), void (*onShow)(void*), void* userData) override {
        onHide_ = onHide;
        onShow_ = onShow;
        lifecycleUserData_ = userData;
    }

    void setPluginOwned(bool owned) override { pluginOwned_ = owned; }
    bool isPluginOwned() const override { return pluginOwned_; }

    // Dirty flag management
    bool needsRender() const override { return dirty_; }
    void markDirty() override { dirty_ = true; }
    void clearDirty() override { dirty_ = false; }

    // Footer override (universal). Subclasses that wire their own
    // getFooterHint() can still consult customFooter_ first.
    void setFooterHint(const char* hint) override {
        customFooter_ = hint;
        dirty_ = true;
    }
    const char* getFooterHint() const override { return customFooter_; }

protected:
    void setTitle(const char* title) { title_ = title; }
    const char* getTitle() const { return title_; }

    bool dirty_ = true;
    const char* title_ = nullptr;
    const char* customFooter_ = nullptr;

    void (*onHide_)(void*) = nullptr;
    void (*onShow_)(void*) = nullptr;
    void* lifecycleUserData_ = nullptr;
    bool pluginOwned_ = false;
};

} // namespace cdc::ui
