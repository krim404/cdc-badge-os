/**
 * \brief Yubico management applet (see cdc_scard/mgmt.h).
 *
 * Protocol reference: yubikit management.py (ManagementSession,
 * DeviceInfo.parse_tlvs, DeviceConfig.get_bytes). The configuration is written
 * under the dispatcher lock only.
 */

#include "cdc_scard/mgmt.h"
#include "cdc_scard/apdu.h"
#include "cdc_core/Crypto.h"
#include "cdc_core/KeyStore.h"
#include "cdc_core/Raii.h"
#include "cdc_core/usb_applet_lock.h"
#include "cdc_log.h"
#include <esp_mac.h>
#include <atomic>
#include <stdio.h>
#include <string.h>

static const char *TAG = "MGMT";

static constexpr uint8_t INS_SET_MODE = 0x16;
static constexpr uint8_t INS_WRITE_CONFIG = 0x1C;
static constexpr uint8_t INS_READ_CONFIG = 0x1D;
static constexpr uint8_t INS_DEVICE_RESET = 0x1F;
static constexpr uint8_t SELECT_BY_DF_NAME = 0x04;

static constexpr uint8_t TAG_USB_SUPPORTED = 0x01;
static constexpr uint8_t TAG_SERIAL = 0x02;
static constexpr uint8_t TAG_USB_ENABLED = 0x03;
static constexpr uint8_t TAG_FORM_FACTOR = 0x04;
static constexpr uint8_t TAG_VERSION = 0x05;
static constexpr uint8_t TAG_AUTO_EJECT_TIMEOUT = 0x06;
static constexpr uint8_t TAG_CHALRESP_TIMEOUT = 0x07;
static constexpr uint8_t TAG_DEVICE_FLAGS = 0x08;
static constexpr uint8_t TAG_CONFIG_LOCK = 0x0A;
static constexpr uint8_t TAG_UNLOCK = 0x0B;
static constexpr uint8_t TAG_REBOOT = 0x0C;
static constexpr uint8_t TAG_NFC_SUPPORTED = 0x0D;
static constexpr uint8_t TAG_NFC_ENABLED = 0x0E;
static constexpr uint8_t TAG_MORE_PAGES = 0x10;
static constexpr uint8_t TAG_NFC_RESTRICTED = 0x17;
static constexpr uint8_t TAG_NAME = 0x1B;

static constexpr uint8_t FORM_FACTOR_UNKNOWN = 0x00;

static constexpr uint16_t SW_OK = 0x9000;
static constexpr uint16_t SW_WRONG_LOCK_CODE = 0x63C0;
static constexpr uint16_t SW_STORE_FAILED = 0x6581;
static constexpr uint16_t SW_WRONG_LENGTH = 0x6700;
static constexpr uint16_t SW_LOCK_CODE_MISSING = 0x6982;
static constexpr uint16_t SW_LOCK_CODE_BLOCKED = 0x6983;
static constexpr uint16_t SW_NOT_SATISFIED = 0x6985;
static constexpr uint16_t SW_WRONG_DATA = 0x6A80;
static constexpr uint16_t SW_NO_SPACE = 0x6A84;
static constexpr uint16_t SW_WRONG_P1P2 = 0x6A86;
static constexpr uint16_t SW_INS_NOT_SUPPORTED = 0x6D00;
static constexpr uint16_t SW_CLA_NOT_SUPPORTED = 0x6E00;

static constexpr uint16_t FIDO_CAPS = SCARD_MGMT_CAP_U2F | SCARD_MGMT_CAP_FIDO2;

// SET MODE: P1 of the device configuration, and the USB interfaces of the mode
// codes 0 to 6 (yubikit _MODES).
static constexpr uint8_t SLOT_DEVICE_CONFIG = 0x11;
static constexpr uint8_t MODE_CCID = 0x01;
static constexpr uint8_t MODE_FIDO = 0x02;
static constexpr uint8_t MODE_OTP = 0x04;
static constexpr uint8_t MODE_INTERFACES[] = {MODE_OTP,
                                              MODE_CCID,
                                              MODE_OTP | MODE_CCID,
                                              MODE_FIDO,
                                              MODE_OTP | MODE_FIDO,
                                              MODE_FIDO | MODE_CCID,
                                              MODE_OTP | MODE_FIDO | MODE_CCID};
static constexpr size_t MODE_DATA_LEN = 4;  // code, challenge-response timeout, eject timeout (2)

static constexpr size_t LOCK_CODE_LEN = 16;
static constexpr uint8_t LOCK_CODE_TRIES = 3;
static constexpr const char *STORE_NS = "mgmt";
static constexpr const char *STORE_LOCK_CODE = "lock";
static constexpr const char *NVS_NS = "mgmt";
static constexpr const char *NVS_KEY_CAPS_OFF = "caps_off";
static constexpr const char *NVS_KEY_CHALRESP = "chalresp";
static constexpr const char *NVS_KEY_LOCKED = "locked";

static constexpr size_t SERIAL_LEN = 4;
static constexpr size_t MAC_LEN = 6;
// Offset of the serial number bytes in the base MAC (its last four bytes).
static constexpr size_t SERIAL_MAC_OFFSET = MAC_LEN - SERIAL_LEN;

static constexpr char DEVICE_NAME[] = "CDC Badge";
static constexpr size_t DEVICE_NAME_LEN = sizeof(DEVICE_NAME) - 1;

// The TLVs of mgmt.h, each with a one-byte tag and length.
static constexpr size_t DEVICE_INFO_MAX = (2 + 2) + (2 + SERIAL_LEN) + (2 + 2) + (2 + 1) + (2 + 3) +
                                          (2 + 2) + (2 + 1) + (2 + 1) + (2 + 1) + (2 + 2) + (2 + 2) +
                                          (2 + DEVICE_NAME_LEN);
// TLV bytes of one page and the size of the TAG_MORE_PAGES TLV among them.
static constexpr size_t PAGE_MAX = 255;
static constexpr size_t MORE_PAGES_LEN = 3;

// Applications registered at boot, before USB starts; constant afterwards.
static const scard_mgmt_app_t *s_apps[SCARD_MGMT_MAX_APPS] = {};
static size_t s_app_count = 0;

static std::atomic<uint16_t> s_hid_enabled{0};
static const scard_mgmt_host_t *s_host = nullptr;

// Stored configuration.
struct Config {
    uint16_t caps_off;  // switched-off CCID applications
    uint8_t chalresp_timeout;
    bool locked;        // a lock code is set
};
static Config s_config = {};
// Copy of Config::caps_off for readers outside the dispatcher lock.
static std::atomic<uint16_t> s_caps_off{0};

// Lock-code tries left since the applets were last locked.
static uint8_t s_lock_tries = LOCK_CODE_TRIES;
static uint32_t s_lock_epoch = 0;

/** \brief Loads the configuration. An unreadable lock flag counts as locked. */
static void load_config(void) {
    s_config = {};
    cdc::core::NvsScope nvs(NVS_NS, NVS_READONLY);
    esp_err_t err = nvs.status();
    if (nvs) {
        uint8_t locked = 0;
        err = nvs_get_u8(nvs, NVS_KEY_LOCKED, &locked);
        s_config.locked = locked != 0;
        (void)nvs_get_u16(nvs, NVS_KEY_CAPS_OFF, &s_config.caps_off);
        (void)nvs_get_u8(nvs, NVS_KEY_CHALRESP, &s_config.chalresp_timeout);
    }
    if (err != ESP_OK && err != ESP_ERR_NVS_NOT_FOUND) {
        LOG_E(TAG, "Configuration unreadable (0x%x)", (unsigned)err);
        s_config.locked = true;
    }
    s_caps_off = s_config.caps_off;
}

/** \brief Stores and takes over a configuration. Caller holds the dispatcher lock. */
static esp_err_t save_config(const Config &next) {
    cdc::core::NvsScope nvs(NVS_NS, NVS_READWRITE);
    esp_err_t err = nvs.status();
    if (err == ESP_OK) err = nvs_set_u16(nvs, NVS_KEY_CAPS_OFF, next.caps_off);
    if (err == ESP_OK) err = nvs_set_u8(nvs, NVS_KEY_CHALRESP, next.chalresp_timeout);
    if (err == ESP_OK) err = nvs_set_u8(nvs, NVS_KEY_LOCKED, next.locked ? 1 : 0);
    if (err == ESP_OK) err = nvs.commit();
    if (err != ESP_OK) {
        LOG_E(TAG, "Configuration not stored (0x%x)", (unsigned)err);
        return err;
    }
    s_config = next;
    s_caps_off = next.caps_off;
    return ESP_OK;
}

/** \brief Dispatcher filter: hides the applets of switched-off applications. */
static bool applet_allowed(const char *name) {
    for (size_t i = 0; i < s_app_count; i++) {
        if (s_apps[i]->applet && strcmp(s_apps[i]->applet, name) == 0) {
            return scard_mgmt_app_enabled(s_apps[i]->caps);
        }
    }
    return true;
}

static uint8_t *put_tlv(uint8_t *p, uint8_t tag, const uint8_t *value, uint8_t len) {
    *p++ = tag;
    *p++ = len;
    memcpy(p, value, len);
    return p + len;
}

static uint8_t *put_u16(uint8_t *p, uint8_t tag, uint16_t value) {
    const uint8_t be[2] = {(uint8_t)(value >> 8), (uint8_t)value};
    return put_tlv(p, tag, be, sizeof(be));
}

/** \brief Capabilities of the registered applications, or only of those with a CCID applet. */
static uint16_t supported_caps(bool ccid_only = false) {
    uint16_t caps = 0;
    for (size_t i = 0; i < s_app_count; i++) {
        if (s_apps[i]->applet || !ccid_only) caps |= s_apps[i]->caps;
    }
    return caps;
}

/**
 * \brief Enabled USB capabilities: registered CCID applets that are not
 *        switched off plus the HID mask. Runs under the dispatcher lock.
 */
static uint16_t usb_enabled(void) {
    uint16_t caps = s_hid_enabled.load();
    for (size_t i = 0; i < s_app_count; i++) {
        const scard_mgmt_app_t &app = *s_apps[i];
        if (app.applet && scard_applet_registered(app.applet) && scard_mgmt_app_enabled(app.caps)) {
            caps |= app.caps;
        }
    }
    return caps & supported_caps();
}

/**
 * \brief The capabilities among \p caps that the smart card interface serves,
 *        FIDO named by its applications. Sent as the NFC capabilities: hosts
 *        read those for a reader without "Yubico YubiKey" in its name.
 */
static uint16_t reader_caps(uint16_t caps) {
    uint16_t served = caps & supported_caps(true);
    if (served & SCARD_MGMT_CAP_FIDO_CCID) {
        served = (uint16_t)((served & ~SCARD_MGMT_CAP_FIDO_CCID) | FIDO_CAPS);
    }
    return served;
}

static int cmd_select(uint8_t *resp, size_t resp_max) {
    char version[sizeof("255.255.255")];
    const int n = snprintf(version, sizeof(version), "%u.%u.%u", SCARD_YK_VERSION_MAJOR,
                           SCARD_YK_VERSION_MINOR, SCARD_YK_VERSION_PATCH);
    return (int)apdu_build_response(resp, resp_max, (const uint8_t *)version, (size_t)n, SW_OK);
}

/**
 * \brief Builds one GET DEVICE INFO page from the list of all TLVs.
 *
 * A page is a length byte and whole TLVs; every page but the last ends with
 * the number of pages that follow.
 * \param out Output, 1 + PAGE_MAX bytes.
 * \return Length written, or 0 when there is no such page.
 */
static size_t build_page(const uint8_t *tlvs, size_t len, uint8_t page, uint8_t *out) {
    uint8_t current = 0;
    size_t used = 0;  // TLV bytes on the current page
    size_t kept = 0;  // TLV bytes on the wanted page
    for (size_t pos = 0; pos < len;) {
        const size_t tlv = 2u + tlvs[pos + 1];
        if (used + tlv > PAGE_MAX - MORE_PAGES_LEN) {
            current++;
            used = 0;
        }
        if (current == page) {
            memcpy(out + 1 + used, tlvs + pos, tlv);
            kept = used + tlv;
        }
        used += tlv;
        pos += tlv;
    }
    if (page > current) {
        return 0;
    }
    if (page < current) {
        const uint8_t left = (uint8_t)(current - page);
        put_tlv(out + 1 + kept, TAG_MORE_PAGES, &left, 1);
        kept += MORE_PAGES_LEN;
    }
    out[0] = (uint8_t)kept;
    return 1 + kept;
}

static int cmd_device_info(const apdu_t *a, uint8_t *resp, size_t resp_max) {
    uint8_t info[DEVICE_INFO_MAX];
    uint8_t *p = info;
    p = put_u16(p, TAG_USB_SUPPORTED, supported_caps());
    uint8_t serial[SERIAL_LEN];
    if (scard_mgmt_serial(serial)) {
        p = put_tlv(p, TAG_SERIAL, serial, SERIAL_LEN);
    }
    p = put_u16(p, TAG_USB_ENABLED, usb_enabled());
    const uint8_t form_factor = FORM_FACTOR_UNKNOWN;
    p = put_tlv(p, TAG_FORM_FACTOR, &form_factor, 1);
    const uint8_t version[3] = {SCARD_YK_VERSION_MAJOR, SCARD_YK_VERSION_MINOR,
                                SCARD_YK_VERSION_PATCH};
    p = put_tlv(p, TAG_VERSION, version, sizeof(version));
    p = put_u16(p, TAG_AUTO_EJECT_TIMEOUT, 0);
    p = put_tlv(p, TAG_CHALRESP_TIMEOUT, &s_config.chalresp_timeout, 1);
    const uint8_t flags = 0;
    p = put_tlv(p, TAG_DEVICE_FLAGS, &flags, 1);
    const uint8_t locked = s_config.locked ? 1 : 0;
    p = put_tlv(p, TAG_CONFIG_LOCK, &locked, 1);
    p = put_u16(p, TAG_NFC_SUPPORTED, reader_caps(supported_caps()));
    p = put_u16(p, TAG_NFC_ENABLED, reader_caps(usb_enabled()));
    p = put_tlv(p, TAG_NAME, (const uint8_t *)DEVICE_NAME, DEVICE_NAME_LEN);

    uint8_t page[1 + PAGE_MAX];
    const size_t len = a->p2 == 0 ? build_page(info, (size_t)(p - info), a->p1, page) : 0;
    if (len == 0) {
        return (int)apdu_sw(resp, SW_WRONG_P1P2);
    }
    return (int)apdu_build_response(resp, resp_max, page, len, SW_OK);
}

/** \brief One parsed WRITE CONFIG or SET MODE; absent fields are unset. */
struct ConfigRequest {
    bool has_caps;
    uint16_t caps;
    bool has_chalresp;
    uint8_t chalresp_timeout;
    const uint8_t *lock_code;      // current code or nullptr
    const uint8_t *new_lock_code;  // or nullptr
    bool reboot;
};

/**
 * \brief Checks the current lock code of a request.
 *
 * A try is counted before the comparison. The tries come back when the applets
 * are locked, which takes the badge PIN to undo.
 */
static uint16_t check_lock_code(const uint8_t *code) {
    if (!s_config.locked) return SW_OK;
    if (!code) return SW_LOCK_CODE_MISSING;
    const uint32_t epoch = usb_applets_lock_count();
    if (epoch != s_lock_epoch) {
        s_lock_epoch = epoch;
        s_lock_tries = LOCK_CODE_TRIES;
    }
    if (s_lock_tries == 0) return SW_LOCK_CODE_BLOCKED;

    using cdc::core::KeyStore;
    uint8_t stored[LOCK_CODE_LEN];
    size_t len = sizeof(stored);
    uint8_t type = 0;
    uint8_t pub = 0;
    size_t pub_len = 0;
    const KeyStore::Result result =
        KeyStore::instance().get(STORE_NS, STORE_LOCK_CODE, &type, &pub, &pub_len, stored, &len);
    if (result != KeyStore::Result::OK || len != sizeof(stored)) {
        LOG_E(TAG, "Lock code unreadable (%u)", (unsigned)result);
        return SW_NOT_SATISFIED;
    }
    s_lock_tries--;
    const bool match = cdc::crypto::equalConstTime(stored, code, sizeof(stored));
    cdc::crypto::wipe(stored, sizeof(stored));
    if (!match) return SW_WRONG_LOCK_CODE;
    s_lock_tries = LOCK_CODE_TRIES;
    return SW_OK;
}

/** \brief Checks, confirms, stores and applies a configuration request. */
static uint16_t change_config(const ConfigRequest &req) {
    const uint16_t lock_sw = check_lock_code(req.lock_code);
    if (lock_sw != SW_OK) return lock_sw;

    scard_mgmt_change_t change = {};
    const uint16_t enabled = usb_enabled();
    if (req.has_caps) {
        change.caps_on = req.caps & (uint16_t)~enabled;
        change.caps_off = enabled & (uint16_t)~req.caps;
        // The applet goes and comes with the module; its own switch stays.
        if ((req.caps & FIDO_CAPS) == 0) {
            change.caps_on &= (uint16_t)~SCARD_MGMT_CAP_FIDO_CCID;
            change.caps_off &= (uint16_t)~SCARD_MGMT_CAP_FIDO_CCID;
        }
        if (req.caps == 0) return SW_NOT_SATISFIED;
        for (size_t i = 0; i < s_app_count; i++) {
            const uint16_t wanted = req.caps & s_apps[i]->caps;
            if (wanted != 0 && wanted != s_apps[i]->caps) return SW_NOT_SATISFIED;
        }
    }
    Config next = s_config;
    next.caps_off = (uint16_t)((next.caps_off & ~change.caps_on) | (change.caps_off & supported_caps(true)));
    if (req.has_chalresp) next.chalresp_timeout = req.chalresp_timeout;
    if (req.new_lock_code) {
        static constexpr uint8_t kNoCode[LOCK_CODE_LEN] = {};
        next.locked = !cdc::crypto::equalConstTime(req.new_lock_code, kNoCode, LOCK_CODE_LEN);
        if (next.locked) {
            change.lock = SCARD_MGMT_LOCK_SET;
        } else if (s_config.locked) {
            change.lock = SCARD_MGMT_LOCK_CLEAR;
        }
    }
    const uint16_t changed = change.caps_on | change.caps_off;
    if (changed == 0 && change.lock == SCARD_MGMT_LOCK_UNCHANGED &&
        next.chalresp_timeout == s_config.chalresp_timeout) {
        return SW_OK;
    }
    if (!s_host || !s_host->confirm(&change)) return SW_NOT_SATISFIED;

    using cdc::core::KeyStore;
    if (change.lock == SCARD_MGMT_LOCK_SET) {
        const KeyStore::Result result = KeyStore::instance().put(STORE_NS, STORE_LOCK_CODE, 0, nullptr, 0,
                                                                 req.new_lock_code, LOCK_CODE_LEN);
        if (result == KeyStore::Result::FULL) return SW_NO_SPACE;
        if (result == KeyStore::Result::UNAVAILABLE) return SW_NOT_SATISFIED;
        if (result != KeyStore::Result::OK) return SW_STORE_FAILED;
    }
    const esp_err_t err = save_config(next);
    if (err != ESP_OK) return err == ESP_ERR_NVS_NOT_ENOUGH_SPACE ? SW_NO_SPACE : SW_STORE_FAILED;
    if (change.lock == SCARD_MGMT_LOCK_CLEAR) {
        (void)KeyStore::instance().erase(STORE_NS, STORE_LOCK_CODE);
    }
    if (changed != 0) s_host->apply(change.caps_on, change.caps_off, req.reboot);
    return SW_OK;
}

/** \brief Whether every byte of a value is zero. */
static bool all_zero(const uint8_t *value, size_t len) {
    for (size_t i = 0; i < len; i++) {
        if (value[i] != 0) return false;
    }
    return true;
}

/** \brief WRITE CONFIG: a length byte and the TLVs of yubikit DeviceConfig.get_bytes(). */
static uint16_t cmd_write_config(const apdu_t *a) {
    if (a->p1 != 0 || a->p2 != 0) return SW_WRONG_P1P2;
    if (a->lc < 1 || a->data[0] != a->lc - 1) return SW_WRONG_DATA;
    ConfigRequest req = {};
    for (size_t pos = 1; pos < a->lc;) {
        if (a->lc - pos < 2 || a->lc - pos - 2 < a->data[pos + 1]) return SW_WRONG_DATA;
        const uint8_t tag = a->data[pos];
        const uint8_t len = a->data[pos + 1];
        const uint8_t *value = a->data + pos + 2;
        pos += 2u + len;
        switch (tag) {
            case TAG_REBOOT:
                req.reboot = true;
                break;
            case TAG_UNLOCK:
                if (len != LOCK_CODE_LEN) return SW_WRONG_DATA;
                req.lock_code = value;
                break;
            case TAG_CONFIG_LOCK:
                if (len != LOCK_CODE_LEN) return SW_WRONG_DATA;
                req.new_lock_code = value;
                break;
            case TAG_USB_ENABLED:
                if (len != 2) return SW_WRONG_DATA;
                req.has_caps = true;
                req.caps = (uint16_t)(value[0] << 8 | value[1]);
                if ((req.caps & (uint16_t)~supported_caps()) != 0) return SW_WRONG_DATA;
                break;
            case TAG_CHALRESP_TIMEOUT:
                if (len != 1) return SW_WRONG_DATA;
                req.has_chalresp = true;
                req.chalresp_timeout = value[0];
                break;
            case TAG_AUTO_EJECT_TIMEOUT:
            case TAG_DEVICE_FLAGS:
                if (!all_zero(value, len)) return SW_NOT_SATISFIED;
                break;
            case TAG_NFC_ENABLED:
            case TAG_NFC_RESTRICTED:
                return SW_NOT_SATISFIED;
            default:
                return SW_WRONG_DATA;
        }
    }
    // ykman 5 does not know FIDO_CCID and drops the bit whenever it switches
    // another application off: it counts only as the one thing switched off.
    if (req.has_caps) {
        const uint16_t off = usb_enabled() & (uint16_t)~req.caps;
        if (off != SCARD_MGMT_CAP_FIDO_CCID) req.caps |= off & SCARD_MGMT_CAP_FIDO_CCID;
    }
    return change_config(req);
}

/** \brief SET MODE: switches the applications of the USB interfaces a mode names. */
static uint16_t cmd_set_mode(const apdu_t *a) {
    if (a->p1 != SLOT_DEVICE_CONFIG || a->p2 != 0) return SW_WRONG_P1P2;
    if (a->lc != MODE_DATA_LEN) return SW_WRONG_LENGTH;
    // Bit 7 of the code is touch-eject, with its timeout in the last two bytes.
    if ((a->data[0] & 0x80) != 0 || !all_zero(a->data + 2, 2)) return SW_NOT_SATISFIED;
    if (a->data[0] >= sizeof(MODE_INTERFACES)) return SW_WRONG_DATA;
    const uint8_t interfaces = MODE_INTERFACES[a->data[0]];
    ConfigRequest req = {};
    req.has_caps = true;
    if (interfaces & MODE_CCID) req.caps |= supported_caps(true) & (uint16_t)~SCARD_MGMT_CAP_OTP;
    if (interfaces & MODE_OTP) req.caps |= supported_caps() & SCARD_MGMT_CAP_OTP;
    if (interfaces & MODE_FIDO) req.caps |= supported_caps() & FIDO_CAPS;
    req.has_chalresp = true;
    req.chalresp_timeout = a->data[1];
    return change_config(req);
}

static uint16_t cmd_device_reset(const apdu_t *a) {
    if (a->p1 != 0 || a->p2 != 0) return SW_WRONG_P1P2;
    if (a->lc != 0) return SW_WRONG_LENGTH;
    if (s_config.locked) return SW_LOCK_CODE_MISSING;
    scard_mgmt_change_t change = {};
    change.device_reset = true;
    if (!s_host || !s_host->confirm(&change)) return SW_NOT_SATISFIED;

    bool ok = true;
    for (size_t i = 0; i < s_app_count; i++) {
        if (s_apps[i]->reset && !s_apps[i]->reset()) {
            LOG_E(TAG, "%s not completely reset", s_apps[i]->label);
            ok = false;
        }
    }
    ok = ok && save_config({}) == ESP_OK;
    feedback_report(FEEDBACK_SVC_USB, FEEDBACK_OP_RESET, ok ? FEEDBACK_OK : FEEDBACK_FAILED);
    if (!ok) return SW_STORE_FAILED;
    const uint16_t off = supported_caps() & (uint16_t)~usb_enabled();
    if (off != 0) s_host->apply(off, 0, false);
    return SW_OK;
}

static int process_apdu(const uint8_t *cmd, size_t cmd_len, uint8_t *resp, size_t resp_max) {
    apdu_t a;
    if (!apdu_parse(cmd, cmd_len, &a)) {
        return (int)apdu_sw(resp, SW_WRONG_LENGTH);
    }
    if (a.cla != CLA_ISO7816) {
        return (int)apdu_sw(resp, SW_CLA_NOT_SUPPORTED);
    }
    switch (a.ins) {
        case INS_SELECT:
            if (a.p1 != SELECT_BY_DF_NAME) {
                return (int)apdu_sw(resp, SW_WRONG_P1P2);
            }
            return cmd_select(resp, resp_max);
        case INS_READ_CONFIG:
            return cmd_device_info(&a, resp, resp_max);
        case INS_WRITE_CONFIG:
            return (int)apdu_sw(resp, cmd_write_config(&a));
        case INS_SET_MODE:
            return (int)apdu_sw(resp, cmd_set_mode(&a));
        case INS_DEVICE_RESET:
            return (int)apdu_sw(resp, cmd_device_reset(&a));
        default:
            return (int)apdu_sw(resp, SW_INS_NOT_SUPPORTED);
    }
}

/** \brief No credential of the applet authorizes a write, so the badge lock refuses it. */
static bool refused_while_locked(const apdu_t *a) {
    return a->ins == INS_WRITE_CONFIG || a->ins == INS_SET_MODE || a->ins == INS_DEVICE_RESET;
}

extern "C" const scard_applet_t *scard_mgmt_applet(void) {
    static const uint8_t kAid[] = {0xA0, 0x00, 0x00, 0x05, 0x27, 0x47, 0x11, 0x17};
    static const scard_applet_t applet = {
        "mgmt", kAid, sizeof(kAid), process_apdu, nullptr, refused_while_locked, FEEDBACK_SVC_USB, 0,
    };
    return &applet;
}

extern "C" bool scard_mgmt_serial(uint8_t out[4]) {
    uint8_t mac[MAC_LEN];
    if (esp_efuse_mac_get_default(mac) != ESP_OK) return false;
    memcpy(out, mac + SERIAL_MAC_OFFSET, SERIAL_LEN);
    return true;
}

extern "C" uint8_t scard_mgmt_chalresp_timeout(void) { return s_config.chalresp_timeout; }

extern "C" void scard_mgmt_set_usb_enabled(uint16_t caps, bool enabled) {
    if (enabled) {
        s_hid_enabled.fetch_or(caps);
    } else {
        s_hid_enabled.fetch_and((uint16_t)~caps);
    }
}

extern "C" void scard_mgmt_init(const scard_mgmt_host_t *host) {
    s_host = host;
    load_config();
    scard_set_filter(applet_allowed);
}

extern "C" bool scard_mgmt_register_app(const scard_mgmt_app_t *app) {
    for (size_t i = 0; i < s_app_count; i++) {
        if (s_apps[i] == app) return true;
    }
    if (!app || app->caps == 0 || s_app_count >= SCARD_MGMT_MAX_APPS) {
        LOG_E(TAG, "Application not registered");
        return false;
    }
    s_apps[s_app_count++] = app;
    return true;
}

extern "C" const scard_mgmt_app_t *scard_mgmt_app_at(size_t index) {
    return index < s_app_count ? s_apps[index] : nullptr;
}

extern "C" bool scard_mgmt_app_enabled(uint16_t cap) {
    return (s_caps_off.load() & cap) == 0;
}

extern "C" bool scard_mgmt_set_app_enabled(uint16_t cap, bool enabled) {
    struct Request {
        uint16_t cap;
        bool enabled;
        bool stored;
    } request = {cap, enabled, false};
    scard_run_exclusive(
        [](void *ctx) {
            auto *r = static_cast<Request *>(ctx);
            Config next = s_config;
            next.caps_off = (uint16_t)(r->enabled ? next.caps_off & ~r->cap : next.caps_off | r->cap);
            r->stored = save_config(next) == ESP_OK;
        },
        &request);
    return request.stored;
}
