/**
 * \brief User id from the cardholder name (DO 5B, OpenPGP Smart Card
 *        Application 3.4.1 §4.4.3.3).
 *
 * The name has the form "Surname<<Given<Names" ("<" separates name parts).
 */

#pragma once
#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

/**
 * \brief Writes the cardholder name as a user id: "Given Names Surname".
 *        Every "<" becomes a space; spaces at the ends and repeated spaces go.
 * \param name NUL-terminated cardholder name.
 * \param out Output, NUL-terminated.
 * \param out_size Capacity of `out`.
 * \return Length written, 0 (and an empty `out`) for an empty name or one
 *         that does not fit.
 */
size_t cardholder_name_to_uid(const char *name, char *out, size_t out_size);

#ifdef __cplusplus
}
#endif
