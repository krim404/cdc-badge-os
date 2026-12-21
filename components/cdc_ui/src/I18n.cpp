/**
 * \file I18n.cpp
 * \brief Translation lookup with English fallback in rodata, translations
 *        compiled into the firmware and overlay translations loaded at
 *        runtime from a JSON file on the plugins FAT.
 */

#include "cdc_ui/I18n.h"

#include "cdc_core/Raii.h"
#include "cdc_core/Cp437.h"
#include "cdc_core/JsonScan.h"
#include "cdc_ui/LanguageCode.h"
#include "cdc_ui/PsramCjson.h"
#include "cdc_log.h"

#include "cJSON.h"
#include "esp_err.h"
#include "nvs.h"
#include "nvs_flash.h"

#include <dirent.h>

#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>

namespace cdc::ui {

static const char* TAG = "I18n";

namespace {

constexpr const char* NVS_NAMESPACE = "i18n";
constexpr const char* NVS_KEY_LANG_CODE = "langc";

/// Core firmware strings, indexed by StringId. Keys are stable
/// "core.<snake_case>" identifiers and must match assets/i18n/lang_<code>.json.
constexpr I18nEntry kCoreStrings[] = {
    {"core.main_menu",          "Main Menu"},
    {"core.settings",           "Settings"},
    {"core.hardware",           "Hardware"},
    {"core.tools",              "Tools"},
    {"core.hardware_info",      "Hardware Info"},
    {"core.firmware_check",     "Firmware Check"},
    {"core.fw_api_level",       "API Level"},
    {"core.fw_checking",        "Checking for updates..."},
    {"core.fw_up_to_date",      "You are up to date."},
    {"core.fw_newer_build",     "You are running a newer build."},
    {"core.fw_update_available","Update available:"},
    {"core.fw_check_failed",    "Update check failed."},
    {"core.fw_needs_wifi",      "Update check needs WiFi (not connected)."},
    {"core.fw_recheck_hint",    "[Y] Check  [N] Back"},
    {"core.name",               "Name"},
    {"core.info",               "Info"},
    {"core.info2",              "Info 2"},
    {"core.default_name",       "CDC Badge"},
    {"core.default_info",       "v" APP_VERSION},
    {"core.back",               "Back"},
    {"core.ok",                 "OK"},
    {"core.cancel",             "Cancel"},
    {"core.save",               "Save"},
    {"core.delete",             "Delete"},
    {"core.edit",               "Edit"},
    {"core.view",               "View"},
    {"core.select",             "Select"},
    {"core.open",               "Open"},
    {"core.add",                "Add"},
    {"core.new",                "New"},
    {"core.new_folder",         "New folder"},
    {"core.new_file",           "New file"},
    {"core.exists",             "Already exists"},
    {"core.not_empty",          "Not empty"},
    {"core.too_large_to_edit",  "Too large to edit"},
    {"core.sure",               "Are you sure?"},
    {"core.vfat",               "vFAT"},
    {"core.files",              "Files"},
    {"core.system_files",       "System Files"},
    {"core.yes",                "Yes"},
    {"core.no",                 "No"},
    {"core.on",                 "On"},
    {"core.off",                "Off"},
    {"core.saved",              "Saved"},
    {"core.deleted",            "Deleted"},
    {"core.failed",             "Failed"},
    {"core.timeout",            "Timeout"},
    {"core.cancelled",          "Cancelled"},
    {"core.unknown",            "unknown"},
    {"core.invalid_date",       "Invalid date"},
    {"core.invalid_ip",          "Invalid IP"},
    {"core.empty",              "empty"},

    {"core.lock",               "Lock"},
    {"core.unlock",             "Unlock"},
    {"core.enter_pin",          "Enter PIN"},
    {"core.press_any_key",      "Any key: unlock  [3]: menu"},
    {"core.press_any_key_set_pin", "Any key: set PIN  [3]: menu"},
    {"core.unlocked",           "UNLOCKED"},
    {"core.locks_in",           "Locks in"},
    {"core.locks_in_unit",      "min"},
    {"core.auto_lock_off",      "Auto-lock off"},
    {"core.usb_applets_unlocked", "USB applets unlocked"},
    {"core.favorites",          "Favorites"},
    {"core.fav_empty",          "(empty)"},
    {"core.fav_assign",         "Assign"},
    {"core.fav_change_icon",    "Change icon"},
    {"core.fav_move_left",      "Move left"},
    {"core.fav_move_right",     "Move right"},
    {"core.fav_remove",         "Remove"},
    {"core.fav_remove_confirm", "Remove favorite?"},
    {"core.fav_pick_hint",      "[long Y] as favorite"},
    {"core.fav_icon_title",     "Choose icon"},
    {"core.hint_unlocked_options", "[5]Options [Y]Menu [N]Lock"},
    {"core.hint_unlocked_start", "[5]Start [Y]Menu [N]Lock"},
    {"core.hint_unlocked_edit", "[5]Edit [Y]Menu [N]Lock"},
    {"core.hint_ok_back_short", "[Y]OK [N]Back"},
    {"core.light_on",           "Light: on"},
    {"core.light_off",          "Light: off"},
    {"core.next_alarm",         "Next alarm"},
    {"core.wifi_on",            "WiFi: on"},
    {"core.wifi_off",           "WiFi: off"},
    {"core.wifi_state_on",      "WiFi: connected"},
    {"core.wifi_state_off",     "WiFi: not connected"},
    {"core.usb_state_on",       "USB: connected"},
    {"core.usb_state_off",      "USB: not connected"},
    {"core.beacon_state_on",    "Beacon: on"},
    {"core.beacon_state_off",   "Beacon: off"},
    {"core.msg_beacon_search",  "Background search"},
    {"core.ble_serial",         "BLE serial"},
    {"core.usb_keep_unlocked",  "Keep USB unlocked"},
    {"core.usb_keep_unlocked_on", "Keep USB unlocked: on"},
    {"core.usb_keep_unlocked_off", "Keep USB unlocked: off"},
    {"core.usb_no_host",        "No USB host"},
    {"core.battery_details",    "Battery details"},
    {"core.battery_voltage",    "Voltage"},
    {"core.battery_charging",   "Charging"},
    {"core.battery_charged",    "Charged"},
    {"core.battery_not_charging", "Not charging"},
    {"core.battery_fault",      "Charger fault"},
    {"core.battery_none",       "No battery"},
    {"core.deep_sleep",         "Deep Sleep"},
    {"core.ship_mode_hint",     "Shipping mode - press PW ON 2s to re-enable"},
    {"core.wrong_pin",          "Wrong PIN"},
    {"core.battery_too_low",    "Battery too low, connect USB"},
    {"core.battery_low",        "Battery low, connect USB"},
    {"core.battery_critical_hint", "Battery critical - sleeping, connect USB"},
    {"core.locked_out",         "Locked out"},
    {"core.too_many_attempts",  "Too many attempts"},
    {"core.pin_record_lost",    "PIN data lost"},
    {"core.pin_unavailable",    "Secure element error"},
    {"core.factory_reset_confirm", "Erases all keys and data. Back up the flash over USB first (see docs). Reset now?"},

    {"core.change_pin",         "Change PIN"},
    {"core.set_pin",            "Set PIN"},
    {"core.set_duress_pin",     "Set Duress PIN"},
    {"core.current_pin",        "Current PIN"},
    {"core.new_pin",            "New PIN"},
    {"core.confirm_pin",        "Confirm PIN"},
    {"core.pins_dont_match",    "PINs don't match"},
    {"core.pin_too_short",      "PIN too short"},
    {"core.pin_mismatch",       "PINs don't match"},
    {"core.retries",            "Retries"},

    {"core.brightness",         "Brightness"},
    {"core.language",           "Language"},
    {"core.lang_name",          "English"},
    {"core.timezone",           "Timezone"},
    {"core.summer_time",        "Daylight Saving"},
    {"core.dst_question", "Daylight saving time (+1 h)? Y: on, N: off"},
    {"core.onboarding_title", "Setup"},
    {"core.onboarding_hint", "[Y] Yes [N] Skip"},
    {"core.onboarding_list_hint", "[Y] OK [N] Skip"},
    {"core.onboarding_yes_no_hint", "[Y] Yes [N] No"},
    {"core.onboarding_continue", "Continue"},
    {"core.onboarding_prompt", "Start setup? Language, name, time zone, WiFi, beacon and USB services."},
    {"core.onboarding_more_languages", "[3] More languages"},
    {"core.onboarding_wifi", "Connect to a WiFi network? Used for the clock and downloads."},
    {"core.onboarding_beacon", "Send the beacon? Badges nearby find yours for transfers. Your name becomes the beacon name."},
    {"core.onboarding_welcome_title", "Welcome!"},
    {"core.onboarding_welcome_text", "Your badge is ready. Scan the code for the user guide."},
    {"core.onboarding_any_key", "Any key: continue"},
    {"core.badge_text",         "Badge Text"},
    {"core.auto_sleep",         "Sleep Interval"},
    {"core.set_date",           "Set Date"},
    {"core.set_time",           "Set Time"},
    {"core.date",               "Date"},
    {"core.time",               "Time"},
    {"core.date_saved",         "Date saved"},
    {"core.time_saved",         "Time saved"},
    {"core.modules",            "Modules"},
    {"core.never",              "Never"},
    {"core.minutes",            "min"},
    {"core.no_limit",           "No limit"},
    {"core.usb_unlock_limit",   "USB Unlock Limit"},

    {"core.alarms",             "Alarms"},
    {"core.alarm",              "Alarm"},
    {"core.alarm_new",          "New alarm"},
    {"core.alarm_repeat",       "Repeat"},
    {"core.alarm_once",         "Once"},
    {"core.alarm_daily",        "Daily"},
    {"core.alarm_workdays",     "Mon-Fri"},
    {"core.alarm_weekend",      "Weekend"},
    {"core.alarm_custom_days",  "Custom days"},
    {"core.alarm_no_days",      "Select at least one day"},
    {"core.alarm_label",        "Label (optional)"},
    {"core.alarm_delete_q",     "Delete alarm?"},
    {"core.alarm_delete_all",   "Delete all"},
    {"core.alarm_delete_all_q", "Delete all alarms (%u)?"},
    {"core.alarm_full",         "No free alarm slot"},
    {"core.alarm_clock_not_set", "Clock not set: no alarms"},
    {"core.hint_alarm",         "[Y] Stop [N] Snooze"},
    {"core.day_sun",            "Su"},
    {"core.day_mon",            "Mo"},
    {"core.day_tue",            "Tu"},
    {"core.day_wed",            "We"},
    {"core.day_thu",            "Th"},
    {"core.day_fri",            "Fr"},
    {"core.day_sat",            "Sa"},

    {"core.wifi_menu",          "WiFi"},
    {"core.wifi_setup",         "WiFi Setup"},
    {"core.wifi_choose_network", "Choose network"},
    {"core.wifi_connect",       "Connect"},
    {"core.wifi_disconnect",    "Disconnect"},
    {"core.wifi_scanning",      "Scanning..."},
    {"core.wifi_no_networks",   "No networks"},
    {"core.wifi_connected",     "Connected!"},
    {"core.wifi_disconnected",  "Disconnected"},
    {"core.wifi_failed",        "Connection failed"},
    {"core.wifi_no_config",     "No WiFi configured"},
    {"core.wifi_password",      "Password"},
    {"core.wifi_add_manual",    "Add Manual"},
    {"core.wifi_ssid",          "SSID"},
    {"core.wifi_encryption",    "Encryption"},
    {"core.wifi_ip_mode",       "IP Mode"},
    {"core.wifi_dhcp",          "DHCP (Auto)"},
    {"core.wifi_static",        "Static IP"},
    {"core.wifi_gateway",       "Gateway"},
    {"core.wifi_netmask",       "Netmask"},
    {"core.wifi_dns",           "DNS"},
    {"core.wifi_saved_config",  "Saved Config"},
    {"core.ntp_sync",           "Sync Time"},
    {"core.ntp_syncing",        "Syncing time..."},
    {"core.ntp_success",        "Time synced!"},
    {"core.ntp_failed",         "Sync failed"},
    {"core.bluetooth",          "Bluetooth"},
    {"core.bluetooth_on",       "Bluetooth: on"},
    {"core.bluetooth_off",      "Bluetooth: off"},
    {"core.ble_serial_on",      "BLE serial: on"},
    {"core.ble_serial_off",     "BLE serial: off"},
    {"core.ble_scan",           "Scan Devices"},
    {"core.ble_scanning",       "Scanning..."},
    {"core.ble_no_devices",     "No devices found"},
    {"core.ble_connected_to",   "Connected to"},
    {"core.ble_not_connected",  "Not connected"},
    {"core.ble_mac_address",    "MAC"},
    {"core.ble_paired_devices", "Paired devices"},
    {"core.ble_no_paired",      "No paired devices"},
    {"core.ble_forget_one",     "Forget this device?"},
    {"core.ble_forget_all",     "Forget all bonds"},
    {"core.ble_forget_all_confirm", "Forget all paired devices?"},
    {"core.ble_bonds_cleared",  "Bonds cleared"},
    {"core.ble_pairing_menu",   "Make visible"},
    {"core.ble_pairing_title",  "Pairing Mode"},
    {"core.ble_pairing_instr",  "On your device, select:"},
    {"core.ble_pairing_waiting", "Waiting for device..."},
    {"core.ble_pairing_exit",   "[N] Exit"},
    {"core.ble_pair_request",   "Bluetooth pairing"},
    {"core.ble_pair_type_hint", "Type it on the device, then Y"},
    {"core.ble_pair_buttons",   "[Y] Accept   [N] Reject"},
    {"core.blec_connect", "Connect device"},
    {"core.blec_devices", "Connected devices"},
    {"core.blec_no_devices", "No devices paired"},
    {"core.blec_paired", "Device paired"},
    {"core.blec_pair_failed", "Pairing failed"},
    {"core.blec_connecting", "Connecting..."},
    {"core.blec_pairing", "Confirm the code"},
    {"core.blec_busy", "Disconnect the other device first"},
    {"core.blec_full", "Device list full"},
    {"core.blec_not_paired", "Not paired"},
    {"core.blec_connected", "Connected"},
    {"core.blec_disconnect", "Disconnect"},
    {"core.blec_reconnect", "Connect"},
    {"core.blec_reconnecting", "Connects when in range"},
    {"core.blec_disconnected", "Disconnected"},
    {"core.blec_forget", "Forget"},
    {"core.blec_unknown_class", "Device"},
    {"core.msg_beacon",         "Beacon"},
    {"core.msg_beacon_on",      "Send beacon: on"},
    {"core.msg_beacon_off",     "Send beacon: off"},
    {"core.msg_beacon_search_on",  "Background search: on"},
    {"core.msg_beacon_search_off", "Background search: off"},
    {"core.msg_beacon_found",   "Beacon found nearby:"},
    {"core.msg_beacon_name",    "Beacon name"},
    {"core.msg_beacon_scan",    "Beacon scan"},
    {"core.msg_known_badges",   "Known badges"},
    {"core.msg_known_none",     "No known badges"},
    {"core.msg_known_forget_one", "Forget this badge?"},
    {"core.msg_known_forget_all", "Forget all badges"},
    {"core.msg_known_forget_all_confirm", "Forget all known badges?"},
    {"core.msg_pick_peer",      "Select badge"},
    {"core.msg_searching",      "Searching for badges..."},
    {"core.msg_asleep",         "asleep"},
    {"core.msg_waiting_peer",   "Waiting for badge..."},
    {"core.msg_hint_cancel",    "[N] Cancel"},
    {"core.msg_hint_hide",      "[N] Hide"},
    {"core.msg_offer_title",    "Incoming transfer"},
    {"core.msg_offer_from",     "From (unverified):"},
    {"core.msg_offer_from_paired", "From (paired):"},
    {"core.msg_offer_now",      "Current name:"},
    {"core.msg_text",           "Text message"},
    {"core.msg_data",           "Data"},
    {"core.msg_sending",        "Sending..."},
    {"core.msg_receiving",      "Receiving..."},
    {"core.msg_transfer_ok",    "Transfer complete"},
    {"core.msg_transfer_fail",  "Transfer failed"},
    {"core.msg_declined",       "Declined"},
    {"core.msg_peer_sends_first", "The other sends first"},
    {"core.msg_unsupported",    "Type not supported"},
    {"core.hint_accept_decline",  "[Y] Accept [N] Decline"},
    {"core.msg_for_plugin",   "Message for %s"},
    {"core.msg_received_from",  "from"},
    {"core.hint_open_close",  "[Y] Open [N] Close"},
    {"core.msg_open_failed",  "Could not open"},
    {"core.msg_refused_for",  "Message refused for"},
    {"core.msg_open_plugin_once",  "Open the plugin once"},
    {"core.msg_not_delivered",  "Not delivered:"},
    {"core.msg_peer_open_plugin",  "open the plugin there once"},
    {"core.feature_missing",    "No plugin for this feature"},
    {"core.system_test",        "System Test"},
    {"core.tr01_cache_rebuild", "TR01 Cache Rebuild"},
    {"core.tr01_cache_cleanup", "TR01 Cache Cleanup"},
    {"core.expert",             "Expert"},
    {"core.expert_warning",     "Caution"},
    {"core.bootloader",         "Bootloader"},
    {"core.bootloader_q",       "Restart into USB download mode for flashing?"},
    {"core.shipping_mode",      "Shipping Mode"},
    {"core.shipping_mode_q",    "Enter shipping mode? Disconnects the battery."},
    {"core.plugins",            "Plugins"},
    {"core.task_working",       "Please wait"},
    {"core.sleep",              "Sleep"},
    {"core.usb_replug_required","USB replug may be needed"},
    {"core.usb_no_free_slot",   "No free USB slot - disable a USB module (e.g. GPG) first"},
    {"core.usb",                "USB"},
    {"core.usb_services",       "USB Services"},
    {"core.usbsvc_cdc",         "Serial Console"},
    {"core.usbsvc_ccid",        "Smart Card (CCID)"},
    {"core.usbsvc_cdc_confirm", "Disable USB serial console? Re-enable it here anytime."},
    {"core.usbsvc_slot_busy",   "USB slot in use - disable the conflicting service first"},
    {"core.usbsvc_busy",        "Service busy (endpoint borrowed) - try again later"},
    {"core.module_error_generic","Module error"},
    {"core.module_retry_prompt","Reload module?"},

    {"core.backup",             "Backup"},
    {"core.backup_export",      "Export"},
    {"core.backup_import",      "Import"},
    {"core.backup_passphrase",          "Passphrase"},
    {"core.backup_confirm_passphrase",  "Confirm passphrase"},
    {"core.backup_pass_empty",          "Passphrase required"},
    {"core.backup_none",        "No backup present"},
    {"core.backup_delete_q",    "Delete backup?"},
    {"core.backup_summary",     "Restore Summary"},
    {"core.backup_imported",    "Imported"},
    {"core.backup_failed",      "Failed"},
    {"core.backup_modules",     "Modules"},
    {"core.backup_skipped",     "Skipped"},
    {"core.backup_system",      "System Settings"},
    {"core.backup_scope_info",  "No keys are backed up (FIDO2/GPG); only data."},

    {"core.hw_section_memory",  "Memory"},
    {"core.hw_section_runtime", "Runtime"},
    {"core.hw_i2c_bus",         "I2C Bus"},
    {"core.hw_bq25895",         "BQ25895"},
    {"core.hw_tca9535",         "TCA9535"},
    {"core.hw_display",         "Display"},
    {"core.hw_tropic01",        "TROPIC01"},
    {"core.hw_tr01_session",    "TR01 Session"},
    {"core.hw_tr01_riscv_fw",   "TR01 RISC-V FW"},
    {"core.hw_tr01_spect_fw",   "TR01 SPECT FW"},
    {"core.hw_tr01_rmem_slot",  "TR01 R-Mem slot"},
    {"core.hw_update_recommended", "update recommended"},
    {"core.lockdown_alarm_recovery_1", "Power-cycle the secure element:"},
    {"core.lockdown_alarm_recovery_2", "unplug USB, then hold PW ON for 12 s"},
    {"core.lockdown_alarm_recovery_3", "or disconnect the battery"},
    {"core.hw_wifi",            "WiFi"},
    {"core.hw_ble",             "BLE"},
    {"core.hw_heap",            "Heap"},
    {"core.hw_psram",           "PSRAM"},
    {"core.hw_nvs",             "NVS"},
    {"core.hw_entries",         "entries"},
    {"core.hw_battery",         "Battery"},
    {"core.hw_temp",            "Temp"},
    {"core.hw_uptime",          "Uptime"},
    {"core.hw_cpu_load",        "CPU Load"},
    {"core.hw_charging_suffix", " (chg)"},
    {"core.hw_not_available",   "n/a"},

    {"core.actions",            "Actions"},
    {"core.light",              "Light"},

    {"core.hint_back",          "[N] Back"},
    {"core.hint_select",        "[Y] Select"},
    {"core.hint_ok_back",       "[Y] OK [N] Back"},
    {"core.hint_approve_deny",  "[Y] Approve  [N] Deny"},
    {"core.hint_brightness",    "<4 6> Adjust [Y] Save"},
    {"core.hint_pin_input",     "[0-9] Input [Y] OK"},
    {"core.hint_pin_keep_usb_unlocked", "[Y] OK [hold Y] Keep USB unlocked"},
    {"core.hint_factory_reset", "[Y] Factory reset [N] Back"},
    {"core.hint_t9_input",      "[0-9] T9 [Y] OK"},
    {"core.pw_shown",           "(shown)"},
    {"core.pw_hidden",          "(hidden)"},
    {"core.hint_kbd_input", "[Y]OK [N]Delete Enter/Esc"},
    {"core.hint_kbd_input_nl", "[Y]OK [N]Del Enter/Esc Shift+Enter NL"},
    {"core.t9_full",            "Full"},
    {"core.hint_list_menu",     "[3] Menu"},
    {"core.hint_scroll_back",   "[2/8] Scroll [N] Back"},
    {"core.hint_open_back",     "[Y] Open [N] Back"},
    {"core.md_truncated",       "-- truncated --"},
    {"core.hint_image",         "[Y] Zoom [2/4/6/8] Pan [N] Back"},
    {"core.img_too_large",      "Image too large"},
    {"core.img_unsupported",    "Unsupported image"},
    {"core.img_decode_failed",  "Cannot decode image"},
    {"core.hint_field_nav",     "[4] <  [6] >"},
    {"core.hint_color_picker",  "[2/4/6/8] mix  [7/9] intensity  [Y] OK"},
    {"core.hint_date_input",    "[0-9] [hold 4/6] Field [Y] OK [N] Clear"},
    {"core.hint_time_input",    "[0-9] [hold 4/6] Field [Y] OK [N] Clear"},

    {"core.wifi_connecting",    "Connecting to"},
    {"core.plugin_loading",     "Loading"},
    {"core.stop",               "Stop"},
    {"core.start",              "Start"},
    {"core.enable",             "Enable"},
    {"core.disable",            "Disable"},
    {"core.uninstall",          "Uninstall"},
    {"core.plugin_disabled",    "Plugin disabled"},
    {"core.plugin_enable_hint", "Enable via [3] Menu"},
    {"core.plugin_start_failed", "Start failed"},
    {"core.plugin_err_running", "Already running"},
    {"core.plugin_err_manifest", "Manifest invalid"},
    {"core.plugin_err_caps",    "Capabilities rejected"},
    {"core.plugin_err_wasm_load", "WASM load failed"},
    {"core.plugin_err_init",    "plugin_init failed"},
    {"core.plugin_err_prereq",  "Prerequisite failed"},
    {"core.plugin_err_on_enter", "plugin_on_enter missing"},
    {"core.plugin_err_busy",    "Plugin busy"},
    {"core.free",               "free"},
    {"core.hint_vfat_explorer", "[Y] Open [3] Menu [N] Back"},
    {"core.plugin_bg_running",  "Runs in background"},
    {"core.plugin_stop_bg",     "Stop background"},
    {"core.plugin_not_running", "Not running"},
    {"core.hint_plugin_list",   "[Y] Start [3] Menu [N] Back"},
    {"core.plugin_permissions", "Permissions"},
    {"core.cap_wifi", "Wi-Fi"},
    {"core.cap_ble", "Bluetooth"},
    {"core.cap_http", "HTTP"},
    {"core.cap_socket", "Network sockets"},
    {"core.cap_net_listen", "Network server"},
    {"core.cap_ui_exclusive", "Exclusive screen"},
    {"core.cap_display_lowlevel", "Direct display access"},
    {"core.cap_sao", "SAO port"},
    {"core.cap_grove", "Grove port"},
    {"core.cap_pixel_strip", "LED strip"},
    {"core.cap_uart", "UART"},
    {"core.cap_spi", "SPI bus"},
    {"core.cap_background", "Run in background"},
    {"core.cap_autoload", "Start at boot"},
    {"core.cap_usb_cdc", "USB serial"},
    {"core.cap_prevent_sleep", "Prevent sleep"},
    {"core.cap_vfat", "USB drive files"},
    {"core.cap_vcard", "Contact cards"},
    {"core.cap_alarm", "Alarms"},
    {"core.cap_key_access", "Badge keys and 2FA"},
    {"core.ssh_login_title", "SSH login"},
    {"core.ssh_login_as", "SSH login as:"},
    {"core.ssh_plugin", "Plugin:"},
    {"core.ssh_key_gpg", "OpenPGP auth key"},
    {"core.ssh_key_fido2", "FIDO2 key"},
    {"core.ssh_gpg_pin", "OpenPGP user PIN"},
    {"core.ssh_badge_pin", "Badge PIN"},
    {"core.totp_add_title", "Add 2FA entry"},
    {"core.totp_edit_title", "Change 2FA entry"},
    {"core.totp_delete_title", "Delete 2FA entry"},
    {"core.totp_account", "Account:"},
    {"core.totp_issuer", "Issuer:"},
    {"core.plugin_risk_intro", "Security risk! This plugin may ask for access to:"},
    {"core.plugin_risk_trust", "Only allow it if you trust its author."},
    {"core.cap_gpio", "GPIO pins"},
    {"core.cap_i2c", "I2C bus"},
    {"core.cap_secure_element", "Secure element keys"},
    {"core.cap_ble_services", "Bluetooth services"},
    {"core.cap_messages", "Badge messages"},
    {"core.plugin_version", "Version"},
    {"core.plugin_author", "Author"},
    {"core.plugin_api", "API"},
    {"core.plugin_memory", "Memory"},
    {"core.hint_plugin_confirm", "[Y] Allow [N] Back"},
    {"core.plugin_confirm_failed", "Saving failed"},
    {"core.plugin_api_older",   "Older API, update if it fails. Firmware:"},
    {"core.shop_open", "Download plugins"},
    {"core.shop_title", "Plugin shop"},
    {"core.shop_source", "Shop"},
    {"core.shop_source_warning", "Plugin source changed. Install only from sources you trust: a plugin can misuse your data and leak it."},
    {"core.shop_change", "Change shop"},
    {"core.shop_default", "Default shop"},
    {"core.shop_reload", "Reload"},
    {"core.shop_source_prompt", "Shop URL (https)"},
    {"core.shop_err_source", "Invalid shop URL"},
    {"core.shop_loading", "Loading catalog..."},
    {"core.shop_empty", "No plugins in the shop"},
    {"core.shop_downloading", "Downloading"},
    {"core.shop_installed", "Installed."},
    {"core.shop_installed_version", "Installed"},
    {"core.shop_hint_install", "[Y] Install [N] Back"},
    {"core.shop_cancelled", "Cancelled"},
    {"core.shop_err_busy", "Shop busy"},
    {"core.shop_err_wifi", "Connect WiFi first"},
    {"core.shop_err_msc", "USB drive in use"},
    {"core.shop_err_mem", "Out of memory"},
    {"core.shop_err_network", "Download failed"},
    {"core.shop_err_catalog", "Catalog invalid"},
    {"core.shop_err_missing", "Not in catalog"},
    {"core.shop_err_space", "Not enough space"},
    {"core.shop_err_size", "Size mismatch"},
    {"core.shop_err_hash", "Checksum mismatch"},
    {"core.shop_err_storage", "Write failed"},
    {"core.lang_download", "Download languages"},
    {"core.lang_dl_source", "Source"},
    {"core.lang_dl_change", "Change source"},
    {"core.lang_dl_default", "Default source"},
    {"core.lang_dl_source_prompt", "Catalog URL (https)"},
    {"core.lang_dl_err_source", "Invalid catalog URL"},
    {"core.lang_dl_empty", "No languages in the catalog"},
    {"core.hint_password_hidden",   "[hold Y] Show [Y] OK"},
    {"core.hint_password_revealed", "[hold Y] Hide [Y] OK"},

    {"core.qr_error",           "QR Error"},
    {"core.no_data",            "No data"},

    {"core.status",             "Status"},
    {"core.connected",          "Connected"},
    {"core.details",            "Details"},
    {"core.signal",             "Signal"},
    {"core.inactive",           "Inactive"},
};

constexpr std::size_t kCoreCount =
    sizeof(kCoreStrings) / sizeof(kCoreStrings[0]);

extern "C" const char kLangDeJson[] asm("_binary_lang_de_json_start");

/// A language file of assets/i18n compiled into the firmware (EMBED_TXTFILES,
/// NUL-terminated).
struct BuiltinLanguage {
    const char* code;
    const char* json;
};

const BuiltinLanguage kBuiltinLanguages[] = {
    {"de", kLangDeJson},
};

/// Compiled-in language file for code, or nullptr.
const char* builtinJson(const std::string& code)
{
    for (const auto& lang : kBuiltinLanguages) {
        if (code == lang.code) return lang.json;
    }
    return nullptr;
}

bool keyLess(const char* a, const char* b)
{
    return std::strcmp(a, b) < 0;
}

/// Calls fn(key, value) for every string member of a flat JSON object.
template <typename Fn>
void forEachString(const cJSON* root, Fn fn)
{
    if (!root) return;
    for (const cJSON* e = root->child; e; e = e->next) {
        if (cJSON_IsString(e) && e->string && e->valuestring) fn(e->string, e->valuestring);
    }
}

/// Reads the `core.lang_name` endonym of a language file into name (CP437);
/// leaves name unchanged when the file has none.
void readLangName(const char* json, std::size_t size, std::string& name)
{
    const cdc::core::JsonSpan v = cdc::core::findTopLevelString(json, size, "core.lang_name");
    PsramCjsonScope cjson_psram;
    if (cJSON* nm = v.data ? cJSON_ParseWithLength(v.data, v.size) : nullptr) {
        if (cJSON_IsString(nm) && nm->valuestring && *nm->valuestring) {
            name = cdc::core::cp437::fromUtf8(nm->valuestring);
        }
        cJSON_Delete(nm);
    }
}

}  // namespace

I18n::I18n() = default;

I18n& I18n::instance()
{
    static I18n s;
    return s;
}

void I18n::registerCoreEnglishTable()
{
    registerEnglishTable(kCoreStrings, kCoreCount);
}

bool I18n::init()
{
    registerCoreEnglishTable();
    loadLanguageFromNvs();
    LOG_I(TAG, "I18n initialized, lang=%s, core=%u entries",
          currentLang_.c_str(), static_cast<unsigned>(kCoreCount));
    return true;
}

void I18n::registerEnglishTable(const I18nEntry* entries, std::size_t count)
{
    if (!entries || count == 0) return;
    en_.reserve(en_.size() + count);
    en_.insert(en_.end(), entries, entries + count);
    enSorted_ = false;
}

bool I18n::sortIfNeeded() const
{
    if (enSorted_) return true;
    std::sort(en_.begin(), en_.end(),
              [](const I18nEntry& a, const I18nEntry& b) {
                  return std::strcmp(a.key, b.key) < 0;
              });
    enSorted_ = true;
    return true;
}

const char* I18n::enLookup(const char* key) const
{
    sortIfNeeded();
    I18nEntry probe{key, nullptr};
    auto it = std::lower_bound(en_.begin(), en_.end(), probe,
                                [](const I18nEntry& a, const I18nEntry& b) {
                                    return std::strcmp(a.key, b.key) < 0;
                                });
    if (it != en_.end() && std::strcmp(it->key, key) == 0) return it->en;
    return nullptr;
}

const char* I18n::overlayLookup(const char* key) const
{
    if (overlayCount_ == 0 || !overlayRefs_) return nullptr;
    const OverlayRef* base = overlayRefs_.get();
    std::size_t lo = 0, hi = overlayCount_;
    while (lo < hi) {
        std::size_t mid = lo + (hi - lo) / 2;
        int c = std::strcmp(base[mid].key, key);
        if (c == 0) return base[mid].value;
        if (c < 0) lo = mid + 1; else hi = mid;
    }
    return nullptr;
}

const char* I18n::overlayTr(const char* key) const
{
    if (!key || currentLang_ == "en") return nullptr;
    return overlayLookup(key);
}

const char* I18n::tr(const char* key) const
{
    if (!key) return "";
    if (currentLang_ != "en") {
        if (const char* s = overlayLookup(key)) return s;
    }
    if (const char* s = enLookup(key)) return s;
    static thread_local char missing[64];
    std::snprintf(missing, sizeof(missing), "?%s", key);
    return missing;
}

bool I18n::setLanguageCode(const char* code)
{
    std::string newLang = (code && *code) ? code : "en";
    if (!isValidLanguageCode(newLang.c_str())) {
        LOG_W(TAG, "Language code rejected");
        return false;
    }
    if (newLang == currentLang_) return true;
    currentLang_ = std::move(newLang);

    overlayBlob_.reset();
    overlayRefs_.reset();
    overlayCount_ = 0;
    if (currentLang_ != "en") loadActiveOverlayFile();
    if (onChanged_) onChanged_();

    saveLanguageToNvs();
    LOG_I(TAG, "Language changed to %s", currentLang_.c_str());
    return true;
}

bool I18n::activateLanguage(const char* code)
{
    if (!isValidLanguageCode(code)) {
        LOG_W(TAG, "Language code rejected");
        return false;
    }
    if (currentLang_ != code) {
        currentLang_ = code;
        saveLanguageToNvs();
    }
    return loadOverlay();
}

void I18n::scanAvailableLanguages()
{
    overlayLangs_.clear();
    constexpr const char* kPrefix = "lang_";
    constexpr size_t kPrefixLen = 5;   // strlen("lang_")
    constexpr size_t kSuffixLen = 5;   // strlen(".json")

    DIR* dir = opendir(OVERLAY_DIR);
    struct dirent* ent = nullptr;
    while (dir && (ent = readdir(dir)) != nullptr) {
        const char* n = ent->d_name;
        const size_t len = std::strlen(n);
        if (len <= kPrefixLen + kSuffixLen) continue;
        if (std::strncmp(n, kPrefix, kPrefixLen) != 0) continue;
        if (std::strcmp(n + len - kSuffixLen, ".json") != 0) continue;

        std::string code(n + kPrefixLen, len - kPrefixLen - kSuffixLen);
        if (!isValidLanguageCode(code.c_str()) || code == "en") continue;   // English is in-code

        // Default the display name to the code, then look up only the file's
        // own `core.lang_name` endonym.
        OverlayLanguage lang{code, code};
        const std::string path = std::string(OVERLAY_DIR) + "/" + n;
        if (auto fp = cdc::core::openFile(path.c_str(), "rb")) {
            std::fseek(fp.get(), 0, SEEK_END);
            const long size = std::ftell(fp.get());
            std::fseek(fp.get(), 0, SEEK_SET);
            if (size > 0 && size <= kMaxLanguageFileBytes) {
                auto buf = cdc::core::psramAlloc<char>(static_cast<std::size_t>(size));
                if (buf && std::fread(buf.get(), 1, size, fp.get()) == static_cast<size_t>(size)) {
                    readLangName(buf.get(), static_cast<std::size_t>(size), lang.name);
                }
            }
        }
        overlayLangs_.push_back(std::move(lang));
    }
    if (dir) closedir(dir);

    for (const auto& builtin : kBuiltinLanguages) {
        const bool listed = std::any_of(overlayLangs_.begin(), overlayLangs_.end(),
                                        [&](const OverlayLanguage& l) { return l.code == builtin.code; });
        if (listed) continue;
        OverlayLanguage lang{builtin.code, builtin.code};
        readLangName(builtin.json, std::strlen(builtin.json), lang.name);
        overlayLangs_.push_back(std::move(lang));
    }

    std::sort(overlayLangs_.begin(), overlayLangs_.end(),
              [](const OverlayLanguage& a, const OverlayLanguage& b) {
                  return a.code < b.code;
              });
}

cJSON* I18n::parseOverlayFile(const std::string& path, bool& valid) const
{
    valid = true;
    auto fp = cdc::core::openFile(path.c_str(), "rb");
    if (!fp) {
        LOG_W(TAG, "Overlay file not found: %s", path.c_str());
        return nullptr;
    }
    valid = false;

    std::fseek(fp.get(), 0, SEEK_END);
    long size = std::ftell(fp.get());
    std::fseek(fp.get(), 0, SEEK_SET);
    if (size <= 0 || size > kMaxLanguageFileBytes) {
        LOG_W(TAG, "Overlay file size invalid: %ld", size);
        return nullptr;
    }

    auto buf = cdc::core::psramAlloc<char>(static_cast<std::size_t>(size) + 1);
    if (!buf) {
        LOG_E(TAG, "Overlay PSRAM allocation failed (%ld bytes)", size);
        return nullptr;
    }
    if (std::fread(buf.get(), 1, size, fp.get()) != static_cast<size_t>(size)) {
        LOG_E(TAG, "Overlay file read failed");
        return nullptr;
    }
    buf.get()[size] = '\0';
    if (!cdc::core::jsonDepthWithinLimit(buf.get(), static_cast<std::size_t>(size))) {
        LOG_E(TAG, "Overlay JSON nested too deep");
        return nullptr;
    }

    cJSON* root = cJSON_Parse(buf.get());
    if (!root || !cJSON_IsObject(root)) {
        LOG_E(TAG, "Overlay JSON parse failed near: %s",
              cJSON_GetErrorPtr() ? cJSON_GetErrorPtr() : "<unknown>");
        if (root) cJSON_Delete(root);
        return nullptr;
    }
    valid = true;
    return root;
}

bool I18n::loadActiveOverlayFile()
{
    overlayBlob_.reset();
    overlayRefs_.reset();
    overlayCount_ = 0;

    const std::string path =
        std::string(OVERLAY_DIR) + "/lang_" + currentLang_ + ".json";

    // Parse trees and final storage all live in PSRAM.
    PsramCjsonScope cjson_psram;
    bool fileValid = true;
    cJSON* file = parseOverlayFile(path, fileValid);
    const char* builtin = builtinJson(currentLang_);
    cJSON* shipped = builtin ? cJSON_Parse(builtin) : nullptr;
    if (!file && !shipped) return false;

    // A key of the file wins over the same key of the compiled-in table.
    std::vector<const char*> fileKeys;
    forEachString(file, [&](const char* key, const char*) { fileKeys.push_back(key); });
    std::sort(fileKeys.begin(), fileKeys.end(), keyLess);
    auto forEachEntry = [&](auto fn) {
        forEachString(file, fn);
        forEachString(shipped, [&](const char* key, const char* value) {
            if (!std::binary_search(fileKeys.begin(), fileKeys.end(), key, keyLess)) fn(key, value);
        });
    };

    // Pass 1: count string entries and the bytes needed for the packed blob
    // (key + CP437-converted value, each null-terminated).
    std::size_t count = 0;
    std::size_t bytes = 0;
    forEachEntry([&](const char* key, const char* value) {
        ++count;
        bytes += std::strlen(key) + 1;
        bytes += cdc::core::cp437::fromUtf8(value).size() + 1;
    });

    auto blob = cdc::core::psramAlloc<char>(bytes);
    auto refs = cdc::core::psramAlloc<OverlayRef>(count);
    if (count && (!blob || !refs)) {
        LOG_E(TAG, "Overlay storage PSRAM allocation failed");
        cJSON_Delete(file);
        cJSON_Delete(shipped);
        return false;
    }

    // Pass 2: pack into the PSRAM blob and record key/value pointers.
    char* w = blob.get();
    std::size_t idx = 0;
    forEachEntry([&](const char* key, const char* value) {
        const std::string val = cdc::core::cp437::fromUtf8(value);
        const std::size_t kl = std::strlen(key);
        refs.get()[idx].key = w;
        std::memcpy(w, key, kl + 1);
        w += kl + 1;
        refs.get()[idx].value = w;
        std::memcpy(w, val.c_str(), val.size() + 1);
        w += val.size() + 1;
        ++idx;
    });
    cJSON_Delete(file);
    cJSON_Delete(shipped);

    std::sort(refs.get(), refs.get() + count,
              [](const OverlayRef& a, const OverlayRef& b) {
                  return std::strcmp(a.key, b.key) < 0;
              });

    overlayBlob_  = std::move(blob);
    overlayRefs_  = std::move(refs);
    overlayCount_ = count;

    LOG_I(TAG, "Overlay '%s' loaded: %u entries (PSRAM), %u from the file",
          currentLang_.c_str(), static_cast<unsigned>(count),
          static_cast<unsigned>(fileKeys.size()));
    return fileValid;
}

bool I18n::loadOverlay()
{
    scanAvailableLanguages();

    bool ok = true;
    if (currentLang_ != "en") {
        ok = loadActiveOverlayFile();
    } else {
        overlayBlob_.reset();
        overlayRefs_.reset();
        overlayCount_ = 0;
    }

    LOG_I(TAG, "i18n overlay: %u languages available, active='%s'",
          static_cast<unsigned>(overlayLangs_.size()),
          currentLang_.c_str());

    if (onChanged_) onChanged_();
    return ok;
}

const char* I18n::languageName(const char* code) const
{
    if (!code || !*code || std::strcmp(code, "en") == 0) {
        const char* en = enLookup("core.lang_name");
        return en ? en : "English";
    }
    for (const auto& l : overlayLangs_) {
        if (l.code == code) return l.name.c_str();
    }
    return code;
}

void I18n::loadLanguageFromNvs()
{
    cdc::core::NvsScope nvs(NVS_NAMESPACE, NVS_READONLY);
    if (!nvs) return;
    char buf[kMaxLanguageCodeLen + 1] = {};
    size_t len = sizeof(buf);
    if (nvs_get_str(nvs, NVS_KEY_LANG_CODE, buf, &len) == ESP_OK && isValidLanguageCode(buf)) {
        currentLang_ = buf;
    }
}

void I18n::saveLanguageToNvs()
{
    cdc::core::NvsScope nvs(NVS_NAMESPACE, NVS_READWRITE);
    if (!nvs) return;
    nvs_set_str(nvs, NVS_KEY_LANG_CODE, currentLang_.c_str());
    nvs.commit();
}

}  // namespace cdc::ui
