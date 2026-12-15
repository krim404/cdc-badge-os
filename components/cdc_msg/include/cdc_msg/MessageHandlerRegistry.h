#pragma once

#include "cdc_msg/MessageTypes.h"

#include <array>
#include <cstdint>
#include <functional>

namespace cdc::msg {

/**
 * \brief Delivers a fully received payload to its owning module/plugin.
 *
 * \param data Received bytes. UNTRUSTED, attacker-controlled; the handler MUST
 *             validate them and must not assume NUL termination.
 * \param len  Number of bytes (0 < len <= kMaxPayloadBytes).
 * \param mime Matched MIME type (NUL-terminated ASCII).
 * \param peerName Untrusted sender display name (NUL-terminated), for display only.
 * \return true if the payload was accepted/stored.
 */
using DeliverFn = std::function<bool(const uint8_t* data, uint32_t len,
                                     const char* mime, const char* peerName)>;

/**
 * \brief Decides on an offer before the user is asked and before any byte is sent.
 *
 * Runs on the BLE host task under the transfer state mutex: it must be quick
 * and must not call MessageTransfer.
 * \param totalLen Announced payload size (0 < totalLen <= kMaxPayloadBytes).
 * \return false to decline the offer with Reason::Refused.
 */
using AcceptFn = std::function<bool(uint32_t totalLen)>;

/**
 * \brief Shows a received payload to the user, for example the list it was
 *        stored in or the plugin it was delivered to. Runs on the main task.
 * \return false if it could not be shown.
 */
using OpenFn = std::function<bool()>;

/**
 * \brief Maps MIME types to delivery handlers and consent descriptions.
 *
 * Fixed-size, no dynamic allocation. Not thread-safe by itself; the owner
 * (MessageTransfer) serializes every access under its state mutex.
 */
class MessageHandlerRegistry {
public:
    /**
     * \brief Register (or replace) the handler for \p mime.
     * \param mime NUL-terminated ASCII MIME type, 1..kMaxMimeLen bytes.
     * \param descKey Stable i18n key (or literal label) shown in the consent prompt.
     * \param deliver Delivery callback (see DeliverFn).
     * \param accept Offer check (see AcceptFn); empty accepts every offer.
     * \param open Shows a received payload (see OpenFn); empty offers no view.
     * \param owner Display name (UTF-8) of the plugin that handles \p mime,
     *        copied; nullptr or empty for a firmware module.
     * \return false if arguments are invalid or the table is full.
     */
    bool registerHandler(const char* mime, const char* descKey, DeliverFn deliver,
                         AcceptFn accept = {}, OpenFn open = {}, const char* owner = nullptr);

    /// \brief Remove the handler for \p mime, if present.
    void unregisterHandler(const char* mime);

    /// \brief \return true if a handler is registered for \p mime.
    bool hasHandler(const char* mime) const;

    /// \brief \return false if the handler of \p mime refuses an offer of \p totalLen bytes.
    bool accepts(const char* mime, uint32_t totalLen) const;

    /// \brief \return the consent-prompt i18n key for \p mime, or nullptr if none.
    const char* descKey(const char* mime) const;

    /// \brief \return the plugin name registered for \p mime, or "" for a
    ///        firmware module or no handler. Valid until the next registry change.
    const char* owner(const char* mime) const;

    /// \brief \return a copy of the view function of \p mime; empty if none.
    OpenFn opener(const char* mime) const;

    /**
     * \brief Invoke the handler for \p mime with the received payload.
     * \return false if no handler is registered or the handler rejected the data.
     */
    bool deliver(const char* mime, const uint8_t* data, uint32_t len,
                 const char* peerName) const;
    /**
     * \brief Copy of the handler for \p mime, so the owner can run it without
     *        holding its state mutex.
     * \return an empty function if no handler is registered.
     */
    DeliverFn handler(const char* mime) const;

private:
    struct Entry {
        bool        used    = false;
        char        mime[kMimeBufSize] = {};
        const char* descKey = nullptr;
        DeliverFn   fn;
        AcceptFn    accept;
        OpenFn      open;
        char        owner[kNameBufSize] = {};
    };
    static constexpr uint8_t kMaxHandlers = 8;

    int find(const char* mime) const;

    std::array<Entry, kMaxHandlers> entries_{};
};

}  // namespace cdc::msg
