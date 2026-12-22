/**
 * \file PluginDescription.h
 * \brief A plugin's edit of the speech output description of its own top
 *        layer (host_ui_desc_*) and its announcements (host_ui_announce).
 */

#pragma once

#include "plugin_manager/host_api.h"

#include "cdc_ui/DescriptionAmends.h"
#include "cdc_ui/DescriptionRecorder.h"

#include <cstddef>
#include <cstdint>

namespace cdc::ui {
class IView;
}

namespace cdc::plugin_manager {

/**
 * \brief The description edit behind host_ui_desc_*: begin() records the
 *        default description of the plugin's top layer, get() reads it,
 *        amend() collects amendments and commit() binds them to the layer
 *        (cdc::ui::AmendedDescriptions).
 *
 * Only a layer that the OwnsLayer check reports as the calling plugin's
 * own view is read or amended; a system view on top (a prompt, a PIN entry, a
 * confirmation) is never read. Strings are CP437. Every call runs on the
 * plugin task; the stack is read and bound under the ViewStack mutex.
 */
class PluginDescription {
public:
    /// Whether \p layer is one of the calling plugin's own views.
    using OwnsLayer = bool (*)(const cdc::ui::IView* layer);

    /// Longest wait for the ViewStack mutex.
    static constexpr uint32_t LOCK_TIMEOUT_MS = 200;

    static PluginDescription& instance();

    /**
     * \brief Starts an edit of the plugin top layer
     *        (ViewStack::pluginTopLayer()): renders the stack when a layer
     *        waits for it and the text capture runs, records the layer's
     *        default description and drops an edit not committed.
     * \return Number of body lines; HOST_ERR_NOT_FOUND when the top layer
     *         is not the plugin's own; HOST_ERR_BUSY when the stack stays
     *         locked.
     */
    int begin(OwnsLayer owns);

    /**
     * \brief Reads a part of the recorded default description.
     * \param part UI_DESC_TITLE, _VALUE, _TEXT (the body lines, each ending
     *        in '\n'), _LINE (body line \p index) or _KEYS.
     * \return Bytes written without the terminator; HOST_ERR_NOT_FOUND
     *         without an edit, without the part or when the top layer is not
     *         the plugin's own.
     */
    int get(OwnsLayer owns, uint8_t part, uint16_t index, char* out, size_t cap) const;

    /**
     * \brief Adds an amendment to the edit (DescriptionAmends::set()).
     * \param op UI_DESC_REPLACE, _DROP, _SPELL or _SPELL_HEX.
     * \param text UTF-8, nullptr for none; converted only after the ownership check.
     * \param label UTF-8, nullptr for none.
     * \return HOST_OK; HOST_ERR_NOT_FOUND without an edit or when the top
     *         layer is not the plugin's own; HOST_ERR_INVALID_ARG for an
     *         invalid amendment or a text or label over
     *         HOST_UI_DESC_AMEND_BYTES - 1 bytes; HOST_ERR_NO_MEMORY when the
     *         amendments are full.
     */
    int amend(OwnsLayer owns, uint8_t part, uint16_t index, uint8_t op, const char* text, const char* label,
              uint8_t group);

    /**
     * \brief Binds the amendments to the layer of the edit, replacing what an
     *        earlier commit bound, and ends the edit.
     * \return HOST_OK; HOST_ERR_NOT_FOUND without an edit or when the layer
     *         left the stack or is no longer the plugin's own; HOST_ERR_BUSY
     *         when the stack stays locked.
     */
    int commit(OwnsLayer owns);

    /**
     * \brief Announces \p text while the plugin top layer is the plugin's
     *        own, at most once per HOST_UI_ANNOUNCE_INTERVAL_MS, after the
     *        plugin prefix of that layer.
     * \param text UTF-8, 1 to HOST_UI_ANNOUNCE_MAX bytes; converted only
     *        after the ownership check.
     * \return HOST_OK; HOST_ERR_INVALID_ARG for an empty or too long text;
     *         HOST_ERR_NOT_FOUND when the top layer is not the plugin's own;
     *         HOST_ERR_BUSY within the interval or when the stack stays locked.
     */
    int announce(OwnsLayer owns, const char* text, uint32_t nowMs);

    /// Bytes of a plugin name for speech output, CP437, terminator included.
    static constexpr size_t NAME_CAP = 32;

    /**
     * \brief Names a plugin's layers for the speech output prefix
     *        "Plugin <name>:": \p layer alone, or with nullptr every
     *        plugin-owned layer that has no name of its own.
     * \param utf8Name The plugin's display name, UTF-8.
     */
    void nameLayer(const cdc::ui::IView* layer, const char* utf8Name);

    /** \brief The name of a plugin-owned layer (cdc::ui::A11yAnnouncer::PluginNameOf). */
    static const char* nameOf(const cdc::ui::IView* layer);

    /** \brief Ends the edit and wipes it; the plugin stopped. */
    void reset();

private:
    /**
     * \brief Checks the plugin top layer (ViewStack::pluginTopLayer()).
     * \param layer Receives the layer when not nullptr.
     * \return HOST_OK when \p owns reports it as the plugin's own;
     *         HOST_ERR_NOT_FOUND otherwise; HOST_ERR_BUSY when the stack
     *         stays locked.
     */
    static int ownTop(OwnsLayer owns, const cdc::ui::IView** layer = nullptr);

    /// Layers with a name of their own (a toast, an alert) besides the default.
    static constexpr uint8_t NAMED_LAYERS = 3;

    /** \brief A layer and the name of its plugin; the first entry has no layer and names all others. */
    struct LayerName {
        const cdc::ui::IView* layer;
        char name[NAME_CAP];
    };

    const cdc::ui::IView* layer_ = nullptr;
    LayerName names_[NAMED_LAYERS] = {};
    cdc::ui::DescriptionRecorder recorder_;
    cdc::ui::DescriptionAmends amends_;
    uint32_t lastAnnounceMs_ = 0;
    bool announced_ = false;
};

}  // namespace cdc::plugin_manager
