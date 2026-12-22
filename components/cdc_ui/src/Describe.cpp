/**
 * \file Describe.cpp
 * \brief The default view description and the line-wise report of a text.
 */

#include "cdc_ui/DescribeSink.h"
#include "cdc_ui/IView.h"
#include "cdc_ui/TextCapture.h"
#include "cdc_core/StringUtils.h"
#include "mbedtls/platform_util.h"

#include <algorithm>
#include <cstring>

namespace cdc::ui {

/// describeLines() calls running, the nesting level of the next one.
static uint8_t s_runLevel = 0;

void IView::describe(IDescribeSink& sink, DescribeDetail detail) const {
    describeCaptured(sink, detail);
}

void IView::describeCaptured(IDescribeSink& sink, DescribeDetail detail, LineAmend amend,
                             const void* ctx) const {
    TextCapture::instance().describe(*this, sink, detail, amend, ctx);
}

namespace {

/** \brief Kept lines of one describeLines() call, joined in a run buffer of the text capture. */
class Run {
public:
    explicit Run(char* buf) : buf_(buf) { buf_[0] = '\0'; }
    ~Run() { mbedtls_platform_zeroize(buf_, TextCapture::TEXT_CAP); }
    Run(const Run&) = delete;
    Run& operator=(const Run&) = delete;

    /** \brief Appends \p len bytes of a line and its '\n'; a line that does not fit is left out. */
    void append(const char* line, size_t len) {
        if (used_ + len + 2 > TextCapture::TEXT_CAP) return;
        std::memcpy(buf_ + used_, line, len);
        buf_[used_ + len] = '\n';
        buf_[used_ + len + 1] = '\0';
        used_ += len + 1;
    }

    /** \brief Reports the kept lines as one text() and starts a new run. */
    void flush(IDescribeSink& sink) {
        if (used_) sink.text(buf_);
        used_ = 0;
        buf_[0] = '\0';
    }

    /** \brief Holds \p len bytes of \p line alone, terminated; the run must be empty. */
    const char* hold(const char* line, size_t len) {
        const size_t n = std::min(len, TextCapture::TEXT_CAP - 1);
        std::memcpy(buf_, line, n);
        buf_[n] = '\0';
        return buf_;
    }

private:
    char* buf_;
    size_t used_ = 0;
};

}  // namespace

LineAmendment spellShownLine(const char* line, size_t len, const void* ctx) {
    const auto* v = static_cast<const ShownValue*>(ctx);
    if (!v->shown[0] || len != strlen(v->shown) || strncmp(line, v->shown, len) != 0) return {};
    const size_t chars = strlen(v->value ? v->value : v->shown);
    return {LineAmendment::Kind::SPELL, v->value, static_cast<uint8_t>((chars + 1) / 2)};
}

/// Separator between a label and its value in a text.
static constexpr char LABEL_SEPARATOR[] = ": ";

/** \brief Whether \p line starts with \p label and LABEL_SEPARATOR. */
static bool startsWithLabel(const char* line, size_t len, const char* label) {
    const size_t n = strlen(label);
    const size_t sep = sizeof(LABEL_SEPARATOR) - 1;
    return len >= n + sep && strncmp(line, label, n) == 0 && strncmp(line + n, LABEL_SEPARATOR, sep) == 0;
}

LineAmendment spellLabeledLine(const char* line, size_t len, const void* ctx) {
    const auto* v = static_cast<const LabeledValue*>(ctx);
    if (startsWithLabel(line, len, v->label)) {
        return {LineAmendment::Kind::SPELL, v->value, v->group, v->label, v->mode};
    }
    const size_t breaks = static_cast<size_t>(std::count(v->value, v->value + strlen(v->value), '\n'));
    if (breaks == 0) return {};
    bool after = false;  // the line comes after the label line
    size_t linesAfter = 0;
    core::forEachLine(v->text, [&](const char* l, size_t n) {
        if (l == line) return false;
        if (after) ++linesAfter;
        if (startsWithLabel(l, n, v->label)) {
            after = true;
            linesAfter = 0;
        }
        return true;
    });
    if (after && linesAfter < breaks) return {LineAmendment::Kind::DROP};
    return {};
}

void describeLines(IDescribeSink& sink, const char* text, LineAmend amend, const void* ctx) {
    if (!amend) {
        if (text && *text) sink.text(text);
        return;
    }
    char* buf = TextCapture::instance().runBuffer(s_runLevel);
    if (!buf) return;
    ++s_runLevel;
    {
        Run run(buf);
        core::forEachLine(text, [&](const char* line, size_t len) {
            const LineAmendment a = amend(line, len, ctx);
            switch (a.kind) {
                case LineAmendment::Kind::KEEP:
                    run.append(line, len);
                    break;
                case LineAmendment::Kind::REPLACE:
                    if (a.text) run.append(a.text, strlen(a.text));
                    break;
                case LineAmendment::Kind::SPELL:
                    run.flush(sink);
                    sink.spelled(a.label, a.text ? a.text : run.hold(line, len), a.group, a.mode);
                    run.flush(sink);
                    break;
                case LineAmendment::Kind::DROP:
                    break;
            }
            return true;
        });
        run.flush(sink);
    }
    --s_runLevel;
}

}  // namespace cdc::ui
