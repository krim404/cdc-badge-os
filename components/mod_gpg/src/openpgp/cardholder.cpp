/**
 * \brief User id from the cardholder name (see cardholder.h).
 */

#include "mod_gpg/openpgp/cardholder.h"

#include <string.h>

namespace {

constexpr char kSeparator = '<';

/// Appends `src[0..len)` with "<" as space, single spaces only, none at the
/// start of `out`. \return false when `out` is full.
bool append_part(const char *src, size_t len, char *out, size_t out_size, size_t *pos) {
    for (size_t i = 0; i < len; ++i) {
        const char c = (src[i] == kSeparator) ? ' ' : src[i];
        if (c == ' ' && (*pos == 0 || out[*pos - 1] == ' ')) continue;
        if (*pos + 1 >= out_size) return false;
        out[(*pos)++] = c;
    }
    return true;
}

}  // namespace

size_t cardholder_name_to_uid(const char *name, char *out, size_t out_size) {
    if (!out || out_size == 0) return 0;
    out[0] = '\0';
    if (!name) return 0;
    const size_t len = strlen(name);
    const char *split = strstr(name, "<<");
    size_t pos = 0;
    bool ok;
    if (split) {
        const size_t surname_len = static_cast<size_t>(split - name);
        ok = append_part(split + 2, len - surname_len - 2, out, out_size, &pos) &&
             append_part(" ", 1, out, out_size, &pos) &&
             append_part(name, surname_len, out, out_size, &pos);
    } else {
        ok = append_part(name, len, out, out_size, &pos);
    }
    while (ok && pos > 0 && out[pos - 1] == ' ') pos--;
    if (!ok) pos = 0;
    out[pos] = '\0';
    return pos;
}
