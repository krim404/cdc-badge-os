#pragma once

#include "cdc_core/Raii.h"
#include "cdc_os_ui/LockImage.h"
#include "cdc_os_ui/MenuActions.h"
#include "cdc_os_ui/views/PadlockAnimation.h"
#include "cdc_os_ui/views/UnlockedNav.h"
#include "cdc_ui/IView.h"
#include "cdc_views/Icons.h"
#include "cdc_views/KeyCodes.h"

#include <cstddef>
#include <cstdint>
#include <cstdio>

namespace cdc::ui {

class LockScreenView;

/**
 * \brief Screen of the unlocked badge, the counterpart of the lock screen.
 *
 * Sits directly above the lock screen (the root view); the main menu opens
 * above it. Shows the status bar of the lock screen with every selectable
 * status icon (StatusSlot), a small open padlock, the title and the time left
 * until the auto-lock in whole minutes; while the USB keep-unlocked mode is
 * active the line also says that the USB applets stay unlocked, and the
 * auto-lock still locks the badge. Right of the title is the main menu button,
 * below them a row of tiles: the frontlight, the next alarm and the four
 * favorite slots (FavoritesStore). A footer names the focused item and its
 * state left and the keys right.
 *
 * The focus (UnlockedNav) is on a status icon, the main menu button or a tile;
 * every entering puts it on the button. Y acts on the focused item: on the
 * button it opens the main menu, on a status icon, the light or the alarm tile
 * its context menu, a ContextMenuView in
 * the PANEL style with menu actions (MenuActions.h); on a favorite it runs its
 * action, on an empty or unresolved favorite it opens Settings > Favorites at
 * its slot. 3 on any favorite opens Settings > Favorites at its slot. While
 * the context menu is shown the footer names it.
 *
 * Entering the view (a correct PIN) plays the padlock animation
 * (PadlockAnimation::Direction::UNLOCK) at the small padlock: the closed,
 * lifting and swinging padlock as PARTIAL_LIGHT frames, then the open padlock
 * as a PARTIAL refresh. With
 * custom frames (LockImage::frames()) it plays them backward instead, last to
 * first in the picture box with the status bar and the footer, then the
 * normal unlocked screen. It is skipped under a modal and while the display
 * is failed.
 *
 * Keys:
 *   Y        = main menu, context menu, run a favorite or edit an empty one; on
 *              the button it ends the animation without its final frame
 *   N        = lock: the view pops, the lock screen is left alone and its
 *              root callback locks the badge; ends the animation without its
 *              final frame
 *   long N   = lock (system cancel, default onCancel())
 *   4 / 6    = focus within the row, 2 / 8 = one row up or down
 *   3        = edit the focused favorite
 *   any other key or long press = shows the final frame at once if the
 *              animation runs, else nothing
 *   The context menu takes the keys of every ContextMenuView.
 *
 * Drawing is in UnlockedView.cpp; input handling and state are inline here.
 */
class UnlockedView : public ViewBase {
public:
    static constexpr uint32_t MS_PER_MINUTE = 60u * 1000u;

    using Action = void (*)();
    /** \brief Opens the favorites editor at a slot. */
    using SlotAction = void (*)(uint8_t slot);

    /** \brief One entry of a context menu: a menu action and the label it has there. */
    struct ContextEntry {
        const char* id;                  ///< Menu action id.
        const char* labelKey = nullptr;  ///< i18n key of the label, nullptr for the action's own label.
    };

    /** \brief Labels of the auto-lock line, inserted as text, never used as a format. */
    struct AutoLockLabels {
        const char* locksIn;     ///< Text in front of the minutes ("Locks in").
        const char* minuteUnit;  ///< Text behind the minutes ("min").
        const char* off;         ///< Whole line while the auto-lock is held off.
    };

    /**
     * \brief Time left until the auto-lock fires.
     * \param timeoutMs Auto-lock timeout.
     * \param idleMs Time since the last key press, on the clock of the timeout.
     * \return Remaining milliseconds, 0 once the timeout is due.
     */
    static constexpr uint32_t autoLockRemainingMs(uint32_t timeoutMs, uint32_t idleMs) {
        return idleMs < timeoutMs ? timeoutMs - idleMs : 0;
    }

    /**
     * \brief Minutes shown for the remaining time.
     * \param remainingMs Time left until the auto-lock.
     * \return Whole minutes rounded up; 0 below one minute (shown as "< 1").
     */
    static constexpr uint32_t minutesShown(uint32_t remainingMs) {
        return remainingMs < MS_PER_MINUTE ? 0 : (remainingMs + MS_PER_MINUTE - 1) / MS_PER_MINUTE;
    }

    /**
     * \brief Writes the auto-lock line: "<locksIn> <minutes> <minuteUnit>",
     *        "<locksIn> < 1 <minuteUnit>" for 0 minutes, or \p labels.off.
     * \param out Output buffer, always NUL-terminated.
     * \param outSize Capacity of \p out in bytes.
     * \param off Whether the auto-lock is held off.
     * \param minutes Minutes as minutesShown() returns them.
     * \param labels CP437 labels of the line.
     */
    static void formatAutoLockLine(char* out, size_t outSize, bool off, uint32_t minutes,
                                   const AutoLockLabels& labels) {
        if (off) {
            std::snprintf(out, outSize, "%s", labels.off);
        } else if (minutes == 0) {
            std::snprintf(out, outSize, "%s < 1 %s", labels.locksIn, labels.minuteUnit);
        } else {
            std::snprintf(out, outSize, "%s %lu %s", labels.locksIn,
                          static_cast<unsigned long>(minutes), labels.minuteUnit);
        }
    }

    /** \brief Sets the lock screen whose status bar this view draws. */
    void setStatusBarSource(LockScreenView* lockScreen) { statusBar_ = lockScreen; }

    /** \brief Sets the action of Y on the main menu button. */
    void setOnOpenMenu(Action action) { onOpenMenu_ = action; }

    /** \brief Sets the action of 3 on a favorite and of Y on an empty or unresolved one. */
    void setOnEditFavorite(SlotAction action) { onEditFavorite_ = action; }

    /**
     * \brief Updates the auto-lock state; the view redraws only when the shown
     *        text changes, so the countdown redraws once per shown minute.
     * \param off Whether the auto-lock is held off.
     * \param remainingMs Time left until the auto-lock.
     * \param usbKeptUnlocked Whether the USB keep-unlocked mode is active.
     */
    void setAutoLock(bool off, uint32_t remainingMs, bool usbKeptUnlocked) {
        const uint32_t minutes = off ? 0 : minutesShown(remainingMs);
        if (off == autoLockOff_ && minutes == minutes_ && usbKeptUnlocked == usbKeptUnlocked_) return;
        autoLockOff_ = off;
        minutes_ = minutes;
        usbKeptUnlocked_ = usbKeptUnlocked;
        dirty_ = true;
    }

    /** \brief Whether the padlock animation shows an intermediate frame. */
    bool padlockAnimating() const { return animation_.running(); }

    void onEnter(void* context) override {
        ViewBase::onEnter(context);
        menuTitleKey_ = nullptr;
        menuIdCount_ = 0;
        nav_.home();
        refreshFavorites();
        if (!FrameSequencer::allowed(hal::getDisplayInstance(), ViewStack::instance().hasModal())) return;
        LockImage::refresh();
        const FrameSet& custom = LockImage::frames();
        customFrames_ = custom.count > 0;
        if (customFrames_) {
            animation_.start(custom, static_cast<uint8_t>(custom.count - 1), custom.count, true);
        } else {
            PadlockAnimation::start(animation_, PadlockAnimation::Direction::UNLOCK);
        }
    }

    void onExit() override {
        animation_.stop();
        ViewBase::onExit();
    }

    void onPause() override {
        finishPadlock();
        ViewBase::onPause();
    }

    /** \brief Back from the context menu or a view above; the footer drops the menu. */
    void onResume() override {
        ViewBase::onResume();
        menuTitleKey_ = nullptr;
        menuIdCount_ = 0;
        refreshFavorites();
    }

    void onTick(uint32_t nowMs) override {
        if (animation_.advance(nowMs, !dirty_, FINAL_REFRESH)) dirty_ = true;
        checkCounts();
    }

    InputResult onKey(char key) override {
        if (key == KEY_NO) return InputResult::REQUEST_POP;
        // The focus is on the button as long as the animation runs.
        if (key == KEY_YES && nav_.row() == UnlockedNav::Row::MENU) {
            animation_.stop();
            if (onOpenMenu_) onOpenMenu_();
            return InputResult::CONSUMED;
        }
        if (animation_.running()) {
            finishPadlock();
            return InputResult::CONSUMED;
        }
        if (nav_.key(key)) {
            dirty_ = true;
        } else if (key == KEY_YES) {
            activateFocus();
        } else if (key == KEY_MENU && nav_.favoriteSlot() >= 0 && onEditFavorite_) {
            onEditFavorite_(static_cast<uint8_t>(nav_.favoriteSlot()));
        }
        return InputResult::CONSUMED;
    }

    InputResult onLongPress(char key) override {
        (void)key;
        finishPadlock();
        return InputResult::IGNORED;
    }

    /** \brief The entering animation keeps its intermediate frames light. */
    hal::RefreshMode preferredEnterRefresh() const override {
        return animation_.running() ? hal::RefreshMode::PARTIAL_LIGHT : hal::RefreshMode::PARTIAL;
    }

    void render(bool partial) override;
    const char* getFooterHint() const override;
    const char* getName() const override { return "UnlockedView"; }
    // Clock, icon and minute updates are tiny; keep them pure partials.
    bool prefersLightRefresh() const override { return true; }
    void describe(IDescribeSink& sink, DescribeDetail detail) const override;
    bool capturesText() const override { return false; }

private:
    static constexpr size_t LINE_LEN = 64;
    /// Bytes of a comma-separated list of action ids in describe().
    static constexpr size_t IDS_LEN = 512;
    static constexpr uint8_t FAVORITE_TILES = UnlockedNav::TILE_ITEMS - UnlockedNav::FIXED_TILES;
    /// Refresh of the final animation frame, the open padlock.
    static constexpr hal::RefreshMode FINAL_REFRESH = hal::RefreshMode::PARTIAL;

    /** \brief Shows the final animation frame at once if the animation runs. */
    void finishPadlock() {
        if (animation_.finish(FINAL_REFRESH)) dirty_ = true;
    }

    /** \brief Writes the shown auto-lock line in the current language. */
    void autoLockLine(char* out, size_t outSize) const;

    /// Label lengths of a tile.
    /// A resolved name, or "? " and an id.
    static constexpr size_t NAME_LEN = MENU_ID_MAX + 3;
    static constexpr size_t TILE_LABEL_LEN = 8;

    /** \brief What a favorite tile shows. */
    struct FavoriteTile {
        enum class State : uint8_t { EMPTY, RESOLVED, UNRESOLVED } state;
        char name[NAME_LEN];        ///< Full name, or the id while unresolved.
        char label[TILE_LABEL_LEN]; ///< Name cut to the tile.
        uint8_t icon[ICON_BYTES];
        bool hasIcon;
        uint16_t count;             ///< Count bubble of a plugin, 0 for none.
    };

    /** \brief Reads the favorites again once a plugin changed its count or the favorites changed. */
    void checkCounts();

    /** \brief Reads the favorites and resolves them for their tiles. */
    void refreshFavorites();

    /** \brief Y on a status icon or a tile: context menu, favorite or favorites editor. */
    void activateFocus();

    /** \brief Shows the context menu of \p entries (registered actions only) under \p titleKey. */
    void openMenu(const char* titleKey, const ContextEntry* entries, uint8_t count);

    /** \brief Footer texts of the focused item: name and state, and the keys. */
    void footerTexts(char* left, size_t leftSize, const char** right) const;

    LockScreenView* statusBar_ = nullptr;
    Action onOpenMenu_ = nullptr;
    SlotAction onEditFavorite_ = nullptr;
    UnlockedNav nav_;
    core::PsramUniquePtr<FavoriteTile> favorites_;  ///< FAVORITE_TILES tiles, allocated on first use.
    uint32_t countsGeneration_ = 0;     ///< PluginCounts::generation() the tiles show.
    uint32_t favoritesGeneration_ = 0;  ///< FavoritesStore::generation() the tiles show.
    const char* menuTitleKey_ = nullptr;  ///< Title of the shown context menu, nullptr while none is.
    const ContextEntry* menuEntries_ = nullptr;  ///< Entries the shown context menu was opened with.
    uint8_t menuIdCount_ = 0;
    bool autoLockOff_ = false;
    uint32_t minutes_ = 0;
    bool usbKeptUnlocked_ = false;
    FrameSequencer animation_;
    bool customFrames_ = false;  ///< animation_ plays LockImage::frames().
};

} // namespace cdc::ui
