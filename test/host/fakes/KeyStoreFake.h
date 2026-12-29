/**
 * \file KeyStoreFake.h
 * \brief Key store in memory with cdc_core/KeyStore.h as its interface.
 *
 * Include it in one source file of a test. test_keystore checks the real store.
 */
#pragma once

#include "cdc_core/KeyStore.h"

#include <cstring>
#include <functional>
#include <map>
#include <string>
#include <utility>
#include <vector>

namespace keystore_fake {

using Bytes = std::vector<uint8_t>;

struct Record {
    bool sealed;
    uint8_t type;
    Bytes pub;
    Bytes secret;
};

/// Records by namespace and name.
inline std::map<std::pair<std::string, std::string>, Record> g_records;
/// Answer of every call while it is not OK.
inline cdc::core::KeyStore::Result g_error = cdc::core::KeyStore::Result::OK;
/// Writes that still succeed; negative: all.
inline int g_writesLeft = -1;

inline bool writeAllowed() {
    if (g_writesLeft == 0) return false;
    if (g_writesLeft > 0) --g_writesLeft;
    return true;
}

inline void clear() {
    g_records.clear();
    g_error = cdc::core::KeyStore::Result::OK;
    g_writesLeft = -1;
}

}  // namespace keystore_fake

namespace cdc::core {

using namespace keystore_fake;

KeyStore& KeyStore::instance() {
    static KeyStore store;
    return store;
}

KeyStore::State KeyStore::state() const { return g_error == Result::UNAVAILABLE ? State::NO_DEVICE_SECRET : State::READY; }

KeyStore::Result KeyStore::put(const char* ns, const char* name, uint8_t type, const uint8_t* pub, size_t pubLen,
                               const uint8_t* secret, size_t secretLen) {
    if (g_error != Result::OK) return g_error;
    if (std::strlen(name) >= NVS_KEY_NAME_MAX_SIZE) return Result::FAILED;
    if (!writeAllowed()) return Result::FULL;
    g_records[{ns, name}] = {true, type, Bytes(pub, pub + pubLen), Bytes(secret, secret + secretLen)};
    return Result::OK;
}

KeyStore::Result KeyStore::get(const char* ns, const char* name, uint8_t* type, uint8_t* pub, size_t* pubLen,
                               uint8_t* secret, size_t* secretLen) {
    if (g_error != Result::OK) return g_error;
    const auto it = g_records.find({ns, name});
    if (it == g_records.end()) return Result::NOT_FOUND;
    const Record& r = it->second;
    if (!r.sealed) return Result::DAMAGED;
    if (r.pub.size() > *pubLen || r.secret.size() > *secretLen) return Result::BUFFER_TOO_SMALL;
    *type = r.type;
    std::memcpy(pub, r.pub.data(), r.pub.size());
    std::memcpy(secret, r.secret.data(), r.secret.size());
    *pubLen = r.pub.size();
    *secretLen = r.secret.size();
    return Result::OK;
}

KeyStore::Result KeyStore::putBlob(const char* ns, const char* name, const uint8_t* data, size_t len) {
    if (g_error != Result::OK) return g_error;
    if (!writeAllowed()) return Result::FULL;
    g_records[{ns, name}] = {false, 0, Bytes(data, data + len), {}};
    return Result::OK;
}

KeyStore::Result KeyStore::getBlob(const char* ns, const char* name, uint8_t* out, size_t* len) {
    if (g_error != Result::OK) return g_error;
    const auto it = g_records.find({ns, name});
    if (it == g_records.end()) return Result::NOT_FOUND;
    if (it->second.pub.size() > *len) return Result::BUFFER_TOO_SMALL;
    std::memcpy(out, it->second.pub.data(), it->second.pub.size());
    *len = it->second.pub.size();
    return Result::OK;
}

KeyStore::Result KeyStore::erase(const char* ns, const char* name) {
    if (g_error != Result::OK) return g_error;
    if (!writeAllowed()) return Result::FAILED;
    return g_records.erase({ns, name}) ? Result::OK : Result::NOT_FOUND;
}

KeyStore::Result KeyStore::eraseNamespace(const char* ns) {
    if (g_error != Result::OK) return g_error;
    for (auto it = g_records.begin(); it != g_records.end();) {
        if (it->first.first != ns) {
            ++it;
            continue;
        }
        if (!writeAllowed()) return Result::FAILED;
        it = g_records.erase(it);
    }
    return Result::OK;
}

size_t KeyStore::list(const char* ns, char (*names)[NVS_KEY_NAME_MAX_SIZE], size_t max) {
    size_t count = 0;
    for (const auto& [key, record] : g_records) {
        if (key.first != ns || count == max) continue;
        std::memset(names[count], 0, NVS_KEY_NAME_MAX_SIZE);
        std::strncpy(names[count++], key.second.c_str(), NVS_KEY_NAME_MAX_SIZE - 1);
    }
    return count;
}

}  // namespace cdc::core
