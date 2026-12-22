/**
 * \file JsonDescribeSink.h
 * \brief Describe sink of the agent debug interface (DBG VIEW).
 */

#pragma once

#include "cdc_ui/DescribeSink.h"
#include "cdc_core/JsonWriter.h"

#include <cstddef>

namespace cdc::ui {

/**
 * \brief Writes a view description as fields of an open JSON object.
 *
 * Keys: `role`, `title`, `text`, `sel` and `count` (focus()), `items` (the
 * entries on screen, each with `label` and optionally `icon`, `icon_disabled`
 * and `id`), `value`, `spelled`, `footer` (keys()) and every debug field under
 * its own key. Every text() goes into one `text`, every spelled() into one
 * `spelled`, joined by '\n' and written by finish(), which must run before
 * the object is closed. One sink describes at a time.
 */
class JsonDescribeSink : public IDescribeSink {
public:
    explicit JsonDescribeSink(core::JsonWriter& w) : w_(w) {}

    /** \brief Closes an open `items` array and writes `text` and `spelled`. */
    void finish();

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
    void closeItems();
    void keyCp437(const char* key, const char* s);
    static void append(char* buf, size_t cap, size_t& len, const char* s);

    core::JsonWriter& w_;
    bool itemsOpen_ = false;
    size_t textLen_ = 0;
    size_t spelledLen_ = 0;
};

}  // namespace cdc::ui
