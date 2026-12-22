/**
 * \file DescriptionRecorder.h
 * \brief Describe sink that keeps a description for reading and replay: the
 *        getter of a view's default description.
 */

#pragma once

#include "cdc_ui/DescribeSink.h"

#include <cstddef>
#include <cstdint>

namespace cdc::ui {

/**
 * \brief Records every call of a description in order, with copies of its
 *        strings, so it can be read (structured fields and captured lines)
 *        and then replayed into another sink, amended or not.
 *
 * Calls past ENTRY_CAP entries or STRING_CAP string bytes are dropped and
 * overflowed() reports true. clear() wipes the copies.
 */
class DescriptionRecorder : public IDescribeSink {
public:
    static constexpr size_t ENTRY_CAP = 64;
    static constexpr size_t STRING_CAP = 2048;

    /** \brief The sink call an entry records. */
    enum class Kind : uint8_t {
        ROLE, TITLE, TEXT, FOCUS, ITEM, VALUE, SPELLED, KEYS,
#if FEATURE_AGENT_DEBUG
        FIELD, FLAG, FIELD_STR,
#endif
    };

    /** \brief One recorded call; strings point into the recorder. */
    struct Entry {
        Kind kind;
        DescribeRole role;
        uint16_t index;     ///< focus() and item() index.
        uint16_t count;     ///< focus() count, spelled() group.
        int32_t number;     ///< field() value, flag() as 0 or 1.
        const char* key;    ///< Debug field key (a literal of the view), else nullptr.
        const char* text;   ///< String argument, nullptr if none.
        const char* label;  ///< spelled() label, nullptr if none.
        SpellMode mode;     ///< spelled() mode.
        ItemState state;    ///< item() state; its alt and id point into the recorder.
    };

    DescriptionRecorder() = default;
    ~DescriptionRecorder() override { clear(); }
    DescriptionRecorder(const DescriptionRecorder&) = delete;
    DescriptionRecorder& operator=(const DescriptionRecorder&) = delete;

    size_t size() const { return count_; }
    const Entry& at(size_t i) const { return entries_[i]; }
    bool overflowed() const { return overflow_; }

    /** \brief Sends every recorded call to \p sink in order. */
    void replay(IDescribeSink& sink) const;

    /** \brief Wipes the recorded strings and entries. */
    void clear();

    void role(DescribeRole r) override;
    void title(const char* s) override;
    void text(const char* s) override;
    void focus(uint16_t index, uint16_t count) override;
    void item(uint16_t index, const char* label, const ItemState& st) override;
    void value(const char* s) override;
    void spelled(const char* label, const char* s, uint8_t group, SpellMode mode) override;
    void keys(const char* footerHint) override;
#if FEATURE_AGENT_DEBUG
    void field(const char* key, int32_t v) override;
    void flag(const char* key, bool v) override;
    void fieldStr(const char* key, const char* s) override;
#endif

private:
    Entry* add(Kind kind);
    const char* copy(const char* s);

    Entry entries_[ENTRY_CAP] = {};
    char strings_[STRING_CAP] = {};
    size_t count_ = 0;
    size_t used_ = 0;
    bool overflow_ = false;
};

}  // namespace cdc::ui
