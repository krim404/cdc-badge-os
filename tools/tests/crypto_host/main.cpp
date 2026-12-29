// Runs the firmware's crypto checks on the host (test_crypto_vectors.py).
// Prints the name of every failed check and fails if there is one.

#include "CryptoChecks.h"
#include "cdc_log.h"

#include <cstdio>
#include <cstdlib>

extern "C" void log_write(log_level_t, const char*, const char*, ...) {}

// The rest of libsodium that signing and verifying link but never call.
extern "C" void randombytes_buf(void* const, const size_t) { std::abort(); }
extern "C" void sodium_misuse(void) { std::abort(); }

void esp_fill_random(void* buf, size_t len) {
    for (size_t i = 0; i < len; ++i) static_cast<unsigned char*>(buf)[i] = static_cast<unsigned char>(std::rand());
}

int main() {
    cdc::agent_debug::Checks checks([](void*, const char* name) { std::printf("failed: %s\n", name); }, nullptr);
    cdc::agent_debug::runCryptoChecks(checks);
    std::printf("%d checks\n", checks.total());
    return checks.failed() == 0 ? 0 : 1;
}
