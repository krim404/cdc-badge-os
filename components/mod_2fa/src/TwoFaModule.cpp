#include "mod_2fa/TwoFaModule.h"
#include "mod_2fa/OathStore.h"
#include "mod_2fa/ble_chalresp.h"
#include "OathApplet.h"
#include "OtpApplet.h"
#include "OtpSlots.h"
#include "cdc_scard/applet.h"
#include "cdc_scard/mgmt.h"
#include "cdc_scard/scard_usb.h"
#include "cdc_core/ModuleRegistry.h"
#include "cdc_core/ServiceRegistry.h"
#include "cdc_core/feedback_report.h"
#include "cdc_core/StringUtils.h"
#include "cdc_core/Cp437.h"
#include "cdc_core/TropicStorage.h"
#include "cdc_ui/A11yAnnouncer.h"
#include "cdc_ui/BackupImport.h"
#include "cdc_core/IKeyboardProvider.h"
#include "cdc_ui/I18n.h"
#include "cdc_ui/LayoutSetting.h"
#include "cdc_ui/TextCapture.h"
#include "cdc_ui/ViewStack.h"
#include "cdc_views/ContextMenuView.h"
#include "cdc_views/ListView.h"
#include "cdc_views/T9InputView.h"
#include "cdc_views/ToastView.h"
#include "cdc_views/TypingHost.h"
#include "cdc_views/RenderHelpers.h"
#include "cdc_hal/IDisplay.h"
#include "cdc_hal/IRtc.h"
#include "serial_cmd/ICommandRegistry.h"
#include "serial_cmd/SubCommand.h"
#include "serial_cmd/Console.h"
#include "cdc_log.h"
#include "esp_attr.h"
#include "cJSON.h"
#include "mbedtls/platform_util.h"
#include <goodisplay/gdey029T94.h>
#include <cctype>
#include <cerrno>
#include <climits>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <strings.h>
#include <new>
#include <string>

static const char* TAG = "2FA";

namespace cdc::mod_2fa {
// Defined in OathBackend.cpp: wires the YKOATH applet to OathStore.
void oath_backend_install();
// Defined in OathBackend.cpp: YKOATH RESET without a prompt, also while the
// module is stopped. True when every TOTP and HOTP account, the device salt and
// the access key are gone and no slot of the 2FA range is unreadable.
bool oath_reset();
// Defined in OathBackend.cpp: shows the prompt the applet waits for. Main task.
void oath_backend_tick();
// Defined in OathBackend.cpp: removes a shown confirmation prompt. Main task.
void oath_backend_hide_prompt();
// Defined in OathBackend.cpp: asks for a use or a change of an OTP slot, a
// challenge within the challenge-response timeout of the management applet.
// CCID worker.
bool otp_confirm(OtpConfirm what, uint8_t slot);
}

namespace cdc::mod_2fa {

constexpr ui::I18nEntry kStrings[] = {
    {"mod_2fa.title",         "2FA"},
    {"mod_2fa.add_account",   "Add Account"},
    {"mod_2fa.account_name",  "Account Name"},
    {"mod_2fa.secret",        "Secret (Base32)"},
    {"mod_2fa.secret_keep",   "Empty keeps secret"},
    {"mod_2fa.issuer",        "Issuer (optional)"},
    {"mod_2fa.digits",        "Digits"},
    {"mod_2fa.algorithm",     "Algorithm"},
    {"mod_2fa.period",        "Period"},
    {"mod_2fa.code",          "Code"},
    {"mod_2fa.time_invalid",  "Time not set"},
    {"mod_2fa.clock_set",     "Clock set"},
    {"mod_2fa.invalid_input", "Invalid input"},
    {"mod_2fa.hint_menu",     "[3] Menu  [N] Back"},
    {"mod_2fa.hint_type",     "[Y] Type  [3] Menu  [N] Back"},
    {"mod_2fa.hint_type_host", "[Y] Type: %s  [3] Menu"},
    {"mod_2fa.next_code",     "Next code"},
    {"mod_2fa.no_keyboard",   "No keyboard connected"},
    {"mod_2fa.type",          "Type"},
    {"mod_2fa.counter",       "Counter"},
    {"mod_2fa.touch",         "Touch confirm"},
    {"mod_2fa.touch_on",      "Required"},
    {"mod_2fa.touch_off",     "Not required"},
    {"mod_2fa.cr_confirm",    "Allow challenge-response?"},
    {"mod_2fa.touch_confirm", "Release code for %s?"},
    {"mod_2fa.confirm_reset", "Reset OATH? Erases all TOTP and HOTP accounts."},
    {"mod_2fa.confirm_rename", "Rename %s to %s?"},
    {"mod_2fa.confirm_first_key", "Let the computer set an OATH password?"},
    {"mod_2fa.confirm_delete", "Delete 2FA account %s?"},
    {"mod_2fa.confirm_replace", "Replace 2FA account %s?"},
    {"mod_2fa.confirm_otp_delete", "Delete OTP slot %u?"},
    {"mod_2fa.confirm_otp_write", "Overwrite OTP slot %u?"},
    {"mod_2fa.confirm_otp_update", "Change settings and access code of OTP slot %u?"},
    {"mod_2fa.confirm_otp_swap", "Swap OTP slots 1 and 2?"},
    {"mod_2fa.cr_entry",      "Challenge-Response"},
    {"mod_2fa.usb_cr",        "USB slot 2"},
    {"mod_2fa.usb_cr_on",     "Designate"},
    {"mod_2fa.usb_cr_off",    "No"},
    {"mod_2fa.static_password", "Static password"},
};

static void registerStrings() {
    ui::I18n::instance().registerEnglishTable(kStrings, std::size(kStrings));
}

/** \brief Serial command handlers for 2FA module. */

static constexpr const char* CMD_MODULE = "totp";
static constexpr size_t SECRET_B32_LEN = 128;

using cdc::core::skipSpaces;
using cdc::core::nextToken;

/// Largest integer a JSON number (double) carries exactly.
static constexpr double kMaxJsonInteger = 9007199254740992.0;  // 2^53
/// Entry flag bits a backup may carry; they are the low bits, so this is also the largest value.
static constexpr uint8_t kKnownFlags = OathFlag::TOUCH_REQUIRED | OathFlag::USB_CR_SLOT;

/**
 * \brief Parses a whole unsigned decimal token.
 * \param token Digits only, no sign, no trailing text.
 * \param max Largest accepted value.
 * \param out Receives the value.
 * \return `true` when the token is a number in `[0, max]`.
 */
static bool parseUnsigned(const char* token, unsigned long long max, unsigned long long* out) {
    if (!token || !std::isdigit(static_cast<unsigned char>(token[0]))) return false;
    errno = 0;
    char* end = nullptr;
    unsigned long long v = strtoull(token, &end, 10);
    if (errno != 0 || *end != '\0' || v > max) return false;
    *out = v;
    return true;
}

/**
 * \brief Parses an algorithm name; an empty token means SHA1.
 * \param token `sha1`, `sha256` or `sha512`.
 * \param out Receives the `OathAlgorithm` value.
 * \return `false` for any other token.
 */
static bool parseAlgo(const char* token, uint8_t* out) {
    if (!token || !*token) {
        *out = static_cast<uint8_t>(OathAlgorithm::SHA1);
        return true;
    }
    if (strcasecmp(token, "sha1") == 0) *out = static_cast<uint8_t>(OathAlgorithm::SHA1);
    else if (strcasecmp(token, "sha256") == 0) *out = static_cast<uint8_t>(OathAlgorithm::SHA256);
    else if (strcasecmp(token, "sha512") == 0) *out = static_cast<uint8_t>(OathAlgorithm::SHA512);
    else return false;
    return true;
}

/**
 * \brief Parses an entry-type name.
 * \param token `totp`, `hotp` or `cr`.
 * \param out Receives the `OathType` value.
 * \return `false` for any other token.
 */
static bool parseType(const char* token, uint8_t* out) {
    if (!token) return false;
    if (strcasecmp(token, "totp") == 0) *out = static_cast<uint8_t>(OathType::TOTP);
    else if (strcasecmp(token, "hotp") == 0) *out = static_cast<uint8_t>(OathType::HOTP);
    else if (strcasecmp(token, "cr") == 0) *out = static_cast<uint8_t>(OathType::CR);
    else return false;
    return true;
}

/**
 * \brief Resolves a displayed list index to the logical OATH slot number.
 * \param index UI list index.
 * \param slotOut Output logical slot.
 * \return `true` if a matching slot was found.
 */
static bool findSlotByIndex(uint16_t index, uint16_t* slotOut) {
    if (!slotOut) return false;
    auto& store = OathStore::instance();
    if (!store.hasSlotRange()) return false;
    struct Ctx {
        uint16_t target;
        uint16_t current;
        uint16_t slot;
        bool found;
    } ctx = { index, 0, 0, false };

    auto cb = [](uint16_t slot, const cdc::core::TropicStorage::CacheEntry&, void* user) {
        auto* c = static_cast<Ctx*>(user);
        if (c->found) return;
        uint16_t logical = 0;
        if (!OathStore::instance().toLogicalSlot(slot, &logical)) return;
        if (c->current == c->target) {
            c->slot = logical;
            c->found = true;
            return;
        }
        c->current++;
    };

    cdc::core::TropicStorage::instance().forEachSlot(
        store.moduleId(),
        store.rmemStart(),
        store.rmemEnd(),
        cb, &ctx);

    if (!ctx.found) return false;
    *slotOut = ctx.slot;
    return true;
}

/**
 * \brief Names the shell transport of the running command in a report.
 */
static const char* shellTransport() {
    return console_input_route() == CONSOLE_ROUTE_HOOK ? "BLE" : "USB";
}

/**
 * \brief Reports a code or response the shell hands to the host.
 */
static void reportShellCode(feedback_service_t service, bool ok) {
    feedback_report_detail(service, FEEDBACK_OP_CODE, ok ? FEEDBACK_OK : FEEDBACK_FAILED,
                           shellTransport());
}

/**
 * \brief Serial command handler printing all configured OATH entries.
 * \param args Unused command arguments.
 */
static void cmd_totp_list(const char* args) {
    (void)args;
    if (!OathStore::instance().hasSlotRange()) {
        cdc::serial::Console::printf("ERROR: slot map not configured\r\n");
        return;
    }
    struct ListCtx {
        uint16_t idx;
    } ctx = {0};
    auto cb = [](uint16_t slot, const cdc::core::TropicStorage::CacheEntry& entry, void* user) {
        auto* c = static_cast<ListCtx*>(user);
        uint16_t logical = 0;
        if (!OathStore::instance().toLogicalSlot(slot, &logical)) return;
        OathMeta account = {};
        strncpy(account.name, entry.name, sizeof(account.name) - 1);
        const char* typeStr = "?";
        if (OathStore::instance().readMeta(logical, &account)) {
            switch (static_cast<OathType>(account.type)) {
                case OathType::HOTP: typeStr = "HOTP"; break;
                case OathType::CR:   typeStr = "CR";   break;
                default:             typeStr = "TOTP"; break;
            }
        }
        char name[sizeof(account.name)];
        cdc::core::copyTerminalSafe(account.name, name, sizeof(name));
        cdc::serial::Console::printf("%u: %s [%s] (slot %u)\r\n", c->idx, name, typeStr, logical);
        c->idx++;
    };

    cdc::core::TropicStorage::instance().forEachSlot(
        OathStore::instance().moduleId(),
        OathStore::instance().rmemStart(),
        OathStore::instance().rmemEnd(),
        cb, &ctx);

    if (ctx.idx == 0) {
        cdc::serial::Console::printf("(no entries)\r\n");
    }
}

/**
 * \brief Serial command handler adding an OATH entry from tokens.
 * \param args Command arguments
 *        (`<type> <name> <secret> [issuer] [digits] [period] [algo] [counter]`).
 */
static void cmd_totp_add(const char* args) {
    static const char* usage =
        "Usage: TOTP ADD <type:totp|hotp|cr> <name> <secret> [issuer] [digits] [period] [algo] [counter]\r\n";
    char typeBuf[8] = {};
    char name[OathStore::NAME_LEN + 1] = {};
    char secret[SECRET_B32_LEN] = {};
    char issuer[OathStore::ISSUER_LEN + 1] = {};
    char digitsBuf[8] = {};
    char periodBuf[8] = {};
    char algoBuf[8] = {};
    char counterBuf[24] = {};

    const char* p = nextToken(args, typeBuf, sizeof(typeBuf));
    p = nextToken(p, name, sizeof(name));
    p = nextToken(p, secret, sizeof(secret));
    p = nextToken(p, issuer, sizeof(issuer));
    p = nextToken(p, digitsBuf, sizeof(digitsBuf));
    p = nextToken(p, periodBuf, sizeof(periodBuf));
    p = nextToken(p, algoBuf, sizeof(algoBuf));
    p = nextToken(p, counterBuf, sizeof(counterBuf));
    if (!p || !*typeBuf || !*name || !*secret) {
        mbedtls_platform_zeroize(secret, sizeof(secret));
        cdc::serial::Console::printf(p ? "%s" : "ERROR: argument too long\r\n%s", usage);
        return;
    }

    uint8_t type = 0;
    uint8_t algo = 0;
    unsigned long long digits = OathStore::DEFAULT_DIGITS;
    unsigned long long period = OathStore::DEFAULT_PERIOD;
    unsigned long long counter = 0;
    if (!parseType(typeBuf, &type) || !parseAlgo(algoBuf, &algo) ||
        (digitsBuf[0] && !parseUnsigned(digitsBuf, UINT8_MAX, &digits)) ||
        (periodBuf[0] && !parseUnsigned(periodBuf, UINT32_MAX, &period)) ||
        (counterBuf[0] && !parseUnsigned(counterBuf, UINT64_MAX, &counter))) {
        mbedtls_platform_zeroize(secret, sizeof(secret));
        cdc::serial::Console::printf("ERROR: invalid argument\r\n%s", usage);
        return;
    }

    bool ok = OathStore::instance().addAccount(
        type,
        name,
        issuer[0] ? issuer : nullptr,
        secret,
        static_cast<uint8_t>(digits),
        static_cast<uint32_t>(period),
        algo,
        counter
    );
    mbedtls_platform_zeroize(secret, sizeof(secret));
    cdc::serial::Console::printf(ok ? "OK\r\n" : "ERROR\r\n");
}

/**
 * \brief Serial command handler deleting an OATH entry by index.
 * \param args Command arguments (`<index>`).
 */
static void cmd_totp_del(const char* args) {
    if (!args || !*args) {
        cdc::serial::Console::printf("Usage: TOTP DEL <index>\r\n");
        return;
    }
    unsigned long index = 0;
    uint16_t slot = 0;
    if (!cdc::serial::parseNumberArg(args, OathStore::MAX_ENTRIES, index) ||
        !findSlotByIndex(static_cast<uint16_t>(index), &slot)) {
        cdc::serial::Console::printf("ERROR: index not found\r\n");
        return;
    }
    bool ok = OathStore::instance().deleteAccount(slot);
    cdc::serial::Console::printf(ok ? "OK\r\n" : "ERROR\r\n");
}

/**
 * \brief Serial command handler generating one code by index.
 *
 * For HOTP entries this advances and persists the moving counter.
 *
 * \param args Command arguments (`<index>`).
 */
static void cmd_totp_get(const char* args) {
    if (!args || !*args) {
        cdc::serial::Console::printf("Usage: TOTP GET <index>\r\n");
        return;
    }
    unsigned long index = 0;
    uint16_t slot = 0;
    if (!cdc::serial::parseNumberArg(args, OathStore::MAX_ENTRIES, index) ||
        !findSlotByIndex(static_cast<uint16_t>(index), &slot)) {
        cdc::serial::Console::printf("ERROR: index not found\r\n");
        return;
    }
    OathMeta account = {};
    if (!OathStore::instance().readMeta(slot, &account)) {
        cdc::serial::Console::printf("ERROR: read failed\r\n");
        return;
    }
    char code[9] = {};
    if (account.type == static_cast<uint8_t>(OathType::CR)) {
        cdc::serial::Console::printf("ERROR: CR entries have no code\r\n");
        return;
    }
    int remaining = OathStore::instance().generateCode(slot, code, sizeof(code));
    reportShellCode(FEEDBACK_SVC_OATH, remaining >= 0);
    if (remaining < 0) {
        cdc::serial::Console::printf(account.type == static_cast<uint8_t>(OathType::TOTP)
                                         ? "ERROR: time not valid\r\n" : "ERROR\r\n");
        return;
    }
    char issuer[sizeof(account.issuer)];
    cdc::core::copyTerminalSafe(account.issuer, issuer, sizeof(issuer));
    if (account.type == static_cast<uint8_t>(OathType::HOTP)) {
        // account.counter is the pre-increment value (read before generateCode ran);
        // it is the moving factor that produced the displayed code.
        if (issuer[0]) {
            cdc::serial::Console::printf("%s (counter %llu) [%s]\r\n", code,
                                         static_cast<unsigned long long>(account.counter), issuer);
        } else {
            cdc::serial::Console::printf("%s (counter %llu)\r\n", code,
                                         static_cast<unsigned long long>(account.counter));
        }
        return;
    }
    if (issuer[0]) {
        cdc::serial::Console::printf("%s (%ds) [%s]\r\n", code, remaining, issuer);
    } else {
        cdc::serial::Console::printf("%s (%ds)\r\n", code, remaining);
    }
}

/**
 * \brief Decodes a hex string into bytes.
 * \param hex Null-terminated hex text (even number of nibbles, no separators).
 * \param out Output byte buffer.
 * \param outMax Output capacity.
 * \return Number of decoded bytes, or `-1` on malformed input or overflow.
 */
static int hexDecode(const char* hex, uint8_t* out, size_t outMax) {
    if (!hex || !out) return -1;
    size_t len = strlen(hex);
    if (len == 0 || (len % 2) != 0) return -1;
    size_t count = len / 2;
    if (count > outMax) return -1;

    auto nibble = [](char c) -> int {
        if (c >= '0' && c <= '9') return c - '0';
        if (c >= 'a' && c <= 'f') return c - 'a' + 10;
        if (c >= 'A' && c <= 'F') return c - 'A' + 10;
        return -1;
    };
    for (size_t i = 0; i < count; i++) {
        int hi = nibble(hex[i * 2]);
        int lo = nibble(hex[i * 2 + 1]);
        if (hi < 0 || lo < 0) return -1;
        out[i] = static_cast<uint8_t>((hi << 4) | lo);
    }
    return static_cast<int>(count);
}

/**
 * \brief Serial command computing a raw challenge-response for a named CR entry.
 *
 * Looks up the CR entry by name, computes `HMAC(secret, challenge)` using the
 * entry's algorithm (SHA1 or SHA256), and prints the hex response. The serial
 * path is trusted (AUTH-gated) and does not require a touch confirmation.
 *
 * \param args Command arguments (`<name> <hex-challenge>`).
 */
static void cmd_chalresp(const char* args) {
    static constexpr size_t kChallengeMax = 128;
    char name[OathStore::NAME_LEN + 1] = {};
    char hexBuf[2 * kChallengeMax + 1] = {};

    // The shell line is CP437, account names are UTF-8.
    const std::string utf8 = cdc::core::cp437::toUtf8(args);
    const char* p = nextToken(utf8.c_str(), name, sizeof(name));
    if (!p || !*name) {
        cdc::serial::Console::printf("Usage: CHALRESP <name> <hex-challenge>\r\n");
        return;
    }
    p = nextToken(p, hexBuf, sizeof(hexBuf));
    if (!p) {
        cdc::serial::Console::printf("ERROR: challenge too long (max %u bytes)\r\n",
                                     static_cast<unsigned>(kChallengeMax));
        return;
    }
    if (!*hexBuf) {
        cdc::serial::Console::printf("Usage: CHALRESP <name> <hex-challenge>\r\n");
        return;
    }

    uint8_t challenge[kChallengeMax] = {};
    int clen = hexDecode(hexBuf, challenge, sizeof(challenge));
    if (clen < 0) {
        cdc::serial::Console::printf("ERROR: invalid hex challenge\r\n");
        return;
    }

    uint8_t response[cdc::core::IChallengeResponder::MAX_RESPONSE_LEN] = {};
    int rlen = OathStore::instance().challengeResponse(
        name, challenge, static_cast<size_t>(clen), response, nullptr);
    reportShellCode(FEEDBACK_SVC_HMAC, rlen > 0);
    if (rlen <= 0) {
        cdc::serial::Console::printf("ERROR: no CR entry named '%s'\r\n", name);
        return;
    }

    char hexOut[2 * cdc::core::IChallengeResponder::MAX_RESPONSE_LEN + 1] = {};
    for (int i = 0; i < rlen; i++) {
        snprintf(hexOut + i * 2, 3, "%02x", response[i]);
    }
    cdc::serial::Console::printf("%s\r\n", hexOut);
}

/**
 * \brief Sub-command table for the TOTP serial command group.
 */
static const cdc::serial::SubCommand kTotpSubs[] = {
    {"LIST", "",                                                "List all 2FA entries",        cmd_totp_list},
    {"ADD",  "<type> <name> <secret> [issuer] [digits] [period] [algo] [counter]","Add 2FA entry", cmd_totp_add},
    {"DEL",  "<index>",                                         "Delete 2FA entry by index",   cmd_totp_del},
    {"GET",  "<index>",                                         "Generate code by index",      cmd_totp_get},
    {nullptr, nullptr, nullptr, nullptr},
};

static void cmd_totp(const char* args) {
    // The shell line is CP437, account names and issuers are UTF-8.
    std::string utf8 = cdc::core::cp437::toUtf8(args);
    cdc::serial::dispatchSubCommand("TOTP", utf8.c_str(), kTotpSubs);
    mbedtls_platform_zeroize(utf8.data(), utf8.size());
}

/**
 * \brief Registers serial commands exposed by the 2FA module.
 */
static void registerCommands() {
    auto& reg = cdc::serial::getCommandRegistry();
    reg.registerCommand({"TOTP",
                         "2FA authenticator: LIST/ADD/DEL/GET (TOTP+HOTP)",
                         cmd_totp, CMD_MODULE, true, kTotpSubs, true});
    reg.registerCommand({"CHALRESP",
                         "Challenge-response: <name> <hex-challenge> (CR entries)",
                         cmd_chalresp, CMD_MODULE, true, nullptr});
}

/** \brief OATH code detail view implementation. */

/** \brief Forward declaration for edit wizard entry point. */
static void wizardEdit(uint16_t slot);
/** \brief Forward declaration: context menu of the code view. */
static void showCodeMenu();

class OathCodeView : public ui::ViewBase {
public:
    /**
     * \brief Initializes the code view for a specific account slot.
     * \param slot Logical OATH slot.
     * \param name Account display name.
     */
    void init(uint16_t slot, const char* name) {
        slot_ = slot;
        strncpy(name_, name ? name : "", sizeof(name_) - 1);
        name_[sizeof(name_) - 1] = '\0';
        issuer_[0] = '\0';
        generated_ = false;
        dirty_ = true;
    }

    /**
     * \brief Refreshes code state when the view is entered. A HOTP entry
     *        consumes exactly one counter value here, starting with the
     *        stored counter (0 for a fresh entry, RFC 4226 section 5.2).
     * \param context Optional enter context (unused).
     */
    void onEnter(void* context) override {
        (void)context;
        generated_ = false;
        updateCode();
        if (isTotp_ && !timeValid_) {
            ui::showToastError(ui::tr("mod_2fa.time_invalid"));
        }
        dirty_ = true;
    }

    /**
     * \brief Refreshes code state when the view resumes. A HOTP entry keeps
     *        its counter and shows that counter's code with the stored secret
     *        (a secret changed in the edit wizard shows at once); only "Next
     *        code" in the context menu advances the counter.
     *
     * Invariant: onResume is also invoked by modal dismissal, so it must not
     * show a modal (toast) itself. The time-invalid state is rendered inline.
     */
    void onResume() override {
        updateCode();
        dirty_ = true;
    }

    /**
     * \brief Updates the TOTP countdown/code once per second.
     *
     * HOTP entries are not regenerated on tick: their code is counter-based and
     * advancing it would consume counters silently.
     *
     * \param nowMs Current uptime in milliseconds.
     */
    void onTick(uint32_t nowMs) override {
        if (!isTotp_) return;
        if (nowMs - lastUpdateMs_ >= 1000) {
            lastUpdateMs_ = nowMs;
            char before[sizeof(code_)];
            memcpy(before, code_, sizeof(before));
            updateCode();
            if (memcmp(before, code_, sizeof(before)) != 0) {
                ui::A11yAnnouncer::instance().requestFocusAnnouncement();
            }
            mbedtls_platform_zeroize(before, sizeof(before));
            markDirty();
        }
    }

    /**
     * \brief Renders account metadata, code, and validity/progress UI.
     * \param partial `true` for partial redraw, `false` for full redraw.
     */
    void render(bool partial) override {
        auto* display = hal::getDisplayInstance();
        if (!display) return;

        auto* gfx = static_cast<Gdey029T94*>(display->getNativeHandle());
        if (!gfx) return;

        if (!partial) {
            gfx->fillScreen(EPD_WHITE);
        }

        gfx->setTextColor(EPD_BLACK);
        gfx->setTextSize(1);
        gfx->setCursor(8, 6);
        cdc::ui::render::printText(gfx, ui::tr("mod_2fa.code"));
        gfx->drawFastHLine(0, 22, display->getWidth(), EPD_BLACK);
        cdc::ui::render::drawFooterBar(gfx, display->getWidth(), display->getHeight(), nullptr,
                                       getFooterHint(), false);
        gfx->setTextColor(EPD_BLACK);

        gfx->setTextWrap(false);
        gfx->setCursor(8, 28);
        cdc::ui::render::printTruncated(gfx, name_, display->getWidth() - 16);
        if (issuer_[0]) {
            gfx->setCursor(8, 40);
            cdc::ui::render::printText(gfx, issuer_);
        }

        if (isCr_) {
            gfx->setCursor(8, 60);
            cdc::ui::render::printText(gfx, ui::tr("mod_2fa.cr_entry"));
            clearDirty();
            return;
        }

        if (isTotp_ && !timeValid_) {
            gfx->setTextSize(1);
            gfx->setCursor(8, 60);
            cdc::ui::render::printText(gfx, ui::tr("mod_2fa.time_invalid"));
            clearDirty();
            return;
        }

        // Large centered code
        gfx->setTextSize(2);
        int16_t x1, y1;
        uint16_t w, h;
        gfx->getTextBounds(code_, 0, 0, &x1, &y1, &w, &h);
        int16_t codeX = (display->getWidth() - w) / 2;
        gfx->setCursor(codeX, 58);
        gfx->print(code_);

        gfx->setTextSize(1);
        if (isTotp_) {
            // Progress bar + remaining counter
            const int barX = 20;
            const int barY = display->getHeight() - cdc::ui::render::FOOTER_HEIGHT - 24;
            const int barW = display->getWidth() - 40;
            const int barH = 8;
            gfx->drawRect(barX, barY, barW, barH, EPD_BLACK);
            uint32_t period = (period_ == 0) ? 1 : period_;
            uint32_t rem = (remaining_ > period) ? period : remaining_;
            uint16_t fillW = static_cast<uint16_t>((barW - 2) * rem / period);
            gfx->fillRect(barX + 1, barY + 1, fillW, barH - 2, EPD_BLACK);
            // The countdown and the clock note change by themselves; speech output leaves them out.
            ui::TextCapture::Scope decoration(ui::TextCapture::Mark::DECORATION);
            gfx->setCursor(barX, barY + 12);
            display->printf("%us", static_cast<unsigned>(remaining_));
            printClockSet(gfx, barX + barW, barY + 12);
        } else {
            // HOTP: show the counter that produced the current code.
            char line[32];
            snprintf(line, sizeof(line), "%s: %llu", ui::tr("mod_2fa.counter"),
                     static_cast<unsigned long long>(counter_));
            gfx->setCursor(8, 92);
            cdc::ui::render::printText(gfx, line);
        }

        clearDirty();
    }

    /** \brief Logical OATH slot shown. */
    uint16_t slot() const { return slot_; }

    /** \brief `true` for a HOTP entry, which offers "Next code". */
    bool isHotp() const { return !isTotp_ && !isCr_; }

    /** \brief Advances a HOTP entry to its next code (one more counter step). */
    void nextCode() {
        if (!isHotp()) return;
        generated_ = false;
        updateCode();
        ui::A11yAnnouncer::instance().requestFocusAnnouncement();
        markDirty();
    }

    /**
     * \brief Handles key actions for back, the context menu, and typing.
     * \param key Pressed key code.
     * \return Input handling result for the view stack.
     */
    ui::InputResult onKey(char key) override {
        if (key == 'N') {
            return ui::InputResult::REQUEST_POP;
        }
        if (key == '3') {
            showCodeMenu();
            return ui::InputResult::CONSUMED;
        }
        if (key == 'Y' && !isCr_) {
            typeCode();
            return ui::InputResult::CONSUMED;
        }
        return ui::InputResult::IGNORED;
    }

    /** \brief Types the shown code; with several hosts the user chooses one first. */
    void typeCode() {
        auto* kb = core::getKeyboard();
        if (!kb || !kb->isConnected()) {
            ui::showToastError(ui::tr("mod_2fa.no_keyboard"));
            return;
        }
        const bool valid = isTotp_ ? (timeValid_ && code_[0] != '-') : code_[0] != '\0';
        if (!valid) return;
        if (ui::chooseTypingHost(*kb, [](void* self) { static_cast<OathCodeView*>(self)->typeCode(); }, this)) {
            return;
        }
        if (kb->typeString(code_)) {
            ui::showToastSuccess(ui::typedMessage().c_str());
        } else {
            ui::showToastError(ui::tr("core.failed"));
        }
    }

    /**
     * \brief Returns the static view identifier.
     * \return View name string.
     */
    const char* getName() const override { return "OathCodeView"; }

    /**
     * \brief Reports the captured screen with the code spelled. The countdown
     *        and the clock note are never captured.
     */
    void describe(ui::IDescribeSink& sink, ui::DescribeDetail detail) const override {
        const ui::ShownValue code{code_, nullptr};
        describeCaptured(sink, detail, ui::spellShownLine, &code);
    }

    /**
     * \brief Returns context-aware footer hint text.
     * \return Footer hint string.
     */
    const char* getFooterHint() const override {
        if (isCr_) {
            return ui::tr("mod_2fa.hint_menu");
        }
        auto* kb = core::getKeyboard();
        if (kb && kb->isConnected()) {
            return ui::typeHint(*kb, "mod_2fa.hint_type", "mod_2fa.hint_type_host");
        }
        return ui::tr("mod_2fa.hint_menu");
    }

private:
    /**
     * \brief Prints when the clock was last set, right-aligned to \p right.
     *        Nothing when it was never set.
     */
    static void printClockSet(Gdey029T94* gfx, int right, int y) {
        auto* rtc = hal::getRtcInstance();
        const time_t lastSet = rtc ? rtc->getLastSetTime() : 0;
        if (lastSet == 0) return;
        struct tm t;
        localtime_r(&lastSet, &t);
        char line[48];
        const int n = snprintf(line, sizeof(line), "%s ", ui::tr("mod_2fa.clock_set"));
        if (n <= 0 || static_cast<size_t>(n) >= sizeof(line)) return;
        strftime(line + n, sizeof(line) - n, "%Y-%m-%d %H:%M", &t);
        int16_t x1, y1;
        uint16_t w, h;
        gfx->getTextBounds(line, 0, 0, &x1, &y1, &w, &h);
        gfx->setCursor(right - static_cast<int>(w), y);
        cdc::ui::render::printText(gfx, line);
    }

    /**
     * \brief Recomputes the current code, issuer label, and progress state.
     *
     * For HOTP, generation is guarded so a single display refresh consumes only
     * one counter value (the user advances explicitly with "Next code").
     */
    void updateCode() {
        OathStore& store = OathStore::instance();

        OathMeta account = {};
        if (!store.readMeta(slot_, &account)) {
            isTotp_ = true;
            isCr_ = false;
            timeValid_ = false;
            strncpy(code_, "------", sizeof(code_) - 1);
            remaining_ = 0;
            period_ = 0;
            return;
        }

        isCr_ = account.type == static_cast<uint8_t>(OathType::CR);
        isTotp_ = account.type == static_cast<uint8_t>(OathType::TOTP);
        // Account names and issuers are UTF-8, the panel draws CP437.
        cdc::core::cp437::displaySafe(account.name, name_, sizeof(name_));
        cdc::core::cp437::displaySafe(account.issuer, issuer_, sizeof(issuer_));
        period_ = account.period;

        if (isCr_) {
            // CR has no displayable code; it is consumed via the transports.
            code_[0] = '\0';
            remaining_ = 0;
            return;
        }

        if (!isTotp_) {
            // HOTP: generate exactly once per explicit user action; later
            // refreshes re-render the shown counter without consuming one.
            if (generated_) {
                if (store.hotpCodeAt(slot_, counter_, code_, sizeof(code_)) < 0) {
                    strncpy(code_, "------", sizeof(code_) - 1);
                }
                return;
            }
            counter_ = account.counter;
            int rc = store.generateCode(slot_, code_, sizeof(code_));
            if (rc < 0) {
                strncpy(code_, "------", sizeof(code_) - 1);
            }
            generated_ = true;
            remaining_ = 0;
            return;
        }

        timeValid_ = store.isTimeValid();
        if (!timeValid_) {
            strncpy(code_, "------", sizeof(code_) - 1);
            remaining_ = 0;
            return;
        }
        int rem = store.generateCode(slot_, code_, sizeof(code_));
        if (rem >= 0) {
            remaining_ = static_cast<uint32_t>(rem);
        } else {
            timeValid_ = false;
            strncpy(code_, "------", sizeof(code_) - 1);
            remaining_ = 0;
        }
    }

    uint16_t slot_ = 0;
    char name_[OathStore::NAME_LEN + 1] = {};
    char issuer_[OathStore::ISSUER_LEN + 1] = {};
    char code_[9] = {};
    uint32_t remaining_ = 0;
    uint32_t period_ = 0;
    uint64_t counter_ = 0;
    bool isTotp_ = true;
    bool isCr_ = false;
    bool timeValid_ = false;
    bool generated_ = false;
    uint32_t lastUpdateMs_ = 0;
};

/** \brief 2FA module UI state. */

/** \brief Static view instances (no dynamic allocation, no leaks). */
static ui::ListView s_listView;
static ui::T9InputView s_t9Input;
static ui::ListView s_typeMenu;
static ui::ListView s_digitsMenu;
static ui::ListView s_algoMenu;
static ui::ListView s_periodMenu;
static ui::ListView s_touchMenu;
static ui::ListView s_usbCrMenu;
static OathCodeView s_codeView;
static bool s_viewsInitialized = false;

/** \brief Code view menu: opens the edit wizard for the shown entry. */
static void onCodeMenuEdit() {
    wizardEdit(s_codeView.slot());
}

/** \brief Code view menu: advances a HOTP entry to its next code. */
static void onCodeMenuNext() {
    s_codeView.nextCode();
}

/** \brief Opens the code view's context menu: Edit, and Next code for HOTP. */
static void showCodeMenu() {
    ui::ContextMenuItem items[2] = {};
    uint8_t n = 0;
    if (s_codeView.isHotp()) items[n++] = {ui::tr("mod_2fa.next_code"), &onCodeMenuNext};
    items[n++] = {ui::tr("core.edit"), &onCodeMenuEdit};
    ui::showContextMenu(ui::tr("core.actions"), items, n);
}

/** \brief Dynamic list buffers released by `freeListBuffers`. */
static ui::ListItem* s_listItems = nullptr;
static char (*s_listLabels)[24] = nullptr;
static uint16_t* s_listSlots = nullptr;
static uint16_t s_accountCount = 0;
static uint16_t s_capacity = 0;

/** \brief Rows of the OTP slots that type, below the accounts. */
static char s_otpLabels[OtpSlots::COUNT][40];
static uint8_t s_otpSlots[OtpSlots::COUNT];
static uint8_t s_otpCount = 0;

struct WizardState {
    uint8_t type;
    char name[OathStore::NAME_LEN + 1];
    char secret[SECRET_B32_LEN];
    char issuer[OathStore::ISSUER_LEN + 1];
    uint8_t digits;
    uint8_t algorithm;
    uint32_t period;
    uint64_t counter;
    uint8_t flags;
    bool editMode;
    uint16_t editSlot;
};

EXT_RAM_BSS_ATTR static WizardState s_wizard = {};

/**
 * \brief Pushes a configured T9 input step for the account wizard flow.
 * \param title Step title.
 * \param initialText Initial input text.
 * \param maxLen Maximum accepted text length.
 * \param onSave Save callback for the step.
 */
static void pushT9WizardStep(const char* title, const char* initialText,
                              uint16_t maxLen, ui::T9InputView::SaveCallback onSave) {
    s_t9Input.init(title, initialText, maxLen);
    s_t9Input.setHint(nullptr);
    s_t9Input.setOnSave(onSave);
    ui::ViewStack::instance().push(&s_t9Input);
}

/**
 * \brief Frees dynamically allocated list buffers used by the account list.
 */
static void freeListBuffers() {
    delete[] s_listItems;
    delete[] s_listLabels;
    delete[] s_listSlots;
    s_listItems = nullptr;
    s_listLabels = nullptr;
    s_listSlots = nullptr;
    s_capacity = 0;
    s_accountCount = 0;
}

static bool rebuildList();
static void onListSelect(uint16_t index, void* userData);
static void wizardStart();
static void wizardEdit(uint16_t slot);
static void onWizardType(uint16_t index, void* userData);
static void onWizardName(const char* text);
static void onWizardSecret(const char* text);
static void onWizardIssuer(const char* text);
static void onWizardDigits(uint16_t index, void* userData);
static void onWizardAlgo(uint16_t index, void* userData);
static void onWizardPeriod(uint16_t index, void* userData);
static void onWizardTouch(uint16_t index, void* userData);
static void onWizardUsbCr(uint16_t index, void* userData);
static void pushAlgoStep();
static void pushTouchStep();
static void pushUsbCrStep();
static void wizardFinish();

/**
 * \brief Encodes binary secret bytes into unpadded Base32 text.
 * \param data Input binary payload.
 * \param dataLen Input length in bytes.
 * \param out Output Base32 buffer.
 * \param outMax Output buffer size.
 */
static void base32Encode(const uint8_t* data, size_t dataLen, char* out, size_t outMax) {
    static const char* alphabet = "ABCDEFGHIJKLMNOPQRSTUVWXYZ234567";
    if (!out || outMax == 0) return;
    size_t outPos = 0;
    uint32_t buffer = 0;
    uint8_t bitsLeft = 0;

    for (size_t i = 0; i < dataLen; i++) {
        buffer = (buffer << 8) | data[i];
        bitsLeft += 8;
        while (bitsLeft >= 5) {
            uint8_t index = (buffer >> (bitsLeft - 5)) & 0x1F;
            bitsLeft -= 5;
            if (outPos + 1 >= outMax) {
                out[outPos] = '\0';
                return;
            }
            out[outPos++] = alphabet[index];
        }
    }

    if (bitsLeft > 0) {
        uint8_t index = (buffer << (5 - bitsLeft)) & 0x1F;
        if (outPos + 1 < outMax) {
            out[outPos++] = alphabet[index];
        }
    }
    out[outPos] = '\0';
}

/**
 * \brief Ensures account list backing buffers are allocated for current capacity.
 * \return `true` if buffers are ready for use.
 */
static bool ensureListBuffers() {
    uint16_t cap = OathStore::instance().capacity();
    if (cap == 0) return false;
    if (cap == s_capacity && s_listItems && s_listLabels && s_listSlots) return true;

    delete[] s_listItems;
    delete[] s_listLabels;
    delete[] s_listSlots;
    s_listItems = nullptr;
    s_listLabels = nullptr;
    s_listSlots = nullptr;
    s_capacity = 0;

    s_listItems = new (std::nothrow) ui::ListItem[cap + 1 + OtpSlots::COUNT];
    s_listLabels = new (std::nothrow) char[cap][24];
    s_listSlots = new (std::nothrow) uint16_t[cap];
    if (!s_listItems || !s_listLabels || !s_listSlots) {
        delete[] s_listItems;
        delete[] s_listLabels;
        delete[] s_listSlots;
        s_listItems = nullptr;
        s_listLabels = nullptr;
        s_listSlots = nullptr;
        s_capacity = 0;
        return false;
    }
    s_capacity = cap;
    return true;
}

/** \brief Name of what an OTP slot types, nullptr for an empty or a challenge-response slot. */
static const char* otpKindLabel(OtpKind kind) {
    switch (kind) {
        case OtpKind::YUBICO_OTP:      return "Yubico OTP";
        case OtpKind::HOTP:            return "HOTP";
        case OtpKind::STATIC_PASSWORD: return ui::tr("mod_2fa.static_password");
        default:                       return nullptr;
    }
}

/**
 * \brief Types an OTP slot; with several hosts the user chooses one first.
 *        The only caller is the key press on its row.
 * \param userData Slot number.
 */
static void typeOtpSlot(void* userData) {
    if (core::ModuleRegistry::instance().isLocked()) return;
    auto* kb = core::getKeyboard();
    if (!kb || !kb->isConnected()) {
        ui::showToastError(ui::tr("mod_2fa.no_keyboard"));
        return;
    }
    if (ui::chooseTypingHost(*kb, typeOtpSlot, userData)) return;
    OtpTicket ticket;
    const auto slot = static_cast<uint8_t>(reinterpret_cast<uintptr_t>(userData));
    const OtpSlots::Result result = OtpSlots::instance().ticket(slot, ticket);
    if (result == OtpSlots::Result::OK &&
        kb->typeKeys(ticket.keys, ticket.count, core::IKeyboardProvider::DEFAULT_KEY_DELAY_MS + ticket.pacingMs)) {
        ui::showToastSuccess(ui::typedMessage().c_str());
    } else {
        LOG_W(TAG, "OTP slot %u not typed (%u)", slot + 1u, static_cast<unsigned>(result));
        ui::showToastError(ui::tr("core.failed"));
    }
}

/**
 * \brief Rebuilds the account list view content from Tropic storage cache.
 * \return `false` if the list buffers could not be allocated; the module is
 *         then stopped and `s_listView` is off the view stack.
 */
static bool rebuildList() {
    if (!ensureListBuffers()) {
        cdc::core::ModuleRegistry::instance().reportModuleError(TwoFaModule::instance().getName(),
                                                               "2FA list allocation failed");
        return false;
    }
    s_accountCount = 0;
    s_listItems[0] = {ui::tr("mod_2fa.add_account"), 0, false, nullptr};

    auto cb = [](uint16_t slot, const cdc::core::TropicStorage::CacheEntry& entry, void* user) {
        (void)user;
        if (s_accountCount >= s_capacity) return;
        uint16_t logical = 0;
        if (!OathStore::instance().toLogicalSlot(slot, &logical)) return;
        OathMeta meta = {};
        char label[OathStore::NAME_LEN + 1];
        if (OathStore::instance().readMeta(logical, &meta)) {
            snprintf(label, sizeof(label), "%s", meta.name);
        } else {
            snprintf(label, sizeof(label), "%.*s", static_cast<int>(sizeof(entry.name)), entry.name);
        }
        // Account names are UTF-8, the list draws CP437.
        cdc::core::cp437::displaySafe(label, s_listLabels[s_accountCount],
                                      sizeof(s_listLabels[s_accountCount]));
        s_listSlots[s_accountCount] = logical;
        uint16_t idx = static_cast<uint16_t>(s_accountCount + 1);
        s_listItems[idx].label = s_listLabels[s_accountCount];
        s_listItems[idx].icon = 0;
        s_listItems[idx].iconDisabled = false;
        s_listItems[idx].userData = reinterpret_cast<void*>(static_cast<uintptr_t>(logical));
        s_accountCount++;
    };

    cdc::core::TropicStorage::instance().forEachSlot(
        OathStore::instance().moduleId(),
        OathStore::instance().rmemStart(),
        OathStore::instance().rmemEnd(),
        cb, nullptr);

    s_otpCount = 0;
    for (uint8_t slot = 0; slot < OtpSlots::COUNT; slot++) {
        const char* kind = otpKindLabel(OtpSlots::instance().kind(slot));
        if (!kind) continue;
        snprintf(s_otpLabels[s_otpCount], sizeof(s_otpLabels[s_otpCount]), "OTP %u: %s", slot + 1u, kind);
        s_listItems[s_accountCount + 1 + s_otpCount] = {s_otpLabels[s_otpCount], 0, false, nullptr};
        s_otpSlots[s_otpCount++] = slot;
    }

    s_listView.init(ui::tr("mod_2fa.title"), s_listItems, static_cast<uint16_t>(s_accountCount + 1 + s_otpCount));
    return true;
}

/**
 * \brief Handles selection from the account list.
 * \param index Selected row index.
 * \param userData Optional user pointer (unused).
 */
static void onListSelect(uint16_t index, void* userData) {
    (void)userData;
    if (index == 0) {
        wizardStart();
        return;
    }
    if (index - 1 >= s_accountCount) {
        const uint16_t row = static_cast<uint16_t>(index - 1 - s_accountCount);
        if (row < s_otpCount) typeOtpSlot(reinterpret_cast<void*>(static_cast<uintptr_t>(s_otpSlots[row])));
        return;
    }

    uint16_t slot = s_listSlots[index - 1];
    const char* name = s_listLabels[index - 1];
    s_codeView.init(slot, name);
    ui::ViewStack::instance().push(&s_codeView);
}

/**
 * \brief Starts the add-account wizard with default values.
 */
static void wizardStart() {
    memset(&s_wizard, 0, sizeof(s_wizard));
    s_wizard.type = static_cast<uint8_t>(OathType::TOTP);
    s_wizard.digits = OathStore::DEFAULT_DIGITS;
    s_wizard.algorithm = static_cast<uint8_t>(OathAlgorithm::SHA1);
    s_wizard.period = OathStore::DEFAULT_PERIOD;
    s_wizard.counter = 0;
    s_wizard.flags = 0;
    s_wizard.editMode = false;
    s_wizard.editSlot = 0;

    static ui::ListItem typeItems[3] = {
        {"TOTP", 0, false, nullptr},
        {"HOTP", 0, false, nullptr},
        {"CR", 0, false, nullptr}
    };
    s_typeMenu.setOnSelect(onWizardType);
    s_typeMenu.init(ui::tr("mod_2fa.type"), typeItems, 3);
    ui::ViewStack::instance().push(&s_typeMenu);
}

/**
 * \brief Starts edit wizard prefilled with an existing account.
 * \param slot Logical slot to edit.
 */
static void wizardEdit(uint16_t slot) {
    OathMeta account = {};
    if (!OathStore::instance().readMeta(slot, &account)) {
        ui::showToastError(ui::tr("core.failed"));
        return;
    }

    memset(&s_wizard, 0, sizeof(s_wizard));
    s_wizard.type = account.type;
    strncpy(s_wizard.name, account.name, sizeof(s_wizard.name) - 1);
    strncpy(s_wizard.issuer, account.issuer, sizeof(s_wizard.issuer) - 1);
    s_wizard.digits = account.digits;
    s_wizard.algorithm = account.algorithm;
    s_wizard.period = account.period;
    s_wizard.counter = account.counter;
    s_wizard.flags = account.flags;
    s_wizard.editMode = true;
    s_wizard.editSlot = slot;

    // The entry type stays fixed when editing; jump straight to the name step.
    // The secret is never shown: its step starts empty and empty keeps it.
    pushT9WizardStep(ui::tr("mod_2fa.account_name"), s_wizard.name, OathStore::NAME_LEN, onWizardName);
}

/**
 * \brief Saves selected entry type and opens the name step.
 * \param index Selected list index.
 * \param userData Optional user pointer (unused).
 */
static void onWizardType(uint16_t index, void* userData) {
    (void)userData;
    switch (index) {
        case 1:  s_wizard.type = static_cast<uint8_t>(OathType::HOTP); break;
        case 2:  s_wizard.type = static_cast<uint8_t>(OathType::CR);   break;
        default: s_wizard.type = static_cast<uint8_t>(OathType::TOTP); break;
    }
    pushT9WizardStep(ui::tr("mod_2fa.account_name"), nullptr, OathStore::NAME_LEN, onWizardName);
}

/**
 * \brief Saves wizard account name and opens secret step.
 * \param text Entered account name.
 */
static void onWizardName(const char* text) {
    strncpy(s_wizard.name, text ? text : "", sizeof(s_wizard.name) - 1);
    pushT9WizardStep(ui::tr("mod_2fa.secret"), s_wizard.secret, SECRET_B32_LEN - 1, onWizardSecret);
    s_t9Input.setSpelled(true);
    if (s_wizard.editMode) s_t9Input.setHint(ui::tr("mod_2fa.secret_keep"));
}

/**
 * \brief Saves wizard secret and opens issuer step.
 * \param text Entered Base32 secret.
 */
static void onWizardSecret(const char* text) {
    strncpy(s_wizard.secret, text ? text : "", sizeof(s_wizard.secret) - 1);
    // CR has no issuer/digits/period: jump straight to the algorithm step.
    if (s_wizard.type == static_cast<uint8_t>(OathType::CR)) {
        pushAlgoStep();
        return;
    }
    pushT9WizardStep(ui::tr("mod_2fa.issuer"), s_wizard.issuer, OathStore::ISSUER_LEN, onWizardIssuer);
}

/**
 * \brief Saves wizard issuer and opens digit-selection step.
 * \param text Entered issuer string.
 */
static void onWizardIssuer(const char* text) {
    strncpy(s_wizard.issuer, text ? text : "", sizeof(s_wizard.issuer) - 1);

    static ui::ListItem digitsItems[3] = {
        {"6", 0, false, nullptr},
        {"7", 0, false, nullptr},
        {"8", 0, false, nullptr}
    };
    s_digitsMenu.setOnSelect(onWizardDigits);
    s_digitsMenu.init(ui::tr("mod_2fa.digits"), digitsItems, 3);
    ui::ViewStack::instance().push(&s_digitsMenu);
}

/**
 * \brief Saves selected code length and opens algorithm-selection step.
 * \param index Selected list index.
 * \param userData Optional user pointer (unused).
 */
static void onWizardDigits(uint16_t index, void* userData) {
    (void)userData;
    static const uint8_t digitMap[3] = {6, 7, 8};
    s_wizard.digits = digitMap[index % 3];
    pushAlgoStep();
}

/**
 * \brief Pushes the algorithm-selection step.
 *
 * CR offers only SHA1/SHA256 (the algorithms the transports carry); TOTP/HOTP
 * additionally offer SHA512. The selected list index maps 1:1 to the
 * `OathAlgorithm` enum value.
 */
static void pushAlgoStep() {
    static ui::ListItem algoItems[3] = {
        {"SHA1", 0, false, nullptr},
        {"SHA256", 0, false, nullptr},
        {"SHA512", 0, false, nullptr}
    };
    bool isCr = s_wizard.type == static_cast<uint8_t>(OathType::CR);
    s_algoMenu.setOnSelect(onWizardAlgo);
    s_algoMenu.init(ui::tr("mod_2fa.algorithm"), algoItems, isCr ? 2 : 3);
    ui::ViewStack::instance().push(&s_algoMenu);
}

/**
 * \brief Saves selected algorithm; opens period step (TOTP) or finishes (HOTP).
 * \param index Selected list index.
 * \param userData Optional user pointer (unused).
 */
static void onWizardAlgo(uint16_t index, void* userData) {
    (void)userData;
    s_wizard.algorithm = static_cast<uint8_t>(index % 3);

    if (s_wizard.type == static_cast<uint8_t>(OathType::CR)) {
        // CR has no period; offer the touch-confirm toggle, then finalize.
        pushTouchStep();
        return;
    }

    if (s_wizard.type == static_cast<uint8_t>(OathType::HOTP)) {
        // HOTP has no period; finalize directly (counter stays from edit/default).
        wizardFinish();
        return;
    }

    static ui::ListItem periodItems[2] = {
        {"30s", 0, false, nullptr},
        {"60s", 0, false, nullptr}
    };
    s_periodMenu.setOnSelect(onWizardPeriod);
    s_periodMenu.init(ui::tr("mod_2fa.period"), periodItems, 2);
    ui::ViewStack::instance().push(&s_periodMenu);
}

/**
 * \brief Saves selected period and finalizes add/edit operation.
 * \param index Selected list index.
 * \param userData Optional user pointer (unused).
 */
static void onWizardPeriod(uint16_t index, void* userData) {
    (void)userData;
    s_wizard.period = (index == 0) ? 30 : 60;
    wizardFinish();
}

/**
 * \brief Pushes the CR touch-confirm toggle step.
 *
 * Touch confirmation defaults to on; the first list entry (index 0) sets the
 * touch flag, the second clears it.
 */
static void pushTouchStep() {
    static ui::ListItem touchItems[2] = {};
    touchItems[0] = {ui::tr("mod_2fa.touch_on"), 0, false, nullptr};
    touchItems[1] = {ui::tr("mod_2fa.touch_off"), 0, false, nullptr};
    s_touchMenu.setOnSelect(onWizardTouch);
    s_touchMenu.init(ui::tr("mod_2fa.touch"), touchItems, 2);
    ui::ViewStack::instance().push(&s_touchMenu);
}

/**
 * \brief Saves the CR touch-confirm choice and finalizes the entry.
 * \param index Selected list index (0 = required, 1 = not required).
 * \param userData Unused.
 */
static void onWizardTouch(uint16_t index, void* userData) {
    (void)userData;
    if (index == 0) {
        s_wizard.flags |= OathFlag::TOUCH_REQUIRED;
    } else {
        s_wizard.flags &= ~OathFlag::TOUCH_REQUIRED;
    }
    pushUsbCrStep();
}

/**
 * \brief Pushes the CR USB-slot-2 designation step.
 *
 * Defaults to off; the first entry (index 0) marks this CR entry as the single
 * USB OTP-HID slot-2 responder, the second leaves it undesignated.
 */
static void pushUsbCrStep() {
    static ui::ListItem usbCrItems[2] = {};
    usbCrItems[0] = {ui::tr("mod_2fa.usb_cr_on"), 0, false, nullptr};
    usbCrItems[1] = {ui::tr("mod_2fa.usb_cr_off"), 0, false, nullptr};
    s_usbCrMenu.setOnSelect(onWizardUsbCr);
    s_usbCrMenu.init(ui::tr("mod_2fa.usb_cr"), usbCrItems, 2);
    ui::ViewStack::instance().push(&s_usbCrMenu);
}

/**
 * \brief Saves the USB-CR-slot designation and finalizes the entry.
 * \param index Selected list index (0 = designate, 1 = leave undesignated).
 * \param userData Unused.
 */
static void onWizardUsbCr(uint16_t index, void* userData) {
    (void)userData;
    if (index == 0) {
        s_wizard.flags |= OathFlag::USB_CR_SLOT;
    } else {
        s_wizard.flags &= ~OathFlag::USB_CR_SLOT;
    }
    wizardFinish();
}

/**
 * \brief Validates wizard data and persists account changes.
 */
static void wizardFinish() {
    if (strlen(s_wizard.name) == 0 || (!s_wizard.editMode && strlen(s_wizard.secret) == 0)) {
        mbedtls_platform_zeroize(&s_wizard, sizeof(s_wizard));
        ui::showToastError(ui::tr("mod_2fa.invalid_input"));
        ui::ViewStack::instance().popToAnchor(&s_listView);
        return;
    }

    // A host may take HOTP codes while the wizard is open.
    OathMeta stored = {};
    if (s_wizard.editMode && OathStore::instance().readMeta(s_wizard.editSlot, &stored)) {
        s_wizard.counter = stored.counter;
    }

    bool ok = false;
    if (s_wizard.editMode && s_wizard.secret[0] == '\0') {
        OathEntry current = {};
        ok = OathStore::instance().readAccount(s_wizard.editSlot, &current) &&
             OathStore::instance().updateAccountRaw(
                 s_wizard.editSlot, s_wizard.type, s_wizard.name,
                 strlen(s_wizard.issuer) > 0 ? s_wizard.issuer : nullptr,
                 current.secret, current.secretLen, s_wizard.digits, s_wizard.period,
                 s_wizard.algorithm, s_wizard.counter, s_wizard.flags);
        mbedtls_platform_zeroize(&current, sizeof(current));
    } else if (s_wizard.editMode) {
        ok = OathStore::instance().updateAccount(
            s_wizard.editSlot,
            s_wizard.type,
            s_wizard.name,
            strlen(s_wizard.issuer) > 0 ? s_wizard.issuer : nullptr,
            s_wizard.secret,
            s_wizard.digits,
            s_wizard.period,
            s_wizard.algorithm,
            s_wizard.counter,
            s_wizard.flags
        );
    } else {
        ok = OathStore::instance().addAccount(
            s_wizard.type,
            s_wizard.name,
            strlen(s_wizard.issuer) > 0 ? s_wizard.issuer : nullptr,
            s_wizard.secret,
            s_wizard.digits,
            s_wizard.period,
            s_wizard.algorithm,
            s_wizard.counter,
            s_wizard.flags
        );
    }

    // A new account reports itself (OathStore::addAccount); an edit does not.
    const bool editMode = s_wizard.editMode;
    mbedtls_platform_zeroize(&s_wizard, sizeof(s_wizard));
    if (ok) {
        if (editMode) ui::showToastSuccess(ui::tr("core.ok"));
        if (rebuildList()) {
            ui::ViewStack::instance().popToAnchor(&s_listView);
        }
    } else if (editMode) {
        ui::showToastError(ui::tr("core.failed"));
    }
}

/**
 * \brief Returns singleton 2FA module instance.
 * \return Module singleton reference.
 */
TwoFaModule& TwoFaModule::instance() {
    static TwoFaModule inst;
    return inst;
}

/**
 * \brief Initializes module resources, translations, and slot mapping.
 * \return `true` if module initialization succeeded.
 */
bool TwoFaModule::init() {
    LOG_I(TAG, "Initializing 2FA module");
    registerStrings();
    static const scard_mgmt_app_t kApp = {"oath", "OATH", "mod_2fa", SCARD_MGMT_CAP_OATH, oath_reset};
    scard_mgmt_register_app(&kApp);
    static const scard_mgmt_app_t kOtpApp = {"otp", "Yubico OTP", "mod_2fa", SCARD_MGMT_CAP_OTP,
                                             [] { return OtpSlots::instance().reset(); }};
    scard_mgmt_register_app(&kOtpApp);

    core::ModuleRegistry::instance().registerModule(this);
    if (slotRange_.hasRmem) {
        OathStore::instance().setSlotRange(slotRange_);
        core::ModuleRegistry::instance().clearModuleErrorByName(getName());
    } else {
        core::ModuleRegistry::instance().reportModuleError(getName(), "2FA slot range missing");
        state_ = core::ServiceState::ERROR;
        return false;
    }

    state_ = core::ServiceState::INITIALIZED;
    return true;
}

/**
 * \brief Starts the 2FA module: shell commands, the challenge-response service
 *        with its BLE transport, and the OATH and OTP applets.
 * \return `true` if the start transition succeeded.
 */
bool TwoFaModule::start() {
    if (state_ != core::ServiceState::INITIALIZED && state_ != core::ServiceState::STOPPED) {
        return false;
    }
    // Expose the accounts over CCID (YKOATH). The interface may be unavailable
    // (service disabled / USB budget); the module still starts and the on-device
    // TOTP UI keeps working regardless.
    oath_backend_install();
    usbAcquired_ = scard_usb_acquire();
    if (!usbAcquired_) {
        LOG_W(TAG, "CCID interface unavailable, OATH and OTP applets inactive");
    } else {
        if (!scard_register_applet(oath_applet(), false)) LOG_W(TAG, "OATH applet registration failed");
        if (!scard_register_applet(otp_applet(otp_confirm), false)) {
            LOG_W(TAG, "OTP applet registration failed");
        }
    }
    registerCommands();
    // Challenge-response service for transport modules (USB OTP-HID, BLE).
    // The BLE CR transport itself lives in this module.
    core::ServiceRegistry::instance().provide<core::IChallengeResponder>(
        core::ServiceType::CHALLENGE_RESPONDER, this);
    if (!ble_chalresp_init()) {
        LOG_W(TAG, "BLE CR init failed (BLE might not be available)");
    }
    state_ = core::ServiceState::STARTED;
    return true;
}

/**
 * \brief Forwards the BLE CR state machine and the YKOATH touch prompt on the
 *        main task.
 * \param nowMs Current uptime in milliseconds.
 */
void TwoFaModule::onTick(uint32_t nowMs) {
    ble_chalresp_tick(nowMs);
    oath_backend_tick();
}

/**
 * \brief Computes the raw HMAC challenge-response for a named CR entry.
 *
 * Delegates to `OathStore`, which owns the HMAC engine and entry lookup. The
 * touch/PIN gate is enforced by the transport, not here.
 *
 * \param entryName CR credential name.
 * \param challenge Challenge bytes.
 * \param clen Challenge length.
 * \param out Output buffer (>= IChallengeResponder::MAX_RESPONSE_LEN).
 * \return Response length, or `-1` on failure.
 */
int TwoFaModule::challengeResponse(const char* entryName, const uint8_t* challenge,
                                   size_t clen, uint8_t* out) {
    return OathStore::instance().challengeResponse(entryName, challenge, clen, out, nullptr);
}

/** \brief OTP slot that stands in while no 2FA entry is designated as USB slot 2. */
static constexpr uint8_t kUsbCrOtpSlot = 1;

/** \brief Whether slot 2 of the OTP application answers for USB slot 2. */
static bool otpSlotAnswersUsbCr() {
    uint16_t slot = 0;
    return !OathStore::instance().findUsbCrSlot(&slot) && scard_mgmt_app_enabled(SCARD_MGMT_CAP_OTP) &&
           OtpSlots::instance().kind(kUsbCrOtpSlot) == OtpKind::HMAC_CHALLENGE;
}

/**
 * \brief Computes the raw HMAC response for USB slot 2.
 *
 * The entry flagged `OathFlag::USB_CR_SLOT` answers over the whole challenge.
 * Without such an entry slot 2 of the OTP application answers, which removes
 * the padding when its configuration says so.
 *
 * \param challenge Challenge bytes.
 * \param clen Challenge length.
 * \param out Output buffer (>= IChallengeResponder::MAX_RESPONSE_LEN).
 * \param touchRequiredOut Optional; receives the entry's touch-required flag.
 * \return Response length, or `-1` when no entry is designated.
 */
int TwoFaModule::challengeResponseUsbSlot(const uint8_t* challenge, size_t clen,
                                          uint8_t* out, bool* touchRequiredOut) {
    if (clen == OtpSlots::HMAC_CHALLENGE_LEN && otpSlotAnswersUsbCr()) {
        const OtpSlots::Result result =
            OtpSlots::instance().hmac(kUsbCrOtpSlot, challenge, out, touchRequiredOut);
        return result == OtpSlots::Result::OK ? static_cast<int>(OtpSlots::HMAC_LEN) : -1;
    }
    return OathStore::instance().challengeResponseUsbSlot(challenge, clen, out, touchRequiredOut);
}

/**
 * \brief Reports whether USB slot 2 is answered (challengeResponseUsbSlot())
 *        and its touch flag, from RAM.
 * \param touchRequiredOut Optional; receives the entry's touch-required flag.
 * \return `true` when an entry is designated or the OTP slot stands in.
 */
bool TwoFaModule::usbSlotConfig(bool* touchRequiredOut) {
    if (otpSlotAnswersUsbCr()) {
        if (touchRequiredOut) *touchRequiredOut = OtpSlots::instance().challengeNeedsTouch(kUsbCrOtpSlot);
        return true;
    }
    auto& store = OathStore::instance();
    uint16_t slot = 0;
    OathMeta meta = {};
    if (!store.findUsbCrSlot(&slot) || !store.readMeta(slot, &meta)) return false;
    if (touchRequiredOut) *touchRequiredOut = (meta.flags & OathFlag::TOUCH_REQUIRED) != 0;
    return true;
}

/** \brief Takes the applets of the module off the dispatcher. */
static void unregisterApplets() {
    scard_unregister_applet("oath");
    scard_unregister_applet("otp");
}

/**
 * \brief Stops the 2FA module, withdraws everything start() offered and
 *        releases list buffers.
 */
void TwoFaModule::stop() {
    if (usbAcquired_) {
        unregisterApplets();
        scard_usb_release();
        usbAcquired_ = false;
    }
    oath_backend_hide_prompt();
    ble_chalresp_deinit();
    core::ServiceRegistry::instance().withdraw<core::IChallengeResponder>(
        core::ServiceType::CHALLENGE_RESPONDER, this);
    cdc::serial::getCommandRegistry().unregisterModule(CMD_MODULE);
    ui::ViewStack::instance().remove(&s_listView);
    freeListBuffers();
    mbedtls_platform_zeroize(&s_wizard, sizeof(s_wizard));
    ModuleBase::stop();
}

/**
 * \brief Waits for an APDU in progress and keeps the applets from running
 *        again.
 */
void TwoFaModule::quiesce() {
    if (usbAcquired_) unregisterApplets();
}

/**
 * \brief Wipes the account wizard; locking has already returned the view
 *        stack to the lock screen.
 */
void TwoFaModule::onLock() {
    mbedtls_platform_zeroize(&s_wizard, sizeof(s_wizard));
}

/**
 * \brief Stores assigned Tropic slot range for the module.
 * \param range Slot assignment from module registry.
 */
void TwoFaModule::setSlotRange(const core::IModule::SlotRange& range) {
    slotRange_ = range;
}

/**
 * \brief Declares minimum slot requirements for the 2FA module.
 * \return Slot request structure for registry planning.
 */
core::IModule::SlotRequest TwoFaModule::getSlotRequest() const {
    core::IModule::SlotRequest req = {};
    req.mapName = getName();
    req.minRmemSlots = 1;
    return req;
}

/**
 * \brief Provides main-menu entry for the 2FA module.
 * \param items Output array for menu items.
 * \param maxItems Maximum number of writable entries in `items`.
 * \return Number of populated menu items.
 */
uint8_t TwoFaModule::getMenuItems(core::ModuleMenuItem* items, uint8_t maxItems) {
    if (!items || maxItems == 0) return 0;

    items[0] = {ui::tr("mod_2fa.title"), 50, []() -> ui::IView* {
        if (!s_viewsInitialized) {
            s_listView.setOnSelect(onListSelect);
            s_viewsInitialized = true;
        }
        return rebuildList() ? &s_listView : nullptr;
    }, nullptr, getName(), core::MenuLocation::MAIN_MENU, nullptr, "tool.2fa"};

    return 1;
}

/// Schema version written to and expected from the 2FA backup section.
static constexpr int kSchemaVer = 1;

/// Maximum Base32 string length for the longest supported secret (64 bytes raw).
static constexpr size_t kBase32BufLen = 103 + 1;  // ceil(64*8/5) = 103 chars + null

/**
 * \brief Exports all stored OATH entries into the module's backup section.
 *
 * Writes `schema_ver` and an `entries` array; each element carries the full
 * set of fields needed to reconstruct the entry. Secrets are Base32-encoded
 * so they round-trip through the existing decoder. Returns `false` when there
 * are no entries to export.
 *
 * \param out cJSON object that forms the module's section in the backup file.
 * \return `true` if at least one entry was exported.
 */
bool TwoFaModule::exportBackup(cJSON* out) {
    if (!out) return false;

    auto& store = OathStore::instance();
    if (!store.hasSlotRange()) return false;

    cJSON_AddNumberToObject(out, "schema_ver", kSchemaVer);
    cJSON* entries = cJSON_AddArrayToObject(out, "entries");
    if (!entries) return false;

    struct ExportCtx {
        cJSON* arr;
        uint16_t count;
    } ctx = { entries, 0 };

    auto cb = [](uint16_t slot, const cdc::core::TropicStorage::CacheEntry&, void* user) {
        auto* c = static_cast<ExportCtx*>(user);
        auto& store = OathStore::instance();

        uint16_t logical = 0;
        if (!store.toLogicalSlot(slot, &logical)) return;

        OathEntry entry = {};
        if (!store.readAccount(logical, &entry)) return;

        char b32[kBase32BufLen] = {};
        base32Encode(entry.secret, entry.secretLen, b32, sizeof(b32));
        mbedtls_platform_zeroize(entry.secret, sizeof(entry.secret));

        cJSON* obj = cJSON_CreateObject();
        if (!obj) {
            mbedtls_platform_zeroize(b32, sizeof(b32));
            return;
        }

        cJSON_AddStringToObject(obj, "name",      entry.name);
        cJSON_AddStringToObject(obj, "issuer",    entry.issuer);
        cJSON_AddNumberToObject(obj, "type",      entry.type);
        cJSON_AddNumberToObject(obj, "algorithm", entry.algorithm);
        cJSON_AddNumberToObject(obj, "digits",    entry.digits);
        cJSON_AddNumberToObject(obj, "period",    entry.period);
        // counter stored as a double; at 53 bits of mantissa this covers
        // all meaningful HOTP counters without loss.
        cJSON_AddNumberToObject(obj, "counter",   static_cast<double>(entry.counter));
        cJSON_AddNumberToObject(obj, "flags",     entry.flags);
        cJSON_AddStringToObject(obj, "secret",    b32);
        mbedtls_platform_zeroize(b32, sizeof(b32));

        cJSON_AddItemToArray(c->arr, obj);
        c->count++;
    };

    cdc::core::TropicStorage::instance().forEachSlot(
        store.moduleId(),
        store.rmemStart(),
        store.rmemEnd(),
        cb, &ctx);

    return ctx.count > 0;
}

/**
 * \brief Maps and upserts one OATH entry from its JSON representation.
 *
 * If an entry with the same type, name and issuer already exists it is
 * overwritten (backup wins); otherwise a new slot is allocated. The last
 * imported USB slot designation wins. Malformed or unstorable entries return
 * `false` so the caller can tally them as failed.
 *
 * \param entry JSON array element.
 * \param user Unused.
 * \return `true` if the entry was stored.
 */
static bool importOathEntry(const cJSON* entry, void* user) {
    (void)user;
    if (!cJSON_IsObject(entry)) return false;

    const cJSON* jName    = cJSON_GetObjectItemCaseSensitive(entry, "name");
    const cJSON* jIssuer  = cJSON_GetObjectItemCaseSensitive(entry, "issuer");
    const cJSON* jType    = cJSON_GetObjectItemCaseSensitive(entry, "type");
    const cJSON* jAlgo    = cJSON_GetObjectItemCaseSensitive(entry, "algorithm");
    const cJSON* jDigits  = cJSON_GetObjectItemCaseSensitive(entry, "digits");
    const cJSON* jPeriod  = cJSON_GetObjectItemCaseSensitive(entry, "period");
    const cJSON* jCounter = cJSON_GetObjectItemCaseSensitive(entry, "counter");
    const cJSON* jFlags   = cJSON_GetObjectItemCaseSensitive(entry, "flags");
    const cJSON* jSecret  = cJSON_GetObjectItemCaseSensitive(entry, "secret");

    if (!cJSON_IsString(jName)   || !jName->valuestring   || jName->valuestring[0] == '\0' ||
        !cJSON_IsString(jSecret) || !jSecret->valuestring || jSecret->valuestring[0] == '\0' ||
        !cJSON_IsNumber(jType)   ||
        !cJSON_IsNumber(jAlgo)   ||
        !cJSON_IsNumber(jDigits) ||
        !cJSON_IsNumber(jPeriod)) {
        LOG_W(TAG, "2FA import: skipping malformed entry");
        return false;
    }

    const char* name    = jName->valuestring;
    const char* issuer  = (cJSON_IsString(jIssuer) && jIssuer->valuestring) ? jIssuer->valuestring : nullptr;
    const char* secret  = jSecret->valuestring;
    uint64_t type = 0, algorithm = 0, digits = 0, period = 0, counter = 0, flags = 0;
    if (!cdc::ui::jsonUnsigned(jType, static_cast<double>(OathType::CR), &type) ||
        !cdc::ui::jsonUnsigned(jAlgo, static_cast<double>(OathAlgorithm::SHA512), &algorithm) ||
        !cdc::ui::jsonUnsigned(jDigits, UINT8_MAX, &digits) ||
        !cdc::ui::jsonUnsigned(jPeriod, UINT32_MAX, &period) ||
        (jCounter && !cdc::ui::jsonUnsigned(jCounter, kMaxJsonInteger, &counter)) ||
        (jFlags && !cdc::ui::jsonUnsigned(jFlags, kKnownFlags, &flags)) ||
        ((flags & OathFlag::USB_CR_SLOT) && type != static_cast<uint64_t>(OathType::CR))) {
        LOG_W(TAG, "2FA import: skipping entry with out-of-range fields");
        return false;
    }

    auto& store = OathStore::instance();
    const bool ok = store.restoreAccount(static_cast<uint8_t>(type), name, issuer, secret,
                                         static_cast<uint8_t>(digits), static_cast<uint32_t>(period),
                                         static_cast<uint8_t>(algorithm), counter,
                                         static_cast<uint8_t>(flags));
    if (!ok) {
        LOG_W(TAG, "2FA import: failed to store an entry");
        LOG_I(TAG, "2FA import: entry '%s' not stored", name);
    }
    return ok;
}

/**
 * \brief Restores OATH entries from the module's backup section.
 *
 * Best-effort upsert by type, name and issuer; malformed or unstorable entries
 * are skipped and counted, never aborting the restore.
 *
 * \param in cJSON object holding the previously exported section.
 * \return Tally of imported and failed records.
 */
cdc::core::IModule::BackupResult TwoFaModule::importBackup(const cJSON* in) {
    if (!in) return {};

    const cJSON* schemaVer = cJSON_GetObjectItemCaseSensitive(in, "schema_ver");
    if (!cJSON_IsNumber(schemaVer) || schemaVer->valuedouble != kSchemaVer) {
        LOG_W(TAG, "2FA backup schema_ver missing or not %d, skipping", kSchemaVer);
        return {};
    }

    const cJSON* entries = cJSON_GetObjectItemCaseSensitive(in, "entries");
    return cdc::ui::importJsonArray(entries, importOathEntry, nullptr);
}

} // namespace cdc::mod_2fa

/**
 * \brief Registers 2FA module initializer in the global module registry.
 */
extern "C" void mod_2fa_register() {
    cdc::core::ModuleRegistry::instance().registerInitializer([]() {
        auto& module = cdc::mod_2fa::TwoFaModule::instance();
        module.init();
    });
}
