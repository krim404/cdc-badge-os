#include "mod_password/PasswordModule.h"
#include "mod_password/PasswordStore.h"
#include "ZeroizeOnExit.h"
#include "cdc_core/ModuleRegistry.h"
#include "cdc_core/Cp437.h"
#include "cdc_core/StringUtils.h"
#include "cdc_core/TropicStorage.h"
#include "cdc_ui/BackupImport.h"
#include "cdc_core/IKeyboardProvider.h"
#include "cJSON.h"
#include "cdc_hal/ISecureElement.h"
#include "cdc_ui/I18n.h"
#include "cdc_ui/LayoutSetting.h"
#include "cdc_ui/ViewStack.h"
#include "cdc_views/ListView.h"
#include "cdc_views/ContextMenuView.h"
#include "cdc_views/T9InputView.h"
#include "cdc_views/InfoView.h"
#include "cdc_views/ConfirmView.h"
#include "cdc_views/ToastView.h"
#include "cdc_views/TypingHost.h"
#include "cdc_views/RenderHelpers.h"
#include "serial_cmd/ICommandRegistry.h"
#include "serial_cmd/SubCommand.h"
#include "serial_cmd/Console.h"
#include "cdc_log.h"
#include "esp_attr.h"
#include "mbedtls/platform_util.h"
#include <algorithm>
#include <cctype>
#include <cstring>
#include <strings.h>
#include <new>
#include <memory>
#include <cstdio>
#include <iterator>
#include <string>

static const char* TAG = "PASSWORD";

namespace cdc::mod_password {

constexpr ui::I18nEntry kStrings[] = {
    {"mod_password.title",          "Passwords"},
    {"mod_password.new_entry",      "New Entry"},
    {"mod_password.field_title",    "Title"},
    {"mod_password.username",       "Username"},
    {"mod_password.password",       "Password"},
    {"mod_password.url",            "URL"},
    {"mod_password.totp_slot",      "TOTP Slot (optional)"},
    {"mod_password.totp_slot_label", "TOTP Slot"},
    {"mod_password.notes",          "Notes"},
    {"mod_password.view",           "View"},
    {"mod_password.edit",           "Edit"},
    {"mod_password.actions",        "Actions"},
    {"mod_password.invalid_input",  "Invalid input"},
    {"mod_password.slot_error",     "Slot map error"},
    {"mod_password.hint_list",      "[Y] View  [3] Menu  [N] Back"},
    {"mod_password.confirm_delete", "Delete entry?"},
    {"mod_password.hint_type",      "[Y] Type  [2/8] Scroll  [N] Back"},
    {"mod_password.hint_type_host", "[Y] Type: %s  [N] Back"},
    {"mod_password.no_keyboard",    "No keyboard connected"},
    {"mod_password.type_failed",    "Typing failed"},
    {"mod_password.enter_password", "Enter password"},
    {"mod_password.generate",       "Generate random"},
};

static void registerStrings() {
    ui::I18n::instance().registerEnglishTable(kStrings, std::size(kStrings));
}

/** \brief Serial command handlers for password module. */

static constexpr const char* CMD_MODULE = "password";

using cdc::core::skipSpaces;
using cdc::core::nextToken;

/**
 * \brief Validates that a slot number is within the configured password range.
 * \param slot Logical slot number.
 * \return `true` if slot index is in range.
 */
static bool isValidSlot(uint16_t slot) {
    auto& store = PasswordStore::instance();
    return store.hasSlotRange() && slot < store.capacity();
}

/**
 * \brief Parses a slot argument and checks it against the password range.
 * \param text Slot argument.
 * \param slot Output: logical slot number.
 * \return `true` if \p text is a decimal slot number in range.
 */
static bool parseSlot(const char* text, uint16_t* slot) {
    unsigned long value = 0;
    if (!cdc::serial::parseNumberArg(text, PasswordStore::instance().capacity(), value)) return false;
    *slot = static_cast<uint16_t>(value);
    return isValidSlot(*slot);
}

/**
 * \brief Serial command handler listing all password entries.
 * \param args Unused command arguments.
 */
static void cmd_password_list(const char* args) {
    (void)args;
    auto& store = PasswordStore::instance();
    if (!store.hasSlotRange()) {
        cdc::serial::Console::printf("ERROR: slot map not configured\r\n");
        return;
    }
    uint16_t cap = store.capacity();
    if (cap == 0) {
        cdc::serial::Console::printf("(no entries)\r\n");
        return;
    }
    auto list = std::unique_ptr<PasswordStore::EntryIndex[]>(new (std::nothrow) PasswordStore::EntryIndex[cap]);
    if (!list) {
        cdc::serial::Console::printf("ERROR: out of memory\r\n");
        return;
    }
    uint16_t count = 0;
    if (!store.listEntriesSorted(list.get(), cap, &count)) {
        cdc::serial::Console::printf("ERROR: list failed\r\n");
        return;
    }
    if (count == 0) {
        cdc::serial::Console::printf("(no entries)\r\n");
        return;
    }
    for (uint16_t i = 0; i < count; i++) {
        cdc::serial::Console::printf("slot %u: %s\r\n", list[i].slot, list[i].title);
    }
}

/**
 * \brief Serial command handler printing one password entry by index.
 * \param args Command arguments (`<index>`).
 */
static void cmd_password_get(const char* args) {
    char slotBuf[8] = {};
    const char* p = nextToken(args, slotBuf, sizeof(slotBuf));
    if (!p || !slotBuf[0]) {
        cdc::serial::Console::printf("Usage: PASSWORD GET <slot>\r\n");
        return;
    }
    uint16_t slot = 0;
    if (!parseSlot(slotBuf, &slot)) {
        cdc::serial::Console::printf("ERROR: slot out of range\r\n");
        return;
    }
    PasswordEntry entry = {};
    ZeroizeOnExit<PasswordEntry> wipeEntry(entry);
    if (!PasswordStore::instance().readEntry(slot, &entry)) {
        cdc::serial::Console::printf("ERROR: empty slot or read failed\r\n");
        return;
    }
    cdc::serial::Console::printf("Title: %s\r\n", entry.title);
    cdc::serial::Console::printf("Username: %s\r\n", entry.username);
    cdc::serial::Console::printf("Password: %s\r\n", entry.password);
    cdc::serial::Console::printf("URL: %s\r\n", entry.url);
    if (entry.totpSlot == PasswordStore::TOTP_SLOT_NONE) {
        cdc::serial::Console::printf("TOTP Slot: none\r\n");
    } else {
        cdc::serial::Console::printf("TOTP Slot: %u\r\n", entry.totpSlot);
    }
    cdc::serial::Console::printf("Notes: %s\r\n", entry.notes);
}

/// Length of a generated password.
static constexpr size_t kGeneratedLen = 16;

/**
 * \brief Generates a random password of kGeneratedLen characters from a-z A-Z 0-9 $!%=.
 *
 * Random bytes come from ISecureElement::getRandomStrict; a byte at or above the
 * largest multiple of the charset size is drawn again, so every character is
 * equally likely.
 * \param out Output buffer.
 * \param outSize Size of \p out, at least kGeneratedLen + 1.
 * \return `false` when no random bytes were available; \p out is then empty.
 */
static bool generateRandomPassword(char* out, size_t outSize) {
    static constexpr char kCharset[] =
        "abcdefghijklmnopqrstuvwxyz"
        "ABCDEFGHIJKLMNOPQRSTUVWXYZ"
        "0123456789"
        "$!%=";
    static constexpr size_t kCharsetLen = sizeof(kCharset) - 1;
    static constexpr unsigned kUnbiasedLimit = 256 - 256 % kCharsetLen;
    if (!out || outSize < kGeneratedLen + 1) return false;
    out[0] = '\0';
    auto* se = cdc::hal::getSecureElementInstance();
    if (!se) return false;

    uint8_t rand[kGeneratedLen * 2];
    size_t used = sizeof(rand);
    size_t len = 0;
    bool ok = true;
    while (len < kGeneratedLen) {
        if (used == sizeof(rand)) {
            if (!se->getRandomStrict(rand, sizeof(rand))) {
                ok = false;
                break;
            }
            used = 0;
        }
        const uint8_t r = rand[used++];
        if (r < kUnbiasedLimit) out[len++] = kCharset[r % kCharsetLen];
    }
    mbedtls_platform_zeroize(rand, sizeof(rand));
    if (!ok) {
        mbedtls_platform_zeroize(out, len);
        len = 0;
    }
    out[len] = '\0';
    return ok;
}

/**
 * \brief Parses a TOTP slot reference.
 * \param text Decimal number.
 * \param slot Output: slot number 0 to 254.
 * \return `true` for a number below PasswordStore::TOTP_SLOT_NONE.
 */
static bool parseTotpSlot(const char* text, uint8_t* slot) {
    unsigned long value = 0;
    if (!cdc::serial::parseNumberArg(text, PasswordStore::TOTP_SLOT_NONE, value)) return false;
    *slot = static_cast<uint8_t>(value);
    return true;
}

/**
 * \brief Copies shell text into an entry field, turning `\ ` into a space.
 * \param dst Entry field, left unchanged when the text does not fit.
 * \param dstSize Size of \p dst, terminator included.
 * \param src Text.
 * \return `false` when the unescaped text is longer than `dstSize - 1`.
 */
static bool setFieldText(char* dst, size_t dstSize, const char* src) {
    std::string text(src);
    cdc::core::unescapeSpaces(text.data());
    const size_t len = strlen(text.c_str());
    const bool fits = len < dstSize;
    if (fits) {
        memset(dst, 0, dstSize);
        memcpy(dst, text.c_str(), len);
    }
    mbedtls_platform_zeroize(text.data(), text.size());
    return fits;
}

/**
 * \brief Reads the value token of a PASSWORD ADD option into an entry field.
 * \param p Cursor after the option name.
 * \param dst Entry field.
 * \param dstSize Size of \p dst, terminator included.
 * \param option Option name for the error message.
 * \return Cursor after the value, or `nullptr` after printing an error.
 */
static const char* readOptionValue(const char* p, char* dst, size_t dstSize, const char* option) {
    const char* next = nextToken(p, dst, dstSize);
    if (!next) {
        cdc::serial::Console::printf("ERROR: %s value too long (max %u)\r\n", option,
                                     static_cast<unsigned>(dstSize - 1));
        return nullptr;
    }
    if (!dst[0]) {
        cdc::serial::Console::printf("ERROR: %s needs a value\r\n", option);
        return nullptr;
    }
    return next;
}

/**
 * \brief Serial command handler adding one password entry.
 * \param args Command arguments (`<slot|x> <title> [options]`, see ADD_USAGE).
 */
static void cmd_password_add(const char* args) {
    PasswordEntry entry = {};
    ZeroizeOnExit<PasswordEntry> wipeEntry(entry);
    entry.totpSlot = PasswordStore::TOTP_SLOT_NONE;

    static constexpr const char* ADD_USAGE =
        "Usage: PASSWORD ADD <slot|x> <title> [--user <v>] [--password <v> | --generate]\r\n"
        "                    [--url <v>] [--totp <n>] [--notes <text>]\r\n"
        "  <slot>: target slot, or 'x' for the next free slot. Overwrites an occupied slot.\r\n"
        "  --generate: random 16-character password, shown by PASSWORD GET.\r\n"
        "  --totp: linked TOTP slot 0-254. --notes takes the rest of the line.\r\n"
        "  Use '\\ ' for spaces inside the other values.\r\n";

    char slotBuf[8] = {};
    const char* p = nextToken(args, slotBuf, sizeof(slotBuf));
    if (!p || !slotBuf[0]) {
        cdc::serial::Console::printf("%s", ADD_USAGE);
        return;
    }
    p = nextToken(p, entry.title, sizeof(entry.title));
    if (!p) {
        cdc::serial::Console::printf("ERROR: title too long (max %u)\r\n", PasswordStore::TITLE_LEN);
        return;
    }
    if (!entry.title[0]) {
        cdc::serial::Console::printf("%s", ADD_USAGE);
        return;
    }

    bool generate = false;
    while (*skipSpaces(p)) {
        char option[12] = {};
        p = nextToken(p, option, sizeof(option));
        if (!p) {
            cdc::serial::Console::printf("%s", ADD_USAGE);
            return;
        }
        if (strcmp(option, "--user") == 0) {
            p = readOptionValue(p, entry.username, sizeof(entry.username), option);
        } else if (strcmp(option, "--password") == 0) {
            p = readOptionValue(p, entry.password, sizeof(entry.password), option);
        } else if (strcmp(option, "--url") == 0) {
            p = readOptionValue(p, entry.url, sizeof(entry.url), option);
        } else if (strcmp(option, "--generate") == 0) {
            generate = true;
        } else if (strcmp(option, "--totp") == 0) {
            char totpBuf[8] = {};
            p = readOptionValue(p, totpBuf, sizeof(totpBuf), option);
            if (p && !parseTotpSlot(totpBuf, &entry.totpSlot)) {
                cdc::serial::Console::printf("ERROR: totp slot out of range (0-254)\r\n");
                return;
            }
        } else if (strcmp(option, "--notes") == 0) {
            if (!setFieldText(entry.notes, sizeof(entry.notes), skipSpaces(p))) {
                cdc::serial::Console::printf("ERROR: notes too long (max %u)\r\n",
                                             static_cast<unsigned>(PasswordStore::NOTES_LEN));
                return;
            }
            break;
        } else {
            cdc::serial::Console::printf("%s", ADD_USAGE);
            return;
        }
        if (!p) return;
    }

    if (generate) {
        if (entry.password[0]) {
            cdc::serial::Console::printf("ERROR: use either --password or --generate\r\n");
            return;
        }
        if (!generateRandomPassword(entry.password, sizeof(entry.password))) {
            cdc::serial::Console::printf("ERROR: no random source\r\n");
            return;
        }
    }

    auto& store = PasswordStore::instance();
    uint16_t slot = 0;
    if (strcmp(slotBuf, "x") == 0) {
        if (!store.findFreeLogicalSlot(&slot)) {
            cdc::serial::Console::printf("ERROR: no free slots\r\n");
            return;
        }
    } else if (!parseSlot(slotBuf, &slot)) {
        cdc::serial::Console::printf("ERROR: slot out of range\r\n");
        return;
    }

    if (store.addEntryAt(slot, entry)) {
        cdc::serial::Console::printf("OK (slot %u)\r\n", slot);
    } else {
        cdc::serial::Console::printf("ERROR\r\n");
    }
}

/**
 * \brief Serial command handler editing one field of a password entry.
 *        Usage: PASSWORD EDIT <slot> <field> [value]
 *        Field: title | username | password | url | totp | notes. Without a
 *        value the field is cleared.
 */
static void cmd_password_edit(const char* args) {
    char slotBuf[8] = {};
    char field[16] = {};
    const char* usage =
        "Usage: PASSWORD EDIT <slot> <title|username|password|url|totp|notes> [value]\r\n"
        "  Without a value the field is cleared. Use '\\ ' for spaces inside values.\r\n";

    const char* p = nextToken(args, slotBuf, sizeof(slotBuf));
    if (!p || !slotBuf[0]) {
        cdc::serial::Console::printf("%s", usage);
        return;
    }
    p = nextToken(p, field, sizeof(field));
    if (!p || !field[0]) {
        cdc::serial::Console::printf("%s", usage);
        return;
    }

    uint16_t slot = 0;
    if (!parseSlot(slotBuf, &slot)) {
        cdc::serial::Console::printf("ERROR: slot out of range\r\n");
        return;
    }

    PasswordEntry entry = {};
    ZeroizeOnExit<PasswordEntry> wipeEntry(entry);
    if (!PasswordStore::instance().readEntry(slot, &entry)) {
        cdc::serial::Console::printf("ERROR: empty slot or read failed\r\n");
        return;
    }

    const char* value = skipSpaces(p);
    if (strcasecmp(field, "totp") == 0) {
        if (!value[0]) {
            entry.totpSlot = PasswordStore::TOTP_SLOT_NONE;
        } else if (!parseTotpSlot(value, &entry.totpSlot)) {
            cdc::serial::Console::printf("ERROR: totp slot out of range (0-254)\r\n");
            return;
        }
    } else {
        const struct {
            const char* name;
            char* text;
            size_t size;
        } kTextFields[] = {
            {"title",    entry.title,    sizeof(entry.title)},
            {"username", entry.username, sizeof(entry.username)},
            {"password", entry.password, sizeof(entry.password)},
            {"url",      entry.url,      sizeof(entry.url)},
            {"notes",    entry.notes,    sizeof(entry.notes)},
        };
        const auto* target = std::find_if(std::begin(kTextFields), std::end(kTextFields),
                                          [&](const auto& f) { return strcasecmp(field, f.name) == 0; });
        if (target == std::end(kTextFields)) {
            cdc::serial::Console::printf("%s", usage);
            return;
        }
        if (!setFieldText(target->text, target->size, value)) {
            cdc::serial::Console::printf("ERROR: %s too long (max %u)\r\n", target->name,
                                         static_cast<unsigned>(target->size - 1));
            return;
        }
    }

    bool ok = PasswordStore::instance().updateEntry(slot, entry);
    cdc::serial::Console::printf(ok ? "OK\r\n" : "ERROR\r\n");
}

/**
 * \brief Serial command handler deleting one password entry by index.
 * \param args Command arguments (`<index>`).
 */
static void cmd_password_del(const char* args) {
    char slotBuf[8] = {};
    const char* p = nextToken(args, slotBuf, sizeof(slotBuf));
    if (!p || !slotBuf[0]) {
        cdc::serial::Console::printf("Usage: PASSWORD DEL <slot>\r\n");
        return;
    }
    uint16_t slot = 0;
    if (!parseSlot(slotBuf, &slot)) {
        cdc::serial::Console::printf("ERROR: slot out of range\r\n");
        return;
    }
    bool ok = PasswordStore::instance().deleteEntry(slot);
    cdc::serial::Console::printf(ok ? "OK\r\n" : "ERROR\r\n");
}

static const cdc::serial::SubCommand kPasswordSubs[] = {
    {"LIST", "",                                                                        "List password entries (sorted by title)", cmd_password_list},
    {"GET",  "<slot>",                                                                  "Show one entry by slot",                  cmd_password_get},
    {"ADD",  "<slot|x> <title> [--user|--password|--url|--totp <v>] [--generate] [--notes <text>]", "Add entry, 'x' for the next free slot", cmd_password_add},
    {"EDIT", "<slot> <field> [value]",                                                   "Edit or clear one field of an entry",     cmd_password_edit},
    {"DEL",  "<slot>",                                                                  "Delete entry by slot",                    cmd_password_del},
    {nullptr, nullptr, nullptr, nullptr},
};

static void cmd_password(const char* args) {
    // The shell line is CP437, stored entries are UTF-8.
    std::string utf8 = cdc::core::cp437::toUtf8(args);
    cdc::serial::dispatchSubCommand("PASSWORD", utf8.c_str(), kPasswordSubs);
    mbedtls_platform_zeroize(utf8.data(), utf8.size());
}

/**
 * \brief Registers serial commands exposed by the password module.
 */
static void registerCommands() {
    auto& reg = cdc::serial::getCommandRegistry();
    reg.registerCommand({"PASSWORD",
                         "Password vault: LIST/GET/ADD/EDIT/DEL",
                         cmd_password, CMD_MODULE, true, kPasswordSubs, true});
}

/** \brief Password module UI state and reusable view instances. */

static ui::ListView s_listView;
static ui::T9InputView s_t9Input;
/** \brief Detail view whose footer names the host that receives the typed password. */
class PasswordDetailView : public ui::InfoView {
public:
    /** \brief Offers or withdraws the Type hint; call after init(). */
    void setTyping(bool typing) { typing_ = typing; }

    void onEnter(void* context) override {
        ui::InfoView::onEnter(context);
        strlcpy(shownHint_, getFooterHint(), sizeof(shownHint_));
    }

    /** \brief Redraws once the receiving host changed. */
    void onTick(uint32_t nowMs) override {
        ui::InfoView::onTick(nowMs);
        if (nowMs - lastCheckMs_ < HINT_CHECK_MS) return;
        lastCheckMs_ = nowMs;
        const char* hint = getFooterHint();
        if (strcmp(hint, shownHint_) == 0) return;
        strlcpy(shownHint_, hint, sizeof(shownHint_));
        markDirty();
    }

    const char* getFooterHint() const override {
        auto* kb = core::getKeyboard();
        if (!typing_ || !kb) return ui::InfoView::getFooterHint();
        return ui::typeHint(*kb, "mod_password.hint_type", "mod_password.hint_type_host");
    }

private:
    static constexpr uint32_t HINT_CHECK_MS = 1000;

    bool typing_ = false;
    uint32_t lastCheckMs_ = 0;
    char shownHint_[64] = {};
};

static PasswordDetailView s_infoView;
static bool s_viewsInitialized = false;

static ui::ListItem* s_listItems = nullptr;
static PasswordStore::EntryIndex* s_entries = nullptr;
static uint16_t s_entryCount = 0;
static uint16_t s_capacity = 0;

static uint16_t s_activeSlot = 0;

struct WizardState {
    PasswordEntry entry;
    bool editMode;
    uint16_t editSlot;
};

EXT_RAM_BSS_ATTR static WizardState s_wizard = {};

static constexpr uint16_t NOTES_INPUT_MAX =
    (PasswordStore::NOTES_LEN < ui::T9InputView::MAX_TEXT_LEN)
        ? static_cast<uint16_t>(PasswordStore::NOTES_LEN)
        : static_cast<uint16_t>(ui::T9InputView::MAX_TEXT_LEN);

/**
 * \brief Releases dynamic buffers used by the password list view.
 */
static void freeListBuffers() {
    delete[] s_listItems;
    delete[] s_entries;
    s_listItems = nullptr;
    s_entries = nullptr;
    s_capacity = 0;
    s_entryCount = 0;
}

/**
 * \brief Ensures list and entry buffers are allocated for current store capacity.
 * \return `true` when buffers are ready for use.
 */
static bool ensureListBuffers() {
    uint16_t cap = PasswordStore::instance().capacity();
    if (cap == 0) return false;
    if (cap == s_capacity && s_listItems && s_entries) return true;

    delete[] s_listItems;
    delete[] s_entries;
    s_listItems = nullptr;
    s_entries = nullptr;
    s_capacity = 0;

    s_listItems = new (std::nothrow) ui::ListItem[cap + 1];
    s_entries = new (std::nothrow) PasswordStore::EntryIndex[cap];
    if (!s_listItems || !s_entries) {
        delete[] s_listItems;
        delete[] s_entries;
        s_listItems = nullptr;
        s_entries = nullptr;
        s_capacity = 0;
        return false;
    }
    s_capacity = cap;
    return true;
}

/**
 * \brief Rebuilds password list items from sorted store entries.
 * \return `false` if the list could not be built; after an allocation failure
 *         the module is stopped and `s_listView` is off the view stack.
 */
static bool rebuildList() {
    if (!PasswordStore::instance().hasSlotRange()) {
        ui::showToastError(ui::tr("mod_password.slot_error"));
        return false;
    }
    if (!ensureListBuffers()) {
        cdc::core::ModuleRegistry::instance().reportModuleError(PasswordModule::instance().getName(),
                                                               "Password list allocation failed");
        return false;
    }
    s_entryCount = 0;
    s_listItems[0] = {ui::tr("mod_password.new_entry"), 0, false, nullptr};

    uint16_t count = 0;
    PasswordStore::instance().listEntriesSorted(s_entries, s_capacity, &count);
    s_entryCount = count;

    for (uint16_t i = 0; i < s_entryCount; i++) {
        uint16_t idx = static_cast<uint16_t>(i + 1);
        ui::render::utf8ToCp437Inplace(s_entries[i].title);
        s_listItems[idx].label = s_entries[i].title;
        s_listItems[idx].icon = 0;
        s_listItems[idx].iconDisabled = false;
        s_listItems[idx].userData = reinterpret_cast<void*>(static_cast<uintptr_t>(s_entries[i].slot));
    }

    s_listView.init(ui::tr("mod_password.title"), s_listItems, static_cast<uint16_t>(s_entryCount + 1));
s_listView.setHint(ui::tr("mod_password.hint_list"));
    return true;
}

/** \brief Shared output buffer used for keyboard typing callback payload. */
static char s_passwordToType[PasswordStore::PASSWORD_LEN + 1] = {};

/** \brief Text of the detail view. */
static EXT_RAM_BSS_ATTR char s_detailText[ui::InfoView::MAX_TEXT_LEN];
/** \brief Password of the detail view as shown (CP437), spelled for speech output. */
static EXT_RAM_BSS_ATTR char s_detailPassword[PasswordStore::PASSWORD_LEN + 1];
/// The password line of the detail view, spelled in groups of four.
static ui::LabeledValue s_passwordSpell{s_detailText, nullptr, s_detailPassword, ui::SPELL_GROUP_PASSWORD};

/**
 * \brief Wipes the plaintext the UI keeps after its views are gone: the
 *        password to type, the detail text and its InfoView copy, the wizard.
 */
static void wipeUiSecrets() {
    mbedtls_platform_zeroize(s_passwordToType, sizeof(s_passwordToType));
    mbedtls_platform_zeroize(s_detailText, sizeof(s_detailText));
    mbedtls_platform_zeroize(s_detailPassword, sizeof(s_detailPassword));
    mbedtls_platform_zeroize(&s_wizard, sizeof(s_wizard));
    // InfoView copies with strncpy, which zero-fills the rest of its buffer.
    s_infoView.init("", "");
}

/**
 * \brief Types currently selected password through attached keyboard provider;
 *        with several hosts the user chooses one first.
 * \param userData Optional user pointer (unused).
 */
static void onTypePassword(void* userData) {
    (void)userData;
    auto* kb = core::getKeyboard();
    if (kb && kb->isConnected()) {
        if (s_passwordToType[0]) {
            if (ui::chooseTypingHost(*kb, onTypePassword)) return;
            if (kb->typeString(s_passwordToType)) {
                ui::showToastSuccess(ui::typedMessage().c_str());
            } else {
                ui::showToastError(ui::tr("mod_password.type_failed"));
            }
        }
    } else {
        ui::showToastError(ui::tr("mod_password.no_keyboard"));
    }
}

/**
 * \brief Shows full entry details in the info view for a slot.
 * \param slot Logical password slot.
 */
static void showDetails(uint16_t slot) {
    PasswordEntry entry = {};
    ZeroizeOnExit<PasswordEntry> wipeEntry(entry);
    if (!PasswordStore::instance().readEntry(slot, &entry)) {
        ui::showToastError(ui::tr("core.failed"));
        return;
    }

    // Store password for type callback
    strncpy(s_passwordToType, entry.password, sizeof(s_passwordToType) - 1);
    s_passwordToType[sizeof(s_passwordToType) - 1] = '\0';

    for (char* field : {entry.title, entry.username, entry.password, entry.url, entry.notes}) {
        ui::render::utf8ToCp437Inplace(field);
    }
    strlcpy(s_detailPassword, entry.password, sizeof(s_detailPassword));

    char totpBuf[16] = {};
    const char* emptyText = ui::tr("core.empty");
    char emptyWrapped[16] = {};
    snprintf(emptyWrapped, sizeof(emptyWrapped), "(%s)", emptyText);
    const char* totpText = emptyWrapped;
    if (entry.totpSlot != PasswordStore::TOTP_SLOT_NONE) {
        snprintf(totpBuf, sizeof(totpBuf), "%u", entry.totpSlot);
        totpText = totpBuf;
    }
    const char* usernameText = entry.username[0] ? entry.username : emptyWrapped;
    const char* passwordText = entry.password[0] ? entry.password : emptyWrapped;
    const char* urlText = entry.url[0] ? entry.url : emptyWrapped;
    const char* notesText = entry.notes[0] ? entry.notes : emptyWrapped;

    s_passwordSpell.label = ui::tr("mod_password.password");
    snprintf(s_detailText, sizeof(s_detailText), "%s: %s\n%s: %s\n%s: %s\n%s: %s\n%s: %s\n%s: %s",
             ui::tr("mod_password.field_title"), entry.title, ui::tr("mod_password.username"), usernameText,
             s_passwordSpell.label, passwordText, ui::tr("mod_password.url"), urlText,
             ui::tr("mod_password.totp_slot_label"), totpText, ui::tr("mod_password.notes"), notesText);

    s_infoView.init(ui::tr("core.details"), s_detailText);
    if (entry.password[0]) s_infoView.setAmendedText(s_detailText, ui::spellLabeledLine, &s_passwordSpell);

    // Set up Type callback if keyboard is available
    auto* kb = core::getKeyboard();
    const bool typing = kb && kb->isConnected() && s_passwordToType[0];
    s_infoView.setYesNoCallbacks(typing ? onTypePassword : nullptr, nullptr, nullptr);
    s_infoView.setTyping(typing);

    ui::ViewStack::instance().push(&s_infoView);
}

/**
 * \brief Persists wizard add/edit changes and returns to list view.
 */
static void wizardFinish() {
    bool ok = false;
    if (s_wizard.editMode) {
        ok = PasswordStore::instance().updateEntry(s_wizard.editSlot, s_wizard.entry);
    } else {
        ok = PasswordStore::instance().addEntry(s_wizard.entry);
    }

    mbedtls_platform_zeroize(&s_wizard, sizeof(s_wizard));
    if (ok) {  // PasswordStore reports the outcome
        s_listView.preservePosition();
        if (rebuildList()) {
            ui::ViewStack::instance().popToAnchor(&s_listView);
        }
    }
}

/**
 * \brief Pushes a configured T9 input step for wizard flow.
 * \param title Step title.
 * \param initialText Initial input text.
 * \param maxLen Maximum accepted text length.
 * \param onSave Save callback for this step.
 */
static void pushT9WizardStep(const char* title, const char* initialText,
                             uint16_t maxLen, ui::T9InputView::SaveCallback onSave) {
    s_t9Input.init(title, initialText, maxLen);
    s_t9Input.setOnSave(onSave);
    ui::ViewStack::instance().push(&s_t9Input);
}

static void onWizardTitle(const char* text);
static void onWizardUsername(const char* text);
static void onWizardPassword(const char* text);
static void onWizardUrl(const char* text);
static void onWizardTotp(const char* text);
static void onWizardNotes(const char* text);

/**
 * \brief Starts add-entry wizard with empty fields.
 */
static void wizardStart() {
    memset(&s_wizard, 0, sizeof(s_wizard));
    s_wizard.entry.totpSlot = PasswordStore::TOTP_SLOT_NONE;
    s_wizard.editMode = false;
    s_wizard.editSlot = 0;

    pushT9WizardStep(ui::tr("mod_password.field_title"), nullptr, PasswordStore::TITLE_LEN, onWizardTitle);
}

/**
 * \brief Starts edit-entry wizard prefilled with existing slot data.
 * \param slot Logical slot to edit.
 */
static void wizardEdit(uint16_t slot) {
    PasswordEntry entry = {};
    ZeroizeOnExit<PasswordEntry> wipeEntry(entry);
    if (!PasswordStore::instance().readEntry(slot, &entry)) {
        ui::showToastError(ui::tr("core.failed"));
        return;
    }

    memset(&s_wizard, 0, sizeof(s_wizard));
    s_wizard.entry = entry;
    s_wizard.editMode = true;
    s_wizard.editSlot = slot;

    pushT9WizardStep(ui::tr("mod_password.field_title"), s_wizard.entry.title, PasswordStore::TITLE_LEN, onWizardTitle);
}

/**
 * \brief Saves title field and advances to username step.
 * \param text Entered title text.
 */
static void onWizardTitle(const char* text) {
    strncpy(s_wizard.entry.title, text ? text : "", sizeof(s_wizard.entry.title) - 1);
    s_wizard.entry.title[sizeof(s_wizard.entry.title) - 1] = '\0';
    pushT9WizardStep(ui::tr("mod_password.username"), s_wizard.entry.username, PasswordStore::USERNAME_LEN, onWizardUsername);
}

/**
 * \brief Opens the password T9 step, prefilled with the current password.
 */
static void onWizardEnterPassword() {
    pushT9WizardStep(ui::tr("mod_password.password"), s_wizard.entry.password, PasswordStore::PASSWORD_LEN, onWizardPassword);
    s_t9Input.setSpelled(true);
}

/**
 * \brief Stores a generated random password and advances to the URL step.
 */
static void onWizardGeneratePassword() {
    if (!generateRandomPassword(s_wizard.entry.password, sizeof(s_wizard.entry.password))) {
        ui::showToastError(ui::tr("core.failed"));
        return;
    }
    pushT9WizardStep(ui::tr("mod_password.url"), s_wizard.entry.url, PasswordStore::URL_LEN, onWizardUrl);
}

/**
 * \brief Saves username field and offers to enter or generate the password.
 * \param text Entered username text.
 */
static void onWizardUsername(const char* text) {
    strncpy(s_wizard.entry.username, text ? text : "", sizeof(s_wizard.entry.username) - 1);
    s_wizard.entry.username[sizeof(s_wizard.entry.username) - 1] = '\0';
    static const ui::ContextMenuItem items[] = {
        {ui::tr("mod_password.enter_password"), onWizardEnterPassword},
        {ui::tr("mod_password.generate"), onWizardGeneratePassword},
    };
    ui::showContextMenu(ui::tr("mod_password.password"), items, std::size(items));
}

/**
 * \brief Saves password field and advances to URL step.
 * \param text Entered password text.
 */
static void onWizardPassword(const char* text) {
    strncpy(s_wizard.entry.password, text ? text : "", sizeof(s_wizard.entry.password) - 1);
    s_wizard.entry.password[sizeof(s_wizard.entry.password) - 1] = '\0';
    pushT9WizardStep(ui::tr("mod_password.url"), s_wizard.entry.url, PasswordStore::URL_LEN, onWizardUrl);
}

/**
 * \brief Saves URL field and advances to optional TOTP slot step.
 * \param text Entered URL text.
 */
static void onWizardUrl(const char* text) {
    strncpy(s_wizard.entry.url, text ? text : "", sizeof(s_wizard.entry.url) - 1);
    s_wizard.entry.url[sizeof(s_wizard.entry.url) - 1] = '\0';

    char totpBuf[8] = {};
    if (s_wizard.entry.totpSlot != PasswordStore::TOTP_SLOT_NONE) {
        snprintf(totpBuf, sizeof(totpBuf), "%u", s_wizard.entry.totpSlot);
    }
    pushT9WizardStep(ui::tr("mod_password.totp_slot"), totpBuf, 3, onWizardTotp);
}

/**
 * \brief Validates and saves optional TOTP slot, then advances to notes step.
 * \param text Entered TOTP slot text.
 */
static void onWizardTotp(const char* text) {
    if (!text || !text[0]) {
        s_wizard.entry.totpSlot = PasswordStore::TOTP_SLOT_NONE;
    } else if (!parseTotpSlot(text, &s_wizard.entry.totpSlot)) {
        ui::showToastError(ui::tr("mod_password.invalid_input"));
        pushT9WizardStep(ui::tr("mod_password.totp_slot"), text, 3, onWizardTotp);
        return;
    }

    pushT9WizardStep(ui::tr("mod_password.notes"), s_wizard.entry.notes, NOTES_INPUT_MAX, onWizardNotes);
}

/**
 * \brief Saves notes field and completes wizard persistence.
 * \param text Entered notes text.
 */
static void onWizardNotes(const char* text) {
    strncpy(s_wizard.entry.notes, text ? text : "", sizeof(s_wizard.entry.notes) - 1);
    s_wizard.entry.notes[sizeof(s_wizard.entry.notes) - 1] = '\0';
    wizardFinish();
}

/**
 * \brief Opens details view for currently active entry.
 */
static void onMenuView() {
    showDetails(s_activeSlot);
}

/**
 * \brief Opens edit wizard for currently active entry.
 */
static void onMenuEdit() {
    wizardEdit(s_activeSlot);
}

/**
 * \brief Confirmation callback deleting selected entry slot.
 * \param userData Pointer to selected slot value.
 */
static void onMenuDeleteConfirm(void* userData) {
    uint16_t slot = *static_cast<uint16_t*>(userData);
    if (PasswordStore::instance().deleteEntry(slot)) {  // reports its outcome
        s_listView.preservePosition();
        if (rebuildList()) {
            ui::ViewStack::instance().popToAnchor(&s_listView);
        }
    }
}

/**
 * \brief Opens delete confirmation dialog for currently active entry.
 */
static void onMenuDelete() {
    static uint16_t slot = 0;
    slot = s_activeSlot;
    ui::showConfirm(ui::tr("mod_password.confirm_delete"), onMenuDeleteConfirm, nullptr,
                    ui::ConfirmView::Icon::WARNING, &slot);
}

/**
 * \brief Opens contextual action menu for selected list entry.
 * \param index Selected row index.
 * \param userData Optional user pointer (unused).
 */
static void onListMenu(uint16_t index, void* userData) {
    (void)userData;
    if (index == 0) {
        static ui::ContextMenuItem items[] = {
            {ui::tr("mod_password.new_entry"), []() { wizardStart(); }}
        };
        ui::showContextMenu(ui::tr("mod_password.actions"), items, 1);
        return;
    }
    if (index - 1 >= s_entryCount) return;
    s_activeSlot = s_entries[index - 1].slot;

    static ui::ContextMenuItem items[] = {
        {ui::tr("mod_password.view"), onMenuView},
        {ui::tr("mod_password.edit"), onMenuEdit},
        {ui::tr("core.delete"), onMenuDelete}
    };
    ui::showContextMenu(ui::tr("mod_password.actions"), items, 3);
}

/**
 * \brief Handles direct selection from list view (view existing or add new).
 * \param index Selected row index.
 * \param userData Optional user pointer (unused).
 */
static void onListSelect(uint16_t index, void* userData) {
    (void)userData;
    if (index == 0) {
        wizardStart();
        return;
    }
    if (index - 1 >= s_entryCount) return;
    s_activeSlot = s_entries[index - 1].slot;
    showDetails(s_activeSlot);
}

/**
 * \brief Returns singleton password module instance.
 * \return Module singleton reference.
 */
PasswordModule& PasswordModule::instance() {
    static PasswordModule inst;
    return inst;
}

/**
 * \brief Initializes module resources, translations, and slot mapping.
 * \return `true` if module initialization succeeded.
 */
bool PasswordModule::init() {
    LOG_I(TAG, "Initializing Password module");
    registerStrings();

    core::ModuleRegistry::instance().registerModule(this);
    if (slotRange_.hasRmem) {
        PasswordStore::instance().setSlotRange(slotRange_);
        core::ModuleRegistry::instance().clearModuleErrorByName(getName());
    } else {
        core::ModuleRegistry::instance().reportModuleError(getName(), "Password slot range missing");
        state_ = core::ServiceState::ERROR;
        return false;
    }
    state_ = core::ServiceState::INITIALIZED;
    return true;
}

/**
 * \brief Starts the password module and registers its shell commands.
 * \return `true` if the start transition succeeded.
 */
bool PasswordModule::start() {
    if (!ModuleBase::start()) {
        return false;
    }
    registerCommands();
    return true;
}

/**
 * \brief Stops the password module, removes its shell commands and list view,
 *        and frees list resources.
 */
void PasswordModule::stop() {
    cdc::serial::getCommandRegistry().unregisterModule(CMD_MODULE);
    ui::ViewStack::instance().remove(&s_listView);
    freeListBuffers();
    wipeUiSecrets();
    ModuleBase::stop();
}

/**
 * \brief Wipes the UI plaintext buffers; locking has already returned the
 *        view stack to the lock screen.
 */
void PasswordModule::onLock() {
    wipeUiSecrets();
}

/**
 * \brief Stores assigned Tropic slot range for this module.
 * \param range Slot assignment provided by registry.
 */
void PasswordModule::setSlotRange(const core::IModule::SlotRange& range) {
    slotRange_ = range;
}

/**
 * \brief Declares slot requirements for password storage.
 * \return Slot request structure.
 */
core::IModule::SlotRequest PasswordModule::getSlotRequest() const {
    core::IModule::SlotRequest req = {};
    req.mapName = getName();
    req.minRmemSlots = 1;
    return req;
}

/**
 * \brief Provides main-menu entry for password module UI.
 * \param items Output array for menu items.
 * \param maxItems Maximum writable entries in `items`.
 * \return Number of populated menu items.
 */
uint8_t PasswordModule::getMenuItems(core::ModuleMenuItem* items, uint8_t maxItems) {
    if (!items || maxItems == 0) return 0;

    items[0] = {ui::tr("mod_password.title"), 55, []() -> ui::IView* {
        if (!s_viewsInitialized) {
            s_listView.setOnSelect(onListSelect);
            s_listView.setOnMenu(onListMenu);
            s_viewsInitialized = true;
        }
        if (!PasswordStore::instance().hasSlotRange()) {
            ui::showToastError(ui::tr("mod_password.slot_error"));
            return nullptr;
        }
        return rebuildList() ? &s_listView : nullptr;
    }, nullptr, getName(), core::MenuLocation::MAIN_MENU, nullptr, "tool.passwords"};

    return 1;
}

/// Schema version written to and expected from the password backup section.
static constexpr int kSchemaVer = 1;

/**
 * \brief Exports all vault entries into the module's backup section.
 *
 * Writes `schema_ver` and an `entries` array; each element carries the full
 * set of stored fields, passwords in plaintext inside the encrypted backup
 * container. Returns `false` when there are no entries.
 *
 * \param out cJSON object that forms the module's section in the backup file.
 * \return `true` if at least one entry was exported.
 */
bool PasswordModule::exportBackup(cJSON* out) {
    if (!out) return false;

    auto& store = PasswordStore::instance();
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
        auto& store = PasswordStore::instance();

        uint16_t logical = 0;
        if (!store.toLogicalSlot(slot, &logical)) return;

        PasswordEntry entry = {};
        ZeroizeOnExit<PasswordEntry> wipeEntry(entry);
        if (!store.readEntry(logical, &entry)) return;

        cJSON* obj = cJSON_CreateObject();
        if (!obj) return;

        cJSON_AddStringToObject(obj, "title",     entry.title);
        cJSON_AddStringToObject(obj, "username",  entry.username);
        cJSON_AddStringToObject(obj, "password",  entry.password);
        cJSON_AddStringToObject(obj, "url",       entry.url);
        cJSON_AddStringToObject(obj, "notes",     entry.notes);
        cJSON_AddNumberToObject(obj, "totp_slot", entry.totpSlot);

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
 * \brief Maps and upserts one vault entry from its JSON representation.
 *
 * The full title is the entry's identity: an existing entry with exactly the
 * same title is overwritten (backup wins), otherwise a new slot is allocated.
 * Returns `false` for malformed entries (a field of the wrong type or too
 * long, a `totp_slot` that is not a whole number from 0 to 255) or storage
 * failures so the caller can tally them as failed.
 *
 * \param je JSON array element.
 * \param user Unused.
 * \return `true` if the entry was stored.
 */
static bool importPasswordEntry(const cJSON* je, void* user) {
    (void)user;
    if (!cJSON_IsObject(je)) return false;

    const cJSON* jTitle    = cJSON_GetObjectItemCaseSensitive(je, "title");
    const cJSON* jUsername = cJSON_GetObjectItemCaseSensitive(je, "username");
    const cJSON* jPassword = cJSON_GetObjectItemCaseSensitive(je, "password");
    const cJSON* jUrl      = cJSON_GetObjectItemCaseSensitive(je, "url");
    const cJSON* jNotes    = cJSON_GetObjectItemCaseSensitive(je, "notes");
    const cJSON* jTotpSlot = cJSON_GetObjectItemCaseSensitive(je, "totp_slot");

    if (!cJSON_IsString(jTitle) || !jTitle->valuestring || jTitle->valuestring[0] == '\0') {
        LOG_W(TAG, "Password import: skipping entry with no title");
        return false;
    }

    PasswordEntry entry = {};
    ZeroizeOnExit<PasswordEntry> wipeEntry(entry);
    auto copyField = [](char* dst, size_t dstSize, const cJSON* j) {
        if (!j) return true;
        if (!cJSON_IsString(j) || !j->valuestring) return false;
        const size_t len = strnlen(j->valuestring, dstSize);
        if (len >= dstSize) return false;
        memcpy(dst, j->valuestring, len);
        return true;
    };
    if (!copyField(entry.title,    sizeof(entry.title),    jTitle) ||
        !copyField(entry.username, sizeof(entry.username), jUsername) ||
        !copyField(entry.password, sizeof(entry.password), jPassword) ||
        !copyField(entry.url,      sizeof(entry.url),      jUrl) ||
        !copyField(entry.notes,    sizeof(entry.notes),    jNotes)) {
        LOG_W(TAG, "Password import: skipping entry with an invalid or too long field");
        return false;
    }
    entry.totpSlot = PasswordStore::TOTP_SLOT_NONE;
    if (jTotpSlot) {
        uint64_t totp = 0;
        if (!cdc::ui::jsonUnsigned(jTotpSlot, PasswordStore::TOTP_SLOT_NONE, &totp)) {
            LOG_W(TAG, "Password import: skipping entry with an invalid totp_slot");
            return false;
        }
        entry.totpSlot = static_cast<uint8_t>(totp);
    }

    return PasswordStore::instance().restoreEntry(entry);
}

/**
 * \brief Restores vault entries from the module's backup section.
 *
 * Best-effort upsert by title; malformed or unstorable entries are skipped
 * and counted, never aborting the restore.
 *
 * \param in cJSON object holding the previously exported section.
 * \return Tally of imported and failed records.
 */
core::IModule::BackupResult PasswordModule::importBackup(const cJSON* in) {
    if (!in) return {};
    if (!PasswordStore::instance().hasSlotRange()) return {};

    if (!cdc::ui::hasSchemaVersion(in, kSchemaVer)) {
        LOG_W(TAG, "Password backup schema_ver missing or not %d, skipping", kSchemaVer);
        return {};
    }

    const cJSON* entries = cJSON_GetObjectItemCaseSensitive(in, "entries");
    return cdc::ui::importJsonArray(entries, importPasswordEntry, nullptr);
}

} // namespace cdc::mod_password

/**
 * \brief Registers password module initializer in global module registry.
 */
extern "C" void mod_password_register() {
    cdc::core::ModuleRegistry::instance().registerInitializer([]() {
        auto& module = cdc::mod_password::PasswordModule::instance();
        module.init();
    });
}
