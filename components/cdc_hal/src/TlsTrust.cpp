#include "cdc_hal/TlsTrust.h"

#include "cdc_hal/IRtc.h"
#include "esp_crt_bundle.h"
#include "mbedtls/ssl.h"

/**
 * \brief Bundle verify callback that `esp_crt_bundle_attach()` installs.
 *
 * Defined in ESP-IDF `esp_crt_bundle.c` without a declaration in its public header.
 */
extern "C" int esp_crt_verify_callback(void* buf, mbedtls_x509_crt* crt, int depth, uint32_t* flags);

namespace cdc::hal {

namespace {

/**
 * \brief mbedTLS verify callback: applies the validity period rule, then the bundle check.
 * \param ctx Verify context, passed through to the bundle callback.
 * \param crt Certificate at `depth` in the server chain.
 * \param depth Position in the chain, 0 for the server certificate.
 * \param flags Verification flags of `crt`, updated in place.
 * \return Result of the bundle callback.
 */
int verifyWithClockRule(void* ctx, mbedtls_x509_crt* crt, int depth, uint32_t* flags) {
    const IRtc* rtc = getRtcInstance();
    mbedtls_x509_time earliest;
    const bool expiredAtBuild = rtc &&
                                mbedtls_x509_time_gmtime(rtc->getEarliestTime(), &earliest) == 0 &&
                                mbedtls_x509_time_cmp(&crt->valid_to, &earliest) < 0;
    *flags = tlsCertFlagsForClock(*flags, rtc && rtc->isTimeSet(), expiredAtBuild);
    return esp_crt_verify_callback(ctx, crt, depth, flags);
}

} // namespace

esp_err_t attachTlsTrust(void* conf) {
    const esp_err_t err = esp_crt_bundle_attach(conf);
    if (err == ESP_OK && conf) {
        mbedtls_ssl_conf_verify(static_cast<mbedtls_ssl_config*>(conf), verifyWithClockRule, nullptr);
    }
    return err;
}

} // namespace cdc::hal
