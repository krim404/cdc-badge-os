#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* OpenPGP password management (PW1/PW3). */
void pin_storage_openpgp_init(void);
bool pin_storage_openpgp_verify_pw1(const char *pin);
bool pin_storage_openpgp_verify_pw3(const char *pin);
bool pin_storage_openpgp_change_pw1(const char *new_pin);
bool pin_storage_openpgp_change_pw3(const char *new_pin);

/* OpenPGP KDF-DO path: PW1/PW3 references are host-supplied pre-hashes. */
bool pin_storage_openpgp_verify_pw1_raw(const uint8_t *data, size_t len);
bool pin_storage_openpgp_verify_pw3_raw(const uint8_t *data, size_t len);
bool pin_storage_openpgp_set_pw1_raw(const uint8_t *data, size_t len);
bool pin_storage_openpgp_set_pw3_raw(const uint8_t *data, size_t len);
uint8_t pin_storage_openpgp_pw1_retries(void);
uint8_t pin_storage_openpgp_pw3_retries(void);
void pin_storage_openpgp_reset_pw1_retries(void);
void pin_storage_openpgp_reset_pw3_retries(void);
bool pin_storage_openpgp_pw1_blocked(void);
bool pin_storage_openpgp_pw3_blocked(void);
/* Length of the stored PW1/PW3 reference in bytes. */
uint8_t pin_storage_openpgp_pw1_length(void);
uint8_t pin_storage_openpgp_pw3_length(void);
/* Number of stored PW1/PW3 changes since boot (wraps). */
uint32_t pin_storage_openpgp_change_count(void);
/* PW1 and PW3 back to their defaults, with the default number of attempts. */
bool pin_storage_openpgp_reset(void);
/* Attempts of PW1, Resetting Code and PW3 (1 to 99); PW1 and PW3 get them at once. */
bool pin_storage_openpgp_set_retry_limits(uint8_t pw1, uint8_t rc, uint8_t pw3);
uint8_t pin_storage_openpgp_rc_retry_limit(void);

/* Badge PIN status (shared between modules): false only while not provisioned. */
bool pin_storage_is_set(void);

/* FIDO2 ClientPIN support backed by the badge PIN: available once a PIN is set. */
bool pin_storage_fido2_available(void);
/* Verifies a ClientPIN hash through the remote badge PIN counter. */
bool pin_storage_verify_fido2_hash(const uint8_t* hash_in);

/* Minimum length of a new badge PIN (CTAP2 minPINLength). */
uint8_t pin_storage_get_min_pin_floor(void);

#ifdef __cplusplus
}
#endif
