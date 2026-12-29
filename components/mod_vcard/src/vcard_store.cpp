#include "mod_vcard/vcard_store.h"

#include "cdc_core/Hash.h"
#include "cdc_core/NvsSpace.h"
#include "cdc_core/Raii.h"
#include "cdc_core/feedback_report.h"
#include "cdc_core/StringUtils.h"
#include "cdc_hal/IRtc.h"
#include "cdc_log.h"
#include "nvs.h"
#include "nvs_flash.h"
#include "esp_attr.h"

#include <cctype>
#include <cstddef>
#include <cstdio>
#include <cstring>
#include <ctime>
#include <mutex>

static const char* TAG = "VCARD";

static constexpr const char* VCARD_NAMESPACE = "mod_vcard";
static constexpr const char* VCARD_KEY_OWN = "own";
/// Size NVS reports for a stored card of VCARD_MAX_LEN bytes: text plus terminator.
static constexpr size_t VCARD_STORED_MAX = VCARD_MAX_LEN + 1;

/// Serialises every public function; the plugin tick task and the main task both use the store.
static std::recursive_mutex g_store_mutex;
using StoreLock = std::lock_guard<std::recursive_mutex>;
using cdc::core::NvsScope;

EXT_RAM_BSS_ATTR static char g_own_vcard[VCARD_MAX_LEN + 1];
static bool g_own_loaded = false;
static bool g_own_present = false;

#ifdef __DOXYGEN__
namespace cdc::mod_vcard {
#endif

typedef struct {
    bool used;
    uint32_t hash;
    char last_name[32];
    char display[64];
} vcard_meta_t;

#ifdef __DOXYGEN__
} // namespace cdc::mod_vcard
#endif

EXT_RAM_BSS_ATTR static vcard_meta_t g_cards[VCARD_MAX_CARDS];
static bool g_cards_loaded = false;
static uint16_t g_card_count = 0;

/**
 * \brief Computes FNV-1a hash for vCard duplicate tracking.
 * \param data Input buffer.
 * \param len Input length.
 * \return 32-bit hash value.
 */
static uint32_t fnv1a_hash(const char* data, size_t len) {
    return cdc::core::hash::fnv1a_32(reinterpret_cast<const uint8_t*>(data), len);
}

/**
 * \brief Formats NVS key name for a card slot.
 * \param out Output key buffer.
 * \param out_len Output buffer size.
 * \param slot Slot index.
 */
static void vcard_key_for_slot(char* out, size_t out_len, uint16_t slot) {
    snprintf(out, out_len, "c%02u", static_cast<unsigned>(slot));
}

/**
 * \brief Formats the NVS key of the time a card slot was filled.
 * \param out Output key buffer.
 * \param out_len Output buffer size.
 * \param slot Slot index.
 */
static void vcard_time_key_for_slot(char* out, size_t out_len, uint16_t slot) {
    snprintf(out, out_len, "t%02u", static_cast<unsigned>(slot));
}

/**
 * \brief Checks whether a vCard line contains meaningful field content.
 * \param line Line pointer.
 * \param len Line length.
 * \return `true` if line should be retained.
 */
static bool vcard_line_has_content(const char* line, size_t len) {
    const char* colon = static_cast<const char*>(memchr(line, ':', len));
    if (!colon) return true;

    const char* val = colon + 1;
    size_t val_len = len - static_cast<size_t>(val - line);

    while (val_len > 0 && (val[val_len - 1] == '\r' || val[val_len - 1] == '\n' ||
                           val[val_len - 1] == ' ' || val[val_len - 1] == '\t')) {
        val_len--;
    }

    if (val_len == 0) return false;

    if (len > 2 && (line[0] == 'N' && (line[1] == ':' || line[1] == ';'))) {
        bool has_real_content = false;
        for (size_t i = 0; i < val_len; i++) {
            if (val[i] != ';' && val[i] != ' ' && val[i] != '\t') {
                has_real_content = true;
                break;
            }
        }
        if (!has_real_content) return false;
    }

    if (len > 5 && strncasecmp(line, "IMPP:", 5) == 0) {
        const char* second_colon = static_cast<const char*>(memchr(val, ':', val_len));
        if (second_colon) {
            const char* actual_val = second_colon + 1;
            size_t actual_len = val_len - static_cast<size_t>(actual_val - val);
            while (actual_len > 0 && (actual_val[actual_len - 1] == '\r' ||
                   actual_val[actual_len - 1] == '\n' || actual_val[actual_len - 1] == ' ')) {
                actual_len--;
            }
            if (actual_len == 0) return false;
        }
    }

    return true;
}

/**
 * \brief Writes error text into bounded output buffer.
 * \param err Output error buffer.
 * \param err_len Output buffer size.
 * \param msg Error message text.
 */
static void set_err(char* err, size_t err_len, const char* msg) {
    if (!err || err_len == 0) return;
    strncpy(err, msg ? msg : "", err_len - 1);
    err[err_len - 1] = '\0';
}

/**
 * \brief Splits the next line off a length-bounded text.
 * \param p Cursor, advanced past the line and its LF.
 * \param end End of the text.
 * \param line_len Output: line length without CR and LF.
 * \return Line start.
 */
static const char* vcard_next_line(const char** p, const char* end, size_t* line_len) {
    const char* start = *p;
    const char* lf = static_cast<const char*>(memchr(start, '\n', static_cast<size_t>(end - start)));
    const char* stop = lf ? lf : end;
    *p = lf ? lf + 1 : end;
    size_t n = static_cast<size_t>(stop - start);
    if (n > 0 && start[n - 1] == '\r') n--;
    *line_len = n;
    return start;
}

/**
 * \brief Compares a line with a fixed content, ignoring case (RFC 6350 3.3).
 */
static bool vcard_line_is(const char* line, size_t line_len, const char* content) {
    return line_len == strlen(content) && strncasecmp(line, content, line_len) == 0;
}

/**
 * \brief Validates that a text is exactly one vCard 4.0 object.
 *
 * The first line is `BEGIN:VCARD`, the second `VERSION:4.0` (RFC 6350 6.7.9),
 * one `END:VCARD` line closes the object and only empty lines follow it. No
 * byte outside `[vcard, vcard + len)` is read.
 * \param vcard vCard text buffer, terminator optional.
 * \param len Input length.
 * \param err Output error buffer.
 * \param err_len Error buffer size.
 * \return `true` if vCard is acceptable.
 */
static bool vcard_validate(const char* vcard, size_t len, char* err, size_t err_len) {
    if (!vcard || len == 0) {
        set_err(err, err_len, "Empty vCard");
        return false;
    }
    if (len > VCARD_MAX_LEN) {
        set_err(err, err_len, "vCard too large");
        return false;
    }
    if (memchr(vcard, '\0', len) != nullptr) {
        set_err(err, err_len, "vCard contains NUL");
        return false;
    }

    const char* p = vcard;
    const char* end = vcard + len;
    size_t line_len = 0;
    const char* line = vcard_next_line(&p, end, &line_len);
    if (!vcard_line_is(line, line_len, "BEGIN:VCARD")) {
        set_err(err, err_len, "Missing BEGIN:VCARD");
        return false;
    }
    line = vcard_next_line(&p, end, &line_len);
    if (!vcard_line_is(line, line_len, "VERSION:4.0")) {
        set_err(err, err_len, "Missing VERSION:4.0");
        return false;
    }

    bool ended = false;
    while (p < end) {
        line = vcard_next_line(&p, end, &line_len);
        if (ended) {
            if (line_len != 0) {
                set_err(err, err_len, "Text after END:VCARD");
                return false;
            }
        } else if (vcard_line_is(line, line_len, "END:VCARD")) {
            ended = true;
        } else if (vcard_line_is(line, line_len, "BEGIN:VCARD")) {
            set_err(err, err_len, "More than one vCard");
            return false;
        }
    }
    if (!ended) {
        set_err(err, err_len, "Missing END:VCARD");
        return false;
    }
    return true;
}

/**
 * \brief Reports whether a text is valid UTF-8 whose only control characters
 *        are tab, CR and LF.
 * \param s Null-terminated text.
 */
static bool vcard_text_printable(const char* s) {
    while (*s) {
        uint32_t cp = 0;
        const size_t n = cdc::core::decodeUtf8(s, &cp);
        if (n == 0) return false;
        if (!cdc::core::isTerminalPrintable(cp) && cp != '\t' && cp != '\r' && cp != '\n') return false;
        s += n;
    }
    return true;
}

/**
 * \brief Validates a card and builds its stored form: a terminated copy
 *        without empty fields.
 * \param vcard vCard text, terminator optional.
 * \param len Its length.
 * \param out Output buffer.
 * \param out_len Output: length of the stored form.
 * \param err Output error buffer.
 * \param err_len Error buffer size.
 * \return `false` when the card is not exactly one vCard 4.0 object of
 *         printable UTF-8 text.
 */
static bool vcard_prepare(const char* vcard, size_t len, char (&out)[VCARD_MAX_LEN + 1],
                          size_t* out_len, char* err, size_t err_len) {
    if (!vcard_validate(vcard, len, err, err_len)) return false;
    memcpy(out, vcard, len);
    out[len] = '\0';
    if (!vcard_text_printable(out)) {
        set_err(err, err_len, "vCard has control characters or invalid UTF-8");
        return false;
    }
    *out_len = vcard_filter_empty_fields(out, len);
    return true;
}

// ============================================================================
// vCard 4.0 text (RFC 6350): logical lines, properties, the editor fields
// ============================================================================

/** \brief Longest physical line in octets before folding, line break excluded (RFC 6350 3.2). */
static constexpr size_t VCARD_FOLD_OCTETS = 75;

/**
 * \brief Reports whether a byte starts a continuation line (RFC 6350 3.2).
 */
static bool vcard_is_fold_char(char c) {
    return c == ' ' || c == '\t';
}

/**
 * \brief Splits the next logical line off a text: a physical line plus every
 *        following line that starts with a space or tab.
 * \param p Cursor, advanced past the logical line and its line end.
 * \param end End of the text.
 * \param len Output: length of the folded span without its final line end.
 * \param has_end Output: `true` when the span ends with a line end.
 * \return Start of the span.
 */
static const char* vcard_next_logical(const char** p, const char* end, size_t* len, bool* has_end) {
    const char* start = *p;
    const char* q = start;
    while (true) {
        const char* lf = static_cast<const char*>(memchr(q, '\n', static_cast<size_t>(end - q)));
        if (!lf) {
            *len = static_cast<size_t>(end - start);
            *has_end = false;
            *p = end;
            return start;
        }
        if (lf + 1 < end && vcard_is_fold_char(lf[1])) {
            q = lf + 1;
            continue;
        }
        size_t n = static_cast<size_t>(lf - start);
        if (n > 0 && start[n - 1] == '\r') n--;
        *len = n;
        *has_end = true;
        *p = lf + 1;
        return start;
    }
}

/**
 * \brief Unfolds a logical line: drops every line end together with the space
 *        or tab that follows it.
 * \param span Folded span.
 * \param len Span length.
 * \param out Output buffer, at least \p len + 1 bytes.
 * \return Unfolded length.
 */
static size_t vcard_unfold(const char* span, size_t len, char* out) {
    size_t n = 0;
    for (size_t i = 0; i < len; i++) {
        if (span[i] == '\r' && i + 1 < len && span[i + 1] == '\n') continue;
        if (span[i] == '\n') {
            i++;
            continue;
        }
        out[n++] = span[i];
    }
    out[n] = '\0';
    return n;
}

/**
 * \brief One content line split into name, parameters and value (RFC 6350 3.3).
 */
struct VcardProperty {
    const char* name;      ///< Property name without group prefix.
    size_t name_len;
    const char* params;    ///< Parameters, each starting with ';'.
    size_t params_len;
    const char* value;     ///< Value after the first ':' outside quotes.
    size_t value_len;
};

/**
 * \brief Reports whether a byte may appear in a group or property name.
 */
static bool vcard_is_name_char(char c) {
    return std::isalnum(static_cast<unsigned char>(c)) || c == '-';
}

/**
 * \brief Splits an unfolded content line.
 * \return `false` when the line is not `[group.]name[;params]:value`.
 */
static bool vcard_split_property(const char* line, size_t len, VcardProperty* out) {
    size_t i = 0;
    while (i < len && vcard_is_name_char(line[i])) i++;
    size_t name_start = 0;
    if (i < len && line[i] == '.') {
        name_start = i + 1;
        i = name_start;
        while (i < len && vcard_is_name_char(line[i])) i++;
    }
    if (i == name_start) return false;
    const size_t params_start = i;
    bool quoted = false;
    for (; i < len; i++) {
        if (line[i] == '"') quoted = !quoted;
        else if (line[i] == ':' && !quoted) break;
    }
    if (i >= len) return false;
    out->name = line + name_start;
    out->name_len = params_start - name_start;
    out->params = line + params_start;
    out->params_len = i - params_start;
    out->value = line + i + 1;
    out->value_len = len - i - 1;
    return true;
}

/**
 * \brief Reports whether a property carries a TYPE parameter value, also in a
 *        comma list or in quotes (RFC 6350 5.6).
 */
static bool vcard_has_type(const VcardProperty& prop, const char* type) {
    static constexpr char kType[] = "TYPE=";
    static constexpr size_t kTypeLen = sizeof(kType) - 1;
    const size_t type_len = strlen(type);
    const char* p = prop.params;
    const char* end = prop.params + prop.params_len;
    while (p < end) {
        const char* param = p + 1;
        const char* param_end = param;
        bool quoted = false;
        for (; param_end < end; param_end++) {
            if (*param_end == '"') quoted = !quoted;
            else if (*param_end == ';' && !quoted) break;
        }
        if (static_cast<size_t>(param_end - param) > kTypeLen && strncasecmp(param, kType, kTypeLen) == 0) {
            const char* v = param + kTypeLen;
            while (v <= param_end) {
                const char* v_end = static_cast<const char*>(memchr(v, ',', static_cast<size_t>(param_end - v)));
                if (!v_end) v_end = param_end;
                const char* t = v;
                const char* t_end = v_end;
                if (t < t_end && *t == '"') t++;
                if (t < t_end && *(t_end - 1) == '"') t_end--;
                if (static_cast<size_t>(t_end - t) == type_len && strncasecmp(t, type, type_len) == 0) return true;
                v = v_end + 1;
            }
        }
        p = param_end;
    }
    return false;
}

/** \brief Editor fields in the order a new card lists them. */
enum VcardField : uint8_t {
    F_N = 0,
    F_FN,
    F_ORG,
    F_TITLE,
    F_EMAIL,
    F_TEL_CELL,
    F_TEL_HOME,
    F_TEL_WORK,
    F_URL,
    F_TELEGRAM,
    F_SIGNAL,
    F_MATRIX,
    F_THREEMA,
    F_SOCIAL,
    F_NOTE,
    F_COUNT
};

/** \brief How one editor field maps to a vCard property. */
struct VcardFieldSpec {
    const char* prop;    ///< Property name.
    const char* type;    ///< Required TYPE value, or nullptr.
    const char* scheme;  ///< Required IMPP URI scheme, or nullptr.
    bool text;           ///< TEXT value, escaped as in RFC 6350 3.4.
    size_t offset;       ///< Member in vcard_data_t (unused for N).
    size_t size;         ///< Member size (unused for N).
};

#define VCARD_MEMBER(m) offsetof(vcard_data_t, m), sizeof(vcard_data_t::m)

static const VcardFieldSpec k_fields[F_COUNT] = {
    {"N",               nullptr, nullptr,    true,  0, 0},
    {"FN",              nullptr, nullptr,    true,  VCARD_MEMBER(formatted_name)},
    {"ORG",             nullptr, nullptr,    true,  VCARD_MEMBER(organization)},
    {"TITLE",           nullptr, nullptr,    true,  VCARD_MEMBER(title)},
    {"EMAIL",           nullptr, nullptr,    true,  VCARD_MEMBER(email)},
    {"TEL",             "CELL",  nullptr,    true,  VCARD_MEMBER(tel_cell)},
    {"TEL",             "HOME",  nullptr,    true,  VCARD_MEMBER(tel_home)},
    {"TEL",             "WORK",  nullptr,    true,  VCARD_MEMBER(tel_work)},
    {"URL",             nullptr, nullptr,    false, VCARD_MEMBER(url)},
    {"IMPP",            nullptr, "telegram", false, VCARD_MEMBER(impp_telegram)},
    {"IMPP",            nullptr, "signal",   false, VCARD_MEMBER(impp_signal)},
    {"IMPP",            nullptr, "matrix",   false, VCARD_MEMBER(impp_matrix)},
    {"IMPP",            nullptr, "threema",  false, VCARD_MEMBER(impp_threema)},
    {"X-SOCIALPROFILE", nullptr, nullptr,    false, VCARD_MEMBER(social_profile)},
    {"NOTE",            nullptr, nullptr,    true,  VCARD_MEMBER(note)},
};

#undef VCARD_MEMBER

/**
 * \brief Length of the IMPP scheme prefix `scheme:` a field requires.
 */
static size_t vcard_scheme_prefix_len(const VcardFieldSpec& spec) {
    return spec.scheme ? strlen(spec.scheme) + 1 : 0;
}

/**
 * \brief Finds the editor field of a property.
 * \return The field, or F_COUNT for a property the editor does not edit.
 */
static VcardField vcard_classify(const VcardProperty& prop) {
    for (uint8_t f = 0; f < F_COUNT; f++) {
        const VcardFieldSpec& spec = k_fields[f];
        if (prop.name_len != strlen(spec.prop) || strncasecmp(prop.name, spec.prop, prop.name_len) != 0) {
            continue;
        }
        if (spec.type && !vcard_has_type(prop, spec.type)) continue;
        if (spec.scheme) {
            const size_t n = strlen(spec.scheme);
            if (prop.value_len <= n || strncasecmp(prop.value, spec.scheme, n) != 0 || prop.value[n] != ':') {
                continue;
            }
        }
        return static_cast<VcardField>(f);
    }
    return F_COUNT;
}

/**
 * \brief Copies a value span into a field, unescaping TEXT (RFC 6350 3.4) and
 *        cutting at a character boundary to fit.
 * \param dst Field.
 * \param dst_size Field size.
 * \param src Value span.
 * \param src_len Span length.
 * \param text `true` to unescape `\\`, `\,`, `\;` and `\n`.
 */
static void vcard_copy_value(char* dst, size_t dst_size, const char* src, size_t src_len, bool text) {
    size_t n = 0;
    size_t i = 0;
    for (; i < src_len && n + 1 < dst_size; i++) {
        char c = src[i];
        if (text && c == '\\' && i + 1 < src_len) {
            c = src[++i];
            if (c == 'n' || c == 'N') c = '\n';
        }
        dst[n++] = c;
    }
    if (i < src_len) {
        // Cut: drop a character whose bytes did not all fit.
        size_t lead = n;
        while (lead > 0 && cdc::core::isUtf8Continuation(dst[lead - 1])) lead--;
        if (lead > 0) {
            const auto b = static_cast<unsigned char>(dst[lead - 1]);
            const size_t need = b >= 0xF0 ? 4 : b >= 0xE0 ? 3 : b >= 0xC0 ? 2 : 1;
            if (lead - 1 + need > n) n = lead - 1;
        }
    }
    dst[n] = '\0';
}

/**
 * \brief Finds the end of a structured-value component: the next ';' that is
 *        not escaped, or the end of the value.
 */
static const char* vcard_component_end(const char* p, const char* end) {
    while (p < end && *p != ';') {
        if (*p == '\\' && p + 1 < end) p++;
        p++;
    }
    return p;
}

/**
 * \brief Stores a property value in its editor field.
 */
static void vcard_store_field(VcardField field, const VcardProperty& prop, vcard_data_t* out) {
    const VcardFieldSpec& spec = k_fields[field];
    if (field == F_N) {
        const char* end = prop.value + prop.value_len;
        const char* family_end = vcard_component_end(prop.value, end);
        vcard_copy_value(out->family_name, sizeof(out->family_name), prop.value,
                         static_cast<size_t>(family_end - prop.value), true);
        if (family_end < end) {
            const char* given = family_end + 1;
            const char* given_end = vcard_component_end(given, end);
            vcard_copy_value(out->given_name, sizeof(out->given_name), given,
                             static_cast<size_t>(given_end - given), true);
        }
        return;
    }
    const size_t skip = vcard_scheme_prefix_len(spec);
    vcard_copy_value(reinterpret_cast<char*>(out) + spec.offset, spec.size, prop.value + skip,
                     prop.value_len - skip, spec.text);
}

/**
 * \brief Parses raw vCard 4.0 text into a structured representation.
 *
 * Lines are unfolded and TEXT values unescaped. The first property of each
 * editor field wins; group prefixes are ignored.
 */
bool vcard_parse_to_struct(const char* raw, vcard_data_t* out) {
    if (!out) return false;
    memset(out, 0, sizeof(*out));
    if (!raw) return false;

    bool saw_begin = false;
    bool seen[F_COUNT] = {};
    const char* p = raw;
    const char* end = raw + strlen(raw);
    char line[VCARD_MAX_LEN + 1];
    while (p < end) {
        size_t span_len = 0;
        bool has_end = false;
        const char* span = vcard_next_logical(&p, end, &span_len, &has_end);
        if (span_len > VCARD_MAX_LEN) continue;
        const size_t len = vcard_unfold(span, span_len, line);
        if (!saw_begin) {
            saw_begin = vcard_line_is(line, len, "BEGIN:VCARD");
            continue;
        }
        if (vcard_line_is(line, len, "END:VCARD")) break;
        VcardProperty prop = {};
        if (!vcard_split_property(line, len, &prop)) continue;
        const VcardField field = vcard_classify(prop);
        if (field == F_COUNT || seen[field]) continue;
        seen[field] = true;
        vcard_store_field(field, prop, out);
    }
    return saw_begin;
}

/**
 * \brief Writes vCard text with CRLF line ends, folding lines at
 *        VCARD_FOLD_OCTETS octets between characters (RFC 6350 3.2).
 */
struct VcardWriter {
    char* buf;
    size_t cap;
    size_t pos;
    size_t col;
    bool ok;

    void raw(const char* s, size_t n) {
        if (!ok || pos + n >= cap) {
            ok = false;
            return;
        }
        memcpy(buf + pos, s, n);
        pos += n;
    }

    /** \brief Writes content octets, folding before a character that would pass the limit. */
    void content(const char* s, size_t n) {
        for (size_t i = 0; i < n;) {
            size_t char_len = 1;
            while (i + char_len < n && cdc::core::isUtf8Continuation(s[i + char_len])) char_len++;
            if (col + char_len > VCARD_FOLD_OCTETS) {
                raw("\r\n ", 3);
                col = 1;
            }
            raw(s + i, char_len);
            col += char_len;
            i += char_len;
        }
    }

    void content(const char* s) { content(s, strlen(s)); }

    /** \brief Writes a value, escaping it when it is TEXT (RFC 6350 3.4). */
    void value(const char* s, bool text) {
        for (; *s; s++) {
            if (text && (*s == '\\' || *s == ',' || *s == ';')) {
                const char esc[2] = {'\\', *s};
                content(esc, 2);
            } else if (text && *s == '\n') {
                content("\\n", 2);
            } else {
                content(s, 1);
            }
        }
    }

    void endLine() {
        raw("\r\n", 2);
        col = 0;
    }
};

/**
 * \brief Writes the FN value: the display name, or the name parts.
 */
static void vcard_write_fn(VcardWriter& w, const vcard_data_t* data) {
    if (data->formatted_name[0]) {
        w.value(data->formatted_name, true);
        return;
    }
    w.value(data->given_name, true);
    if (data->given_name[0] && data->family_name[0]) w.content(" ", 1);
    w.value(data->family_name, true);
}

/**
 * \brief Writes the value of an editor field.
 * \param original_value Value of the property being replaced, or nullptr.
 * \param original_len Its length.
 */
static void vcard_write_field_value(VcardWriter& w, VcardField field, const vcard_data_t* data,
                                    const char* original_value, size_t original_len) {
    const VcardFieldSpec& spec = k_fields[field];
    if (field == F_N) {
        w.value(data->family_name, true);
        w.content(";", 1);
        w.value(data->given_name, true);
        // The other components (additional names, prefixes, suffixes) stay.
        const char* end = original_value ? original_value + original_len : nullptr;
        const char* rest = original_value ? vcard_component_end(original_value, end) : nullptr;
        if (rest && rest < end) rest = vcard_component_end(rest + 1, end);
        if (rest && rest < end) {
            w.content(rest, static_cast<size_t>(end - rest));
        } else {
            w.content(";;;", 3);
        }
        return;
    }
    if (field == F_FN) {
        vcard_write_fn(w, data);
        return;
    }
    if (spec.scheme) {
        if (original_value) {
            w.content(original_value, vcard_scheme_prefix_len(spec));
        } else {
            w.content(spec.scheme);
            w.content(":", 1);
        }
    }
    w.value(reinterpret_cast<const char*>(data) + spec.offset, spec.text);
}

/**
 * \brief Reports whether an editor field has a value to write; FN is always written.
 */
static bool vcard_field_set(VcardField field, const vcard_data_t* data) {
    if (field == F_N) return data->family_name[0] || data->given_name[0];
    if (field == F_FN) return true;
    return reinterpret_cast<const char*>(data)[k_fields[field].offset] != '\0';
}

/**
 * \brief Generates vCard 4.0 text from the editor fields, keeping everything
 *        of an original card the editor does not edit.
 */
size_t vcard_generate_from_struct(const vcard_data_t* data, const char* original,
                                  char* out_buf, size_t buf_len) {
    if (!data || !out_buf || buf_len == 0) return 0;
    VcardWriter w = {out_buf, buf_len, 0, 0, true};
    w.content("BEGIN:VCARD");
    w.endLine();
    w.content("VERSION:4.0");
    w.endLine();

    bool written[F_COUNT] = {};
    if (original) {
        const char* p = original;
        const char* end = original + strlen(original);
        bool in_card = false;
        char line[VCARD_MAX_LEN + 1];
        while (p < end) {
            size_t span_len = 0;
            bool has_end = false;
            const char* span = vcard_next_logical(&p, end, &span_len, &has_end);
            if (span_len > VCARD_MAX_LEN) continue;
            const size_t len = vcard_unfold(span, span_len, line);
            if (!in_card) {
                in_card = vcard_line_is(line, len, "BEGIN:VCARD");
                continue;
            }
            if (vcard_line_is(line, len, "END:VCARD")) break;
            if (len == 0 || vcard_line_is(line, len, "VERSION:4.0")) continue;

            VcardProperty prop = {};
            const VcardField field = vcard_split_property(line, len, &prop) ? vcard_classify(prop) : F_COUNT;
            if (field == F_COUNT || written[field]) {
                w.content(line, len);
                w.endLine();
                continue;
            }
            written[field] = true;
            if (!vcard_field_set(field, data)) continue;
            w.content(line, static_cast<size_t>(prop.value - line));
            vcard_write_field_value(w, field, data, prop.value, prop.value_len);
            w.endLine();
        }
    }

    for (uint8_t f = 0; f < F_COUNT; f++) {
        const auto field = static_cast<VcardField>(f);
        if (written[field] || !vcard_field_set(field, data)) continue;
        w.content(k_fields[field].prop);
        if (k_fields[field].type) {
            w.content(";TYPE=");
            w.content(k_fields[field].type);
        }
        w.content(":", 1);
        vcard_write_field_value(w, field, data, nullptr, 0);
        w.endLine();
    }

    w.content("END:VCARD");
    w.endLine();
    if (!w.ok) return 0;
    out_buf[w.pos] = '\0';
    return w.pos;
}

/**
 * \brief Derives the sort key and the list label of a card.
 * \param vcard vCard text.
 * \param last Output sort key: the family name.
 * \param last_len Its size.
 * \param display Output label: FN, else the name parts, else "vCard".
 * \param display_len Its size.
 */
static void vcard_parse_names(const char* vcard, char* last, size_t last_len,
                              char* display, size_t display_len) {
    EXT_RAM_BSS_ATTR static vcard_data_t s_parsed;
    vcard_parse_to_struct(vcard, &s_parsed);
    snprintf(last, last_len, "%s", s_parsed.family_name);
    if (s_parsed.formatted_name[0]) {
        snprintf(display, display_len, "%s", s_parsed.formatted_name);
    } else if (s_parsed.given_name[0] || s_parsed.family_name[0]) {
        snprintf(display, display_len, "%s%s%s", s_parsed.given_name,
                 s_parsed.given_name[0] && s_parsed.family_name[0] ? " " : "", s_parsed.family_name);
    } else {
        snprintf(display, display_len, "vCard");
    }
}

/**
 * \brief Removes empty optional fields from vCard text in-place.
 *
 * Works on logical lines (RFC 6350 3.2). A folded line, BEGIN, VERSION, END
 * and FN always stay. Every kept line keeps its own line end, so the result
 * is never longer than the input.
 * \param vcard Mutable vCard buffer of at least VCARD_MAX_LEN + 1 bytes.
 * \param len Input length, at most VCARD_MAX_LEN.
 * \return New filtered length.
 */
size_t vcard_filter_empty_fields(char* vcard, size_t len) {
    static constexpr const char* kAlwaysKept[] = {"BEGIN:", "VERSION:", "END:", "FN:", "FN;"};
    char result[VCARD_MAX_LEN + 1];
    size_t out_pos = 0;

    const char* p = vcard;
    const char* end = vcard + len;
    while (p < end) {
        size_t span_len = 0;
        bool has_end = false;
        const char* span = vcard_next_logical(&p, end, &span_len, &has_end);
        const char* first_lf = static_cast<const char*>(memchr(span, '\n', span_len));
        const size_t first_len = first_lf ? static_cast<size_t>(first_lf - span) : span_len;

        bool keep = first_lf != nullptr;
        for (const char* prefix : kAlwaysKept) {
            const size_t n = strlen(prefix);
            if (first_len >= n && strncasecmp(span, prefix, n) == 0) keep = true;
        }
        if (!keep) keep = vcard_line_has_content(span, first_len);

        const size_t out_len = static_cast<size_t>(p - span);
        if (keep && out_pos + out_len < sizeof(result)) {
            memcpy(result + out_pos, span, out_len);
            out_pos += out_len;
        }
    }

    result[out_pos] = '\0';
    memcpy(vcard, result, out_pos + 1);
    return out_pos;
}

/**
 * \brief Reports whether a vCard holds any field besides BEGIN, VERSION and END.
 * \param vcard vCard text.
 * \param len Text length.
 * \return `true` when at least one other logical line has a value.
 */
static bool vcard_has_content(const char* vcard, size_t len) {
    static constexpr const char* kFrame[] = {"BEGIN:", "VERSION:", "END:"};
    const char* p = vcard;
    const char* end = vcard + len;
    while (p < end) {
        size_t span_len = 0;
        bool has_end = false;
        const char* span = vcard_next_logical(&p, end, &span_len, &has_end);
        bool frame = false;
        for (const char* prefix : kFrame) {
            const size_t n = strlen(prefix);
            if (span_len >= n && strncasecmp(span, prefix, n) == 0) frame = true;
        }
        if (!frame && span_len > 0 && vcard_line_has_content(span, span_len)) return true;
    }
    return false;
}

/**
 * \brief Lazily loads local own-vCard from NVS cache.
 */
static void vcard_load_own(void) {
    if (g_own_loaded) return;
    g_own_vcard[0] = '\0';
    g_own_present = false;

    NvsScope nvs(VCARD_NAMESPACE, NVS_READONLY);
    size_t len = sizeof(g_own_vcard);
    if (nvs && nvs_get_str(nvs, VCARD_KEY_OWN, g_own_vcard, &len) == ESP_OK) {
        g_own_present = true;
    }
    g_own_loaded = true;
}

/** \brief Error text of a failed vCard write. */
static void set_write_err(esp_err_t ret, char* err, size_t err_len) {
    set_err(err, err_len, ret == ESP_ERR_NVS_NOT_ENOUGH_SPACE ? VCARD_ERR_STORAGE_FULL : "NVS write failed");
}

/**
 * \brief Reports a stored vCard change as FEEDBACK_SVC_BADGE / FEEDBACK_OP_SETTINGS.
 * \param ok Whether the change is stored.
 * \return `ok`.
 */
static bool report_vcard_change(bool ok) {
    feedback_report(FEEDBACK_SVC_BADGE, FEEDBACK_OP_SETTINGS, ok ? FEEDBACK_OK : FEEDBACK_FAILED);
    return ok;
}

/**
 * \brief Stores local own-vCard after validation and field filtering.
 *
 * A card without any field besides BEGIN, VERSION and END clears the own vCard.
 * \param vcard vCard text, terminator optional.
 * \param len Input length.
 * \param err Output error buffer.
 * \param err_len Error buffer size.
 * \return `true` on successful persistence.
 */
bool vcard_store_set_own(const char* vcard, size_t len, char* err, size_t err_len) {
    char tmp[VCARD_MAX_LEN + 1];
    if (!vcard_prepare(vcard, len, tmp, &len, err, err_len)) {
        return false;
    }
    if (!vcard_has_content(tmp, len)) {
        if (!vcard_store_has_own() || vcard_store_clear_own()) return true;
        set_err(err, err_len, "NVS write failed");
        return false;
    }
    StoreLock lock(g_store_mutex);

    NvsScope nvs(VCARD_NAMESPACE, NVS_READWRITE);
    if (!nvs) {
        set_err(err, err_len, "NVS open failed");
        return report_vcard_change(false);
    }
    esp_err_t ret = cdc::core::nvsSetBulkStr(nvs, VCARD_KEY_OWN, tmp);
    if (ret == ESP_OK) {
        ret = nvs.commit();
    }
    if (ret != ESP_OK) {
        set_write_err(ret, err, err_len);
        return report_vcard_change(false);
    }

    memcpy(g_own_vcard, tmp, len + 1);
    g_own_loaded = true;
    g_own_present = true;
    LOG_I(TAG, "Own vCard stored (%d bytes)", (int)len);
    return report_vcard_change(true);
}

/**
 * \brief Retrieves local own-vCard text.
 * \param out Output buffer.
 * \param max_len Output buffer size.
 * \return Number of copied bytes.
 */
size_t vcard_store_get_own(char* out, size_t max_len) {
    if (!out || max_len == 0) return 0;
    StoreLock lock(g_store_mutex);
    vcard_load_own();
    if (!g_own_present) return 0;
    size_t len = strnlen(g_own_vcard, sizeof(g_own_vcard));
    if (len >= max_len) len = max_len - 1;
    memcpy(out, g_own_vcard, len);
    out[len] = '\0';
    return len;
}

/**
 * \brief Returns whether local own-vCard exists.
 * \return `true` if own-vCard is present.
 */
bool vcard_store_has_own(void) {
    StoreLock lock(g_store_mutex);
    vcard_load_own();
    return g_own_present;
}

/**
 * \brief Retrieves display name derived from local own-vCard.
 * \param out Output buffer.
 * \param max_len Output buffer size.
 * \return `true` on success.
 */
bool vcard_store_get_display_own(char* out, size_t max_len) {
    if (!out || max_len == 0) return false;
    StoreLock lock(g_store_mutex);
    vcard_load_own();
    if (!g_own_present) return false;
    char last[32];
    char display[64];
    vcard_parse_names(g_own_vcard, last, sizeof(last), display, sizeof(display));
    strncpy(out, display, max_len - 1);
    out[max_len - 1] = '\0';
    return true;
}

/**
 * \brief Deletes local own-vCard from storage.
 * \return `true` on successful deletion.
 */
bool vcard_store_clear_own(void) {
    StoreLock lock(g_store_mutex);
    NvsScope nvs(VCARD_NAMESPACE, NVS_READWRITE);
    if (!nvs) {
        return report_vcard_change(false);
    }
    esp_err_t ret = nvs_erase_key(nvs, VCARD_KEY_OWN);
    if (ret == ESP_OK) {
        ret = nvs.commit();
    }
    g_own_vcard[0] = '\0';
    g_own_present = false;
    g_own_loaded = true;
    return report_vcard_change(ret == ESP_OK);
}

/**
 * \brief Reads the stored card of a slot.
 * \param nvs Open NVS handle.
 * \param slot Slot index.
 * \param out Output buffer.
 * \return `true` when the slot holds a card of at most VCARD_MAX_LEN bytes.
 */
static bool vcard_read_slot(nvs_handle_t nvs, uint16_t slot, char (&out)[VCARD_MAX_LEN + 1]) {
    char key[8];
    vcard_key_for_slot(key, sizeof(key), slot);
    size_t len = 0;
    if (nvs_get_str(nvs, key, nullptr, &len) != ESP_OK || len == 0 || len > VCARD_STORED_MAX) {
        return false;
    }
    return nvs_get_str(nvs, key, out, &len) == ESP_OK;
}

/**
 * \brief Fills the cached list metadata of a slot from its stored card.
 * \param slot Slot index.
 * \param stored Stored card text.
 */
static void vcard_set_meta(uint16_t slot, const char* stored) {
    vcard_parse_names(stored, g_cards[slot].last_name, sizeof(g_cards[slot].last_name),
                      g_cards[slot].display, sizeof(g_cards[slot].display));
    g_cards[slot].hash = fnv1a_hash(stored, strlen(stored));
    g_cards[slot].used = true;
}

/**
 * \brief Loads the metadata cache for stored peer vCards once.
 */
static void vcard_load_cards(void) {
    if (g_cards_loaded) return;

    memset(g_cards, 0, sizeof(g_cards));
    g_card_count = 0;

    NvsScope nvs(VCARD_NAMESPACE, NVS_READONLY);
    for (uint16_t slot = 0; nvs && slot < VCARD_MAX_CARDS; slot++) {
        char tmp[VCARD_MAX_LEN + 1];
        if (vcard_read_slot(nvs, slot, tmp)) {
            vcard_set_meta(slot, tmp);
            g_card_count++;
        }
    }
    g_cards_loaded = true;
}

/**
 * \brief Initializes metadata cache for stored peer vCards.
 */
void vcard_store_init(void) {
    StoreLock lock(g_store_mutex);
    vcard_load_cards();
}

/**
 * \brief Returns number of stored peer vCards.
 * \return Peer vCard count.
 */
uint16_t vcard_store_count(void) {
    StoreLock lock(g_store_mutex);
    vcard_load_cards();
    return g_card_count;
}

/**
 * \brief Checks whether a card in stored form is already stored.
 * \param nvs Open NVS handle.
 * \param stored Candidate in stored form (see vcard_prepare).
 * \param len Candidate length.
 * \return `true` if a stored card has the same text.
 */
static bool vcard_is_duplicate(nvs_handle_t nvs, const char* stored, size_t len) {
    const uint32_t hash = fnv1a_hash(stored, len);
    for (uint16_t slot = 0; slot < VCARD_MAX_CARDS; slot++) {
        if (!g_cards[slot].used || g_cards[slot].hash != hash) continue;
        char tmp[VCARD_MAX_LEN + 1];
        if (vcard_read_slot(nvs, slot, tmp) && strlen(tmp) == len && memcmp(tmp, stored, len) == 0) {
            return true;
        }
    }
    return false;
}

/**
 * \brief Reports whether a card is already stored, compared in stored form.
 * \param vcard Candidate vCard text, terminator optional.
 * \param len Candidate length.
 * \return `true` if a stored card matches \p vcard once its empty fields are removed.
 */
bool vcard_store_contains(const char* vcard, size_t len) {
    char tmp[VCARD_MAX_LEN + 1];
    if (!vcard_prepare(vcard, len, tmp, &len, nullptr, 0)) return false;
    StoreLock lock(g_store_mutex);
    vcard_load_cards();
    NvsScope nvs(VCARD_NAMESPACE, NVS_READONLY);
    return nvs && vcard_is_duplicate(nvs, tmp, len);
}

/**
 * \brief Adds peer vCard to first free slot after validation and duplicate check.
 *
 * Also stores the time of adding when the clock is set.
 * \param vcard vCard text, terminator optional.
 * \param len Input length.
 * \param err Output error buffer.
 * \param err_len Error buffer size.
 * \return `true` on successful storage.
 */
bool vcard_store_add(const char* vcard, size_t len, char* err, size_t err_len) {
    char tmp[VCARD_MAX_LEN + 1];
    if (!vcard_prepare(vcard, len, tmp, &len, err, err_len)) {
        return false;
    }
    StoreLock lock(g_store_mutex);
    vcard_load_cards();
    if (g_card_count >= VCARD_MAX_CARDS) {
        set_err(err, err_len, "vCard list full");
        return false;
    }

    NvsScope nvs(VCARD_NAMESPACE, NVS_READWRITE);
    if (!nvs) {
        set_err(err, err_len, "NVS open failed");
        return false;
    }

    if (vcard_is_duplicate(nvs, tmp, len)) {
        set_err(err, err_len, "Duplicate vCard");
        return false;
    }

    int free_slot = -1;
    for (uint16_t i = 0; i < VCARD_MAX_CARDS; i++) {
        if (!g_cards[i].used) {
            free_slot = static_cast<int>(i);
            break;
        }
    }

    if (free_slot < 0) {
        set_err(err, err_len, "vCard list full");
        return false;
    }

    const auto slot = static_cast<uint16_t>(free_slot);
    char key[8];
    vcard_key_for_slot(key, sizeof(key), slot);
    esp_err_t ret = cdc::core::nvsSetBulkStr(nvs, key, tmp);
    if (ret == ESP_OK) {
        const cdc::hal::IRtc* rtc = cdc::hal::getRtcInstance();
        const uint32_t added = (rtc && rtc->isTimeSet()) ? static_cast<uint32_t>(time(nullptr)) : 0;
        vcard_time_key_for_slot(key, sizeof(key), slot);
        ret = nvs_set_u32(nvs, key, added);
    }
    if (ret == ESP_OK) {
        ret = nvs.commit();
    }
    if (ret != ESP_OK) {
        set_write_err(ret, err, err_len);
        return false;
    }

    vcard_set_meta(slot, tmp);
    g_card_count++;
    return true;
}

/**
 * \brief Overwrites the vCard stored at slot in place after validation.
 * \param slot Slot index of an existing stored card.
 * \param vcard New vCard text, terminator optional.
 * \param len New vCard length.
 * \param err Output error buffer.
 * \param err_len Error buffer size.
 * \return `true` on successful update.
 */
bool vcard_store_update(uint16_t slot, const char* vcard, size_t len, char* err, size_t err_len) {
    char tmp[VCARD_MAX_LEN + 1];
    if (!vcard_prepare(vcard, len, tmp, &len, err, err_len)) {
        return false;
    }
    StoreLock lock(g_store_mutex);
    vcard_load_cards();
    if (slot >= VCARD_MAX_CARDS || !g_cards[slot].used) {
        set_err(err, err_len, "No such vCard");
        return false;
    }

    NvsScope nvs(VCARD_NAMESPACE, NVS_READWRITE);
    if (!nvs) {
        set_err(err, err_len, "NVS open failed");
        return report_vcard_change(false);
    }

    char key[8];
    vcard_key_for_slot(key, sizeof(key), slot);
    esp_err_t ret = cdc::core::nvsSetBulkStr(nvs, key, tmp);
    if (ret == ESP_OK) {
        ret = nvs.commit();
    }
    if (ret != ESP_OK) {
        set_write_err(ret, err, err_len);
        return report_vcard_change(false);
    }

    vcard_set_meta(slot, tmp);
    return report_vcard_change(true);
}

/**
 * \brief Deletes peer vCard at slot index.
 * \param slot Slot index.
 * \return `true` on successful deletion.
 */
bool vcard_store_delete(uint16_t slot) {
    StoreLock lock(g_store_mutex);
    vcard_load_cards();
    if (slot >= VCARD_MAX_CARDS || !g_cards[slot].used) {
        return false;
    }
    NvsScope nvs(VCARD_NAMESPACE, NVS_READWRITE);
    if (!nvs) {
        return report_vcard_change(false);
    }
    char key[8];
    vcard_key_for_slot(key, sizeof(key), slot);
    esp_err_t ret = nvs_erase_key(nvs, key);
    if (ret == ESP_OK) {
        vcard_time_key_for_slot(key, sizeof(key), slot);
        const esp_err_t time_ret = nvs_erase_key(nvs, key);
        if (time_ret != ESP_ERR_NVS_NOT_FOUND) ret = time_ret;
    }
    if (ret == ESP_OK) {
        ret = nvs.commit();
    }
    if (ret != ESP_OK) return report_vcard_change(false);
    g_cards[slot].used = false;
    g_card_count--;
    return report_vcard_change(true);
}

/**
 * \brief Retrieves raw vCard text from slot.
 * \param slot Slot index.
 * \param out Output buffer.
 * \param max_len Output buffer size.
 * \return Number of copied bytes.
 */
size_t vcard_store_get(uint16_t slot, char* out, size_t max_len) {
    if (!out || max_len == 0) return 0;
    StoreLock lock(g_store_mutex);
    vcard_load_cards();
    if (slot >= VCARD_MAX_CARDS || !g_cards[slot].used) {
        return 0;
    }

    NvsScope nvs(VCARD_NAMESPACE, NVS_READONLY);
    char tmp[VCARD_MAX_LEN + 1];
    if (!nvs || !vcard_read_slot(nvs, slot, tmp)) return 0;
    size_t len = strlen(tmp);
    if (len >= max_len) len = max_len - 1;
    memcpy(out, tmp, len);
    out[len] = '\0';
    return len;
}

/**
 * \brief Reads the time a card slot was filled.
 * \param slot Slot index.
 * \return Seconds since the epoch, or 0 when unknown (clock not set when the
 *         card was added, or no such card).
 */
uint32_t vcard_store_get_added_at(uint16_t slot) {
    StoreLock lock(g_store_mutex);
    vcard_load_cards();
    if (slot >= VCARD_MAX_CARDS || !g_cards[slot].used) return 0;

    NvsScope nvs(VCARD_NAMESPACE, NVS_READONLY);
    if (!nvs) return 0;
    char key[8];
    vcard_time_key_for_slot(key, sizeof(key), slot);
    uint32_t added = 0;
    if (nvs_get_u32(nvs, key, &added) != ESP_OK) added = 0;
    return added;
}

/**
 * \brief Retrieves cached display label for slot.
 * \param slot Slot index.
 * \param out Output label buffer.
 * \param max_len Output buffer size.
 * \return `true` on success.
 */
bool vcard_store_get_display(uint16_t slot, char* out, size_t max_len) {
    if (!out || max_len == 0) return false;
    StoreLock lock(g_store_mutex);
    vcard_load_cards();
    if (slot >= VCARD_MAX_CARDS || !g_cards[slot].used) {
        return false;
    }
    strncpy(out, g_cards[slot].display, max_len - 1);
    out[max_len - 1] = '\0';
    return true;
}

/**
 * \brief Returns slot indices of stored cards sorted by last name.
 * \param out_slots Output slot-index array.
 * \param max_slots Maximum writable entries.
 * \return Number of returned slot indices.
 */
uint16_t vcard_store_get_sorted(uint16_t* out_slots, uint16_t max_slots) {
    if (!out_slots || max_slots == 0) return 0;
    StoreLock lock(g_store_mutex);
    vcard_load_cards();

    uint16_t count = 0;
    for (uint16_t i = 0; i < VCARD_MAX_CARDS && count < max_slots; i++) {
        if (g_cards[i].used) {
            out_slots[count++] = i;
        }
    }

    for (uint16_t i = 0; i < count; i++) {
        for (uint16_t j = i + 1; j < count; j++) {
            uint16_t a = out_slots[i];
            uint16_t b = out_slots[j];
            if (strcasecmp(g_cards[a].last_name, g_cards[b].last_name) > 0) {
                uint16_t tmp = out_slots[i];
                out_slots[i] = out_slots[j];
                out_slots[j] = tmp;
            }
        }
    }
    return count;
}
