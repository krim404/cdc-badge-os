/**
 * \file
 * \brief Host unit test for the certifications badges make on each other's
 *        OpenPGP keys: gpgCrossSign(), the certification payload and its check.
 *
 * Compiles the real xsig.cpp, fingerprint.cpp, GpgKeyPayload.cpp and
 * GpgCertPayload.cpp. RSA is checked with the arithmetic below against the
 * vectors of vectors.h, which come from GnuPG and an independent calculation,
 * for 2048, 3072 and 4096 bits. The elliptic-curve primitives are models that
 * record what they get; for them the packet bytes are compared.
 */

#include "../fakes/CryptoFake.h"
#include "../../../components/mod_gpg/src/openpgp/rsa.h"
#include "../../../components/mod_gpg/src/openpgp/fingerprint.h"
#include "../../../components/mod_gpg/src/openpgp/xsig.h"
#include "cdc_hal/ISecureElement.h"
#include "cdc_log.h"
#include "mod_gpg/GpgCertPayload.h"
#include "mod_gpg/GpgStorage.h"
#include "mod_gpg/gpg.h"
#include "mod_gpg/openpgp/openpgp.h"
#include "vectors.h"

#include <cstdio>
#include <cstring>
#include <functional>
#include <string>
#include <vector>

#include <unity.h>

using namespace cdc::mod_gpg;
using Bytes = std::vector<uint8_t>;

// ---------------------------------------------------------------------------
// RSA public-key arithmetic: little-endian 32-bit words, shift and add
// ---------------------------------------------------------------------------

using Words = std::vector<uint32_t>;

static Words wordsOf(const uint8_t* p, size_t len, size_t words) {
    Words w(words, 0);
    for (size_t i = 0; i < len; ++i) w[i / 4] |= static_cast<uint32_t>(p[len - 1 - i]) << (8 * (i % 4));
    return w;
}

/** \brief a = (2 * a or a + b) mod n for a, b < n. */
static void addMod(Words& a, const Words& b, const Words& n) {
    uint64_t carry = 0;
    for (size_t i = 0; i < n.size(); ++i) {
        carry += static_cast<uint64_t>(a[i]) + b[i];
        a[i] = static_cast<uint32_t>(carry);
        carry >>= 32;
    }
    bool less = false;
    for (size_t i = n.size(); carry == 0 && i-- > 0;) {
        if (a[i] == n[i]) continue;
        less = a[i] < n[i];
        break;
    }
    if (less) return;
    int64_t borrow = 0;
    for (size_t i = 0; i < n.size(); ++i) {
        borrow += static_cast<int64_t>(a[i]) - n[i];
        a[i] = static_cast<uint32_t>(borrow);
        borrow >>= 32;
    }
}

static Words mulMod(const Words& a, const Words& b, const Words& n) {
    Words r(n.size(), 0);
    for (size_t bit = 32 * n.size(); bit-- > 0;) {
        addMod(r, Words(r), n);
        if (b[bit / 32] >> (bit % 32) & 1) addMod(r, a, n);
    }
    return r;
}

/** \brief RSASSA-PKCS1-v1.5 (RFC 8017 8.2.2): sig^e mod n is 00 01 FF.. 00 || DigestInfo. */
extern "C" bool gpg_rsa_verify(const uint8_t* n, size_t n_len, const uint8_t* e, size_t e_len,
                               const uint8_t* digestinfo, size_t di_len, const uint8_t* sig) {
    if (n_len != 256 && n_len != 384 && n_len != 512) return false;
    const Words mod = wordsOf(n, n_len, n_len / 4);
    const Words base = wordsOf(sig, n_len, n_len / 4);
    Words r(n_len / 4, 0);
    r[0] = 1;
    for (size_t bit = 0; bit < 8 * e_len; ++bit) {
        r = mulMod(r, r, mod);
        if (e[bit / 8] >> (7 - bit % 8) & 1) r = mulMod(r, base, mod);
    }
    Bytes em(n_len, 0xFF);
    em[0] = 0;
    em[1] = 1;
    em[n_len - di_len - 1] = 0;
    std::memcpy(&em[n_len - di_len], digestinfo, di_len);
    return r == wordsOf(em.data(), n_len, n_len / 4);
}

// ---------------------------------------------------------------------------
// Models: own card, secure element, stores
// ---------------------------------------------------------------------------

static gpg_status_t s_status;             ///< Own key, not initialized without one.
static const RsaVector* s_rsa = nullptr;  ///< Own RSA key.
static bool s_signFails = false;
static uint8_t s_eccPub[64];
static Bytes s_eccHash;       ///< Digest the secure element signed.
static Bytes s_verifiedHash;  ///< Digest the last elliptic-curve check got.
static Bytes s_storedPacket;  ///< GpgRecvStore packet.

extern "C" {
bool gpg_get_status(gpg_status_t* out) {
    *out = s_status;
    return s_status.initialized;
}
bool gpg_get_dec_pubkey(uint8_t*) { return false; }
uint32_t openpgp_get_gen_time(uint8_t) { return 0; }
uint8_t gpg_storage_sig_slot(void) { return 1; }
void log_write(log_level_t, const char*, const char*, ...) {}
}

/** \brief Reads the MPI at \p pos of \p body. */
static Bytes mpiAt(const Bytes& body, size_t& pos) {
    const size_t len = ((body[pos] << 8 | body[pos + 1]) + 7) / 8;
    const Bytes out(body.begin() + pos + 2, body.begin() + pos + 2 + len);
    pos += 2 + len;
    return out;
}

bool openpgp_rsa_sig_public(uint8_t* n, size_t n_cap, size_t* n_len, uint8_t e[OPENPGP_RSA_E_MAX], size_t* e_len) {
    if (!s_rsa) return false;
    size_t pos = 6;
    const Bytes nb = mpiAt(s_rsa->keyBody, pos);
    const Bytes eb = mpiAt(s_rsa->keyBody, pos);
    if (nb.size() > n_cap) return false;
    std::memcpy(n, nb.data(), *n_len = nb.size());
    std::memcpy(e, eb.data(), *e_len = eb.size());
    return true;
}

/** \brief Returns the signature of the vector if it is the one over \p digestinfo. */
bool openpgp_rsa_sig_sign(const uint8_t fp[20], const uint8_t* digestinfo, size_t di_len, uint8_t* sig,
                          size_t sig_cap, size_t* sig_len) {
    if (s_signFails || std::memcmp(fp, s_status.fingerprint, 20) != 0) return false;
    uint8_t n[512], e[OPENPGP_RSA_E_MAX];
    size_t n_len = 0, e_len = 0;
    TEST_ASSERT_TRUE(openpgp_rsa_sig_public(n, sizeof(n), &n_len, e, &e_len));
    TEST_ASSERT_TRUE_MESSAGE(gpg_rsa_verify(n, n_len, e, e_len, digestinfo, di_len, s_rsa->signature.data()),
                             "the badge signs another hash than the vector");
    TEST_ASSERT_TRUE(s_rsa->signature.size() <= sig_cap);
    std::memcpy(sig, s_rsa->signature.data(), *sig_len = s_rsa->signature.size());
    return true;
}

namespace cdc::hal {
class SecureElementModel : public ISecureElement {
public:
    bool init() override { return true; }
    bool start() override { return true; }
    void stop() override {}
    core::ServiceState getState() const override { return core::ServiceState::STARTED; }
    const char* getName() const override { return "se"; }
    bool sessionStart() override { return true; }
    void sessionEnd() override {}
    bool isSessionActive() const override { return true; }
    SeResult pairingKeyWrite(uint8_t, const uint8_t[32]) override { return SeResult::ERROR; }
    SeResult pairingKeyInvalidate(uint8_t) override { return SeResult::ERROR; }
    uint8_t activePairingSlot() const override { return 0; }
    void sleep() override {}
    SeResult eccGenerate(uint8_t, EccCurve) override { return SeResult::ERROR; }
    SeResult eccImport(uint8_t, const uint8_t*, EccCurve) override { return SeResult::ERROR; }
    SeResult eccGetPublicKey(uint8_t, uint8_t* pub, EccCurve* curve) override {
        if (s_rsa) return SeResult::SLOT_EMPTY;
        std::memcpy(pub, s_eccPub, sizeof(s_eccPub));
        if (curve) *curve = s_status.curve == CDC_CURVE_ED25519 ? EccCurve::ED25519 : EccCurve::P256;
        return SeResult::OK;
    }
    SeResult eccDelete(uint8_t) override { return SeResult::ERROR; }
    bool eccSlotUsed(uint8_t) const override { return false; }
    SeResult ecdsaSign(uint8_t, const uint8_t*, size_t, uint8_t*, size_t*) override { return SeResult::ERROR; }
    SeResult ecdsaSignDigest(uint8_t, const uint8_t digest[32], uint8_t* sig, size_t*) override {
        return sign(digest, 32, sig);
    }
    SeResult eddsaSign(uint8_t, const uint8_t* msg, size_t len, uint8_t* sig) override { return sign(msg, len, sig); }
    SeResult rmemRead(uint16_t, uint8_t*, uint16_t, uint16_t*) override { return SeResult::ERROR; }
    SeResult rmemWrite(uint16_t, const uint8_t*, uint16_t) override { return SeResult::ERROR; }
    SeResult rmemErase(uint16_t) override { return SeResult::ERROR; }
    SeResult rmemWriteWithHeader(uint16_t, uint8_t, const char*, uint8_t, const uint8_t*, uint16_t) override {
        return SeResult::ERROR;
    }
    SeResult rmemReadWithHeader(uint16_t, RMemHeader*, uint8_t*, uint16_t, uint16_t*) override {
        return SeResult::ERROR;
    }
    bool getRandom(uint8_t*, uint16_t) override { return false; }
    bool getRandomStrict(uint8_t*, uint16_t) override { return false; }
    bool getChipId(uint8_t*, uint8_t) override { return false; }
    bool getFwVersion(uint8_t[4], uint8_t[4]) override { return false; }
    bool fwUpdateRecommended() const override { return false; }
    uint16_t getRmemSlotSize() const override { return 0; }

private:
    SeResult sign(const uint8_t* msg, size_t len, uint8_t* sig) {
        if (s_signFails) return SeResult::ERROR;
        s_eccHash.assign(msg, msg + len);
        std::memcpy(sig, kEccSignature, sizeof(kEccSignature));
        return SeResult::OK;
    }
};
ISecureElement* getSecureElementInstance() {
    static SecureElementModel se;
    return &se;
}
}  // namespace cdc::hal

/** \brief The elliptic-curve checks accept kEccSignature over any digest and record the digest. */
static bool eccVerify(const uint8_t* sig, const uint8_t* digest, size_t len) {
    s_verifiedHash.assign(digest, digest + len);
    return std::memcmp(sig, kEccSignature, sizeof(kEccSignature)) == 0;
}
int crypto_sign_ed25519_verify_detached(const unsigned char* sig, const unsigned char* m, unsigned long long mlen,
                                        const unsigned char*) {
    return eccVerify(sig, m, static_cast<size_t>(mlen)) ? 0 : -1;
}
namespace cdc::crypto {
bool p256Verify(const uint8_t[P256_POINT_LEN], const uint8_t* digest, size_t len, const uint8_t sig[P256_SIG_LEN]) {
    return eccVerify(sig, digest, len);
}
bool p256ValidPoint(const uint8_t point[P256_POINT_LEN]) { return point[0] == 0x04; }
}  // namespace cdc::crypto

int mbedtls_base64_encode(unsigned char* dst, size_t dlen, size_t* olen, const unsigned char* src, size_t slen) {
    static constexpr char kChars[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    *olen = 4 * ((slen + 2) / 3);
    if (dlen < *olen + 1) return -1;
    for (size_t i = 0; i < slen; i += 3) {
        const uint32_t v = src[i] << 16 | (i + 1 < slen ? src[i + 1] << 8 : 0) | (i + 2 < slen ? src[i + 2] : 0);
        *dst++ = kChars[v >> 18];
        *dst++ = kChars[v >> 12 & 63];
        *dst++ = i + 1 < slen ? kChars[v >> 6 & 63] : '=';
        *dst++ = i + 2 < slen ? kChars[v & 63] : '=';
    }
    *dst = 0;
    return 0;
}

namespace cdc::mod_gpg {
GpgRecvStore& GpgRecvStore::instance() {
    static GpgRecvStore store;
    return store;
}
size_t GpgRecvStore::loadSignaturePacket(const uint8_t[20], uint8_t* out, size_t cap) {
    if (s_storedPacket.size() > cap) return 0;
    std::memcpy(out, s_storedPacket.data(), s_storedPacket.size());
    return s_storedPacket.size();
}
GpgSelfCertStore& GpgSelfCertStore::instance() {
    static GpgSelfCertStore store;
    return store;
}
bool GpgSelfCertStore::dropCertsNotOn(const uint8_t*) { return true; }
uint8_t GpgSelfCertStore::count() { return 0; }
bool GpgSelfCertStore::getCert(uint8_t, gpg_self_cert_t*) { return false; }
}  // namespace cdc::mod_gpg

// ---------------------------------------------------------------------------
// Helpers
// ---------------------------------------------------------------------------

/** \brief The Ed25519 key of the vectors as a received key. */
static gpg_recv_key_t targetKey() {
    gpg_recv_key_t key = {};
    key.curve = CDC_CURVE_ED25519;
    key.pubkey_len = 32;
    std::memcpy(key.pubkey, kTargetPub, 32);
    key.created_at = kTargetCreated;
    std::snprintf(key.user_id, sizeof(key.user_id), "%s", kTargetUid);
    TEST_ASSERT_TRUE(calculateFingerprintV4(key.curve, key.pubkey, 32, key.created_at, key.fingerprint_v4));
    return key;
}

/** \brief This badge owns the Ed25519 key of the vectors. */
static void beTarget() {
    const gpg_recv_key_t key = targetKey();
    s_rsa = nullptr;
    s_status = {};
    s_status.initialized = true;
    s_status.curve = CDC_CURVE_ED25519;
    s_status.created_at = key.created_at;
    std::memcpy(s_status.fingerprint, key.fingerprint_v4, 20);
    std::memcpy(s_status.user_id, key.user_id, sizeof(key.user_id));
    std::memcpy(s_eccPub, kTargetPub, 32);
}

/** \brief This badge owns the RSA key of \p v. */
static void beIssuer(const RsaVector& v) {
    s_rsa = &v;
    s_status = {};
    s_status.initialized = true;
    s_status.rsa_bits = static_cast<uint16_t>(v.bits);
    s_status.created_at = v.keyBody[1] << 24 | v.keyBody[2] << 16 | v.keyBody[3] << 8 | v.keyBody[4];
    TEST_ASSERT_TRUE(fingerprintV4OfBody(v.keyBody.data(), v.keyBody.size(), s_status.fingerprint));
    std::snprintf(s_status.user_id, sizeof(s_status.user_id), "%s", v.uid);
}

/** \brief Cross-signs the target with the RSA key of \p v. \return the payload for its owner. */
static Bytes payloadOf(const RsaVector& v) {
    beIssuer(v);
    gpg_recv_key_t key = targetKey();
    Bytes packet(kGpgSelfCertSigMax);
    size_t len = 0;
    TEST_ASSERT_EQUAL(CrossSignResult::SIGNED, gpgCrossSign(key, v.signedAt, packet.data(), &len));
    packet.resize(len);
    s_storedPacket = packet;
    key.sig_len = kGpgRecvSigPacket;
    Bytes payload(kGpgCertPayloadMax);
    payload.resize(gpgBuildCertPayload(key, payload.data(), payload.size()));
    TEST_ASSERT_TRUE(payload.size() > packet.size() + v.keyBody.size());
    return payload;
}

/** \brief What the owner of the target key does with \p payload, as storeCertification(). */
static bool accepts(const Bytes& payload, gpg_self_cert_t* cert) {
    beTarget();
    uint8_t target_fp[20];
    gpg_issuer_key_t key;
    return gpgParseCertPayload(payload.data(), payload.size(), cert, target_fp, &key) && key.body &&
           std::memcmp(target_fp, s_status.fingerprint, 20) == 0 && gpgCheckRsaCertification(*cert, key);
}

/** \brief A payload that carries the certification GnuPG made with the key of \p v. */
static Bytes gpgPayload(const RsaVector& v) {
    uint8_t issuer_fp[20];
    TEST_ASSERT_TRUE(fingerprintV4OfBody(v.keyBody.data(), v.keyBody.size(), issuer_fp));
    const gpg_recv_key_t target = targetKey();
    Bytes p(target.fingerprint_v4, target.fingerprint_v4 + 20);
    p.insert(p.end(), issuer_fp, issuer_fp + 20);
    p.push_back(0);
    for (const Bytes* part : {&v.gpgCert, &v.keyBody}) {
        p.push_back(static_cast<uint8_t>(part->size() >> 8));
        p.push_back(static_cast<uint8_t>(part->size()));
        p.insert(p.end(), part->begin(), part->end());
    }
    return p;
}

void setUp() {
    s_signFails = false;
    s_storedPacket.clear();
}
void tearDown() {}

// ---------------------------------------------------------------------------
// Tests
// ---------------------------------------------------------------------------

/** \brief A badge accepts the RSA certification of another badge and takes the signed name. */
static void test_rsa_certification_round_trip() {
    for (const RsaVector& v : kRsaVectors) {
        const Bytes payload = payloadOf(v);
        gpg_self_cert_t cert;
        TEST_ASSERT_TRUE(accepts(payload, &cert));
        TEST_ASSERT_EQUAL_STRING(v.uid, cert.issuer_uid);
        TEST_ASSERT_EQUAL(IssuerName::CLAIMED, gpgIssuerName(cert));
        TEST_ASSERT_EQUAL_MEMORY(s_storedPacket.data(), cert.sig_pkt, cert.sig_pkt_len);

        // The MPI has no leading zero byte and an exact bit count.
        size_t zeros = 0;
        while (v.signature[zeros] == 0) ++zeros;
        if (v.bits == 2048) TEST_ASSERT_TRUE(zeros > 0);
        const size_t bytes = v.signature.size() - zeros;
        const uint8_t* mpi = cert.sig_pkt + cert.sig_pkt_len - bytes - 2;
        const unsigned bits = mpi[0] << 8 | mpi[1];
        TEST_ASSERT_EQUAL_MEMORY(&v.signature[zeros], mpi + 2, bytes);
        TEST_ASSERT_EQUAL(bytes, (bits + 7) / 8);
        TEST_ASSERT_EQUAL(1, mpi[2] >> ((bits - 1) % 8));
    }
}

/** \brief A certification GnuPG made is accepted; it names no user id, so the key id stands in. */
static void test_gnupg_certification_accepted() {
    for (const RsaVector& v : kRsaVectors) {
        gpg_self_cert_t cert;
        TEST_ASSERT_TRUE(accepts(gpgPayload(v), &cert));
        TEST_ASSERT_EQUAL(18, std::strlen(cert.issuer_uid));
        TEST_ASSERT_EQUAL(IssuerName::NONE, gpgIssuerName(cert));
    }
}

/** \brief Any changed byte of the certification, the issuer key or the framing is refused. */
static void test_tampered_rsa_certification_refused() {
    for (const RsaVector& v : kRsaVectors) {
        const Bytes good = payloadOf(v);
        const size_t packet = 20 + 20 + 1 + std::strlen(v.uid) + 2;
        const size_t signature = packet + s_storedPacket.size() - 20;
        const size_t key = packet + s_storedPacket.size() + 2;
        gpg_self_cert_t cert;
        for (size_t at : {size_t{0}, size_t{25}, packet - 1, packet + 1, packet + 2, packet + 9, packet + 20,
                          packet + 40, signature, key - 1, key + 1, key + 100, good.size() - 1}) {
            Bytes bad = good;
            bad[at] ^= 0x01;
            char where[32];
            std::snprintf(where, sizeof(where), "RSA %u offset %u", v.bits, static_cast<unsigned>(at));
            TEST_ASSERT_FALSE_MESSAGE(accepts(bad, &cert), where);
        }
        for (size_t len = good.size() - 1; len > 0; len /= 2) {
            TEST_ASSERT_FALSE(accepts(Bytes(good.begin(), good.begin() + len), &cert));
        }
        Bytes longer = good;
        longer.push_back(0);
        TEST_ASSERT_FALSE(accepts(longer, &cert));
    }
}

/** \brief The name in front of the packet is not signed and does not count. */
static void test_unsigned_name_ignored() {
    const RsaVector& v = kRsaVectors[0];
    Bytes payload = payloadOf(v);
    payload[20 + 20 + 1] ^= 0x01;
    gpg_self_cert_t cert;
    TEST_ASSERT_TRUE(accepts(payload, &cert));
    TEST_ASSERT_EQUAL_STRING(v.uid, cert.issuer_uid);
}

/** \brief A stored RSA certification with the name \p uid. */
static gpg_self_cert_t certNamed(const std::string& uid, uint8_t algo) {
    gpg_self_cert_t cert = {};
    std::memset(cert.issuer_fp_v4, 0xAB, sizeof(cert.issuer_fp_v4));
    std::snprintf(cert.issuer_uid, sizeof(cert.issuer_uid), "%s", uid.c_str());
    cert.sig_pkt[2] = algo;
    cert.sig_pkt_len = 100;
    return cert;
}

/** \brief No name a signer chooses hides, moves or imitates the mark of an RSA certification. */
static void test_rsa_issuer_name_is_marked() {
    char label[kGpgIssuerLabelMax];
    char detail[320];
    for (const std::string& uid : {std::string("Alice"), std::string(63, 'x'), std::string("[no name] 0x1122334455667788"),
                                   std::string("FP: 0123456789ABCDEF0123456789ABCDEF01234567"),
                                   std::string("0x1122334455667788")}) {
        const gpg_self_cert_t cert = certNamed(uid, 1);
        TEST_ASSERT_EQUAL(IssuerName::CLAIMED, gpgIssuerName(cert));
        gpgIssuerLabel(cert, "unverified", label, sizeof(label));
        TEST_ASSERT_EQUAL_STRING(("[unverified] " + uid).c_str(), label);
        gpgIssuerLabel(cert, "unverified", label, 20);
        TEST_ASSERT_EQUAL(0, std::strncmp("[unverified] ", label, 13));
        gpgIssuerDetail(cert, "RSA, name not verified", "FP", "User-ID", detail, sizeof(detail));
        std::string full;
        for (int i = 0; i < 20; ++i) full += "AB";
        TEST_ASSERT_EQUAL_STRING(("RSA, name not verified\nFP: " + full + "\nUser-ID: " + uid).c_str(), detail);
    }

    // The key id of the issuer itself is the text for a packet without a name.
    TEST_ASSERT_EQUAL(IssuerName::NONE, gpgIssuerName(certNamed("0xABABABABABABABAB", 1)));
    TEST_ASSERT_EQUAL(IssuerName::CLAIMED, gpgIssuerName(certNamed("0xABABABABABABABAB ", 1)));

    const gpg_self_cert_t ecc = certNamed("Alice", 22);
    TEST_ASSERT_EQUAL(IssuerName::RECEIVED, gpgIssuerName(ecc));
    gpgIssuerLabel(ecc, "unverified", label, sizeof(label));
    TEST_ASSERT_EQUAL_STRING("Alice", label);
    gpgIssuerDetail(ecc, "RSA, name not verified", "FP", "User-ID", detail, sizeof(detail));
    TEST_ASSERT_EQUAL(0, std::strncmp("Alice\nFP: ABAB", detail, 14));
}

/** \brief Every reason not to sign has its own result. */
static void test_cross_sign_reasons() {
    const gpg_recv_key_t key = targetKey();
    uint8_t out[kGpgSelfCertSigMax];
    size_t len = 0;
    s_status = {};
    TEST_ASSERT_EQUAL(CrossSignResult::NO_SIG_KEY, gpgCrossSign(key, 1, out, &len));
    s_status.initialized = true;
    TEST_ASSERT_EQUAL(CrossSignResult::NO_SIG_KEY, gpgCrossSign(key, 1, out, &len));

    beIssuer(kRsaVectors[0]);
    s_status.created_at += 1;
    TEST_ASSERT_EQUAL(CrossSignResult::KEY_MISMATCH, gpgCrossSign(key, 1, out, &len));
    beIssuer(kRsaVectors[0]);
    s_signFails = true;
    TEST_ASSERT_EQUAL(CrossSignResult::SIGN_FAILED, gpgCrossSign(key, 1, out, &len));
    beTarget();
    TEST_ASSERT_EQUAL(CrossSignResult::SIGN_FAILED, gpgCrossSign(key, 1, out, &len));
}

/** \brief The certifications of Ed25519 and P-256 keys: 64 bytes, packet and payload bytes, check. */
static void test_ecc_certification_bytes() {
    struct {
        uint8_t curve;
        const uint8_t* hash;
        const Bytes& packet;
    } const cases[] = {{CDC_CURVE_ED25519, kEd25519Hash, kEd25519Packet}, {CDC_CURVE_P256, kP256Hash, kP256Packet}};
    for (const auto& c : cases) {
        beTarget();
        s_status.curve = c.curve;
        for (uint8_t i = 0; i < 20; ++i) s_status.fingerprint[i] = 0xA0 + i;
        std::snprintf(s_status.user_id, sizeof(s_status.user_id), "Issuer");

        gpg_recv_key_t key = targetKey();
        uint8_t sig[kGpgSelfCertSigMax];
        size_t len = 0;
        TEST_ASSERT_EQUAL(CrossSignResult::SIGNED, gpgCrossSign(key, kEccSignedAt, sig, &len));
        TEST_ASSERT_EQUAL(64, len);
        TEST_ASSERT_EQUAL_MEMORY(c.hash, s_eccHash.data(), 32);
        std::memcpy(key.my_signature, sig, 64);
        key.sig_len = 64;
        key.sig_created_at = kEccSignedAt;

        Bytes expected(key.fingerprint_v4, key.fingerprint_v4 + 20);
        expected.insert(expected.end(), s_status.fingerprint, s_status.fingerprint + 20);
        for (char ch : std::string("\x06Issuer")) expected.push_back(static_cast<uint8_t>(ch));
        expected.push_back(0);
        expected.push_back(static_cast<uint8_t>(c.packet.size()));
        expected.insert(expected.end(), c.packet.begin(), c.packet.end());
        uint8_t payload[kGpgCertPayloadMax];
        TEST_ASSERT_EQUAL(expected.size(), gpgBuildCertPayload(key, payload, sizeof(payload)));
        TEST_ASSERT_EQUAL_MEMORY(expected.data(), payload, expected.size());

        gpg_recv_key_t issuer = {};
        issuer.curve = c.curve;
        issuer.pubkey_len = c.curve == CDC_CURVE_ED25519 ? 32 : 64;
        std::memcpy(issuer.fingerprint_v4, s_status.fingerprint, 20);
        beTarget();
        gpg_self_cert_t cert;
        uint8_t target_fp[20];
        gpg_issuer_key_t issuer_key;
        TEST_ASSERT_TRUE(gpgParseCertPayload(payload, expected.size(), &cert, target_fp, &issuer_key));
        TEST_ASSERT_NULL(issuer_key.body);
        TEST_ASSERT_TRUE(gpgCheckCertification(cert, issuer));
        TEST_ASSERT_EQUAL_MEMORY(c.hash, s_verifiedHash.data(), 32);
        cert.sig_pkt[cert.sig_pkt_len - 1] ^= 1;
        TEST_ASSERT_FALSE(gpgCheckCertification(cert, issuer));
    }
}

/** \brief A received key at its largest exports with an RSA-4096 certification. */
static void test_export_with_rsa_certification() {
    payloadOf(kRsaVectors[2]);
    s_storedPacket.resize(kGpgSelfCertSigMax, 0);
    gpg_recv_key_t key = targetKey();
    key.curve = CDC_CURVE_P256;
    key.pubkey_len = 64;
    std::memset(key.user_id, 'u', sizeof(key.user_id) - 1);
    std::memset(key.owner_self_sig, 0xFF, 64);
    std::memset(key.pubkey_dec, 0xFF, 64);
    std::memset(key.dec_binding_sig, 0xFF, 64);
    char plain[4096];
    char certified[4096];
    size_t plain_len = 0;
    size_t len = 0;
    TEST_ASSERT_TRUE(gpgBuildReceivedKeyArmored(key, plain, sizeof(plain), &plain_len));
    key.sig_len = kGpgRecvSigPacket;
    TEST_ASSERT_TRUE(gpgBuildReceivedKeyArmored(key, certified, sizeof(certified), &len));
    TEST_ASSERT_TRUE(len > plain_len + 4 * kGpgSelfCertSigMax / 3);
    TEST_ASSERT_TRUE_MESSAGE(len < 2048, "InfoView shows at most 2047 bytes");
}

int main(int, char**) {
    UNITY_BEGIN();
    RUN_TEST(test_rsa_certification_round_trip);
    RUN_TEST(test_gnupg_certification_accepted);
    RUN_TEST(test_tampered_rsa_certification_refused);
    RUN_TEST(test_unsigned_name_ignored);
    RUN_TEST(test_rsa_issuer_name_is_marked);
    RUN_TEST(test_cross_sign_reasons);
    RUN_TEST(test_ecc_certification_bytes);
    RUN_TEST(test_export_with_rsa_certification);
    return UNITY_END();
}
