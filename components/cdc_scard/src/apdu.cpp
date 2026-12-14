/**
 * \brief ISO 7816 APDU parsing/building helpers for CDC Badge smartcard stack.
 *
 * Based on pico-openpgp (https://github.com/polhenarejos/pico-openpgp).
 */

#include "cdc_scard/apdu.h"
#include <string.h>

// CLA INS P1 P2.
static constexpr size_t APDU_HEADER_LEN = 4;
// Length bytes of the extended forms: 00 followed by a 2-byte Lc or Le.
static constexpr size_t APDU_EXT_LC_LEN = 3;
static constexpr size_t APDU_EXT_LE_LEN = 2;
// Ne encoded as 00 (short) or 0000 (extended).
static constexpr uint32_t APDU_SHORT_LE_MAX = 256;
static constexpr uint32_t APDU_EXT_LE_MAX = 65536;

static uint32_t short_le(uint8_t b) {
    return b == 0 ? APDU_SHORT_LE_MAX : b;
}

static uint16_t be16(const uint8_t *p) {
    return static_cast<uint16_t>((p[0] << 8) | p[1]);
}

static uint32_t ext_le(const uint8_t *p) {
    const uint16_t v = be16(p);
    return v == 0 ? APDU_EXT_LE_MAX : v;
}

/**
 * \brief Parses raw APDU bytes into structured representation.
 *
 * The case follows from the body length L (bytes after the header) and its
 * first bytes B1, B2||B3, as in ISO/IEC 7816-3 12.1.3:
 * L = 0 case 1; L = 1 case 2S; L = 1 + B1 (B1 != 0) case 3S;
 * L = 2 + B1 (B1 != 0) case 4S; L = 3 and B1 = 0 case 2E;
 * L = 3 + (B2||B3), B1 = 0, (B2||B3) != 0 case 3E;
 * L = 5 + (B2||B3), B1 = 0, (B2||B3) != 0 case 4E. Every other form is
 * malformed.
 *
 * \param raw Raw APDU buffer.
 * \param raw_len Length of `raw`.
 * \param apdu Output APDU structure.
 * \return `true` if the bytes form one of the seven cases.
 */
bool apdu_parse(const uint8_t *raw, size_t raw_len, apdu_t *apdu) {
    if (!raw || !apdu || raw_len < APDU_HEADER_LEN) {
        return false;
    }

    memset(apdu, 0, sizeof(apdu_t));

    apdu->cla = raw[0];
    apdu->ins = raw[1];
    apdu->p1  = raw[2];
    apdu->p2  = raw[3];

    const uint8_t *body = raw + APDU_HEADER_LEN;
    const size_t body_len = raw_len - APDU_HEADER_LEN;

    if (body_len == 0) {
        return true;  // case 1
    }
    if (body_len == 1) {
        apdu->le = short_le(body[0]);  // case 2S
        return true;
    }

    if (body[0] != 0) {
        const size_t nc = body[0];
        if (body_len != 1 + nc && body_len != 2 + nc) {
            return false;
        }
        apdu->lc = static_cast<uint16_t>(nc);
        apdu->data = body + 1;
        if (body_len == 2 + nc) {
            apdu->le = short_le(body[1 + nc]);  // case 4S
        }
        return true;  // case 3S or 4S
    }

    if (body_len == APDU_EXT_LC_LEN) {
        apdu->extended = true;
        apdu->le = ext_le(body + 1);  // case 2E
        return true;
    }
    if (body_len < APDU_EXT_LC_LEN) {
        return false;
    }

    const size_t nc = be16(body + 1);
    if (nc == 0) {
        return false;
    }
    if (body_len != APDU_EXT_LC_LEN + nc &&
        body_len != APDU_EXT_LC_LEN + nc + APDU_EXT_LE_LEN) {
        return false;
    }
    apdu->extended = true;
    apdu->lc = static_cast<uint16_t>(nc);
    apdu->data = body + APDU_EXT_LC_LEN;
    if (body_len == APDU_EXT_LC_LEN + nc + APDU_EXT_LE_LEN) {
        apdu->le = ext_le(body + APDU_EXT_LC_LEN + nc);  // case 4E
    }
    return true;  // case 3E or 4E
}

/**
 * \brief Matches SELECT-by-DF-name data against an application's AID.
 * \param aid Registered AID.
 * \param aid_len Length of `aid`.
 * \param data SELECT data.
 * \param data_len Length of `data`.
 * \return Number of matching bytes, 0 when `data` does not name `aid`.
 */
size_t apdu_aid_match(const uint8_t *aid, size_t aid_len,
                      const uint8_t *data, size_t data_len) {
    if (!aid || !data || aid_len == 0) {
        return 0;
    }
    if (data_len >= aid_len) {
        return memcmp(data, aid, aid_len) == 0 ? aid_len : 0;
    }
    if (data_len < APDU_AID_RID_LEN) {
        return 0;
    }
    return memcmp(data, aid, data_len) == 0 ? data_len : 0;
}

/**
 * \brief Builds APDU response payload with status word trailer.
 * \param buf Output response buffer.
 * \param buf_max Capacity of `buf`.
 * \param data Optional payload bytes.
 * \param data_len Payload length.
 * \param sw ISO7816 status word.
 * \return Total bytes written to `buf`.
 */
size_t apdu_build_response(uint8_t *buf, size_t buf_max,
                           const uint8_t *data, size_t data_len,
                           uint16_t sw) {
    if (!buf || buf_max < 2) {
        return 0;
    }

    size_t total = data_len + 2;
    if (total > buf_max) {
        // Truncate data if necessary
        data_len = buf_max - 2;
        total = buf_max;
    }

    if (data && data_len > 0) {
        memcpy(buf, data, data_len);
    }

    buf[data_len] = (sw >> 8) & 0xFF;
    buf[data_len + 1] = sw & 0xFF;

    return total;
}
