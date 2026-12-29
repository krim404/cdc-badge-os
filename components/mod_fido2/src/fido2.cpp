/**
 * \file
 * \brief FIDO2/WebAuthn runtime entry points and processing task.
 */

#include "mod_fido2/fido2.h"
#include "mod_fido2/fido2_storage.h"
#include "mod_fido2/ctap2.h"
#include "mod_fido2/ctaphid.h"
#include "mod_fido2/FidoApplet.h"
#include "mod_fido2/u2f.h"
#include "cdc_core/FeedbackQueue.h"
#include "cdc_core/PinManager.h"
#include "cdc_scard/ccid.h"
#include "cdc_log.h"
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>
#include <esp_timer.h>
#include <string.h>
#include <atomic>

// USB transport hooks implemented by Fido2Module.cpp.
namespace cdc::mod_fido2 {
    bool fido2_usb_ready();
    bool fido2_usb_receive(uint8_t* buffer, uint32_t* generation, uint32_t wait_ms);
    void fido2_usb_wake();
    void fido2_usb_drain();
    uint32_t fido2_usb_generation();
    bool fido2_usb_write(const uint8_t* buffer);
}

using namespace cdc::mod_fido2;

static const char* TAG = "FIDO2";

// CTAP 2.1 6.6: reset only shortly after power-up. The badge runs on battery,
// so the first host configuration after USB input power returned counts as
// its power-up; a re-enumeration without a cable change does not.
static constexpr int64_t RESET_WINDOW_US = 10LL * 1000 * 1000;
static int64_t g_window_start_us = INT64_MIN / 2;
/** \brief Time fido2_reinsert_card() keeps the card out; PC/SC hosts poll the slot about twice a second. */
static constexpr uint32_t CARD_REMOVED_MS = 5000;
static bool g_usb_power_lost = true;

void fido2_note_usb_connect(void) {
    if (g_usb_power_lost) {
        g_usb_power_lost = false;
        g_window_start_us = esp_timer_get_time();
    }
}

void fido2_note_usb_power_lost(void) {
    g_usb_power_lost = true;
}

void fido2_reinsert_card(void) {
    ccid_remove_card(CARD_REMOVED_MS);
    g_window_start_us = esp_timer_get_time() + CARD_REMOVED_MS * 1000LL;
}

void fido2_wake(void) {
    fido2_usb_wake();
}

bool fido2_reset_window_open(void) {
    const int64_t now = esp_timer_get_time();
    return now < RESET_WINDOW_US || (now - g_window_start_us) < RESET_WINDOW_US;
}

/** \brief Longest time the idle task waits for a packet before it checks the CTAPHID timeouts. */
static constexpr uint32_t TASK_POLL_MS = 100;
/** \brief Longest wait of fido2_transport_quiesce() and its poll interval. */
static constexpr uint32_t QUIESCE_TIMEOUT_MS = 5000;
static constexpr uint32_t QUIESCE_POLL_MS = 10;
/** \brief Wait between write attempts while the IN endpoint is busy, and the longest total wait per packet. */
static constexpr uint32_t SEND_RETRY_MS = 10;
static constexpr uint32_t SEND_TIMEOUT_MS = 1000;
/** \brief Stack size and priority of the processing task. */
static constexpr uint32_t TASK_STACK_SIZE = 8192;
static constexpr UBaseType_t TASK_PRIORITY = configMAX_PRIORITIES - 2;

/** \brief Global FIDO2 runtime state. */

static struct {
    bool initialized;
    fido2_user_presence_cb_t user_presence_cb;
    TaskHandle_t task_handle;
} g_fido2 = {};

/** \brief Whether the FIDO HID interface is registered; set by the module, read by the task. */
static std::atomic<bool> s_transport_enabled{false};
/** \brief True while the processing task waits with the transport disabled. */
static std::atomic<bool> s_task_idle{false};
/** \brief USB configuration the CTAPHID and CTAP2 state belongs to; written by the task only. */
static std::atomic<uint32_t> s_generation{0};

/**
 * \brief Drops channels, partial messages, pending responses and every per-host CTAP2 state.
 */
static void reset_transport(void) {
    ctaphid_reset();
    ctap2_reset_session();
}

/**
 * \brief Sends every pending response packet while the transport stays valid.
 *
 * A packet counts as sent only after the USB write succeeded. A response the
 * endpoint does not take within SEND_TIMEOUT_MS is dropped.
 */
static void send_responses(void) {
    uint8_t packet[CTAPHID_PACKET_SIZE];
    uint32_t waited_ms = 0;
    while (fido2_transport_valid() && ctaphid_get_response_packet(packet)) {
        if (fido2_usb_ready() && fido2_usb_write(packet)) {
            ctaphid_response_packet_sent();
            waited_ms = 0;
            continue;
        }
        if (waited_ms >= SEND_TIMEOUT_MS) {
            LOG_W(TAG, "USB endpoint busy, response dropped");
            ctaphid_drop_response();
            waited_ms = 0;
            continue;
        }
        vTaskDelay(pdMS_TO_TICKS(SEND_RETRY_MS));
        waited_ms += SEND_RETRY_MS;
    }
}

/**
 * \brief Background task that receives CTAPHID packets and sends responses,
 *        and runs the CTAP requests of the FIDO applet.
 *
 * While the HID interface is not registered the task drops all state and
 * sleeps. CTAPHID and CTAP2 state belong to one USB configuration: a newer
 * configuration (re-enumeration, other host) starts from a clean state, and
 * packets received in an older one are dropped.
 *
 * \param arg Unused task argument.
 */
static void fido2_task(void* arg) {
    (void)arg;
    LOG_I(TAG, "Processing task started");

    while (true) {
        if (!s_transport_enabled.load()) {
            reset_transport();
            fido2_usb_drain();
            s_task_idle.store(true);
            ulTaskNotifyTake(pdTRUE, portMAX_DELAY);
            s_task_idle.store(false);
            continue;
        }

        const uint32_t current = fido2_usb_generation();
        if (current != s_generation.load()) {
            reset_transport();
            s_generation.store(current);
        }

        uint8_t packet[CTAPHID_PACKET_SIZE];
        uint32_t generation = 0;
        if (fido2_usb_receive(packet, &generation, TASK_POLL_MS)) {
            if (generation != s_generation.load() && generation == fido2_usb_generation()) {
                reset_transport();
                s_generation.store(generation);
            }
            if (generation == s_generation.load()) {
                ctaphid_process_packet(packet);
            }
        }

        ctaphid_check_timeout();
        send_responses();
        fido_applet_run();
    }
}

void fido2_transport_enable(bool enabled) {
    s_transport_enabled.store(enabled);
    if (enabled && g_fido2.task_handle) {
        xTaskNotifyGive(g_fido2.task_handle);
    }
}

bool fido2_transport_quiesce(void) {
    fido2_transport_enable(false);
    if (!g_fido2.task_handle) return true;
    for (uint32_t waited = 0; !s_task_idle.load(); waited += QUIESCE_POLL_MS) {
        if (waited >= QUIESCE_TIMEOUT_MS) {
            LOG_W(TAG, "Processing task still busy after %lu ms", static_cast<unsigned long>(waited));
            return false;
        }
        vTaskDelay(pdMS_TO_TICKS(QUIESCE_POLL_MS));
    }
    return true;
}

bool fido2_transport_valid(void) {
    return s_transport_enabled.load() && fido2_usb_generation() == s_generation.load();
}

/**
 * \brief Initializes storage, CTAP layers, and starts the processing task.
 * \return `true` on success, otherwise `false`.
 */
bool fido2_init(void) {
    LOG_I(TAG, "Initializing...");

    const fido2_user_presence_cb_t cb = g_fido2.user_presence_cb;
    memset(&g_fido2, 0, sizeof(g_fido2));
    g_fido2.user_presence_cb = cb;

    if (!fido2_storage_init()) {
        LOG_E(TAG, "Storage init failed");
        return false;
    }

    // Initialize CTAP2 protocol handler
    if (!ctap2_init()) {
        LOG_E(TAG, "CTAP2 init failed");
        return false;
    }

    // Initialize CTAPHID transport
    if (!ctaphid_init()) {
        LOG_E(TAG, "CTAPHID init failed");
        return false;
    }

    // Initialize U2F attestation certificate
    if (!u2f_init_attestation()) {
        LOG_W(TAG, "U2F attestation init failed (non-fatal)");
        // Continue anyway - FIDO2 will still work, U2F might not
    }

    if (xTaskCreate(fido2_task, "fido2", TASK_STACK_SIZE, nullptr, TASK_PRIORITY,
                    &g_fido2.task_handle) != pdPASS) {
        LOG_E(TAG, "Processing task creation failed");
        g_fido2.task_handle = nullptr;
        return false;
    }

    g_fido2.initialized = true;
    LOG_I(TAG, "Initialized");
    return true;
}

/**
 * \brief Sets callback used to request user presence for CTAP operations.
 * \param cb User-presence callback.
 */
void fido2_set_user_presence_callback(fido2_user_presence_cb_t cb) {
    g_fido2.user_presence_cb = cb;
}

/**
 * \brief Requests user presence from host/application callback.
 * \param rp_id Relying-party identifier.
 * \param action Requested user action.
 * \param user_name Optional user name.
 * \param identifies_badge The registration returns an enterprise attestation.
 * \return User presence decision.
 */
fido2_user_presence_result_t fido2_request_user_presence(
    const char *rp_id,
    fido2_action_t action,
    const char *user_name,
    bool identifies_badge
) {
    if (g_fido2.user_presence_cb) {
        return g_fido2.user_presence_cb(rp_id, action, user_name, identifies_badge);
    }
    LOG_W(TAG, "No user presence callback - denying");
    return FIDO2_UP_DENIED;
}

void fido2_report(feedback_op_t op, bool ok, const char *rp_id) {
    // The end of a long relying party id stays, as on the prompt; the cut
    // lands on a UTF-8 lead byte.
    constexpr size_t kDetailChars = cdc::core::FeedbackItem::kDetailMax - 1;
    const char *detail = rp_id;
    if (detail && strlen(detail) > kDetailChars) {
        detail += strlen(detail) - kDetailChars;
        while ((static_cast<uint8_t>(*detail) & 0xC0u) == 0x80u) detail++;
    }
    feedback_report_detail(FEEDBACK_SVC_FIDO2, op, ok ? FEEDBACK_OK : FEEDBACK_FAILED, detail);
}

/**
 * \brief Returns number of stored credentials.
 * \return Credential count.
 */
uint8_t fido2_get_credential_count(void) {
    return fido2_storage_count();
}

/**
 * \brief Retrieves credential metadata by visible index.
 * \param index Zero-based visible credential index.
 * \param info Destination structure.
 * \return `true` on success, otherwise `false`.
 */
bool fido2_get_credential_info(uint8_t index, fido2_credential_info_t *info) {
    if (!info) return false;

    // Map index to slot
    uint8_t found = 0;
    for (uint8_t slot = 0; slot < FIDO2_MAX_CREDENTIALS; slot++) {
        if (fido2_storage_slot_used(slot)) {
            if (found == index) {
                return fido2_storage_get_credential(slot, info);
            }
            found++;
        }
    }

    return false;
}

/**
 * \brief Finds credential slots matching RP ID hash.
 * \param rp_id_hash 32-byte RP hash.
 * \param out_indices Destination slot list.
 * \param max_indices Capacity of `out_indices`.
 * \return Number of matching credentials.
 */
uint8_t fido2_find_credentials_by_rp(const uint8_t *rp_id_hash,
                                      uint8_t *out_indices, uint8_t max_indices) {
    return fido2_storage_find_by_rp(rp_id_hash, out_indices, max_indices);
}

/**
 * \brief Deletes credential in given slot.
 * \param slot Credential slot index.
 * \return `true` on success, otherwise `false`.
 */
bool fido2_delete_credential(uint8_t slot) {
    fido2_credential_info_t info = {};
    const bool known = fido2_storage_get_credential(slot, &info);
    const bool ok = fido2_storage_delete_credential(slot);
    fido2_report(FEEDBACK_OP_KEY_DELETE, ok, known ? info.rp_id : nullptr);
    return ok;
}

/**
 * \brief Removes all credentials and FIDO2 data and ends every authenticator state.
 * \return `true` on success.
 */
bool fido2_factory_reset(void) {
    LOG_W(TAG, "Factory reset requested");

    // Every key and record slot of the FIDO2 range, also ones the cache does not know.
    bool ok = fido2_storage_delete_all();

    // Drop CTAP2.1 large-blob storage and config flags, revert the PIN floor
    // and end a required PIN change.
    ok = fido2_storage_config_reset() && ok;
    auto &pm = cdc::core::PinManager::instance();
    ok = pm.setMinPinLengthFloor(cdc::core::PinManager::BADGE_PIN_MIN, false) && ok;
    ok = pm.setBadgePinChangeRequired(false) && ok;
    ctap2_drop_state();

    LOG_I(TAG, "Factory reset %s", ok ? "complete" : "incomplete");
    return ok;
}

/**
 * \brief Indicates whether FIDO2 subsystem is initialized.
 * \return `true` when initialized, otherwise `false`.
 */
bool fido2_is_initialized(void) {
    return g_fido2.initialized;
}

/**
 * \brief Returns number of free credential slots.
 * \return Available slot count.
 */
uint8_t fido2_get_available_slots(void) {
    return fido2_storage_free_count();
}
