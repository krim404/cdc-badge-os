/**
 * \file LayoutSetting.h
 * \brief A keyboard layout setting: the host layout the badge types into
 *        (host(), shared by the BLE and USB keyboards) or the layout of the
 *        external keyboards it reads (external()).
 *
 * The choice is "auto", "us" or the language code of a keyboard map
 * (cdc_keyboard/KeyMap.h). "auto" follows the UI language: its map when the
 * badge has one, otherwise US QWERTY. A fixed map stays across language
 * changes; while it is missing or broken, the setting uses US QWERTY and
 * State::missing reports it. The choice is stored in the setting's NVS
 * namespace, key `choice`, written only when it changes; without the key the
 * choice is "auto".
 *
 * A map is the file `kbd_<code>.json` in I18n::OVERLAY_DIR or, without a
 * valid file, the map compiled into the firmware (German). Settings that use
 * the same map share one parsed copy.
 */

#pragma once

#include "cdc_keyboard/KeyMap.h"

#include <memory>
#include <mutex>
#include <string>
#include <vector>

namespace cdc::ui {

class LayoutSetting {
public:
    /// Choice that follows the UI language.
    static constexpr const char* AUTO = "auto";
    /// Choice and map code of US QWERTY, the layout without a map.
    static constexpr const char* US = "us";
    /// Prefix of the keyboard map files `kbd_<code>.json` in I18n::OVERLAY_DIR.
    static constexpr const char* MAP_FILE_PREFIX = "kbd_";

    /// A keyboard map the badge has.
    struct MapInfo {
        std::string code;
        std::string name;
    };

    /// The choice and the map in use, read together.
    struct State {
        std::string choice;     ///< AUTO, US or a map code.
        std::string effective;  ///< Code of the map in use: US or a map code.
        bool missing = false;   ///< The choice is a fixed map that did not load, so US is in use.
    };

    /**
     * \brief A setting that applyAll() applies; it lives as long as the
     *        firmware runs.
     * \param nvsNamespace NVS namespace of the stored choice.
     * \param target Receives the map in use; any task reads it there.
     */
    LayoutSetting(const char* nvsNamespace, keyboard::SharedKeyMap& target);
    LayoutSetting(const LayoutSetting&) = delete;
    LayoutSetting& operator=(const LayoutSetting&) = delete;

    /// The host layout, NVS namespace `kbd_layout`; its map is keyboard::hostKeyMap().
    static LayoutSetting& host();

    /// The layout of external keyboards, NVS namespace `mod_blekbd`.
    static LayoutSetting& external();

    /**
     * \brief Rescans the maps (rescan()), then loads the map of every
     *        setting's choice and puts it in use; AUTO takes the map of the UI
     *        language. Called after every change of the UI language and of the
     *        files in I18n::OVERLAY_DIR.
     */
    static void applyAll();

    /// \return The stored choice: AUTO, US or a map code.
    std::string choice();

    /// \return The choice and the map in use.
    State state();

    /// \return The map in use; nullptr for US QWERTY. Any task.
    std::shared_ptr<const keyboard::KeyMap> map() const { return target_.get(); }

    /**
     * \brief Applies \p choice and stores it when it changed.
     * \param choice AUTO, US or the code of a map available() lists; case-insensitive.
     * \return false for another choice or when it was not stored.
     */
    bool select(const char* choice);

    /// \return Status text: "Automatic (DE)", "US", "FR", or "FR missing, US" while a fixed map is missing.
    std::string label();

    /// \return Label of the choice AUTO while the map \p code is in use: "Automatic (DE)".
    static std::string automaticLabel(const std::string& code);

    /// \return The maps the badge has, valid ones only, sorted by code, as the last rescan() found them.
    static std::vector<MapInfo> available();

    /// \brief Reads the maps the badge has again for available().
    static void rescan();

    /// \return Path of the map file of \p code in I18n::OVERLAY_DIR.
    static std::string mapPath(const std::string& code);

    /// \return true if the map of \p code is compiled into the firmware.
    static bool isBuiltin(const std::string& code);

private:
    /// Maps loaded for one change, shared by the settings that use them.
    using LoadedMaps = std::vector<std::shared_ptr<const keyboard::KeyMap>>;

    /// Reads the stored choice once; mutex_ held.
    void loadChoice();

    /// \brief Puts the map of the choice in use, taken from \p loaded or loaded and added there.
    void apply(LoadedMaps& loaded);

    /// \return The map of \p code from \p loaded, else loaded (loadMap()) and added; nullptr if it does not load.
    static std::shared_ptr<const keyboard::KeyMap> mapFor(LoadedMaps& loaded, const std::string& code);

    /**
     * \brief Loads the map of \p code: its file or, without a valid file, the
     *        compiled-in map.
     * \return nullptr if neither exists or is valid.
     */
    static std::shared_ptr<const keyboard::KeyMap> loadMap(const std::string& code);

    const char* const nvsNamespace_;
    keyboard::SharedKeyMap& target_;
    std::mutex mutex_;
    bool loaded_ = false;
    std::string choice_ = AUTO;
    std::string effective_ = US;
    bool missing_ = false;
};

/// \return Toast text after an auto-type, naming the host layout in use: "Typed (layout DE)".
std::string typedMessage();

}  // namespace cdc::ui
