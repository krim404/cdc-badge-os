/**
 * \file
 * \brief Menus and shell subcommands of the keyboard layout settings and of
 *        the Unicode input method.
 */

#include "cdc_os_ui/KeyboardLayoutUi.h"
#include "cdc_core/Cp437.h"
#include "cdc_core/StringUtils.h"
#include "cdc_keyboard/KeyboardProviderBase.h"
#include "cdc_ui/I18n.h"
#include "cdc_ui/LayoutSetting.h"
#include "cdc_ui/ViewStack.h"
#include "cdc_views/ListView.h"
#include "cdc_views/ToastView.h"
#include "plugin_manager/LanguageDownloadView.h"
#include "serial_cmd/Console.h"

#include <algorithm>
#include <cstring>
#include <iterator>
#include <vector>

namespace cdc::ui {

namespace {

using keyboard::UnicodeMethod;

/// One entry of the layout list: its choice and label; an empty choice opens the download.
struct LayoutRow {
    std::string choice;
    std::string label;
};

class LayoutListView : public ListView {
public:
    void onResume() override;
    const char* getName() const override { return "KeyboardLayoutView"; }
};

LayoutListView s_list;
std::vector<LayoutRow> s_rows;
std::vector<ListItem> s_items;
/// Setting and title of the open list.
LayoutSetting* s_setting = &LayoutSetting::host();
const char* s_title = "";

/// Translation keys of the Unicode methods, indexed by UnicodeMethod.
constexpr const char* UNICODE_METHOD_KEYS[] = {
    "core.unicode_ascii",
    "core.unicode_windows",
    "core.unicode_linux",
    "core.unicode_macos",
};
constexpr size_t UNICODE_METHOD_COUNT = std::size(UNICODE_METHOD_KEYS);
static_assert(UNICODE_METHOD_COUNT == static_cast<size_t>(UnicodeMethod::MACOS) + 1, "one key per Unicode method");

ListView s_unicodeList;
ListItem s_unicodeItems[UNICODE_METHOD_COUNT];
/// Keyboard of the open Unicode method list.
keyboard::KeyboardProviderBase* s_unicodeKeyboard = nullptr;

/// \return Name of the map \p map in the list: its language's name, else the map's own name.
std::string mapName(const LayoutSetting::MapInfo& map) {
    const char* language = I18n::instance().languageName(map.code.c_str());
    return std::strcmp(language, map.code.c_str()) != 0 ? std::string(language)
                                                        : core::cp437::fromUtf8(map.name.c_str());
}

/// \return \p code as layouts are shown, upper case.
std::string shown(const std::string& code) {
    return core::toUpperAscii(code);
}

/// Rebuilds the list from the maps the badge has.
void rebuildList() {
    const std::string language = I18n::instance().getLanguageCode();
    const auto maps = LayoutSetting::available();
    const bool languageMap = std::any_of(maps.begin(), maps.end(),
                                         [&](const LayoutSetting::MapInfo& m) { return m.code == language; });
    s_rows.clear();
    s_rows.push_back({LayoutSetting::AUTO, LayoutSetting::automaticLabel(languageMap ? language : LayoutSetting::US)});
    s_rows.push_back({LayoutSetting::US, shown(LayoutSetting::US)});
    for (const auto& map : maps) s_rows.push_back({map.code, mapName(map) + " (" + shown(map.code) + ")"});
    s_rows.push_back({std::string(), tr("core.kbd_layout_more")});

    s_items.clear();
    const std::string current = s_setting->choice();
    uint16_t selected = 0;
    for (const auto& row : s_rows) {
        if (row.choice == current) selected = static_cast<uint16_t>(s_items.size());
        s_items.push_back(ListItem{row.label.c_str()});
    }
    s_list.init(s_title, s_items.data(), static_cast<uint16_t>(s_items.size()));
    s_list.setSelection(selected);
}

void LayoutListView::onResume() {
    rebuildList();
    ListView::onResume();
}

void onSelect(uint16_t index, void* userData) {
    (void)userData;
    if (index >= s_rows.size()) return;
    const LayoutRow& row = s_rows[index];
    if (row.choice.empty()) {
        plugin_manager::showLanguageDownload(false);
        return;
    }
    if (!s_setting->select(row.choice.c_str())) {
        showToastError(tr("core.failed"));
        return;
    }
    showToastSuccess(tr("core.ok"));
    ViewStack::instance().pop();
}

void onUnicodeSelect(uint16_t index, void* userData) {
    (void)userData;
    if (index >= UNICODE_METHOD_COUNT || !s_unicodeKeyboard) return;
    s_unicodeKeyboard->setUnicodeMethod(static_cast<UnicodeMethod>(index));
    showToastSuccess(tr("core.ok"));
    ViewStack::instance().pop();
}

}  // namespace

void openKeyboardLayoutMenu(LayoutSetting& setting, const char* title) {
    s_setting = &setting;
    s_title = title;
    LayoutSetting::rescan();
    rebuildList();
    s_list.setOnSelect(&onSelect);
    ViewStack::instance().push(&s_list);
}

void keyboardLayoutCommand(LayoutSetting& setting, const char* command, const char* args) {
    if (*args && !setting.select(args)) {
        std::string choices = shown(LayoutSetting::AUTO) + "|" + shown(LayoutSetting::US);
        for (const auto& map : LayoutSetting::available()) choices += "|" + shown(map.code);
        serial::Console::printf("Usage: %s LAYOUT [%s]\r\n", command, choices.c_str());
        return;
    }
    const LayoutSetting::State state = setting.state();
    serial::Console::printf("%s%s -> %s%s\r\n", *args ? "OK: keyboard layout " : "", shown(state.choice).c_str(),
                            shown(state.effective).c_str(), state.missing ? " (map missing)" : "");
}

const char* unicodeMethodLabel(UnicodeMethod method) {
    const auto index = static_cast<size_t>(method);
    return tr(UNICODE_METHOD_KEYS[index < UNICODE_METHOD_COUNT ? index : 0]);
}

void openUnicodeMethodMenu(keyboard::KeyboardProviderBase& kb) {
    s_unicodeKeyboard = &kb;
    for (size_t i = 0; i < UNICODE_METHOD_COUNT; ++i) {
        s_unicodeItems[i] = ListItem{unicodeMethodLabel(static_cast<UnicodeMethod>(i))};
    }
    s_unicodeList.init(tr("core.unicode_method"), s_unicodeItems, static_cast<uint16_t>(UNICODE_METHOD_COUNT));
    s_unicodeList.setSelection(static_cast<uint16_t>(kb.getUnicodeMethod()));
    s_unicodeList.setOnSelect(&onUnicodeSelect);
    ViewStack::instance().push(&s_unicodeList);
}

void unicodeMethodCommand(keyboard::KeyboardProviderBase& kb, const char* command, const char* args) {
    if (!*args) {
        serial::Console::printf("%s\r\n", keyboard::unicodeMethodName(kb.getUnicodeMethod()));
        return;
    }
    UnicodeMethod method;
    if (!keyboard::unicodeMethodByName(args, method)) {
        serial::Console::printf("Usage: %s UNICODE [%s]\r\n", command, keyboard::UNICODE_METHOD_CHOICES);
        return;
    }
    kb.setUnicodeMethod(method);
    serial::Console::printf("OK: Unicode method %s\r\n", keyboard::unicodeMethodName(method));
}

}  // namespace cdc::ui
