/**
 * \file host_api_msg.cpp
 * \brief Message-transfer host API for plugins: register MIME handlers, pull a
 *        received payload, and push a typed payload to a nearby badge.
 *
 * Threading mirrors the BLE consume idiom. The cdc_msg deliver callbacks run on
 * the main task; they only stash the payload (never call into WASM): a loaded
 * handler's payload goes to the pending stash, a payload for a not-yet-loaded
 * plugin to the deferred stash. plg_msg_pump() runs on the plugin tick task,
 * loads the plugin for a deferred payload and reports the hand-over back to
 * cdc_msg, moves a stash into the per-action slot and fires the plugin's
 * action, which then pulls the bytes with host_msg_consume and the sender with
 * host_msg_sender. The handler table
 * and the per-action slot are only touched on the tick task, so only the two
 * stashes need the mutex (they cross the main <-> tick boundary). It is
 * created in plg_msg_init() before any plugin runs. Registration never holds
 * that mutex while calling into cdc_msg, avoiding a lock-ordering deadlock.
 *
 * A plugin may register and send only the MIME types its manifest declares;
 * firmware-owned types are reserved (MsgTypePolicy.h).
 */

#include "plugin_manager/host_api.h"
#include "plugin_manager/MsgTypePolicy.h"
#include "plugin_manager/Plugin.h"
#include "plugin_manager/PluginManager.h"
#include "plugin_manager/PluginUiState.h"
#include "cdc_msg/MessageTransfer.h"
#include "cdc_core/StringUtils.h"
#include "cdc_ui/ViewStack.h"
#include "cdc_log.h"

#include "esp_attr.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"

#include <cstring>

namespace pm = cdc::plugin_manager;
namespace msg = cdc::msg;

extern "C" void* plg_get_active_plugin(void);
extern "C" bool plg_ble_is_paired_device(const uint8_t addr[6], uint8_t addr_type);

namespace {

constexpr const char* TAG = "plg_msg";
constexpr uint8_t MAX_HANDLERS = 8;

// Guards the pending and deferred inbound stashes (main task <-> tick task).
// Created in plg_msg_init(); without it the message API stays unavailable.
SemaphoreHandle_t s_lock = nullptr;
struct Guard {
    bool held = false;
    Guard()  { if (s_lock) held = (xSemaphoreTake(s_lock, portMAX_DELAY) == pdTRUE); }
    ~Guard() { if (held)  xSemaphoreGive(s_lock); }
};

// Handler table: tick-task only, no lock needed.
struct Handler {
    bool     used = false;
    void*    plugin = nullptr;
    char     mime[HOST_MSG_MIME_MAX] = {};
    uint32_t action_id = 0;
};
Handler s_handlers[MAX_HANDLERS];

// Pending inbound delivery: written by on_deliver (main task), drained by pump.
struct Pending {
    bool     valid = false;
    void*    plugin = nullptr;
    uint32_t action_id = 0;
    char     mime[HOST_MSG_MIME_MAX] = {};
    uint32_t len = 0;
    host_msg_sender_t sender = {};
    uint8_t  buf[HOST_MSG_PAYLOAD_MAX];
};
EXT_RAM_BSS_ATTR Pending s_pending;

// Payload currently delivered to an action (tick-task only, read by consume
// and host_msg_sender of s_cur_plugin).
char     s_cur_mime[HOST_MSG_MIME_MAX] = {};
uint32_t s_cur_len = 0;
void*    s_cur_plugin = nullptr;  // plugin the payload is for, nullptr outside its dispatch
host_msg_sender_t s_cur_sender = {};
EXT_RAM_BSS_ATTR uint8_t s_cur_buf[HOST_MSG_PAYLOAD_MAX];

// Sender of the payload cdc_msg is handing over (main task, during the
// deliver callbacks).
host_msg_sender_t delivering_sender() {
    host_msg_sender_t out = {};
    msg::SenderInfo info = {};
    if (!msg::MessageTransfer::instance().deliveringSender(&info)) return out;
    cdc::core::copyTerminalSafe(info.name, out.name, sizeof(out.name));
    std::memcpy(out.addr, info.addr, sizeof(out.addr));
    out.addr_type = info.addrType;
    out.known = info.known ? 1 : 0;
    return out;
}

bool msg_allowed() {
    auto* p = static_cast<pm::Plugin*>(plg_get_active_plugin());
    if (!p || !s_lock) return false;
    const auto& caps = p->manifest().capabilities;
    return caps.ble && !caps.message_types.empty();
}

// The active plugin declares mime_type and it is not firmware-owned.
bool msg_type_allowed(const char* mime_type) {
    auto* p = static_cast<pm::Plugin*>(plg_get_active_plugin());
    return p && pm::pluginMsgTypeAllowed(p->manifest().capabilities.message_types, mime_type);
}

int find_handler(void* plugin, const char* mime) {
    for (int i = 0; i < MAX_HANDLERS; ++i) {
        if (s_handlers[i].used && s_handlers[i].plugin == plugin &&
            std::strncmp(s_handlers[i].mime, mime, HOST_MSG_MIME_MAX) == 0) {
            return i;
        }
    }
    return -1;
}

// cdc_msg deliver callback. Main task; stash only, never enter WASM.
bool on_deliver(void* plugin, uint32_t action_id, const uint8_t* data, uint32_t len,
                const char* mime) {
    if (!data || len == 0 || len > HOST_MSG_PAYLOAD_MAX) return false;
    const host_msg_sender_t sender = delivering_sender();
    Guard g;
    if (s_pending.valid) return false;  // previous delivery not yet pumped
    s_pending.plugin = plugin;
    s_pending.action_id = action_id;
    std::strncpy(s_pending.mime, mime ? mime : "", sizeof(s_pending.mime) - 1);
    s_pending.mime[sizeof(s_pending.mime) - 1] = '\0';
    s_pending.len = len;
    s_pending.sender = sender;
    std::memcpy(s_pending.buf, data, len);
    s_pending.valid = true;
    return true;
}

// Payload for a MIME type handled by a not-yet-loaded plugin: stashed on the
// main task, then loaded + delivered on the plugin task (handle_deferred),
// which reports the outcome to cdc_msg.
struct DeferredMsg {
    bool     valid = false;
    char     mime[HOST_MSG_MIME_MAX] = {};
    char     pluginId[msg::kPluginIdBufSize] = {};  // plugin the user accepted it for
    uint32_t len = 0;
    uint32_t deliveryId = 0;
    host_msg_sender_t sender = {};
    uint8_t  buf[HOST_MSG_PAYLOAD_MAX];
};
EXT_RAM_BSS_ATTR DeferredMsg s_deferred;

static_assert(msg::kPluginIdBufSize == pm::PLUGIN_ID_MAX_LEN + 1);

int find_handler_by_mime(const char* mime) {
    for (int i = 0; i < MAX_HANDLERS; ++i) {
        if (s_handlers[i].used && std::strncmp(s_handlers[i].mime, mime, HOST_MSG_MIME_MAX) == 0) {
            return i;
        }
    }
    return -1;
}

// cdc_msg deferred-deliver callback (main task): stash for the plugin task.
bool stash_deferred(const uint8_t* data, uint32_t len, const char* mime, const char* pluginId,
                    uint32_t deliveryId) {
    if (!data || len == 0 || len > HOST_MSG_PAYLOAD_MAX) return false;
    const host_msg_sender_t sender = delivering_sender();
    Guard g;
    if (s_deferred.valid) return false;
    std::strncpy(s_deferred.mime, mime ? mime : "", sizeof(s_deferred.mime) - 1);
    s_deferred.mime[sizeof(s_deferred.mime) - 1] = '\0';
    std::strncpy(s_deferred.pluginId, pluginId ? pluginId : "", sizeof(s_deferred.pluginId) - 1);
    s_deferred.pluginId[sizeof(s_deferred.pluginId) - 1] = '\0';
    s_deferred.len = len;
    s_deferred.deliveryId = deliveryId;
    s_deferred.sender = sender;
    std::memcpy(s_deferred.buf, data, len);
    s_deferred.valid = true;
    return true;
}

// Plugin task: load the handler plugin for a stashed deferred message, deliver
// the payload to its just-registered action and report the hand-over.
/// Plugin that started the most recent send and that send's sequence number
/// (MessageTransfer::SendOutcome::seq); plugin tick task only.
struct {
    void*    plugin = nullptr;
    uint32_t seq = 0;
} s_send;

/// Records the calling plugin as the owner of the send that just started.
void note_send_started() {
    s_send.plugin = plg_get_active_plugin();
    s_send.seq = msg::MessageTransfer::instance().sendOutcome().seq;
}

void handle_deferred() {
    char     mime[HOST_MSG_MIME_MAX];
    std::string pluginId;
    uint32_t len;
    uint32_t deliveryId;
    {
        Guard g;
        if (!s_deferred.valid) return;
        deliveryId = s_deferred.deliveryId;
        std::memcpy(mime, s_deferred.mime, sizeof(mime));
        pluginId = s_deferred.pluginId;
        std::memcpy(s_cur_buf, s_deferred.buf, s_deferred.len);
        std::memcpy(s_cur_mime, s_deferred.mime, sizeof(s_cur_mime));
        s_cur_sender = s_deferred.sender;
        len = s_deferred.len;
        s_cur_len = 0;  // not consumable until the handler action actually fires
        s_deferred.valid = false;
    }
    bool delivered = false;
    const bool wasLoaded = pm::PluginManager::instance().isLoaded(pluginId);
    if (!pm::PluginManager::instance().activateForMessage(pluginId)) {
        LOG_W(TAG, "deferred %s: plugin %s could not be loaded", mime, pluginId.c_str());
    } else if (int idx = find_handler_by_mime(mime);
               idx < 0 || static_cast<pm::Plugin*>(s_handlers[idx].plugin)->id() != pluginId) {
        LOG_W(TAG, "deferred %s: plugin %s has no handler for it", mime, pluginId.c_str());
    } else {
        s_cur_len = len;  // payload becomes consumable for this dispatch only
        s_cur_plugin = s_handlers[idx].plugin;
        pm::PluginManager::instance().dispatchActionTo(
            static_cast<pm::Plugin*>(s_handlers[idx].plugin), s_handlers[idx].action_id, 0, len);
        delivered = true;
    }
    s_cur_len = 0;
    s_cur_plugin = nullptr;
    s_cur_mime[0] = '\0';
    msg::MessageTransfer::instance().completeDeferredDelivery(deliveryId, delivered);
    // A plugin loaded only for this message leaves again unless it asked to stay
    // resident and may.
    if (!wasLoaded) (void)pm::PluginManager::instance().releaseCommandLoad(pluginId);
}

}  // namespace

extern "C" {

int host_msg_register_handler(const char* mime_type, uint32_t action_id) {
    if (!msg_allowed()) return HOST_ERR_NO_CAPABILITY;
    if (!mime_type || !mime_type[0] ||
        strnlen(mime_type, HOST_MSG_MIME_MAX) >= HOST_MSG_MIME_MAX) {
        return HOST_ERR_INVALID_ARG;
    }
    void* plugin = plg_get_active_plugin();

    // The cdc_msg registry holds one handler per MIME type. Refuse a second,
    // different plugin claiming a type another loaded plugin already owns,
    // rather than silently clobbering it (and later cross-unregistering it).
    for (int i = 0; i < MAX_HANDLERS; ++i) {
        if (s_handlers[i].used && s_handlers[i].plugin != plugin &&
            std::strncmp(s_handlers[i].mime, mime_type, HOST_MSG_MIME_MAX) == 0) {
            return HOST_ERR_BUSY;
        }
    }

    // Only MIME types declared in the manifest and not firmware-owned, and
    // never one a registered firmware handler already serves.
    if (!msg_type_allowed(mime_type)) return HOST_ERR_NO_CAPABILITY;
    int idx = find_handler(plugin, mime_type);
    if (idx < 0 && msg::MessageTransfer::instance().hasLiveHandler(mime_type)) {
        return HOST_ERR_BUSY;
    }
    if (idx < 0) {
        for (int i = 0; i < MAX_HANDLERS; ++i) {
            if (!s_handlers[i].used) { idx = i; break; }
        }
    }
    if (idx < 0) return HOST_ERR_NO_MEMORY;

    Handler& h = s_handlers[idx];
    h.used = true;
    h.plugin = plugin;
    std::strncpy(h.mime, mime_type, sizeof(h.mime) - 1);
    h.mime[sizeof(h.mime) - 1] = '\0';
    h.action_id = action_id;

    const char* descKey =
        (std::strncmp(mime_type, "text/", 5) == 0) ? "core.msg_text" : "core.msg_data";
    const auto* owner = static_cast<pm::Plugin*>(plugin);
    const std::string id = owner->id();
    msg::HandlerOwner handler_owner;
    std::strncpy(handler_owner.id, id.c_str(), sizeof(handler_owner.id) - 1);
    std::strncpy(handler_owner.name, pm::PluginManager::localizedName(owner->manifest()).c_str(),
                 sizeof(handler_owner.name) - 1);
    bool ok = msg::MessageTransfer::instance().registerHandler(
        h.mime, descKey,
        [plugin, action_id](const uint8_t* d, uint32_t l, const char* m, const char*) -> bool {
            return on_deliver(plugin, action_id, d, l, m);
        },
        {},
        [id]() -> bool {
            // The key that opens the plugin never reaches it.
            cdc::ui::ViewStack::instance().ignoreKeysUntilRelease();
            return pm::PluginManager::instance().startPlugin(id) == pm::StartResult::Ok;
        },
        handler_owner);
    if (!ok) {
        h = Handler{};
        return HOST_ERR_NO_MEMORY;
    }
    return HOST_OK;
}

int host_msg_unregister_handler(const char* mime_type) {
    if (!mime_type) return HOST_ERR_INVALID_ARG;
    void* plugin = plg_get_active_plugin();
    int idx = find_handler(plugin, mime_type);
    if (idx < 0) return HOST_ERR_NOT_FOUND;
    msg::MessageTransfer::instance().unregisterHandler(s_handlers[idx].mime);
    s_handlers[idx] = Handler{};
    return HOST_OK;
}

int host_msg_consume(uint8_t* buf, size_t buf_size, char* mime_out, size_t mime_size) {
    if (!buf || buf_size == 0) return HOST_ERR_INVALID_ARG;
    // Only the plugin the payload is for reads it, also in a nested plugin call.
    const bool mine = s_cur_plugin && s_cur_plugin == plg_get_active_plugin();
    uint32_t n = mine ? s_cur_len : 0;
    if (n > buf_size) n = static_cast<uint32_t>(buf_size);
    std::memcpy(buf, s_cur_buf, n);
    if (mime_out && mime_size) {
        std::strncpy(mime_out, mine ? s_cur_mime : "", mime_size - 1);
        mime_out[mime_size - 1] = '\0';
    }
    return static_cast<int>(n);
}

int host_msg_sender(host_msg_sender_t* out) {
    if (!out) return HOST_ERR_INVALID_ARG;
    if (!msg_allowed()) return HOST_ERR_NO_CAPABILITY;
    if (!s_cur_plugin || s_cur_plugin != plg_get_active_plugin()) return HOST_ERR_NOT_FOUND;
    *out = s_cur_sender;
    return HOST_OK;
}

int host_msg_send_interactive(const char* mime_type, const uint8_t* data, size_t len,
                              uint32_t flags) {
    if (!msg_allowed()) return HOST_ERR_NO_CAPABILITY;
    if (!mime_type || !data || len == 0 || len > HOST_MSG_PAYLOAD_MAX) return HOST_ERR_INVALID_ARG;
    if (!msg_type_allowed(mime_type)) return HOST_ERR_NO_CAPABILITY;
    if (!pm::PluginUiState::callerMayUseUi()) return HOST_ERR_BUSY;
    bool ok = msg::MessageTransfer::instance().beginInteractiveSend(
        mime_type, data, static_cast<uint32_t>(len), (flags & HOST_MSG_FLAG_PERSIST) != 0);
    if (ok) note_send_started();
    return ok ? HOST_OK : HOST_ERR_BUSY;
}

int host_msg_send(const uint8_t addr[6], uint8_t addr_type, const char* mime_type,
                  const uint8_t* data, size_t len, uint32_t flags) {
    if (!msg_allowed()) return HOST_ERR_NO_CAPABILITY;
    if (!addr || !mime_type || !data || len == 0 || len > HOST_MSG_PAYLOAD_MAX) {
        return HOST_ERR_INVALID_ARG;
    }
    if (!msg_type_allowed(mime_type)) return HOST_ERR_NO_CAPABILITY;
    if (plg_ble_is_paired_device(addr, addr_type)) return HOST_ERR_NO_CAPABILITY;
    bool ok = msg::MessageTransfer::instance().sendTo(
        addr, addr_type, mime_type, data, static_cast<uint32_t>(len),
        (flags & HOST_MSG_FLAG_PERSIST) != 0);
    if (ok) note_send_started();
    return ok ? HOST_OK : HOST_ERR_BUSY;
}

int host_msg_send_status(uint8_t* reason_out) {
    if (reason_out) *reason_out = HOST_MSG_REASON_NONE;
    if (!msg_allowed()) return HOST_ERR_NO_CAPABILITY;
    using State = msg::MessageTransfer::SendOutcome::State;
    const auto outcome = msg::MessageTransfer::instance().sendOutcome();
    if (s_send.plugin != plg_get_active_plugin() || outcome.seq != s_send.seq) {
        return HOST_MSG_SEND_IDLE;
    }
    switch (outcome.state) {
        case State::Pending: return HOST_MSG_SEND_PENDING;
        case State::Done:    return HOST_MSG_SEND_DONE;
        case State::Failed:
            if (reason_out) *reason_out = static_cast<uint8_t>(outcome.reason);
            return HOST_MSG_SEND_FAILED;
        case State::Idle:    break;
    }
    return HOST_MSG_SEND_IDLE;
}

// Create the stash mutex and register the deferred-handler resolver with
// cdc_msg (called once at PluginManager init, before any plugin runs).
void plg_msg_init(void) {
    if (!s_lock) s_lock = xSemaphoreCreateMutex();
    if (!s_lock) {
        LOG_E(TAG, "mutex create failed, message transfer unavailable to plugins");
        return;
    }
    msg::MessageTransfer::instance().setDeferredHandler(
        [](const char* mime, msg::HandlerOwner& owner) {
            using Match = msg::MessageTransfer::DeferredMatch;
            bool confirmed = false;
            if (pm::isSystemMsgType(mime) ||
                !pm::PluginManager::instance().messageTypeOwner(mime, owner.id, sizeof(owner.id), owner.name,
                                                                sizeof(owner.name), &confirmed)) {
                owner = {};
                return Match::None;
            }
            return confirmed ? Match::Ready : Match::Unconfirmed;
        },
        stash_deferred);
}

// Drain one completed inbound delivery and fire the owning plugin's action.
void plg_msg_pump(void) {
    handle_deferred();  // first: load + deliver to a not-yet-loaded handler plugin

    void* plugin = nullptr;
    uint32_t aid = 0, len = 0;
    {
        Guard g;
        if (!s_pending.valid) return;
        plugin = s_pending.plugin;
        aid = s_pending.action_id;
        len = s_pending.len;
        std::memcpy(s_cur_buf, s_pending.buf, len);
        std::memcpy(s_cur_mime, s_pending.mime, sizeof(s_cur_mime));
        s_cur_sender = s_pending.sender;
        s_cur_len = len;
        s_cur_plugin = plugin;
        s_pending.valid = false;
    }
    // The handler may be gone or replaced since the payload was stashed.
    const int idx = find_handler(plugin, s_cur_mime);
    if (aid && idx >= 0 && s_handlers[idx].action_id == aid) {
        pm::PluginManager::instance().dispatchActionTo(
            static_cast<pm::Plugin*>(plugin), aid, 0, len);
    }
    s_cur_len = 0;       // payload and sender only valid during the action dispatch
    s_cur_plugin = nullptr;
    s_cur_mime[0] = '\0';
}

// Drop any handlers and the send record owned by a plugin being unloaded.
void plg_msg_on_unload(void* plugin) {
    if (s_send.plugin == plugin) s_send = {};
    for (int i = 0; i < MAX_HANDLERS; ++i) {
        if (s_handlers[i].used && s_handlers[i].plugin == plugin) {
            msg::MessageTransfer::instance().unregisterHandler(s_handlers[i].mime);
            s_handlers[i] = Handler{};
        }
    }
    Guard g;
    if (s_pending.valid && s_pending.plugin == plugin) s_pending.valid = false;
}

}  // extern "C"
