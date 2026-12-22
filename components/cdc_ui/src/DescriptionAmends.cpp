/**
 * \file DescriptionAmends.cpp
 * \brief Amended layer descriptions and the single entry point that
 *        describes a layer.
 */

#include "cdc_ui/DescriptionAmends.h"
#include "cdc_ui/IView.h"
#include "cdc_core/StringUtils.h"
#include "esp_attr.h"
#include "mbedtls/platform_util.h"

#include <cstring>
#include <initializer_list>

namespace cdc::ui {

/// Bytes of the FULL body lines a FOCUS description looks its lines up in.
static constexpr size_t BODY_CAP = 2048;

/// FULL body lines of the layer described in FOCUS, wiped after use.
EXT_RAM_BSS_ATTR static char s_fullLines[BODY_CAP];

namespace {

/** \brief One layer and its amendments. */
struct Binding {
    const IView* view;
    uint32_t lastUse;
    DescriptionAmends amends;
};

EXT_RAM_BSS_ATTR Binding s_bindings[AmendedDescriptions::SLOTS];
uint32_t s_useCounter = 0;

/** \brief Collects the body text of a description, line-numbered, into s_fullLines. */
class BodyCollector : public NullDescribeSink {
public:
    BodyCollector() { s_fullLines[0] = '\0'; }

    void text(const char* s) override { len_ = DescriptionAmends::bodyLines(s_fullLines, BODY_CAP, len_, s); }

private:
    size_t len_ = 0;
};

}  // namespace

/**
 * \brief Passes a description on with the rules of a DescriptionAmends
 *        applied.
 */
class AmendSink : public IDescribeSink {
public:
    using Part = DescriptionAmends::Part;
    using Op = DescriptionAmends::Op;
    using Rule = DescriptionAmends::Rule;

    AmendSink(const DescriptionAmends& amends, IDescribeSink& out, DescribeDetail detail)
        : amends_(amends), out_(out), full_(detail == DescribeDetail::FULL) {}

    /** \brief Reports what the rules add and the layer did not report. */
    void finish() { flushTail(); }

    void role(DescribeRole r) override {
        flushHead();
        out_.role(r);
    }
    void title(const char* s) override {
        titleDone_ = true;
        apply(amends_.find(Part::TITLE, DescriptionAmends::NO_LINE), s, &IDescribeSink::title);
    }
    void text(const char* s) override;
    void focus(uint16_t index, uint16_t count) override {
        flushHead();
        out_.focus(index, count);
    }
    void item(uint16_t index, const char* label, const ItemState& st) override {
        flushHead();
        out_.item(index, label, st);
    }
    void value(const char* s) override {
        flushHead();
        valueDone_ = true;
        apply(amends_.find(Part::VALUE, DescriptionAmends::NO_LINE), s, &IDescribeSink::value);
    }
    void spelled(const char* label, const char* s, uint8_t group, SpellMode mode) override {
        flushHead();
        out_.spelled(label, s, group, mode);
    }
    void keys(const char* footerHint) override {
        flushTail();
        out_.keys(footerHint);
    }
#if FEATURE_AGENT_DEBUG
    void field(const char* key, int32_t v) override { out_.field(key, v); }
    void flag(const char* key, bool v) override { out_.flag(key, v); }
    void fieldStr(const char* key, const char* s) override { out_.fieldStr(key, s); }
#endif

private:
    using Emit = void (IDescribeSink::*)(const char*);

    static LineAmendment amendLine(const char* line, size_t len, const void* ctx);

    /** \brief Reports \p s through \p rule: as is without one. */
    void apply(const Rule* rule, const char* s, Emit emit) {
        if (!rule) {
            (out_.*emit)(s);
            return;
        }
        const char* text = amends_.str(rule->text);
        switch (rule->op) {
            case Op::REPLACE: (out_.*emit)(text ? text : ""); break;
            case Op::DROP:    break;
            case Op::SPELL:
                if (text || s) out_.spelled(amends_.str(rule->label), text ? text : s, rule->group, rule->mode);
                break;
        }
    }

    /** \brief In FULL, the title the rules give and the layer did not report, first. */
    void flushHead() {
        if (!full_ || titleDone_) return;
        titleDone_ = true;
        if (const Rule* rule = amends_.find(Part::TITLE, DescriptionAmends::NO_LINE)) {
            apply(rule, nullptr, &IDescribeSink::title);
        }
    }

    /**
     * \brief In FULL, the body, value and alt text the rules give and the
     *        layer did not report; in FOCUS, the alt text its commit changed.
     */
    void flushTail() {
        if (tailDone_) return;
        tailDone_ = true;
        const Rule* alt = amends_.find(Part::ALT, DescriptionAmends::NO_LINE);
        const bool altShown = alt && alt->op == Op::REPLACE;
        if (!full_) {
            if (altShown && amends_.altChanged_) out_.text(amends_.str(alt->text));
            return;
        }
        flushHead();
        const Rule* body = amends_.find(Part::TEXT, DescriptionAmends::NO_LINE);
        if (!textDone_ && body && body->op == Op::REPLACE) out_.text(amends_.str(body->text));
        const Rule* value = amends_.find(Part::VALUE, DescriptionAmends::NO_LINE);
        if (!valueDone_ && value) apply(value, nullptr, &IDescribeSink::value);
        if (altShown) out_.text(amends_.str(alt->text));
    }

    /** \brief FULL index of a FOCUS line, by its text among s_fullLines. */
    static uint16_t fullIndex(const char* line, size_t len) {
        uint16_t index = 0;
        uint16_t found = DescriptionAmends::NO_LINE;
        core::forEachLine(s_fullLines, [&](const char* full, size_t n) {
            if (n == len && strncmp(full, line, n) == 0) {
                found = index;
                return false;
            }
            ++index;
            return true;
        });
        return found;
    }

    const DescriptionAmends& amends_;
    IDescribeSink& out_;
    bool full_;
    bool titleDone_ = false;
    bool textDone_ = false;
    bool valueDone_ = false;
    bool tailDone_ = false;
    mutable uint16_t line_ = 0;  ///< FULL index of the next body line.
};

void AmendSink::text(const char* s) {
    flushHead();
    if (const Rule* body = amends_.find(Part::TEXT, DescriptionAmends::NO_LINE)) {
        if (body->op == Op::REPLACE && !textDone_) out_.text(amends_.str(body->text));
        textDone_ = true;
        return;
    }
    textDone_ = true;
    if (!s || !amends_.hasLineRules()) {
        out_.text(s);
        return;
    }
    describeLines(out_, s, &AmendSink::amendLine, this);
}

LineAmendment AmendSink::amendLine(const char* line, size_t len, const void* ctx) {
    const auto* self = static_cast<const AmendSink*>(ctx);
    const uint16_t index = self->full_ ? self->line_++ : fullIndex(line, len);
    const Rule* rule = index == DescriptionAmends::NO_LINE ? nullptr : self->amends_.find(Part::LINE, index);
    if (!rule) return {};
    const char* text = self->amends_.str(rule->text);
    switch (rule->op) {
        case Op::REPLACE: return {LineAmendment::Kind::REPLACE, text};
        case Op::DROP:    return {LineAmendment::Kind::DROP};
        case Op::SPELL:
            return {LineAmendment::Kind::SPELL, text, rule->group, self->amends_.str(rule->label), rule->mode};
    }
    return {};
}

size_t DescriptionAmends::bodyLines(char* out, size_t cap, size_t len, const char* text) {
    if (!out || cap == 0) return 0;
    core::forEachLine(text, [&](const char* line, size_t n) {
        if (len + n + 2 > cap) return false;
        std::memcpy(out + len, line, n);
        out[len + n] = '\n';
        len += n + 1;
        return true;
    });
    out[len < cap ? len : cap - 1] = '\0';
    return len;
}

const DescriptionAmends::Rule* DescriptionAmends::find(Part part, uint16_t line) const {
    for (size_t i = 0; i < count_; ++i) {
        if (rules_[i].part == part && rules_[i].line == line) return &rules_[i];
    }
    return nullptr;
}

bool DescriptionAmends::hasLineRules() const {
    for (size_t i = 0; i < count_; ++i) {
        if (rules_[i].part == Part::LINE) return true;
    }
    return false;
}

uint16_t DescriptionAmends::copy(const char* s) {
    if (!s) return 0;
    const size_t n = strlen(s) + 1;
    std::memcpy(strings_ + used_, s, n);
    used_ += n;
    return static_cast<uint16_t>(used_ - n + 1);
}

void DescriptionAmends::remove(size_t drop) {
    const Rule& rule = rules_[drop];
    const uint16_t first = rule.text ? rule.text : rule.label;
    if (first) {
        const size_t start = first - 1;
        size_t bytes = 0;
        for (uint16_t ref : {rule.text, rule.label}) {
            if (ref) bytes += strlen(str(ref)) + 1;
        }
        std::memmove(strings_ + start, strings_ + start + bytes, used_ - start - bytes);
        used_ -= bytes;
        mbedtls_platform_zeroize(strings_ + used_, bytes);
        for (size_t i = 0; i < count_; ++i) {
            for (uint16_t* ref : {&rules_[i].text, &rules_[i].label}) {
                if (*ref > first) *ref = static_cast<uint16_t>(*ref - bytes);
            }
        }
    }
    for (size_t i = drop + 1; i < count_; ++i) rules_[i - 1] = rules_[i];
    --count_;
    rules_[count_] = Rule{};
}

DescriptionAmends::SetResult DescriptionAmends::set(Part part, uint16_t line, Op op, const char* text,
                                                    const char* label, uint8_t group, SpellMode mode) {
    if (text && !*text) text = nullptr;
    if (label && !*label) label = nullptr;
    if (part == Part::LINE) {
        if (line == NO_LINE) return SetResult::INVALID;
    } else {
        line = NO_LINE;
    }
    const bool bodyOrAlt = part == Part::TEXT || part == Part::ALT;
    if (bodyOrAlt && (op == Op::SPELL || (op == Op::REPLACE && !text))) return SetResult::INVALID;
    if (op != Op::SPELL) label = nullptr;
    if (op == Op::DROP) text = nullptr;

    const Rule* old = find(part, line);
    size_t freed = 0;
    if (old) {
        for (uint16_t ref : {old->text, old->label}) {
            if (ref) freed += strlen(str(ref)) + 1;
        }
    }
    const size_t need = (text ? strlen(text) + 1 : 0) + (label ? strlen(label) + 1 : 0);
    if ((old ? count_ - 1 : count_) >= MAX_RULES || used_ - freed + need > STRING_CAP) return SetResult::FULL;
    if (old) remove(static_cast<size_t>(old - rules_));

    Rule& rule = rules_[count_++];
    rule = Rule{part, op, mode, group, line, 0, 0};
    rule.text = copy(text);
    rule.label = copy(label);
    return SetResult::OK;
}

void DescriptionAmends::clear() {
    mbedtls_platform_zeroize(strings_, sizeof(strings_));
    mbedtls_platform_zeroize(rules_, sizeof(rules_));
    count_ = 0;
    used_ = 0;
    altChanged_ = false;
}

void DescriptionAmends::describe(const IView& view, IDescribeSink& sink, DescribeDetail detail) const {
    const bool lookup = detail == DescribeDetail::FOCUS && hasLineRules();
    if (lookup) {
        BodyCollector collector;
        view.describe(collector, DescribeDetail::FULL);
    }
    AmendSink amend(*this, sink, detail);
    view.describe(amend, detail);
    amend.finish();
    if (lookup) mbedtls_platform_zeroize(s_fullLines, sizeof(s_fullLines));
}

const char* DescriptionAmends::altText() const {
    const Rule* alt = find(Part::ALT, NO_LINE);
    return alt && alt->op == Op::REPLACE ? str(alt->text) : nullptr;
}

void AmendedDescriptions::bind(const IView* view, const DescriptionAmends& amends) {
    if (!view) return;
    if (amends.empty()) {
        forget(view);
        return;
    }
    Binding* slot = &s_bindings[0];
    for (Binding& b : s_bindings) {
        if (b.view == view) {
            slot = &b;
            break;
        }
        if (b.lastUse < slot->lastUse) slot = &b;
    }
    const char* before = slot->view == view ? slot->amends.altText() : nullptr;
    const char* after = amends.altText();
    const bool altChanged = after && (!before || strcmp(before, after) != 0);
    slot->amends.clear();
    slot->view = view;
    slot->amends = amends;
    slot->amends.altChanged_ = altChanged;
    slot->lastUse = ++s_useCounter;
}

void AmendedDescriptions::forget(const IView* view) {
    for (Binding& b : s_bindings) {
        if (view && b.view == view) {
            b.amends.clear();
            b.view = nullptr;
            b.lastUse = 0;
        }
    }
}

const DescriptionAmends* AmendedDescriptions::find(const IView* view) {
    for (const Binding& b : s_bindings) {
        if (view && b.view == view) return &b.amends;
    }
    return nullptr;
}

void describeView(const IView& view, IDescribeSink& sink, DescribeDetail detail) {
    if (const DescriptionAmends* amends = AmendedDescriptions::find(&view)) {
        amends->describe(view, sink, detail);
    } else {
        view.describe(sink, detail);
    }
}

}  // namespace cdc::ui
