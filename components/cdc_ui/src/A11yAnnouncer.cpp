/**
 * \file A11yAnnouncer.cpp
 * \brief Diff-based speech output announcements of the top layer.
 */

#include "cdc_ui/A11yAnnouncer.h"
#include "cdc_ui/A11yStatus.h"
#include "cdc_ui/DescriptionAmends.h"
#include "cdc_ui/I18n.h"
#include "cdc_ui/TextCapture.h"
#include "cdc_ui/TextDescribeSink.h"
#include "cdc_ui/ViewStack.h"
#include "cdc_core/Hash.h"
#include "cdc_core/StringUtils.h"
#include "cdc_core/WipedPsram.h"
#include "cdc_log.h"
#include "mbedtls/platform_util.h"

#include <algorithm>
#include <cstdio>
#include <cstring>

namespace cdc::ui {

static const char* TAG = "A11y";

/// Longest wait for the stack mutex outside a render pass.
static constexpr uint32_t LOCK_TIMEOUT_MS = 200;
/// Bytes of one FOCUS description.
static constexpr size_t FOCUS_CAP = 256;

/** \brief The announcer's text while it is enabled, in PSRAM. */
struct A11yAnnouncer::Buffers {
    char pending[TEXT_CAP];  ///< Waiting announcements, UTF-8 lines.
    char focus[FOCUS_CAP];   ///< FOCUS description of the current render pass, wiped after use.
};

/** \brief Hashes role and title of a view: what tells one layer from another. */
class HeaderSink : public NullDescribeSink {
public:
    uint32_t hash() const { return hash_; }

    void role(DescribeRole r) override { hash_ = core::hash::fnv1a_mix(hash_, &r, sizeof(r)); }
    void title(const char* s) override {
        if (s) hash_ = core::hash::fnv1a_mix(hash_, s, strlen(s));
    }

private:
    uint32_t hash_ = core::hash::FNV1A_32_OFFSET_BASIS;
};

/**
 * \brief Passes on the short form of a description: title, role with count,
 *        the focused entry, values and the first text line.
 */
class ShortSink : public NullDescribeSink {
public:
    explicit ShortSink(IDescribeSink& out) : out_(out) {}

    void role(DescribeRole r) override { out_.role(r); }
    void title(const char* s) override { out_.title(s); }
    void text(const char* s) override {
        if (textSeen_ || !s) return;
        textSeen_ = true;
        core::forEachLine(s, [this](const char* line, size_t len) {
            if (line[len] == '\0') {
                out_.text(line);
                return false;
            }
            char first[LINE_LEN];
            const size_t n = std::min(len, sizeof(first) - 1);
            std::memcpy(first, line, n);
            first[n] = '\0';
            out_.text(first);
            mbedtls_platform_zeroize(first, sizeof(first));
            return false;
        });
    }
    void focus(uint16_t index, uint16_t count) override {
        focusIndex_ = index;
        out_.focus(index, count);
    }
    void item(uint16_t index, const char* label, const ItemState& st) override {
        if (index == focusIndex_) out_.item(index, label, st);
    }
    void value(const char* s) override { out_.value(s); }
    void spelled(const char* label, const char* s, uint8_t group, SpellMode mode) override {
        out_.spelled(label, s, group, mode);
    }

private:
    /// Bytes of the first text line, terminator included.
    static constexpr size_t LINE_LEN = 128;

    IDescribeSink& out_;
    uint16_t focusIndex_ = 0;
    bool textSeen_ = false;
};

A11yAnnouncer& A11yAnnouncer::instance() {
    static A11yAnnouncer announcer;
    return announcer;
}

void A11yAnnouncer::prefixOf(const IView& view, bool withKind, char (&out)[PREFIX_CAP]) const {
    size_t n = 0;
    out[0] = '\0';
    if (view.isPluginOwned()) {
        const PluginNameOf nameOf = pluginNameOf_.load();
        const char* name = nameOf ? nameOf(&view) : nullptr;
        const int len = snprintf(out, sizeof(out), tr("core.a11y_plugin"), name && *name ? name : "?");
        n = len > 0 ? std::min(static_cast<size_t>(len), sizeof(out) - 1) : 0;
    }
    if (!withKind) return;
    const char* kind = view.isConfirmation() ? tr("core.a11y_question") : view.isNotice() ? tr("core.a11y_notice") : "";
    snprintf(out + n, sizeof(out) - n, "%s", kind);
}

size_t A11yAnnouncer::describeLayer(const IView& view, bool shortForm, char* out, size_t cap) const {
    char prefix[PREFIX_CAP];
    prefixOf(view, true, prefix);
    TextDescribeSink sink(out, cap, DescribeDetail::FULL);
    sink.prefix(prefix);
    if (shortForm) {
        ShortSink shortSink(sink);
        describeView(view, shortSink, DescribeDetail::FULL);
    } else {
        describeView(view, sink, DescribeDetail::FULL);
    }
    return sink.size();
}

void A11yAnnouncer::freeBuffers() {
    core::WipingCapsDeleter<Buffers>{}(buffers_);
    buffers_ = nullptr;
}

void A11yAnnouncer::wipePending() {
    if (buffers_) mbedtls_platform_zeroize(buffers_->pending, sizeof(buffers_->pending));
    pendingLen_ = 0;
}

template <typename Compose>
void A11yAnnouncer::append(Compose compose) {
    char* pending = buffers_->pending;
    size_t n = compose(pending + pendingLen_, TEXT_CAP - pendingLen_);
    if (pendingLen_ + n + 1 >= TEXT_CAP && pendingLen_ > 0) {
        wipePending();
        n = compose(pending, TEXT_CAP);
    }
    pendingLen_ += n;
}

void A11yAnnouncer::queue(const IView& top, bool shortForm) {
    append([&](char* out, size_t cap) { return describeLayer(top, shortForm, out, cap); });
}

void A11yAnnouncer::update(const IView* top, bool entered, bool resumed) {
    const bool input = inputSeen_.exchange(false);
    const bool requested = focusRequested_.exchange(false);
    const bool forced = focusForced_.exchange(false);
    if (!enabled() || !top) return;

    HeaderSink header;
    describeView(*top, header, DescribeDetail::FULL);
    char* focusText = buffers_->focus;
    char prefix[PREFIX_CAP];
    prefixOf(*top, true, prefix);
    TextDescribeSink focus(focusText, FOCUS_CAP, DescribeDetail::FOCUS);
    focus.prefix(prefix);
    describeView(*top, focus, DescribeDetail::FOCUS);
    const uint32_t focusHash = core::hash::fnv1a_mix(core::hash::FNV1A_32_OFFSET_BASIS, focusText, focus.size());
    const bool changed = focus.size() > 0 && (forced || (focusHash != focusHash_ && (input || requested)));

    const bool newLayer = entered || resumed || top != lastTop_ || header.hash() != lastHeader_;
    if (newLayer) drawnTop_ = nullptr;
    if (newLayer || (changed && focus.overflowed())) {
        lastTop_ = top;
        lastHeader_ = header.hash();
        queue(*top, resumed && !entered);
    } else if (changed) {
        append([&](char* out, size_t cap) {
            const size_t n = std::min(focus.size(), cap - 1);
            std::memcpy(out, focusText, n);
            out[n] = '\0';
            return n;
        });
    }
    focusHash_ = focusHash;
    mbedtls_platform_zeroize(focusText, FOCUS_CAP);
}

void A11yAnnouncer::repeatFocus() { focusForced_.store(true); }

void A11yAnnouncer::noteDrawn(const IView* top) {
    if (top == drawnTop_) return;
    drawnTop_ = top;
    focusRequested_.store(true);
}

void A11yAnnouncer::repeat(bool withStatus) {
    repeatCount_.fetch_add(1);
    ViewStack::Guard guard(LOCK_TIMEOUT_MS);
    if (!guard.held() || !enabled()) return;
    if (const IView* top = ViewStack::instance().topLayer()) queue(*top, false);
    if (!withStatus) return;
    char status[a11y::STATUS_LINE_CAP];
    a11y::statusLine(status, sizeof(status));
    appendText(status, nullptr);
}

void A11yAnnouncer::forget(const IView* layer) {
    if (layer != lastTop_) return;
    lastTop_ = nullptr;
    lastHeader_ = 0;
    focusHash_ = 0;
}

void A11yAnnouncer::appendText(const char* line, const char* prefix) {
    append([line, prefix](char* out, size_t cap) {
        TextDescribeSink sink(out, cap, DescribeDetail::FULL);
        if (prefix) sink.prefix(prefix);
        sink.text(line);
        return sink.size();
    });
}

void A11yAnnouncer::announce(const char* line, const IView* source) {
    ViewStack::Guard guard(LOCK_TIMEOUT_MS);
    if (!guard.held() || !enabled() || !line) return;
    char prefix[PREFIX_CAP] = "";
    if (source) prefixOf(*source, false, prefix);
    appendText(line, prefix);
}

void A11yAnnouncer::setEnabled(bool on) {
    wanted_.store(on);
    sync();
}

void A11yAnnouncer::sync() {
    const bool on = wanted_.load();
    if (on == enabled()) return;
    ViewStack::Guard guard(LOCK_TIMEOUT_MS);
    if (!guard.held()) return;
    wipePending();
    lastTop_ = nullptr;
    lastHeader_ = 0;
    focusHash_ = 0;
    if (!on) {
        enabled_.store(false, std::memory_order_release);
        TextCapture::instance().setEnabled(false);
        freeBuffers();
        return;
    }
    buffers_ = core::wipedPsramAlloc<Buffers>().release();
    if (!buffers_ || !TextCapture::instance().setEnabled(true)) {
        LOG_E(TAG, "No memory for the speech output");
        freeBuffers();
        TextCapture::instance().setEnabled(false);
        wanted_.store(false);
        return;
    }
    enabled_.store(true, std::memory_order_release);
    ViewStack::instance().requestRepaint();
}

size_t A11yAnnouncer::take(char* out, size_t cap) {
    if (!out || cap == 0) return 0;
    ViewStack::Guard guard(LOCK_TIMEOUT_MS);
    if (!guard.held() || pendingLen_ == 0) return 0;
    const size_t n = pendingLen_ < cap ? pendingLen_ : cap - 1;
    std::memcpy(out, buffers_->pending, n);
    out[n] = '\0';
    wipePending();
    return n;
}

size_t A11yAnnouncer::show(char* out, size_t cap) {
    if (!out || cap == 0) return 0;
    out[0] = '\0';
    ViewStack::Guard guard(LOCK_TIMEOUT_MS);
    if (!guard.held()) return 0;
    TextCapture& capture = TextCapture::instance();
    const bool onDemand = !capture.enabled();
    if (onDemand) {
        capture.setEnabled(true);
        ViewStack::instance().requestRepaint();
        ViewStack::instance().render(true);
    }
    const IView* top = ViewStack::instance().topLayer();
    const size_t n = top ? describeLayer(*top, false, out, cap) : 0;
    if (onDemand) capture.setEnabled(false);
    return n;
}

}  // namespace cdc::ui
