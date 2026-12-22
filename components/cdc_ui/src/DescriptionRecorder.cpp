/**
 * \file DescriptionRecorder.cpp
 * \brief Recorded view description for reading and replay.
 */

#include "cdc_ui/DescriptionRecorder.h"
#include "mbedtls/platform_util.h"

#include <cstring>

namespace cdc::ui {

DescriptionRecorder::Entry* DescriptionRecorder::add(Kind kind) {
    if (count_ >= ENTRY_CAP) {
        overflow_ = true;
        return nullptr;
    }
    Entry& e = entries_[count_++];
    e = Entry{};
    e.kind = kind;
    return &e;
}

const char* DescriptionRecorder::copy(const char* s) {
    if (!s) return nullptr;
    const size_t n = strlen(s) + 1;
    if (used_ + n > STRING_CAP) {
        overflow_ = true;
        return nullptr;
    }
    char* out = strings_ + used_;
    std::memcpy(out, s, n);
    used_ += n;
    return out;
}

void DescriptionRecorder::clear() {
    mbedtls_platform_zeroize(strings_, sizeof(strings_));
    mbedtls_platform_zeroize(entries_, sizeof(entries_));
    count_ = 0;
    used_ = 0;
    overflow_ = false;
}

void DescriptionRecorder::role(DescribeRole r) {
    if (Entry* e = add(Kind::ROLE)) e->role = r;
}

void DescriptionRecorder::title(const char* s) {
    if (Entry* e = add(Kind::TITLE)) e->text = copy(s);
}

void DescriptionRecorder::text(const char* s) {
    if (Entry* e = add(Kind::TEXT)) e->text = copy(s);
}

void DescriptionRecorder::focus(uint16_t index, uint16_t count) {
    if (Entry* e = add(Kind::FOCUS)) {
        e->index = index;
        e->count = count;
    }
}

void DescriptionRecorder::item(uint16_t index, const char* label, const ItemState& st) {
    if (Entry* e = add(Kind::ITEM)) {
        e->index = index;
        e->text = copy(label);
        e->state = st;
        e->state.alt = copy(st.alt);
        e->state.id = copy(st.id);
    }
}

void DescriptionRecorder::value(const char* s) {
    if (Entry* e = add(Kind::VALUE)) e->text = copy(s);
}

void DescriptionRecorder::spelled(const char* label, const char* s, uint8_t group, SpellMode mode) {
    if (Entry* e = add(Kind::SPELLED)) {
        e->label = copy(label);
        e->text = copy(s);
        e->count = group;
        e->mode = mode;
    }
}

void DescriptionRecorder::keys(const char* footerHint) {
    if (Entry* e = add(Kind::KEYS)) e->text = copy(footerHint);
}

#if FEATURE_AGENT_DEBUG
void DescriptionRecorder::field(const char* key, int32_t v) {
    if (Entry* e = add(Kind::FIELD)) {
        e->key = key;
        e->number = v;
    }
}

void DescriptionRecorder::flag(const char* key, bool v) {
    if (Entry* e = add(Kind::FLAG)) {
        e->key = key;
        e->number = v ? 1 : 0;
    }
}

void DescriptionRecorder::fieldStr(const char* key, const char* s) {
    if (Entry* e = add(Kind::FIELD_STR)) {
        e->key = key;
        e->text = copy(s);
    }
}
#endif

void DescriptionRecorder::replay(IDescribeSink& sink) const {
    for (size_t i = 0; i < count_; ++i) {
        const Entry& e = entries_[i];
        switch (e.kind) {
            case Kind::ROLE:      sink.role(e.role); break;
            case Kind::TITLE:     sink.title(e.text); break;
            case Kind::TEXT:      sink.text(e.text); break;
            case Kind::FOCUS:     sink.focus(e.index, e.count); break;
            case Kind::ITEM:      sink.item(e.index, e.text, e.state); break;
            case Kind::VALUE:     sink.value(e.text); break;
            case Kind::SPELLED:   sink.spelled(e.label, e.text, static_cast<uint8_t>(e.count), e.mode); break;
            case Kind::KEYS:      sink.keys(e.text); break;
#if FEATURE_AGENT_DEBUG
            case Kind::FIELD:     sink.field(e.key, e.number); break;
            case Kind::FLAG:      sink.flag(e.key, e.number != 0); break;
            case Kind::FIELD_STR: sink.fieldStr(e.key, e.text); break;
#endif
        }
    }
}

}  // namespace cdc::ui
