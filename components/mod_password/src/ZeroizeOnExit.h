#pragma once

#include "mbedtls/platform_util.h"

namespace cdc::mod_password {

/**
 * \brief Zeroizes an object holding plaintext when the scope ends.
 */
template <typename T>
class ZeroizeOnExit {
public:
    explicit ZeroizeOnExit(T& obj) : obj_(obj) {}
    ~ZeroizeOnExit() { mbedtls_platform_zeroize(&obj_, sizeof(T)); }
    ZeroizeOnExit(const ZeroizeOnExit&) = delete;
    ZeroizeOnExit& operator=(const ZeroizeOnExit&) = delete;

private:
    T& obj_;
};

} // namespace cdc::mod_password
