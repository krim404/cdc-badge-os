/**
 * \brief Read-only Yubico management applet (see cdc_scard/mgmt.h).
 *
 * Protocol reference: yubikit management.py (ManagementSession,
 * DeviceInfo.parse_tlvs). The applet holds no state of its own besides the
 * HID capability mask and never changes badge state.
 */

#include "cdc_scard/mgmt.h"
#include "cdc_scard/apdu.h"
#include <esp_mac.h>
#include <atomic>
#include <stdio.h>
#include <string.h>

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
static constexpr uint8_t TAG_CONFIG_LOCK = 0x0A;

static constexpr uint8_t FORM_FACTOR_UNKNOWN = 0x00;
static constexpr uint8_t CONFIG_UNLOCKED = 0x00;

static constexpr uint16_t SW_OK = 0x9000;
static constexpr uint16_t SW_WRONG_LENGTH = 0x6700;
static constexpr uint16_t SW_NOT_SATISFIED = 0x6985;
static constexpr uint16_t SW_WRONG_P1P2 = 0x6A86;
static constexpr uint16_t SW_INS_NOT_SUPPORTED = 0x6D00;
static constexpr uint16_t SW_CLA_NOT_SUPPORTED = 0x6E00;

// Capabilities the firmware offers over USB: PIV, OATH and OpenPGP over CCID,
// FIDO2 and U2F over the FIDO HID interface. The OTP HID challenge-response
// module is not Yubico OTP and is not announced.
static constexpr uint16_t USB_SUPPORTED =
    SCARD_MGMT_CAP_U2F | SCARD_MGMT_CAP_OPENPGP |
    SCARD_MGMT_CAP_PIV | SCARD_MGMT_CAP_OATH | SCARD_MGMT_CAP_FIDO2;

// CCID applets by registered name, with the capability each one serves.
static constexpr struct {
    const char *name;
    uint16_t cap;
} CCID_APPLETS[] = {
    {"piv", SCARD_MGMT_CAP_PIV},
    {"oath", SCARD_MGMT_CAP_OATH},
    {"openpgp", SCARD_MGMT_CAP_OPENPGP},
};

static constexpr size_t SERIAL_LEN = 4;
static constexpr size_t MAC_LEN = 6;
// Offset of the serial number bytes in the base MAC (its last four bytes).
static constexpr size_t SERIAL_MAC_OFFSET = MAC_LEN - SERIAL_LEN;

// Length byte plus the TLVs of mgmt.h, each with a one-byte tag and length.
static constexpr size_t DEVICE_INFO_MAX = 1 + (2 + 2) + (2 + SERIAL_LEN) + (2 + 2) +
                                          (2 + 1) + (2 + 3) + (2 + 1);

static std::atomic<uint16_t> s_hid_enabled{0};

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

/**
 * \brief Enabled USB capabilities: registered CCID applets plus the HID mask.
 *        Runs under the dispatcher lock.
 */
static uint16_t usb_enabled(void) {
    uint16_t caps = s_hid_enabled.load();
    for (const auto &applet : CCID_APPLETS) {
        if (scard_applet_registered(applet.name)) {
            caps |= applet.cap;
        }
    }
    return caps & USB_SUPPORTED;
}

static int cmd_select(uint8_t *resp, size_t resp_max) {
    char version[sizeof("255.255.255")];
    const int n = snprintf(version, sizeof(version), "%u.%u.%u", SCARD_YK_VERSION_MAJOR,
                           SCARD_YK_VERSION_MINOR, SCARD_YK_VERSION_PATCH);
    return (int)apdu_build_response(resp, resp_max, (const uint8_t *)version, (size_t)n, SW_OK);
}

static int cmd_device_info(const apdu_t *a, uint8_t *resp, size_t resp_max) {
    if (a->p1 != 0 || a->p2 != 0) {
        return (int)apdu_sw(resp, SW_WRONG_P1P2);
    }
    uint8_t info[DEVICE_INFO_MAX];
    uint8_t *p = info + 1;
    p = put_u16(p, TAG_USB_SUPPORTED, USB_SUPPORTED);
    uint8_t mac[MAC_LEN];
    if (esp_efuse_mac_get_default(mac) == ESP_OK) {
        p = put_tlv(p, TAG_SERIAL, mac + SERIAL_MAC_OFFSET, SERIAL_LEN);
    }
    p = put_u16(p, TAG_USB_ENABLED, usb_enabled());
    const uint8_t form_factor = FORM_FACTOR_UNKNOWN;
    p = put_tlv(p, TAG_FORM_FACTOR, &form_factor, 1);
    const uint8_t version[3] = {SCARD_YK_VERSION_MAJOR, SCARD_YK_VERSION_MINOR,
                                SCARD_YK_VERSION_PATCH};
    p = put_tlv(p, TAG_VERSION, version, sizeof(version));
    const uint8_t lock = CONFIG_UNLOCKED;
    p = put_tlv(p, TAG_CONFIG_LOCK, &lock, 1);
    const size_t len = (size_t)(p - info);
    info[0] = (uint8_t)(len - 1);
    return (int)apdu_build_response(resp, resp_max, info, len, SW_OK);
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
        case INS_SET_MODE:
        case INS_WRITE_CONFIG:
        case INS_DEVICE_RESET:
            return (int)apdu_sw(resp, SW_NOT_SATISFIED);
        default:
            return (int)apdu_sw(resp, SW_INS_NOT_SUPPORTED);
    }
}

extern "C" const scard_applet_t *scard_mgmt_applet(void) {
    static const uint8_t kAid[] = {0xA0, 0x00, 0x00, 0x05, 0x27, 0x47, 0x11, 0x17};
    static const scard_applet_t applet = {
        "mgmt", kAid, sizeof(kAid), process_apdu, nullptr, nullptr, FEEDBACK_SVC_USB,
    };
    return &applet;
}

extern "C" void scard_mgmt_set_usb_enabled(uint16_t caps, bool enabled) {
    if (enabled) {
        s_hid_enabled.fetch_or(caps);
    } else {
        s_hid_enabled.fetch_and((uint16_t)~caps);
    }
}
