/**
 * \file
 * \brief FIDO2 UI views and user-presence approval workflow.
 */

#include "mod_fido2/Fido2Ui.h"
#include "mod_fido2/ctap2.h"
#include "mod_fido2/fido2.h"
#include "mod_fido2/fido2_storage.h"
#include "cdc_core/Cp437.h"
#include "cdc_core/KeyFingerprint.h"
#include "cdc_hal/IDisplay.h"
#include "cdc_log.h"
#include "cdc_ui/I18n.h"
#include "cdc_ui/ViewStack.h"
#include "cdc_views/ConfirmView.h"
#include "cdc_views/ContextMenuView.h"
#include "cdc_views/InfoView.h"
#include "cdc_views/ListView.h"
#include "cdc_views/ToastView.h"
#include <esp_attr.h>
#include <esp_timer.h>
#include <freertos/FreeRTOS.h>
#include <freertos/semphr.h>
#include <algorithm>
#include <atomic>
#include <cstdio>
#include <cstring>
#include <strings.h>

static const char* TAG = "FIDO2_UI";

namespace cdc::mod_fido2 {

constexpr ui::I18nEntry kStrings[] = {
    {"mod_fido2.title",              "WebAuthn"},
    {"mod_fido2.fido2_key",          "FIDO2 Key"},
    {"mod_fido2.sign_in_to",         "Sign in to"},
    {"mod_fido2.register_key",       "Register Key"},
    {"mod_fido2.sign_in",            "Sign In"},
    {"mod_fido2.use_device",         "Use this device?"},
    {"mod_fido2.no_entries",         "No entries"},
    {"mod_fido2.overwrite_key",      "OVERWRITE KEY!"},
    {"mod_fido2.overwrite_warning",  "Overwrite existing key?"},
    {"mod_fido2.reset_keys",         "RESET FIDO2!"},
    {"mod_fido2.reset_warning",      "Delete ALL passkeys on this badge?"},
    {"mod_fido2.delete_confirm",     "Delete this passkey?"},
    {"mod_fido2.ep_warning",         "This site can identify your badge."},
    {"mod_fido2.allow_reset",        "Allow reset by PC"},
    {"mod_fido2.reset_allowed",      "Reset on the PC now"},
};

static void registerStrings() {
    ui::I18n::instance().registerEnglishTable(kStrings, std::size(kStrings));
}

/** \brief FIDO2 UI view and list state. */
static ui::ListView* s_listView = nullptr;
static ui::InfoView* s_detailView = nullptr;
static ui::InfoView* s_promptView = nullptr;

EXT_RAM_BSS_ATTR static ui::ListItem s_listItems[FIDO2_MAX_CREDENTIALS];
/** \brief Row labels, indexed by credential slot. */
EXT_RAM_BSS_ATTR static char s_labels[FIDO2_MAX_CREDENTIALS][100];
/** \brief Credential slot of each row, in display order. */
static uint8_t s_listSlots[FIDO2_MAX_CREDENTIALS];
static uint8_t s_listCount = 0;
/** \brief fido2_storage_generation() the list was built from. */
static uint32_t s_listGeneration = 0;

/** \brief Time the user has to answer a prompt. */
static constexpr uint32_t PROMPT_TIMEOUT_MS = 30000;
/** \brief Time a prompt is shown before it takes an approval. */
static constexpr uint32_t PROMPT_MIN_SHOWN_MS = 1000;
/** \brief Characters of one line of the prompt; an RP ID has no space to wrap at. */
static constexpr size_t PROMPT_LINE_CHARS = 44;
/** \brief Characters of the account name on the prompt; the text below it stays on the screen. */
static constexpr size_t PROMPT_USER_CHARS = 31;
/** \brief Interval of the UPNEEDED keepalives while a prompt waits (CTAP 2.1 11.2.9.1.4: at least every 100 ms). */
static constexpr uint32_t KEEPALIVE_INTERVAL_MS = 100;

/**
 * \brief A user-presence request handed from the fido2 task to the main task.
 *
 * The fido2 task fills it, then sets `s_requestPosted`; the main task takes it
 * in fido2_ui_tick(), shows the prompt and gives `s_promptSem` with
 * `s_promptResult` once the prompt is closed. Only the main task touches views.
 */
struct PromptRequest {
    char rpId[PROMPT_LINE_CHARS + 1];         ///< display-safe, a long ID keeps its end
    char userName[PROMPT_USER_CHARS + 1];     ///< display-safe account name, may be empty
    fido2_action_t action;
    bool identifiesBadge;                     ///< the registration returns an enterprise attestation
};
static PromptRequest s_request = {};
static std::atomic<bool> s_requestPosted{false};
/** \brief Set by the fido2 task when the host cancelled or the transport went away. */
static std::atomic<bool> s_requestCancelled{false};
static SemaphoreHandle_t s_promptSem = nullptr;
static fido2_user_presence_result_t s_promptResult = FIDO2_UP_PENDING;

/** \brief Prompt state of the main task. */
static fido2_action_t s_promptAction = FIDO2_ACTION_AUTHENTICATE;
static bool s_promptBacklightWasOn = false;
static std::atomic<bool> s_promptActive{false};
static uint32_t s_promptStartMs = 0;

/**
 * \brief Null-safe ASCII case-insensitive comparison.
 * \param a First string.
 * \param b Second string.
 * \return Compare result (`<0`, `0`, `>0`).
 */
static int strcasecmp_safe(const char* a, const char* b) {
    if (!a && !b) return 0;
    if (!a) return -1;
    if (!b) return 1;
    return strcasecmp(a, b);
}

/** \brief Relying-party ID and user name of a credential as display-safe CP437. */
struct CredentialText {
    char rp[FIDO2_RP_ID_MAX_LEN];
    char user[FIDO2_USER_NAME_MAX_LEN];

    explicit CredentialText(const fido2_credential_info_t& info) {
        cdc::core::cp437::displaySafe(info.rp_id, rp, sizeof(rp));
        cdc::core::cp437::displaySafe(info.user_name, user, sizeof(user));
    }
};

/**
 * \brief Rebuilds the credential list from the stored credentials.
 *
 * Rows map to credential slots, so an action on a row reaches the credential
 * it shows; fido2_ui_tick() rebuilds the list whenever the store changes.
 */
static void rebuildList() {
    s_listGeneration = fido2_storage_generation();
    s_listCount = 0;
    for (uint8_t slot = 0; slot < FIDO2_MAX_CREDENTIALS; slot++) {
        fido2_credential_info_t info = {};
        if (!fido2_storage_get_credential(slot, &info)) continue;
        const CredentialText text(info);
        if (text.user[0] != '\0') {
            snprintf(s_labels[slot], sizeof(s_labels[slot]), "%.45s (%.45s)", text.rp, text.user);
        } else {
            snprintf(s_labels[slot], sizeof(s_labels[slot]), "%.45s", text.rp);
        }
        s_listSlots[s_listCount++] = slot;
    }

    if (s_listCount == 0) {
        // Show "No entries" placeholder
        s_listItems[0].label = ui::tr("mod_fido2.no_entries");
        s_listItems[0].userData = nullptr;
        s_listItems[0].icon = 0;
        s_listItems[0].iconDisabled = true;
        if (s_listView) {
            s_listView->init(ui::tr("mod_fido2.title"), s_listItems, 1);
            s_listView->setHint(ui::tr("core.hint_list_menu"));
        }
        return;
    }

    std::sort(s_listSlots, s_listSlots + s_listCount, [](uint8_t a, uint8_t b) {
        return strcasecmp_safe(s_labels[a], s_labels[b]) < 0;
    });

    for (uint8_t display = 0; display < s_listCount; display++) {
        const uint8_t slot = s_listSlots[display];
        s_listItems[display].label = s_labels[slot];
        s_listItems[display].userData = reinterpret_cast<void*>(static_cast<uintptr_t>(slot));
        s_listItems[display].icon = 0;
        s_listItems[display].iconDisabled = false;
    }

    if (s_listView) {
        s_listView->init(ui::tr("mod_fido2.title"), s_listItems, s_listCount);
        s_listView->setHint(ui::tr("core.hint_list_menu"));
    }
}

/**
 * \brief Credential slot of a list row.
 * \param display_index Display-order index.
 * \param slot Receives the credential slot.
 * \return `false` for a row that shows no credential.
 */
static bool slotOfRow(uint16_t display_index, uint8_t* slot) {
    if (display_index >= s_listCount) return false;
    *slot = s_listSlots[display_index];
    return true;
}

/**
 * \brief Shows detailed view for a credential.
 * \param slot Credential slot.
 */
static void showDetail(uint8_t slot) {
    fido2_credential_info_t info = {};
    if (!fido2_storage_get_credential(slot, &info)) {
        return;
    }

    const char* key_type = (strncmp(info.rp_id, "ssh:", 4) == 0) ? "SSH" : "WebAuthn";
    const char* algo_name = (info.curve == CDC_CURVE_ED25519) ? "Ed25519" : "P-256";

    char fingerprint[KEY_FINGERPRINT_MAX_LEN] = {};
    uint8_t pubkey[64] = {};
    size_t pubkey_len = (info.curve == CDC_CURVE_ED25519) ? 32 : 64;
    if (fido2_storage_get_pubkey(info.slot, pubkey)) {
        key_fingerprint_from_pubkey(pubkey, pubkey_len, fingerprint, sizeof(fingerprint));
    } else {
        strlcpy(fingerprint, "(no key)", sizeof(fingerprint));
    }

    const CredentialText text(info);

    static char detail_text[384];
    uint16_t slot_phys = static_cast<uint16_t>(fido2_storage_ecc_start() + info.slot);
    snprintf(detail_text, sizeof(detail_text),
             "Relying Party:\n%s\n\n"
             "Type: %s  Algo: %s\n"
             "User: %s\n"
             "Slot: %d\n"
             "Sign count: %lu\n"
             "Resident: %s\n\n"
             "Fingerprint:\n%s",
             text.rp,
             key_type, algo_name,
             text.user[0] != '\0' ? text.user : "(none)",
             slot_phys,
             info.sign_count,
             info.resident_key ? ui::tr("core.yes") : ui::tr("core.no"),
             fingerprint);

    if (!s_detailView) {
        s_detailView = new ui::InfoView();
    }
    s_detailView->init(ui::tr("mod_fido2.fido2_key"), detail_text);
    ui::ViewStack::instance().push(s_detailView);
}

/** \brief Credential the open delete confirmation names, by its credential ID. */
static uint8_t s_deleteCredId[FIDO2_CRED_ID_LEN] = {};

/**
 * \brief Delete confirmed: deletes the credential if it is still the one shown;
 *        fido2_delete_credential() reports the outcome.
 */
static void onDeleteConfirm(void* /*userData*/) {
    const int8_t slot = fido2_storage_find_slot_by_cred_id(s_deleteCredId, sizeof(s_deleteCredId));
    if (slot < 0) {
        ui::showToastError(ui::tr("core.failed"), 2000);
        return;
    }
    fido2_delete_credential(static_cast<uint8_t>(slot));
}

/**
 * \brief Asks to confirm the deletion of a credential.
 * \param slot Credential slot.
 */
static void handleDelete(uint8_t slot) {
    fido2_credential_info_t info = {};
    if (!fido2_storage_get_credential(slot, &info) ||
        !fido2_storage_get_cred_id(slot, s_deleteCredId)) {
        return;
    }
    static char message[160];
    snprintf(message, sizeof(message), "%s\n%s", ui::tr("mod_fido2.delete_confirm"), s_labels[slot]);
    ui::showConfirm(message, onDeleteConfirm, nullptr, ui::ConfirmView::Icon::WARNING);
}

/**
 * \brief List selection callback opening credential detail view.
 * \param index Selected row index.
 * \param userData Optional callback context (unused).
 */
static void onListSelect(uint16_t index, void* userData) {
    (void)userData;
    uint8_t slot = 0;
    if (slotOfRow(index, &slot)) showDetail(slot);
}

/** \brief Credential slot the open context menu acts on. */
static uint8_t s_menuSlot = 0;

/**
 * \brief Lets the host reset FIDO2 as after plugging in the badge; the reset
 *        itself still asks on the badge.
 */
static void allowReset() {
    fido2_reinsert_card();
    ui::showToastInfo(ui::tr("mod_fido2.reset_allowed"), 2000);
}

/**
 * \brief List menu callback opening context actions for selected credential.
 * \param index Selected row index.
 * \param userData Optional callback context (unused).
 */
static void onListMenu(uint16_t index, void* userData) {
    (void)userData;
    const uint16_t sel = s_listView ? s_listView->getSelection() : index;
    static ui::ContextMenuItem items[4];
    uint8_t count = 0;
    const bool credential = slotOfRow(sel, &s_menuSlot);
    if (credential) {
        items[count++] = {ui::tr("core.details"), []() { showDetail(s_menuSlot); }};
        items[count++] = {ui::tr("core.delete"), []() { handleDelete(s_menuSlot); }};
    }
    items[count++] = {ui::tr("mod_fido2.allow_reset"), allowReset};
    items[count++] = {ui::tr("core.cancel"), []() {}};
    if (!credential) {
        showContextMenu(ui::tr("mod_fido2.title"), items, count);
        return;
    }
    static char s_contextTitle[FIDO2_RP_ID_MAX_LEN] = {};
    const char* title = s_labels[s_menuSlot];
    fido2_credential_info_t info = {};
    if (fido2_storage_get_credential(s_menuSlot, &info)) {
        cdc::core::cp437::displaySafe(info.rp_id, s_contextTitle, sizeof(s_contextTitle));
        title = s_contextTitle;
    }
    showContextMenu(title, items, count);
}

/**
 * \brief Releases the view stack from the prompt if it owns it.
 */
static void releasePromptOwnership() {
    auto& stack = ui::ViewStack::instance();
    if (stack.exclusiveOwner() == s_promptView) {
        stack.releaseExclusive(s_promptView);
    }
}

/**
 * \brief Exclusive-owner cancel callback: denies the open prompt.
 */
static void cancelPrompt() {
    (void)fido2_ui_abort_prompt();
}

/**
 * \brief Hands the result to the waiting fido2 task.
 * \param result Final user-presence result.
 */
static void answerRequest(fido2_user_presence_result_t result) {
    s_promptResult = result;
    if (s_promptSem) {
        xSemaphoreGive(s_promptSem);
    }
}

/**
 * \brief Closes the prompt (main task) and answers the waiting request.
 * \param result Final user-presence result.
 */
static void promptComplete(fido2_user_presence_result_t result) {
    s_promptActive = false;

    auto& stack = ui::ViewStack::instance();
    releasePromptOwnership();

    stack.remove(s_promptView);

    auto* display = cdc::hal::getDisplayInstance();
    if (display && !s_promptBacklightWasOn) {
        display->backlightOff();
    }

    answerRequest(result);

    // Neither the answering key nor one pressed while the panel still shows
    // the prompt reaches the view below.
    stack.render(true);
    stack.ignoreKeysUntilRelease();
}

/**
 * \brief Prompt approve callback: the key press is the user presence. A
 *        press within PROMPT_MIN_SHOWN_MS of the prompt start is ignored.
 * \param userData Optional callback context (unused).
 */
static void onPromptApprove(void* userData) {
    (void)userData;
    if (!s_promptActive) return;
    const uint32_t nowMs = static_cast<uint32_t>(esp_timer_get_time() / 1000);
    if (nowMs - s_promptStartMs < PROMPT_MIN_SHOWN_MS) return;
    promptComplete(FIDO2_UP_APPROVED);
}

/**
 * \brief Prompt deny callback.
 * \param userData Optional callback context (unused).
 */
static void onPromptDeny(void* userData) {
    (void)userData;
    if (!s_promptActive) return;
    promptComplete(FIDO2_UP_DENIED);
}

/**
 * \brief Initializes FIDO2 UI resources and list views.
 */
void fido2_ui_init() {
    registerStrings();
    if (!s_listView) {
        s_listView = new ui::ListView();
        s_listView->setOnSelect(onListSelect);
        s_listView->setOnMenu(onListMenu);
    }
    rebuildList();

    if (!s_promptSem) {
        s_promptSem = xSemaphoreCreateBinary();
    }
}

/**
 * \brief Returns FIDO2 credential list view.
 * \return Pointer to list view instance.
 */
cdc::ui::IView* fido2_ui_get_list_view() {
    if (!s_listView) {
        fido2_ui_init();
    }
    rebuildList();
    return s_listView;
}

/**
 * \brief Returns localized module label for menus.
 * \return Label string.
 */
const char* fido2_ui_get_label() {
    return ui::tr("mod_fido2.title");
}

/**
 * \brief Restores the backlight after a prompt that was not shown.
 */
static void restoreBacklight() {
    auto* display = cdc::hal::getDisplayInstance();
    if (display && !s_promptBacklightWasOn) {
        display->backlightOff();
    }
}

/**
 * \brief Shows the prompt for the posted request (main task).
 */
static void showPrompt() {
    const fido2_action_t action = s_request.action;
    auto& stack = ui::ViewStack::instance();
    if (!s_promptView) {
        s_promptView = new ui::InfoView();
    }
    // A WebAuthn request takes priority over another exclusive screen (a
    // plugin's SSH login prompt, a plugin's exclusive UI): that owner is
    // cancelled first.
    if (!stack.acquireExclusive(s_promptView, cancelPrompt)) {
        stack.cancelExclusive();
        if (!stack.acquireExclusive(s_promptView, cancelPrompt)) {
            LOG_W(TAG, "Could not acquire ViewStack lock for FIDO2 prompt");
            answerRequest(FIDO2_UP_DENIED);
            return;
        }
    }

    s_promptAction = action;

    // A WebAuthn request takes priority: dismiss every open modal (e.g. the
    // lock-screen actions menu), which would otherwise overlay the prompt and
    // swallow all key input.
    while (stack.hasModal()) stack.hideModal();

    auto* display = cdc::hal::getDisplayInstance();
    s_promptBacklightWasOn = display && display->isBacklightOn();
    if (display && !s_promptBacklightWasOn) {
        display->backlightOn();
    }

    const char* headline = nullptr;
    if (action == FIDO2_ACTION_SELECT) {
        headline = ui::tr("mod_fido2.use_device");
    } else if (action == FIDO2_ACTION_REGISTER) {
        headline = ui::tr("mod_fido2.register_key");
    } else if (action == FIDO2_ACTION_OVERWRITE) {
        headline = ui::tr("mod_fido2.overwrite_key");
    } else if (action == FIDO2_ACTION_RESET) {
        headline = ui::tr("mod_fido2.reset_keys");
    } else {
        headline = ui::tr("mod_fido2.sign_in");
    }

    // Site, then the account when the request names one.
    static char site[200];
    snprintf(site, sizeof(site), "%s%s%s%s%s", s_request.rpId[0] != '\0' ? s_request.rpId : "Unknown",
             s_request.userName[0] != '\0' ? "\n" : "", s_request.userName,
             s_request.identifiesBadge ? "\n\n" : "",
             s_request.identifiesBadge ? ui::tr("mod_fido2.ep_warning") : "");

    static char prompt_text[320];
    if (action == FIDO2_ACTION_SELECT) {
        snprintf(prompt_text, sizeof(prompt_text),
                 "%s",
                 headline);
    } else if (action == FIDO2_ACTION_OVERWRITE) {
        snprintf(prompt_text, sizeof(prompt_text),
                 "!!! %s !!!\n\n%s\n\n%s",
                 headline,
                 site,
                 ui::tr("mod_fido2.overwrite_warning"));
    } else if (action == FIDO2_ACTION_RESET) {
        snprintf(prompt_text, sizeof(prompt_text),
                 "!!! %s !!!\n\n%s",
                 headline,
                 ui::tr("mod_fido2.reset_warning"));
    } else {
        snprintf(prompt_text, sizeof(prompt_text),
                 "%s\n\n%s",
                 headline,
                 site);
    }

    const char* title = ui::tr("mod_fido2.title");
    LOG_I(TAG, "Prompt title='%s', text='%.50s...'", title ? title : "(null)", prompt_text);

    s_promptView->init(title, prompt_text);
    s_promptView->setHint(ui::tr("core.hint_approve_deny"));
    s_promptView->setYesNoCallbacks(onPromptApprove, onPromptDeny, nullptr);

    if (!stack.pushPrompt(s_promptView)) {
        LOG_W(TAG, "FIDO2 prompt not shown (PIN entry open or stack full)");
        stack.releaseExclusive(s_promptView);
        restoreBacklight();
        answerRequest(FIDO2_UP_DENIED);
        return;
    }
    s_promptStartMs = static_cast<uint32_t>(esp_timer_get_time() / 1000);
    s_promptActive = true;
}

bool fido2_ui_request_pending() {
    return s_requestPosted.load() || s_promptActive.load();
}

void fido2_ui_tick(uint32_t nowMs) {
    if (s_listView && fido2_storage_generation() != s_listGeneration) {
        s_listView->preservePosition();
        rebuildList();
    }
    if (!s_promptActive) {
        if (s_requestPosted.exchange(false, std::memory_order_acquire)) {
            if (s_requestCancelled.load(std::memory_order_acquire)) {
                answerRequest(FIDO2_UP_DENIED);
            } else {
                showPrompt();
            }
        }
        return;
    }
    if (s_requestCancelled.load(std::memory_order_acquire)) {
        LOG_W(TAG, "User presence request aborted");
        promptComplete(FIDO2_UP_DENIED);
    } else if (static_cast<int32_t>(nowMs - s_promptStartMs) >= static_cast<int32_t>(PROMPT_TIMEOUT_MS)) {
        LOG_W(TAG, "User presence timeout");
        promptComplete(FIDO2_UP_TIMEOUT);
    }
}

/**
 * \brief User-presence callback used by FIDO2 core for approval prompts.
 *
 * Runs on the fido2 task: posts the request to the main task and waits for its
 * answer, sending UPNEEDED keepalives meanwhile. A host cancel or a lost
 * transport is passed on to the main task, which closes the prompt.
 *
 * \param rp_id Relying-party identifier.
 * \param action Requested action type.
 * \param user_name Optional user-name hint.
 * \param identifies_badge Show that the site can identify the badge.
 * \return Final presence decision.
 */
fido2_user_presence_result_t fido2_ui_user_presence_callback(
    const char* rp_id,
    fido2_action_t action,
    const char* user_name,
    bool identifies_badge
) {
    const char* actionStr = (action == FIDO2_ACTION_SELECT) ? "SELECT" :
                            (action == FIDO2_ACTION_REGISTER) ? "REGISTER" :
                            (action == FIDO2_ACTION_OVERWRITE) ? "OVERWRITE" : "AUTH";
    LOG_I(TAG, "User presence: action=%s, rp='%s'", actionStr, rp_id ? rp_id : "(null)");

    if (!s_promptSem) {
        return FIDO2_UP_DENIED;
    }
    while (xSemaphoreTake(s_promptSem, 0) == pdTRUE) {
        LOG_W(TAG, "Drained stale semaphore");
    }

    cdc::core::cp437::displaySafeTail(rp_id, s_request.rpId, sizeof(s_request.rpId));
    cdc::core::cp437::displaySafe(user_name, s_request.userName, sizeof(s_request.userName));
    s_request.action = action;
    s_request.identifiesBadge = identifies_badge;
    s_requestCancelled.store(false, std::memory_order_relaxed);
    s_requestPosted.store(true, std::memory_order_release);

    while (xSemaphoreTake(s_promptSem, pdMS_TO_TICKS(KEEPALIVE_INTERVAL_MS)) != pdTRUE) {
        if (ctap2_request_aborted()) {
            s_requestCancelled.store(true, std::memory_order_release);
        } else {
            ctap2_send_keepalive(CTAP_STATUS_UPNEEDED);
        }
    }
    const fido2_user_presence_result_t result = s_promptResult;
    return result == FIDO2_UP_PENDING ? FIDO2_UP_DENIED : result;
}

bool fido2_ui_abort_prompt() {
    if (s_requestPosted.exchange(false, std::memory_order_acquire)) {
        answerRequest(FIDO2_UP_DENIED);
        return true;
    }
    if (!s_promptActive) {
        return false;
    }
    LOG_W(TAG, "Prompt aborted externally");
    promptComplete(FIDO2_UP_DENIED);
    return true;
}

} // namespace cdc::mod_fido2
