// Host-test shim: the Ed25519 check of libsodium.
#pragma once

#define crypto_sign_ed25519_BYTES 64U

int crypto_sign_ed25519_verify_detached(const unsigned char* sig, const unsigned char* m, unsigned long long mlen,
                                        const unsigned char* pk);
