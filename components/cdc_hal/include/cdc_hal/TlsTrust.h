#pragma once

#include "esp_err.h"
#include "mbedtls/x509.h"

#include <cstdint>

namespace cdc::hal {

/**
 * \brief mbedTLS certificate verification flags that depend on the current date.
 */
constexpr uint32_t kTlsCertDateFlags = MBEDTLS_X509_BADCERT_EXPIRED | MBEDTLS_X509_BADCERT_FUTURE;

/**
 * \brief Applies the validity period rule to the verification flags of one certificate.
 *
 * A set clock keeps every flag, so an expired or not yet valid certificate fails
 * verification. An unset clock clears the date flags, except for a certificate
 * that expired before the firmware was built; every other check still applies.
 *
 * \param flags mbedTLS verification flags of one certificate in the chain.
 * \param clockSet `true` when the system clock is set (`IRtc::isTimeSet()`).
 * \param expiredAtBuild `true` when the certificate expired before the
 *        earliest time of the clock (`IRtc::getEarliestTime()`).
 * \return The flags the verification continues with.
 */
constexpr uint32_t tlsCertFlagsForClock(uint32_t flags, bool clockSet, bool expiredAtBuild) {
    if (clockSet) return flags;
    return (flags & ~kTlsCertDateFlags) | (expiredAtBuild ? MBEDTLS_X509_BADCERT_EXPIRED : 0);
}

/**
 * \brief Attaches the ESP-IDF certificate bundle with the validity period rule.
 *
 * Drop-in for `esp_crt_bundle_attach` in `esp_http_client_config_t::crt_bundle_attach`.
 * Every certificate of a server chain passes `tlsCertFlagsForClock()` with the
 * current `IRtc::isTimeSet()` state before the bundle checks its trust anchor.
 *
 * \param conf `mbedtls_ssl_config` to configure, or `nullptr` to only load the bundle.
 * \return Result of `esp_crt_bundle_attach()`.
 */
esp_err_t attachTlsTrust(void* conf);

} // namespace cdc::hal
