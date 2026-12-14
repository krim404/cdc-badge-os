#pragma once

#include "cdc_hal/IBluetoothController.h"

#include <cstddef>
#include <mutex>

namespace cdc::hal {

/**
 * Fixed table of BLE event listeners, safe to change from any task while
 * another task dispatches events.
 *
 * Every slot access runs under the shared mutex. A dispatch copies one
 * callback at a time under the mutex and calls the copy without it, so a
 * callback may add or remove listeners. A dispatch running on another task
 * may still call a callback once after its remove() returned.
 *
 * Header-only and free of BLE stack types so host tests run the real code.
 *
 * \tparam CB std::function type of the listener
 * \tparam N  Number of slots
 */
template <typename CB, size_t N>
class BleListeners {
public:
    using Token = IBluetoothController::ListenerToken;

    /** \param lock Mutex guarding this table; several tables may share one. */
    explicit BleListeners(std::mutex& lock) : lock_(lock) {}

    /**
     * Store a callback in a free slot.
     * \return Token for remove(), or INVALID_LISTENER for an empty callback or a full table
     */
    Token add(CB cb) {
        if (!cb) return IBluetoothController::INVALID_LISTENER;
        std::lock_guard<std::mutex> guard(lock_);
        return addLocked(std::move(cb));
    }

    /** Free the slot of a token; an unknown token is ignored. */
    void remove(Token token) {
        if (token >= N) return;
        std::lock_guard<std::mutex> guard(lock_);
        slots_[token] = nullptr;
    }

    /** Replace every listener with \p cb, or with none for an empty callback. */
    void replace(CB cb) {
        std::lock_guard<std::mutex> guard(lock_);
        for (auto& slot : slots_) slot = nullptr;
        if (cb) addLocked(std::move(cb));
    }

    /**
     * Call every listener with \p args.
     * \return true when at least one listener was called
     */
    template <typename... Args>
    bool notify(const Args&... args) const {
        bool called = false;
        for (size_t i = 0; i < N; i++) {
            CB cb = at(i);
            if (!cb) continue;
            cb(args...);
            called = true;
        }
        return called;
    }

    /**
     * Call listeners with \p args until one returns true.
     * \return true when a listener returned true
     */
    template <typename... Args>
    bool anyTrue(const Args&... args) const {
        for (size_t i = 0; i < N; i++) {
            CB cb = at(i);
            if (cb && cb(args...)) return true;
        }
        return false;
    }

private:
    Token addLocked(CB cb) {
        for (size_t i = 0; i < N; i++) {
            if (!slots_[i]) {
                slots_[i] = std::move(cb);
                return static_cast<Token>(i);
            }
        }
        return IBluetoothController::INVALID_LISTENER;
    }

    CB at(size_t i) const {
        std::lock_guard<std::mutex> guard(lock_);
        return slots_[i];
    }

    std::mutex& lock_;
    CB slots_[N] = {};
};

} // namespace cdc::hal
