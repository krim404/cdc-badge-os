/**
 * \file
 * \brief GUI module for browsing and deleting NVS entries.
 */

#include "mod_nvsedit/NvsEditModule.h"
#include "NvsStore.h"
#include "cdc_core/ModuleRegistry.h"
#include "cdc_core/feature_flags.h"
#include "cdc_ui/I18n.h"
#include "cdc_ui/ViewStack.h"
#include "cdc_views/ListView.h"
#include "cdc_views/ContextMenuView.h"
#include "cdc_views/ConfirmView.h"
#include "cdc_views/InfoView.h"
#include "cdc_views/ToastView.h"
#include "cdc_log.h"
#include "esp_attr.h"
#include <cstring>
#include <cstdio>
#include <iterator>

using namespace cdc::ui;
using namespace cdc::core;

static const char* TAG = "NvsEdit";

namespace cdc::mod_nvsedit {

constexpr I18nEntry kStrings[] = {
    {"mod_nvsedit.browser",         "NVS Browser"},
    {"mod_nvsedit.editor",          "NVS Editor"},
    {"mod_nvsedit.namespaces",      "NVS Namespaces"},
    {"mod_nvsedit.namespace",       "Namespace"},
    {"mod_nvsedit.key",             "Key"},
    {"mod_nvsedit.confirm_browser", "NVS Browser is read-only. Continue?"},
    {"mod_nvsedit.confirm_editor",  "NVS Editor is privileged. Deletes are irreversible. Continue?"},
    {"mod_nvsedit.read_only",       "Read-only mode"},
    {"mod_nvsedit.delete_disabled", "Delete disabled"},
};

/** \brief Returns the NVS editor entry view callback target. */
static IView* getNvsEditorView();

/** \brief Reloads the keys of the selected namespace and refreshes the key list view. */
static void rebuildKeyListView();

/** \brief Upper bounds for list sizes and value preview buffers. */

static constexpr uint8_t MAX_NAMESPACES = 32;
static constexpr uint8_t MAX_KEYS = 48;
static constexpr size_t MAX_VALUE_DISPLAY = 64;
static constexpr size_t MAX_KEY_LABEL = 24;

/** \brief Runtime state for namespace/key browsing context. */

EXT_RAM_BSS_ATTR static NvsName s_namespaces[MAX_NAMESPACES];
static uint8_t s_namespaceCount = 0;
static NvsName s_selectedNamespace = {};

EXT_RAM_BSS_ATTR static NvsName s_keys[MAX_KEYS];
static nvs_type_t s_keyTypes[MAX_KEYS] = {};
static uint8_t s_keyCount = 0;
static NvsName s_selectedKey = {};

/** \brief Lazily created views and backing list item arrays. */
static ListView* s_namespaceListView = nullptr;
static ListView* s_keyListView = nullptr;
static InfoView* s_valueView = nullptr;
EXT_RAM_BSS_ATTR static ListItem s_namespaceItems[MAX_NAMESPACES];
EXT_RAM_BSS_ATTR static ListItem s_keyItems[MAX_KEYS];

/**
 * \brief Indicates whether destructive delete actions are built in.
 * \return `true` when feature flag permits deletes, otherwise `false`.
 */
static bool deleteEnabled() {
    return FEATURE_NVS_EDIT != 0;
}

/**
 * \brief Returns whether deletes are offered in a namespace: built in and
 *        not the wipe markers.
 */
static bool canDeleteIn(const char* ns) {
    return deleteEnabled() && isDeletableNamespace(ns);
}

/**
 * \brief Copies a listed name into a selection buffer.
 */
static void copySelection(NvsName& dst, const NvsName& src) {
    memcpy(dst, src, sizeof(NvsName));
}

/**
 * \brief Reloads the namespaces and refreshes the namespace list view.
 */
static void rebuildNamespaceListView() {
    s_namespaceCount = listNamespaces(s_namespaces, MAX_NAMESPACES);
    LOG_I(TAG, "Found %d namespaces", s_namespaceCount);
    for (uint8_t i = 0; i < s_namespaceCount; i++) {
        s_namespaceItems[i] = {s_namespaces[i], 0, false, nullptr};
    }
    if (s_namespaceListView) {
        s_namespaceListView->init(tr("mod_nvsedit.namespaces"), s_namespaceItems, s_namespaceCount);
    }
}

/**
 * \brief Deletes the currently selected namespace via context menu action.
 *        The context menu is already hidden when its action runs.
 */
static void onDeleteNamespace() {
    if (!canDeleteIn(s_selectedNamespace)) return;

    if (deleteNamespace(s_selectedNamespace)) {  // reports its outcome
        rebuildNamespaceListView();
    }
}

/**
 * \brief Deletes the currently selected key via context menu action.
 */
static void onDeleteKey() {
    if (!canDeleteIn(s_selectedNamespace) || s_selectedKey[0] == '\0') return;

    if (deleteKey(s_selectedNamespace, s_selectedKey)) {  // reports its outcome
        rebuildKeyListView();
        if (s_keyCount == 0) {
            ViewStack::instance().pop();
            rebuildNamespaceListView();
        }
    }
}

static ContextMenuItem s_deleteItem;

/** \brief Shows key list view for the selected namespace. */
static void showKeyListView();
/** \brief Shows detailed value view for a selected key. */
static void showValueView(nvs_type_t type);

/**
 * \brief Opens the delete context menu for the selection, or tells why
 *        deletes are not offered.
 * \param title Context menu title.
 * \param onDelete Delete action of the single entry.
 */
static void showDeleteMenu(const char* title, void (*onDelete)()) {
    if (!canDeleteIn(s_selectedNamespace)) {
        showToastError(tr("mod_nvsedit.delete_disabled"));
        return;
    }
    s_deleteItem = {tr("core.delete"), onDelete};
    showContextMenu(title, &s_deleteItem, 1);
}

/**
 * \brief Handles namespace list selection.
 * \param index Selected namespace index.
 * \param userData Optional callback user data.
 */
static void onNamespaceSelect(uint16_t index, void* userData) {
    (void)userData;
    if (index >= s_namespaceCount) return;

    copySelection(s_selectedNamespace, s_namespaces[index]);
    showKeyListView();
}

/**
 * \brief Opens namespace context menu for selected item.
 * \param index Selected namespace index.
 * \param userData Optional callback user data.
 */
static void onNamespaceMenu(uint16_t index, void* userData) {
    (void)userData;
    if (index >= s_namespaceCount) return;

    copySelection(s_selectedNamespace, s_namespaces[index]);
    showDeleteMenu(tr("mod_nvsedit.namespace"), onDeleteNamespace);
}

/**
 * \brief Creates and shows the namespace list view.
 */
static void showNamespaceListView() {
    if (!s_namespaceListView) {
        s_namespaceListView = new ListView();
        s_namespaceListView->setOnSelect(onNamespaceSelect);
        s_namespaceListView->setOnMenu(onNamespaceMenu);
    }

    rebuildNamespaceListView();
    ViewStack::instance().push(s_namespaceListView);
}

/** \brief Persistent key label storage used by list items. */
EXT_RAM_BSS_ATTR static char s_keyLabels[MAX_KEYS][MAX_KEY_LABEL];

/**
 * \brief Handles key selection and opens detailed value view.
 * \param index Selected key index.
 * \param userData Optional callback user data.
 */
static void onKeySelect(uint16_t index, void* userData) {
    (void)userData;
    if (index >= s_keyCount) return;

    copySelection(s_selectedKey, s_keys[index]);
    showValueView(s_keyTypes[index]);
}

/**
 * \brief Opens key context menu for the selected key.
 * \param index Selected key index.
 * \param userData Optional callback user data.
 */
static void onKeyMenu(uint16_t index, void* userData) {
    (void)userData;
    if (index >= s_keyCount) return;

    copySelection(s_selectedKey, s_keys[index]);
    showDeleteMenu(tr("mod_nvsedit.key"), onDeleteKey);
}

/**
 * \brief Reloads the keys of the selected namespace and refreshes the key
 *        list view.
 */
static void rebuildKeyListView() {
    s_keyCount = listKeys(s_selectedNamespace, s_keys, s_keyTypes, MAX_KEYS);
    LOG_I(TAG, "Found %d keys in '%s'", s_keyCount, s_selectedNamespace);
    for (uint8_t i = 0; i < s_keyCount; i++) {
        snprintf(s_keyLabels[i], sizeof(s_keyLabels[i]), "%s [%s]",
                 s_keys[i], typeName(s_keyTypes[i]));
        s_keyItems[i] = {s_keyLabels[i], 0, false, nullptr};
    }
    if (s_keyListView) {
        s_keyListView->init(s_selectedNamespace, s_keyItems, s_keyCount);
    }
}

/**
 * \brief Creates and shows key list view for the selected namespace.
 */
static void showKeyListView() {
    if (!s_keyListView) {
        s_keyListView = new ListView();
        s_keyListView->setOnSelect(onKeySelect);
        s_keyListView->setOnMenu(onKeyMenu);
    }

    rebuildKeyListView();
    ViewStack::instance().push(s_keyListView);
}

static char s_valueBuffer[MAX_VALUE_DISPLAY];
static char s_valueTitle[MAX_KEY_LABEL];

/**
 * \brief Shows the value preview of the selected key.
 * \param type NVS value type.
 */
static void showValueView(nvs_type_t type) {
    formatValue(s_selectedNamespace, s_selectedKey, type, s_valueBuffer, sizeof(s_valueBuffer));

    snprintf(s_valueTitle, sizeof(s_valueTitle), "%s [%s]", s_selectedKey, typeName(type));

    if (!s_valueView) {
        s_valueView = new InfoView();
    }

    s_valueView->init(s_valueTitle, s_valueBuffer);
    ViewStack::instance().push(s_valueView);
}

/**
 * \brief Confirm callback that opens namespace browser after warning dialog.
 * \param userData Optional callback user data.
 */
static void onNvsEditorConfirm(void* userData) {
    (void)userData;
    showNamespaceListView();
    if (!deleteEnabled()) {
        showToastInfo(tr("mod_nvsedit.read_only"));
    }
}

/**
 * \brief Opens privileged confirmation dialog before entering NVS editor view.
 * \return Always `nullptr` because the view is pushed asynchronously.
 */
static IView* getNvsEditorView() {
    const char* msg = tr(deleteEnabled() ? "mod_nvsedit.confirm_editor"
                                         : "mod_nvsedit.confirm_browser");
    showConfirm(msg, onNvsEditorConfirm, nullptr, ConfirmView::Icon::WARNING, nullptr);
    return nullptr;  // We pushed view ourselves
}

/**
 * \brief Registers the module and its strings.
 * \return `true` on success.
 */
bool NvsEditModule::init() {
    I18n::instance().registerEnglishTable(kStrings, std::size(kStrings));
    ModuleRegistry::instance().registerModule(this);
    state_ = ServiceState::INITIALIZED;
    LOG_I(TAG, "NVS Editor module initialized");
    return true;
}

/**
 * \brief Exposes NVS editor entry in the Expert menu.
 * \param items Destination array for menu items.
 * \param maxItems Capacity of `items`.
 * \return Number of populated menu entries.
 */
uint8_t NvsEditModule::getMenuItems(ModuleMenuItem* items, uint8_t maxItems) {
    if (!items || maxItems == 0) return 0;

    items[0].label = tr(deleteEnabled() ? "mod_nvsedit.editor" : "mod_nvsedit.browser");
    items[0].priority = 50;
    items[0].getView = getNvsEditorView;
    items[0].isVisible = nullptr;
    items[0].moduleName = getName();
    items[0].location = MenuLocation::EXPERT_MENU;
    items[0].onSelect = nullptr;
    items[0].id = "expert.nvs_editor";

    return 1;
}

/** \brief Static module instance used by registration callback. */
static NvsEditModule s_module;

} // namespace cdc::mod_nvsedit

/**
 * \brief Registers NVS editor initializer with module registry.
 */
extern "C" void mod_nvsedit_register() {
    cdc::core::ModuleRegistry::instance().registerInitializer([]() {
        auto& module = cdc::mod_nvsedit::s_module;
        module.init();
    });
}
