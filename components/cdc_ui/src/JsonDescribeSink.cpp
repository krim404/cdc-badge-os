/**
 * \file JsonDescribeSink.cpp
 * \brief JSON view description of the agent debug interface.
 */

#include "cdc_ui/JsonDescribeSink.h"
#include "cdc_core/StringUtils.h"
#include "esp_attr.h"
#include "mbedtls/platform_util.h"

#include <algorithm>
#include <cstring>

namespace cdc::ui {

/// Bytes of the joined `text` and `spelled` values, terminator included.
static constexpr size_t TEXT_CAP = 2048;
static constexpr size_t SPELLED_CAP = 512;
EXT_RAM_BSS_ATTR static char s_jsonText[TEXT_CAP];
EXT_RAM_BSS_ATTR static char s_jsonSpelled[SPELLED_CAP];

/// JSON names of DescribeRole, in enum order.
static constexpr const char* ROLE_NAMES[] = {
    "list", "menu", "text", "confirm", "notice", "input", "date", "time", "pin", "slider", "custom",
};
static_assert(sizeof(ROLE_NAMES) / sizeof(ROLE_NAMES[0]) == static_cast<size_t>(DescribeRole::CUSTOM) + 1,
              "one name per DescribeRole");

void JsonDescribeSink::closeItems() {
    if (!itemsOpen_) return;
    w_.endArray();
    itemsOpen_ = false;
}

void JsonDescribeSink::keyCp437(const char* key, const char* s) {
    closeItems();
    w_.key(key);
    w_.strCp437(s);
}

void JsonDescribeSink::role(DescribeRole r) {
    closeItems();
    w_.key("role");
    w_.str(ROLE_NAMES[static_cast<uint8_t>(r)]);
}

void JsonDescribeSink::title(const char* s) { keyCp437("title", s); }

void JsonDescribeSink::append(char* buf, size_t cap, size_t& len, const char* s) {
    core::forEachLine(s, [&](const char* line, size_t n) {
        if (len > 0 && len + 1 < cap) buf[len++] = '\n';
        n = std::min(n, cap - len - 1);
        std::memcpy(buf + len, line, n);
        len += n;
        buf[len] = '\0';
        return len + 1 < cap;
    });
}

void JsonDescribeSink::text(const char* s) { append(s_jsonText, sizeof(s_jsonText), textLen_, s); }

void JsonDescribeSink::finish() {
    closeItems();
    if (textLen_) keyCp437("text", s_jsonText);
    if (spelledLen_) keyCp437("spelled", s_jsonSpelled);
    mbedtls_platform_zeroize(s_jsonText, sizeof(s_jsonText));
    mbedtls_platform_zeroize(s_jsonSpelled, sizeof(s_jsonSpelled));
    textLen_ = 0;
    spelledLen_ = 0;
}

void JsonDescribeSink::focus(uint16_t index, uint16_t count) {
    closeItems();
    w_.key("sel");
    w_.num(index);
    w_.key("count");
    w_.num(count);
}

void JsonDescribeSink::item(uint16_t index, const char* label, const ItemState& st) {
    (void)index;
    if (!st.visible) return;
    if (!itemsOpen_) {
        w_.key("items");
        w_.beginArray();
        itemsOpen_ = true;
    }
    w_.beginObject();
    w_.key("label");
    w_.strCp437(label);
    if (st.icon) {
        const char glyph[] = {static_cast<char>(st.icon), '\0'};
        w_.key("icon");
        w_.strCp437(glyph);
    }
    if (st.iconDisabled) {
        w_.key("icon_disabled");
        w_.boolean(true);
    }
    if (st.alt && *st.alt) {
        w_.key("alt");
        w_.strCp437(st.alt);
    }
    if (st.count) {
        w_.key("count");
        w_.num(st.count);
    }
    if (st.id) {
        w_.key("id");
        w_.str(st.id);
    }
    w_.endObject();
}

void JsonDescribeSink::value(const char* s) { keyCp437("value", s); }

void JsonDescribeSink::spelled(const char* label, const char* s, uint8_t group, SpellMode mode) {
    (void)label;
    (void)group;
    (void)mode;
    append(s_jsonSpelled, sizeof(s_jsonSpelled), spelledLen_, s);
}

void JsonDescribeSink::keys(const char* footerHint) { keyCp437("footer", footerHint); }

#if FEATURE_AGENT_DEBUG
void JsonDescribeSink::field(const char* key, int32_t v) {
    closeItems();
    w_.key(key);
    w_.num(v);
}

void JsonDescribeSink::flag(const char* key, bool v) {
    closeItems();
    w_.key(key);
    w_.boolean(v);
}

void JsonDescribeSink::fieldStr(const char* key, const char* s) { keyCp437(key, s); }
#endif

}  // namespace cdc::ui
