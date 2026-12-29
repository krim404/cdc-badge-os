// Model of what surrounds the FIDO core: the fido2 task, the user at the
// prompt, the badge PIN, NVS and the secure element.
#pragma once

#include "cdc_hal/ISecureElement.h"
#include "mod_fido2/ctap2.h"
#include "mod_fido2/fido2.h"

#include <atomic>
#include <cstdint>
#include <functional>
#include <map>
#include <string>
#include <vector>

using Bytes = std::vector<uint8_t>;

/// Answer of the user: Wait leaves the prompt open until the answer changes or the request is aborted.
enum class User { Approve, Deny, Timeout, Wait };

struct Fakes {
    std::atomic<User> user{User::Approve};
    std::atomic<int> prompts{0};
    std::string prompt_rp;
    bool prompt_identifies = false;
    fido2_action_t prompt_action = FIDO2_ACTION_SELECT;

    std::string pin;                 // empty: not provisioned
    uint8_t remote_retries = 3;
    bool locked = false;
    uint32_t locks = 0;
    uint32_t card_out_ms = 0;        // ccid_remove_card()

    std::map<std::string, Bytes> nvs;       // "namespace/key"
    std::map<uint8_t, std::pair<cdc::hal::EccCurve, Bytes>> keys;   // ECC slot to private key
    std::map<uint16_t, Bytes> records;      // R-Memory slot to payload
};
extern Fakes g;

constexpr uint8_t kEccStart = 9;
constexpr uint8_t kEccEnd = 30;
constexpr uint16_t kRmemStart = 100;
constexpr uint8_t kModuleId = 7;

/// Resets the model and starts the storage and the CTAP core as at boot.
void fakes_boot();
/// Starts the storage again on the stored records.
void fakes_reload();

/// Cable out and in: opens the reset window. The clock moves on: closes it.
void plug_in();
void close_reset_window();

/// Fixed attestation key, no stored certificate, and the random numbers start again.
void attestation_reset();

/// Runs fn on the fido2 task and waits for it.
void on_task(const std::function<void()>& fn);
