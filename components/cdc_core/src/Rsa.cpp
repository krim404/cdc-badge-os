/**
 * \brief Software RSA (see Rsa.h).
 */

// The key arithmetic of the stored keys (prime factors only) is no part of the
// PSA API, so this file uses the private interface of the crypto library. Its
// headers declare it only when included with this macro before any other.
#define MBEDTLS_DECLARE_PRIVATE_IDENTIFIERS
#include <mbedtls/private/bignum.h>
#include <mbedtls/private/ctr_drbg.h>
#include <mbedtls/private/entropy.h>
#include <mbedtls/private/rsa.h>
#include <mbedtls/platform_util.h>

#include "cdc_core/Rsa.h"
#include "cdc_core/feature_flags.h"
#include "cdc_log.h"

#include <esp_random.h>
#include <esp_attr.h>
#include <string.h>

static const char* TAG = "RSA";

namespace cdc::crypto {

/**
 * \brief mbedTLS RNG callback for blinding and padding, backed by the ESP
 *        hardware RNG. Key generation uses the secure-element TRNG instead.
 */
static int rsa_rng(void* ctx, unsigned char* out, size_t len) {
    (void)ctx;
    esp_fill_random(out, len);
    return 0;
}

/**
 * \brief mbedTLS entropy callback on the RandomFn that \p random points to.
 * \return 0, or MBEDTLS_ERR_ENTROPY_SOURCE_FAILED when it cannot deliver.
 */
static int rsa_entropy(void* random, unsigned char* out, size_t len) {
    return (*static_cast<const RandomFn*>(random))(out, len) ? 0 : MBEDTLS_ERR_ENTROPY_SOURCE_FAILED;
}

static bool supported_bits(size_t bits) { return bits == 1024 || bits == 2048 || bits == 3072 || bits == 4096; }

/**
 * \brief Reads a big-endian u16 from a buffer and advances the cursor.
 */
static bool rd_u16(const uint8_t* b, size_t len, size_t* pos, uint16_t* out) {
    if (*pos + 2 > len) return false;
    *out = static_cast<uint16_t>((b[*pos] << 8) | b[*pos + 1]);
    *pos += 2;
    return true;
}

/**
 * \brief Fills \p rsa from the public exponent and the prime factors: N = P*Q,
 *        D = 1/E mod lcm(P-1, Q-1) and the CRT values. The caller checks the
 *        result with mbedtls_rsa_check_privkey().
 * \return `0` or an error of the crypto library.
 */
static int rsa_from_factors(mbedtls_rsa_context* rsa, const uint8_t* e, size_t e_len, const uint8_t* p,
                            size_t p_len, const uint8_t* q, size_t q_len) {
    mbedtls_mpi& N = rsa->MBEDTLS_PRIVATE(N);
    mbedtls_mpi& E = rsa->MBEDTLS_PRIVATE(E);
    mbedtls_mpi& D = rsa->MBEDTLS_PRIVATE(D);
    mbedtls_mpi& P = rsa->MBEDTLS_PRIVATE(P);
    mbedtls_mpi& Q = rsa->MBEDTLS_PRIVATE(Q);
    mbedtls_mpi p1, q1, gcd, lcm;
    mbedtls_mpi_init(&p1);
    mbedtls_mpi_init(&q1);
    mbedtls_mpi_init(&gcd);
    mbedtls_mpi_init(&lcm);
    int rc = mbedtls_mpi_read_binary(&E, e, e_len);
    if (rc == 0) rc = mbedtls_mpi_read_binary(&P, p, p_len);
    if (rc == 0) rc = mbedtls_mpi_read_binary(&Q, q, q_len);
    // The primality test refuses numbers with leading zero limbs.
    if (rc == 0) rc = mbedtls_mpi_shrink(&P, 0);
    if (rc == 0) rc = mbedtls_mpi_shrink(&Q, 0);
    if (rc == 0 && (mbedtls_mpi_cmp_int(&P, 2) <= 0 || mbedtls_mpi_cmp_int(&Q, 2) <= 0 ||
                    mbedtls_mpi_get_bit(&E, 0) == 0)) {
        rc = MBEDTLS_ERR_RSA_BAD_INPUT_DATA;
    }
    if (rc == 0) rc = mbedtls_mpi_mul_mpi(&N, &P, &Q);
    if (rc == 0) rc = mbedtls_mpi_sub_int(&p1, &P, 1);
    if (rc == 0) rc = mbedtls_mpi_sub_int(&q1, &Q, 1);
    if (rc == 0) rc = mbedtls_mpi_gcd(&gcd, &p1, &q1);
    if (rc == 0) rc = mbedtls_mpi_mul_mpi(&lcm, &p1, &q1);
    if (rc == 0) rc = mbedtls_mpi_div_mpi(&lcm, nullptr, &lcm, &gcd);
    if (rc == 0) rc = mbedtls_mpi_inv_mod(&D, &E, &lcm);
    if (rc == 0) rc = mbedtls_mpi_mod_mpi(&rsa->MBEDTLS_PRIVATE(DP), &D, &p1);
    if (rc == 0) rc = mbedtls_mpi_mod_mpi(&rsa->MBEDTLS_PRIVATE(DQ), &D, &q1);
    if (rc == 0) rc = mbedtls_mpi_inv_mod(&rsa->MBEDTLS_PRIVATE(QP), &Q, &P);
    if (rc == 0) rsa->MBEDTLS_PRIVATE(len) = mbedtls_mpi_size(&N);
    mbedtls_mpi_free(&p1);
    mbedtls_mpi_free(&q1);
    mbedtls_mpi_free(&gcd);
    mbedtls_mpi_free(&lcm);
    return rc;
}

/**
 * \brief Parses a private-key blob and imports it into an RSA context.
 *        On success the caller owns \p rsa and must free it.
 */
static bool rsa_load_ctx(const uint8_t* blob, size_t blob_len, mbedtls_rsa_context* rsa) {
    if (!blob) return false;
    size_t pos = 0;
    uint16_t n_bits = 0, e_len = 0, p_len = 0, q_len = 0;
    if (!rd_u16(blob, blob_len, &pos, &n_bits)) return false;
    if (!rd_u16(blob, blob_len, &pos, &e_len)) return false;
    if (e_len == 0 || pos + e_len > blob_len) return false;
    const uint8_t* e = blob + pos; pos += e_len;
    if (!rd_u16(blob, blob_len, &pos, &p_len)) return false;
    if (p_len == 0 || pos + p_len > blob_len) return false;
    const uint8_t* p = blob + pos; pos += p_len;
    if (!rd_u16(blob, blob_len, &pos, &q_len)) return false;
    if (q_len == 0 || pos + q_len > blob_len) return false;
    const uint8_t* q = blob + pos;

    mbedtls_rsa_init(rsa);
    mbedtls_rsa_set_padding(rsa, MBEDTLS_RSA_PKCS_V15, MBEDTLS_MD_NONE);
    int rc = rsa_from_factors(rsa, e, e_len, p, p_len, q, q_len);
    if (rc == 0) rc = mbedtls_rsa_check_privkey(rsa);
    if (rc != 0 || mbedtls_rsa_get_len(rsa) * 8 != n_bits) {
        mbedtls_rsa_free(rsa);
        return false;
    }
    return true;
}

/** \brief Miller-Rabin rounds for imported factors (error probability <= 2^-100). */
static constexpr int RSA_PRIME_ROUNDS = 50;

/**
 * \brief Checks that the factors of a completed key are prime (Miller-Rabin
 *        with a random source).
 */
static bool rsa_factors_prime(mbedtls_rsa_context* rsa) {
    return mbedtls_mpi_is_prime_ext(&rsa->MBEDTLS_PRIVATE(P), RSA_PRIME_ROUNDS, rsa_rng, nullptr) == 0 &&
           mbedtls_mpi_is_prime_ext(&rsa->MBEDTLS_PRIVATE(Q), RSA_PRIME_ROUNDS, rsa_rng, nullptr) == 0;
}

/**
 * \brief Canonically serialises an RSA context (primes + exponent) into a blob.
 */
static bool rsa_serialize(mbedtls_rsa_context* rsa, uint8_t* out, size_t cap, size_t* out_len) {
    const mbedtls_mpi& P = rsa->MBEDTLS_PRIVATE(P);
    const mbedtls_mpi& Q = rsa->MBEDTLS_PRIVATE(Q);
    const mbedtls_mpi& E = rsa->MBEDTLS_PRIVATE(E);
    bool ok = false;
    do {
        const size_t n_len = mbedtls_rsa_get_len(rsa);
        const uint16_t n_bits = static_cast<uint16_t>(n_len * 8);
        const size_t half = n_len / 2;
        size_t e_len = mbedtls_mpi_size(&E);
        if (e_len == 0) e_len = 1;
        const size_t total = 2 + 2 + e_len + 2 + half + 2 + half;
        if (total > cap) break;

        size_t pos = 0;
        out[pos++] = static_cast<uint8_t>((n_bits >> 8) & 0xFF);
        out[pos++] = static_cast<uint8_t>(n_bits & 0xFF);
        out[pos++] = static_cast<uint8_t>((e_len >> 8) & 0xFF);
        out[pos++] = static_cast<uint8_t>(e_len & 0xFF);
        if (mbedtls_mpi_write_binary(&E, out + pos, e_len) != 0) break;
        pos += e_len;
        out[pos++] = static_cast<uint8_t>((half >> 8) & 0xFF);
        out[pos++] = static_cast<uint8_t>(half & 0xFF);
        if (mbedtls_mpi_write_binary(&P, out + pos, half) != 0) break;
        pos += half;
        out[pos++] = static_cast<uint8_t>((half >> 8) & 0xFF);
        out[pos++] = static_cast<uint8_t>(half & 0xFF);
        if (mbedtls_mpi_write_binary(&Q, out + pos, half) != 0) break;
        pos += half;
        *out_len = pos;
        ok = true;
    } while (0);
    return ok;
}

bool rsaBuildKey(uint16_t n_bits, const uint8_t* e, size_t e_len,
                        const uint8_t* p, size_t p_len, const uint8_t* q, size_t q_len,
                        uint8_t* blob_out, size_t blob_cap, size_t* blob_len_out) {
    if (!e || !p || !q || !blob_out || !blob_len_out) return false;
    if (e_len == 0 || p_len == 0 || q_len == 0) return false;

    mbedtls_rsa_context rsa;
    mbedtls_rsa_init(&rsa);
    mbedtls_rsa_set_padding(&rsa, MBEDTLS_RSA_PKCS_V15, MBEDTLS_MD_NONE);
    bool ok = false;
    int rc = rsa_from_factors(&rsa, e, e_len, p, p_len, q, q_len);
    if (rc == 0) rc = mbedtls_rsa_check_privkey(&rsa);
    if (rc == 0 && !rsa_factors_prime(&rsa)) {
        LOG_W(TAG, "RSA import rejected: factors not prime");
    } else if (rc == 0) {
        const size_t bits = mbedtls_rsa_get_len(&rsa) * 8;
        if (supported_bits(bits) && n_bits == bits) {
            ok = rsa_serialize(&rsa, blob_out, blob_cap, blob_len_out);
        } else {
            LOG_W(TAG, "RSA import rejected: %zu bits (declared %u)", bits, n_bits);
        }
    } else {
        LOG_W(TAG, "RSA import invalid key material (rc=-0x%04x)", -rc);
    }
    mbedtls_rsa_free(&rsa);
    return ok;
}

/** \brief Whether \p value equals the \p len big-endian bytes at \p be. */
static bool mpi_equals(const mbedtls_mpi& value, const uint8_t* be, size_t len) {
    mbedtls_mpi other;
    mbedtls_mpi_init(&other);
    const bool equal = mbedtls_mpi_read_binary(&other, be, len) == 0 && mbedtls_mpi_cmp_mpi(&value, &other) == 0;
    mbedtls_mpi_free(&other);
    return equal;
}

bool rsaCrtMatches(const uint8_t* blob, size_t blob_len, const uint8_t* dp, size_t dp_len,
                   const uint8_t* dq, size_t dq_len, const uint8_t* qinv, size_t qinv_len) {
    mbedtls_rsa_context rsa;
    if (!rsa_load_ctx(blob, blob_len, &rsa)) return false;
    const bool ok = mpi_equals(rsa.MBEDTLS_PRIVATE(DP), dp, dp_len) &&
                    mpi_equals(rsa.MBEDTLS_PRIVATE(DQ), dq, dq_len) &&
                    mpi_equals(rsa.MBEDTLS_PRIVATE(QP), qinv, qinv_len);
    mbedtls_rsa_free(&rsa);
    return ok;
}

bool rsaGenerateKey(uint16_t n_bits, RandomFn random, uint8_t* blob_out, size_t blob_cap, size_t* blob_len_out) {
    if (!supported_bits(n_bits) || !random || !blob_out || !blob_len_out) return false;

    mbedtls_rsa_context rsa;
    mbedtls_rsa_init(&rsa);
    mbedtls_rsa_set_padding(&rsa, MBEDTLS_RSA_PKCS_V15, MBEDTLS_MD_NONE);
    // Key generation draws from a CTR_DRBG seeded and reseeded from random.
    mbedtls_ctr_drbg_context drbg;
    mbedtls_ctr_drbg_init(&drbg);
    bool ok = false;
    int rc = mbedtls_ctr_drbg_seed(&drbg, rsa_entropy, &random, nullptr, 0);
    if (rc == 0) {
        rc = mbedtls_rsa_gen_key(&rsa, mbedtls_ctr_drbg_random, &drbg, n_bits, 65537);
    }
    if (rc == 0) {
        ok = rsa_serialize(&rsa, blob_out, blob_cap, blob_len_out);
    } else {
        LOG_E(TAG, "RSA-%u keygen failed (rc=-0x%04x)", n_bits, -rc);
    }
    mbedtls_ctr_drbg_free(&drbg);
    mbedtls_rsa_free(&rsa);
    return ok;
}

bool rsaPublicKey(const uint8_t* blob, size_t blob_len,
                         uint8_t* n_out, size_t n_cap, size_t* n_len_out,
                         uint8_t* e_out, size_t e_cap, size_t* e_len_out) {
    if (!n_out || !e_out || !n_len_out || !e_len_out) return false;
    mbedtls_rsa_context rsa;
    if (!rsa_load_ctx(blob, blob_len, &rsa)) return false;

    bool ok = false;
    const mbedtls_mpi& N = rsa.MBEDTLS_PRIVATE(N);
    const mbedtls_mpi& E = rsa.MBEDTLS_PRIVATE(E);
    do {
        const size_t n_len = mbedtls_rsa_get_len(&rsa);
        size_t e_len = mbedtls_mpi_size(&E);
        if (e_len == 0) e_len = 1;
        if (n_len > n_cap || e_len > e_cap) break;
        if (mbedtls_mpi_write_binary(&N, n_out, n_len) != 0) break;
        if (mbedtls_mpi_write_binary(&E, e_out, e_len) != 0) break;
        *n_len_out = n_len;
        *e_len_out = e_len;
        ok = true;
    } while (0);
    mbedtls_rsa_free(&rsa);
    return ok;
}

bool rsaPrivate(const uint8_t* blob, size_t blob_len, const uint8_t* in, size_t len, uint8_t* out) {
    if (!in || !out) return false;
    mbedtls_rsa_context rsa;
    if (!rsa_load_ctx(blob, blob_len, &rsa)) return false;
    const bool ok = len == mbedtls_rsa_get_len(&rsa) && mbedtls_rsa_private(&rsa, rsa_rng, nullptr, in, out) == 0;
    mbedtls_rsa_free(&rsa);
    if (!ok) wipe(out, len);
    return ok;
}

bool rsaSign(const uint8_t* blob, size_t blob_len,
                  const uint8_t* digestinfo, size_t di_len,
                  uint8_t* sig_out, size_t sig_cap, size_t* sig_len_out) {
    if (!digestinfo || di_len == 0 || !sig_out || !sig_len_out) return false;
    mbedtls_rsa_context rsa;
    if (!rsa_load_ctx(blob, blob_len, &rsa)) return false;

    bool ok = false;
    const size_t klen = mbedtls_rsa_get_len(&rsa);
    if (klen <= sig_cap) {
        int rc = mbedtls_rsa_pkcs1_sign(&rsa, rsa_rng, nullptr, MBEDTLS_MD_NONE,
                                        static_cast<unsigned int>(di_len), digestinfo, sig_out);
        if (rc == 0) {
            *sig_len_out = klen;
            ok = true;
        } else {
            LOG_W(TAG, "RSA sign failed (rc=-0x%04x)", -rc);
        }
    }
    mbedtls_rsa_free(&rsa);
    return ok;
}

bool rsaVerify(const uint8_t* n, size_t n_len, const uint8_t* e, size_t e_len,
                    const uint8_t* digestinfo, size_t di_len, const uint8_t* sig) {
    if (!n || !e || !digestinfo || !sig) return false;
    if (n_len != 256 && n_len != 384 && n_len != 512) return false;
    mbedtls_rsa_context rsa;
    mbedtls_rsa_init(&rsa);
    mbedtls_rsa_set_padding(&rsa, MBEDTLS_RSA_PKCS_V15, MBEDTLS_MD_NONE);
    int rc = mbedtls_mpi_read_binary(&rsa.MBEDTLS_PRIVATE(N), n, n_len);
    if (rc == 0) rc = mbedtls_mpi_read_binary(&rsa.MBEDTLS_PRIVATE(E), e, e_len);
    if (rc == 0) {
        rsa.MBEDTLS_PRIVATE(len) = mbedtls_mpi_size(&rsa.MBEDTLS_PRIVATE(N));
        if (rsa.MBEDTLS_PRIVATE(len) != n_len) rc = MBEDTLS_ERR_RSA_BAD_INPUT_DATA;
    }
    if (rc == 0) rc = mbedtls_rsa_check_pubkey(&rsa);
    if (rc == 0) {
        rc = mbedtls_rsa_pkcs1_verify(&rsa, MBEDTLS_MD_NONE, static_cast<unsigned int>(di_len),
                                      digestinfo, sig);
    }
    mbedtls_rsa_free(&rsa);
    return rc == 0;
}

bool rsaDecrypt(const uint8_t* blob, size_t blob_len,
                     const uint8_t* ct, size_t ct_len,
                     uint8_t* pt_out, size_t pt_cap, size_t* pt_len_out) {
    if (!ct || !pt_out || !pt_len_out) return false;
    mbedtls_rsa_context rsa;
    if (!rsa_load_ctx(blob, blob_len, &rsa)) return false;

    bool ok = false;
    const size_t klen = mbedtls_rsa_get_len(&rsa);
    if (ct_len == klen) {
        size_t olen = 0;
        int rc = mbedtls_rsa_pkcs1_decrypt(&rsa, rsa_rng, nullptr, &olen, ct, pt_out, pt_cap);
        if (rc == 0) {
            *pt_len_out = olen;
            ok = true;
        } else {
            LOG_W(TAG, "RSA decrypt failed");
        }
    }
    mbedtls_rsa_free(&rsa);
    return ok;
}

#if FEATURE_AGENT_DEBUG
static bool selftest_random(uint8_t* out, size_t len) {
    esp_fill_random(out, len);
    return true;
}

bool rsaSelftest(uint16_t n_bits) {
    static EXT_RAM_BSS_ATTR uint8_t blob[RSA_KEY_MAX];
    size_t blob_len = 0;
    if (!rsaGenerateKey(n_bits, selftest_random, blob, sizeof(blob), &blob_len)) {
        LOG_E(TAG, "selftest: keygen failed");
        return false;
    }

    mbedtls_rsa_context rsa;
    if (!rsa_load_ctx(blob, blob_len, &rsa)) {
        mbedtls_platform_zeroize(blob, sizeof(blob));
        LOG_E(TAG, "selftest: blob reload failed");
        return false;
    }

    bool ok = false;
    const size_t klen = mbedtls_rsa_get_len(&rsa);
    static EXT_RAM_BSS_ATTR uint8_t sig[RSA_MODULUS_MAX];
    static EXT_RAM_BSS_ATTR uint8_t ct[RSA_MODULUS_MAX];
    static EXT_RAM_BSS_ATTR uint8_t pt[RSA_MODULUS_MAX];
    uint8_t di[32];
    memset(di, 0xAB, sizeof(di));
    uint8_t msg[16];
    memset(msg, 0x5A, sizeof(msg));
    do {
        size_t sig_len = 0;
        if (!rsaSign(blob, blob_len, di, sizeof(di), sig, sizeof(sig), &sig_len)) {
            LOG_E(TAG, "selftest: sign failed");
            break;
        }
        size_t n_len = 0, e_len = 0;
        uint8_t e[8];
        if (!rsaPublicKey(blob, blob_len, ct, sizeof(ct), &n_len, e, sizeof(e), &e_len) ||
            !rsaVerify(ct, n_len, e, e_len, di, sizeof(di), sig)) {
            LOG_E(TAG, "selftest: verify failed");
            break;
        }
        di[0] ^= 1;
        if (rsaVerify(ct, n_len, e, e_len, di, sizeof(di), sig)) {
            LOG_E(TAG, "selftest: wrong digest accepted");
            break;
        }
        if (mbedtls_rsa_pkcs1_encrypt(&rsa, rsa_rng, nullptr, sizeof(msg), msg, ct) != 0) {
            LOG_E(TAG, "selftest: encrypt failed");
            break;
        }
        size_t pt_len = 0;
        if (!rsaDecrypt(blob, blob_len, ct, klen, pt, sizeof(pt), &pt_len)) {
            LOG_E(TAG, "selftest: decrypt failed");
            break;
        }
        if (pt_len != sizeof(msg) || memcmp(pt, msg, sizeof(msg)) != 0) {
            LOG_E(TAG, "selftest: plaintext mismatch");
            break;
        }
        ok = true;
    } while (0);

    mbedtls_rsa_free(&rsa);
    mbedtls_platform_zeroize(blob, sizeof(blob));
    mbedtls_platform_zeroize(sig, sizeof(sig));
    mbedtls_platform_zeroize(ct, sizeof(ct));
    mbedtls_platform_zeroize(pt, sizeof(pt));
    LOG_I(TAG, "RSA-%u selftest %s", n_bits, ok ? "PASS" : "FAIL");
    return ok;
}
#endif

}  // namespace cdc::crypto
