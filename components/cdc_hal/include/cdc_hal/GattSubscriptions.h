#pragma once

#include <cstddef>
#include <cstdint>

namespace cdc::hal {

/**
 * Security state of one BLE link.
 */
struct BleLinkSecurity {
    bool encrypted = false;
    bool authenticated = false;
    bool bonded = false;

    /** \return true for an encrypted, MITM-authenticated link to a bonded peer */
    bool isSecure() const { return encrypted && authenticated && bonded; }
};

/**
 * Per-connection CCCD subscription table of the GATT server and the rule
 * that decides which connection receives a notification or an indication.
 * Free of BLE stack types; the caller supplies the security state of a link.
 *
 * \tparam N Number of (connection, value handle) entries
 */
template <size_t N>
class GattSubscriptions {
public:
    static constexpr uint16_t NO_CONNECTION = 0xFFFF;

    /** Forget every subscription. */
    void clear() {
        for (auto& e : entries_) e.active = false;
    }

    /**
     * Record the CCCD state a connection wrote for a value handle.
     * \return false when the subscription is new and the table is full
     */
    bool update(uint16_t conn, uint16_t attr, bool notify, bool indicate) {
        Entry* slot = find(conn, attr);
        if (!slot) {
            for (auto& e : entries_) {
                if (!e.active) { slot = &e; break; }
            }
        }
        if (!slot) return false;
        *slot = Entry{notify || indicate, conn, attr, notify, indicate};
        return true;
    }

    /** Drop every subscription of a connection. */
    void dropConnection(uint16_t conn) {
        for (auto& e : entries_) {
            if (e.active && e.conn == conn) e.active = false;
        }
    }

    /**
     * Whether a notification on a value handle may go to a connection: the
     * connection has notifications enabled for it and, when secureOnly is
     * set, its link is secure (BleLinkSecurity::isSecure).
     * \param securityOf Callable mapping a connection handle to BleLinkSecurity
     */
    template <typename SecurityOf>
    bool mayNotify(uint16_t conn, uint16_t attr, bool secureOnly,
                   SecurityOf securityOf) const {
        return maySend(conn, attr, &Entry::notify, secureOnly, securityOf);
    }

    /**
     * Whether an indication on a value handle may go to a connection: the
     * connection has indications enabled for it and, when secureOnly is set,
     * its link is secure (BleLinkSecurity::isSecure).
     * \param securityOf Callable mapping a connection handle to BleLinkSecurity
     */
    template <typename SecurityOf>
    bool mayIndicate(uint16_t conn, uint16_t attr, bool secureOnly,
                     SecurityOf securityOf) const {
        return maySend(conn, attr, &Entry::indicate, secureOnly, securityOf);
    }

    /**
     * First connection with notifications enabled for a value handle whose
     * link is secure.
     * \param securityOf Callable mapping a connection handle to BleLinkSecurity
     * \return Connection handle, or NO_CONNECTION
     */
    template <typename SecurityOf>
    uint16_t secureSubscriber(uint16_t attr, SecurityOf securityOf) const {
        for (const auto& e : entries_) {
            if (e.active && e.attr == attr && mayNotify(e.conn, attr, true, securityOf)) {
                return e.conn;
            }
        }
        return NO_CONNECTION;
    }

    /**
     * Calls fn(attr, notify) for every value handle a connection subscribed
     * to; notify is false for an indication-only subscription.
     */
    template <typename Fn>
    void forEachOf(uint16_t conn, Fn fn) const {
        for (const auto& e : entries_) {
            if (e.active && e.conn == conn) fn(e.attr, e.notify);
        }
    }

private:
    struct Entry {
        bool active = false;
        uint16_t conn = 0;
        uint16_t attr = 0;
        bool notify = false;
        bool indicate = false;
    };

    template <typename SecurityOf>
    bool maySend(uint16_t conn, uint16_t attr, bool Entry::*enabled, bool secureOnly,
                 SecurityOf securityOf) const {
        const Entry* e = find(conn, attr);
        if (!e || !(e->*enabled)) return false;
        return !secureOnly || securityOf(conn).isSecure();
    }

    Entry* find(uint16_t conn, uint16_t attr) {
        for (auto& e : entries_) {
            if (e.active && e.conn == conn && e.attr == attr) return &e;
        }
        return nullptr;
    }
    const Entry* find(uint16_t conn, uint16_t attr) const {
        return const_cast<GattSubscriptions*>(this)->find(conn, attr);
    }

    Entry entries_[N] = {};
};

} // namespace cdc::hal
