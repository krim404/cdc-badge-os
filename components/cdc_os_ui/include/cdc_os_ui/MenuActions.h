#pragma once

/**
 * \file
 * \brief Registry of the menu actions under their stable ids.
 *
 * Every entry of the system menus has a stable string id ("bt.power",
 * "settings.wifi"). The id names the action, not the place in a menu, so a
 * favorite or a context menu of the unlocked screen runs it the same way the
 * menu does. Three kinds of ids resolve:
 *  - built-in actions, in the MenuActionTable instances of the menus;
 *  - module entries, by the id their module gives core::ModuleMenuItem;
 *  - plugins, as PLUGIN_ID_PREFIX followed by the plugin id.
 * See ADR "Stable menu ids and favorites".
 */

#include "cdc_views/Icons.h"
#include "plugin_manager/PluginId.h"

#include <cstddef>
#include <cstdint>

namespace cdc::ui {

/// Prefix of the id of a plugin: "plugin:<plugin id>".
inline constexpr char PLUGIN_ID_PREFIX[] = "plugin:";
/// Longest menu action id, without the NUL: the prefix and the longest plugin id.
inline constexpr size_t MENU_ID_MAX = sizeof(PLUGIN_ID_PREFIX) - 1 + plugin_manager::PLUGIN_ID_MAX_LEN;
/// Longest label of a resolved action in bytes, without the NUL.
inline constexpr size_t MENU_LABEL_MAX = 31;

/** \brief One built-in menu action. */
struct MenuAction {
    const char* id;                          ///< Stable id ("bt.power").
    const char* labelKey;                    ///< i18n key of the name of the action.
    void (*run)();                           ///< Opens a view or menu, toggles or runs.
    IconId icon = IconId::NONE;              ///< Icon of a favorite; NONE lets the user pick one.
    const char* (*stateLabel)() = nullptr;   ///< Label with the current state ("Bluetooth: on"), or nullptr.
    uint8_t (*glyph)() = nullptr;            ///< Status glyph of a list row, or nullptr.
};

/**
 * \brief A table of built-in menu actions, registered on construction.
 *
 * Instances are static objects of the menu files; they live for the whole run.
 */
class MenuActionTable {
public:
    /** \brief Registers \p count actions at \p actions; the array must outlive the table. */
    MenuActionTable(const MenuAction* actions, uint8_t count);
    MenuActionTable(const MenuActionTable&) = delete;
    MenuActionTable& operator=(const MenuActionTable&) = delete;

    /** \brief The registered built-in action \p id, nullptr if none has it. */
    static const MenuAction* find(const char* id);

    /** \brief Calls \p visit with every registered built-in action and \p context. */
    static void forEach(void (*visit)(const MenuAction& action, void* context), void* context);

private:
    static MenuActionTable* head_;
    const MenuAction* actions_;
    uint8_t count_;
    MenuActionTable* next_;
};

/** \brief Label of \p action as a list row shows it: its state label, else its name. */
const char* menuActionLabel(const MenuAction& action);

/** \brief What a favorite shows of an action. */
struct ResolvedAction {
    char label[MENU_LABEL_MAX + 1];  ///< CP437 name.
    IconId icon;                     ///< Built-in icon, NONE if the action has none.
    uint8_t bitmap[ICON_BYTES];      ///< Own icon of a plugin, valid while hasBitmap is set.
    bool hasBitmap;
    uint16_t count;                  ///< Count of a plugin (host_ui_set_count), 0 for none.

    /** \brief Whether the action has an icon of its own (built-in or bitmap). */
    bool hasIcon() const { return hasBitmap || icon != IconId::NONE; }
};

/**
 * \brief Resolves \p id to its name and icon.
 * \return false if \p id names no action of this badge (an uninstalled
 *         plugin, a module that is not started); \p out is then undefined.
 */
bool resolveMenuAction(const char* id, ResolvedAction& out);

/**
 * \brief Calls \p visit with every action of this badge, resolved as
 *        resolveMenuAction() resolves it: the built-in actions, the entries of
 *        started modules and the installed plugins. UI task only.
 */
void forEachMenuAction(void (*visit)(const char* id, const ResolvedAction& action));

/**
 * \brief Runs the action \p id as its menu entry does.
 * \return false if \p id names no action.
 */
bool runMenuAction(const char* id);

} // namespace cdc::ui
