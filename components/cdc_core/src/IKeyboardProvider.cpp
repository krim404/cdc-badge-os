#include "cdc_core/IKeyboardProvider.h"
#include "cdc_core/ServiceRegistry.h"
#include "cdc_core/StringUtils.h"

#include <atomic>
#include <cstdio>
#include <cstring>

namespace cdc::core {

IKeyboardProvider* getKeyboard() {
    auto& registry = ServiceRegistry::instance();
    if (auto* wired = registry.request<IKeyboardProvider>(ServiceType::WIRED_KEYBOARD)) {
        return wired;
    }
    return registry.request<IKeyboardProvider>(ServiceType::KEYBOARD);
}

size_t typeableText(const IKeyboardProvider& kb, const char* text, size_t len, char* out, size_t cap) {
    if (cap == 0) return 0;
    size_t n = 0;
    for (size_t i = 0; i < len;) {
        uint32_t cp = 0;
        const size_t bytes = decodeUtf8(text + i, &cp);
        if (bytes == 0 || i + bytes > len) {
            ++i;
            continue;
        }
        size_t unitLen = bytes;
        if (kb.canTypeCodepoint(cp)) {
            if (n + bytes < cap) std::memcpy(out + n, text + i, bytes);
        } else {
            unitLen = static_cast<size_t>(snprintf(out + n, cap - n, "U+%04lX", static_cast<unsigned long>(cp)));
        }
        if (n + unitLen >= cap) break;
        n += unitLen;
        i += bytes;
    }
    out[n] = '\0';
    return n;
}

static std::atomic<void (*)()> s_backgroundStop{nullptr};

/// Ends the background typing; false while the user has to choose the host.
static bool readyForUserTyping(const IKeyboardProvider& kb) {
    if (kb.typingHosts(nullptr, 0) > 1) return false;
    if (auto stop = s_backgroundStop.load()) stop();
    return true;
}

bool IKeyboardProvider::typeString(const char* text, uint16_t delayMs) {
    return readyForUserTyping(*this) && typeStringUntil(text, delayMs, nullptr, nullptr);
}

bool IKeyboardProvider::typeKeys(const TypedKey* keys, size_t count, uint16_t delayMs) {
    return readyForUserTyping(*this) && typeKeySequence(keys, count, delayMs);
}

void setBackgroundTypingStop(void (*stop)()) {
    s_backgroundStop.store(stop);
}

} // namespace cdc::core
