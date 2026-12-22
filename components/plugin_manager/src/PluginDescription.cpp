/**
 * \file PluginDescription.cpp
 * \brief Description edit of a plugin's own top layer and its announcements.
 */

#include "plugin_manager/PluginDescription.h"

#include "cdc_ui/A11yAnnouncer.h"
#include "cdc_ui/TextCapture.h"
#include "cdc_ui/ViewStack.h"
#include "cdc_core/Cp437.h"
#include "cdc_core/StringUtils.h"
#include "esp_attr.h"
#include "mbedtls/platform_util.h"

#include <cstdint>
#include <cstring>
#include <new>

namespace cdc::plugin_manager {

namespace {

using cdc::ui::DescriptionAmends;
using cdc::ui::DescriptionRecorder;
using Kind = DescriptionRecorder::Kind;

static_assert(HOST_UI_DESC_AMEND_MAX == DescriptionAmends::MAX_RULES, "amendment count differs from host_api.h");
static_assert(HOST_UI_DESC_AMEND_BYTES == DescriptionAmends::STRING_CAP, "amendment bytes differ from host_api.h");
static_assert(HOST_UI_DESC_TEXT_MAX + 1 == DescriptionRecorder::STRING_CAP, "part bytes differ from host_api.h");

/** \brief Whether \p utf8 is nullptr or takes at most \p max bytes. */
bool fits(const char* utf8, size_t max) { return !utf8 || strnlen(utf8, max + 1) <= max; }

/** \brief Copies \p len bytes of \p s into \p out, cut to \p cap. */
int copyOut(const char* s, size_t len, char* out, size_t cap) {
    const size_t n = len < cap - 1 ? len : cap - 1;
    std::memcpy(out, s, n);
    out[n] = '\0';
    return static_cast<int>(n);
}

/** \brief Number of body lines of \p text, split as describeLines() splits them. */
uint16_t countLines(const char* text) {
    uint16_t n = 0;
    cdc::core::forEachLine(text, [&n](const char*, size_t) {
        ++n;
        return true;
    });
    return n;
}

}  // namespace

PluginDescription& PluginDescription::instance() {
    // PSRAM .bss is zero-filled and drops initializers such as the recorder's vtable pointer:
    // the object is constructed at run time (tools/pio_ext_bss_guard.py).
    alignas(PluginDescription) EXT_RAM_BSS_ATTR static uint8_t storage[sizeof(PluginDescription)];
    static PluginDescription* const description = new (storage) PluginDescription();
    return *description;
}

void PluginDescription::reset() {
    layer_ = nullptr;
    recorder_.clear();
    amends_.clear();
}

int PluginDescription::ownTop(OwnsLayer owns, const cdc::ui::IView** layer) {
    cdc::ui::ViewStack::Guard guard(LOCK_TIMEOUT_MS);
    if (!guard.held()) return HOST_ERR_BUSY;
    const cdc::ui::IView* top = cdc::ui::ViewStack::instance().pluginTopLayer();
    if (layer) *layer = top;
    return top && owns(top) ? HOST_OK : HOST_ERR_NOT_FOUND;
}

int PluginDescription::begin(OwnsLayer owns) {
    auto& vs = cdc::ui::ViewStack::instance();
    cdc::ui::ViewStack::Guard guard(LOCK_TIMEOUT_MS);
    if (!guard.held()) return HOST_ERR_BUSY;
    reset();
    const cdc::ui::IView* layer = nullptr;
    if (const int rc = ownTop(owns, &layer); rc != HOST_OK) return rc;
    // Draw a layer that waits for its render: the capture then holds its text.
    if (cdc::ui::TextCapture::instance().enabled() && vs.needsRender()) vs.render();
    if (!vs.describeLayer(layer, recorder_, cdc::ui::DescribeDetail::FULL, LOCK_TIMEOUT_MS)) {
        recorder_.clear();
        return HOST_ERR_NOT_FOUND;
    }
    layer_ = layer;
    uint16_t lines = 0;
    for (size_t i = 0; i < recorder_.size(); ++i) {
        if (recorder_.at(i).kind == Kind::TEXT) lines = static_cast<uint16_t>(lines + countLines(recorder_.at(i).text));
    }
    return lines;
}

int PluginDescription::get(OwnsLayer owns, uint8_t part, uint16_t index, char* out, size_t cap) const {
    if (!out || cap == 0) return HOST_ERR_INVALID_ARG;
    out[0] = '\0';
    if (const int rc = ownTop(owns); rc != HOST_OK) return rc;
    if (!layer_) return HOST_ERR_NOT_FOUND;
    Kind kind;
    switch (part) {
        case UI_DESC_TITLE: kind = Kind::TITLE; break;
        case UI_DESC_VALUE: kind = Kind::VALUE; break;
        case UI_DESC_KEYS:  kind = Kind::KEYS; break;
        case UI_DESC_TEXT:
        case UI_DESC_LINE:  kind = Kind::TEXT; break;
        case UI_DESC_ALT:   return HOST_ERR_NOT_FOUND;
        default:            return HOST_ERR_INVALID_ARG;
    }
    size_t len = 0;
    uint16_t line = 0;
    for (size_t i = 0; i < recorder_.size(); ++i) {
        const DescriptionRecorder::Entry& e = recorder_.at(i);
        if (e.kind != kind || !e.text) continue;
        if (part == UI_DESC_TEXT) {
            len = DescriptionAmends::bodyLines(out, cap, len, e.text);
            continue;
        }
        if (part != UI_DESC_LINE) return copyOut(e.text, strlen(e.text), out, cap);
        int copied = -1;
        cdc::core::forEachLine(e.text, [&](const char* p, size_t n) {
            if (line++ != index) return true;
            copied = copyOut(p, n, out, cap);
            return false;
        });
        if (copied >= 0) return copied;
    }
    return part == UI_DESC_TEXT && len > 0 ? static_cast<int>(len) : HOST_ERR_NOT_FOUND;
}

int PluginDescription::amend(OwnsLayer owns, uint8_t part, uint16_t index, uint8_t op, const char* text,
                             const char* label, uint8_t group) {
    if (const int rc = ownTop(owns); rc != HOST_OK) return rc;
    if (!layer_) return HOST_ERR_NOT_FOUND;
    static constexpr size_t STRING_MAX = HOST_UI_DESC_AMEND_BYTES - 1;
    if (!fits(text, STRING_MAX) || !fits(label, STRING_MAX)) return HOST_ERR_INVALID_ARG;
    DescriptionAmends::Part p;
    switch (part) {
        case UI_DESC_TITLE: p = DescriptionAmends::Part::TITLE; break;
        case UI_DESC_VALUE: p = DescriptionAmends::Part::VALUE; break;
        case UI_DESC_TEXT:  p = DescriptionAmends::Part::TEXT; break;
        case UI_DESC_LINE:  p = DescriptionAmends::Part::LINE; break;
        case UI_DESC_ALT:   p = DescriptionAmends::Part::ALT; break;
        default:            return HOST_ERR_INVALID_ARG;
    }
    DescriptionAmends::Op o;
    cdc::ui::SpellMode mode = cdc::ui::SpellMode::TEXT;
    switch (op) {
        case UI_DESC_REPLACE:   o = DescriptionAmends::Op::REPLACE; break;
        case UI_DESC_DROP:      o = DescriptionAmends::Op::DROP; break;
        case UI_DESC_SPELL:     o = DescriptionAmends::Op::SPELL; break;
        case UI_DESC_SPELL_HEX: o = DescriptionAmends::Op::SPELL; mode = cdc::ui::SpellMode::HEX; break;
        default:                return HOST_ERR_INVALID_ARG;
    }
    char cpText[HOST_UI_DESC_AMEND_BYTES];
    char cpLabel[HOST_UI_DESC_AMEND_BYTES];
    cdc::core::cp437::fromUtf8(text, cpText, sizeof(cpText));
    cdc::core::cp437::fromUtf8(label, cpLabel, sizeof(cpLabel));
    const DescriptionAmends::SetResult result = amends_.set(p, index, o, cpText, cpLabel, group, mode);
    mbedtls_platform_zeroize(cpText, sizeof(cpText));
    mbedtls_platform_zeroize(cpLabel, sizeof(cpLabel));
    switch (result) {
        case DescriptionAmends::SetResult::OK:      return HOST_OK;
        case DescriptionAmends::SetResult::INVALID: return HOST_ERR_INVALID_ARG;
        case DescriptionAmends::SetResult::FULL:    return HOST_ERR_NO_MEMORY;
    }
    return HOST_ERR_GENERIC;
}

int PluginDescription::commit(OwnsLayer owns) {
    cdc::ui::ViewStack::Guard guard(LOCK_TIMEOUT_MS);
    if (!guard.held()) return HOST_ERR_BUSY;
    const cdc::ui::IView* layer = layer_;
    const bool bound = layer && owns(layer) && cdc::ui::ViewStack::instance().contains(layer);
    if (bound) cdc::ui::AmendedDescriptions::bind(layer, amends_);
    reset();
    return bound ? HOST_OK : HOST_ERR_NOT_FOUND;
}

int PluginDescription::announce(OwnsLayer owns, const char* text, uint32_t nowMs) {
    if (!text || !text[0] || !fits(text, HOST_UI_ANNOUNCE_MAX)) return HOST_ERR_INVALID_ARG;
    const cdc::ui::IView* layer = nullptr;
    if (const int rc = ownTop(owns, &layer); rc != HOST_OK) return rc;
    if (announced_ && nowMs - lastAnnounceMs_ < HOST_UI_ANNOUNCE_INTERVAL_MS) return HOST_ERR_BUSY;
    announced_ = true;
    lastAnnounceMs_ = nowMs;
    char cp[HOST_UI_ANNOUNCE_MAX + 1];
    cdc::core::cp437::fromUtf8(text, cp, sizeof(cp));
    cdc::ui::A11yAnnouncer::instance().announce(cp, layer);
    mbedtls_platform_zeroize(cp, sizeof(cp));
    return HOST_OK;
}

void PluginDescription::nameLayer(const cdc::ui::IView* layer, const char* utf8Name) {
    cdc::ui::ViewStack::Guard guard(LOCK_TIMEOUT_MS);
    if (!guard.held()) return;
    LayerName* entry = &names_[0];
    if (layer) {
        entry = &names_[NAMED_LAYERS - 1];
        for (uint8_t i = 1; i < NAMED_LAYERS; ++i) {
            if (names_[i].layer == layer || !names_[i].layer) {
                entry = &names_[i];
                break;
            }
        }
    }
    entry->layer = layer;
    cdc::core::cp437::displaySafe(utf8Name, entry->name, sizeof(entry->name));
}

const char* PluginDescription::nameOf(const cdc::ui::IView* layer) {
    const PluginDescription& self = instance();
    for (uint8_t i = 1; i < NAMED_LAYERS; ++i) {
        if (self.names_[i].layer == layer) return self.names_[i].name;
    }
    return self.names_[0].name;
}

}  // namespace cdc::plugin_manager
