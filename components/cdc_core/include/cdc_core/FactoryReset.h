#pragma once

#include <cstdint>
#include "esp_err.h"
#include "cdc_hal/ISecureElement.h"

namespace cdc::core {

/// NVS namespace and keys of the wipe markers. The boot path stores both keys
/// after a completed full wipe (\ref finishFullWipe) and runs the full wipe
/// while \ref checkWipeRequired asks for it.
inline constexpr const char* kBootProfileNs  = "boot_profile";
inline constexpr const char* kBootProfileKey = "profile";
inline constexpr const char* kDataLevelKey   = "data_level";

/// Data level of the stored formats this firmware reads. Raised by one with
/// every change of a stored format; a stored level below it triggers one
/// full wipe. Independent of APP_VERSION.
inline constexpr uint32_t kMinDataLevel = 1;

/// Outcome of \ref checkWipeRequired.
enum class WipeCheck : uint8_t {
    NotRequired,
    Required,
    NvsFault,  ///< NVS returned an error other than a missing or mistyped entry.
};

struct TropicWipeResult {
    uint16_t eccFailed      = 0;
    uint16_t rmemFailed     = 0;
    bool     sessionReady   = false;
    bool     attestationKey = false;  ///< A new attestation key was generated.

    /// True when the session was available, every slot erase returned OK and
    /// the attestation key was generated.
    bool complete() const {
        return sessionReady && eccFailed == 0 && rmemFailed == 0 && attestationKey;
    }
};

/**
 * \brief Erases every TROPIC01 ECC slot (0..ECC_SLOT_COUNT-1) and R-Memory
 *        slot (0..RMEM_SLOT_COUNT-1) without probing its contents, counting
 *        each erase that does not return OK, and generates a new P-256
 *        attestation key in ECC slot 0
 *        (\ref AttestationKeyService::ATTESTATION_ECC_SLOT). This is the only
 *        place that generates the attestation key. Sets `sessionReady=false`
 *        and returns immediately if no active SE session is available.
 *
 * \param se Secure element instance.
 * \param progressEvery When non-zero, `onRmemProgress` is invoked every
 *        `progressEvery` R-Memory slots and once on completion. Ignored when
 *        `onRmemProgress` is null.
 * \param onRmemProgress Optional progress callback receiving `(current, total)`.
 * \return Session state and failed-erase counts.
 */
TropicWipeResult wipeTropic(hal::ISecureElement* se,
                             uint16_t progressEvery = 0,
                             void (*onRmemProgress)(uint16_t current, uint16_t total) = nullptr);

/**
 * \brief Erases the NVS partition and re-initializes it blank.
 * \return ESP_OK on success, propagated error otherwise.
 */
esp_err_t wipeNvs();

/**
 * \brief Reads the stored data level (\ref kDataLevelKey).
 * \param[out] level Stored level, written on ESP_OK only.
 * \return ESP_OK, ESP_ERR_NVS_NOT_FOUND when the namespace or key is absent,
 *         or the NVS error.
 */
esp_err_t readDataLevel(uint32_t* level);

/**
 * \brief Decides at boot whether the full wipe has to run.
 *
 * Required when the stored build-profile byte is absent, malformed or differs
 * from `profileByte`, or when the stored data level is absent, mistyped or
 * below `minDataLevel`. A stored level at or above `minDataLevel` is left as
 * it is.
 */
WipeCheck checkWipeRequired(uint8_t profileByte, uint32_t minDataLevel);

/**
 * \brief First part of the full wipe: erases NVS (re-initialized blank), then
 *        the key store, the FAT and the core-dump partition.
 *
 * Erasing NVS first removes the wipe markers, so an interrupted wipe runs
 * again on the next boot, and the format marker of the key store, so
 * KeyStore::init() formats that partition before its next use. The key store
 * stays closed until then.
 * \return ESP_OK, or the first error (later parts are skipped).
 */
esp_err_t wipeFlashData();

/**
 * \brief Second part of the full wipe: erases the secure element and
 *        generates its attestation key (\ref wipeTropic), then stores `profileByte` and `minDataLevel` as
 *        the wipe markers.
 *
 * The markers are stored only when every slot erase and the attestation key
 * generation succeeded. Otherwise they stay absent and the full wipe runs
 * again on the next boot.
 * \return `true` when the wipe is complete and both markers are committed.
 */
bool finishFullWipe(hal::ISecureElement* se, uint8_t profileByte, uint32_t minDataLevel);

/**
 * \brief Runs the full wipe now, then restarts.
 *
 * Starts the SE session if none is active, removes the wipe markers, wipes
 * the secure element (\ref wipeTropic), calls \p quiesce, wipes the secure
 * element again, then the flash data (\ref wipeFlashData), and restarts only
 * after both have returned. Either
 * part runs even when the other fails. The markers are stored with
 * \ref kMinDataLevel only by a complete wipe; while they are absent the boot
 * path repeats the full wipe.
 * Reports FEEDBACK_SVC_BADGE / FEEDBACK_OP_RESET before the restart, shown
 * after it. The function does not return.
 *
 * \param se Secure element instance.
 * \param profileByte Build-profile byte stored as wipe marker.
 * \param quiesce Stops the tasks that still use the stored data. It may wait
 *        for a USB host: the secrets in the secure element are gone by then and
 *        an interruption repeats the wipe at boot.
 */
[[noreturn]] void selfDestruct(hal::ISecureElement* se, uint8_t profileByte, void (*quiesce)());

} // namespace cdc::core
