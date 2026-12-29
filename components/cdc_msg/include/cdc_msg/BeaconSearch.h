#pragma once

#include "cdc_msg/BeaconSearchPolicy.h"
#include "cdc_msg/MessageTypes.h"

#include <cstddef>
#include <cstdint>

namespace cdc::msg {

/**
 * \brief Background search for badges that advertise the transfer service.
 *
 * Owns a persisted on/off preference (NVS namespace "msg", default OFF). While
 * on, it runs one background scan of kBeaconSearchWindowMs per search slot
 * (beaconSearchSlot()), records the badges found in a BeaconSeenTable and
 * queues every new one for the UI. It asks the sleep controller for a
 * periodic wakeup of kBeaconSearchPeriodS while on and Bluetooth is up, so
 * the lock-screen light sleep runs the same windows.
 *
 * A slot is skipped while the radio is busy (the caller decides), while
 * Bluetooth is off and while another scan runs (the controller refuses the
 * background scan). A foreground scan started during the window ends the
 * background scan (IBluetoothController::startBackgroundScan()).
 *
 * Threading: main task only (MessageTransfer::tick(), the lock-screen sleep
 * loop and the UI); it holds no lock.
 */
class BeaconSearch {
public:
    /// \brief Load the persisted preference. Call once at init.
    void load();

    /**
     * \brief Switch the search on or off and persist it.
     *
     * Switching on while Bluetooth is off enables Bluetooth. Switching off
     * ends a running search scan at once, drops the periodic wakeup, forgets
     * the badges seen and the queued alerts.
     * \return false if Bluetooth did not start; the preference is kept.
     */
    bool setEnabled(bool enabled);

    /// \return the persisted on/off preference.
    bool isEnabled() const { return enabled_; }

    /// \return true while a search scan runs.
    bool scanRuns() const { return scanning_; }

    /// \brief Requests or drops the periodic sleep wakeup to match the
    ///        preference and the Bluetooth power state.
    void reconcile();

    /**
     * \brief Start the scan of the current search slot if it has not run yet.
     *        A slot that finds the radio busy, Bluetooth off or another scan
     *        running is skipped.
     * \param radioBusy A transfer or a connection uses the radio.
     * \return true if the scan started.
     */
    bool startIfDue(bool radioBusy);

    /**
     * \brief End the search scan once the controller reports it complete, and
     *        record the badges found. A scan still running after its window
     *        and kBeaconSearchGraceMs belongs to a foreground scan that took
     *        over; it is left alone and nothing is recorded.
     * \return true if a new badge was found.
     */
    bool finishIfDone();

    /**
     * \brief Wait for the running search scan to end, at most its window and
     *        kBeaconSearchGraceMs, then finishIfDone().
     * \return true if a new badge was found.
     */
    bool awaitScan();

    /// \return badges seen within kBeaconNewAfterS.
    uint8_t recentCount();

    /**
     * \brief Take the oldest queued new badge.
     * \param name Receives the stored name of a known badge, else its
     *        advertised name; untrusted and not sanitized.
     * \param size Size of \p name.
     * \return false if none is queued.
     */
    bool takeFound(char* name, size_t size);

    /// Extra time after a search window before the scan counts as taken over.
    static constexpr uint32_t kBeaconSearchGraceMs = 1000;
    /// New badges queued for an alert; further ones are counted but not shown.
    static constexpr uint8_t kFoundQueueDepth = 4;

private:
    void persistEnabled();
    bool record();
    void queueFound(const char* name);

    bool     enabled_ = false;       ///< Default OFF.
    bool     scanning_ = false;      ///< A search scan was started and not finished.
    bool     haveSlot_ = false;      ///< lastSlot_ is valid.
    int64_t  lastSlot_ = 0;          ///< Last search slot started or skipped.
    uint32_t scanStartMs_ = 0;
    uint32_t wakeupPeriodS_ = 0;     ///< Periodic wakeup requested from the sleep controller.

    BeaconSeenTable seen_;
    PeerInfo peers_[kBeaconSeenCapacity] = {};
    char     found_[kFoundQueueDepth][kNameBufSize] = {};
    uint8_t  foundHead_ = 0;
    uint8_t  foundCount_ = 0;
};

}  // namespace cdc::msg
