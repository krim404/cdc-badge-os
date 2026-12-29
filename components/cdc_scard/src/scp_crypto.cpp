#include "cdc_scard/scp_crypto.h"

#include "cdc_hal/ISecureElement.h"

#include <cstring>

namespace cdc::scard {

namespace {

// Data derivation of SCP03 4.1.5: 11 zero bytes and the constant, 00, the
// output length in bits, the counter 01, then the context.
constexpr size_t LABEL_LEN = 12;
constexpr size_t DERIVATION_LEN = LABEL_LEN + 4 + SCP_CONTEXT_LEN;
constexpr uint8_t DERIVE_S_ENC = 0x04;
constexpr uint8_t DERIVE_S_MAC = 0x06;
constexpr uint8_t DERIVE_S_RMAC = 0x07;

bool derive(const uint8_t* key, uint8_t constant, const uint8_t* context, uint8_t* out, size_t len) {
    uint8_t data[DERIVATION_LEN] = {};
    data[LABEL_LEN - 1] = constant;
    data[LABEL_LEN + 2] = static_cast<uint8_t>(8 * len);
    data[LABEL_LEN + 3] = 1;
    std::memcpy(data + LABEL_LEN + 4, context, SCP_CONTEXT_LEN);
    uint8_t mac[crypto::AES_BLOCK_LEN];
    const bool ok = crypto::aesCmac(key, SCP_KEY_LEN, data, sizeof(data), mac);
    if (ok) std::memcpy(out, mac, len);
    crypto::wipe(mac, sizeof(mac));
    return ok;
}

}  // namespace

bool scpRandom(uint8_t* out, size_t len) {
    hal::ISecureElement* se = hal::getSecureElementInstance();
    return se && len <= UINT16_MAX && se->getRandomStrict(out, static_cast<uint16_t>(len));
}

bool scp03SessionKeys(const uint8_t enc[SCP_KEY_LEN], const uint8_t mac[SCP_KEY_LEN],
                      const uint8_t context[SCP_CONTEXT_LEN], ScpSessionKeys* out) {
    const bool ok = derive(enc, DERIVE_S_ENC, context, out->enc, SCP_KEY_LEN) &&
                    derive(mac, DERIVE_S_MAC, context, out->mac, SCP_KEY_LEN) &&
                    derive(mac, DERIVE_S_RMAC, context, out->rmac, SCP_KEY_LEN);
    if (!ok) crypto::wipe(out, sizeof(*out));
    return ok;
}

bool scp03Cryptogram(const uint8_t sMac[SCP_KEY_LEN], ScpCryptogram which, const uint8_t context[SCP_CONTEXT_LEN],
                     uint8_t out[SCP_CRYPTOGRAM_LEN]) {
    return derive(sMac, static_cast<uint8_t>(which), context, out, SCP_CRYPTOGRAM_LEN);
}

bool scp11KeyData(const Scp11Agreement& ephemeral, const Scp11Agreement& fixed, uint8_t* out, size_t len) {
    uint8_t secret[2 * crypto::P256_SCALAR_LEN];
    const bool ok = crypto::p256Ecdh(ephemeral.scalar, ephemeral.peer, secret) &&
                    crypto::p256Ecdh(fixed.scalar, fixed.peer, secret + crypto::P256_SCALAR_LEN) &&
                    crypto::x963KdfSha256(secret, sizeof(secret), SCP11_SHARED_INFO, sizeof(SCP11_SHARED_INFO), out, len);
    crypto::wipe(secret, sizeof(secret));
    if (!ok) crypto::wipe(out, len);
    return ok;
}

}  // namespace cdc::scard
