/**
 * \file SecurityTexts.h
 * \brief Keys of the texts the user decides on in a security prompt.
 */
#pragma once

#include <cstring>

namespace cdc::ui {

/**
 * Keys whose text comes only from the firmware: the compiled-in language file
 * of the active language, else English. An entry that ends in '.' or '_'
 * covers every key that starts with it, any other entry one key.
 */
inline constexpr const char* SECURITY_TEXT_KEYS[] = {
    // Keys of a prompt
    "core.hint_approve_deny",
    "core.hint_accept_decline",
    "core.hint_plugin_confirm",
    "core.hint_trigger_alert",
    "core.hint_factory_reset",
    // PIN, wipe, reset, download mode and secure element access
    "core.enter_pin",
    "core.current_pin",
    "core.new_pin",
    "core.confirm_pin",
    "core.wrong_pin",
    "core.change_pin",
    "core.set_pin",
    "core.set_duress_pin",
    "core.factory_reset_confirm",
    "core.bootloader_q",
    "core.cardcfg_",
    "core.shipping_mode_q",
    "core.rmem_read_q",
    // Bluetooth pairing and transfer consent, with the names of the offered types
    "core.ble_pair_",
    "core.msg_offer_",
    "core.msg_text",
    "core.msg_data",
    "core.msg_for_plugin",
    "mod_gpg.key_received",
    "mod_gpg.cert_received",
    "mod_vcard.received",
    // Plugin permissions, SSH login and 2FA entries of a plugin
    "core.cap_",
    "core.plugin_permissions",
    "core.plugin_risk_",
    "core.shop_source_warning",
    "core.ssh_",
    "core.totp_",
    // Security modules
    "mod_fido2.",
    "mod_gpg.touch_",
    "mod_gpg.role_",
    "mod_gpg.confirm_reset",
    "mod_gpg.uif_make_fixed",
    "mod_gpg.recv_confirm_",
    "mod_gpg.mycerts_confirm_del",
    "mod_gpg.unverified_",
    "mod_piv.touch_",
    "mod_hsmauth.confirm_",
    "mod_2fa.touch_confirm",
    "mod_2fa.cr_confirm",
    "mod_2fa.confirm_",
    "mod_otphid.cr_confirm",
    "mod_nvsedit.confirm_",
};

/// \return Whether \p key is covered by SECURITY_TEXT_KEYS.
inline bool isSecurityText(const char* key) {
    for (const char* entry : SECURITY_TEXT_KEYS) {
        const std::size_t len = std::strlen(entry);
        const bool prefix = entry[len - 1] == '.' || entry[len - 1] == '_';
        if (prefix ? std::strncmp(key, entry, len) == 0 : std::strcmp(key, entry) == 0) return true;
    }
    return false;
}

}  // namespace cdc::ui
