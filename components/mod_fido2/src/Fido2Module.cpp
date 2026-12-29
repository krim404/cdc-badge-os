#include "mod_fido2/Fido2Module.h"
#include "cdc_core/Crypto.h"
#include "cdc_core/ModuleRegistry.h"
#include "cdc_core/ISshKeySource.h"
#include "cdc_core/PinManager.h"
#include "cdc_core/ServiceRegistry.h"
#include "cdc_core/UsbManager.h"
#include "cdc_core/UsbServiceManager.h"
#include "cdc_core/EventBus.h"
#include "cdc_scard/mgmt.h"
#include "cdc_scard/applet.h"
#include "cdc_log.h"
#include "mod_fido2/Fido2Ui.h"
#include "mod_fido2/FidoApplet.h"
#include "mod_fido2/fido2.h"
#include "mod_fido2/fido2_storage.h"
#include "fido2_storage_internal.h"
#include "cdc_hal/IPowerManager.h"
#include "mod_fido2/ctap2.h"
#include "mod_fido2/ctaphid.h"
#include "mod_fido2/u2f.h"
#include "usb_badge/usb_hid.h"
#include "usb_badge/usb_cdc.h"
#include "serial_cmd/ICommandRegistry.h"
#include "serial_cmd/SubCommand.h"
#include "serial_cmd/Console.h"

#include <freertos/FreeRTOS.h>
#include <freertos/queue.h>
#include <esp_attr.h>
#include <string.h>
#include <stdio.h>

static const char* TAG = "FIDO2";

namespace cdc::mod_fido2 {

/** \brief FIDO U2F HID report descriptor (CTAPHID standard). */
static const uint8_t s_fido_report_desc[] = {
    0x06, 0xD0, 0xF1,  // Usage Page (FIDO Alliance)
    0x09, 0x01,        // Usage (U2F HID Authenticator Device)
    0xA1, 0x01,        // Collection (Application)
    0x09, 0x20,        //   Usage (Input Report Data)
    0x15, 0x00,        //   Logical Minimum (0)
    0x26, 0xFF, 0x00,  //   Logical Maximum (255)
    0x75, 0x08,        //   Report Size (8)
    0x95, CTAPHID_PACKET_SIZE,  //   Report Count (64)
    0x81, 0x02,        //   Input (Data, Variable, Absolute)
    0x09, 0x21,        //   Usage (Output Report Data)
    0x15, 0x00,        //   Logical Minimum (0)
    0x26, 0xFF, 0x00,  //   Logical Maximum (255)
    0x75, 0x08,        //   Report Size (8)
    0x95, CTAPHID_PACKET_SIZE,  //   Report Count (64)
    0x91, 0x02,        //   Output (Data, Variable, Absolute)
    0xC0               // End Collection
};

/** \brief Queue for incoming HID reports. */
static constexpr size_t FIDO_QUEUE_SIZE = 8;
static QueueHandle_t s_rx_queue = nullptr;

struct FidoPacket {
    uint8_t data[CTAPHID_PACKET_SIZE];
    uint32_t generation;  // usb_cdc_mount_generation() at reception
    bool wake;            // no packet: fido2_usb_wake()
};

/** \brief HID interface instance index assigned at registration time. */
static uint8_t s_hid_instance = 0;

/** \brief USB HID callbacks for FIDO transport. */
/**
 * \brief HID GET_REPORT callback (unused for FIDO).
 * \param report_id Report id.
 * \param report_type Report type.
 * \param buffer Output buffer.
 * \param reqlen Requested length.
 * \return Always `0`.
 */
static uint16_t onFidoGetReport(uint8_t report_id, uint8_t report_type,
                                 uint8_t* buffer, uint16_t reqlen) {
    (void)report_id;
    (void)report_type;
    (void)buffer;
    (void)reqlen;
    return 0;  // FIDO doesn't use GET_REPORT
}

/**
 * \brief HID SET_REPORT callback queuing incoming CTAPHID packets.
 * \param report_id Report id.
 * \param report_type Report type.
 * \param buffer Input packet buffer.
 * \param bufsize Packet size.
 */
static void onFidoSetReport(uint8_t report_id, uint8_t report_type,
                            uint8_t const* buffer, uint16_t bufsize) {
    (void)report_id;
    (void)report_type;

    if (!s_rx_queue || !buffer || bufsize != CTAPHID_PACKET_SIZE) {
        return;
    }

    if (ctaphid_take_cancel(buffer)) {
        return;
    }

    FidoPacket pkt = {};
    memcpy(pkt.data, buffer, CTAPHID_PACKET_SIZE);
    pkt.generation = usb_cdc_mount_generation();

    // TinyUSB callbacks run in task context, not ISR
    if (xQueueSend(s_rx_queue, &pkt, 0) != pdTRUE) {
        LOG_W(TAG, "RX queue full, dropping packet");
    }
}

/**
 * \brief HID transfer-complete callback; responses are paced by the fido2 task, nothing to do here.
 * \param report Completed report payload.
 * \param len Payload length.
 */
static void onFidoReportComplete(uint8_t const* report, uint16_t len) {
    (void)report;
    (void)len;
}

/**
 * \brief Returns the singleton instance of the FIDO2 module.
 * \return Reference to the singleton `Fido2Module`.
 */
Fido2Module& Fido2Module::instance() {
    static Fido2Module inst;
    return inst;
}

// ============================================================================
// ATTEST serial commands: export the attestation public key for CA signing,
// import the resulting CA-signed certificate, and revert to self-signed.
// ============================================================================

static constexpr const char* ATTEST_CMD_MODULE = "fido2";

EXT_RAM_BSS_ATTR static char s_attestHex[U2F_MAX_ATT_CERT_SIZE * 2 + 8];
static size_t s_attestHexPos = 0;
static bool s_attestInputMode = false;

/** \brief Decodes one hex nibble, or -1 for non-hex characters. */
static int attestHexNibble(char c) {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

/** \brief Leaves the hex paste mode and drops the collected hex. */
static void attestEndInput() {
    s_attestInputMode = false;
    s_attestHexPos = 0;
    cdc::serial::getCommandRegistry().setLineInterceptor(nullptr);
}

/** \brief Decodes the accumulated hex paste into DER and imports it. */
static void attestFinishImport() {
    using cdc::serial::Console;
    s_attestInputMode = false;
    cdc::serial::getCommandRegistry().setLineInterceptor(nullptr);

    EXT_RAM_BSS_ATTR static uint8_t der[U2F_MAX_ATT_CERT_SIZE];
    size_t der_len = 0;
    int hi = -1;
    for (size_t i = 0; i < s_attestHexPos; ++i) {
        int v = attestHexNibble(s_attestHex[i]);
        if (v < 0) continue;  // skip whitespace / newlines
        if (hi < 0) {
            hi = v;
        } else {
            if (der_len >= sizeof(der)) {
                Console::printf("ERROR: certificate too large\r\n");
                return;
            }
            der[der_len++] = static_cast<uint8_t>((hi << 4) | v);
            hi = -1;
        }
    }
    if (hi >= 0) {
        Console::printf("ERROR: odd number of hex digits\r\n");
        return;
    }
    if (der_len == 0) {
        Console::printf("ERROR: no certificate data\r\n");
        return;
    }
    Console::printf(u2f_import_attestation_cert(der, der_len)
                        ? "OK: attestation certificate imported\r\n"
                        : "ERROR: invalid certificate or key mismatch\r\n");
}

/**
 * \brief Line interceptor accumulating the hex DER paste for ATTEST IMPORT.
 * \param line Pasted line, or nullptr when the registry ends the paste.
 */
static bool attestLineInterceptor(const char* line) {
    if (!line) {
        attestEndInput();
        return true;
    }
    if (!s_attestInputMode) return false;
    if (strcmp(line, "---") == 0) {
        attestFinishImport();
        return true;
    }
    if (strcmp(line, "ABORT") == 0) {
        attestEndInput();
        cdc::serial::Console::printf("Aborted\r\n");
        return true;
    }
    const size_t len = strlen(line);
    if (len > sizeof(s_attestHex) - s_attestHexPos) {
        attestEndInput();
        cdc::serial::Console::printf("ERROR: certificate too large\r\n");
        return true;
    }
    memcpy(s_attestHex + s_attestHexPos, line, len);
    s_attestHexPos += len;
    return true;
}

/** \brief Serial command: print the attestation public key as hex. */
static void cmd_attest_export(const char* args) {
    (void)args;
    uint8_t pub[65];
    if (!u2f_get_attestation_pubkey(pub)) {
        cdc::serial::Console::printf("ERROR: attestation key unavailable\r\n");
        return;
    }
    char hex[131];
    for (size_t i = 0; i < 65; ++i) snprintf(hex + i * 2, 3, "%02X", pub[i]);
    cdc::serial::Console::printf("OK: attestation public key (P-256, uncompressed)\r\n");
    cdc::serial::Console::printf("%s\r\n", hex);
}

/** \brief Serial command: begin a hex DER paste of a CA-signed certificate. */
static void cmd_attest_import(const char* args) {
    (void)args;
    s_attestHexPos = 0;
    s_attestInputMode = true;
    cdc::serial::getCommandRegistry().setLineInterceptor(attestLineInterceptor);
    cdc::serial::Console::printf(
        "Paste the CA-signed certificate as hex (DER), end with '---' on a new "
        "line (or 'ABORT'):\r\n");
}

/** \brief Serial command: drop the imported cert, revert to self-signed. */
static void cmd_attest_clear(const char* args) {
    (void)args;
    cdc::serial::Console::printf(u2f_clear_attestation_cert()
                                     ? "OK: reverted to self-signed attestation\r\n"
                                     : "ERROR\r\n");
}

/** \brief Serial command: show, replace or remove the RP IDs that may receive an enterprise attestation. */
static void cmd_attest_rpids(const char* args) {
    using cdc::serial::Console;
    char list[U2F_EP_RP_LIST_SIZE];
    if (!args || args[0] == '\0') {
        Console::printf("OK: %s\r\n", u2f_get_ep_rp_list(list) ? list : "none");
        return;
    }
    // One space between the RP IDs.
    size_t len = 0;
    for (const char* c = args; *c; ++c) {
        if (*c == ' ' && (len == 0 || list[len - 1] == ' ')) continue;
        if (len + 1 >= sizeof(list)) {
            Console::printf("ERROR: list too long\r\n");
            return;
        }
        list[len++] = *c;
    }
    if (len > 0 && list[len - 1] == ' ') len--;
    list[len] = '\0';
    if (strcmp(list, "NONE") == 0) list[0] = '\0';
    Console::printf(u2f_set_ep_rp_list(list) ? "OK: stored, enterprise attestation is off\r\n" : "ERROR\r\n");
}

static const cdc::serial::SubCommand kAttestSubs[] = {
    {"EXPORT", "", "Print the attestation public key (hex) for CA signing", cmd_attest_export},
    {"IMPORT", "", "Import a CA-signed attestation certificate (hex DER paste)", cmd_attest_import},
    {"CLEAR",  "", "Remove the imported certificate (revert to self-signed)",  cmd_attest_clear},
    {"RPID", "[<rp-id> ...|NONE]", "Show, replace or remove the RP IDs that may get an enterprise attestation",
     cmd_attest_rpids},
    {nullptr, nullptr, nullptr, nullptr},
};

static void cmd_attest(const char* args) {
    cdc::serial::dispatchSubCommand("ATTEST", args, kAttestSubs);
}

/** \brief Registers the ATTEST serial command group. */
static void registerAttestCommands() {
    cdc::serial::getCommandRegistry().registerCommand(
        {"ATTEST", "Attestation: EXPORT/IMPORT/CLEAR/RPID", cmd_attest,
         ATTEST_CMD_MODULE, true, kAttestSubs});
}

/**
 * \brief Initializes FIDO2 module resources and slot mapping.
 * \return `true` if initialization succeeded.
 */
bool Fido2Module::init() {
    LOG_I(TAG, "Initializing FIDO2 module");

    // Create RX queue
    if (!s_rx_queue) {
        s_rx_queue = xQueueCreate(FIDO_QUEUE_SIZE, sizeof(FidoPacket));
        if (!s_rx_queue) {
            LOG_E(TAG, "Failed to create RX queue");
            return false;
        }
    }

    fido2_ui_init();
    core::ModuleRegistry::instance().registerModule(this);
    // The module as a whole, and its applet on the smart card interface.
    static const scard_mgmt_app_t kApp = {nullptr, "FIDO2, U2F", "mod_fido2",
                                          SCARD_MGMT_CAP_FIDO2 | SCARD_MGMT_CAP_U2F, fido2_factory_reset};
    static const scard_mgmt_app_t kCardApp = {fido_applet()->name, "FIDO smart card", "mod_fido2",
                                              SCARD_MGMT_CAP_FIDO_CCID, nullptr};
    scard_mgmt_register_app(&kApp);
    scard_mgmt_register_app(&kCardApp);
    core::UsbServiceManager::instance().registerModuleService("fido2", "mod_fido2.title",
                                                              getName(), {1, 1});

    if (slotRange_.hasEcc && slotRange_.hasRmem) {
        uint16_t eccCount = static_cast<uint16_t>(slotRange_.eccEnd - slotRange_.eccStart + 1);
        uint16_t rmemCount = static_cast<uint16_t>(slotRange_.rmemEnd - slotRange_.rmemStart + 1);
        if (rmemCount < eccCount) {
            core::ModuleRegistry::instance().reportModuleError(
                getName(), "FIDO2 R-MEM range smaller than ECC range");
            state_ = core::ServiceState::ERROR;
            return false;
        }
        fido2_storage_set_slot_range(slotRange_.eccStart, slotRange_.eccEnd,
                                     slotRange_.rmemStart, slotRange_.rmemEnd, slotRange_.moduleId);
        core::ModuleRegistry::instance().clearModuleErrorByName(getName());
    } else {
        core::ModuleRegistry::instance().reportModuleError(getName(), "FIDO2 slot range missing");
        state_ = core::ServiceState::ERROR;
        return false;
    }

    state_ = core::ServiceState::INITIALIZED;
    return true;
}

/// Keys and credProtect levels of the SSH key source cache (Fido2SshKeys).
EXT_RAM_BSS_ATTR static core::SshKey s_sshCache[FIDO2_MAX_CREDENTIALS];
EXT_RAM_BSS_ATTR static uint8_t s_sshCredProtect[FIDO2_MAX_CREDENTIALS];

/**
 * \brief The ssh: resident credentials for plugin SSH logins (host_key_* API).
 *
 * Signs like a getAssertion with the credential in the allowList: authData
 * (rpIdHash, flags, counter) || clientDataHash with clientDataHash = SHA-256
 * of the SSH message, which is the sk signature OpenSSH checks. The counter
 * is incremented and stored first, as for an assertion with user presence.
 */
class Fido2SshKeys : public core::ISshKeySource {
public:
    bool sshKeys(core::SshKey* out, size_t cap, size_t& count) override {
        count = 0;
        const uint32_t generation = fido2_storage_generation();
        if (!cacheValid_ || generation != cacheGeneration_) {
            cacheCount_ = 0;
            for (uint8_t slot = 0; slot < FIDO2_MAX_CREDENTIALS; ++slot) {
                fido2_credential_info_t info = {};
                if (describe(slot, s_sshCache[cacheCount_], info)) {
                    s_sshCredProtect[cacheCount_++] = info.cred_protect;
                }
            }
            cacheGeneration_ = generation;
            cacheValid_ = true;
        }
        const bool alwaysUv = fido2_storage_get_always_uv();
        const bool blocked = core::PinManager::instance().isBadgeBlocked();
        for (size_t i = 0; i < cacheCount_ && count < cap; ++i) {
            out[count] = s_sshCache[i];
            out[count].pinRequired = s_sshCredProtect[i] >= FIDO2_CRED_PROTECT_UV_REQUIRED || alwaysUv;
            out[count].pinBlocked = blocked;
            ++count;
        }
        return true;
    }

    bool usbRequestPending() override {
        return fido2_ui_request_pending();
    }

    core::SshSignStatus sshSign(const core::SshKey& key, const char* pin, const uint8_t* msg,
                                size_t len, core::SshSignature& out, uint8_t& retriesLeft) override {
        using core::SshSignStatus;
        out = {};
        core::SshKey current;
        fido2_credential_info_t info = {};
        if (!msg || len == 0 || !describe(key.handle, current, info) || current.algo != key.algo ||
            current.pubLen != key.pubLen || memcmp(current.pub, key.pub, key.pubLen) != 0 ||
            strcmp(current.application, key.application) != 0) {
            return SshSignStatus::FAILED;
        }
        bool uv = false;
        if (pin) {
            auto& pins = core::PinManager::instance();
            if (pins.isBadgeBlocked()) return SshSignStatus::PIN_BLOCKED;
            if (!pins.verifyBadgePin(pin, core::PinManager::PinInput::KEYPAD)) {
                retriesLeft = pins.getBadgeRetries();
                return pins.isBadgeBlocked() ? SshSignStatus::PIN_BLOCKED : SshSignStatus::WRONG_PIN;
            }
            uv = true;
        } else if (current.pinRequired) {
            return SshSignStatus::FAILED;
        }
        return assertion(key.handle, info, msg, len, uv, out) ? SshSignStatus::OK : SshSignStatus::FAILED;
    }

private:
    static constexpr char kSshPrefix[] = "ssh:";
    static constexpr uint8_t kFlagUp = 0x01;
    static constexpr uint8_t kFlagUv = 0x04;
    static constexpr size_t kHashLen = 32;
    static constexpr size_t kAuthDataLen = kHashLen + 1 + 4;

    /// The keys of the last listing, valid while fido2_storage_generation() is unchanged.
    bool cacheValid_ = false;
    uint32_t cacheGeneration_ = 0;
    size_t cacheCount_ = 0;

    /// The SSH key of a resident ssh: credential in `slot`.
    static bool describe(uint8_t slot, core::SshKey& key, fido2_credential_info_t& info) {
        uint8_t pub[64];
        if (!fido2_storage_get_credential(slot, &info) || !info.resident_key ||
            strncmp(info.rp_id, kSshPrefix, sizeof(kSshPrefix) - 1) != 0 ||
            !fido2_storage_get_pubkey(slot, pub)) {
            return false;
        }
        key = {};
        if (info.curve == CDC_CURVE_ED25519) {
            key.algo = core::SshKeyAlgo::SK_ED25519;
            key.pubLen = 32;
            memcpy(key.pub, pub, 32);
        } else {
            key.algo = core::SshKeyAlgo::SK_P256;
            key.pubLen = 65;
            key.pub[0] = 0x04;
            memcpy(key.pub + 1, pub, 64);
        }
        strlcpy(key.application, info.rp_id, sizeof(key.application));
        key.handle = slot;
        key.pinRequired = info.cred_protect >= FIDO2_CRED_PROTECT_UV_REQUIRED || fido2_storage_get_always_uv();
        return true;
    }

    static bool assertion(uint8_t slot, const fido2_credential_info_t& info, const uint8_t* msg,
                          size_t len, bool uv, core::SshSignature& out) {
        uint8_t data[kAuthDataLen + kHashLen];
        if (!cdc::crypto::sha256(msg, len, data + kAuthDataLen)) return false;
        const uint32_t counter = fido2_storage_increment_sign_count(slot);
        if (counter == 0) return false;
        const uint8_t flags = kFlagUp | (uv ? kFlagUv : 0);
        memcpy(data, info.rp_id_hash, kHashLen);
        data[kHashLen] = flags;
        data[kHashLen + 1] = static_cast<uint8_t>(counter >> 24);
        data[kHashLen + 2] = static_cast<uint8_t>(counter >> 16);
        data[kHashLen + 3] = static_cast<uint8_t>(counter >> 8);
        data[kHashLen + 4] = static_cast<uint8_t>(counter);
        if (!fido2_storage_sign_raw(slot, data, sizeof(data), out.sig)) return false;
        out.flags = flags;
        out.counter = counter;
        return true;
    }
};

static Fido2SshKeys s_sshKeys;

/**
 * \brief Starts FIDO2 module, USB HID interface, core stack, the FIDO applet, ATTEST commands
 *        and the SSH key source.
 * \return `true` if start sequence succeeded.
 */
bool Fido2Module::start() {
    if (state_ != core::ServiceState::INITIALIZED &&
        state_ != core::ServiceState::STOPPED) {
        return false;
    }

    core::UsbInterfaceSpec spec;
    spec.cls = core::UsbInterfaceClass::Hid;
    spec.name = "FIDO2";
    spec.reportDesc = s_fido_report_desc;
    spec.reportDescLen = sizeof(s_fido_report_desc);
    spec.protocol = 0;  // HID_ITF_PROTOCOL_NONE
    spec.hasOut = true;
    spec.epInSize = CTAPHID_PACKET_SIZE;
    spec.epOutSize = CTAPHID_PACKET_SIZE;
    spec.callbacks.onGetReport = onFidoGetReport;
    spec.callbacks.onSetReport = onFidoSetReport;
    spec.callbacks.onReportComplete = onFidoReportComplete;

    if (!core::UsbManager::instance().registerInterface(core::UsbHidInterface::Fido, getName(), spec)) {
        LOG_W(TAG, "Failed to register FIDO HID interface");
        return false;
    }

    // FIDO is the first HID interface registered, so instance = 0
    s_hid_instance = 0;

    fido2_set_user_presence_callback(fido2_ui_user_presence_callback);
    if (!fido2_is_initialized()) {
        if (!fido2_init()) {
            core::ModuleRegistry::instance().reportModuleError(getName(), "FIDO2 init failed");
            core::UsbManager::instance().unregisterInterface(core::UsbHidInterface::Fido, getName());
            state_ = core::ServiceState::ERROR;
            return false;
        }
    }
    fido2_transport_enable(true);
    if (!scard_register_applet(fido_applet(), false)) {
        LOG_W(TAG, "FIDO applet registration failed");
    }
    scard_mgmt_set_usb_enabled(SCARD_MGMT_CAP_FIDO2 | SCARD_MGMT_CAP_U2F, true);

    static bool sleepHandlerRegistered = false;
    if (!sleepHandlerRegistered) {
        auto& bus = core::EventBus::instance();
        bus.subscribe([](const core::Event&) {
            if (fido2_ui_abort_prompt()) {
                LOG_I(TAG, "Aborted active FIDO2 prompt before sleep");
            }
        }, core::EventBus::eventMask(core::EventType::SYSTEM_SLEEP_INCOMING));
        bus.subscribe([](const core::Event&) { fido2_note_usb_connect(); },
                      core::EventBus::eventMask(core::EventType::POWER_USB_CONNECTED));
        // POWER_USB_DISCONNECTED also follows a host deconfiguration; only lost
        // input power counts as a cable change.
        bus.subscribe([](const core::Event&) {
            auto* power = hal::getPowerManagerInstance();
            if (power && !power->isUsbConnected()) fido2_note_usb_power_lost();
        }, core::EventBus::eventMask(core::EventType::POWER_USB_DISCONNECTED));
        sleepHandlerRegistered = true;
    }
    registerAttestCommands();
    core::ServiceRegistry::instance().provide<core::ISshKeySource>(core::ServiceType::SSH_KEY_FIDO2,
                                                                   &s_sshKeys);

    state_ = core::ServiceState::STARTED;
    return true;
}

/**
 * \brief Stops FIDO2 module and unregisters USB interface, shell commands and
 *        the SSH key source.
 *
 * Denies an open prompt; the processing task then drops every channel,
 * queued packet, pending response and per-host CTAP2 state and sleeps until
 * the next start().
 */
void Fido2Module::stop() {
    core::ServiceRegistry::instance().withdraw<core::ISshKeySource>(core::ServiceType::SSH_KEY_FIDO2,
                                                                    &s_sshKeys);
    cdc::serial::getCommandRegistry().unregisterModule(ATTEST_CMD_MODULE);
    scard_unregister_applet(fido_applet()->name);
    fido2_transport_enable(false);
    fido2_ui_abort_prompt();
    scard_mgmt_set_usb_enabled(SCARD_MGMT_CAP_FIDO2 | SCARD_MGMT_CAP_U2F, false);
    core::UsbManager::instance().unregisterInterface(core::UsbHidInterface::Fido, getName());
    state_ = core::ServiceState::STOPPED;
}

/**
 * \brief Stops the FIDO applet and CTAPHID processing and waits for the
 *        request in progress.
 */
void Fido2Module::quiesce() {
    scard_unregister_applet(fido_applet()->name);
    if (!fido2_transport_quiesce()) {
        LOG_W(TAG, "FIDO2 request still running");
    }
}

/**
 * \brief Revokes the pinUvAuthToken when the badge locks.
 */
void Fido2Module::onLock() {
    ctap2_revoke_token();
}

/**
 * \brief Serves user-presence requests of the fido2 task on the main task.
 * \param nowMs Current time in milliseconds.
 */
void Fido2Module::onTick(uint32_t nowMs) {
    fido2_ui_tick(nowMs);
}

/**
 * \brief Stores slot range assignment.
 * \param range Slot assignment from registry.
 */
void Fido2Module::setSlotRange(const core::IModule::SlotRange& range) {
    slotRange_ = range;
}

/**
 * \brief Declares slot requirements for FIDO2 module.
 * \return Slot-request descriptor.
 */
core::IModule::SlotRequest Fido2Module::getSlotRequest() const {
    core::IModule::SlotRequest req = {};
    req.mapName = getName();
    req.minEccSlots = 1;
    req.minRmemSlots = 1;
    return req;
}

/**
 * \brief Provides main-menu entry for FIDO2 credential list.
 * \param items Output menu item array.
 * \param maxItems Maximum writable entries.
 * \return Number of populated menu items.
 */
uint8_t Fido2Module::getMenuItems(core::ModuleMenuItem* items, uint8_t maxItems) {
    if (!items || maxItems == 0) return 0;

    items[0] = {fido2_ui_get_label(), 50, []() -> ui::IView* {
        return fido2_ui_get_list_view();
    }, nullptr, getName(), core::MenuLocation::MAIN_MENU, nullptr, "tool.fido2"};

    return 1;
}

/**
 * \brief Reports whether USB HID endpoint is ready for transmission.
 * \return `true` if endpoint is ready, otherwise `false`.
 */
bool fido2_usb_ready() {
    return usb_hid_instance_ready(s_hid_instance);
}

/**
 * \brief Waits for one queued CTAPHID packet.
 * \param buffer Output packet buffer of `CTAPHID_PACKET_SIZE` bytes.
 * \param generation Output USB configuration the packet arrived in.
 * \param wait_ms Longest wait in milliseconds.
 * \return `true` when a packet was received.
 */
bool fido2_usb_receive(uint8_t* buffer, uint32_t* generation, uint32_t wait_ms) {
    if (!s_rx_queue || !buffer || !generation) return false;

    FidoPacket pkt;
    if (xQueueReceive(s_rx_queue, &pkt, pdMS_TO_TICKS(wait_ms)) != pdTRUE || pkt.wake) {
        return false;
    }
    memcpy(buffer, pkt.data, CTAPHID_PACKET_SIZE);
    *generation = pkt.generation;
    return true;
}

/**
 * \brief Ends a wait in fido2_usb_receive(). A full queue keeps the task awake anyway.
 */
void fido2_usb_wake() {
    FidoPacket pkt = {};
    pkt.wake = true;
    if (s_rx_queue) xQueueSend(s_rx_queue, &pkt, 0);
}

/**
 * \brief Drops every queued CTAPHID packet.
 */
void fido2_usb_drain() {
    if (s_rx_queue) xQueueReset(s_rx_queue);
}

/**
 * \brief Returns the current USB configuration count.
 * \return usb_cdc_mount_generation().
 */
uint32_t fido2_usb_generation() {
    return usb_cdc_mount_generation();
}

/**
 * \brief Sends one CTAPHID packet over USB HID.
 * \param buffer Packet data buffer.
 * \return `true` if report submission succeeded; `false` without sending while
 *         fido2_transport_valid() is false.
 */
bool fido2_usb_write(const uint8_t* buffer) {
    if (!buffer || !fido2_transport_valid()) return false;
    return usb_hid_send_report(s_hid_instance, 0, buffer, CTAPHID_PACKET_SIZE);
}

} // namespace cdc::mod_fido2

/**
 * \brief Registers FIDO2 module initializer.
 */
extern "C" void mod_fido2_register() {
    cdc::core::ModuleRegistry::instance().registerInitializer([]() {
        auto& module = cdc::mod_fido2::Fido2Module::instance();
        module.init();
    });
}
