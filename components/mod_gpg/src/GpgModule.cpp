#include "mod_gpg/GpgModule.h"
#include "mod_gpg/GpgStorage.h"
#include "mod_gpg/GpgRecvStore.h"
#include "mod_gpg/GpgSelfCertStore.h"
#include "mod_gpg/GpgKeyPayload.h"
#include "mod_gpg/GpgCertPayload.h"
#include "openpgp/fingerprint.h"
#include "openpgp/xsig.h"
#include "cdc_msg/MessageTransfer.h"
#include "cdc_core/Rsa.h"
#include "cdc_core/KeyFingerprint.h"
#include "cdc_core/Raii.h"
#include "cdc_core/ModuleRegistry.h"
#include "cdc_core/ServiceRegistry.h"
#include "cdc_core/UsbManager.h"
#include "cdc_core/feedback_report.h"
#include "cdc_ui/I18n.h"
#include "cdc_scard/ccid.h"
#include "cdc_scard/applet.h"
#include "cdc_scard/mgmt.h"
#include "cdc_scard/scard_usb.h"
#include "mod_gpg/openpgp/openpgp.h"
#include "mod_gpg/openpgp/uif.h"
#include "cdc_ui/ViewStack.h"
#include "cdc_views/ListView.h"
#include "cdc_views/T9InputView.h"
#include "cdc_views/InfoView.h"
#include "cdc_views/QRCodeView.h"
#include "cdc_views/ConfirmView.h"
#include "cdc_views/ToastView.h"
#include "cdc_views/TouchPrompt.h"
#include "cdc_os_ui/views/PinChangeView.h"
#include "cdc_core/PinManager.h"
#include "cdc_core/pin_storage_c.h"
#include "cdc_core/TropicSlotMap.h"
#include "cdc_core/Cp437.h"
#include "cdc_core/StringUtils.h"
#include "cdc_hal/IRtc.h"
#include "serial_cmd/ICommandRegistry.h"
#include "serial_cmd/SerialCmd.h"
#include "serial_cmd/SubCommand.h"
#include "serial_cmd/Console.h"
#include "serial_cmd/SerialCmd.h"
#include "mod_gpg/gpg.h"
#include "cdc_log.h"
#include "esp_timer.h"
#include "esp_random.h"
#include "esp_attr.h"
#include <algorithm>
#include <new>
#include <cstring>
#include <cstdio>
#include <cctype>
#include <string>
#include <strings.h>

static const char* TAG = "GPG";

namespace cdc::mod_gpg {

constexpr ui::I18nEntry kStrings[] = {
    {"mod_gpg.title",            "GPG"},
    {"mod_gpg.generate",         "Generate Keys"},
    {"mod_gpg.export",           "Export Public"},
    {"mod_gpg.reset",            "Reset"},
    {"mod_gpg.settings",         "Settings"},
    {"mod_gpg.user_pin",         "User PIN"},
    {"mod_gpg.admin_pin",        "Admin PIN"},
    {"mod_gpg.pin_kdf",          "KDF active: change the PIN on the computer"},
    {"mod_gpg.pin_locked",       "Locked"},
    {"mod_gpg.slot_error",       "Slot map error"},
    {"mod_gpg.name",             "Name"},
    {"mod_gpg.email",            "Email (optional)"},
    {"mod_gpg.curve",            "Curve"},
    {"mod_gpg.curve_ed25519",    "Ed25519"},
    {"mod_gpg.curve_p256",       "P-256"},
    {"mod_gpg.no_key",           "No key configured"},
    {"mod_gpg.confirm_reset",    "Reset all GPG keys?"},
    {"mod_gpg.export_title",     "GPG Public Key"},
    {"mod_gpg.send",             "Send Key"},
    {"mod_gpg.received",         "Received Keys"},
    {"mod_gpg.send_no_uid",      "This key has no user ID and cannot be sent. Set the cardholder name (gpg --card-edit, name) or generate a key with a name on the badge."},
    {"mod_gpg.key_received",     "OpenPGP key"},
    {"mod_gpg.recv_none",        "No received keys"},
    {"mod_gpg.recv_title",       "Received Keys"},
    {"mod_gpg.recv_details",     "Key Details"},
    {"mod_gpg.recv_sign",        "Cross-Sign"},
    {"mod_gpg.recv_export",      "Export"},
    {"mod_gpg.recv_forward",     "Forward"},
    {"mod_gpg.recv_qr",          "Show QR"},
    {"mod_gpg.recv_confirm_sign","Same fingerprint under GPG > Status on the owner's badge?"},
    {"mod_gpg.clock_unset",      "Clock not set or before key creation"},
    {"mod_gpg.xs_no_key",        "No signature key on the badge"},
    {"mod_gpg.xs_mismatch",      "RSA key does not match its fingerprint"},
    {"mod_gpg.xs_memory",        "Out of memory, not signed"},
    {"mod_gpg.xs_key_failed",    "The signature key did not sign"},
    {"mod_gpg.xs_not_stored",    "Signature not stored"},
    {"mod_gpg.xs_unsupported",   "P-384 key cannot sign here"},
    {"mod_gpg.key_unsupported",  "Keys with RSA signatures, P-384 or X25519 leave the badge only through gpg on the computer."},
    {"mod_gpg.uid_invalid",      "Name empty, too long or not printable"},
    {"mod_gpg.recv_confirm_del", "Delete this key?"},
    {"mod_gpg.recv_signed",      "Signed"},
    {"mod_gpg.recv_unsigned",    "Unsigned"},
    {"mod_gpg.recv_export_title","Key Export"},
    {"mod_gpg.recv_send_sig",    "Send Signature"},
    {"mod_gpg.toast_sign_fail",  "Sign failed"},
    {"mod_gpg.cert_received",    "Key certification"},
    {"mod_gpg.mycerts",          "My Certifications"},
    {"mod_gpg.mycerts_none",     "No certifications"},
    {"mod_gpg.mycerts_details",  "Certification"},
    {"mod_gpg.unverified_tag",   "unverified"},
    {"mod_gpg.unverified_nameless","no name"},
    {"mod_gpg.unverified_claim", "RSA, name not verified"},
    {"mod_gpg.unverified_no_name","RSA, no name stated"},
    {"mod_gpg.mycerts_confirm_del","Delete this certification?"},
    {"mod_gpg.user_id",          "User-ID"},
    {"mod_gpg.fp",               "FP"},
    {"mod_gpg.created",          "Created"},
    {"mod_gpg.sign_count",       "Sign Count"},
    {"mod_gpg.received_at",      "Rcvd"},
    {"mod_gpg.touch_sign",       "Sign with the OpenPGP key?"},
    {"mod_gpg.touch_decrypt",    "Decrypt with the OpenPGP key?"},
    {"mod_gpg.touch_auth",       "Authenticate with the OpenPGP key?"},
    {"mod_gpg.touch_attest",     "Certify that the OpenPGP key was made on this badge?"},
    {"mod_gpg.touch_lower",      "Ask less often before using the OpenPGP %s key?"},
    {"mod_gpg.confirm_export",   "Sign and export the OpenPGP public key?"},
    {"mod_gpg.touch_policy",     "Touch policy"},
    {"mod_gpg.role_sig",         "Sign"},
    {"mod_gpg.role_dec",         "Decrypt"},
    {"mod_gpg.role_aut",         "Auth"},
    {"mod_gpg.role_att",         "Attest"},
    {"mod_gpg.uif_off",          "Off"},
    {"mod_gpg.uif_on",           "On"},
    {"mod_gpg.uif_fixed",        "On (permanent)"},
    {"mod_gpg.uif_cached",       "Cached"},
    {"mod_gpg.uif_cached_fixed", "Cached (permanent)"},
    {"mod_gpg.uif_is_fixed",     "Permanent: only a card reset changes it"},
    {"mod_gpg.uif_make_fixed",   "Make it permanent? Only a card reset changes it again."},
};

static void registerStrings() {
    ui::I18n::instance().registerEnglishTable(kStrings, std::size(kStrings));
}

/// MIME type for badge-to-badge public-key transfer over cdc_msg.
static constexpr const char* kGpgKeyMime = "application/pgp-keys";

/// Reports the outcome of `op` to the badge user and returns `ok`.
static bool reportOutcome(feedback_service_t service, feedback_op_t op, bool ok) {
    feedback_report(service, op, ok ? FEEDBACK_OK : FEEDBACK_FAILED);
    return ok;
}

/**
 * \brief Clears the cross-signatures a replaced or deleted own key made
 *        (GpgRecvStore::dropSignaturesNotBy()) and the certifications other
 *        badges made on it (GpgSelfCertStore::dropCertsNotOn()); runs before
 *        received keys or certifications are read or changed.
 */
static void dropStaleCrossSignatures() {
    uint8_t fp[GPG_FINGERPRINT_LEN] = {0};
    const bool own = openpgp_get_fingerprint(KEY_SIG, fp) &&
                     std::any_of(std::begin(fp), std::end(fp), [](uint8_t b) { return b != 0; });
    if (!GpgRecvStore::instance().dropSignaturesNotBy(own ? fp : nullptr)) {
        LOG_W(TAG, "Cross-signatures of a replaced own key not cleared");
    }
    if (!GpgSelfCertStore::instance().dropCertsNotOn(own ? fp : nullptr)) {
        LOG_W(TAG, "Certifications on a replaced own key not removed");
    }
}

/**
 * \brief cdc_msg delivery callback: store a public key pushed by a peer.
 * \param data Wire payload.
 * \param len Payload length.
 * \return `true` if the key was parsed and stored.
 */
static bool deliverGpgKey(const uint8_t* data, uint32_t len,
                          const char* /*mime*/, const char* /*peerName*/) {
    if (core::ModuleRegistry::instance().isLocked()) return false;
    gpg_recv_key_t key = {};
    if (!gpgParseKeyPayload(data, static_cast<size_t>(len), &key)) {
        LOG_W(TAG, "Rejecting malformed GPG key payload (%u bytes)",
              static_cast<unsigned>(len));
        return false;
    }
    dropStaleCrossSignatures();
    if (!GpgRecvStore::instance().addKey(key)) {
        LOG_W(TAG, "GPG received-key store did not store the key");
        return false;
    }
    LOG_I(TAG, "Received GPG key");
    return true;
}

/// MIME type for badge-to-badge certification return messages over cdc_msg.
static constexpr const char* kGpgCertMime = "application/pgp-signature";

/// Outcome of storeCertification().
enum class CertResult : uint8_t {
    STORED,
    MALFORMED,       ///< payload does not parse
    NO_OWN_KEY,      ///< no own key to certify
    OTHER_TARGET,    ///< certifies a different key
    UNKNOWN_ISSUER,  ///< issuer key not in the received-key store
    INVALID,         ///< signature packet fails gpgCheckCertification()
    NOT_STORED,      ///< store full or NVS error
};

/**
 * \brief Checks a certification return payload and stores it under the issuer.
 *
 * The payload must certify the own key. An ECC issuer must be in the
 * received-key store and the signature packet must pass
 * gpgCheckCertification() against that issuer key; an RSA certification
 * brings its issuer key along and must pass gpgCheckRsaCertification().
 */
static CertResult storeCertification(const uint8_t* data, size_t len) {
    dropStaleCrossSignatures();
    gpg_self_cert_t cert = {};
    uint8_t target_fp[20] = {0};
    gpg_issuer_key_t issuer_key = {};
    if (!gpgParseCertPayload(data, len, &cert, target_fp, &issuer_key)) return CertResult::MALFORMED;
    gpg_status_t status = {};
    if (!gpg_get_status(&status)) return CertResult::NO_OWN_KEY;
    if (std::memcmp(target_fp, status.fingerprint, 20) != 0) return CertResult::OTHER_TARGET;
    if (issuer_key.body) {
        if (!gpgCheckRsaCertification(cert, issuer_key)) return CertResult::INVALID;
    } else {
        gpg_recv_key_t issuer = {};
        if (!GpgRecvStore::instance().findKey(cert.issuer_fp_v4, &issuer)) {
            return CertResult::UNKNOWN_ISSUER;
        }
        if (!gpgCheckCertification(cert, issuer)) return CertResult::INVALID;
        // The payload's issuer name is not signed; the name of the verified key counts.
        static_assert(sizeof(cert.issuer_uid) == sizeof(issuer.user_id));
        std::memcpy(cert.issuer_uid, issuer.user_id, sizeof(cert.issuer_uid));
    }
    return GpgSelfCertStore::instance().addCert(cert) ? CertResult::STORED
                                                      : CertResult::NOT_STORED;
}

/// Console text of a CertResult.
static const char* certResultText(CertResult r) {
    switch (r) {
        case CertResult::STORED:         return "OK";
        case CertResult::MALFORMED:      return "ERROR: malformed cert payload";
        case CertResult::NO_OWN_KEY:     return "ERROR: no own key";
        case CertResult::OTHER_TARGET:   return "ERROR: cert targets a different key";
        case CertResult::UNKNOWN_ISSUER: return "ERROR: issuer key not received";
        case CertResult::INVALID:        return "ERROR: invalid certification";
        case CertResult::NOT_STORED:     return "ERROR: store full";
    }
    return "ERROR";
}

/**
 * \brief A certification made now is valid only with a set clock that is not
 *        before the creation of the target key and of the own key.
 */
static bool certificationTimeValid(const gpg_recv_key_t& target, uint32_t now) {
    const cdc::hal::IRtc* rtc = cdc::hal::getRtcInstance();
    gpg_status_t status = {};
    return rtc && rtc->isTimeSet() && gpg_get_status(&status) &&
           now >= target.created_at && now >= status.created_at;
}

/**
 * \brief Cross-signs a received key with the own SIG key now and stores the
 *        signature with `flags`. Reports the signature (FEEDBACK_SVC_GPG,
 *        FEEDBACK_OP_SIGN) unless the clock check or a missing own key
 *        refuses it first. Shows a progress toast while an RSA key signs.
 */
static CrossSignResult crossSignReceived(const gpg_recv_key_t& key, uint8_t flags) {
    dropStaleCrossSignatures();
    gpg_status_t own = {};
    if (!gpg_get_status(&own)) return CrossSignResult::NO_SIG_KEY;
    const uint32_t now = static_cast<uint32_t>(time(nullptr));
    if (!certificationTimeValid(key, now)) return CrossSignResult::CLOCK_UNSET;
    auto sig = ::cdc::core::psramAlloc<uint8_t>(kGpgSelfCertSigMax);
    size_t sig_len = 0;
    if (own.rsa_bits != 0) ui::showToastTask(ui::tr("core.task_working"), 0);
    CrossSignResult r = sig ? gpgCrossSign(key, now, sig.get(), &sig_len) : CrossSignResult::OUT_OF_MEMORY;
    if (own.rsa_bits != 0) ui::hideToast();
    if (r == CrossSignResult::NO_SIG_KEY) return r;
    if (r == CrossSignResult::SIGNED &&
        !GpgRecvStore::instance().setSignature(key, sig.get(), sig_len, now, flags)) {
        r = CrossSignResult::NOT_STORED;
    }
    reportOutcome(FEEDBACK_SVC_GPG, FEEDBACK_OP_SIGN, r == CrossSignResult::SIGNED);
    return r;
}

/// Console text of a CrossSignResult.
static const char* crossSignResultText(CrossSignResult r) {
    switch (r) {
        case CrossSignResult::SIGNED:        return "OK";
        case CrossSignResult::CLOCK_UNSET:   return "ERROR: clock not set or before key creation";
        case CrossSignResult::NO_SIG_KEY:    return "ERROR: no signature key on the badge";
        case CrossSignResult::KEY_MISMATCH:  return "ERROR: the RSA signature key is unreadable or does not match its fingerprint";
        case CrossSignResult::OUT_OF_MEMORY: return "ERROR: out of memory";
        case CrossSignResult::UNSUPPORTED:   return "ERROR: a P-384 signature key cannot certify on the badge";
        case CrossSignResult::SIGN_FAILED:   return "ERROR: the signature key did not sign (key replaced, unreadable or signature counter not stored)";
        case CrossSignResult::NOT_STORED:    return "ERROR: signature not stored (key list changed or storage full)";
    }
    return "ERROR";
}

/// i18n key of the reason a cross-signature failed.
static const char* crossSignErrorKey(CrossSignResult r) {
    switch (r) {
        case CrossSignResult::CLOCK_UNSET:   return "mod_gpg.clock_unset";
        case CrossSignResult::NO_SIG_KEY:    return "mod_gpg.xs_no_key";
        case CrossSignResult::KEY_MISMATCH:  return "mod_gpg.xs_mismatch";
        case CrossSignResult::OUT_OF_MEMORY: return "mod_gpg.xs_memory";
        case CrossSignResult::NOT_STORED:    return "mod_gpg.xs_not_stored";
        case CrossSignResult::UNSUPPORTED:   return "mod_gpg.xs_unsupported";
        default:                             return "mod_gpg.xs_key_failed";
    }
}

/// Writes the type of the own signature key ("Ed25519", "P-256", "P-384", "RSA 4096").
static void ownKeyType(const gpg_status_t& status, char (&out)[16]) {
    if (status.rsa_bits != 0) {
        std::snprintf(out, sizeof(out), "RSA %u", static_cast<unsigned>(status.rsa_bits));
    } else {
        std::snprintf(out, sizeof(out), "%s",
                      status.curve == CDC_CURVE_ED25519 ? "Ed25519"
                      : status.curve == CDC_CURVE_P384  ? "P-384"
                                                        : "P-256");
    }
}

/// Characters of a fingerprint as ten space-separated groups of four hex digits.
static constexpr size_t kFpGroupedLen = 10 * 4 + 9 + 1;

/// Formats a V4 fingerprint in groups of four hex digits, the one format for
/// own and received keys.
static void formatFingerprint(const uint8_t fp[20], char out[kFpGroupedLen]) {
    size_t pos = 0;
    for (size_t i = 0; i < 20; i += 2) {
        if (i > 0) out[pos++] = ' ';
        std::snprintf(out + pos, kFpGroupedLen - pos, "%02X%02X", fp[i], fp[i + 1]);
        pos += 4;
    }
    out[pos] = '\0';
}

/**
 * \brief Question of a cross-signature on the badge: user ID, fingerprint and
 *        the check to make. The whole user ID comes first: the certification
 *        binds the key to it.
 * \param out Receives the question, cut to ConfirmView::MAX_MSG_LEN.
 */
static void crossSignQuestion(const gpg_recv_key_t& key, char (&out)[ui::ConfirmView::MAX_MSG_LEN]) {
    char fp_grouped[kFpGroupedLen];
    formatFingerprint(key.fingerprint_v4, fp_grouped);
    std::snprintf(out, sizeof(out), "%s\n%s\n%s", key.user_id, fp_grouped, ui::tr("mod_gpg.recv_confirm_sign"));
}

/**
 * \brief cdc_msg delivery callback: store a third-party certification on our
 *        own key, sent back by a peer that cross-signed it.
 * \param data Wire payload.
 * \param len Payload length.
 * \return `true` if the certification targets our key and was stored.
 */
static bool deliverGpgCert(const uint8_t* data, uint32_t len,
                           const char* /*mime*/, const char* /*peerName*/) {
    if (core::ModuleRegistry::instance().isLocked()) return false;
    const CertResult r = storeCertification(data, static_cast<size_t>(len));
    if (r != CertResult::STORED) {
        LOG_W(TAG, "GPG cert payload not stored: %s", certResultText(r));
        return false;
    }
    LOG_I(TAG, "Stored certification");
    return true;
}

static constexpr const char* CMD_MODULE = "gpg";

static void cmd_gpg_status(const char* args);
static void cmd_gpg_generate(const char* args);
static void cmd_gpg_export(const char* args);
static void cmd_gpg_reset(const char* args);
static void cmd_gpg_recv_list(const char* args);
static void cmd_gpg_recv_info(const char* args);
static void cmd_gpg_recv_delete(const char* args);
static void cmd_gpg_recv_cross_sign(const char* args);
static void cmd_gpg_recv_export(const char* args);
static void cmd_gpg_mycert_list(const char* args);
static void cmd_gpg_mycert_delete(const char* args);
static void cmd_gpg_recv_import(const char* args);
static void cmd_gpg_mycert_import(const char* args);
static void cmd_gpg_uif(const char* args);
#if FEATURE_AGENT_DEBUG
static void cmd_gpg_rsa_selftest(const char* args);
#endif

static const cdc::serial::SubCommand kGpgSubs[] = {
    {"STATUS",       "",                      "Show keys, fingerprints, counters",                            cmd_gpg_status},
    {"GENERATE",     "<curve> <user_id>",     "Generate SIG+DEC+AUT keys (curve 1=Ed25519, 2=P-256)",         cmd_gpg_generate},
    {"EXPORT",       "",                      "Print own OpenPGP public key (armored, with certifications)",  cmd_gpg_export},
    {"RESET",        "[token]",               "Two-step destructive reset of all GPG keys",                   cmd_gpg_reset},
    {"RECV_LIST",    "",                      "List public keys received from peers",                         cmd_gpg_recv_list},
    {"RECV_INFO",    "<index>",               "Show a received peer key's details",                           cmd_gpg_recv_info},
    {"RECV_DELETE",  "<index> [fingerprint]", "Delete a received peer key",                                   cmd_gpg_recv_delete},
    {"RECV_IMPORT",     "",                   "Import a peer key wire payload (hex paste) into the received store", cmd_gpg_recv_import},
    {"RECV_CROSS_SIGN", "<index> [fingerprint]", "Cross-sign a received peer key with our signature key (asks on the badge)", cmd_gpg_recv_cross_sign},
    {"RECV_EXPORT",     "<index>",            "Export a received peer key (armored, encryptable; adds our cross-signature if present)", cmd_gpg_recv_export},
    {"MYCERT_LIST",     "",                   "List third-party certifications collected on the own key",      cmd_gpg_mycert_list},
    {"MYCERT_DELETE",   "<index>",            "Delete a stored certification on the own key",                  cmd_gpg_mycert_delete},
    {"MYCERT_IMPORT",   "",                   "Import a certification return payload (hex paste) onto the own key", cmd_gpg_mycert_import},
    {"UIF",             "[<key> <mode> [CONFIRM]]", "List or raise the touch policy (SIG/DEC/AUT/ATT; OFF/CACHED/ON/CACHED_FIXED/FIXED)", cmd_gpg_uif},
#if FEATURE_AGENT_DEBUG
    {"RSA_SELFTEST",    "[bits]",             "Software RSA self-test (gen/sign/verify/decrypt), default 2048", cmd_gpg_rsa_selftest},
#endif
    {nullptr, nullptr, nullptr, nullptr},
};

static void cmd_gpg(const char* args) {
    cdc::serial::dispatchSubCommand("GPG", args, kGpgSubs);
}

/**
 * \brief Registers serial commands exposed by GPG module.
 */
static void registerCommands() {
    auto& registry = cdc::serial::getCommandRegistry();
    registry.registerCommand({"GPG",
                              "GPG card: STATUS/GENERATE/EXPORT/RESET",
                              cmd_gpg, CMD_MODULE, true, kGpgSubs});
}

/**
 * \brief Serial command printing current GPG key status.
 * \param args Unused command arguments.
 */
static void cmd_gpg_status(const char* args) {
    (void)args;
    gpg_status_t status = {};
    if (!gpg_get_status(&status)) {
        cdc::serial::Console::printf("ERROR: No key configured\r\n");
        return;
    }
    char uid[sizeof(status.user_id)];
    ::cdc::core::copyTerminalSafe(status.user_id, uid, sizeof(uid));
    cdc::serial::Console::printf("User-ID: %s\r\n", uid);
    char keyType[16];
    ownKeyType(status, keyType);
    cdc::serial::Console::printf("Curve: %s\r\n", keyType);
    cdc::serial::Console::printf("Created: %lu\r\n", static_cast<unsigned long>(status.created_at));
    cdc::serial::Console::printf("Sign Count: %lu\r\n", static_cast<unsigned long>(status.sign_count));
}

/**
 * \brief Serial command generating GPG key with selected curve and user-id.
 * \param args Command arguments (`<curve> <user_id>`).
 */
static void cmd_gpg_generate(const char* args) {
    char curveBuf[8] = {};
    char userId[GPG_USER_ID_MAX] = {};

    const char* p = args;
    while (p && *p && std::isspace(static_cast<unsigned char>(*p))) p++;
    if (!p || !*p) {
        cdc::serial::Console::printf("Usage: GPG GENERATE <curve> <user_id>\r\n");
        return;
    }

    size_t i = 0;
    while (p[i] && !std::isspace(static_cast<unsigned char>(p[i])) && i + 1 < sizeof(curveBuf)) {
        curveBuf[i] = p[i];
        i++;
    }
    curveBuf[i] = '\0';
    p += i;
    while (p && *p && std::isspace(static_cast<unsigned char>(*p))) p++;
    if (!p || !*p) {
        cdc::serial::Console::printf("Usage: GPG GENERATE <curve> <user_id>\r\n");
        return;
    }
    // The shell line is CP437, an OpenPGP user ID is UTF-8.
    const std::string utf8 = ::cdc::core::cp437::toUtf8(p);
    if (utf8.size() >= sizeof(userId)) {
        cdc::serial::Console::printf("ERROR: user id longer than %u bytes\r\n",
                                     static_cast<unsigned>(sizeof(userId) - 1));
        return;
    }
    strncpy(userId, utf8.c_str(), sizeof(userId) - 1);

    uint8_t curve = (atoi(curveBuf) == 2) ? CDC_CURVE_P256 : CDC_CURVE_ED25519;
    if (!gpg_set_pending_user_id(userId)) {
        cdc::serial::Console::printf("ERROR: user id not printable\r\n");
        return;
    }
    bool ok = gpg_generate_key(curve);
    cdc::serial::Console::printf(ok ? "OK\r\n" : "ERROR\r\n");
}

/// Prompt of a `GPG EXPORT` that waits for its confirmation. Main task only.
static ui::ConfirmView s_exportConfirm;
static uint8_t s_exportRoute = 0;      ///< CONSOLE_ROUTE_* bit of the waiting shell
static int64_t s_exportDeadlineMs = 0;
/// Line break in front of a reply printed after the prompt.
static constexpr char kReplyStart[] = "\r\n";
static constexpr char kReplyEnd[] = "\r\n";

/// Prints the reply of a confirmed or refused export while the session of its
/// shell is still open.
static void printExportReply(const char* reply) {
    using cdc::serial::SerialCmd;
    if (SerialCmd::sessionRoutes() & s_exportRoute) SerialCmd::printAbovePrompt(s_exportRoute, reply);
}

static void onExportConfirm(void*) {
    constexpr size_t kStartLen = sizeof(kReplyStart) - 1;
    auto buf = ::cdc::core::psramAlloc<char>(kStartLen + kGpgOwnKeyArmoredMax + sizeof(kReplyEnd));
    if (!buf) {
        printExportReply("\r\nERROR: out of memory\r\n");
        return;
    }
    memcpy(buf.get(), kReplyStart, kStartLen);
    size_t out_len = 0;
    if (!gpgBuildOwnSignedKeyArmored(buf.get() + kStartLen, kGpgOwnKeyArmoredMax, &out_len)) {
        printExportReply("\r\nERROR\r\n");
        return;
    }
    strcat(buf.get(), kReplyEnd);
    printExportReply(buf.get());
}

static void onExportDecline(void*) {
    printExportReply("\r\nERROR: export not confirmed on the badge\r\n");
}

/// Removes the export prompt.
static void hideExportPrompt() {
    if (!ui::ViewStack::instance().isModalShown(&s_exportConfirm)) return;
    ui::ViewStack::instance().removeModal(&s_exportConfirm);
    ui::ViewStack::instance().render();
}

/// Refuses an export that was not answered in time.
static void tickExportPrompt() {
    if (!ui::ViewStack::instance().isModalShown(&s_exportConfirm) ||
        esp_timer_get_time() / 1000 < s_exportDeadlineMs) {
        return;
    }
    hideExportPrompt();
    onExportDecline(nullptr);
}

/// Asks on the badge before `GPG EXPORT` signs; onExportConfirm() prints the key.
static void requestExportConfirmation() {
    if (ui::ViewStack::instance().isModalShown(&s_exportConfirm)) {
        cdc::serial::Console::printf("ERROR: an export already waits for its confirmation\r\n");
        return;
    }
    s_exportConfirm.init(ui::tr("mod_gpg.confirm_export"), ui::ConfirmView::Icon::QUESTION);
    s_exportConfirm.setOnConfirm(onExportConfirm);
    s_exportConfirm.setOnCancel(onExportDecline);
    s_exportRoute = cdc::serial::SerialCmd::currentRoute();
    if (!s_exportConfirm.showPrompt()) {
        cdc::serial::Console::printf("ERROR: the badge cannot show the confirmation now\r\n");
        return;
    }
    s_exportDeadlineMs = esp_timer_get_time() / 1000 + ui::TouchConfirm::kTimeoutMs;
    cdc::serial::Console::printf("Confirm the export on the badge\r\n");
}

/**
 * \brief Serial command exporting GPG public key in PEM format. The export
 *        signs with the SIG key: with a touch policy on that key it needs a
 *        confirmation on the badge, and the key follows once confirmed.
 * \param args Unused command arguments.
 */
static void cmd_gpg_export(const char* args) {
    (void)args;
    if (openpgp_has_any_key() && !openpgp_own_key_exportable()) {
        cdc::serial::Console::printf("ERROR: keys with RSA signatures, P-384 or X25519 are exported by gpg on the host only\r\n");
        return;
    }
    if (openpgp_get_uif(KEY_SIG) != UIF_OFF) {
        requestExportConfirmation();
        return;
    }
    auto buf = ::cdc::core::psramAlloc<char>(kGpgOwnKeyArmoredMax);
    if (!buf) {
        cdc::serial::Console::printf("ERROR: out of memory\r\n");
        return;
    }
    size_t out_len = 0;
    if (!gpgBuildOwnSignedKeyArmored(buf.get(), kGpgOwnKeyArmoredMax, &out_len)) {
        cdc::serial::Console::printf("ERROR\r\n");
        return;
    }
    cdc::serial::Console::printf("%s\r\n", buf.get());
}

/**
 * \brief Serial command resetting GPG key material.
 * \param args Unused command arguments.
 */
static char s_reset_token[7] = {};
static uint64_t s_reset_token_ts_us = 0;
static constexpr uint64_t RESET_TOKEN_TIMEOUT_US = 30ULL * 1000ULL * 1000ULL;

static void cmd_gpg_reset(const char* args) {
    const uint64_t now = static_cast<uint64_t>(esp_timer_get_time());
    const bool token_active = (s_reset_token[0] != '\0') &&
                              ((now - s_reset_token_ts_us) < RESET_TOKEN_TIMEOUT_US);

    if (args && *args && token_active && strcmp(args, s_reset_token) == 0) {
        memset(s_reset_token, 0, sizeof(s_reset_token));
        s_reset_token_ts_us = 0;
        bool ok = gpg_reset();
        cdc::serial::Console::printf(ok ? "OK\r\n" : "ERROR\r\n");
        return;
    }

    uint8_t r[3];
    esp_fill_random(r, sizeof(r));
    snprintf(s_reset_token, sizeof(s_reset_token), "%02X%02X%02X", r[0], r[1], r[2]);
    s_reset_token_ts_us = now;
    cdc::serial::Console::printf(
        "WARNING: this wipes ALL GPG keys (SIG/DEC/AUT, RSA, AES) and resets the PINs.\r\n"
        "Confirm within 30s: GPG RESET %s\r\n",
        s_reset_token);
}

static void fp_to_hex(const uint8_t* fp, size_t len, char* out, size_t out_size) {
    if (out_size < len * 2 + 1) {
        if (out_size > 0) out[0] = '\0';
        return;
    }
    for (size_t i = 0; i < len; ++i) {
        snprintf(out + i * 2, 3, "%02X", fp[i]);
    }
    out[len * 2] = '\0';
}

static void cmd_gpg_recv_list(const char* args) {
    (void)args;
    dropStaleCrossSignatures();
    auto& store = GpgRecvStore::instance();
    auto buf = ::cdc::core::psramAlloc<gpg_recv_index_entry_t>(GpgRecvStore::kMaxKeys);
    if (!buf) {
        cdc::serial::Console::printf("ERROR: out of memory\r\n");
        return;
    }
    uint8_t n = store.listIndex(buf.get(), GpgRecvStore::kMaxKeys);
    cdc::serial::Console::printf("OK: %u received keys\r\n", static_cast<unsigned>(n));
    for (uint8_t i = 0; i < n; ++i) {
        const gpg_recv_index_entry_t& e = buf[i];
        char fp_short[9];
        fp_to_hex(e.fingerprint_v4, 4, fp_short, sizeof(fp_short));
        cdc::serial::Console::printf("[%u] %s\r\n", i, e.user_id);
        cdc::serial::Console::printf("    FP: %s...\r\n", fp_short);
        cdc::serial::Console::printf("    Signed: %s\r\n",
                                     e.sig_len > 0 ? "Yes" : "No");
    }
}

static bool parse_index(const char* args, uint8_t* out) {
    unsigned long v = 0;
    if (!cdc::serial::parseNumberArg(args, UINT8_MAX + 1UL, v)) return false;
    *out = static_cast<uint8_t>(v);
    return true;
}

/// Loads the received key at position `index` of the list `GPG RECV_LIST`
/// shows; the caller addresses it by its fingerprint from then on.
static bool recvKeyAt(uint8_t index, gpg_recv_key_t* out) {
    dropStaleCrossSignatures();
    auto& store = GpgRecvStore::instance();
    auto buf = ::cdc::core::psramAlloc<gpg_recv_index_entry_t>(GpgRecvStore::kMaxKeys);
    if (!buf) return false;
    const uint8_t n = store.listIndex(buf.get(), GpgRecvStore::kMaxKeys);
    return index < n && store.findKey(buf[index].fingerprint_v4, out);
}

static void cmd_gpg_recv_info(const char* args) {
    uint8_t idx = 0;
    if (!parse_index(args, &idx)) {
        cdc::serial::Console::printf("Usage: GPG RECV_INFO <index>\r\n");
        return;
    }
    gpg_recv_key_t key = {};
    if (!recvKeyAt(idx, &key)) {
        cdc::serial::Console::printf("ERROR: index not found\r\n");
        return;
    }
    char fp_v4[41];
    char fp_v5[65];
    fp_to_hex(key.fingerprint_v4, 20, fp_v4, sizeof(fp_v4));
    fp_to_hex(key.fingerprint_v5, 32, fp_v5, sizeof(fp_v5));
    static constexpr uint8_t kNoFingerprint[sizeof(gpg_recv_key_t::fingerprint_v5)] = {};
    const bool has_v5 = std::memcmp(key.fingerprint_v5, kNoFingerprint, sizeof(kNoFingerprint)) != 0;

    char ts_buf[32];
    time_t t = static_cast<time_t>(key.received_at);
    struct tm tm_v;
    gmtime_r(&t, &tm_v);
    strftime(ts_buf, sizeof(ts_buf), "%Y-%m-%d %H:%M:%S UTC", &tm_v);

    cdc::serial::Console::printf("OK: Key details\r\n");
    cdc::serial::Console::printf("User-ID:        %s\r\n", key.user_id);
    cdc::serial::Console::printf("Curve:          %s\r\n",
                                 key.curve == CDC_CURVE_ED25519 ? "Ed25519" : "P-256");
    cdc::serial::Console::printf("Fingerprint V4: %s\r\n", fp_v4);
    if (has_v5) cdc::serial::Console::printf("Fingerprint V5: %s\r\n", fp_v5);
    cdc::serial::Console::printf("Received:       %s\r\n", ts_buf);
    cdc::serial::Console::printf("Signed:         %s\r\n", key.sig_len > 0 ? "Yes" : "No");
    cdc::serial::Console::printf("Verified:       %s\r\n",
                                 (key.flags & kGpgRecvFlagVerified) ? "Yes" : "No");
    if (key.sig_len == kGpgRecvSigPacket) {
        cdc::serial::Console::printf("Signature:      RSA, see GPG RECV_EXPORT\r\n");
    } else if (key.sig_len > 0) {
        char sig_hex[2 * 64 + 1];
        fp_to_hex(key.my_signature, key.sig_len, sig_hex, sizeof(sig_hex));
        cdc::serial::Console::printf("Signature:      %s\r\n", sig_hex);
    }
}

/// Names the received key a command acts on.
static void printUserIdAndFingerprint(const gpg_recv_key_t& key) {
    char fp_grouped[kFpGroupedLen];
    formatFingerprint(key.fingerprint_v4, fp_grouped);
    cdc::serial::Console::printf("User-ID: %s\r\nFP: %s\r\n", key.user_id, fp_grouped);
}

/**
 * \brief Loads the received key a command names by its list index and, when
 *        given, its fingerprint or the start of it, and prints the key's user
 *        ID and fingerprint.
 * \param sub Subcommand name for the usage line.
 * \param args "<index> [fingerprint]".
 * \return false, with the reason printed, if there is no such key or the key
 *         at the index has another fingerprint.
 */
static bool recvKeyFromArgs(const char* sub, const char* args, gpg_recv_key_t* key) {
    unsigned long index = 0;
    const char* fingerprint = nullptr;
    if (!cdc::serial::parseNumberArg(args, UINT8_MAX + 1UL, index, &fingerprint)) {
        cdc::serial::Console::printf("Usage: GPG %s <index> [fingerprint, at least %u hex digits]\r\n", sub,
                                     static_cast<unsigned>(kFingerprintPrefixMinDigits));
        return false;
    }
    if (!recvKeyAt(static_cast<uint8_t>(index), key)) {
        cdc::serial::Console::printf("ERROR: index not found\r\n");
        return false;
    }
    printUserIdAndFingerprint(*key);
    if (*fingerprint && !fingerprintStartsWith(key->fingerprint_v4, fingerprint)) {
        cdc::serial::Console::printf("ERROR: fingerprint does not match the key at this index\r\n");
        return false;
    }
    return true;
}

static void cmd_gpg_recv_delete(const char* args) {
    gpg_recv_key_t key = {};
    if (!recvKeyFromArgs("RECV_DELETE", args, &key)) return;
    cdc::serial::Console::printf(GpgRecvStore::instance().deleteKey(key.fingerprint_v4)
                                     ? "OK\r\n"
                                     : "ERROR: delete failed\r\n");
}

/// Key GPG RECV_CROSS_SIGN signs after the confirmation on the badge.
EXT_RAM_BSS_ATTR static gpg_recv_key_t s_shellSignKey;

static void crossSignConfirmed() {
    cdc::serial::Console::printf("%s\r\n",
                                 crossSignResultText(crossSignReceived(s_shellSignKey, s_shellSignKey.flags)));
}

static void cmd_gpg_recv_cross_sign(const char* args) {
    if (!recvKeyFromArgs("RECV_CROSS_SIGN", args, &s_shellSignKey)) return;
    if (openpgp_get_uif(KEY_SIG) != UIF_OFF) {
        cdc::serial::Console::printf("ERROR: The signature key asks for a touch: cross-sign on the badge (GPG > Received keys)\r\n");
        return;
    }
    char question[ui::ConfirmView::MAX_MSG_LEN];
    crossSignQuestion(s_shellSignKey, question);
    cdc::serial::SerialCmd::confirmOnBadge(question, crossSignConfirmed);
}

static void cmd_gpg_recv_export(const char* args) {
    uint8_t idx = 0;
    if (!parse_index(args, &idx)) {
        cdc::serial::Console::printf("Usage: GPG RECV_EXPORT <index>\r\n");
        return;
    }
    gpg_recv_key_t key = {};
    if (!recvKeyAt(idx, &key)) {
        cdc::serial::Console::printf("ERROR: index not found\r\n");
        return;
    }

    auto buf = ::cdc::core::psramAlloc<char>(4096);
    if (!buf) {
        cdc::serial::Console::printf("ERROR: out of memory\r\n");
        return;
    }
    size_t out_len = 0;
    if (!gpgBuildReceivedKeyArmored(key, buf.get(), 4096, &out_len)) {
        cdc::serial::Console::printf("ERROR: export failed\r\n");
        return;
    }
    cdc::serial::Console::print(buf.get());
}


static void cmd_gpg_mycert_list(const char* args) {
    (void)args;
    dropStaleCrossSignatures();
    auto& store = GpgSelfCertStore::instance();
    auto buf = ::cdc::core::psramAlloc<gpg_self_cert_index_entry_t>(GpgSelfCertStore::kMaxCerts);
    if (!buf) {
        cdc::serial::Console::printf("ERROR: out of memory\r\n");
        return;
    }
    uint8_t n = store.listIndex(buf.get(), GpgSelfCertStore::kMaxCerts);
    cdc::serial::Console::printf("OK: %u certifications\r\n", static_cast<unsigned>(n));
    for (uint8_t i = 0; i < n; ++i) {
        gpg_self_cert_t cert = {};
        if (!store.getCert(i, &cert)) continue;
        char fp_short[9];
        fp_to_hex(cert.issuer_fp_v4, 4, fp_short, sizeof(fp_short));
        // The text an RSA signer chose ends the line.
        switch (gpgIssuerName(cert)) {
            case IssuerName::RECEIVED:
                cdc::serial::Console::printf("[%u] %s (issuer FP %s...)\r\n", i, cert.issuer_uid, fp_short);
                break;
            case IssuerName::CLAIMED:
                cdc::serial::Console::printf("[%u] RSA, name not verified, issuer FP %s...: %s\r\n", i, fp_short,
                                             cert.issuer_uid);
                break;
            case IssuerName::NONE:
                cdc::serial::Console::printf("[%u] RSA, no name stated, issuer FP %s...: %s\r\n", i, fp_short,
                                             cert.issuer_uid);
                break;
        }
    }
}

static void cmd_gpg_mycert_delete(const char* args) {
    uint8_t idx = 0;
    if (!parse_index(args, &idx)) {
        cdc::serial::Console::printf("Usage: GPG MYCERT_DELETE <index>\r\n");
        return;
    }
    dropStaleCrossSignatures();
    auto& store = GpgSelfCertStore::instance();
    gpg_self_cert_t cert = {};
    cdc::serial::Console::printf(store.getCert(idx, &cert) && store.deleteCert(cert.issuer_fp_v4)
                                     ? "OK\r\n"
                                     : "ERROR: delete failed\r\n");
}

/// Decode an ASCII-hex string into `out`. Skips ASCII whitespace between bytes.
static bool parse_hex(const char* args, uint8_t* out, size_t out_cap, size_t* out_len) {
    if (!args || !out || !out_len) return false;
    size_t n = 0;
    int hi = -1;
    for (const char* p = args; *p; ++p) {
        char c = *p;
        if (std::isspace(static_cast<unsigned char>(c))) continue;
        int v;
        if (c >= '0' && c <= '9') v = c - '0';
        else if (c >= 'a' && c <= 'f') v = c - 'a' + 10;
        else if (c >= 'A' && c <= 'F') v = c - 'A' + 10;
        else return false;
        if (hi < 0) {
            hi = v;
        } else {
            if (n >= out_cap) return false;
            out[n++] = static_cast<uint8_t>((hi << 4) | v);
            hi = -1;
        }
    }
    if (hi >= 0) return false;  // odd number of hex digits
    *out_len = n;
    return n > 0;
}

/// Payload kind collected by the hex paste of `GPG RECV_IMPORT` and `GPG MYCERT_IMPORT`.
enum class GpgPaste : uint8_t { NONE, RECV_KEY, MYCERT };

static constexpr size_t kPastePayloadMax = std::max(kGpgKeyPayloadMax, kGpgCertPayloadMax);
static GpgPaste s_paste = GpgPaste::NONE;
EXT_RAM_BSS_ATTR static char s_pasteHex[2 * kPastePayloadMax + 1];
static size_t s_pasteHexLen = 0;

static void import_recv_key(const uint8_t* payload, size_t len) {
    gpg_recv_key_t key = {};
    if (!gpgParseKeyPayload(payload, len, &key)) {
        reportOutcome(FEEDBACK_SVC_GPG, FEEDBACK_OP_KEY_IMPORT, false);
        cdc::serial::Console::printf("ERROR: malformed key payload\r\n");
        return;
    }
    dropStaleCrossSignatures();
    cdc::serial::Console::printf(
        reportOutcome(FEEDBACK_SVC_GPG, FEEDBACK_OP_KEY_IMPORT, GpgRecvStore::instance().addKey(key))
            ? "OK\r\n"
            : "ERROR: key not stored (key list or storage full)\r\n");
}

static void import_mycert(const uint8_t* payload, size_t len) {
    const CertResult r = storeCertification(payload, len);
    reportOutcome(FEEDBACK_SVC_GPG, FEEDBACK_OP_KEY_IMPORT, r == CertResult::STORED);
    cdc::serial::Console::printf("%s\r\n", certResultText(r));
}

/// Leaves the hex paste mode.
static void paste_end() {
    s_paste = GpgPaste::NONE;
    s_pasteHexLen = 0;
    cdc::serial::getCommandRegistry().setLineInterceptor(nullptr);
}

/// Decodes the pasted hex and imports it as the payload kind of the paste.
static void paste_finish() {
    static EXT_RAM_BSS_ATTR uint8_t payload[kPastePayloadMax];
    const GpgPaste kind = s_paste;
    s_pasteHex[s_pasteHexLen] = '\0';
    size_t len = 0;
    const bool decoded = parse_hex(s_pasteHex, payload, sizeof(payload), &len);
    paste_end();
    if (!decoded) {
        cdc::serial::Console::printf("ERROR: invalid hex payload\r\n");
        return;
    }
    if (kind == GpgPaste::RECV_KEY) {
        import_recv_key(payload, len);
    } else {
        import_mycert(payload, len);
    }
}

/// Line interceptor collecting the hex paste; `---` imports, `ABORT` cancels,
/// nullptr (the registry ends the paste) drops it.
static bool paste_line(const char* line) {
    if (!line) {
        paste_end();
        return true;
    }
    if (s_paste == GpgPaste::NONE) return false;
    if (std::strcmp(line, "---") == 0) {
        paste_finish();
        return true;
    }
    if (std::strcmp(line, "ABORT") == 0) {
        paste_end();
        cdc::serial::Console::printf("Aborted\r\n");
        return true;
    }
    for (const char* p = line; *p; ++p) {
        if (std::isspace(static_cast<unsigned char>(*p))) continue;
        if (s_pasteHexLen + 1 >= sizeof(s_pasteHex)) {
            paste_end();
            cdc::serial::Console::printf("ERROR: payload too large\r\n");
            return true;
        }
        s_pasteHex[s_pasteHexLen++] = *p;
    }
    return true;
}

/// Starts the hex paste of one payload kind; the command takes no argument.
static void paste_begin(GpgPaste kind, const char* args, const char* usage) {
    if (args && *args) {
        cdc::serial::Console::printf("%s", usage);
        return;
    }
    s_paste = kind;
    s_pasteHexLen = 0;
    cdc::serial::getCommandRegistry().setLineInterceptor(paste_line);
    cdc::serial::Console::printf(
        "Paste the payload as hex, end with '---' on a new line (or 'ABORT'):\r\n");
}

static void cmd_gpg_recv_import(const char* args) {
    paste_begin(GpgPaste::RECV_KEY, args, "Usage: GPG RECV_IMPORT, then paste the hex payload\r\n");
}

static void cmd_gpg_mycert_import(const char* args) {
    paste_begin(GpgPaste::MYCERT, args, "Usage: GPG MYCERT_IMPORT, then paste the hex payload\r\n");
}

#if FEATURE_AGENT_DEBUG
/**
 * \brief Serial self-test (agent debug build): runs the software RSA
 *        round-trip on the live firmware (no SE / NVS).
 * \param args Optional modulus size (2048 / 3072 / 4096); default 2048.
 */
static void cmd_gpg_rsa_selftest(const char* args) {
    uint16_t bits = 2048;
    while (args && *args && std::isspace(static_cast<unsigned char>(*args))) args++;
    if (args && *args) {
        int v = atoi(args);
        if (v == 2048 || v == 3072 || v == 4096) {
            bits = static_cast<uint16_t>(v);
        } else {
            cdc::serial::Console::printf("Usage: GPG RSA_SELFTEST [2048|3072|4096]\r\n");
            return;
        }
    }
    cdc::serial::Console::printf("RSA-%u self-test running (may take a while)...\r\n", bits);
    bool ok = cdc::crypto::rsaSelftest(bits);
    cdc::serial::Console::printf("RSA_SELFTEST %u: %s\r\n", bits, ok ? "OK" : "FAIL");
}
#endif

static ui::ListView s_menuView;
static ui::ListView s_settingsView;
static ui::PinChangeView s_pinChangeView;
static ui::T9InputView s_t9Input;
static ui::ListView s_curveView;
static ui::InfoView s_infoView;
static ui::InfoView s_exportView;
static ui::QRCodeView s_qrView;
static bool s_viewsInitialized = false;
static ui::ListItem s_menuItems[8] = {};
static ui::ListItem s_settingsItems[] = {
    { nullptr, 0, false, nullptr },
    { nullptr, 0, false, nullptr },
    { nullptr, 0, false, nullptr },
};
static constexpr uint16_t kSettingsTouchPolicy = 2;

struct WizardState {
    char name[64];
    char email[64];
    uint8_t curve;
};

EXT_RAM_BSS_ATTR static WizardState s_wizard = {};

enum GpgMenuAction : uintptr_t {
    GPG_MENU_STATUS = 1,
    GPG_MENU_GENERATE,
    GPG_MENU_EXPORT,
    GPG_MENU_SEND,
    GPG_MENU_RECEIVED,
    GPG_MENU_MYCERTS,
    GPG_MENU_SETTINGS,
    GPG_MENU_RESET,
};

static void showStatus();
static void wizardStart();
static void showExport();
static void confirmReset();
static void showSettings();
static void onSettingsSelect(uint16_t index, void*);
static void showSendKey();
static void showReceivedKeys();
static void showMyCertifications();

/**
 * \brief Handles GPG main-menu selections via the entry's userData tag.
 */
static void onMenuSelect(uint16_t, void* userData) {
    switch (static_cast<GpgMenuAction>(reinterpret_cast<uintptr_t>(userData))) {
        case GPG_MENU_STATUS:    showStatus(); break;
        case GPG_MENU_GENERATE:  wizardStart(); break;
        case GPG_MENU_EXPORT:    showExport(); break;
        case GPG_MENU_SEND:      showSendKey(); break;
        case GPG_MENU_RECEIVED:  showReceivedKeys(); break;
        case GPG_MENU_MYCERTS:   showMyCertifications(); break;
        case GPG_MENU_SETTINGS:  showSettings(); break;
        case GPG_MENU_RESET:     confirmReset(); break;
        default: break;
    }
}

static inline ui::ListItem makeMenuItem(const char* label, GpgMenuAction action) {
    return { label, 0, false, reinterpret_cast<void*>(static_cast<uintptr_t>(action)) };
}

/**
 * \brief Rebuilds GPG main menu labels and populates userData tags.
 */
static void rebuildMenu() {
    const bool hasKeys = openpgp_has_any_key();
    uint8_t count = 0;
    s_menuItems[count++] = makeMenuItem(ui::tr("core.status"),   GPG_MENU_STATUS);
    if (!hasKeys) {
        s_menuItems[count++] = makeMenuItem(ui::tr("mod_gpg.generate"), GPG_MENU_GENERATE);
    } else {
        s_menuItems[count++] = makeMenuItem(ui::tr("mod_gpg.export"),   GPG_MENU_EXPORT);
        s_menuItems[count++] = makeMenuItem(ui::tr("mod_gpg.send"),     GPG_MENU_SEND);
    }
    s_menuItems[count++] = makeMenuItem(ui::tr("mod_gpg.received"), GPG_MENU_RECEIVED);
    s_menuItems[count++] = makeMenuItem(ui::tr("mod_gpg.mycerts"),  GPG_MENU_MYCERTS);
    s_menuItems[count++] = makeMenuItem(ui::tr("mod_gpg.settings"), GPG_MENU_SETTINGS);
    s_menuItems[count++] = makeMenuItem(ui::tr("mod_gpg.reset"),    GPG_MENU_RESET);
    s_menuView.init(ui::tr("mod_gpg.title"), s_menuItems, count);
}

/**
 * \brief Verifies OpenPGP PW1 using persistent pin-storage backend.
 * \param pin Candidate PW1 value.
 * \return `true` when valid.
 */
static bool gpg_verify_pw1(const char* pin) {
    return pin_storage_openpgp_verify_pw1(pin);
}

/**
 * \brief Verifies OpenPGP PW3 using persistent pin-storage backend.
 * \param pin Candidate PW3 value.
 * \return `true` when valid.
 */
static bool gpg_verify_pw3(const char* pin) {
    return pin_storage_openpgp_verify_pw3(pin);
}

/**
 * \brief Changes OpenPGP PW1 value.
 * \param oldPin Ignored old PIN parameter from generic callback signature.
 * \param newPin New PW1 value.
 * \return `true` on success.
 */
static bool gpg_change_pw1(const char*, const char* newPin) {
    return reportOutcome(FEEDBACK_SVC_GPG, FEEDBACK_OP_CHANGE_PIN,
                         pin_storage_openpgp_change_pw1(newPin));
}

/**
 * \brief Changes OpenPGP PW3 value.
 * \param oldPin Ignored old PIN parameter from generic callback signature.
 * \param newPin New PW3 value.
 * \return `true` on success.
 */
static bool gpg_change_pw3(const char*, const char* newPin) {
    return reportOutcome(FEEDBACK_SVC_GPG, FEEDBACK_OP_CHANGE_PIN,
                         pin_storage_openpgp_change_pw3(newPin));
}

/**
 * \brief Returns remaining retries for OpenPGP PW1.
 * \return Retry counter.
 */
static uint8_t gpg_retries_pw1() {
    return pin_storage_openpgp_pw1_retries();
}

/**
 * \brief Returns remaining retries for OpenPGP PW3.
 * \return Retry counter.
 */
static uint8_t gpg_retries_pw3() {
    return pin_storage_openpgp_pw3_retries();
}

/**
 * \brief Returns whether OpenPGP PW1 is blocked.
 * \return `true` when blocked.
 */
static bool gpg_blocked_pw1() {
    return pin_storage_openpgp_pw1_blocked();
}

/**
 * \brief Returns whether OpenPGP PW3 is blocked.
 * \return `true` when blocked.
 */
static bool gpg_blocked_pw3() {
    return pin_storage_openpgp_pw3_blocked();
}

/**
 * \brief Pin-change completion callback returning to previous view.
 * \param changed Result flag (unused).
 */
static void onGpgPinComplete(bool) {
    ui::ViewStack::instance().pop();
}

/**
 * \brief Handles settings-menu selection for PW1/PW3 change flow.
 * \param index Selected settings row.
 * \param userData Optional callback context (unused).
 */
static void showTouchPolicy();

static void onSettingsSelect(uint16_t index, void*) {
    if (index == kSettingsTouchPolicy) {
        showTouchPolicy();
        return;
    }
    if (openpgp_kdf_active()) {
        ui::showToastInfo(ui::tr("mod_gpg.pin_kdf"));
        return;
    }
    s_pinChangeView.setOnComplete(onGpgPinComplete);
    s_pinChangeView.setTitle(index == 0 ? ui::tr("mod_gpg.user_pin") : ui::tr("mod_gpg.admin_pin"));
    if (index == 0) {
        s_pinChangeView.setVerifyCallback(gpg_verify_pw1);
        s_pinChangeView.setChangeCallback(gpg_change_pw1);
        s_pinChangeView.setRetriesCallback(gpg_retries_pw1);
        s_pinChangeView.setBlockedCallback(gpg_blocked_pw1);
        s_pinChangeView.init(cdc::core::PinManager::PW1_MIN, cdc::core::PinManager::PIN_MAX);
    } else {
        s_pinChangeView.setVerifyCallback(gpg_verify_pw3);
        s_pinChangeView.setChangeCallback(gpg_change_pw3);
        s_pinChangeView.setRetriesCallback(gpg_retries_pw3);
        s_pinChangeView.setBlockedCallback(gpg_blocked_pw3);
        s_pinChangeView.init(cdc::core::PinManager::PW3_MIN, cdc::core::PinManager::PIN_MAX);
    }
    ui::ViewStack::instance().push(&s_pinChangeView);
}

static char s_userPinLabel[48];
static char s_adminPinLabel[48];

/**
 * \brief Formats a PIN settings label with its remaining-retry status.
 * \param out Destination buffer.
 * \param outLen Destination buffer size.
 * \param base Localized base label (e.g. "User PIN").
 * \param blocked Whether the PIN is currently blocked.
 * \param retries Remaining retry count when not blocked.
 */
static void formatPinLabel(char* out, size_t outLen, const char* base,
                           bool blocked, uint8_t retries) {
    if (blocked) {
        snprintf(out, outLen, "%s [%s]", base, ui::tr("mod_gpg.pin_locked"));
    } else {
        snprintf(out, outLen, "%s (%u)", base, static_cast<unsigned>(retries));
    }
}

/**
 * \brief Shows GPG settings menu.
 */
static void showSettings() {
    formatPinLabel(s_userPinLabel, sizeof(s_userPinLabel), ui::tr("mod_gpg.user_pin"),
                   gpg_blocked_pw1(), gpg_retries_pw1());
    formatPinLabel(s_adminPinLabel, sizeof(s_adminPinLabel), ui::tr("mod_gpg.admin_pin"),
                   gpg_blocked_pw3(), gpg_retries_pw3());
    s_settingsItems[0].label = s_userPinLabel;
    s_settingsItems[1].label = s_adminPinLabel;
    s_settingsItems[kSettingsTouchPolicy].label = ui::tr("mod_gpg.touch_policy");
    s_settingsView.init(ui::tr("mod_gpg.settings"), s_settingsItems, std::size(s_settingsItems));
    s_settingsView.setOnSelect(onSettingsSelect);
    ui::ViewStack::instance().push(&s_settingsView);
}

// --- Touch policy (user interaction flag) ------------------------------------
// GPG > Settings > Touch policy: the UIF of SIG, DEC, AUT and ATT. A flag that asks
// less often or becomes permanent needs a confirmation; a permanent flag stays.

/** \brief Key references in menu order and their label keys. */
static constexpr uint8_t kUifKeys[] = {KEY_SIG, KEY_DEC, KEY_AUT, KEY_ATT};
static constexpr const char* kUifKeyNames[] = {"mod_gpg.role_sig", "mod_gpg.role_dec",
                                               "mod_gpg.role_aut", "mod_gpg.role_att"};
/** \brief UIF modes in menu order and their label keys. */
static constexpr uint8_t kUifModes[] = {UIF_OFF, UIF_CACHED, UIF_ON, UIF_CACHED_FIXED, UIF_FIXED};
static constexpr const char* kUifModeNames[] = {"mod_gpg.uif_off", "mod_gpg.uif_cached",
                                                "mod_gpg.uif_on", "mod_gpg.uif_cached_fixed",
                                                "mod_gpg.uif_fixed"};
static constexpr size_t kUifLabelMax = 48;

static ui::ListView s_uifKeyView;
static ui::ListView s_uifModeView;
static ui::ListItem s_uifKeyItems[std::size(kUifKeys)];
static char s_uifKeyLabels[std::size(kUifKeys)][kUifLabelMax];
static ui::ListItem s_uifModeItems[std::size(kUifModes)];
static char s_uifModeTitle[kUifLabelMax];
static size_t s_uifKey = 0;
static uint8_t s_uifPendingMode = UIF_OFF;
static char s_uifConfirmText[ui::TouchPrompt::kMessageMax];

/** \brief Label of a UIF mode. */
static const char* uifModeName(uint8_t mode) {
    for (size_t i = 0; i < std::size(kUifModes); ++i) {
        if (kUifModes[i] == mode) return ui::tr(kUifModeNames[i]);
    }
    return ui::tr("core.unknown");
}

/** \brief Fills the key list with the current flag of each key. */
static void rebuildUifKeyView() {
    for (size_t i = 0; i < std::size(kUifKeys); ++i) {
        snprintf(s_uifKeyLabels[i], kUifLabelMax, "%s: %s", ui::tr(kUifKeyNames[i]),
                 uifModeName(openpgp_get_uif(kUifKeys[i])));
        s_uifKeyItems[i] = {s_uifKeyLabels[i], 0, false, nullptr};
    }
    s_uifKeyView.preservePosition();
    s_uifKeyView.init(ui::tr("mod_gpg.touch_policy"), s_uifKeyItems, std::size(s_uifKeyItems));
}

/** \brief Stores the chosen flag and returns to the key list. */
static void applyUifMode(void*) {
    openpgp_set_uif(kUifKeys[s_uifKey], s_uifPendingMode);
    ui::ViewStack::instance().popToAnchor(&s_uifKeyView);
    rebuildUifKeyView();
    ui::ViewStack::instance().render();
}

static void onUifModeSelect(uint16_t, void* userData) {
    s_uifPendingMode = static_cast<uint8_t>(reinterpret_cast<uintptr_t>(userData));
    const uint8_t current = openpgp_get_uif(kUifKeys[s_uifKey]);
    if (uif_change(current, s_uifPendingMode) == UIF_CHANGE_LOWERS) {
        snprintf(s_uifConfirmText, sizeof(s_uifConfirmText), ui::tr("mod_gpg.touch_lower"),
                 ui::tr(kUifKeyNames[s_uifKey]));
        ui::showConfirm(s_uifConfirmText, applyUifMode, nullptr, ui::ConfirmView::Icon::WARNING);
    } else if (uif_fixed(s_uifPendingMode)) {
        ui::showConfirm(ui::tr("mod_gpg.uif_make_fixed"), applyUifMode, nullptr,
                        ui::ConfirmView::Icon::WARNING);
    } else {
        applyUifMode(nullptr);
    }
}

static void onUifKeySelect(uint16_t index, void*) {
    s_uifKey = index;
    const uint8_t current = openpgp_get_uif(kUifKeys[index]);
    if (uif_fixed(current)) {
        ui::showToastInfo(ui::tr("mod_gpg.uif_is_fixed"));
        return;
    }
    uint16_t count = 0;
    for (size_t i = 0; i < std::size(kUifModes); ++i) {
        if (kUifModes[i] == current) continue;
        s_uifModeItems[count++] = {ui::tr(kUifModeNames[i]), 0, false,
                                   reinterpret_cast<void*>(static_cast<uintptr_t>(kUifModes[i]))};
    }
    snprintf(s_uifModeTitle, sizeof(s_uifModeTitle), "%s: %s", ui::tr(kUifKeyNames[index]),
             uifModeName(current));
    s_uifModeView.init(s_uifModeTitle, s_uifModeItems, count);
    s_uifModeView.setOnSelect(onUifModeSelect);
    ui::ViewStack::instance().push(&s_uifModeView);
}

static void showTouchPolicy() {
    rebuildUifKeyView();
    s_uifKeyView.setOnSelect(onUifKeySelect);
    ui::ViewStack::instance().push(&s_uifKeyView);
}

/** \brief Shell names of kUifKeys and kUifModes, in the same order. */
static constexpr const char* kUifKeyShellNames[] = {"SIG", "DEC", "AUT", "ATT"};
static constexpr const char* kUifModeShellNames[] = {"OFF", "CACHED", "ON", "CACHED_FIXED", "FIXED"};
static_assert(std::size(kUifKeyShellNames) == std::size(kUifKeys));
static_assert(std::size(kUifModeShellNames) == std::size(kUifModes));
/** \brief Token that confirms a permanent mode on the shell. */
static constexpr const char* kUifConfirmToken = "CONFIRM";

/** \brief Shell name of a UIF mode. */
static const char* uifShellName(uint8_t mode) {
    for (size_t i = 0; i < std::size(kUifModes); ++i) {
        if (kUifModes[i] == mode) return kUifModeShellNames[i];
    }
    return "?";
}

/** \brief Index of the next blank-separated word of \p args in \p names, `count` if none matches. */
static size_t takeShellName(const char*& args, const char* const* names, size_t count) {
    const char* word = nullptr;
    size_t len = 0;
    cdc::serial::parseSubCommand(args, word, len, args);
    size_t i = 0;
    while (i < count && !cdc::serial::subCommandEquals(word, len, names[i])) ++i;
    return i;
}

/**
 * \brief GPG UIF [<key> <mode> [CONFIRM]] - lists the touch policy of the
 *        keys, or sets one like GPG > Settings > Touch policy. A mode that
 *        asks less often needs the confirmation on the badge and is refused
 *        here; a permanent mode needs CONFIRM.
 */
static void cmd_gpg_uif(const char* args) {
    if (!*args) {
        for (size_t i = 0; i < std::size(kUifKeys); ++i) {
            cdc::serial::Console::printf("%s %s\r\n", kUifKeyShellNames[i], uifShellName(openpgp_get_uif(kUifKeys[i])));
        }
        cdc::serial::Console::printf("OK\r\n");
        return;
    }
    const size_t key = takeShellName(args, kUifKeyShellNames, std::size(kUifKeyShellNames));
    const size_t mode = takeShellName(args, kUifModeShellNames, std::size(kUifModeShellNames));
    const bool confirmed = strcasecmp(args, kUifConfirmToken) == 0;
    if (key == std::size(kUifKeys) || mode == std::size(kUifModes) || (*args && !confirmed)) {
        cdc::serial::Console::printf("Usage: GPG UIF [SIG|DEC|AUT|ATT OFF|CACHED|ON|CACHED_FIXED|FIXED [CONFIRM]]\r\n");
        return;
    }
    switch (uif_change(openpgp_get_uif(kUifKeys[key]), kUifModes[mode])) {
        case UIF_CHANGE_FIXED:
            cdc::serial::Console::printf("ERROR: %s is permanent until GPG RESET\r\n", kUifKeyShellNames[key]);
            return;
        case UIF_CHANGE_LOWERS:
            cdc::serial::Console::printf("ERROR: A mode that asks less often needs the badge: GPG > Settings > Touch policy\r\n");
            return;
        case UIF_CHANGE_INVALID:
            cdc::serial::Console::printf("ERROR: Invalid mode\r\n");
            return;
        case UIF_CHANGE_OK:
            break;
    }
    if (uif_fixed(kUifModes[mode]) && !confirmed) {
        cdc::serial::Console::printf("ERROR: %s stays until GPG RESET, repeat with CONFIRM\r\n", kUifModeShellNames[mode]);
        return;
    }
    if (!openpgp_set_uif(kUifKeys[key], kUifModes[mode])) {
        cdc::serial::Console::printf("ERROR: Failed to store the mode\r\n");
        return;
    }
    cdc::serial::Console::printf("OK: %s %s\r\n", kUifKeyShellNames[key], kUifModeShellNames[mode]);
}

/** \brief Prompt text of a touch the applet waits for. */
static ui::ConfirmView::Icon formatTouchPrompt(const ui::TouchConfirm::Request& request,
                                               char* out, size_t outLen) {
    size_t key = 0;
    while (key + 1 < std::size(kUifKeys) && kUifKeys[key] != request.keyRef) ++key;
    if (request.reason == OPENPGP_TOUCH_RESET) {
        snprintf(out, outLen, "%s", ui::tr("mod_gpg.confirm_reset"));
        return ui::ConfirmView::Icon::WARNING;
    }
    if (request.reason == OPENPGP_TOUCH_UIF_LOWER) {
        snprintf(out, outLen, ui::tr("mod_gpg.touch_lower"), ui::tr(kUifKeyNames[key]));
        return ui::ConfirmView::Icon::WARNING;
    }
    static constexpr const char* kUseKeys[] = {"mod_gpg.touch_sign", "mod_gpg.touch_decrypt",
                                               "mod_gpg.touch_auth", "mod_gpg.touch_attest"};
    static_assert(std::size(kUseKeys) == std::size(kUifKeys));
    snprintf(out, outLen, "%s", ui::tr(kUseKeys[key]));
    return ui::ConfirmView::Icon::QUESTION;
}

/** \brief Prompt of the touch the CCID worker waits for. */
static ui::TouchPrompt& touchPrompt() {
    static ui::TouchPrompt prompt(openpgp_touch(), formatTouchPrompt);
    return prompt;
}

/**
 * \brief Formats a Unix time as UTC "YYYY-MM-DD HH:MM", or "unknown" for 0.
 * \param ts Unix time in seconds, shown as local time.
 * \param buf Output buffer.
 * \param len Size of \p buf.
 */
static void formatUnixTime(uint32_t ts, char* buf, size_t len) {
    if (ts == 0) {
        snprintf(buf, len, "%s", ui::tr("core.unknown"));
        return;
    }
    const time_t t = static_cast<time_t>(ts);
    struct tm tm_v;
    localtime_r(&t, &tm_v);
    strftime(buf, len, "%Y-%m-%d %H:%M", &tm_v);
}

/// Hex digits of a V4 fingerprint with the terminator.
static constexpr size_t kFpHexLen = GPG_FINGERPRINT_LEN * 2 + 1;
/// Hex digits per spelled group, as the grouped fingerprint shows them.
static constexpr uint8_t kFpSpellGroup = 4;
/// Hex digits of the fingerprint the shown detail view spells.
static char s_spelledFp[kFpHexLen];
/// The fingerprint line of the shown detail view.
static ui::LabeledValue s_fpSpell{nullptr, nullptr, s_spelledFp, kFpSpellGroup, ui::SpellMode::HEX};

/**
 * \brief Puts a detail text into s_infoView with its fingerprint line spelled
 *        for speech output.
 * \param text Detail text with a "FP: ..." line; must stay valid while shown.
 */
static void initFingerprintDetail(const char* title, const char* text, const uint8_t fp[GPG_FINGERPRINT_LEN]) {
    fp_to_hex(fp, GPG_FINGERPRINT_LEN, s_spelledFp, sizeof(s_spelledFp));
    s_fpSpell.text = text;
    s_fpSpell.label = ui::tr("mod_gpg.fp");
    s_infoView.init(title, text);
    s_infoView.setAmendedText(text, ui::spellLabeledLine, &s_fpSpell);
}

/**
 * \brief Displays current GPG key status and metadata.
 */
static void showStatus() {
    gpg_status_t status = {};
    if (!gpg_get_status(&status)) {
        s_infoView.init(ui::tr("core.status"), ui::tr("mod_gpg.no_key"));
        ui::ViewStack::instance().push(&s_infoView);
        return;
    }

    char fp_hex[kFpGroupedLen];
    formatFingerprint(status.fingerprint, fp_hex);
    char keyType[16];
    ownKeyType(status, keyType);
    char created[32];
    formatUnixTime(status.created_at, created, sizeof(created));
    EXT_RAM_BSS_ATTR static char detail[512];
    snprintf(detail, sizeof(detail), "%s: %s\n%s: %s\n%s: %s\n%s: %s\n%s: %lu",
             ui::tr("mod_gpg.user_id"), status.user_id, ui::tr("mod_gpg.curve"), keyType,
             ui::tr("mod_gpg.fp"), fp_hex, ui::tr("mod_gpg.created"), created,
             ui::tr("mod_gpg.sign_count"), static_cast<unsigned long>(status.sign_count));
    initFingerprintDetail(ui::tr("core.status"), detail, status.fingerprint);
    ui::ViewStack::instance().push(&s_infoView);
}

static void onWizardName(const char* text);
static void onWizardEmail(const char* text);
static void onWizardCurve(uint16_t index, void*);

/**
 * \brief Starts key-generation wizard flow.
 */
static void wizardStart() {
    memset(&s_wizard, 0, sizeof(s_wizard));
    s_t9Input.init(ui::tr("mod_gpg.name"), nullptr, 63);
    s_t9Input.setOnSave(onWizardName);
    ui::ViewStack::instance().push(&s_t9Input);
}

/**
 * \brief Saves wizard name and opens email step.
 * \param text Entered name.
 */
static void onWizardName(const char* text) {
    strncpy(s_wizard.name, text ? text : "", sizeof(s_wizard.name) - 1);
    s_t9Input.init(ui::tr("mod_gpg.email"), nullptr, 63);
    s_t9Input.setOnSave(onWizardEmail);
    ui::ViewStack::instance().push(&s_t9Input);
}

/**
 * \brief Saves wizard email and opens curve selection.
 * \param text Entered email.
 */
static void onWizardEmail(const char* text) {
    strncpy(s_wizard.email, text ? text : "", sizeof(s_wizard.email) - 1);
    static ui::ListItem curveItems[] = {
        { nullptr, 0, false, nullptr },
        { nullptr, 0, false, nullptr },
    };
    curveItems[0].label = ui::tr("mod_gpg.curve_ed25519");
    curveItems[1].label = ui::tr("mod_gpg.curve_p256");
    s_curveView.init(ui::tr("mod_gpg.curve"), curveItems, 2);
    s_curveView.setOnSelect(onWizardCurve);
    ui::ViewStack::instance().push(&s_curveView);
}

/**
 * \brief Finalizes wizard curve selection and triggers key generation.
 * \param index Selected curve index.
 * \param userData Optional callback context (unused).
 */
static void onWizardCurve(uint16_t index, void*) {
    s_wizard.curve = (index == 0) ? CDC_CURVE_ED25519 : CDC_CURVE_P256;
    // "Name" or "Name <email>"; a user id that does not fit is refused, not cut.
    char user_id[sizeof(s_wizard.name) + sizeof(s_wizard.email) + 3] = {};
    const int len = (s_wizard.email[0] == '\0')
                        ? snprintf(user_id, sizeof(user_id), "%s", s_wizard.name)
                        : snprintf(user_id, sizeof(user_id), "%s <%s>", s_wizard.name,
                                   s_wizard.email);
    if (s_wizard.name[0] == '\0' || len < 0 || static_cast<size_t>(len) >= GPG_USER_ID_MAX ||
        !gpg_set_pending_user_id(user_id)) {
        ui::showToastError(ui::tr("mod_gpg.uid_invalid"));
        ui::ViewStack::instance().popToAnchor(&s_menuView);
        return;
    }
    if (!gpg_generate_key(s_wizard.curve)) {
        LOG_W(TAG, "Key generation from the wizard failed");
    }
    ui::ViewStack::instance().popToAnchor(&s_menuView);
}

/**
 * \brief Shows the own public key as a QR code, without third-party
 *        certifications; `GPG EXPORT` prints the key with them.
 */
static void showExport() {
    if (!openpgp_own_key_exportable()) {
        ui::showInfo(ui::tr("mod_gpg.export"), ui::tr("mod_gpg.key_unsupported"));
        return;
    }
    EXT_RAM_BSS_ATTR static char armored[gpgArmoredSize(kGpgOwnKeyPacketsMax)];
    static char title_buf[GPG_USER_ID_MAX + 8];
    static char detail_buf[160];
    size_t out_len = 0;
    if (!gpgBuildOwnKeyArmored(armored, sizeof(armored), &out_len)) {
        ui::showToastError(ui::tr("core.failed"));
        return;
    }

    gpg_status_t status = {};
    title_buf[0]  = '\0';
    detail_buf[0] = '\0';
    if (gpg_get_status(&status) && status.initialized) {
        strlcpy(title_buf,
                status.user_id[0] ? status.user_id : "(card)",
                sizeof(title_buf));

        char alchemy[KEY_FINGERPRINT_MAX_LEN] = {};
        gpg_alchemy_fingerprint(alchemy, sizeof(alchemy));
        const char* curveName = (status.curve == CDC_CURVE_ED25519) ? "Ed25519" : "P-256";
        snprintf(detail_buf, sizeof(detail_buf), "%s\n%s", curveName, alchemy);
    }

    s_qrView.init(armored,
                  title_buf[0]  ? title_buf  : nullptr,
                  detail_buf[0] ? detail_buf : nullptr);
    ui::ViewStack::instance().push(&s_qrView);
}

/**
 * \brief Confirm callback resetting all GPG key material.
 * \param userData Optional callback context (unused).
 */
static void onResetConfirm(void*) {
    if (!gpg_reset()) {
        LOG_W(TAG, "GPG reset failed");
    }
}

/**
 * \brief Opens reset confirmation dialog.
 */
static void confirmReset() {
    ui::showConfirm(ui::tr("mod_gpg.confirm_reset"), onResetConfirm, nullptr,
                    ui::ConfirmView::Icon::WARNING, nullptr);
}

/**
 * \brief Received-keys list UI state.
 */
static ui::ListView    s_recvListView;
static ui::ListView    s_recvActionView;
EXT_RAM_BSS_ATTR static ui::ListItem s_recvListItems[GpgRecvStore::kMaxKeys + 1];
static ui::ListItem    s_recvActionItems[6];
EXT_RAM_BSS_ATTR static char s_recvListLabels[GpgRecvStore::kMaxKeys][72];
EXT_RAM_BSS_ATTR static gpg_recv_index_entry_t s_recvIndex[GpgRecvStore::kMaxKeys];
static gpg_recv_key_t  s_recvSelectedKey   = {};
EXT_RAM_BSS_ATTR static char s_recvDetailText[640];
EXT_RAM_BSS_ATTR static char s_recvExportBuf[4096];

static void rebuildReceivedList();
static void onReceivedListSelect(uint16_t index, void*);
static void showReceivedDetail();
static void onReceivedActionSelect(uint16_t index, void*);
static void onReceivedSignConfirm(void*);
static void onReceivedDeleteConfirm(void*);

static void showSendKey() {
    if (!openpgp_own_key_exportable()) {
        ui::showInfo(ui::tr("mod_gpg.send"), ui::tr("mod_gpg.key_unsupported"));
        return;
    }
    // Push our own public key to a nearby badge; the framework owns the peer
    // picker, consent, encryption and progress UI.
    static EXT_RAM_BSS_ATTR uint8_t payload[kGpgKeyPayloadMax];
    gpg_status_t status = {};
    if (gpg_get_status(&status) &&
        !gpgUserIdPrintable(status.user_id, strnlen(status.user_id, sizeof(status.user_id)))) {
        // gpgParseKeyPayload on the receiving badge accepts only a printable user ID.
        ui::showInfo(ui::tr("mod_gpg.send"), ui::tr("mod_gpg.send_no_uid"));
        return;
    }
    size_t len = gpgBuildOwnKeyPayload(payload, sizeof(payload));
    if (len == 0) {
        ui::showToastInfo(ui::tr("mod_gpg.no_key"));
        return;
    }
    cdc::msg::MessageTransfer::instance().beginInteractiveSend(
        kGpgKeyMime, payload, static_cast<uint32_t>(len));
}

static void showReceivedKeys() {
    rebuildReceivedList();
    if (s_recvListView.getItemCount() == 0) {
        ui::showInfo(ui::tr("mod_gpg.recv_title"), ui::tr("mod_gpg.recv_none"));
        return;
    }
    ui::ViewStack::instance().push(&s_recvListView);
}

static void rebuildReceivedList() {
    dropStaleCrossSignatures();
    const uint8_t n = GpgRecvStore::instance().listIndex(s_recvIndex, GpgRecvStore::kMaxKeys);
    for (uint8_t i = 0; i < n; ++i) {
        const char* tag = (s_recvIndex[i].sig_len > 0) ? "[x]" : "[ ]";
        std::snprintf(s_recvListLabels[i], sizeof(s_recvListLabels[i]),
                      "%s %s", tag, s_recvIndex[i].user_id);
        s_recvListItems[i] = { s_recvListLabels[i], 0, false,
                               reinterpret_cast<void*>(static_cast<uintptr_t>(i)) };
    }
    s_recvListView.init(ui::tr("mod_gpg.recv_title"), s_recvListItems, n);
    s_recvListView.setOnSelect(onReceivedListSelect);
}

static void onReceivedListSelect(uint16_t, void* userData) {
    const uintptr_t pos = reinterpret_cast<uintptr_t>(userData);
    if (pos >= GpgRecvStore::kMaxKeys ||
        !GpgRecvStore::instance().findKey(s_recvIndex[pos].fingerprint_v4, &s_recvSelectedKey)) {
        return;
    }
    showReceivedDetail();
}

/** \brief Fills the detail text and the action list from s_recvSelectedKey. */
static void fillReceivedDetail() {
    char fp_grouped[kFpGroupedLen];
    formatFingerprint(s_recvSelectedKey.fingerprint_v4, fp_grouped);

    const char* curveName = (s_recvSelectedKey.curve == CDC_CURVE_ED25519)
                                ? ui::tr("mod_gpg.curve_ed25519")
                                : ui::tr("mod_gpg.curve_p256");

    char timeBuf[32];
    formatUnixTime(s_recvSelectedKey.received_at, timeBuf, sizeof(timeBuf));

    std::snprintf(s_recvDetailText, sizeof(s_recvDetailText),
                  "%s\n%s\n%s: %s\n%s: %s\n%s",
                  s_recvSelectedKey.user_id,
                  curveName,
                  ui::tr("mod_gpg.fp"), fp_grouped,
                  ui::tr("mod_gpg.received_at"), timeBuf,
                  s_recvSelectedKey.sig_len > 0
                      ? ui::tr("mod_gpg.recv_signed")
                      : ui::tr("mod_gpg.recv_unsigned"));

    const bool unsigned_key = (s_recvSelectedKey.sig_len == 0);
    s_recvActionItems[0] = { ui::tr("mod_gpg.recv_sign"),     0, false, reinterpret_cast<void*>(1) };
    s_recvActionItems[1] = { ui::tr("mod_gpg.recv_export"),   0, false, reinterpret_cast<void*>(2) };
    s_recvActionItems[2] = { ui::tr("mod_gpg.recv_send_sig"), 0, unsigned_key, reinterpret_cast<void*>(6) };
    s_recvActionItems[3] = { ui::tr("mod_gpg.recv_forward"),  0, false, reinterpret_cast<void*>(4) };
    s_recvActionItems[4] = { ui::tr("mod_gpg.recv_qr"),       0, false, reinterpret_cast<void*>(5) };
    s_recvActionItems[5] = { ui::tr("core.delete"),   0, false, reinterpret_cast<void*>(3) };
    s_recvActionView.init(ui::tr("mod_gpg.recv_details"), s_recvActionItems, 6);
    s_recvActionView.setOnSelect(onReceivedActionSelect);

    initFingerprintDetail(ui::tr("mod_gpg.recv_details"), s_recvDetailText, s_recvSelectedKey.fingerprint_v4);
}

/** \brief Shows the details of s_recvSelectedKey with the action list on top. */
static void showReceivedDetail() {
    fillReceivedDetail();
    ui::ViewStack::instance().push(&s_infoView);
    ui::ViewStack::instance().push(&s_recvActionView);
}

static void onReceivedActionSelect(uint16_t, void* userData) {
    const uintptr_t action = reinterpret_cast<uintptr_t>(userData);
    switch (action) {
        case 1: {
            char question[ui::ConfirmView::MAX_MSG_LEN];
            crossSignQuestion(s_recvSelectedKey, question);
            ui::showConfirm(question, onReceivedSignConfirm, nullptr,
                            ui::ConfirmView::Icon::QUESTION, nullptr);
            break;
        }
        case 2: {
            size_t out_len = 0;
            if (!gpgBuildReceivedKeyArmored(s_recvSelectedKey, s_recvExportBuf,
                                            sizeof(s_recvExportBuf), &out_len)) {
                ui::showToast(ui::tr("mod_gpg.toast_sign_fail"));
                return;
            }
            s_exportView.init(ui::tr("mod_gpg.recv_export_title"), s_recvExportBuf);
            ui::ViewStack::instance().push(&s_exportView);
            break;
        }
        case 3:
            ui::showConfirm(ui::tr("mod_gpg.recv_confirm_del"),
                            onReceivedDeleteConfirm, nullptr,
                            ui::ConfirmView::Icon::WARNING, nullptr);
            break;
        case 4: {
            static EXT_RAM_BSS_ATTR uint8_t payload[kGpgKeyPayloadMax];
            size_t len = gpgBuildRecvKeyPayload(s_recvSelectedKey, payload, sizeof(payload));
            if (len == 0) {
                ui::showToastError(ui::tr("core.failed"));
                return;
            }
            cdc::msg::MessageTransfer::instance().beginInteractiveSend(
                kGpgKeyMime, payload, static_cast<uint32_t>(len));
            break;
        }
        case 5: {
            size_t out_len = 0;
            if (!gpgBuildPublicKeyArmored(s_recvSelectedKey, s_recvExportBuf,
                                          sizeof(s_recvExportBuf), &out_len)) {
                ui::showToastError(ui::tr("core.failed"));
                return;
            }
            s_qrView.init(s_recvExportBuf, s_recvSelectedKey.user_id, nullptr);
            ui::ViewStack::instance().push(&s_qrView);
            break;
        }
        case 6: {
            // Send our cross-signature back to the key's owner; the framework
            // owns the peer picker, consent, encryption and progress UI.
            static EXT_RAM_BSS_ATTR uint8_t payload[kGpgCertPayloadMax];
            dropStaleCrossSignatures();
            const bool found = GpgRecvStore::instance().findKey(s_recvSelectedKey.fingerprint_v4,
                                                                &s_recvSelectedKey);
            size_t len = found ? gpgBuildCertPayload(s_recvSelectedKey, payload, sizeof(payload)) : 0;
            if (len == 0) {
                ui::showToastError(ui::tr("core.failed"));
                return;
            }
            cdc::msg::MessageTransfer::instance().beginInteractiveSend(
                kGpgCertMime, payload, static_cast<uint32_t>(len));
            break;
        }
        default: break;
    }
}

static void onReceivedSignConfirm(void*) {
    const CrossSignResult r = crossSignReceived(
        s_recvSelectedKey, s_recvSelectedKey.flags | kGpgRecvFlagVerified);
    if (r != CrossSignResult::SIGNED) {
        ui::showToastError(ui::tr(crossSignErrorKey(r)));
        return;
    }
    // Refresh local snapshot, detail view, actions and list label.
    GpgRecvStore::instance().findKey(s_recvSelectedKey.fingerprint_v4, &s_recvSelectedKey);
    s_recvActionView.preservePosition();
    fillReceivedDetail();
    rebuildReceivedList();
}

static void onReceivedDeleteConfirm(void*) {
    if (!GpgRecvStore::instance().deleteKey(s_recvSelectedKey.fingerprint_v4)) {
        LOG_W(TAG, "Received key not deleted");
    }
    rebuildReceivedList();
    // Pop ActionView + InfoView back to the list.
    ui::ViewStack::instance().pop();
    ui::ViewStack::instance().pop();
}

/**
 * \brief My-certifications (third-party signatures on our own key) UI state.
 */
static ui::ListView    s_myCertListView;
EXT_RAM_BSS_ATTR static ui::ListItem s_myCertListItems[GpgSelfCertStore::kMaxCerts + 1];
EXT_RAM_BSS_ATTR static char s_myCertLabels[GpgSelfCertStore::kMaxCerts][kGpgIssuerLabelMax];
EXT_RAM_BSS_ATTR static gpg_self_cert_t s_myCertSelected;
EXT_RAM_BSS_ATTR static char s_myCertDetailText[320];

static void rebuildMyCertList();
static void onMyCertListSelect(uint16_t index, void*);
static void onMyCertDeleteConfirm(void*);

static void rebuildMyCertList() {
    dropStaleCrossSignatures();
    auto& store = GpgSelfCertStore::instance();
    auto idxBuf = ::cdc::core::psramAlloc<gpg_self_cert_index_entry_t>(GpgSelfCertStore::kMaxCerts);
    if (!idxBuf) {
        s_myCertListView.init(ui::tr("mod_gpg.mycerts"), s_myCertListItems, 0);
        return;
    }
    uint8_t n = store.listIndex(idxBuf.get(), GpgSelfCertStore::kMaxCerts);
    for (uint8_t i = 0; i < n; ++i) {
        gpg_self_cert_t c = {};
        if (!store.getCert(i, &c)) {
            std::snprintf(s_myCertLabels[i], sizeof(s_myCertLabels[i]), "?");
        } else {
            const char* mark = gpgIssuerName(c) == IssuerName::NONE ? "mod_gpg.unverified_nameless"
                                                                    : "mod_gpg.unverified_tag";
            gpgIssuerLabel(c, ui::tr(mark), s_myCertLabels[i], sizeof(s_myCertLabels[i]));
        }
        s_myCertListItems[i] = { s_myCertLabels[i], 0, false,
                                 reinterpret_cast<void*>(static_cast<uintptr_t>(i)) };
    }
    s_myCertListView.init(ui::tr("mod_gpg.mycerts"), s_myCertListItems, n);
    s_myCertListView.setOnSelect(onMyCertListSelect);
}

static void showMyCertifications() {
    rebuildMyCertList();
    if (s_myCertListView.getItemCount() == 0) {
        ui::showInfo(ui::tr("mod_gpg.mycerts"), ui::tr("mod_gpg.mycerts_none"));
        return;
    }
    ui::ViewStack::instance().push(&s_myCertListView);
}

static void onMyCertListSelect(uint16_t, void* userData) {
    const uint8_t pos = static_cast<uint8_t>(reinterpret_cast<uintptr_t>(userData));
    if (!GpgSelfCertStore::instance().getCert(pos, &s_myCertSelected)) {
        return;
    }

    char timeBuf[32];
    formatUnixTime(s_myCertSelected.received_at, timeBuf, sizeof(timeBuf));

    const char* mark = gpgIssuerName(s_myCertSelected) == IssuerName::NONE ? "mod_gpg.unverified_no_name"
                                                                           : "mod_gpg.unverified_claim";
    gpgIssuerDetail(s_myCertSelected, ui::tr(mark), ui::tr("mod_gpg.fp"), ui::tr("mod_gpg.user_id"),
                    s_myCertDetailText, sizeof(s_myCertDetailText));
    const size_t used = std::strlen(s_myCertDetailText);
    std::snprintf(s_myCertDetailText + used, sizeof(s_myCertDetailText) - used, "\n%s: %s",
                  ui::tr("mod_gpg.received_at"), timeBuf);

    // Show the certification details first; deleting is a context-menu action
    // (key 3) on that view, so the user reads the info before any delete prompt.
    initFingerprintDetail(ui::tr("mod_gpg.mycerts_details"), s_myCertDetailText, s_myCertSelected.issuer_fp_v4);
    s_infoView.setHint("[3] Delete  [N] Back");
    s_infoView.setOnMenu([](void*) {
        ui::showConfirm(ui::tr("mod_gpg.mycerts_confirm_del"),
                        onMyCertDeleteConfirm, nullptr,
                        ui::ConfirmView::Icon::WARNING, nullptr);
    }, nullptr);
    ui::ViewStack::instance().push(&s_infoView);
}

static void onMyCertDeleteConfirm(void*) {
    if (!GpgSelfCertStore::instance().deleteCert(s_myCertSelected.issuer_fp_v4)) {
        LOG_W(TAG, "Certification not deleted");
    }
    rebuildMyCertList();
    ui::ViewStack::instance().pop();  // close the details view, back to the list
}

/**
 * \brief Returns singleton GPG module instance.
 * \return Module singleton reference.
 */
GpgModule& GpgModule::instance() {
    static GpgModule inst;
    return inst;
}

/**
 * \brief Initializes GPG module resources and slot assignments.
 * \return `true` if initialization succeeded.
 */
bool GpgModule::init() {
    LOG_I(TAG, "Initializing GPG module");
    registerStrings();
    static const scard_mgmt_app_t kApp = {"openpgp", "OpenPGP", "mod_gpg", SCARD_MGMT_CAP_OPENPGP,
                                          openpgp_try_factory_reset};
    scard_mgmt_register_app(&kApp);

    core::ModuleRegistry::instance().registerModule(this);
    if (!slotRange_.hasEcc) {
        core::ModuleRegistry::instance().reportModuleError(getName(), "GPG slot range missing");
        state_ = core::ServiceState::ERROR;
        return false;
    }
    gpg_storage_set_slot_range(slotRange_.eccStart, slotRange_.eccEnd);
    if (slotRange_.hasRmem) {
        gpg_storage_set_rmem_range(slotRange_.rmemStart, slotRange_.rmemEnd);
    }
    core::TropicSlotMap::SlotRange rsaRange = {};
    if (core::TropicSlotMap::instance().getRangeByName(
            "mod_gpg_rsa", core::TropicSlotMap::SlotType::RMEM, &rsaRange)) {
        gpg_storage_set_rsa_slot_range(rsaRange.start, rsaRange.end);
    }
    if (!gpg_storage_ready()) {
        core::ModuleRegistry::instance().reportModuleError(getName(), "GPG slot range invalid");
        state_ = core::ServiceState::ERROR;
        return false;
    }
    core::ModuleRegistry::instance().clearModuleErrorByName(getName());

    state_ = core::ServiceState::INITIALIZED;
    return true;
}

/**
 * \brief The OpenPGP AUT key for plugin SSH logins (host_key_* API). The key
 *        is cached per openpgp_state_generation(); the PW1 block state is read
 *        on every listing.
 */
class GpgSshKeys : public core::ISshKeySource {
public:
    bool sshKeys(core::SshKey* out, size_t cap, size_t& count) override {
        count = 0;
        const uint32_t generation = openpgp_state_generation();
        if (!cacheValid_ || generation != cacheGeneration_) {
            core::SshKey key;
            const int found = openpgp_ssh_aut_key(&key);
            if (found < 0) return false;
            cached_ = key;
            hasKey_ = found > 0;
            cacheGeneration_ = generation;
            cacheValid_ = true;
        }
        if (hasKey_ && cap > 0) {
            out[0] = cached_;
            out[0].pinBlocked = pin_storage_openpgp_pw1_retries() == 0;
            count = 1;
        }
        return true;
    }

    bool usbRequestPending() override {
        return openpgp_touch().waiting();
    }

    core::SshSignStatus sshSign(const core::SshKey& key, const char* pin, const uint8_t* msg,
                                size_t len, core::SshSignature& out, uint8_t& retriesLeft) override {
        out = {};
        return openpgp_ssh_aut_sign(key.pub, pin, msg, len, out.sig, &retriesLeft);
    }

private:
    bool cacheValid_ = false;
    bool hasKey_ = false;
    uint32_t cacheGeneration_ = 0;
    core::SshKey cached_;
};

static GpgSshKeys s_sshKeys;

/**
 * \brief Starts GPG module: USB CCID interface, shell commands, the
 *        message-transfer handlers and the SSH key source.
 * \return `true` if start transition succeeded.
 */
bool GpgModule::start() {
    if (state_ != core::ServiceState::INITIALIZED &&
        state_ != core::ServiceState::STOPPED) {
        return false;
    }

    if (!openpgp_init()) {
        core::ModuleRegistry::instance().reportModuleError(getName(), "OpenPGP init failed");
    }
    usbAcquired_ = scard_usb_acquire();
    if (!usbAcquired_) {
        LOG_W(TAG, "CCID interface unavailable, OpenPGP applet inactive");
    } else if (!scard_register_applet(openpgp_applet(), true)) {
        // Default applet: pre-SELECT traffic keeps hitting OpenPGP so the SW
        // behavior towards scdaemon stays identical to the single-applet wiring.
        core::ModuleRegistry::instance().reportModuleError(getName(), "Applet registration failed");
    }
    registerCommands();
    cdc::msg::MessageTransfer::instance().registerHandler(
        kGpgKeyMime, "mod_gpg.key_received", deliverGpgKey, {}, []() {
            showReceivedKeys();
            return true;
        });
    cdc::msg::MessageTransfer::instance().registerHandler(
        kGpgCertMime, "mod_gpg.cert_received", deliverGpgCert, {}, []() {
            showMyCertifications();
            return true;
        });
    core::ServiceRegistry::instance().provide<core::ISshKeySource>(core::ServiceType::SSH_KEY_GPG,
                                                                   &s_sshKeys);

    state_ = core::ServiceState::STARTED;
    return true;
}

/**
 * \brief Stops GPG module and withdraws the CCID interface, shell commands,
 *        message-transfer handlers and the SSH key source.
 */
void GpgModule::stop() {
    core::ServiceRegistry::instance().withdraw<core::ISshKeySource>(core::ServiceType::SSH_KEY_GPG,
                                                                    &s_sshKeys);
    cdc::msg::MessageTransfer::instance().unregisterHandler(kGpgKeyMime);
    cdc::msg::MessageTransfer::instance().unregisterHandler(kGpgCertMime);
    cdc::serial::getCommandRegistry().unregisterModule(CMD_MODULE);
    if (usbAcquired_) {
        scard_unregister_applet("openpgp");
        scard_usb_release();
        usbAcquired_ = false;
    }
    touchPrompt().hide();
    hideExportPrompt();
    state_ = core::ServiceState::STOPPED;
}

/**
 * \brief Waits for an OpenPGP APDU in progress and keeps the applet from
 *        running again.
 */
void GpgModule::quiesce() {
    if (usbAcquired_) scard_unregister_applet("openpgp");
}

/**
 * \brief Shows the touch confirmations the OpenPGP applet waits for.
 * \param nowMs Unused.
 */
void GpgModule::onTick(uint32_t /*nowMs*/) {
    touchPrompt().tick();
    tickExportPrompt();
}

/** \brief Ends the cache window of the last touch. */
void GpgModule::onLock() { openpgp_touch().forgetTouch(); }

/**
 * \brief Stores slot range assigned by module registry.
 * \param range Slot assignment.
 */
void GpgModule::setSlotRange(const core::IModule::SlotRange& range) {
    slotRange_ = range;
}

/**
 * \brief Declares slot requirements for GPG module.
 * \return Slot request descriptor.
 */
core::IModule::SlotRequest GpgModule::getSlotRequest() const {
    core::IModule::SlotRequest req = {};
    req.mapName = getName();
    req.minEccSlots = 4;
    req.minRmemSlots = 3;
    return req;
}

/**
 * \brief Provides main-menu entry for GPG module.
 * \param items Output menu item array.
 * \param maxItems Maximum writable entries.
 * \return Number of populated menu items.
 */
uint8_t GpgModule::getMenuItems(core::ModuleMenuItem* items, uint8_t maxItems) {
    if (!items || maxItems == 0) return 0;
    items[0] = {ui::tr("mod_gpg.title"), 60, []() -> ui::IView* {
        if (!s_viewsInitialized) {
            s_menuView.setOnSelect(onMenuSelect);
            s_viewsInitialized = true;
        }
        if (!GpgModule::instance().slotRange_.hasEcc || !GpgModule::instance().slotRange_.hasRmem) {
            ui::showToastError(ui::tr("mod_gpg.slot_error"));
            return nullptr;
        }
        rebuildMenu();
        return &s_menuView;
    }, nullptr, getName(), core::MenuLocation::MAIN_MENU, nullptr, "tool.gpg"};
    return 1;
}

} // namespace cdc::mod_gpg

/**
 * \brief Registers GPG module initializer in global registry.
 */
extern "C" void mod_gpg_register() {
    cdc::core::ModuleRegistry::instance().registerInitializer([]() {
        auto& module = cdc::mod_gpg::GpgModule::instance();
        module.init();
    });
}
