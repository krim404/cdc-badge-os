#include "scp.h"
#include "scp_keys.h"

#include "cdc_core/Crypto.h"
#include "cdc_core/X509.h"
#include "cdc_log.h"
#include "cdc_scard/resp_chain.h"
#include "cdc_scard/scp_crypto.h"
#include "cdc_scard/tlv.h"

#include <algorithm>
#include <cstring>
#include <esp_attr.h>
#include <iterator>

namespace cdc::scard::scp {

namespace {

using crypto::AES_BLOCK_LEN;
using crypto::P256_POINT_LEN;
using keys::Kind;
using keys::Ref;
using keys::Result;

const char* const TAG = "SCP";

constexpr uint8_t CLA_GP = 0x80;
constexpr uint8_t CLA_GP_SECURED = 0x84;
constexpr uint8_t INS_INITIALIZE_UPDATE = 0x50;
constexpr uint8_t INS_EXTERNAL_AUTHENTICATE = 0x82;  // SCP03, and the key agreement of SCP11a and c
constexpr uint8_t P2_MORE_CERTIFICATES = 0x80;

constexpr uint16_t SW_OK = 0x9000;
constexpr uint16_t SW_AUTHENTICATION_FAILED = 0x6300;
constexpr uint16_t SW_WRONG_LENGTH = 0x6700;
constexpr uint16_t SW_NOT_SATISFIED = 0x6985;
constexpr uint16_t SW_WRONG_DATA = 0x6A80;
constexpr uint16_t SW_WRONG_P1P2 = 0x6A86;
constexpr uint16_t SW_KEY_NOT_FOUND = 0x6A88;
constexpr uint16_t SW_INTERNAL = 0x6F00;
constexpr size_t SW_LEN = 2;

// Security level, P1 of EXTERNAL AUTHENTICATE (Amendment D 7.1.2.1).
constexpr uint8_t C_MAC = 0x01;
constexpr uint8_t C_DECRYPTION = 0x02;
constexpr uint8_t R_MAC = 0x10;
constexpr uint8_t R_ENCRYPTION = 0x20;
constexpr uint8_t LEVELS[] = {C_MAC, C_MAC | C_DECRYPTION, C_MAC | R_MAC, C_MAC | C_DECRYPTION | R_MAC,
                              C_MAC | C_DECRYPTION | R_MAC | R_ENCRYPTION};
constexpr uint8_t LEVEL_SCP11 = C_MAC | C_DECRYPTION | R_MAC | R_ENCRYPTION;

constexpr size_t MAC_LEN = 8;
constexpr size_t CHAINING_LEN = AES_BLOCK_LEN;
constexpr uint8_t PADDING = 0x80;
constexpr uint8_t RESPONSE_COUNTER = 0x80;  // first byte of the counter block of a response

// Response of INITIALIZE UPDATE: key diversification data, KVN, protocol, i
// parameter (R-MAC and R-ENCRYPTION, random challenge), challenge, cryptogram.
constexpr size_t DIVERSIFICATION_LEN = 10;
constexpr uint8_t PROTOCOL_SCP03 = 0x03;
constexpr uint8_t SCP03_PARAMETER = 0x60;

// SCP11 key agreement: A6 { 90 { 11, parameters } 95 { key usage } 80 { AES } 81 { 16 } } 5F49 { point }.
constexpr size_t AGREEMENT_PARAMETER_POS = 5;
constexpr uint8_t AGREEMENT_HEAD[] = {0xA6, 0x0D, 0x90, 0x02, 0x11, 0x00, 0x95, 0x01, SCP11_KEY_USAGE,
                                      0x80, 0x01, SCP11_KEY_TYPE, 0x81, 0x01, SCP_KEY_LEN, 0x5F, 0x49, P256_POINT_LEN};
constexpr size_t AGREEMENT_LEN = sizeof(AGREEMENT_HEAD) + P256_POINT_LEN;
constexpr uint16_t TAG_EPHEMERAL_KEY = 0x5F49;
constexpr uint16_t TAG_RECEIPT = 0x86;
constexpr uint16_t TAG_SERIAL = 0x93;

// Certificate extensions.
constexpr uint8_t OID_KEY_USAGE[] = {0x55, 0x1D, 0x0F};
constexpr uint8_t USAGE_KEY_AGREEMENT = 0x08;
constexpr uint8_t USAGE_CERT_SIGN = 0x04;

enum class State : uint8_t { Closed, Scp03Started, Open };

/** \brief The session, in internal RAM. */
struct Session {
    State state;
    bool hostAuthenticated;
    uint8_t level;
    uint32_t counter;  ///< Secured commands since the channel was established.
    uint8_t chaining[CHAINING_LEN];
    ScpSessionKeys keys;
    uint8_t dek[SCP_KEY_LEN];
    uint8_t hostCryptogram[SCP_CRYPTOGRAM_LEN];
};
Session s;

/** \brief Certificate chain of the host for SCP11a and c. */
struct HostChain {
    bool started;
    bool complete;     ///< `point` is the key of the host.
    Ref authority;
    uint8_t pathLeft;  ///< CA certificates that may still follow.
    uint8_t point[P256_POINT_LEN];
};
HostChain s_host;

// Command being collected. The data starts at IN_DATA; the MAC is computed
// over the chaining value, the header and the data, which stand in front of it.
constexpr size_t HEADER_MAX = 7;
constexpr size_t IN_DATA = CHAINING_LEN + HEADER_MAX;
constexpr size_t PLAIN_MAX = 4096;
constexpr size_t IN_DATA_MAX = PLAIN_MAX + AES_BLOCK_LEN + MAC_LEN;
constexpr size_t LE_MAX = 2;
EXT_RAM_BSS_ATTR uint8_t s_in[IN_DATA + IN_DATA_MAX + LE_MAX];
size_t s_inLen = 0;       ///< data bytes collected
bool s_inOpen = false;    ///< a chain is not complete yet
uint8_t s_inHeader[4];    ///< CLA without the chaining bit, INS, P1, P2

// Response: chaining value, then the response as it is sent.
EXT_RAM_BSS_ATTR uint8_t s_outBuffer[CHAINING_LEN + RESPONSE_MAX + AES_BLOCK_LEN + MAC_LEN];
uint8_t* const s_response = s_outBuffer + CHAINING_LEN;
resp_chain_t s_out = {s_response, 0, 0};

EXT_RAM_BSS_ATTR uint8_t s_allowlist[keys::ALLOWLIST_MAX];

int status(uint8_t* resp, uint16_t sw) { return static_cast<int>(apdu_sw(resp, sw)); }

int reply(uint8_t* resp, size_t respMax, const uint8_t* data, size_t len) {
    return static_cast<int>(apdu_build_response(resp, respMax, data, len, SW_OK));
}

void dropCommand() {
    crypto::wipe(s_in, sizeof(s_in));
    s_inLen = 0;
    s_inOpen = false;
}

enum class Block : uint8_t { More, Complete, Mismatch, TooLong };

/** \brief Collects a command chain in s_in; every block has the header of the first. */
Block collect(const apdu_t& a) {
    const uint8_t header[sizeof(s_inHeader)] = {static_cast<uint8_t>(a.cla & ~CLA_CHAIN), a.ins, a.p1, a.p2};
    if (!s_inOpen) {
        s_inLen = 0;
        std::memcpy(s_inHeader, header, sizeof(header));
    } else if (std::memcmp(s_inHeader, header, sizeof(header)) != 0) {
        return Block::Mismatch;
    }
    if (a.lc > IN_DATA_MAX - s_inLen) return Block::TooLong;
    if (a.lc > 0) std::memcpy(s_in + IN_DATA + s_inLen, a.data, a.lc);
    s_inLen += a.lc;
    s_inOpen = (a.cla & CLA_CHAIN) != 0;
    return s_inOpen ? Block::More : Block::Complete;
}

/**
 * \brief Verifies the MAC at the end of the collected data and advances the
 *        chaining value.
 * \param extended Encode Lc in three bytes.
 */
bool verifyMac(const uint8_t* key, bool extended) {
    if (s_inLen < MAC_LEN) return false;
    const size_t headerLen = extended ? HEADER_MAX : HEADER_MAX - 2;
    uint8_t* start = s_in + IN_DATA - headerLen - CHAINING_LEN;
    std::memcpy(start, s.chaining, CHAINING_LEN);
    uint8_t* header = start + CHAINING_LEN;
    std::memcpy(header, s_inHeader, sizeof(s_inHeader));
    if (extended) {
        header[4] = 0;
        header[5] = static_cast<uint8_t>(s_inLen >> 8);
        header[6] = static_cast<uint8_t>(s_inLen);
    } else {
        header[4] = static_cast<uint8_t>(s_inLen);
    }
    const uint8_t* mac = s_in + IN_DATA + s_inLen - MAC_LEN;
    uint8_t expected[CHAINING_LEN];
    const bool ok = crypto::aesCmac(key, SCP_KEY_LEN, start, static_cast<size_t>(mac - start), expected) &&
                    crypto::equalConstTime(expected, mac, MAC_LEN);
    if (ok) std::memcpy(s.chaining, expected, CHAINING_LEN);
    crypto::wipe(expected, sizeof(expected));
    return ok;
}

/** \brief IV of the current command or its response: the encrypted counter block. */
bool counterIv(bool response, uint8_t iv[AES_BLOCK_LEN]) {
    uint8_t block[AES_BLOCK_LEN] = {};
    if (response) block[0] = RESPONSE_COUNTER;
    for (size_t i = 0; i < sizeof(s.counter); ++i) block[AES_BLOCK_LEN - 1 - i] = static_cast<uint8_t>(s.counter >> (8 * i));
    return crypto::aesEncryptBlock(s.keys.enc, SCP_KEY_LEN, block, iv);
}

/** \brief Length without the padding 80 00 .. 00 within the last block; `false` without one. */
bool unpad(const uint8_t* data, size_t* len) {
    size_t n = *len;
    const size_t first = n - AES_BLOCK_LEN;
    while (n > first && data[n - 1] == 0) --n;
    if (n == first || data[n - 1] != PADDING) return false;
    *len = n - 1;
    return true;
}

uint16_t loadStatus(Result result) {
    if (result == Result::OK) return SW_OK;
    if (result == Result::NOT_FOUND) return SW_KEY_NOT_FOUND;
    LOG_E(TAG, "Key unreadable (%u)", static_cast<unsigned>(result));
    return SW_NOT_SATISFIED;
}

/**
 * \brief The SCP03 key set \p kvn, or for 0 the first one there is.
 *
 * The public factory set next to another one is what a power cut left of its
 * replacement. It is removed instead of used.
 */
uint16_t loadKeySet(uint8_t* kvn, keys::StaticKeys* set) {
    Ref all[keys::MAX];
    const size_t count = keys::list(all);
    uint8_t own = 0;
    for (size_t i = 0; i < count && own == 0; ++i) {
        if (all[i].kid == keys::KID_SCP03 && all[i].kvn != keys::KVN_FACTORY) own = all[i].kvn;
    }
    if (*kvn == 0) *kvn = own != 0 ? own : keys::KVN_FACTORY;
    if (*kvn == keys::KVN_FACTORY && own != 0) {
        (void)keys::remove({keys::KID_SCP03, keys::KVN_FACTORY});
        return SW_KEY_NOT_FOUND;
    }
    return loadStatus(keys::loadStatic(*kvn, set));
}

// SCP03 -----------------------------------------------------------------------

int initializeUpdate(const apdu_t& a, uint8_t* resp, size_t respMax) {
    if (a.p2 != 0) return status(resp, SW_WRONG_P1P2);
    if (a.lc != SCP_CHALLENGE_LEN) return status(resp, SW_WRONG_LENGTH);
    uint8_t kvn = a.p1;
    keys::StaticKeys set;
    uint16_t sw = loadKeySet(&kvn, &set);
    if (sw != SW_OK) return status(resp, sw);

    uint8_t context[SCP_CONTEXT_LEN];
    std::memcpy(context, a.data, SCP_CHALLENGE_LEN);
    uint8_t* cardChallenge = context + SCP_CHALLENGE_LEN;
    uint8_t cryptogram[SCP_CRYPTOGRAM_LEN];
    const bool ok = scpRandom(cardChallenge, SCP_CHALLENGE_LEN) &&
                    scp03SessionKeys(set.enc, set.mac, context, &s.keys) &&
                    scp03Cryptogram(s.keys.mac, ScpCryptogram::Card, context, cryptogram) &&
                    scp03Cryptogram(s.keys.mac, ScpCryptogram::Host, context, s.hostCryptogram);
    std::memcpy(s.dek, set.dek, sizeof(s.dek));
    crypto::wipe(&set, sizeof(set));
    if (!ok) {
        end();
        return status(resp, SW_INTERNAL);
    }
    s.state = State::Scp03Started;

    uint8_t data[DIVERSIFICATION_LEN + 3 + SCP_CHALLENGE_LEN + SCP_CRYPTOGRAM_LEN] = {};
    TlvWriter out(data + DIVERSIFICATION_LEN, sizeof(data) - DIVERSIFICATION_LEN);
    const uint8_t info[] = {kvn, PROTOCOL_SCP03, SCP03_PARAMETER};
    out.raw(info, sizeof(info));
    out.raw(cardChallenge, SCP_CHALLENGE_LEN);
    out.raw(cryptogram, sizeof(cryptogram));
    return reply(resp, respMax, data, sizeof(data));
}

/** \brief EXTERNAL AUTHENTICATE: the MAC covers it with a chaining value of zeros, nothing is encrypted. */
int externalAuthenticate(const apdu_t& a, uint8_t* resp) {
    const bool levelOk = std::find(std::begin(LEVELS), std::end(LEVELS), a.p1) != std::end(LEVELS);
    uint8_t given[SCP_CRYPTOGRAM_LEN] = {};
    bool ok = s.state == State::Scp03Started && levelOk && a.p2 == 0 && a.lc == SCP_CRYPTOGRAM_LEN + MAC_LEN &&
              collect(a) == Block::Complete;
    if (ok) {
        std::memcpy(given, s_in + IN_DATA, sizeof(given));
        const bool macOk = verifyMac(s.keys.mac, a.extended);
        ok = crypto::equalConstTime(given, s.hostCryptogram, sizeof(given)) && macOk;
    }
    dropCommand();
    if (!ok) {
        end();
        return status(resp, SW_AUTHENTICATION_FAILED);
    }
    crypto::wipe(s.hostCryptogram, sizeof(s.hostCryptogram));
    s.level = a.p1;
    s.hostAuthenticated = true;
    s.state = State::Open;
    return status(resp, SW_OK);
}

// SCP11 -----------------------------------------------------------------------

/** \brief Whether two unsigned numbers are equal apart from leading zeros. */
bool sameNumber(const uint8_t* a, size_t aLen, const uint8_t* b, size_t bLen) {
    while (aLen > 0 && *a == 0) ++a, --aLen;
    while (bLen > 0 && *b == 0) ++b, --bLen;
    return aLen == bLen && std::memcmp(a, b, aLen) == 0;
}

/** \brief Whether the allow list of a CA key, if it has one, holds a serial number. An unreadable one holds none. */
bool serialAllowed(Ref authority, x509::Span serial) {
    size_t len = sizeof(s_allowlist);
    const Result result = keys::loadAttribute(authority, keys::Attribute::Allowlist, s_allowlist, &len);
    if (result == Result::NOT_FOUND) return true;
    if (result != Result::OK) return false;
    TlvReader in(s_allowlist, len);
    for (Tlv entry; in.next(&entry);) {
        if (entry.tag == TAG_SERIAL && sameNumber(entry.value, entry.len, serial.data, serial.len)) return true;
    }
    return false;
}

/** \brief Whether keyUsage, if the certificate has one, allows \p usage. */
bool usageAllowed(const x509::View& cert, uint8_t usage) {
    x509::Span value;
    if (!x509::extension(cert, {OID_KEY_USAGE, sizeof(OID_KEY_USAGE)}, &value)) return false;
    // BIT STRING: tag, length, unused bits, first byte.
    return value.len == 0 || (value.len >= 4 && value.data[0] == 0x03 && (value.data[3] & usage) != 0);
}

bool signedBy(const x509::View& cert, const uint8_t point[P256_POINT_LEN]) {
    uint8_t digest[crypto::SHA256_LEN];
    uint8_t rs[crypto::P256_SIG_LEN];
    return x509::ecdsaSha256Signature(cert, rs, sizeof(rs) / 2) && crypto::sha256(cert.tbs.data, cert.tbs.len, digest) &&
           crypto::p256Verify(point, digest, sizeof(digest), rs);
}

/** \brief Starts the chain at the CA key the host names, or for 00/00 at the one that signed \p cert. */
uint16_t startChain(Ref ref, const x509::View& cert) {
    Ref all[keys::MAX];
    const size_t count = keys::list(all);
    const bool any = ref == Ref{0, 0};
    uint16_t sw = SW_KEY_NOT_FOUND;
    for (size_t i = 0; i < count; ++i) {
        if (keys::kindOf(all[i].kid) != Kind::Authority || (!any && !(all[i] == ref))) continue;
        sw = loadStatus(keys::loadAuthority(all[i], s_host.point));
        if (sw == SW_OK) sw = signedBy(cert, s_host.point) ? SW_OK : SW_WRONG_DATA;
        if (sw == SW_OK) {
            s_host.authority = all[i];
            s_host.pathLeft = UINT8_MAX;
            return SW_OK;
        }
    }
    return sw;
}

/**
 * \brief Checks the next certificate of the host against the key above it.
 *
 * Signature, basicConstraints, keyUsage and the allow list are checked. The
 * badge has no trusted clock and no revocation data, so the validity period
 * is not.
 */
uint16_t checkCertificate(Ref ref, bool last, const uint8_t* der, size_t len) {
    x509::View cert;
    if (!x509::parse(der, len, &cert)) return SW_WRONG_DATA;
    const uint8_t* point = x509::p256Point(cert.publicKeyInfo);
    if (!point || !crypto::p256ValidPoint(point)) return SW_WRONG_DATA;
    if (!s_host.started) {
        const uint16_t sw = startChain(ref, cert);
        if (sw != SW_OK) return sw;
    } else if (!signedBy(cert, s_host.point)) {
        return SW_WRONG_DATA;
    }
    if (!serialAllowed(s_host.authority, cert.serial)) return SW_WRONG_DATA;
    if (last) {
        if (!usageAllowed(cert, USAGE_KEY_AGREEMENT)) return SW_WRONG_DATA;
    } else {
        uint8_t pathLen = 0;
        if (s_host.pathLeft == 0 || !x509::isAuthority(cert, &pathLen) || !usageAllowed(cert, USAGE_CERT_SIGN)) {
            return SW_WRONG_DATA;
        }
        s_host.pathLeft = std::min<uint8_t>(s_host.pathLeft - 1, pathLen);
    }
    std::memcpy(s_host.point, point, P256_POINT_LEN);
    s_host.started = true;
    s_host.complete = last;
    return SW_OK;
}

int hostCertificate(const apdu_t& a, uint8_t* resp) {
    if (s_host.complete) s_host = {};
    uint16_t sw = SW_WRONG_DATA;
    switch (collect(a)) {
        case Block::More: return status(resp, SW_OK);
        case Block::TooLong: sw = SW_WRONG_LENGTH; break;
        case Block::Mismatch: break;
        case Block::Complete:
            sw = checkCertificate({static_cast<uint8_t>(a.p2 & ~P2_MORE_CERTIFICATES), a.p1},
                                  (a.p2 & P2_MORE_CERTIFICATES) == 0, s_in + IN_DATA, s_inLen);
            break;
    }
    dropCommand();
    if (sw != SW_OK) s_host = {};
    return status(resp, sw);
}

/** \brief The i parameter in the key agreement of a SCP11 variant. */
uint8_t scp11Parameter(uint8_t kid) {
    return kid == keys::KID_SCP11A ? 0x01 : kid == keys::KID_SCP11C ? 0x03 : 0x00;
}

/**
 * \brief SCP11 key agreement. The badge proves its static key with the
 *        receipt. In SCP11a and c the host has to know the private key of its
 *        certificate, or its first command fails.
 */
int agreeKeys(const apdu_t& a, uint8_t* resp, size_t respMax) {
    const Ref ref = {a.p2, a.p1};
    const bool oneWay = a.ins == INS_INTERNAL_AUTH;
    if (keys::kindOf(ref.kid) != Kind::Private || oneWay != (ref.kid == keys::KID_SCP11B)) {
        return status(resp, SW_KEY_NOT_FOUND);
    }
    keys::PrivateKey key;
    const uint16_t sw = loadStatus(keys::loadPrivate(ref, &key));
    if (sw != SW_OK) return status(resp, sw);

    uint8_t head[sizeof(AGREEMENT_HEAD)];
    std::memcpy(head, AGREEMENT_HEAD, sizeof(head));
    head[AGREEMENT_PARAMETER_POS] = scp11Parameter(ref.kid);
    // Request, then the key of the answer: the input of the receipt.
    uint8_t transcript[AGREEMENT_LEN + 3 + P256_POINT_LEN];
    uint8_t scalar[crypto::P256_SCALAR_LEN];
    uint8_t material[SCP_KEY_LEN + sizeof(ScpSessionKeys) + SCP_KEY_LEN];
    uint16_t result = SW_WRONG_DATA;
    if (a.lc != AGREEMENT_LEN || std::memcmp(a.data, head, sizeof(head)) != 0) {
        result = SW_WRONG_DATA;
    } else if (!oneWay && !s_host.complete) {
        result = SW_NOT_SATISFIED;
    } else {
        const uint8_t* hostEphemeral = a.data + sizeof(head);
        const uint8_t* hostStatic = oneWay ? hostEphemeral : s_host.point;
        uint8_t point[P256_POINT_LEN];
        std::memcpy(transcript, a.data, AGREEMENT_LEN);
        if (!crypto::p256Generate(scpRandom, scalar, point)) {
            result = SW_INTERNAL;
        } else if (scp11KeyData({scalar, hostEphemeral}, {key.scalar, hostStatic}, material, sizeof(material))) {
            TlvWriter answer(transcript + AGREEMENT_LEN, sizeof(transcript) - AGREEMENT_LEN);
            answer.put(TAG_EPHEMERAL_KEY, point, sizeof(point));
            const bool ok = crypto::aesCmac(material, SCP_KEY_LEN, transcript, AGREEMENT_LEN + answer.size(), s.chaining);
            result = ok ? SW_OK : SW_INTERNAL;
        }
    }
    s_host = {};
    int len = 0;
    if (result == SW_OK) {
        std::memcpy(&s.keys, material + SCP_KEY_LEN, sizeof(s.keys));
        std::memcpy(s.dek, material + SCP_KEY_LEN + sizeof(s.keys), sizeof(s.dek));
        s.level = LEVEL_SCP11;
        s.hostAuthenticated = ref.kid == keys::KID_SCP11A;
        s.state = State::Open;
        uint8_t data[3 + P256_POINT_LEN + 2 + AES_BLOCK_LEN];
        TlvWriter out(data, sizeof(data));
        out.raw(transcript + AGREEMENT_LEN, sizeof(transcript) - AGREEMENT_LEN);
        out.put(TAG_RECEIPT, s.chaining, sizeof(s.chaining));
        len = reply(resp, respMax, data, out.size());
    } else {
        end();
        len = status(resp, result);
    }
    crypto::wipe(&key, sizeof(key));
    crypto::wipe(scalar, sizeof(scalar));
    crypto::wipe(material, sizeof(material));
    return len;
}

}  // namespace

bool isHandshake(const apdu_t& a) {
    if (a.cla == CLA_GP_SECURED) return a.ins == INS_EXTERNAL_AUTHENTICATE && s.state != State::Open;
    if (a.ins == INS_PSO) return (a.cla & ~CLA_CHAIN) == CLA_GP;
    return a.cla == CLA_GP &&
           (a.ins == INS_INITIALIZE_UPDATE || a.ins == INS_EXTERNAL_AUTHENTICATE || a.ins == INS_INTERNAL_AUTH);
}

int handshake(const apdu_t& a, uint8_t* resp, size_t respMax) {
    if (a.cla == CLA_GP_SECURED) return externalAuthenticate(a, resp);
    // Each other command starts anew, except that the key agreement follows the certificates.
    if (s.state != State::Closed) end();
    if (a.ins != INS_PSO && s_inOpen) dropCommand();
    if (!keys::ready()) {
        end();
        return status(resp, SW_NOT_SATISFIED);
    }
    if (a.ins == INS_PSO) return hostCertificate(a, resp);
    if (a.ins == INS_INITIALIZE_UPDATE) {
        s_host = {};
        return initializeUpdate(a, resp, respMax);
    }
    return agreeKeys(a, resp, respMax);
}

void abandonHandshake() {
    if (s.state != State::Open && (s.state != State::Closed || s_inOpen || s_host.started)) end();
}

bool open() { return s.state == State::Open; }
bool hostAuthenticated() { return open() && s.hostAuthenticated; }
const uint8_t* dataKey() { return s.dek; }

void end() {
    if (s.state != State::Closed || s_inOpen) dropCommand();
    if (s.state == State::Open) crypto::wipe(s_outBuffer, sizeof(s_outBuffer));
    resp_chain_clear(&s_out);
    crypto::wipe(&s, sizeof(s));
    s_host = {};
}

Unwrapped unwrap(const apdu_t& a, Command* out) {
    resp_chain_clear(&s_out);
    const Block block = collect(a);
    if (block == Block::More) return Unwrapped::Partial;
    // The host pads the length field for the whole command, also when it sends a chain of short ones.
    const bool extended = a.extended || s_inLen > UINT8_MAX;
    if (block != Block::Complete || !verifyMac(s.keys.mac, extended) || ++s.counter == 0) {
        end();
        return Unwrapped::Failed;
    }
    uint8_t* data = s_in + IN_DATA;
    size_t len = s_inLen - MAC_LEN;
    if ((s.level & C_DECRYPTION) && len > 0) {
        uint8_t iv[AES_BLOCK_LEN];
        if (len % AES_BLOCK_LEN != 0 || !counterIv(false, iv) ||
            !crypto::aesCbcDecrypt(s.keys.enc, SCP_KEY_LEN, iv, data, len, data) || !unpad(data, &len)) {
            end();
            return Unwrapped::Failed;
        }
    }
    if (len > PLAIN_MAX) {
        end();
        return Unwrapped::Failed;
    }

    // The plain command around the data, with the Le of the secured one.
    const bool longForm = len > UINT8_MAX || a.le > UINT8_MAX + 1;
    const size_t lcLen = len == 0 ? (longForm ? 1 : 0) : (longForm ? 3 : 1);
    uint8_t* start = data - lcLen - 4;
    std::memcpy(start, s_inHeader, sizeof(s_inHeader));
    start[0] &= static_cast<uint8_t>(~0x04);
    uint8_t* lc = start + 4;
    if (lcLen == 1) {
        lc[0] = static_cast<uint8_t>(len);
    } else if (lcLen == 3) {
        lc[0] = 0;
        lc[1] = static_cast<uint8_t>(len >> 8);
        lc[2] = static_cast<uint8_t>(len);
    }
    uint8_t* tail = data + len;
    if (a.le != 0) {
        if (longForm) *tail++ = static_cast<uint8_t>(a.le >> 8);
        *tail++ = static_cast<uint8_t>(a.le);
    }
    out->bytes = start;
    out->len = static_cast<size_t>(tail - start);
    if (!apdu_parse(out->bytes, out->len, &out->apdu)) {
        end();
        return Unwrapped::Failed;
    }
    return Unwrapped::Ready;
}

uint8_t* responseBuffer() { return s_response; }

int wrap(size_t len, uint32_t le, uint8_t* resp, size_t respMax) {
    dropCommand();
    size_t dataLen = len - SW_LEN;
    const uint8_t sw[SW_LEN] = {s_response[dataLen], s_response[dataLen + 1]};
    const uint16_t code = static_cast<uint16_t>(sw[0] << 8 | sw[1]);
    const bool success = code == SW_OK || sw[0] == 0x62 || sw[0] == 0x63;
    bool ok = true;
    if ((s.level & R_ENCRYPTION) && dataLen > 0) {
        uint8_t iv[AES_BLOCK_LEN];
        s_response[dataLen++] = PADDING;
        while (dataLen % AES_BLOCK_LEN != 0) s_response[dataLen++] = 0;
        ok = counterIv(true, iv) && crypto::aesCbcEncrypt(s.keys.enc, SCP_KEY_LEN, iv, s_response, dataLen, s_response);
    }
    if (ok && (s.level & R_MAC) && (success || dataLen > 0)) {
        uint8_t mac[CHAINING_LEN];
        std::memcpy(s_outBuffer, s.chaining, CHAINING_LEN);
        std::memcpy(s_response + dataLen, sw, SW_LEN);
        ok = crypto::aesCmac(s.keys.rmac, SCP_KEY_LEN, s_outBuffer, CHAINING_LEN + dataLen + SW_LEN, mac);
        std::memcpy(s_response + dataLen, mac, MAC_LEN);
        dataLen += MAC_LEN;
        crypto::wipe(mac, sizeof(mac));
    }
    s_out.len = dataLen;
    if (!ok || (code != SW_OK && dataLen + SW_LEN > respMax)) {
        end();
        return status(resp, SW_INTERNAL);
    }
    if (code == SW_OK) return resp_chain_emit(&s_out, dataLen, le, resp, respMax);
    // Only 9000 has a chained form; other status words come with little data.
    std::memcpy(resp, s_response, dataLen);
    std::memcpy(resp + dataLen, sw, SW_LEN);
    resp_chain_clear(&s_out);
    return static_cast<int>(dataLen + SW_LEN);
}

bool responsePending() { return s_out.pos < s_out.len; }

int nextResponse(const apdu_t& a, uint8_t* resp, size_t respMax) {
    return resp_chain_get_response(&s_out, &a, resp, respMax);
}

}  // namespace cdc::scard::scp
