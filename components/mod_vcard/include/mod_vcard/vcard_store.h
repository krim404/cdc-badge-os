#pragma once

#include <cstddef>
#include <cstdint>

/// Largest vCard text in bytes, terminator excluded.
#define VCARD_MAX_LEN   768
#define VCARD_MAX_CARDS 100
/// Error text of a card refused because the storage is full.
#define VCARD_ERR_STORAGE_FULL "Storage full"

/**
 * \brief Structured representation of an own vCard for editor/wizard use.
 *
 * Field sizes are bounded so any single field can be edited via T9InputView
 * (T9InputView::MAX_TEXT_LEN bytes).
 */
typedef struct {
    char given_name[48];
    char family_name[48];
    char formatted_name[96];
    char organization[64];
    char title[64];
    char email[96];
    char tel_home[32];
    char tel_cell[32];
    char tel_work[32];
    char url[128];
    char impp_telegram[64];
    char impp_signal[64];
    char impp_matrix[96];
    char impp_threema[32];
    char social_profile[128];
    char note[128];
} vcard_data_t;

/*
 * Every function is safe to call from several tasks. Functions that take a
 * vCard text and its length read only `[vcard, vcard + len)` and accept a text
 * that is exactly one vCard 4.0 object of at most VCARD_MAX_LEN bytes.
 */

bool vcard_store_set_own(const char* vcard, size_t len, char* err, size_t err_len);
size_t vcard_store_get_own(char* out, size_t max_len);
size_t vcard_filter_empty_fields(char* vcard, size_t len);
bool vcard_store_has_own(void);
bool vcard_store_clear_own(void);
bool vcard_store_get_display_own(char* out, size_t max_len);
void vcard_store_init(void);
uint16_t vcard_store_count(void);
bool vcard_store_add(const char* vcard, size_t len, char* err, size_t err_len);

/**
 * \brief Reports whether a vCard is already stored.
 * \param vcard Candidate vCard text, terminator optional.
 * \param len Candidate length.
 * \return `true` if a stored card matches \p vcard byte for byte once the
 *         empty fields of \p vcard are removed, as storing does.
 */
bool vcard_store_contains(const char* vcard, size_t len);

bool vcard_store_delete(uint16_t slot);

/**
 * \brief Overwrites the vCard stored at \p slot in place after validation.
 * \param slot Slot index of an existing stored card.
 * \param vcard New vCard text.
 * \param len New vCard length.
 * \param err Output error buffer.
 * \param err_len Error buffer size.
 * \return `true` on successful update.
 */
bool vcard_store_update(uint16_t slot, const char* vcard, size_t len, char* err, size_t err_len);

size_t vcard_store_get(uint16_t slot, char* out, size_t max_len);

/**
 * \brief Time a received card was added.
 * \param slot Slot index.
 * \return Seconds since the epoch, or 0 when unknown.
 */
uint32_t vcard_store_get_added_at(uint16_t slot);
bool vcard_store_get_display(uint16_t slot, char* out, size_t max_len);
uint16_t vcard_store_get_sorted(uint16_t* out_slots, uint16_t max_slots);

/**
 * \brief Parses vCard 4.0 raw text into a structured vcard_data_t.
 *
 * The one parser for list labels, detail view, QR title and editor. Folded
 * lines are unfolded and TEXT values unescaped (RFC 6350 3.2, 3.4); group
 * prefixes are ignored; the first property of each field wins. Values longer
 * than their field are cut at a character boundary.
 * \param raw Null-terminated vCard text (may contain CRLF or LF line endings).
 * \param out Output struct (zeroed before parsing).
 * \return `true` if input looked like a vCard (BEGIN:VCARD seen).
 */
bool vcard_parse_to_struct(const char* raw, vcard_data_t* out);

/**
 * \brief Generates vCard 4.0 text from a structured vcard_data_t.
 *
 * With \p original, every line of that card stays in place except the first
 * property of each editor field: its group, name and parameters stay and its
 * value is replaced, or the line is dropped when the field is empty. Fields
 * the original lacks are appended in editor order. FN is always written,
 * from the display name or else the name parts. TEXT values are escaped,
 * lines end in CRLF and are folded at 75 octets (RFC 6350 3.2, 3.4).
 * \param data Input struct.
 * \param original Card being edited, or nullptr for a new card.
 * \param out_buf Output buffer.
 * \param buf_len Output buffer size (should be >= VCARD_MAX_LEN + 1).
 * \return Length of generated vCard text (excluding terminator), or 0 when it
 *         does not fit.
 */
size_t vcard_generate_from_struct(const vcard_data_t* data, const char* original,
                                  char* out_buf, size_t buf_len);
