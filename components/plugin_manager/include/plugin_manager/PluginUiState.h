/**
 * \file PluginUiState.h
 * \brief Singleton that owns plugin-pushed UI views (lists, context menus,
 *        confirms, inputs, canvas, info); the toast and the image and
 *        Markdown viewers are shared views outside it.
 *
 * Bridges between the host_ui_* C-API surface called from WASM and the
 * cdc::ui::ViewStack. Holds the per-view callback wiring + the small amount
 * of mutable state the host needs (last entered text/int/date/time, the
 * exclusive-lock token, and the inactivity action id) so host_api_ui_views.cpp
 * stays a thin extern-C adapter.
 */

#pragma once

#include "plugin_manager/PluginActionQueue.h"
#include "plugin_manager/Raii.h"
#include "plugin_manager/host_api.h"

#include "cdc_views/ConfirmView.h"
#include "cdc_views/ListView.h"
#include "cdc_views/ContextMenuView.h"
#include "cdc_views/T9InputView.h"
#include "cdc_views/PasswordT9View.h"
#include "cdc_views/PinEntryView.h"
#include "cdc_views/SliderView.h"
#include "cdc_views/ColorPickerView.h"
#include "cdc_views/IconPickerView.h"
#include "cdc_views/DateInputView.h"
#include "cdc_views/TimeInputView.h"
#include "cdc_views/CanvasView.h"
#include "cdc_views/InfoView.h"

#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <string>
#include <vector>

namespace cdc::plugin_manager {

class PluginUiState {
public:
    [[nodiscard]] static PluginUiState& instance() noexcept;

    // View push helpers - return HOST_OK or HOST_ERR_*.
    // `replace_top` means: if one of our list views is the current top of the
    // view stack (also an earlier one that a pop revealed), swap it out (no
    // second push). Lets a plugin "refresh" its own list without growing the
    // stack.
    [[nodiscard]] int pushList   (const char* title, const ui_item_t* items, uint16_t count,
                                  uint32_t select_action_id, uint32_t menu_action_id,
                                  bool replace_top = false);
    /// Redraw a single row of the current plugin list in place (partial refresh).
    [[nodiscard]] int updateListItem(uint16_t index, const ui_item_t* item);
    /// Insert a row at `index` into the current plugin list (rebuild + partial refresh).
    [[nodiscard]] int insertListItem(uint16_t index, const ui_item_t* item);
    /// Remove the row at `index` from the current plugin list (rebuild + partial refresh).
    [[nodiscard]] int removeListItem(uint16_t index);
    /// Set the speech output alt text of row `index` of the current plugin list ("" for none).
    [[nodiscard]] int setListItemAlt(uint16_t index, const char* alt);
    [[nodiscard]] int pushContextMenu(const char* title, const ui_item_t* items, uint16_t count,
                                       uint32_t select_action_id);
    [[nodiscard]] int pushConfirm(const char* text, uint8_t icon, uint32_t action_id);
    // `masked` shows the entry as a password (PasswordT9View).
    [[nodiscard]] int pushT9     (const char* title, const char* initial,
                                  uint16_t max_len, uint32_t action_id,
                                  bool masked = false);
    // PIN entry not bound to the badge PIN and not a system PIN entry; it
    // waits for pinEntryResult after each confirm.
    [[nodiscard]] int pushPin    (const char* title, uint8_t max_len, uint8_t max_attempts,
                                  uint32_t action_id);
    /// The plugin's verdict on the last confirmed PIN: `correct` pops the PIN
    /// entry, otherwise it counts a wrong PIN. HOST_ERR_NOT_FOUND unless a PIN
    /// entry waits for a verdict.
    [[nodiscard]] int pinEntryResult(bool correct);
    [[nodiscard]] int pushSlider (const char* title, int32_t min, int32_t max, int32_t init,
                                  int32_t step, const char* unit, uint32_t action_id);
    [[nodiscard]] int pushDate   (const char* title, uint8_t d, uint8_t m, uint16_t y,
                                  uint32_t action_id);
    [[nodiscard]] int pushTime   (const char* title, uint8_t h, uint8_t m, uint32_t action_id);
    [[nodiscard]] int pushColorPicker(uint8_t r, uint8_t g, uint8_t b, uint32_t action_id);
    [[nodiscard]] int pushIconPicker(const char* title, uint16_t preselect, uint32_t action_id);
    /// Show a title and a body text; replaces the plugin's previous info view.
    [[nodiscard]] int pushInfo   (const char* title, const char* body);

    [[nodiscard]] int pushCanvas (const char* title, uint32_t key_action_id,
                                  uint32_t widget_action_id);
    [[nodiscard]] int setCanvasLongPressAction(uint32_t action_id);
    /// The plugin canvas, or nullptr when there is none or callerMayUseUi() is false.
    [[nodiscard]] cdc::ui::CanvasView* canvasView();
    /// Show the plugin canvas as recorded, or remember that while commits are held.
    void commitCanvas(bool full_refresh);
    /// Hold canvas commits while more actions of a run follow. Called from the tick task under the plugin
    /// call lock, like every commit.
    void holdCanvasCommits(bool hold) { hold_commits_ = hold; }
    /// Show the canvas if a held commit still waits; a commit after the hold covers the held ones.
    void showHeldCanvas();

    [[nodiscard]] int acquireExclusive();
    [[nodiscard]] int releaseExclusive();
    [[nodiscard]] int setInactivity(uint32_t timeout_ms, uint32_t action_id);
    /// Fires the plugin inactivity action once the UI has been idle for the
    /// configured time; re-arms when input resumes. Called from the tick task.
    void pollInactivity(uint32_t nowMs);
    /// True if the plugin running the current host call is the foreground
    /// plugin and the badge is unlocked. Every plugin UI, canvas and display
    /// host call requires it; a refused call changes nothing on screen.
    [[nodiscard]] static bool callerMayUseUi();
    /// True if `view` is one of this plugin UI's own views (list, input, canvas, modal).
    [[nodiscard]] bool ownsView(const cdc::ui::IView* view) const;
    /// True if the badge is unlocked, `plugin` is the foreground plugin, nobody but the plugin holds
    /// the view stack exclusively, and one of its views currently has input
    /// focus (top of the view stack, or the top modal).
    [[nodiscard]] bool hasInputFocus(const void* plugin) const;

    [[nodiscard]] int consumeInputText(char* out, size_t out_size);
    [[nodiscard]] int consumeInputInt (int32_t* out);
    [[nodiscard]] int setViewFooter   (const char* hint);
    [[nodiscard]] int setViewEmpty    (const char* text);
    /// Wire hide/show callbacks on the current view, which must be one of the
    /// plugin's own (HOST_ERR_NOT_FOUND otherwise). When that view is covered
    /// or leaves the view stack (hide) or is revealed (show) the action id is
    /// queued. Replacing a list keeps the hooks on the new list.
    [[nodiscard]] int setViewLifecycle(uint32_t hide_action_id, uint32_t show_action_id);

    /// Queue plugin_on_button(code) for the tick task if a plugin view has the
    /// input focus (top modal or top view). Thread-safe.
    void queueButton(uint32_t code);

    /// Remove and return every action the plugin's views queued (selections,
    /// input results, canvas keys, hide/show hooks), oldest first. The tick
    /// task delivers them via plugin_on_action, never from inside a view
    /// callback or a plugin call. Thread-safe.
    [[nodiscard]] PluginActionQueue::Batch takeActions();
    /// True while an action waits for the tick task. Thread-safe.
    [[nodiscard]] bool hasQueuedActions();
    /// True once the foreground plugin has pushed a view onto the view stack
    /// since the last resetForPluginStop().
    [[nodiscard]] bool viewShown() const { return view_shown_.load(); }

    /// Plugin calls it when its outermost call starts: while the calling
    /// plugin may use the UI (callerMayUseUi()), holds the speech output
    /// announcements of its own top layer until endPluginCall()
    /// (ViewStack::holdAnnouncements()), so a layer the call shows is
    /// announced with the description the call commits
    /// (host_ui_desc_commit). Thread-safe.
    void beginPluginCall();
    /// Ends the hold of beginPluginCall(); Plugin calls it when its
    /// outermost call returns. Thread-safe.
    void endPluginCall();

    /// Drop ownership of every plugin-pushed view and reset transient state.
    /// Called by PluginManager when the active plugin stops. Removes the
    /// plugin's views and modals from any depth of the view stack before
    /// destroying them, and drops queued actions. Views are destroyed
    /// only here, never inline while user input is being dispatched.
    void resetForPluginStop();

private:
    PluginUiState() = default;
    ~PluginUiState() = default;
    PluginUiState(const PluginUiState&) = delete;
    PluginUiState& operator=(const PluginUiState&) = delete;

    struct ListState {
        std::unique_ptr<cdc::ui::ListView> view;
        PsramUniquePtr<cdc::ui::ListItem>  items;      // capacity-sized
        PsramUniquePtr<char>               title_buf;
        PsramUniquePtr<char>               footer_buf;
        PsramUniquePtr<char>               empty_buf;
        PsramUniquePtr<uint32_t>           item_ids;   // capacity-sized
        // One owned label buffer per row (size == count); items[i].label points
        // at labels[i], items[i].alt at the alt text after its label, if any.
        // Kept aligned with items on insert/remove so rows move in place
        // without rebuilding a packed string pool or re-init'ing the view.
        std::vector<PsramUniquePtr<char>>  labels;
        uint32_t                           select_action_id = 0;
        uint32_t                           menu_action_id   = 0;
        uint16_t                           count            = 0;
        uint16_t                           capacity         = 0;

        /// Item id of row \p index, 0 if there is none. Safe on any task.
        uint32_t itemId(uint16_t index) const;
    };
    struct ContextMenuState {
        std::unique_ptr<cdc::ui::ContextMenuView> view;
        PsramUniquePtr<cdc::ui::ContextMenuItem>  items;
        PsramUniquePtr<char>                      string_pool;
        PsramUniquePtr<char>                      title_buf;
        PsramUniquePtr<uint32_t>                  item_ids;
        uint32_t                                  select_action_id = 0;
        uint16_t                                  count            = 0;
    };
    struct ConfirmState {
        std::unique_ptr<cdc::ui::ConfirmView> view;
        PsramUniquePtr<char>                  footer_buf;
        uint32_t                              action_id = 0;
    };
    struct InputState {
        std::unique_ptr<cdc::ui::T9InputView>      t9_view;
        std::unique_ptr<cdc::ui::PinEntryView>     pin_view;
        std::unique_ptr<cdc::ui::SliderView>       slider_view;
        std::unique_ptr<cdc::ui::DateInputView>    date_view;
        std::unique_ptr<cdc::ui::TimeInputView>    time_view;
        std::unique_ptr<cdc::ui::ColorPickerView>  color_view;
        std::unique_ptr<cdc::ui::IconPickerView>   icon_view;
        PsramUniquePtr<char>                       footer_buf;
        PsramUniquePtr<char>                       title_buf;
        PsramUniquePtr<char>                       unit_buf;
        uint32_t                                   action_id = 0;
        std::string                                last_text;
        int32_t                                    last_int  = 0;
        bool                                       has_int   = false;
        uint32_t                                   last_date = 0;
        uint16_t                                   last_time = 0;
        bool                                       pin_pending = false;
    };
    struct InfoState {
        std::unique_ptr<cdc::ui::InfoView> view;
    };
    // Hide/show action ids of one plugin view; the view is the hooks' userData.
    struct ViewHooks {
        const cdc::ui::IView* view = nullptr;
        uint32_t              hide_action = 0;
        uint32_t              show_action = 0;
    };
    struct CanvasState {
        std::unique_ptr<cdc::ui::CanvasView> view;
        PsramUniquePtr<char>                 title_buf;
        PsramUniquePtr<char>                 footer_buf;
        uint32_t                             key_action_id        = 0;
        uint32_t                             widget_action_id     = 0;
        uint32_t                             long_press_action_id = 0;
        bool                                 commit_held          = false;  // commit waits for the end of the hold
        bool                                 full_held            = false;  // that commit asks for a full refresh
    };

    // Callbacks invoked by ViewStack-managed views. They forward via the
    // singleton so the underlying cdc::ui types stay unaware of plugins.
    static void onListSelect(uint16_t index, void* userData);
    static void onListMenu  (uint16_t index, void* userData);
    static void onConfirmYes(void* userData);
    static void onConfirmNo (void* userData);
    static void onT9Save    (const char* text);
    static bool onPinVerify (const char* pin);
    static void onSliderSave(uint16_t value);
    static void onDateSave  (uint8_t day, uint8_t month, uint16_t year);
    static void onTimeSave  (uint8_t hour, uint8_t minute);
    static void onColorSave (uint8_t r, uint8_t g, uint8_t b);
    static void onIconSave  (cdc::ui::IconId icon, void* userData);
    static void onIconCancel(void* userData);
    // Cancel trampolines: onInputCancel for self-popping inputs (T9, slider,
    // date, time, color); onPinCancel pops the PinEntryView first.
    static void onInputCancel();
    static void onPinCancel ();
    // A wrong PIN counted by the PinEntryView; at the attempt limit it pops
    // the view and reports the lockout.
    static void onPinFailure(bool lockedOut);
    // ViewStack::ExclusiveCancel of the plugin's exclusive lock.
    static void onExclusiveCancel();
    static void onViewHide(void* userData);
    static void onViewShow(void* userData);
    /// Queue the hide or show action recorded for `view`. Thread-safe.
    void queueViewHook(const void* view, bool hide);
    /// Record and wire the hooks of a plugin view; false when the table is full.
    bool setViewHooks(cdc::ui::IView* view, uint32_t hide_action_id, uint32_t show_action_id);
    /// Move the hooks of `from` to `to` without firing them.
    void moveViewHooks(cdc::ui::IView* from, cdc::ui::IView* to);
    /// Queue plugin_on_action(action_id, idx, data) for the tick task.
    /// Thread-safe.
    void queueAction(uint32_t action_id, uint32_t idx = 0, uint32_t data = 0);
    static void onCanvasKey      (char key, uint32_t focused_widget);
    static void onCanvasLongPress(char key);
    static void onCanvasWidget   (uint32_t widget_id, cdc::ui::CanvasView::WidgetEvent event);
    static void onCanvasAnim     (uint32_t action_id, uint32_t handle, uint32_t ref_id);

    /// True if `view` is one of this plugin UI's list views, the last built
    /// one or an earlier one still kept.
    [[nodiscard]] bool ownsList(const cdc::ui::IView* view) const;
    /// Frees the earlier lists that are no longer on the view stack, with
    /// their view hooks; the lists still on it stay in the graveyard.
    void freeListsOffStack();

    /// Grow the active list's capacity arrays (and re-point the view) so an
    /// insert has room. Returns false on OOM. Caller must hold listEditMutex.
    bool growList(uint16_t need);

    /// Push one of the plugin's own views onto the view stack and record
    /// that the plugin has shown a view. HOST_ERR_BUSY if the stack refused it.
    [[nodiscard]] int pushView(cdc::ui::IView* view);

    /// Show one of the plugin's own modals. HOST_ERR_BUSY if the stack refused it.
    [[nodiscard]] int showModal(cdc::ui::IView* modal);
    /// Removes the current input view from the ViewStack and parks the state in
    /// the graveyard, so a push issued from inside that view's own callback
    /// never frees the object mid-dispatch.
    void retireInput();
    void retireCanvas();
    void retireConfirm();
    void retireContextMenu();
    void retireInfo();

public:
    void dispatchContextSelect(uint8_t idx);

private:

    std::unique_ptr<ListState> list_;
    ContextMenuState ctxmenu_{};
    ConfirmState     confirm_{};
    InputState       input_{};
    CanvasState      canvas_{};
    InfoState        info_{};
    // Earlier ListStates that were superseded by another pushList while still
    // on the view stack. A list leaves on the next pushList once it is off the
    // stack, the rest on plugin stop, so a view ViewStack still references is
    // never freed. Bounded by the view stack depth.
    std::vector<std::unique_ptr<ListState>>     list_graveyard_;
    // Same deferred-destruction rule for the other view kinds. Bounded: only
    // the most recently retired state can still be mid-callback.
    static constexpr size_t kGraveyardMax = 4;
    std::vector<InputState>       input_graveyard_;
    std::vector<CanvasState>      canvas_graveyard_;
    std::vector<ConfirmState>     confirm_graveyard_;
    std::vector<ContextMenuState> ctxmenu_graveyard_;
    std::vector<InfoState>        info_graveyard_;
    const void*  exclusive_token_   = nullptr;
    uint32_t     inactivity_action_ = 0;
    uint32_t     inactivity_timeout_ms_ = 0;
    bool         inactivity_fired_ = false;
    static constexpr size_t kMaxViewHooks = 8;
    std::array<ViewHooks, kMaxViewHooks> view_hooks_{};  // guarded by actionQueueMutex()
    PluginActionQueue action_queue_;       // guarded by actionQueueMutex()
    bool         hold_commits_ = false;
    std::atomic<bool> view_shown_{false};
    std::atomic<bool> announce_held_{false};
};

}  // namespace cdc::plugin_manager
