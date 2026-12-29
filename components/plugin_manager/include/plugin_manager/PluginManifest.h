/**
 * \file PluginManifest.h
 * \brief In-memory representation of a plugin's meta.json.
 */

#pragma once

#include "cdc_views/Icons.h"
#include "plugin_manager/HostApiLevel.h"
#include "plugin_manager/TriggerCore.h"

#include <array>
#include <cstdint>
#include <optional>
#include <string>
#include <vector>
#include <map>

namespace cdc::plugin_manager {

struct PrerequisiteSpec {
    std::string name;
    std::map<std::string, std::string> params;
    std::string on_fail;
};

struct PluginCapabilities {
    bool wifi = false;
    bool ble = false;
    bool http = false;
    bool socket = false;
    bool ui_exclusive = false;
    bool display_lowlevel = false;
    bool sao = false;
    bool grove = false;
    bool pixel_strip = false;
    /// \brief Allow the plugin UART (host_uart_*) on pins the manifest grants.
    bool uart = false;
    /// \brief Start the plugin when a device on its UART pin sends a frame
    ///        (UartTrigger.h). Needs `uart` and a granted receive pin.
    std::optional<UartTriggerSpec> uart_trigger;
    /// \brief Start the plugin by a pin (GpioTrigger.h). Needs the pin granted.
    std::optional<GpioTriggerSpec> gpio_trigger;
    /// \brief Allow the plugin SPI bus (host_spi_*) on pins the manifest grants.
    bool spi = false;
    /**
     * \brief Keep running and ticking in the background after the user leaves
     * the plugin's view, instead of being unloaded. Not a boot flag: the user
     * still starts the plugin manually. See \ref autoload for boot loading.
     */
    bool background = false;
    bool usb_cdc = false;
    bool prevent_sleep = false;
    /**
     * \brief Allow sandboxed file access on the plugins FAT partition via the
     * host_fs_* API. The plugin can only touch files in its own private folder
     * (/plugins/data/<id>/); paths are confined host-side.
     */
    bool vfat = false;
    /**
     * \brief Allow reading and changing the badge's own vCard and the
     * received vCard store (add, update, delete) via the host_vcard_* API.
     */
    bool vcard = false;
    /**
     * \brief Allow the plugin to run an inbound TCP listener via the
     * host_net_* API (the plugin picks the port). Accepted connections are
     * driven through the host_socket_* read/write/close API.
     */
    bool net_listen = false;
    /**
     * \brief Allow the plugin to set alarms of its own via the host_alarm_*
     * API. They are stored by the firmware and ring without the plugin.
     */
    bool alarm = false;
    /**
     * \brief Allow SSH login signatures with the badge's existing OpenPGP AUT
     * key and FIDO2 "ssh:" credentials, and adding TOTP entries, via the
     * host_key_* API. Each signature needs the user's Y and, where the key
     * asks for it, the PIN on firmware screens; each TOTP entry the user's Y
     * and the badge PIN. The plugin gets public keys and signatures only and
     * cannot read 2FA entries.
     */
    bool key_access = false;
    /**
     * \brief Start this plugin as a resident background instance at badge boot.
     * Plugins without this flag stay unloaded until started manually.
     * Orthogonal to \ref background, which only governs survival after the user
     * leaves the view.
     */
    bool autoload = false;

    std::vector<std::string> rmem;
    std::vector<std::string> ecc;
    std::vector<std::string> ble_service_uuids;
    /// MIME types this plugin may send and receive via badge-to-badge message
    /// transfer. A non-empty list implies messaging, which also requires `ble`.
    /// Firmware-owned types are reserved (MsgTypePolicy.h).
    std::vector<std::string> message_types;
    /// Named external features this plugin provides to other plugins
    /// (e.g. "thermo_print"). Other plugins invoke them via
    /// host_ext_feature_use; the provider must register a handler with
    /// host_ext_feature_register_handler in plugin_init.
    std::vector<std::string> provides;
    std::vector<uint8_t> gpio_pins;
    std::vector<uint8_t> pwm_pins;
    std::vector<uint8_t> adc_pins;
    std::vector<uint8_t> i2c_bus;
    std::string nvs_namespace;
};

struct LocalizedString {
    std::map<std::string, std::string> by_lang;
};

/// One key/value pair (UTF-8) of a plugin translation file (`<id>.lang`).
struct LangEntry {
    std::string key;
    std::string value;
};

/// The entries of one language of a plugin translation file, sorted by key.
using LangTable = std::vector<LangEntry>;

/**
 * \brief Parses a plugin translation file, `{"translations": {"<code>": {...}}}`,
 *        and keeps the string entries of language \p lang, sorted by key.
 * \param json File text, need not be NUL-terminated.
 * \param len Length of \p json in bytes.
 * \param lang Language code.
 * \param out Receives the entries; empty when the file lacks \p lang.
 * \return false when the text is no such file, nests deeper than
 *         `cdc::core::kMaxJsonDepth` or holds more than 2048 entries for \p lang.
 */
[[nodiscard]] bool parseLangTable(const char* json, size_t len, const std::string& lang, LangTable& out);

/// \brief Value of \p key in \p table, or nullptr.
[[nodiscard]] const std::string* findLangEntry(const LangTable& table, const char* key) noexcept;

struct PluginManifest {
    std::string id;
    std::string version;
    std::string author;
    /// Built-in icon (`icon`, a name of Icons.h), NONE if the manifest has none.
    cdc::ui::IconId icon = cdc::ui::IconId::NONE;
    /// Own icon (`icon_bitmap`), valid while has_icon_bitmap is set.
    std::array<uint8_t, cdc::ui::ICON_BYTES> icon_bitmap{};
    bool        has_icon_bitmap = false;
    std::string host_api_level_min;
    HostApiLevel api_level;  ///< host_api_level_min, parsed.
    uint32_t    linear_memory_kb = 64;
    std::string default_language;
    std::map<std::string, LocalizedString> i18n_meta;
    std::map<std::string, LocalizedString> i18n_strings;
    PluginCapabilities capabilities;
    std::vector<PrerequisiteSpec> prerequisites;

    /// Largest accepted manifest in bytes.
    static constexpr size_t MAX_BYTES = 16 * 1024;

    /**
     * \brief Parse `meta.json` content. Returns false on schema errors, on
     *        input larger than `MAX_BYTES`, on nesting deeper than
     *        `cdc::core::kMaxJsonDepth`, on a key repeated within one object,
     *        on a present field of the wrong JSON type, on a
     *        `host_api_level_min` other than `MAJOR.MINOR` or
     *        `MAJOR.MINOR.PATCH` with 16-bit decimal parts, and on numbers that are not integers in range
     *        (pins and buses 0-255, `linear_memory_kb` 32-bit unsigned,
     *        prerequisite parameters 32-bit signed), on an incomplete
     *        `uart_trigger` or `gpio_trigger` or one out of the limits of its
     *        TriggerCore.h type, on an `icon` that is no
     *        built-in icon name (cdc::ui::iconByName()), on an `icon_bitmap` other than
     *        cdc::ui::ICON_HEX_LEN hex digits and on both of them together.
     *        Unknown keys are ignored.
     */
    [[nodiscard]] static bool parse(const char* json, size_t len, PluginManifest& out);

    /// \brief Name of the plugin (UTF-8) in language \p lang, as
    ///        localizedMeta() gives it, else the id.
    [[nodiscard]] std::string displayName(const std::string& lang, const LangTable& overlay) const;

    /// \brief Metadata text \p field (UTF-8) in language \p lang: `meta.<field>`
    ///        of \p overlay, the plugin's translation entries for \p lang, else
    ///        metaText(); nullptr when neither has the field.
    [[nodiscard]] const std::string* localizedMeta(const std::string& field, const std::string& lang,
                                                   const LangTable& overlay) const;

    /// \brief Metadata text \p field of `i18n.meta` (UTF-8) in language \p lang,
    ///        else in English, else in the default language, else in the first language;
    ///        nullptr when the manifest lacks the field.
    [[nodiscard]] const std::string* metaText(const std::string& field, const std::string& lang) const;
};

/**
 * \brief Space-separated names of the boolean capabilities \p c requests,
 *        in manifest spelling; empty when it requests none.
 */
[[nodiscard]] std::string requestedCapabilityNames(const PluginCapabilities& c);

/**
 * \brief Space-separated names of the capabilities of \p c that reach the
 *        badge's keys or the secure element (key_access); empty when
 *        it requests none. The first start asks for these a second time.
 */
[[nodiscard]] std::string riskyCapabilityNames(const PluginCapabilities& c);

}  // namespace cdc::plugin_manager
