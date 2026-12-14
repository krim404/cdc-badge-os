#pragma once
// Input recorder shared by the SHA-1 and SHA-256 stand-ins of this shim.
#include <cstddef>
#include <cstring>

struct ShaShimInput {
    static constexpr size_t kCapacity = 256;
    unsigned char bytes[kCapacity];
    size_t len;
    void clear() { len = 0; }
    void append(const unsigned char* in, size_t n) {
        const size_t room = kCapacity - len;
        const size_t take = n < room ? n : room;
        std::memcpy(bytes + len, in, take);
        len += take;
    }
};

static inline ShaShimInput& sha_shim_input() {
    static ShaShimInput input = {};
    return input;
}
